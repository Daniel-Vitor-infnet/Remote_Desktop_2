#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace signaling_server {
    bool Start(int port = 9314);
    void Stop();
    bool IsRunning();
    int GetPort();
    size_t GetConnectedHostsCount();
    std::vector<std::string> GetLocalIPv4Addresses();
}
