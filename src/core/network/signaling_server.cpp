#include "signaling_server.hpp"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <ixwebsocket/IXWebSocketServer.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>

using json = nlohmann::json;

namespace signaling_server {

    namespace {
        struct HostRecord {
            std::weak_ptr<ix::WebSocket> ws;
            std::string conn_id;
            std::string id;
            std::string pc_name;
            std::string user_name;
            std::string resolution;
            std::string ip;
        };

        struct ViewerRecord {
            std::weak_ptr<ix::WebSocket> ws;
            std::string target_pin;
        };

        std::mutex g_srv_mutex;
        std::unique_ptr<ix::WebSocketServer> g_server;
        std::atomic<bool> g_running{ false };
        int g_port = 9314;

        std::map<std::string, HostRecord> g_hosts;       // pin -> HostRecord
        std::map<std::string, std::string> g_conn_to_pin; // conn_id -> pin (para hosts)
        std::map<std::string, ViewerRecord> g_viewers;   // conn_id -> ViewerRecord

        void SendJsonSafe(const std::weak_ptr<ix::WebSocket>& wws, const std::string& payload) {
            if (auto ws = wws.lock()) {
                try { ws->sendText(payload); } catch (...) {}
            }
        }

        json BuildHostsListLocked() {
            std::set<std::string> busy_ids;
            for (const auto& kv : g_viewers) {
                if (!kv.second.target_pin.empty()) busy_ids.insert(kv.second.target_pin);
            }
            json arr = json::array();
            std::vector<HostRecord> sorted;
            sorted.reserve(g_hosts.size());
            for (const auto& kv : g_hosts) sorted.push_back(kv.second);
            std::sort(sorted.begin(), sorted.end(), [](const HostRecord& a, const HostRecord& b) {
                return a.pc_name < b.pc_name;
            });
            for (const auto& h : sorted) {
                arr.push_back({
                    {"id", h.id},
                    {"pc_name", h.pc_name},
                    {"user_name", h.user_name},
                    {"resolution", h.resolution},
                    {"ip", h.ip},
                    {"busy", busy_ids.count(h.id) > 0}
                });
            }
            return arr;
        }
    }

