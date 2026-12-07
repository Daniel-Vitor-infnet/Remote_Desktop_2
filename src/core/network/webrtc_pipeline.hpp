#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <functional>

namespace webrtc_pipeline {
    enum class Role { HOST, ADMIN };

    bool Initialize(Role role, const std::string& stun_server = "stun:stun.l.google.com:19302");

    // Video callbacks / control (SRTP H.264 over UDP, zero SCTP head-of-line blocking)
    void SetOnVideoPacketReceived(std::function<void(const uint8_t* data, size_t size, uint32_t rtp_ts, bool is_keyframe)> callback);
    void SetOnKeyframeRequested(std::function<void()> callback);
    void SetOnVideoChannelOpen(std::function<void()> callback);

    // Control / input DataChannel callbacks
    void SetOnDataReceived(std::function<void(const std::string& json_data)> callback);
    void SetOnFileTextReceived(std::function<void(const std::string& json_data)> callback);
    void SetOnFileBinaryReceived(std::function<void(const uint8_t* data, size_t size)> callback);
    void SetOnSignalingMessage(std::function<void(const std::string& json_msg)> callback);
    void SetOnConnected(std::function<void()> callback);
    void SetOnDisconnected(std::function<void()> callback);

    bool IsVideoTrackOpen();
    bool IsDataChannelOpen();
    bool IsFileChannelOpen();
    size_t GetFileBufferedAmount();

    // Envia um frame H.264 Annex-B com timestamp real em microssegundos (convertido para 90 kHz RTP)
    bool SendVideoFrame(const uint8_t* annexb_data, size_t size, uint64_t timestamp_us);
    // Solicita keyframe (RTCP PLI + sinalizacao rapida pelo input_channel)
    void RequestKeyframe();
    // Envia comando JSON no input_channel
    void SendDataMessage(const std::string& json_data);
    // Envia comandos e chunks binarios no file_channel dedicado (com QoS independente do video)
    bool SendFileText(const std::string& json_data);
    bool SendFileBinary(const uint8_t* data, size_t size);

    void StartConnection();
    void ProcessSignalingMessage(const std::string& message);
    void Shutdown();
}
