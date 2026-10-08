#include "webrtc_pipeline.hpp"
#include <rtc/rtc.hpp>
#include <iostream>
#include <memory>
#include <variant>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace webrtc_pipeline {

    std::shared_ptr<rtc::PeerConnection> peer_connection;
    std::shared_ptr<rtc::DataChannel> data_channel;
    std::shared_ptr<rtc::DataChannel> video_channel; // Substituimos o rtc::Track pelo DataChannel!

    std::function<void(const uint8_t*, size_t)> on_video_callback;
    std::function<void(const std::string&)> on_data_callback;
    std::function<void(const std::string&)> on_signaling_callback;
    std::function<void()> on_connected_callback;

    Role current_role;

    bool Initialize(Role role, const std::string& stun_server) {
        current_role = role;
        rtc::InitLogger(rtc::LogLevel::Fatal);

        std::cout << "[WEBRTC DEBUG] Inicializando Motor P2P..." << std::endl;

        rtc::Configuration config;
        config.iceServers.emplace_back(stun_server);
        config.disableAutoNegotiation = false;

        peer_connection = std::make_shared<rtc::PeerConnection>(config);

        peer_connection->onStateChange([](rtc::PeerConnection::State state) {
            std::cout << "[WEBRTC DEBUG] Estado alterado para: " << state << std::endl;
            if (state == rtc::PeerConnection::State::Connected) {
                std::cout << ">>> [WEBRTC VITORIA] TUNEL UDP P2P ESTABELECIDO! <<<" << std::endl;
                if (on_connected_callback) on_connected_callback();
            }
        });

        peer_connection->onLocalDescription([](rtc::Description description) {
            std::cout << "[WEBRTC DEBUG] Gerando Convite SDP (" << description.typeString() << ")" << std::endl;
            json msg = { {"type", description.typeString()}, {"sdp", std::string(description)} };
            if (on_signaling_callback) on_signaling_callback(msg.dump());
        });

        peer_connection->onLocalCandidate([](rtc::Candidate candidate) {
            std::cout << "[WEBRTC DEBUG] Rota ICE encontrada e despachada." << std::endl;
            json msg = { {"type", "candidate"}, {"candidate", std::string(candidate)}, {"mid", candidate.mid()} };
            if (on_signaling_callback) on_signaling_callback(msg.dump());
        });

        if (role == Role::ADMIN) {
            std::cout << "[WEBRTC DEBUG] Papel: ADMIN. Criando Canais..." << std::endl;
            
            // 1. Canal do Mouse (Confiável)
            rtc::DataChannelInit dc_init;
            dc_init.reliability.type = rtc::Reliability::Type::Reliable;
            data_channel = peer_connection->createDataChannel("input_channel", dc_init);
            data_channel->onMessage([](std::variant<rtc::binary, std::string> msg) {
                if (std::holds_alternative<std::string>(msg)) {
                    if (on_data_callback) on_data_callback(std::get<std::string>(msg));
                }
            });

            // 2. Canal de Vídeo (Não confiável / Latência Zero UDP) - Fim do Erro E0304!
            rtc::DataChannelInit video_init;
            video_init.reliability.type = rtc::Reliability::Type::Rexmit;
            video_init.reliability.rexmit = 0;
            video_init.reliability.unordered = true;
            video_channel = peer_connection->createDataChannel("video_channel", video_init);
            
            video_channel->onMessage([](std::variant<rtc::binary, std::string> msg) {
                if (std::holds_alternative<rtc::binary>(msg)) {
                    auto& bin = std::get<rtc::binary>(msg);
                    static int pkt_count = 0;
                    if(pkt_count < 5) { std::cout << "[WEBRTC DEBUG] Pacote de Video recebido: " << bin.size() << " bytes." << std::endl; pkt_count++; }
                    if (on_video_callback) on_video_callback(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
                }
            });
        } 
        else {
            std::cout << "[WEBRTC DEBUG] Papel: HOST. Aguardando canais do Admin..." << std::endl;
            peer_connection->onDataChannel([](std::shared_ptr<rtc::DataChannel> dc) {
                std::cout << "[WEBRTC DEBUG] Canal recebido pelo HOST: " << dc->label() << std::endl;
                if (dc->label() == "input_channel") {
                    data_channel = dc;
                    data_channel->onMessage([](std::variant<rtc::binary, std::string> msg) {
                        if (std::holds_alternative<std::string>(msg)) {
                            if (on_data_callback) on_data_callback(std::get<std::string>(msg));
                        }
                    });
                } else if (dc->label() == "video_channel") {
                    video_channel = dc;
                    std::cout << "[WEBRTC DEBUG] Canal de video vinculado com sucesso!" << std::endl;
                }
            });
        }
        return true;
    }

    void StartConnection() {
        std::cout << "[WEBRTC DEBUG] StartConnection invocado." << std::endl;
        if (current_role == Role::ADMIN && peer_connection) peer_connection->setLocalDescription();
    }

    void SetOnVideoPacketReceived(std::function<void(const uint8_t*, size_t)> callback) { on_video_callback = callback; }
    void SetOnDataReceived(std::function<void(const std::string&)> callback) { on_data_callback = callback; }
    void SetOnSignalingMessage(std::function<void(const std::string&)> callback) { on_signaling_callback = callback; }
    void SetOnConnected(std::function<void()> callback) { on_connected_callback = callback; }

    void SendVideoPacket(const uint8_t* data, size_t size) {
        if (video_channel && video_channel->isOpen()) {
            rtc::binary bin(reinterpret_cast<const std::byte*>(data), reinterpret_cast<const std::byte*>(data) + size);
            video_channel->send(bin);
        }
    }

    void SendDataMessage(const std::string& json_data) {
        if (data_channel && data_channel->isOpen()) data_channel->send(json_data);
    }

    void ProcessSignalingMessage(const std::string& message) {
        if (!peer_connection) return;
        try {
            json msg = json::parse(message);
            std::string type = msg.value("type", "");
            std::cout << "[WEBRTC DEBUG] Sinalizacao processada: " << type << std::endl;

            if (type == "offer" || type == "answer") {
                peer_connection->setRemoteDescription(rtc::Description(msg.value("sdp", ""), type));
                if (type == "offer" && current_role == Role::HOST) peer_connection->setLocalDescription();
            } 
            else if (type == "candidate") {
                peer_connection->addRemoteCandidate(rtc::Candidate(msg.value("candidate", ""), msg.value("mid", "")));
            }
        } catch (...) {}
    }

    void Shutdown() {
        std::cout << "[WEBRTC DEBUG] Desligando rede P2P..." << std::endl;
        if (peer_connection) peer_connection->close();
        peer_connection.reset(); video_channel.reset(); data_channel.reset();
    }
}