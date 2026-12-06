#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <functional>

namespace webrtc_pipeline {
    enum class Role { HOST, ADMIN };

    bool Initialize(Role role, const std::string& stun_server = "stun:stun.l.google.com:19302");

    void SetOnVideoPacketReceived(std::function<void(const uint8_t* data, size_t size)> callback);
    void SetOnDataReceived(std::function<void(const std::string& json_data)> callback);
    void SetOnSignalingMessage(std::function<void(const std::string& json_msg)> callback);
    void SetOnConnected(std::function<void()> callback);
    void SetOnDisconnected(std::function<void()> callback);
    void SetOnVideoChannelOpen(std::function<void()> callback);

    bool IsVideoChannelOpen();
    size_t GetVideoBufferedAmount();

    void SendVideoPacket(const uint8_t* data, size_t size);
    void SendDataMessage(const std::string& json_data);

    void StartConnection();
    void ProcessSignalingMessage(const std::string& message);
    void Shutdown();
}