    bool Start(int port) {
        Stop();

        auto srv = std::make_unique<ix::WebSocketServer>(port, "0.0.0.0");
        srv->disablePerMessageDeflate();

        srv->setOnConnectionCallback([](std::weak_ptr<ix::WebSocket> wws, std::shared_ptr<ix::ConnectionState> state) {
            const std::string conn_id = state->getId();
            const std::string remote_ip = state->getRemoteIp();

            auto ws = wws.lock();
            if (!ws) return;

            ws->setOnMessageCallback([wws, conn_id, remote_ip](const ix::WebSocketMessagePtr& msg) {
                if (msg->type == ix::WebSocketMessageType::Message && !msg->binary) {
                    try {
                        json data = json::parse(msg->str);
                        std::string tipo = data.value("type", "");

                        if (tipo == "register_host") {
                            std::string pin = data.value("hardware_id", "");
                            bool valid = (pin.size() == 9) && std::all_of(pin.begin(), pin.end(), ::isdigit);
                            if (!valid) {
                                SendJsonSafe(wws, json({ {"type", "error"}, {"msg", "ID invalido."} }).dump());
                                return;
                            }
                            HostRecord rec;
                            rec.ws = wws;
                            rec.conn_id = conn_id;
                            rec.id = pin;
                            rec.pc_name = data.value("pc_name", "PC");
                            if (rec.pc_name.empty()) rec.pc_name = "PC";
                            rec.user_name = data.value("user_name", "");
                            rec.resolution = data.value("resolution", "");
                            rec.ip = remote_ip;

                            {
                                std::lock_guard<std::mutex> lock(g_srv_mutex);
                                g_hosts[pin] = rec;
                                g_conn_to_pin[conn_id] = pin;
                            }
                            SendJsonSafe(wws, json({ {"type", "handshake"}, {"id", pin} }).dump());
                        } else if (tipo == "list_hosts") {
                            json resp;
                            {
                                std::lock_guard<std::mutex> lock(g_srv_mutex);
                                resp = { {"type", "hosts_list"}, {"hosts", BuildHostsListLocked()} };
                            }
                            SendJsonSafe(wws, resp.dump());
                        } else if (tipo == "connect") {
                            std::string target_id = data.value("target_id", "");
                            std::weak_ptr<ix::WebSocket> host_ws;
                            std::weak_ptr<ix::WebSocket> prev_host_ws;
                            bool host_had_viewer = false;
                            bool found = false;

                            {
                                std::lock_guard<std::mutex> lock(g_srv_mutex);
                                auto it = g_hosts.find(target_id);
                                if (it != g_hosts.end()) {
                                    found = true;
                                    host_ws = it->second.ws;

                                    auto vit = g_viewers.find(conn_id);
                                    if (vit != g_viewers.end()) {
                                        if (vit->second.target_pin != target_id) {
                                            auto ph = g_hosts.find(vit->second.target_pin);
                                            if (ph != g_hosts.end()) prev_host_ws = ph->second.ws;
                                        } else {
                                            host_had_viewer = true;
                                        }
                                    }
                                    // Desvincula qualquer outro viewer antigo preso nesse mesmo Host
                                    for (auto oit = g_viewers.begin(); oit != g_viewers.end(); ) {
                                        if (oit->first != conn_id && oit->second.target_pin == target_id) {
                                            host_had_viewer = true;
                                            oit = g_viewers.erase(oit);
                                        } else {
                                            ++oit;
                                        }
                                    }
                                    g_viewers[conn_id] = { wws, target_id };
                                }
                            }

                            if (!prev_host_ws.expired()) {
                                SendJsonSafe(prev_host_ws, json({ {"type", "peer_disconnected"} }).dump());
                            }
                            if (found) {
                                if (host_had_viewer) {
                                    SendJsonSafe(host_ws, json({ {"type", "peer_disconnected"} }).dump());
                                }
                                SendJsonSafe(host_ws, json({ {"type", "connected_by_viewer"} }).dump());
                                SendJsonSafe(wws, json({ {"type", "connect_success"} }).dump());
                            } else {
                                SendJsonSafe(wws, json({ {"type", "error"}, {"msg", "Host offline."} }).dump());
                            }
                        } else if (tipo == "disconnect") {
                            std::weak_ptr<ix::WebSocket> host_ws;
                            {
                                std::lock_guard<std::mutex> lock(g_srv_mutex);
                                auto vit = g_viewers.find(conn_id);
                                if (vit != g_viewers.end()) {
                                    auto hit = g_hosts.find(vit->second.target_pin);
                                    if (hit != g_hosts.end()) host_ws = hit->second.ws;
                                    g_viewers.erase(vit);
                                }
                            }
                            if (!host_ws.expired()) {
                                SendJsonSafe(host_ws, json({ {"type", "peer_disconnected"} }).dump());
                            }
                            SendJsonSafe(wws, json({ {"type", "disconnected"} }).dump());
                        } else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                            std::weak_ptr<ix::WebSocket> dest_ws;
                            {
                                std::lock_guard<std::mutex> lock(g_srv_mutex);
                                auto vit = g_viewers.find(conn_id);
                                if (vit != g_viewers.end()) {
                                    auto hit = g_hosts.find(vit->second.target_pin);
                                    if (hit != g_hosts.end()) dest_ws = hit->second.ws;
                                } else {
                                    auto pit = g_conn_to_pin.find(conn_id);
                                    if (pit != g_conn_to_pin.end()) {
                                        for (const auto& vkv : g_viewers) {
                                            if (vkv.second.target_pin == pit->second) {
                                                dest_ws = vkv.second.ws;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                            SendJsonSafe(dest_ws, msg->str);
                        }
                    } catch (...) {}
                } else if (msg->type == ix::WebSocketMessageType::Close) {
                    std::weak_ptr<ix::WebSocket> notify_host_ws;
                    {
                        std::lock_guard<std::mutex> lock(g_srv_mutex);
                        auto vit = g_viewers.find(conn_id);
                        if (vit != g_viewers.end()) {
                            auto hit = g_hosts.find(vit->second.target_pin);
                            if (hit != g_hosts.end()) notify_host_ws = hit->second.ws;
                            g_viewers.erase(vit);
                        }
                        auto pit = g_conn_to_pin.find(conn_id);
                        if (pit != g_conn_to_pin.end()) {
                            auto hit = g_hosts.find(pit->second);
                            if (hit != g_hosts.end() && hit->second.conn_id == conn_id) {
                                g_hosts.erase(hit);
                            }
                            g_conn_to_pin.erase(pit);
                        }
                    }
                    if (!notify_host_ws.expired()) {
                        SendJsonSafe(notify_host_ws, json({ {"type", "peer_disconnected"} }).dump());
                    }
                }
            });
        });

        auto res = srv->listen();
        if (!res.first) {
            std::cerr << "[SIGNALING] Falha ao abrir porta " << port << ": " << res.second << std::endl;
            return false;
        }
        srv->start();

        {
            std::lock_guard<std::mutex> lock(g_srv_mutex);
            g_server = std::move(srv);
            g_port = port;
            g_running = true;
        }
        std::cout << "[SIGNALING] Servidor embutido iniciado na porta " << port << std::endl;
        return true;
    }

    void Stop() {
        std::unique_ptr<ix::WebSocketServer> old_srv;
        {
            std::lock_guard<std::mutex> lock(g_srv_mutex);
            old_srv.swap(g_server);
            g_running = false;
            g_hosts.clear();
            g_conn_to_pin.clear();
            g_viewers.clear();
        }
        if (old_srv) {
            old_srv->stop();
        }
    }

    bool IsRunning() {
        return g_running.load();
    }

    int GetPort() {
        std::lock_guard<std::mutex> lock(g_srv_mutex);
        return g_port;
    }

    size_t GetConnectedHostsCount() {
        std::lock_guard<std::mutex> lock(g_srv_mutex);
        return g_hosts.size();
    }

    std::vector<std::string> GetLocalIPv4Addresses() {
        std::vector<std::string> ips;
        ULONG bufLen = 15000;
        std::vector<uint8_t> buf(bufLen);
        auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        DWORD ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                         nullptr, addrs, &bufLen);
        if (ret == ERROR_BUFFER_OVERFLOW) {
            buf.resize(bufLen);
            addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
            ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                       nullptr, addrs, &bufLen);
        }
        if (ret == NO_ERROR) {
            for (auto* a = addrs; a; a = a->Next) {
                if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                    if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                        char ipStr[INET_ADDRSTRLEN] = {};
                        auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                        if (inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr))) {
                            std::string s(ipStr);
                            if (s.rfind("169.254.", 0) != 0) ips.push_back(s);
                        }
                    }
                }
            }
        }
        return ips;
    }
}
