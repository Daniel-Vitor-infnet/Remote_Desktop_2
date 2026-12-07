#include "webrtc_pipeline.hpp"
#include <rtc/rtc.hpp>
#include <iostream>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace webrtc_pipeline {

    namespace {
        constexpr uint8_t kH264PayloadType = 96;
        constexpr rtc::SSRC kVideoSsrc = 42;
        constexpr uint16_t kMaxRtpFragmentSize = 1180; // Seguro para LAN, Wi-Fi, PPPoE e VPN sem fragmentacao IP

        std::mutex g_state_mutex;
        std::shared_ptr<rtc::PeerConnection> g_pc;
        std::shared_ptr<rtc::DataChannel> g_data_channel;
        std::shared_ptr<rtc::DataChannel> g_file_channel;
        std::shared_ptr<rtc::Track> g_video_track;
        std::shared_ptr<rtc::RtpPacketizationConfig> g_rtp_config;
        std::shared_ptr<rtc::RtcpSrReporter> g_sr_reporter;

        std::function<void(const uint8_t*, size_t, uint32_t, bool)> g_on_video_cb;
        std::function<void()> g_on_keyframe_req_cb;
        std::function<void()> g_on_video_open_cb;
        std::function<void(const std::string&)> g_on_data_cb;
        std::function<void(const std::string&)> g_on_file_text_cb;
        std::function<void(const uint8_t*, size_t)> g_on_file_bin_cb;
        std::function<void(const std::string&)> g_on_signaling_cb;
        std::function<void()> g_on_connected_cb;
        std::function<void()> g_on_disconnected_cb;

        Role g_role = Role::HOST;

        // Depacketizador H.264 RTP de latencia ZERO:
        // Emite o Access Unit no instante em que o bit Marker (M=1) chega,
        // sem esperar o proximo frame. Detecta perda de sequencia e pede PLI imediato.
        class ZeroLatencyH264Depacketizer {
        public:
            void Reset() {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_has_seq = false;
                m_last_seq = 0;
                m_cur_ts = 0;
                m_has_ts = false;
                m_corrupted = false;
                m_in_fua = false;
                m_au.clear();
                m_has_keyframe = false;
            }

            void ProcessRtpPacket(const uint8_t* pkt, size_t len,
                                  const std::function<void(const uint8_t*, size_t, uint32_t, bool)>& on_frame,
                                  const std::function<void()>& on_loss) {
                if (len < sizeof(rtc::RtpHeader)) return;

                auto* hdr = reinterpret_cast<const rtc::RtpHeader*>(pkt);
                // Ignora pacotes RTCP se chegarem no mesmo callback (PT 200..207 no byte 1)
                uint8_t raw_pt = pkt[1] & 0x7F;
                if (pkt[1] >= 192 && pkt[1] <= 223) return;
                (void)raw_pt;

                size_t hdr_size = hdr->getSize() + hdr->getExtensionHeaderSize();
                size_t pad_size = hdr->padding() ? pkt[len - 1] : 0;
                if (len <= hdr_size + pad_size) return;

                const uint8_t* payload = pkt + hdr_size;
                const size_t payload_len = len - hdr_size - pad_size;
                const uint16_t seq = hdr->seqNumber();
                const uint32_t ts = hdr->timestamp();
                const bool marker = hdr->marker() != 0;

                std::vector<uint8_t> completed_frame;
                uint32_t completed_ts = 0;
                bool completed_keyframe = false;
                bool trigger_loss = false;

                {
                    std::lock_guard<std::mutex> lock(m_mutex);

                    if (m_has_seq) {
                        uint16_t diff = static_cast<uint16_t>(seq - m_last_seq);
                        if (diff == 0 || diff > 32768) {
                            // Pacote duplicado ou antigo fora de ordem -> ignora
                            return;
                        }
                        if (diff > 1) {
                            // Perda detectada! Marca frame atual como corrompido e pede PLI
                            m_corrupted = true;
                            m_au.clear();
                            m_in_fua = false;
                            trigger_loss = true;
                        }
                    }
                    m_last_seq = seq;
                    m_has_seq = true;

                    // Se mudou o timestamp antes de ver Marker, limpa o buffer incompleto anterior
                    if (m_has_ts && ts != m_cur_ts) {
                        if (!m_au.empty()) {
                            m_au.clear();
                            m_in_fua = false;
                            m_corrupted = true;
                            trigger_loss = true;
                        }
                    }
                    if (!m_has_ts || ts != m_cur_ts) {
                        m_cur_ts = ts;
                        m_has_ts = true;
                        // Um novo frame pode se recuperar se for keyframe (SPS/IDR)
                        m_corrupted = false;
                        m_has_keyframe = false;
                    }

                    if (!m_corrupted && payload_len >= 1) {
                        uint8_t nal_hdr = payload[0];
                        uint8_t nal_type = nal_hdr & 0x1F;

                        if (nal_type >= 1 && nal_type <= 23) {
                            // Single NAL Unit
                            AppendStartCode(m_au);
                            m_au.insert(m_au.end(), payload, payload + payload_len);
                            if (nal_type == 5 || nal_type == 7) m_has_keyframe = true;
                            m_in_fua = false;
                        } else if (nal_type == 24) {
                            // STAP-A (multiplos NALs agregados, ex: SPS + PPS)
                            size_t off = 1;
                            while (off + 2 <= payload_len) {
                                uint16_t nalu_len = (static_cast<uint16_t>(payload[off]) << 8) | payload[off + 1];
                                off += 2;
                                if (off + nalu_len > payload_len) {
                                    m_corrupted = true;
                                    break;
                                }
                                if (nalu_len > 0) {
                                    uint8_t sub_type = payload[off] & 0x1F;
                                    if (sub_type == 5 || sub_type == 7) m_has_keyframe = true;
                                    AppendStartCode(m_au);
                                    m_au.insert(m_au.end(), payload + off, payload + off + nalu_len);
                                }
                                off += nalu_len;
                            }
                            m_in_fua = false;
                        } else if (nal_type == 28 && payload_len >= 2) {
                            // FU-A (NAL fragmentado)
                            uint8_t fu_hdr = payload[1];
                            bool start_bit = (fu_hdr & 0x80) != 0;
                            bool end_bit = (fu_hdr & 0x40) != 0;
                            uint8_t orig_type = fu_hdr & 0x1F;

                            if (start_bit) {
                                AppendStartCode(m_au);
                                uint8_t reconstructed_hdr = (nal_hdr & 0xE0) | orig_type;
                                m_au.push_back(reconstructed_hdr);
                                m_au.insert(m_au.end(), payload + 2, payload + payload_len);
                                m_in_fua = !end_bit;
                                if (orig_type == 5 || orig_type == 7) m_has_keyframe = true;
                            } else if (m_in_fua) {
                                m_au.insert(m_au.end(), payload + 2, payload + payload_len);
                                if (end_bit) m_in_fua = false;
                            } else {
                                m_corrupted = true;
                                trigger_loss = true;
                            }
                        }
                    }

                    if (marker) {
                        if (!m_corrupted && !m_au.empty()) {
                            completed_frame.swap(m_au);
                            completed_ts = m_cur_ts;
                            completed_keyframe = m_has_keyframe;
                        } else {
                            m_au.clear();
                        }
                        m_in_fua = false;
                        m_has_keyframe = false;
                    }
                }

                if (trigger_loss && on_loss) {
                    on_loss();
                }
                if (!completed_frame.empty() && on_frame) {
                    on_frame(completed_frame.data(), completed_frame.size(), completed_ts, completed_keyframe);
                }
            }

        private:
            static void AppendStartCode(std::vector<uint8_t>& buf) {
                static const uint8_t sc[4] = { 0x00, 0x00, 0x00, 0x01 };
                buf.insert(buf.end(), sc, sc + 4);
            }

            std::mutex m_mutex;
            bool m_has_seq = false;
            uint16_t m_last_seq = 0;
            bool m_has_ts = false;
            uint32_t m_cur_ts = 0;
            bool m_corrupted = false;
            bool m_in_fua = false;
            bool m_has_keyframe = false;
            std::vector<uint8_t> m_au;
        };

        ZeroLatencyH264Depacketizer g_depacketizer;
        std::mutex g_pli_mutex;
        std::chrono::steady_clock::time_point g_last_pli_time{};

        void RequestKeyframeThrottled() {
            auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(g_pli_mutex);
                if (g_last_pli_time.time_since_epoch().count() != 0 &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - g_last_pli_time).count() < 200) {
                    return;
                }
                g_last_pli_time = now;
            }
            RequestKeyframe();
        }
    }

    bool Initialize(Role role, const std::string& stun_server) {
        Shutdown();
        g_depacketizer.Reset();

        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_role = role;
        }

        rtc::InitLogger(rtc::LogLevel::Warning);
        std::cout << "[WEBRTC] Inicializando Motor P2P (RTP/SRTP H.264)..." << std::endl;

        rtc::Configuration config;
        if (!stun_server.empty()) {
            config.iceServers.emplace_back(stun_server);
        }
        config.disableAutoNegotiation = true;

        auto pc = std::make_shared<rtc::PeerConnection>(config);
        std::weak_ptr<rtc::PeerConnection> weak_pc = pc;

        auto is_current_pc = [weak_pc]() -> bool {
            auto locked = weak_pc.lock();
            if (!locked) return false;
            std::lock_guard<std::mutex> lock(g_state_mutex);
            return g_pc == locked;
        };

        pc->onStateChange([is_current_pc](rtc::PeerConnection::State state) {
            if (!is_current_pc()) return;
            std::cout << "[WEBRTC] Estado P2P: " << state << std::endl;
            if (state == rtc::PeerConnection::State::Connected) {
                std::cout << ">>> [WEBRTC] TUNEL UDP/SRTP P2P ESTABELECIDO! <<<" << std::endl;
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = g_on_connected_cb;
                }
                if (cb) cb();
            } else if (state == rtc::PeerConnection::State::Disconnected ||
                       state == rtc::PeerConnection::State::Failed ||
                       state == rtc::PeerConnection::State::Closed) {
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = g_on_disconnected_cb;
                }
                if (cb) cb();
            }
        });

        pc->onLocalDescription([is_current_pc](rtc::Description description) {
            if (!is_current_pc()) return;
            json msg = { {"type", description.typeString()}, {"sdp", std::string(description)} };
            std::function<void(const std::string&)> cb;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                cb = g_on_signaling_cb;
            }
            if (cb) cb(msg.dump());
        });

        pc->onLocalCandidate([is_current_pc](rtc::Candidate candidate) {
            if (!is_current_pc()) return;
            json msg = { {"type", "candidate"}, {"candidate", std::string(candidate)}, {"mid", candidate.mid()} };
            std::function<void(const std::string&)> cb;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                cb = g_on_signaling_cb;
            }
            if (cb) cb(msg.dump());
        });

        if (role == Role::ADMIN) {
            std::cout << "[WEBRTC] Papel: ADMIN. Criando Track SRTP H.264 (RecvOnly) + input_channel..." << std::endl;

            // 1. Track de Video SRTP H.264 (UDP puro, latencia zero)
            rtc::Description::Video media("video", rtc::Description::Direction::RecvOnly);
            media.addH264Codec(kH264PayloadType);
            media.setBitrate(20000); // 20 Mbps max para suportar ate 4K
            auto track = pc->addTrack(media);

            auto rtcp_session = std::make_shared<rtc::RtcpReceivingSession>();
            track->setMediaHandler(rtcp_session);

            track->onOpen([]() {
                std::cout << "[WEBRTC] Track SRTP de video aberta (ADMIN)." << std::endl;
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = g_on_video_open_cb;
                }
                if (cb) cb();
                RequestKeyframe();
            });

            track->onMessage([](rtc::binary message) {
                std::function<void(const uint8_t*, size_t, uint32_t, bool)> cb;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    cb = g_on_video_cb;
                }
                g_depacketizer.ProcessRtpPacket(
                    reinterpret_cast<const uint8_t*>(message.data()),
                    message.size(),
                    cb,
                    []() { RequestKeyframeThrottled(); }
                );
            }, nullptr);

            // 2. Canal de Controle/Input (mouse, teclado, ping/RTT, PLI fallback)
            rtc::DataChannelInit dc_init;
            dc_init.reliability.type = rtc::Reliability::Type::Reliable;
            auto dc = pc->createDataChannel("input_channel", dc_init);
            dc->onMessage([](std::variant<rtc::binary, std::string> msg) {
                if (std::holds_alternative<std::string>(msg)) {
                    std::function<void(const std::string&)> cb;
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        cb = g_on_data_cb;
                    }
                    if (cb) cb(std::get<std::string>(msg));
                }
            });

            // 3. Canal dedicado de Transferencia de Arquivos (QoS separado do input e do video)
            auto fc = pc->createDataChannel("file_channel", dc_init);
            fc->onMessage([](std::variant<rtc::binary, std::string> msg) {
                if (std::holds_alternative<std::string>(msg)) {
                    std::function<void(const std::string&)> cb;
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        cb = g_on_file_text_cb;
                    }
                    if (cb) cb(std::get<std::string>(msg));
                } else if (std::holds_alternative<rtc::binary>(msg)) {
                    std::function<void(const uint8_t*, size_t)> cb;
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        cb = g_on_file_bin_cb;
                    }
                    const auto& bin = std::get<rtc::binary>(msg);
                    if (cb) cb(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
                }
            });

            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_pc = pc;
            g_video_track = track;
            g_data_channel = dc;
            g_file_channel = fc;
        } else {
            std::cout << "[WEBRTC] Papel: HOST. Aguardando Track SRTP e input_channel do Admin..." << std::endl;

            pc->onTrack([is_current_pc](std::shared_ptr<rtc::Track> track) {
                if (!is_current_pc()) return;
                std::cout << "[WEBRTC] Track recebida pelo HOST (mid=" << track->mid() << ")" << std::endl;

                auto desc = track->description();
                desc.addSSRC(kVideoSsrc, "remote-noob-video");
                track->setDescription(desc);

                auto rtp_cfg = std::make_shared<rtc::RtpPacketizationConfig>(
                    kVideoSsrc, "remote-noob-video", kH264PayloadType,
                    rtc::H264RtpPacketizer::defaultClockRate
                );
                auto packetizer = std::make_shared<rtc::H264RtpPacketizer>(
                    rtc::H264RtpPacketizer::Separator::StartSequence, rtp_cfg, kMaxRtpFragmentSize
                );
                auto sr_reporter = std::make_shared<rtc::RtcpSrReporter>(rtp_cfg);
                auto nack_responder = std::make_shared<rtc::RtcpNackResponder>(512);
                auto pli_handler = std::make_shared<rtc::PliHandler>([is_current_pc]() {
                    if (!is_current_pc()) return;
                    std::function<void()> cb;
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        cb = g_on_keyframe_req_cb;
                    }
                    if (cb) cb();
                });

                packetizer->addToChain(sr_reporter);
                packetizer->addToChain(nack_responder);
                packetizer->addToChain(pli_handler);
                track->setMediaHandler(packetizer);

                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    g_video_track = track;
                    g_rtp_config = rtp_cfg;
                    g_sr_reporter = sr_reporter;
                }

                auto fire_open = [is_current_pc]() {
                    if (!is_current_pc()) return;
                    std::cout << "[WEBRTC] Track SRTP de video aberta (HOST)." << std::endl;
                    std::function<void()> cb;
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        cb = g_on_video_open_cb;
                    }
                    if (cb) cb();
                };
                if (track->isOpen()) {
                    fire_open();
                } else {
                    track->onOpen(fire_open);
                }
            });

            pc->onDataChannel([is_current_pc](std::shared_ptr<rtc::DataChannel> dc) {
                if (!is_current_pc()) return;
                std::cout << "[WEBRTC] Canal recebido pelo HOST: " << dc->label() << std::endl;
                if (dc->label() == "input_channel") {
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        g_data_channel = dc;
                    }
                    dc->onMessage([is_current_pc](std::variant<rtc::binary, std::string> msg) {
                        if (!is_current_pc()) return;
                        if (std::holds_alternative<std::string>(msg)) {
                            std::function<void(const std::string&)> cb;
                            {
                                std::lock_guard<std::mutex> lock(g_state_mutex);
                                cb = g_on_data_cb;
                            }
                            if (cb) cb(std::get<std::string>(msg));
                        }
                    });
                } else if (dc->label() == "file_channel") {
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        g_file_channel = dc;
                    }
                    dc->onMessage([is_current_pc](std::variant<rtc::binary, std::string> msg) {
                        if (!is_current_pc()) return;
                        if (std::holds_alternative<std::string>(msg)) {
                            std::function<void(const std::string&)> cb;
                            {
                                std::lock_guard<std::mutex> lock(g_state_mutex);
                                cb = g_on_file_text_cb;
                            }
                            if (cb) cb(std::get<std::string>(msg));
                        } else if (std::holds_alternative<rtc::binary>(msg)) {
                            std::function<void(const uint8_t*, size_t)> cb;
                            {
                                std::lock_guard<std::mutex> lock(g_state_mutex);
                                cb = g_on_file_bin_cb;
                            }
                            const auto& bin = std::get<rtc::binary>(msg);
                            if (cb) cb(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
                        }
                    });
                }
            });

            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_pc = pc;
        }

        return true;
    }

    void StartConnection() {
        std::shared_ptr<rtc::PeerConnection> pc;
        Role role;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            pc = g_pc;
            role = g_role;
        }
        if (role == Role::ADMIN && pc) {
            pc->setLocalDescription();
        }
    }

    void SetOnVideoPacketReceived(std::function<void(const uint8_t*, size_t, uint32_t, bool)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_video_cb = std::move(callback);
    }
    void SetOnKeyframeRequested(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_keyframe_req_cb = std::move(callback);
    }
    void SetOnVideoChannelOpen(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_video_open_cb = std::move(callback);
    }
    void SetOnDataReceived(std::function<void(const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_data_cb = std::move(callback);
    }
    void SetOnFileTextReceived(std::function<void(const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_file_text_cb = std::move(callback);
    }
    void SetOnFileBinaryReceived(std::function<void(const uint8_t*, size_t)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_file_bin_cb = std::move(callback);
    }
    void SetOnSignalingMessage(std::function<void(const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_signaling_cb = std::move(callback);
    }
    void SetOnConnected(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_connected_cb = std::move(callback);
    }
    void SetOnDisconnected(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_on_disconnected_cb = std::move(callback);
    }

    bool IsVideoTrackOpen() {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        return g_video_track && g_video_track->isOpen();
    }

    bool IsDataChannelOpen() {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        return g_data_channel && g_data_channel->isOpen();
    }

    bool IsFileChannelOpen() {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        return g_file_channel && g_file_channel->isOpen();
    }

    size_t GetFileBufferedAmount() {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_file_channel && g_file_channel->isOpen()) return g_file_channel->bufferedAmount();
        return 0;
    }

    bool SendVideoFrame(const uint8_t* annexb_data, size_t size, uint64_t timestamp_us) {
        if (!annexb_data || size == 0) return false;

        std::shared_ptr<rtc::Track> track;
        std::shared_ptr<rtc::RtpPacketizationConfig> rtp_cfg;
        std::shared_ptr<rtc::RtcpSrReporter> sr_reporter;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            track = g_video_track;
            rtp_cfg = g_rtp_config;
            sr_reporter = g_sr_reporter;
        }
        if (!track || !track->isOpen() || !rtp_cfg) return false;

        // Converte tempo real (us) para relogio RTP 90 kHz
        double elapsed_s = static_cast<double>(timestamp_us) / 1000000.0;
        rtp_cfg->timestamp = rtp_cfg->startTimestamp + rtp_cfg->secondsToTimestamp(elapsed_s);

        if (sr_reporter) {
            uint32_t diff = rtp_cfg->timestamp - sr_reporter->lastReportedTimestamp();
            if (rtp_cfg->timestampToSeconds(diff) >= 1.0) {
                sr_reporter->setNeedsToReport();
            }
        }

        try {
            return track->send(reinterpret_cast<const std::byte*>(annexb_data), size);
        } catch (const std::exception& e) {
            std::cerr << "[WEBRTC ERRO] Falha ao enviar frame RTP: " << e.what() << std::endl;
            return false;
        }
    }

    void RequestKeyframe() {
        std::shared_ptr<rtc::Track> track;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            track = g_video_track;
        }
        if (track && track->isOpen()) {
            try { track->requestKeyframe(); } catch (...) {}
        }
        // Fallback rapido garantido via DataChannel de controle
        SendDataMessage(json({ {"action", "request_keyframe"} }).dump());
    }

    void SendDataMessage(const std::string& json_data) {
        std::shared_ptr<rtc::DataChannel> dc;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            dc = g_data_channel;
        }
        if (dc && dc->isOpen()) {
            try { dc->send(json_data); } catch (...) {}
        }
    }

    bool SendFileText(const std::string& json_data) {
        std::shared_ptr<rtc::DataChannel> fc;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            fc = g_file_channel;
        }
        if (fc && fc->isOpen()) {
            try { return fc->send(json_data); } catch (...) {}
        }
        return false;
    }

    bool SendFileBinary(const uint8_t* data, size_t size) {
        if (!data || size == 0) return false;
        std::shared_ptr<rtc::DataChannel> fc;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            fc = g_file_channel;
        }
        if (fc && fc->isOpen()) {
            try {
                return fc->send(reinterpret_cast<const std::byte*>(data), size);
            } catch (...) {}
        }
        return false;
    }

    void ProcessSignalingMessage(const std::string& message) {
        std::shared_ptr<rtc::PeerConnection> pc;
        Role role;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            pc = g_pc;
            role = g_role;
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
        std::shared_ptr<rtc::Track> track;
        std::shared_ptr<rtc::DataChannel> dc;
        std::shared_ptr<rtc::DataChannel> fc;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            pc.swap(g_pc);
            track.swap(g_video_track);
            dc.swap(g_data_channel);
            fc.swap(g_file_channel);
            g_rtp_config.reset();
            g_sr_reporter.reset();
        }
        if (track) { try { track->close(); } catch (...) {} }
        if (dc) { try { dc->close(); } catch (...) {} }
        if (fc) { try { fc->close(); } catch (...) {} }
        if (pc) { try { pc->close(); } catch (...) {} }
        g_depacketizer.Reset();
    }
}
