#include "webrtc_pipeline.hpp"
#include <rtc/rtc.hpp>
#include <iostream>
#include <memory>
#include <mutex>
#include <variant>
#include <cstring>
#include <algorithm>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace webrtc_pipeline {

    namespace {
        constexpr size_t kChunkHeaderSize = 8; // uint32 frame_id, uint16 chunk_idx, uint16 total_chunks
        constexpr size_t kMaxChunkPayload = 16000;

        std::mutex g_state_mutex;
        std::shared_ptr<rtc::PeerConnection> peer_connection;
        std::shared_ptr<rtc::DataChannel> data_channel;
        std::shared_ptr<rtc::DataChannel> video_channel;

        std::function<void(const uint8_t*, size_t)> on_video_callback;
        std::function<void(const std::string&)> on_data_callback;
        std::function<void(const std::string&)> on_signaling_callback;
        std::function<void()> on_connected_callback;
        std::function<void()> on_disconnected_callback;
        std::function<void()> on_video_open_callback;

        Role current_role = Role::HOST;
        uint32_t g_tx_frame_id = 0;

        // Reassembly state on receiver
        std::mutex g_rx_mutex;
        uint32_t g_rx_frame_id = 0;
        uint16_t g_rx_expected_chunks = 0;
        uint16_t g_rx_received_chunks = 0;
        std::vector<uint8_t> g_rx_buffer;

        void ResetReassembly() {
            std::lock_guard<std::mutex> lock(g_rx_mutex);
            g_rx_frame_id = 0;
            g_rx_expected_chunks = 0;
            g_rx_received_chunks = 0;
            g_rx_buffer.clear();
        }

        void HandleVideoChunk(const uint8_t* bytes, size_t len) {
            if (len < kChunkHeaderSize) return;

            uint32_t frame_id = 0;
            uint16_t chunk_idx = 0;
            uint16_t total_chunks = 0;
            std::memcpy(&frame_id, bytes, 4);
            std::memcpy(&chunk_idx, bytes + 4, 2);
            std::memcpy(&total_chunks, bytes + 6, 2);

            if (total_chunks == 0 || chunk_idx >= total_chunks) return;

            const uint8_t* payload = bytes + kChunkHeaderSize;
            const size_t payload_size = len - kChunkHeaderSize;

            std::vector<uint8_t> completed_frame;
            {
                std::lock_guard<std::mutex> lock(g_rx_mutex);
                if (chunk_idx == 0 || frame_id != g_rx_frame_id) {
                    if (chunk_idx != 0) {
                        return; // Wait for next complete frame starting at chunk 0
                    }
                    g_rx_frame_id = frame_id;
                    g_rx_expected_chunks = total_chunks;
                    g_rx_received_chunks = 0;
                    g_rx_buffer.clear();
                    g_rx_buffer.reserve(static_cast<size_t>(total_chunks) * kMaxChunkPayload);
                }

                if (chunk_idx != g_rx_received_chunks) {
                    // Out-of-sequence chunk; reset and wait for next frame
                    g_rx_expected_chunks = 0;
                    g_rx_received_chunks = 0;
                    g_rx_buffer.clear();
                    return;
                }

                g_rx_buffer.insert(g_rx_buffer.end(), payload, payload + payload_size);
                g_rx_received_chunks++;

                if (g_rx_received_chunks == g_rx_expected_chunks) {
                    completed_frame.swap(g_rx_buffer);
                    g_rx_expected_chunks = 0;
                    g_rx_received_chunks = 0;
                }
            }

            if (!completed_frame.empty()) {
                std::function<void(const uint8_t*, size_t)> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = on_video_callback;
                }
                if (cb) {
                    cb(completed_frame.data(), completed_frame.size());
                }
            }
        }
    }

    bool Initialize(Role role, const std::string& stun_server) {
        Shutdown();
        ResetReassembly();

        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            current_role = role;
            g_tx_frame_id = 0;
        }

        rtc::InitLogger(rtc::LogLevel::Warning);
        std::cout << "[WEBRTC] Inicializando Motor P2P..." << std::endl;

        rtc::Configuration config;
        if (!stun_server.empty()) {
            config.iceServers.emplace_back(stun_server);
        }
        config.disableAutoNegotiation = false;

        auto pc = std::make_shared<rtc::PeerConnection>(config);

        pc->onStateChange([](rtc::PeerConnection::State state) {
            std::cout << "[WEBRTC] Estado P2P: " << state << std::endl;
            if (state == rtc::PeerConnection::State::Connected) {
                std::cout << ">>> [WEBRTC] TUNEL P2P ESTABELECIDO! <<<" << std::endl;
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = on_connected_callback;
                }
                if (cb) cb();
            } else if (state == rtc::PeerConnection::State::Disconnected ||
                       state == rtc::PeerConnection::State::Failed ||
                       state == rtc::PeerConnection::State::Closed) {
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = on_disconnected_callback;
                }
                if (cb) cb();
            }
        });

        pc->onLocalDescription([](rtc::Description description) {
            json msg = { {"type", description.typeString()}, {"sdp", std::string(description)} };
            std::function<void(const std::string&)> cb;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                cb = on_signaling_callback;
            }
            if (cb) cb(msg.dump());
        });

        pc->onLocalCandidate([](rtc::Candidate candidate) {
            json msg = { {"type", "candidate"}, {"candidate", std::string(candidate)}, {"mid", candidate.mid()} };
            std::function<void(const std::string&)> cb;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                cb = on_signaling_callback;
            }
            if (cb) cb(msg.dump());
        });

        if (role == Role::ADMIN) {
            std::cout << "[WEBRTC] Papel: ADMIN. Criando canais..." << std::endl;

            rtc::DataChannelInit dc_init;
            dc_init.reliability.type = rtc::Reliability::Type::Reliable;
            auto dc = pc->createDataChannel("input_channel", dc_init);
            dc->onMessage([](std::variant<rtc::binary, std::string> msg) {
                if (std::holds_alternative<std::string>(msg)) {
                    std::function<void(const std::string&)> cb;
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        cb = on_data_callback;
                    }
                    if (cb) cb(std::get<std::string>(msg));
                }
            });

            // Canal ordenado e confiavel para H.264 (evita corrupcao de P-frames e perda de SPS/PPS)
            rtc::DataChannelInit video_init;
            video_init.reliability.type = rtc::Reliability::Type::Reliable;
            video_init.reliability.unordered = false;
            auto vc = pc->createDataChannel("video_channel", video_init);

            vc->onOpen([]() {
                std::cout << "[WEBRTC] Canal video_channel aberto (ADMIN)." << std::endl;
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = on_video_open_callback;
                }
                if (cb) cb();
            });

            vc->onMessage([](std::variant<rtc::binary, std::string> msg) {
                if (std::holds_alternative<rtc::binary>(msg)) {
                    const auto& bin = std::get<rtc::binary>(msg);
                    HandleVideoChunk(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
                }
            });

            std::lock_guard<std::mutex> lock(g_state_mutex);
            peer_connection = pc;
            data_channel = dc;
            video_channel = vc;
        } else {
            std::cout << "[WEBRTC] Papel: HOST. Aguardando canais do Admin..." << std::endl;
            pc->onDataChannel([](std::shared_ptr<rtc::DataChannel> dc) {
                std::cout << "[WEBRTC] Canal recebido pelo HOST: " << dc->label() << std::endl;
                if (dc->label() == "input_channel") {
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        data_channel = dc;
                    }
                    dc->onMessage([](std::variant<rtc::binary, std::string> msg) {
                        if (std::holds_alternative<std::string>(msg)) {
                            std::function<void(const std::string&)> cb;
                            {
                                std::lock_guard<std::mutex> lock(g_state_mutex);
                                cb = on_data_callback;
                            }
                            if (cb) cb(std::get<std::string>(msg));
                        }
                    });
                } else if (dc->label() == "video_channel") {
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        video_channel = dc;
                    }
                    auto fire_open = []() {
                        std::cout << "[WEBRTC] Canal video_channel aberto (HOST)." << std::endl;
                        std::function<void()> cb;
                        {
                            std::lock_guard<std::mutex> lock(g_state_mutex);
                            cb = on_video_open_callback;
                        }
                        if (cb) cb();
                    };
                    if (dc->isOpen()) {
                        fire_open();
                    } else {
                        dc->onOpen(fire_open);
                    }
                }
            });

            std::lock_guard<std::mutex> lock(g_state_mutex);
            peer_connection = pc;
        }

        return true;
    }

    void StartConnection() {
        std::shared_ptr<rtc::PeerConnection> pc;
        Role role;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            pc = peer_connection;
            role = current_role;
        }
        if (role == Role::ADMIN && pc) {
            pc->setLocalDescription();
        }
    }

    void SetOnVideoPacketReceived(std::function<void(const uint8_t*, size_t)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        on_video_callback = std::move(callback);
    }
    void SetOnDataReceived(std::function<void(const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        on_data_callback = std::move(callback);
    }
    void SetOnSignalingMessage(std::function<void(const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        on_signaling_callback = std::move(callback);
    }
    void SetOnConnected(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        on_connected_callback = std::move(callback);
    }
    void SetOnDisconnected(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        on_disconnected_callback = std::move(callback);
    }
    void SetOnVideoChannelOpen(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        on_video_open_callback = std::move(callback);
    }

    bool IsVideoChannelOpen() {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        return video_channel && video_channel->isOpen();
    }

    size_t GetVideoBufferedAmount() {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (video_channel && video_channel->isOpen()) {
            return video_channel->bufferedAmount();
        }
        return 0;
    }

    void SendVideoPacket(const uint8_t* data, size_t size) {
        if (!data || size == 0) return;

        std::shared_ptr<rtc::DataChannel> vc;
        uint32_t frame_id = 0;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            vc = video_channel;
            frame_id = ++g_tx_frame_id;
        }
        if (!vc || !vc->isOpen()) return;

        const size_t total_chunks_sz = (size + kMaxChunkPayload - 1) / kMaxChunkPayload;
        if (total_chunks_sz == 0 || total_chunks_sz > 65535) return;
        const uint16_t total_chunks = static_cast<uint16_t>(total_chunks_sz);

        for (uint16_t i = 0; i < total_chunks; ++i) {
            const size_t offset = static_cast<size_t>(i) * kMaxChunkPayload;
            const size_t chunk_len = std::min(kMaxChunkPayload, size - offset);

            rtc::binary packet(kChunkHeaderSize + chunk_len);
            std::memcpy(packet.data(), &frame_id, 4);
            std::memcpy(packet.data() + 4, &i, 2);
            std::memcpy(packet.data() + 6, &total_chunks, 2);
            std::memcpy(packet.data() + kChunkHeaderSize, data + offset, chunk_len);

            try {
                vc->send(packet);
            } catch (const std::exception& e) {
                std::cerr << "[WEBRTC ERRO] Falha ao enviar chunk de video: " << e.what() << std::endl;
                break;
            }
        }
    }

    void SendDataMessage(const std::string& json_data) {
        std::shared_ptr<rtc::DataChannel> dc;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            dc = data_channel;
        }
        if (dc && dc->isOpen()) {
            try {
                dc->send(json_data);
            } catch (...) {}
        }
    }

    void ProcessSignalingMessage(const std::string& message) {
        std::shared_ptr<rtc::PeerConnection> pc;
        Role role;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            pc = peer_connection;
            role = current_role;
        }
        if (!pc) return;

        try {
            json msg = json::parse(message);
            std::string type = msg.value("type", "");

            if (type == "offer" || type == "answer") {
                pc->setRemoteDescription(rtc::Description(msg.value("sdp", ""), type));
                if (type == "offer" && role == Role::HOST) {
                    pc->setLocalDescription();
                }
            } else if (type == "candidate") {
                std::string cand = msg.value("candidate", "");
                std::string mid = msg.value("mid", "");
                if (!cand.empty()) {
                    pc->addRemoteCandidate(rtc::Candidate(cand, mid));
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "[WEBRTC ERRO] Falha na sinalizacao: " << e.what() << std::endl;
        }
    }

    void Shutdown() {
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::DataChannel> vc;
        std::shared_ptr<rtc::DataChannel> dc;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            pc.swap(peer_connection);
            vc.swap(video_channel);
            dc.swap(data_channel);
        }
        if (vc) { try { vc->close(); } catch (...) {} }
        if (dc) { try { dc->close(); } catch (...) {} }
        if (pc) { try { pc->close(); } catch (...) {} }
        ResetReassembly();
    }
}
