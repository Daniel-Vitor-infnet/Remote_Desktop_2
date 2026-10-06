#include "webrtc_pipeline.hpp"
#include <rtc/rtc.hpp>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace webrtc_pipeline {

    std::shared_ptr<rtc::PeerConnection> peer_connection;
    std::shared_ptr<rtc::DataChannel> data_channel;
    std::shared_ptr<rtc::Track> video_track;

    std::function<void(const uint8_t*, size_t)> on_video_callback;
    std::function<void(const std::string&)> on_data_callback;
    std::function<void(const std::string&)> on_signaling_callback;
    std::function<void()> on_connected_callback;

    Role current_role;

    bool Initialize(Role role, const std::string& stun_server) {
        current_role = role;
        rtc::InitLogger(rtc::LogLevel::Fatal); // Silencia logs desnecessários

        rtc::Configuration config;
        config.iceServers.emplace_back(stun_server);
        config.disableAutoNegotiation = false;

        peer_connection = std::make_shared<rtc::PeerConnection>(config);

        peer_connection->onStateChange([](rtc::PeerConnection::State state) {
            if (state == rtc::PeerConnection::State::Connected) {
                std::cout << "[WEBRTC] Conexao P2P (UDP) estabelecida! Latencia Zero Ativa." << std::endl;
                if (on_connected_callback) on_connected_callback();
            }
        });

        peer_connection->onLocalDescription([](rtc::Description description) {
            json msg = { {"type", description.typeString()}, {"sdp", std::string(description)} };
            if (on_signaling_callback) on_signaling_callback(msg.dump());
        });

        peer_connection->onLocalCandidate([](rtc::Candidate candidate) {
            json msg = { {"type", "candidate"}, {"candidate", std::string(candidate)}, {"mid", candidate.mid()} };
            if (on_signaling_callback) on_signaling_callback(msg.dump());
        });

        if (role == Role::ADMIN) {
            rtc::DataChannelInit dc_init;
            dc_init.reliability.type = rtc::Reliability::Type::Reliable;
            data_channel = peer_connection->createDataChannel("input_channel", dc_init);
            
            data_channel->onMessage([](rtc::binary msg) {}, [](std::string msg) {
                if (on_data_callback) on_data_callback(msg);
            });

            peer_connection->onTrack([](std::shared_ptr<rtc::Track> track) {
                video_track = track;
                video_track->onMessage([](rtc::binary message) {
                    if (on_video_callback) on_video_callback(reinterpret_cast<const uint8_t*>(message.data()), message.size());
                });
            });
        } 
        else {
            peer_connection->onDataChannel([](std::shared_ptr<rtc::DataChannel> dc) {
                data_channel = dc;
                data_channel->onMessage([](rtc::binary msg) {}, [](std::string msg) {
                    if (on_data_callback) on_data_callback(msg);
                });
            });
            
            rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
            media.addH264Codec(96);
            video_track = peer_connection->addTrack(media);
        }
        return true;
    }

    void StartConnection() {
        if (current_role == Role::ADMIN && peer_connection) peer_connection->setLocalDescription();
    }

    void SetOnVideoPacketReceived(std::function<void(const uint8_t*, size_t)> callback) { on_video_callback = callback; }
    void SetOnDataReceived(std::function<void(const std::string&)> callback) { on_data_callback = callback; }
    void SetOnSignalingMessage(std::function<void(const std::string&)> callback) { on_signaling_callback = callback; }
    void SetOnConnected(std::function<void()> callback) { on_connected_callback = callback; }

    void SendVideoPacket(const uint8_t* data, size_t size) {
        if (video_track && video_track->isOpen()) video_track->send(reinterpret_cast<const std::byte*>(data), size);
    }

    void SendDataMessage(const std::string& json_data) {
        if (data_channel && data_channel->isOpen()) data_channel->send(json_data);
    }

    void ProcessSignalingMessage(const std::string& message) {
        if (!peer_connection) return;
        try {
            json msg = json::parse(message);
            std::string type = msg.value("type", "");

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
        if (peer_connection) peer_connection->close();
        peer_connection.reset(); video_track.reset(); data_channel.reset();
    }
}