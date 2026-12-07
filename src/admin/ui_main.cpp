#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <thread>
#include <algorithm>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>

#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>

#include "../core/network/webrtc_pipeline.hpp"
#include "../core/network/signaling_server.hpp"
#include "file_manager_ui.hpp"

// Shaders HLSL pre-compilados (SM 4.0) - Catmull-Rom Y/U/V + CAS + BT.709 Full/Limited + 4:4:4/4:2:0
#include "shaders/vs_quad_bc.h"
#include "shaders/ps_yuv420_bc.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {
    enum class AppState { DASHBOARD, CONNECTING, CONNECTED };
    enum class DashboardTab { ONLINE = 0, CONTACTS = 1, MANUAL = 2 };

    struct EncodedFrame {
        std::vector<uint8_t> data;
        uint32_t rtp_ts = 0;
        bool is_keyframe = false;
    };

    struct DecodedFrame {
        uint64_t seq = 0;
        UINT width = 0;
        UINT height = 0;
        UINT chromaW = 0;
        UINT chromaH = 0;
        bool isFullRange = true;
        bool is444 = false;
        double dec_ms = 0.0;
        size_t encoded_bytes = 0;
        std::vector<uint8_t> planeY;
        std::vector<uint8_t> planeU;
        std::vector<uint8_t> planeV;
    };

    struct HostEntry {
        std::string id;
        std::string pc_name;
        std::string user_name;
        std::string resolution;
        std::string ip;
        bool busy = false;
    };

    struct SavedContact {
        std::string id;
        std::string alias;
        std::string last_pc_name;
        std::string last_ip;
    };

    struct alignas(16) RenderParamsCB {
        float texelW;
        float texelH;
        float sharpenStrength;
        float isFullRange;
        float videoW;
        float videoH;
        float useBicubic;
        float _pad0;
        float chromaW;
        float chromaH;
        float chromaTexelW;
        float chromaTexelH;
    };

    HWND g_hWnd = nullptr;
    HHOOK g_kbdHook = nullptr;
    std::atomic<bool> g_running{ true };
    std::atomic<AppState> g_app_state{ AppState::DASHBOARD };
    std::atomic<bool> g_reset_decoder{ false };
    DashboardTab g_active_tab = DashboardTab::ONLINE;

    // DirectX 11
    ID3D11Device* g_pDevice = nullptr;
    ID3D11DeviceContext* g_pContext = nullptr;
    IDXGISwapChain* g_pSwapChain = nullptr;
    ID3D11RenderTargetView* g_pRTV = nullptr;
    ID3D11VertexShader* g_pVS = nullptr;
    ID3D11PixelShader* g_pPS = nullptr;
    ID3D11Buffer* g_pParamsCB = nullptr;
    ID3D11SamplerState* g_pSampler = nullptr;
    ID3D11RasterizerState* g_pRasterizer = nullptr;

    ID3D11Texture2D* g_pTexY = nullptr;
    ID3D11Texture2D* g_pTexU = nullptr;
    ID3D11Texture2D* g_pTexV = nullptr;
    ID3D11ShaderResourceView* g_pSrvY = nullptr;
    ID3D11ShaderResourceView* g_pSrvU = nullptr;
    ID3D11ShaderResourceView* g_pSrvV = nullptr;

    UINT g_texW = 0, g_texH = 0, g_texCW = 0, g_texCH = 0;
    UINT g_winW = 1380, g_winH = 840;
    bool g_resize_pending = false;
    bool g_allow_tearing = false;
    UINT g_pendingW = 1380, g_pendingH = 840;

    ImFont* g_fontRegular = nullptr;
    ImFont* g_fontTitle = nullptr;
    ImFont* g_fontSmall = nullptr;

    // Controles visuais, de teclado e Modo Game
    bool g_scale_1to1 = false;          // F9
    bool g_sharpen_enabled = true;      // F10
    bool g_bicubic_enabled = true;
    bool g_isFullscreen = false;        // F11
    bool g_capture_sys_keys = true;     // Captura Alt+Tab, Win, Ctrl+Esc, Alt+F4, PrintScreen!
    bool g_game_mouse_mode = false;     // F8: Raw Input relativo + ClipCursor + oculta cursor local (jogos 3D!)
    bool g_hide_local_cursor = false;   // Oculta cursor local do Windows mesmo fora do modo relativo
    bool g_mouse_over_video = false;
    WINDOWPLACEMENT g_prevPlacement = { sizeof(g_prevPlacement) };
    RECT g_targetRect = { 0, 46, 1380, 840 };
    int g_quality_idx = 0; // 0 = Game 60 FPS, 1 = Ultra 4:4:4, 2 = Alta 4:2:0, 3 = Batata (Leve)

    // Forma do cursor sincronizada
    std::mutex g_cursor_mutex;
    std::string g_remote_cursor_shape = "arrow";

    // Gerenciador de Arquivos (Local <-> Remoto)
    admin_files::AdminFileManager g_file_mgr;

    // Servidor Embutido (porta local)
    int g_local_srv_port = 9314;
    std::vector<std::string> g_local_ips;

    // Fila Rede -> Decode
    std::mutex g_enc_mutex;
    std::condition_variable g_enc_cv;
    std::deque<EncodedFrame> g_enc_queue;
    std::thread g_decode_thread;
    std::thread g_bg_thread;

    // Slot Decode -> Render
    std::mutex g_dec_mutex;
    DecodedFrame g_latest_frame;
    uint64_t g_last_rendered_seq = 0;
    bool g_has_video_frame = false;

    // Telemetria
    std::atomic<double> g_rtt_ms{ -1.0 };
    double g_fps = 0.0;
    double g_mbps = 0.0;
    double g_last_dec_ms = 0.0;
    UINT g_cur_vid_w = 0, g_cur_vid_h = 0, g_cur_cw = 0, g_cur_ch = 0;
    bool g_cur_full_range = true;

    std::mutex g_info_mutex;
    std::string g_host_encoder = "...";
    std::string g_host_chroma = "";
    std::vector<std::string> g_host_resolutions;
    std::string g_connected_pin;
    std::string g_connected_name;
    std::string g_status_banner;
    std::string g_host_status_msg;

    // Rede / Sinalizacao
    ix::WebSocket g_webSocket;
    std::string g_server_url = "ws://192.168.20.110:9314";
    char g_server_input[256] = "ws://192.168.20.110:9314";
    char g_pin_input[32] = "";
    std::string g_cli_pin;
    bool g_cli_list_only = false;
    bool g_keep_console = false;
    bool g_cli_start_server = false;

    std::mutex g_ws_mutex;
    std::condition_variable g_ws_cv;
    bool g_ws_open = false;
    bool g_hosts_list_ready = false;
    std::vector<HostEntry> g_online_hosts;

    // Contatos salvos
    std::map<std::string, SavedContact> g_contacts;
    char g_alias_buf[128] = "";
    std::string g_alias_modal_pin;
    std::string g_alias_modal_pc;
    std::string g_alias_modal_ip;
    bool g_open_alias_modal = false;
}

fs::path GetExecutableDir() {
    WCHAR buffer[MAX_PATH] = {};
    GetModuleFileNameW(NULL, buffer, MAX_PATH);
    return fs::path(buffer).parent_path();
}

void AtivarDpiAwarenessCompativel() {
    using FnSetDpiCtx = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        auto fn = reinterpret_cast<FnSetDpiCtx>(GetProcAddress(hUser32, "SetProcessDpiAwarenessContext"));
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) return;
    }
    SetProcessDPIAware();
}

void AtivarBarraTituloEscuraWin11(HWND hwnd) {
    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
}

std::string FormatarPinBonito(const std::string& pin) {
    if (pin.size() == 9) return pin.substr(0, 3) + " " + pin.substr(3, 3) + " " + pin.substr(6, 3);
    return pin;
}

void CarregarContatos() {
    fs::path path = GetExecutableDir() / "contacts.json";
    if (!fs::exists(path)) return;
    try {
        std::ifstream f(path);
        json arr = json::parse(f);
        if (arr.is_array()) {
            for (const auto& item : arr) {
                SavedContact c;
                c.id = item.value("id", "");
                c.alias = item.value("alias", "");
                c.last_pc_name = item.value("last_pc_name", "");
                c.last_ip = item.value("last_ip", "");
                if (!c.id.empty()) g_contacts[c.id] = c;
            }
        }
    } catch (...) {}
}

void SalvarContatos() {
    fs::path path = GetExecutableDir() / "contacts.json";
    try {
        json arr = json::array();
        for (const auto& kv : g_contacts) {
            arr.push_back({
                {"id", kv.second.id}, {"alias", kv.second.alias},
                {"last_pc_name", kv.second.last_pc_name}, {"last_ip", kv.second.last_ip}
            });
        }
        std::ofstream f(path);
        f << arr.dump(2);
    } catch (...) {}
}

void CarregarConfiguracao(int argc, char* argv[]) {
    std::vector<fs::path> candidates = {
        GetExecutableDir() / "config.json",
        fs::current_path() / "config.json"
    };
    for (const auto& path : candidates) {
        if (fs::exists(path)) {
            try {
                std::ifstream f(path);
                json cfg = json::parse(f);
                auto& net = cfg.at("remote_noob_config").at("network");
                std::string ip = net.value("signaling_server_ip", "192.168.20.110");
                int port = net.value("signaling_server_port", 9314);
                g_local_srv_port = port;
                g_server_url = "ws://" + ip + ":" + std::to_string(port);
                break;
            } catch (...) {}
        }
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--server" && i + 1 < argc) g_server_url = argv[++i];
        else if (arg == "--pin" && i + 1 < argc) g_cli_pin = argv[++i];
        else if (arg == "--port" && i + 1 < argc) g_local_srv_port = std::stoi(argv[++i]);
        else if (arg == "--list") g_cli_list_only = true;
        else if (arg == "--console") g_keep_console = true;
        else if (arg == "--start-server") g_cli_start_server = true;
    }
    strncpy_s(g_server_input, g_server_url.c_str(), sizeof(g_server_input) - 1);
}

void PedirListaHosts() {
    if (g_webSocket.getReadyState() == ix::ReadyState::Open) {
        g_webSocket.send(json({ {"type", "list_hosts"} }).dump());
    }
}

void ReconectarWebSocketPara(const std::string& url) {
    g_server_url = url;
    strncpy_s(g_server_input, g_server_url.c_str(), sizeof(g_server_input) - 1);
    g_webSocket.stop();
    g_webSocket.setUrl(g_server_url);
    g_webSocket.start();
}

void LigarDesligarServidorEmbutido() {
    if (signaling_server::IsRunning()) {
        signaling_server::Stop();
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_status_banner = "Servidor embutido desligado.";
    } else {
        if (signaling_server::Start(g_local_srv_port)) {
            g_local_ips = signaling_server::GetLocalIPv4Addresses();
            std::string localUrl = "ws://127.0.0.1:" + std::to_string(g_local_srv_port);
            ReconectarWebSocketPara(localUrl);
            std::lock_guard<std::mutex> lock(g_info_mutex);
            g_status_banner = "Servidor local ativo na porta " + std::to_string(g_local_srv_port) + "!";
        } else {
            std::lock_guard<std::mutex> lock(g_info_mutex);
            g_status_banner = "Erro ao abrir porta " + std::to_string(g_local_srv_port) + " (verifique se server.py ja esta rodando).";
        }
    }
}

void EnviarQualidadeAoHost(int idx) {
    g_quality_idx = idx;
    const char* mode = "game_60";
    if (idx == 1) mode = "ultra_444";
    else if (idx == 2) mode = "high";
    else if (idx == 3) mode = "potato";
    webrtc_pipeline::SendDataMessage(json({ {"action", "set_quality"}, {"mode", mode} }).dump());
}

void EnviarResolucaoAoHost(int w, int h) {
    webrtc_pipeline::SendDataMessage(json({ {"action", "set_resolution"}, {"width", w}, {"height", h} }).dump());
}

void EnviarTeclaRemota(int vk, int scan, bool extended, bool down) {
    webrtc_pipeline::SendDataMessage(json({
        {"action", "key_event"},
        {"vk", vk},
        {"scan", scan},
        {"extended", extended},
        {"down", down}
    }).dump());
}

void EnviarComboTeclas(const std::vector<std::pair<int, bool>>& teclas) {
    for (const auto& t : teclas) EnviarTeclaRemota(t.first, 0, t.second, true);
    Sleep(20);
    for (auto it = teclas.rbegin(); it != teclas.rend(); ++it) EnviarTeclaRemota(it->first, 0, it->second, false);
}

void ConectarAoHost(const std::string& pin, const std::string& display_name = "") {
    if (pin.empty() || g_webSocket.getReadyState() != ix::ReadyState::Open) return;

    webrtc_pipeline::Shutdown();
    g_file_mgr.ResetSession();
    {
        std::lock_guard<std::mutex> lock(g_enc_mutex);
        g_enc_queue.clear();
    }
    g_reset_decoder = true;
    g_has_video_frame = false;
    g_rtt_ms = -1.0;

    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_connected_pin = pin;
        g_connected_name = display_name.empty() ? ("PIN " + FormatarPinBonito(pin)) : display_name;
        g_host_encoder = "conectando...";
        g_host_chroma = "";
        g_host_resolutions.clear();
        g_status_banner = "";
        g_host_status_msg = "";
    }
    {
        std::lock_guard<std::mutex> lock(g_cursor_mutex);
        g_remote_cursor_shape = "arrow";
    }

    g_app_state = AppState::CONNECTING;
    g_webSocket.send(json({ {"type", "connect"}, {"target_id", pin} }).dump());
}

void AtivarModoMouseGame(HWND hwnd, bool enable) {
    if (g_game_mouse_mode == enable) return;
    g_game_mouse_mode = enable;

    RAWINPUTDEVICE rid = {};
    rid.usUsagePage = 0x01; // Generic Desktop Controls
    rid.usUsage = 0x02;     // Mouse
    if (enable && hwnd) {
        rid.dwFlags = 0;
        rid.hwndTarget = hwnd;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));

        POINT tl = { g_targetRect.left, g_targetRect.top };
        POINT br = { g_targetRect.right, g_targetRect.bottom };
        ClientToScreen(hwnd, &tl);
        ClientToScreen(hwnd, &br);
        RECT clip = { tl.x + 2, tl.y + 2, std::max(tl.x + 10, br.x - 2), std::max(tl.y + 10, br.y - 2) };
        ClipCursor(&clip);
        SetCursor(NULL);
        g_file_mgr.AddToast("Mouse Game ATIVO (Raw 3D sem cursor duplo). Aperte F8 ou Pause para soltar!", false, true);
    } else {
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = nullptr;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
        ClipCursor(nullptr);
    }
}

void DesconectarSessaoAtual(const std::string& reason = "") {
    AtivarModoMouseGame(g_hWnd, false);
    if (g_webSocket.getReadyState() == ix::ReadyState::Open && g_app_state != AppState::DASHBOARD) {
        webrtc_pipeline::SendDataMessage(json({ {"action", "release_all_keys"} }).dump());
        g_webSocket.send(json({ {"type", "disconnect"} }).dump());
    }
    g_file_mgr.ResetSession();
    webrtc_pipeline::Shutdown();
    {
        std::lock_guard<std::mutex> lock(g_enc_mutex);
        g_enc_queue.clear();
    }
    g_reset_decoder = true;
    g_has_video_frame = false;
    g_rtt_ms = -1.0;
    g_app_state = AppState::DASHBOARD;
    g_mouse_over_video = false;

    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_host_status_msg = "";
        if (!reason.empty()) g_status_banner = reason;
    }
    PedirListaHosts();
}

void AlternarTelaCheia(HWND hwnd) {
    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    if (!g_isFullscreen) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetWindowPlacement(hwnd, &g_prevPlacement) &&
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_isFullscreen = true;
        }
    } else {
        SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd, &g_prevPlacement);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_isFullscreen = false;
    }
}

bool PontoDentroDoVideo(int x, int y) {
    return x >= g_targetRect.left && x < g_targetRect.right &&
           y >= g_targetRect.top && y < g_targetRect.bottom;
}

bool CalcularCoordRelativaVideo(int x, int y, float& out_x_rel, float& out_y_rel) {
    int w = g_targetRect.right - g_targetRect.left;
    int h = g_targetRect.bottom - g_targetRect.top;
    if (w <= 0 || h <= 0) return false;
    out_x_rel = std::clamp(static_cast<float>(x - g_targetRect.left) / static_cast<float>(w), 0.0f, 1.0f);
    out_y_rel = std::clamp(static_cast<float>(y - g_targetRect.top) / static_cast<float>(h), 0.0f, 1.0f);
    return true;
}

void EnviarComandoMouseWebRTC(int x, int y) {
    static auto last_move = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_move).count() < 4) return;
    last_move = now;

    float x_rel = 0.0f, y_rel = 0.0f;
    if (!CalcularCoordRelativaVideo(x, y, x_rel, y_rel)) return;
    webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_move"}, {"x_rel", x_rel}, {"y_rel", y_rel} }).dump());
}

void EnviarCliqueMouseWebRTC(const char* action, const char* button, int x, int y) {
    float x_rel = 0.0f, y_rel = 0.0f;
    if (CalcularCoordRelativaVideo(x, y, x_rel, y_rel)) {
        webrtc_pipeline::SendDataMessage(json({
            {"action", action}, {"button", button}, {"x_rel", x_rel}, {"y_rel", y_rel}
        }).dump());
    } else {
        webrtc_pipeline::SendDataMessage(json({ {"action", action}, {"button", button} }).dump());
    }
}

ImGuiMouseCursor MapearFormaCursorImGui(const std::string& shape) {
    if (shape == "hidden")   return ImGuiMouseCursor_None;
    if (shape == "ibeam")    return ImGuiMouseCursor_TextInput;
    if (shape == "hand")     return ImGuiMouseCursor_Hand;
    if (shape == "sizewe")   return ImGuiMouseCursor_ResizeEW;
    if (shape == "sizens")   return ImGuiMouseCursor_ResizeNS;
    if (shape == "sizenwse") return ImGuiMouseCursor_ResizeNWSE;
    if (shape == "sizenesw") return ImGuiMouseCursor_ResizeNESW;
    if (shape == "sizeall")  return ImGuiMouseCursor_ResizeAll;
    if (shape == "no")       return ImGuiMouseCursor_NotAllowed;
    return ImGuiMouseCursor_Arrow;
}

// Low-Level Keyboard Hook: captura Alt+Tab, Win, Ctrl+Esc, Alt+F4, PrintScreen, Ctrl+C/V e tudo pro PC remoto!
LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_app_state == AppState::CONNECTED &&
        g_hWnd && GetForegroundWindow() == g_hWnd) {
        bool imgui_typing = (ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput);
        if (!imgui_typing && !g_file_mgr.visible) {
            auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
            bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            bool up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            if (down || up) {
                int vk = static_cast<int>(kb->vkCode);

                // F8 alterna Mouse Game (Raw Input 3D) mesmo com hook ativo
                if (vk == VK_F8 && down) {
                    PostMessage(g_hWnd, WM_APP + 2, 0, 0);
                    return 1;
                }
                if (vk == VK_F8 && up) return 1;

                if (vk == VK_PAUSE && down) {
                    if (g_game_mouse_mode) {
                        PostMessage(g_hWnd, WM_APP + 3, 0, 0);
                        g_file_mgr.AddToast("Mouse Game liberado (tecla Pause).");
                    } else if (g_capture_sys_keys) {
                        g_capture_sys_keys = false;
                        webrtc_pipeline::SendDataMessage(json({ {"action", "release_all_keys"} }).dump());
                        g_file_mgr.AddToast("Captura de teclas do sistema DESATIVADA (tecla Pause).");
                    }
                    return 1;
                }

                if (g_capture_sys_keys) {
                    if (vk == VK_F9 || vk == VK_F10 || vk == VK_F11) {
                        return CallNextHookEx(g_kbdHook, nCode, wParam, lParam);
                    }
                    bool extended = (kb->flags & LLKHF_EXTENDED) != 0;
                    EnviarTeclaRemota(vk, static_cast<int>(kb->scanCode), extended, down);
                    return 1; // Bloqueia no Windows local -> vai 100% para o PC remoto!
                }
            }
        }
    }
    return CallNextHookEx(g_kbdHook, nCode, wParam, lParam);
}

void LiberarTexturasYUV() {
    if (g_pSrvY) { g_pSrvY->Release(); g_pSrvY = nullptr; }
    if (g_pSrvU) { g_pSrvU->Release(); g_pSrvU = nullptr; }
    if (g_pSrvV) { g_pSrvV->Release(); g_pSrvV = nullptr; }
    if (g_pTexY) { g_pTexY->Release(); g_pTexY = nullptr; }
    if (g_pTexU) { g_pTexU->Release(); g_pTexU = nullptr; }
    if (g_pTexV) { g_pTexV->Release(); g_pTexV = nullptr; }
    g_texW = g_texH = g_texCW = g_texCH = 0;
}

bool CriarTexturasYUV(UINT w, UINT h, UINT cw, UINT ch) {
    LiberarTexturasYUV();
    if (!g_pDevice || w == 0 || h == 0 || cw == 0 || ch == 0) return false;

    auto make_plane = [&](UINT pw, UINT ph, ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv) -> bool {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = pw; desc.Height = ph;
        desc.MipLevels = 1; desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_pDevice->CreateTexture2D(&desc, nullptr, tex))) return false;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = DXGI_FORMAT_R8_UNORM;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        return SUCCEEDED(g_pDevice->CreateShaderResourceView(*tex, &srvDesc, srv));
    };

    if (!make_plane(w, h, &g_pTexY, &g_pSrvY) ||
        !make_plane(cw, ch, &g_pTexU, &g_pSrvU) ||
        !make_plane(cw, ch, &g_pTexV, &g_pSrvV)) {
        LiberarTexturasYUV();
        return false;
    }
    g_texW = w; g_texH = h; g_texCW = cw; g_texCH = ch;
    return true;
}

bool RecriarRenderTarget() {
    if (g_pRTV) { g_pRTV->Release(); g_pRTV = nullptr; }
    if (!g_pSwapChain || !g_pDevice) return false;
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (FAILED(g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) return false;
    D3D11_TEXTURE2D_DESC bbDesc = {};
    pBackBuffer->GetDesc(&bbDesc);
    g_winW = bbDesc.Width; g_winH = bbDesc.Height;
    HRESULT hr = g_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_pRTV);
    pBackBuffer->Release();
    return SUCCEEDED(hr);
}

bool InicializarD3D11(HWND hwnd) {
    RECT rect;
    GetClientRect(hwnd, &rect);
    UINT width = std::max<UINT>(1, rect.right - rect.left);
    UINT height = std::max<UINT>(1, rect.bottom - rect.top);
    g_winW = width; g_winH = height;

    D3D_FEATURE_LEVEL featureLevels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL chosenLevel;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   featureLevels, 3, D3D11_SDK_VERSION,
                                   &g_pDevice, &chosenLevel, &g_pContext);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                               featureLevels, 3, D3D11_SDK_VERSION,
                               &g_pDevice, &chosenLevel, &g_pContext);
        if (FAILED(hr)) return false;
    }

    IDXGIDevice* pDxgiDevice = nullptr;
    IDXGIAdapter* pDxgiAdapter = nullptr;
    g_pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);

    IDXGIFactory2* pFactory2 = nullptr;
    if (SUCCEEDED(pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pFactory2)) && pFactory2) {
        IDXGIFactory5* pFactory5 = nullptr;
        if (SUCCEEDED(pFactory2->QueryInterface(__uuidof(IDXGIFactory5), (void**)&pFactory5)) && pFactory5) {
            BOOL allowTearing = FALSE;
            if (SUCCEEDED(pFactory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
                g_allow_tearing = (allowTearing == TRUE);
            }
            pFactory5->Release();
        }

        DXGI_SWAP_CHAIN_DESC1 sd1 = {};
        sd1.Width = width; sd1.Height = height;
        sd1.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd1.SampleDesc.Count = 1;
        sd1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd1.BufferCount = 2;
        sd1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd1.Flags = g_allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        IDXGISwapChain1* sc1 = nullptr;
        hr = pFactory2->CreateSwapChainForHwnd(g_pDevice, hwnd, &sd1, nullptr, nullptr, &sc1);
        if (FAILED(hr)) {
            g_allow_tearing = false;
            sd1.Flags = 0;
            sd1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            hr = pFactory2->CreateSwapChainForHwnd(g_pDevice, hwnd, &sd1, nullptr, nullptr, &sc1);
        }
        if (SUCCEEDED(hr) && sc1) g_pSwapChain = sc1;
        pFactory2->Release();
    }
    if (!g_pSwapChain) {
        IDXGIFactory* pFactory = nullptr;
        if (SUCCEEDED(pDxgiAdapter->GetParent(__uuidof(IDXGIFactory), (void**)&pFactory)) && pFactory) {
            DXGI_SWAP_CHAIN_DESC sd = {};
            sd.BufferCount = 2;
            sd.BufferDesc.Width = width; sd.BufferDesc.Height = height;
            sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.OutputWindow = hwnd;
            sd.SampleDesc.Count = 1;
            sd.Windowed = TRUE;
            sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            pFactory->CreateSwapChain(g_pDevice, &sd, &g_pSwapChain);
            pFactory->Release();
        }
    }
    pDxgiAdapter->Release();
    pDxgiDevice->Release();

    if (!g_pSwapChain || !RecriarRenderTarget()) return false;
    if (FAILED(g_pDevice->CreateVertexShader(g_vsQuadBytecode, sizeof(g_vsQuadBytecode), nullptr, &g_pVS)) ||
        FAILED(g_pDevice->CreatePixelShader(g_psYuv420Bytecode, sizeof(g_psYuv420Bytecode), nullptr, &g_pPS))) {
        return false;
    }

    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth = sizeof(RenderParamsCB);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_pDevice->CreateBuffer(&cbDesc, nullptr, &g_pParamsCB);

    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    g_pDevice->CreateSamplerState(&sampDesc, &g_pSampler);

    D3D11_RASTERIZER_DESC rastDesc = {};
    rastDesc.FillMode = D3D11_FILL_SOLID;
    rastDesc.CullMode = D3D11_CULL_NONE;
    g_pDevice->CreateRasterizerState(&rastDesc, &g_pRasterizer);

    return true;
}

void UploadPlanoCompacto(ID3D11Texture2D* tex, const uint8_t* src, UINT w, UINT h) {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(g_pContext->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        if (mapped.RowPitch == w) {
            std::memcpy(mapped.pData, src, static_cast<size_t>(w) * h);
        } else {
            uint8_t* dst = reinterpret_cast<uint8_t*>(mapped.pData);
            for (UINT y = 0; y < h; ++y) std::memcpy(dst + y * mapped.RowPitch, src + static_cast<size_t>(y) * w, w);
        }
        g_pContext->Unmap(tex, 0);
    }
}

void OnVideoFrameFromNetwork(const uint8_t* data, size_t size, uint32_t rtp_ts, bool is_keyframe) {
    if (!data || size == 0 || !g_running || g_app_state == AppState::DASHBOARD) return;

    EncodedFrame f;
    f.data.assign(data, data + size);
    f.rtp_ts = rtp_ts;
    f.is_keyframe = is_keyframe;

    {
        std::lock_guard<std::mutex> lock(g_enc_mutex);
        while (g_enc_queue.size() >= 2) {
            if (!g_enc_queue.front().is_keyframe || is_keyframe) g_enc_queue.pop_front();
            else break;
        }
        g_enc_queue.push_back(std::move(f));
    }
    g_enc_cv.notify_one();
}

void DecodeThreadLoop() {
    timeBeginPeriod(1);
    struct Guard { ~Guard() { timeEndPeriod(1); } } guard;

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) return;

    auto abrir_decoder = [&]() -> AVCodecContext* {
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        // FF_THREAD_SLICE com 4 threads: decodifica os 4 slices do Host em paralelo com 0 frames de latencia extra!
        ctx->thread_count = std::min(4, std::max(2, static_cast<int>(std::thread::hardware_concurrency())));
        ctx->thread_type = FF_THREAD_SLICE;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            return nullptr;
        }
        return ctx;
    };

    AVCodecContext* dec = abrir_decoder();
    if (!dec) return;

    AVFrame* frame = av_frame_alloc();
    AVFrame* convFrame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws = nullptr;
    int sws_w = 0, sws_h = 0, sws_fmt = AV_PIX_FMT_NONE;

    // Buffers reutilizaveis (zero malloc/free de 3 MB por frame!)
    std::vector<uint8_t> yBuf, uBuf, vBuf;

    uint64_t frame_seq = 0;
    bool got_first_keyframe = false;
    auto last_pli = std::chrono::steady_clock::now() - std::chrono::seconds(2);

    while (g_running) {
        if (g_reset_decoder.exchange(false)) {
            avcodec_free_context(&dec);
            dec = abrir_decoder();
            got_first_keyframe = false;
        }

        EncodedFrame item;
        {
            std::unique_lock<std::mutex> lock(g_enc_mutex);
            g_enc_cv.wait_for(lock, std::chrono::milliseconds(40), []() {
                return !g_enc_queue.empty() || !g_running || g_reset_decoder.load();
            });
            if (!g_running) break;
            if (g_enc_queue.empty()) continue;
            item = std::move(g_enc_queue.front());
            g_enc_queue.pop_front();
        }

        if (!got_first_keyframe) {
            if (!item.is_keyframe) {
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_pli).count() >= 250) {
                    webrtc_pipeline::RequestKeyframe();
                    last_pli = now;
                }
                continue;
            }
            got_first_keyframe = true;
        }

        auto t0 = std::chrono::steady_clock::now();
        if (av_new_packet(pkt, static_cast<int>(item.data.size())) < 0) continue;
        std::memcpy(pkt->data, item.data.data(), item.data.size());

        int rc = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (rc < 0) {
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_pli).count() >= 250) {
                webrtc_pipeline::RequestKeyframe();
                last_pli = now;
            }
            continue;
        }

        while (avcodec_receive_frame(dec, frame) == 0) {
            double dec_ms = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0).count() / 1000.0;

            UINT fW = static_cast<UINT>(frame->width);
            UINT fH = static_cast<UINT>(frame->height);
            if (fW == 0 || fH == 0) continue;

            bool is444 = (frame->format == AV_PIX_FMT_YUV444P || frame->format == AV_PIX_FMT_YUVJ444P);
            bool is420 = (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P);
            bool isFullRange = (frame->color_range == AVCOL_RANGE_JPEG ||
                                frame->format == AV_PIX_FMT_YUVJ420P ||
                                frame->format == AV_PIX_FMT_YUVJ444P ||
                                dec->color_range == AVCOL_RANGE_JPEG);

            AVFrame* srcF = frame;
            if (!is444 && !is420) {
                // Se NVENC enviou GBRP (RGB planar 4:4:4), converte preservando YUV444P Full Range!
                bool keep444 = (frame->format == AV_PIX_FMT_GBRP);
                AVPixelFormat dstFmt = keep444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;
                if (!sws || sws_w != static_cast<int>(fW) || sws_h != static_cast<int>(fH) || sws_fmt != frame->format) {
                    if (sws) sws_freeContext(sws);
                    sws = sws_getContext(fW, fH, static_cast<AVPixelFormat>(frame->format),
                                         fW, fH, dstFmt, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                    if (sws && keep444) {
                        const int* tbl = sws_getCoefficients(SWS_CS_ITU709);
                        sws_setColorspaceDetails(sws, tbl, 1, tbl, 1, 0, 1 << 16, 1 << 16);
                    }
                    av_frame_unref(convFrame);
                    convFrame->format = dstFmt;
                    convFrame->width = fW; convFrame->height = fH;
                    av_frame_get_buffer(convFrame, 32);
                    sws_w = fW; sws_h = fH; sws_fmt = frame->format;
                }
                sws_scale(sws, frame->data, frame->linesize, 0, fH, convFrame->data, convFrame->linesize);
                srcF = convFrame;
                is444 = keep444;
                if (keep444) isFullRange = true;
            }

            UINT cW = is444 ? fW : std::max<UINT>(1, (fW + 1) / 2);
            UINT cH = is444 ? fH : std::max<UINT>(1, (fH + 1) / 2);

            const size_t yBytes = static_cast<size_t>(fW) * fH;
            const size_t cBytes = static_cast<size_t>(cW) * cH;
            if (yBuf.size() != yBytes) yBuf.resize(yBytes);
            if (uBuf.size() != cBytes) uBuf.resize(cBytes);
            if (vBuf.size() != cBytes) vBuf.resize(cBytes);

            if (srcF->linesize[0] == static_cast<int>(fW)) {
                std::memcpy(yBuf.data(), srcF->data[0], yBytes);
            } else {
                for (UINT y = 0; y < fH; ++y)
                    std::memcpy(yBuf.data() + static_cast<size_t>(y) * fW, srcF->data[0] + y * srcF->linesize[0], fW);
            }
            if (srcF->linesize[1] == static_cast<int>(cW) && srcF->linesize[2] == static_cast<int>(cW)) {
                std::memcpy(uBuf.data(), srcF->data[1], cBytes);
                std::memcpy(vBuf.data(), srcF->data[2], cBytes);
            } else {
                for (UINT y = 0; y < cH; ++y) {
                    std::memcpy(uBuf.data() + static_cast<size_t>(y) * cW, srcF->data[1] + y * srcF->linesize[1], cW);
                    std::memcpy(vBuf.data() + static_cast<size_t>(y) * cW, srcF->data[2] + y * srcF->linesize[2], cW);
                }
            }

            {
                std::lock_guard<std::mutex> lock(g_dec_mutex);
                g_latest_frame.seq = ++frame_seq;
                g_latest_frame.width = fW;
                g_latest_frame.height = fH;
                g_latest_frame.chromaW = cW;
                g_latest_frame.chromaH = cH;
                g_latest_frame.isFullRange = isFullRange;
                g_latest_frame.is444 = is444;
                g_latest_frame.dec_ms = dec_ms;
                g_latest_frame.encoded_bytes = item.data.size();
                g_latest_frame.planeY.swap(yBuf);
                g_latest_frame.planeU.swap(uBuf);
                g_latest_frame.planeV.swap(vBuf);
            }
            if (g_hWnd) PostMessage(g_hWnd, WM_APP + 1, 0, 0);

            if (frame_seq <= 5 || frame_seq % 300 == 0) {
                std::cout << "[ADMIN] Frame #" << frame_seq << " (" << fW << "x" << fH
                          << (is444 ? " 4:4:4" : " 4:2:0")
                          << (isFullRange ? " Full" : " Lim")
                          << " | dec: " << dec_ms << " ms)" << std::endl;
            }
        }
    }

    if (sws) sws_freeContext(sws);
    av_frame_free(&convFrame);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
}

void BackgroundThreadLoop() {
    auto last_list_tp = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    while (g_running) {
        if (g_app_state == AppState::CONNECTED && webrtc_pipeline::IsDataChannelOpen()) {
            int64_t ts = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            webrtc_pipeline::SendDataMessage(json({ {"action", "ping"}, {"ts", ts} }).dump());
        } else if (g_app_state == AppState::DASHBOARD) {
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_list_tp).count() >= 2000) {
                PedirListaHosts();
                last_list_tp = now;
            }
        }
        for (int i = 0; i < 10 && g_running; ++i) Sleep(50);
    }
}

void ConfigurarTemaModernoImGui() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 10.0f;
    s.ChildRounding = 12.0f;
    s.FrameRounding = 8.0f;
    s.PopupRounding = 10.0f;
    s.ScrollbarRounding = 8.0f;
    s.GrabRounding = 8.0f;
    s.FramePadding = ImVec2(11, 7);
    s.ItemSpacing = ImVec2(10, 9);
    s.WindowPadding = ImVec2(16, 14);
    s.ChildBorderSize = 1.0f;

    auto& c = s.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.063f, 0.071f, 0.094f, 1.00f);
    c[ImGuiCol_ChildBg]          = ImVec4(0.094f, 0.106f, 0.141f, 1.00f);
    c[ImGuiCol_PopupBg]          = ImVec4(0.094f, 0.106f, 0.141f, 0.98f);
    c[ImGuiCol_Border]           = ImVec4(0.180f, 0.208f, 0.275f, 0.65f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.125f, 0.141f, 0.188f, 1.00f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.165f, 0.188f, 0.251f, 1.00f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.200f, 0.231f, 0.310f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.180f, 0.486f, 0.965f, 1.00f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.263f, 0.569f, 1.000f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.133f, 0.400f, 0.850f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.180f, 0.486f, 0.965f, 0.28f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.180f, 0.486f, 0.965f, 0.45f);
    c[ImGuiCol_Text]             = ImVec4(0.937f, 0.949f, 0.973f, 1.00f);
    c[ImGuiCol_TextDisabled]     = ImVec4(0.510f, 0.553f, 0.643f, 1.00f);
    c[ImGuiCol_Separator]        = ImVec4(0.180f, 0.208f, 0.275f, 0.60f);

    ImGuiIO& io = ImGui::GetIO();
    const char* fReg = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char* fSemi = "C:\\Windows\\Fonts\\seguisb.ttf";
    if (fs::exists(fReg)) {
        g_fontRegular = io.Fonts->AddFontFromFileTTF(fReg, 16.0f);
        g_fontSmall   = io.Fonts->AddFontFromFileTTF(fReg, 14.0f);
    }
    if (fs::exists(fSemi)) {
        g_fontTitle = io.Fonts->AddFontFromFileTTF(fSemi, 20.0f);
    }
}

void DesenharIconeMonitorVetorial(ImDrawList* dl, ImVec2 pos, float sz, ImU32 colAccent, bool online) {
    ImVec2 p1 = pos;
    ImVec2 p2 = ImVec2(pos.x + sz, pos.y + sz * 0.72f);
    dl->AddRectFilled(p1, p2, IM_COL32(22, 28, 42, 255), 5.0f);
    dl->AddRect(p1, p2, colAccent, 5.0f, 0, 2.0f);
    dl->AddRectFilled(ImVec2(p1.x + 4, p1.y + 4), ImVec2(p2.x - 4, p2.y - 4),
                      online ? IM_COL32(36, 94, 184, 140) : IM_COL32(55, 62, 78, 120), 3.0f);
    float cx = (p1.x + p2.x) * 0.5f;
    dl->AddLine(ImVec2(cx, p2.y), ImVec2(cx, pos.y + sz * 0.90f), colAccent, 2.5f);
    dl->AddLine(ImVec2(cx - sz * 0.22f, pos.y + sz * 0.92f), ImVec2(cx + sz * 0.22f, pos.y + sz * 0.92f), colAccent, 2.5f);
    dl->AddCircleFilled(ImVec2(p2.x - 2, p1.y + 2), 4.5f,
                        online ? IM_COL32(52, 224, 118, 255) : IM_COL32(120, 130, 150, 255));
}

void DesenharDashboardModernoImGui() {
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(static_cast<float>(g_winW), static_cast<float>(g_winH)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##MainDashboard", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar();

    bool ws_online = false;
    std::vector<HostEntry> hosts_copy;
    {
        std::lock_guard<std::mutex> lock(g_ws_mutex);
        ws_online = g_ws_open;
        hosts_copy = g_online_hosts;
    }

    const float sidebarW = 264.0f;

    // =================== SIDEBAR ESQUERDA ===================
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.075f, 0.086f, 0.114f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 18));
    ImGui::BeginChild("##Sidebar", ImVec2(sidebarW, static_cast<float>(g_winH)), true);

    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        dl->AddRectFilledMultiColor(p, ImVec2(p.x + 36, p.y + 36),
                                    IM_COL32(46, 124, 246, 255), IM_COL32(34, 197, 244, 255),
                                    IM_COL32(28, 140, 220, 255), IM_COL32(30, 80, 200, 255));
        dl->AddRect(ImVec2(p.x + 7, p.y + 9), ImVec2(p.x + 29, p.y + 24), IM_COL32(255, 255, 255, 240), 2.5f, 0, 2.0f);
        dl->AddLine(ImVec2(p.x + 13, p.y + 28), ImVec2(p.x + 23, p.y + 28), IM_COL32(255, 255, 255, 240), 2.0f);

        ImGui::SetCursorPos(ImVec2(62, 16));
        if (g_fontTitle) ImGui::PushFont(g_fontTitle);
        ImGui::TextUnformatted("Remote Noob");
        if (g_fontTitle) ImGui::PopFont();
        ImGui::SetCursorPos(ImVec2(62, 38));
        if (g_fontSmall) ImGui::PushFont(g_fontSmall);
        ImGui::TextColored(ImVec4(0.35f, 0.72f, 1.0f, 1.0f), "PRO ENGINE v5 | 60 FPS");
        if (g_fontSmall) ImGui::PopFont();
    }

    ImGui::SetCursorPosY(76);
    ImGui::Separator();
    ImGui::Spacing();

    auto NavButton = [&](const char* label, int badgeCount, DashboardTab tab) {
        bool active = (g_active_tab == tab);
        ImGui::PushStyleColor(ImGuiCol_Button, active ? ImVec4(0.180f, 0.486f, 0.965f, 0.24f) : ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.180f, 0.486f, 0.965f, 0.16f));
        ImGui::PushStyleColor(ImGuiCol_Text, active ? ImVec4(0.45f, 0.80f, 1.0f, 1.0f) : ImVec4(0.80f, 0.84f, 0.90f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.05f, 0.5f));
        char full[96];
        if (badgeCount >= 0) snprintf(full, sizeof(full), "%s  (%d)", label, badgeCount);
        else snprintf(full, sizeof(full), "%s", label);
        if (ImGui::Button(full, ImVec2(-1, 40))) g_active_tab = tab;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);
    };

    NavButton("Dispositivos Online", static_cast<int>(hosts_copy.size()), DashboardTab::ONLINE);
    NavButton("Contatos Salvos", static_cast<int>(g_contacts.size()), DashboardTab::CONTACTS);
    NavButton("Conexao por PIN", -1, DashboardTab::MANUAL);

    // Rodape da Sidebar: Servidor Embutido (Ligar / Desligar) + Conexao WebSocket
    float footerH = 240.0f;
    float curY = ImGui::GetCursorPosY();
    float targetY = static_cast<float>(g_winH) - footerH - 18.0f;
    if (targetY > curY) ImGui::SetCursorPosY(targetY);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.105f, 0.118f, 0.158f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
    ImGui::BeginChild("##ServerCard", ImVec2(-1, footerH), true);

    bool srvOn = signaling_server::IsRunning();
    ImGui::TextDisabled("SERVIDOR EMBUTIDO (SEM PYTHON)");
    if (srvOn) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.20f, 0.22f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.88f, 0.26f, 0.28f, 1.0f));
        if (ImGui::Button("Desligar Servidor Local", ImVec2(-1, 34))) LigarDesligarServidorEmbutido();
        ImGui::PopStyleColor(2);
        if (g_fontSmall) ImGui::PushFont(g_fontSmall);
        std::string ipTxt = g_local_ips.empty() ? "127.0.0.1" : g_local_ips[0];
        ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "[ON] %s:%d", ipTxt.c_str(), g_local_srv_port);
        if (g_fontSmall) ImGui::PopFont();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.62f, 0.34f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18f, 0.74f, 0.40f, 1.0f));
        if (ImGui::Button("Ligar Servidor Local", ImVec2(-1, 34))) LigarDesligarServidorEmbutido();
        ImGui::PopStyleColor(2);
        if (g_fontSmall) ImGui::PushFont(g_fontSmall);
        ImGui::TextDisabled("[OFF] Porta %d parada", g_local_srv_port);
        if (g_fontSmall) ImGui::PopFont();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ws_online) ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "[CONECTADO] Sinalizacao");
    else           ImGui::TextColored(ImVec4(0.95f, 0.34f, 0.34f, 1.0f), "[OFFLINE] Sinalizacao");

    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##srv_in", g_server_input, sizeof(g_server_input));

    if (ImGui::Button("Conectar ao Endereco", ImVec2(-1, 30))) {
        ReconectarWebSocketPara(g_server_input);
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    // =================== AREA PRINCIPAL ===================
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.063f, 0.071f, 0.094f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26, 22));
    ImGui::BeginChild("##ContentArea", ImVec2(0, 0), false);

    {
        if (g_fontTitle) ImGui::PushFont(g_fontTitle);
        if (g_active_tab == DashboardTab::ONLINE)        ImGui::TextUnformatted("Dispositivos Online");
        else if (g_active_tab == DashboardTab::CONTACTS) ImGui::TextUnformatted("Contatos Salvos");
        else                                             ImGui::TextUnformatted("Conectar por PIN Manual");
        if (g_fontTitle) ImGui::PopFont();

        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 135.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.145f, 0.165f, 0.220f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.195f, 0.225f, 0.300f, 1.0f));
        if (ImGui::Button("Atualizar Lista", ImVec2(135, 34))) PedirListaHosts();
        ImGui::PopStyleColor(2);
    }

    std::string banner;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        banner = g_status_banner;
    }
    if (!banner.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s", banner.c_str());
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (g_active_tab == DashboardTab::ONLINE) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.094f, 0.106f, 0.141f, 1.0f));
        ImGui::BeginChild("##QuickPinBar", ImVec2(-1, 60), true, ImGuiWindowFlags_NoScrollbar);
        ImGui::SetCursorPosY(13);
        ImGui::TextDisabled("Acesso rapido:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(240.0f);
        bool enterPin = ImGui::InputTextWithHint("##qpin", "Digite o PIN de 9 digitos...",
                                                 g_pin_input, sizeof(g_pin_input),
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if ((ImGui::Button("Conectar PIN", ImVec2(125, 34)) || enterPin) && strlen(g_pin_input) > 0) {
            std::string p(g_pin_input);
            p.erase(std::remove_if(p.begin(), p.end(), ::isspace), p.end());
            ConectarAoHost(p);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Spacing();

        if (hosts_copy.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled(ws_online
                ? "Nenhum computador Host online no momento.\nExecute remote_noob.exe no PC desejado e ele aparecera aqui automaticamente."
                : "Clique em 'Ligar Servidor Local' na barra lateral esquerda (ou informe o IP de um servidor externo).");
        } else {
            float areaW = ImGui::GetContentRegionAvail().x;
            int cols = std::max(1, static_cast<int>(areaW / 340.0f));
            float spacing = 16.0f;
            float cardW = (areaW - spacing * (cols - 1)) / cols;
            float cardH = 168.0f;

            for (size_t i = 0; i < hosts_copy.size(); ++i) {
                const auto& h = hosts_copy[i];
                if (i % cols != 0) ImGui::SameLine(0, spacing);

                ImGui::PushID(h.id.c_str());
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.098f, 0.112f, 0.152f, 1.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
                ImGui::BeginChild("##HostCard", ImVec2(cardW, cardH), true, ImGuiWindowFlags_NoScrollbar);

                auto it = g_contacts.find(h.id);
                std::string titulo = (it != g_contacts.end() && !it->second.alias.empty()) ? it->second.alias : h.pc_name;

                ImDrawList* dl = ImGui::GetWindowDrawList();
                DesenharIconeMonitorVetorial(dl, ImGui::GetCursorScreenPos(), 40.0f,
                                             h.busy ? IM_COL32(255, 175, 64, 255) : IM_COL32(62, 142, 255, 255), !h.busy);

                ImGui::SetCursorPos(ImVec2(68, 12));
                if (g_fontTitle) ImGui::PushFont(g_fontTitle);
                ImGui::TextUnformatted(titulo.c_str());
                if (g_fontTitle) ImGui::PopFont();

                ImGui::SetCursorPos(ImVec2(68, 36));
                if (g_fontSmall) ImGui::PushFont(g_fontSmall);
                ImGui::TextDisabled("%s%s%s | %s",
                                    h.pc_name.c_str(),
                                    h.user_name.empty() ? "" : " (",
                                    h.user_name.empty() ? "" : (h.user_name + ")").c_str(),
                                    h.resolution.empty() ? "Tela" : h.resolution.c_str());
                if (g_fontSmall) ImGui::PopFont();

                ImGui::SetCursorPosY(72);
                ImGui::Separator();
                ImGui::SetCursorPosY(82);
                ImGui::TextColored(ImVec4(0.45f, 0.78f, 1.0f, 1.0f), "PIN %s", FormatarPinBonito(h.id).c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("| %s", h.ip.c_str());
                ImGui::SameLine(cardW - 86.0f);
                if (h.busy) ImGui::TextColored(ImVec4(1.0f, 0.68f, 0.25f, 1.0f), "OCUPADO");
                else        ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "LIVRE");

                ImGui::SetCursorPosY(118);
                if (ImGui::Button("Conectar", ImVec2(cardW - 122.0f, 34))) {
                    auto& c = g_contacts[h.id];
                    c.id = h.id; c.last_pc_name = h.pc_name; c.last_ip = h.ip;
                    SalvarContatos();
                    ConectarAoHost(h.id, c.alias.empty() ? h.pc_name : c.alias);
                }
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.155f, 0.175f, 0.235f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.215f, 0.245f, 0.325f, 1.0f));
                if (ImGui::Button("Apelido", ImVec2(80, 34))) {
                    g_alias_modal_pin = h.id; g_alias_modal_pc = h.pc_name; g_alias_modal_ip = h.ip;
                    std::string cur = (it != g_contacts.end()) ? it->second.alias : "";
                    strncpy_s(g_alias_buf, cur.c_str(), sizeof(g_alias_buf) - 1);
                    g_open_alias_modal = true;
                }
                ImGui::PopStyleColor(2);

                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
    } else if (g_active_tab == DashboardTab::CONTACTS) {
        if (g_contacts.empty()) {
            ImGui::TextDisabled("Nenhum contato salvo ainda.");
        } else {
            float areaW = ImGui::GetContentRegionAvail().x;
            int cols = std::max(1, static_cast<int>(areaW / 340.0f));
            float spacing = 16.0f;
            float cardW = (areaW - spacing * (cols - 1)) / cols;
            std::string to_remove;
            size_t idx = 0;

            for (const auto& kv : g_contacts) {
                const auto& c = kv.second;
                bool is_on = std::any_of(hosts_copy.begin(), hosts_copy.end(),
                                         [&](const HostEntry& h) { return h.id == c.id; });
                if (idx % cols != 0) ImGui::SameLine(0, spacing);
                idx++;

                ImGui::PushID(("ct_" + c.id).c_str());
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.098f, 0.112f, 0.152f, 1.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
                ImGui::BeginChild("##ContactCard", ImVec2(cardW, 152), true, ImGuiWindowFlags_NoScrollbar);

                DesenharIconeMonitorVetorial(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), 38.0f,
                                             is_on ? IM_COL32(62, 142, 255, 255) : IM_COL32(90, 98, 118, 255), is_on);

                ImGui::SetCursorPos(ImVec2(66, 12));
                if (g_fontTitle) ImGui::PushFont(g_fontTitle);
                ImGui::TextUnformatted(c.alias.empty() ? c.last_pc_name.c_str() : c.alias.c_str());
                if (g_fontTitle) ImGui::PopFont();

                ImGui::SetCursorPos(ImVec2(66, 36));
                ImGui::TextDisabled("%s | PIN %s", c.last_pc_name.c_str(), FormatarPinBonito(c.id).c_str());

                ImGui::SetCursorPosY(68);
                if (is_on) ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "[ONLINE] %s", c.last_ip.c_str());
                else       ImGui::TextDisabled("[OFFLINE] ultimo IP: %s", c.last_ip.c_str());

                ImGui::SetCursorPosY(102);
                ImGui::BeginDisabled(!is_on);
                if (ImGui::Button("Conectar", ImVec2(cardW - 122.0f, 34))) {
                    ConectarAoHost(c.id, c.alias.empty() ? c.last_pc_name : c.alias);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.17f, 0.20f, 1.0f));
                if (ImGui::Button("Remover", ImVec2(80, 34))) to_remove = c.id;
                ImGui::PopStyleColor();

                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
            if (!to_remove.empty()) {
                g_contacts.erase(to_remove);
                SalvarContatos();
            }
        }
    } else {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.098f, 0.112f, 0.152f, 1.0f));
        ImGui::BeginChild("##ManualCard", ImVec2(480, 180), true);
        ImGui::Text("Informe o PIN de 9 digitos exibido no remote_noob.exe:");
        ImGui::Spacing();
        ImGui::SetNextItemWidth(-1);
        bool enterPin = ImGui::InputTextWithHint("##manual_pin", "Ex: 743895735",
                                                 g_pin_input, sizeof(g_pin_input),
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::Spacing();
        if ((ImGui::Button("Conectar Agora", ImVec2(180, 38)) || enterPin) && strlen(g_pin_input) > 0) {
            std::string p(g_pin_input);
            p.erase(std::remove_if(p.begin(), p.end(), ::isspace), p.end());
            ConectarAoHost(p);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    if (g_open_alias_modal) { ImGui::OpenPopup("Definir Apelido"); g_open_alias_modal = false; }
    if (ImGui::BeginPopupModal("Definir Apelido", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Apelido para %s (PIN %s):", g_alias_modal_pc.c_str(), FormatarPinBonito(g_alias_modal_pin).c_str());
        ImGui::SetNextItemWidth(300);
        bool enterSave = ImGui::InputText("##alias_edit", g_alias_buf, sizeof(g_alias_buf), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::Spacing();
        if (ImGui::Button("Salvar", ImVec2(110, 34)) || enterSave) {
            auto& c = g_contacts[g_alias_modal_pin];
            c.id = g_alias_modal_pin; c.alias = g_alias_buf; c.last_pc_name = g_alias_modal_pc; c.last_ip = g_alias_modal_ip;
            SalvarContatos();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancelar", ImVec2(110, 34))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    ImGui::End();
}

void DesenharBarraSessaoImGui(float& out_toolbar_h) {
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(g_hWnd, &pt);
    static bool fs_bar_visible = false;
    if (g_isFullscreen) {
        if (pt.y <= 8) fs_bar_visible = true;
        else if (pt.y > 56 && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) fs_bar_visible = false;
        if (!fs_bar_visible) {
            out_toolbar_h = 0.0f;
            return;
        }
    }

    out_toolbar_h = 46.0f;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(static_cast<float>(g_winW), out_toolbar_h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10, 7));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.070f, 0.080f, 0.106f, g_isFullscreen ? 0.94f : 1.0f));

    ImGui::Begin("##SessionToolbar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar);

    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76f, 0.19f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90f, 0.25f, 0.28f, 1.0f));
    if (ImGui::Button("Desconectar", ImVec2(98, 32))) DesconectarSessaoAtual("Sessao encerrada.");
    ImGui::PopStyleColor(2);

    std::string cname, enc, chr;
    std::vector<std::string> res_list;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        cname = g_connected_name; enc = g_host_encoder; chr = g_host_chroma; res_list = g_host_resolutions;
    }

    ImGui::SameLine();
    // Qualidade ao vivo (Game 60 FPS, Ultra 4:4:4, Alta 4:2:0, Batata)
    const char* qItems[] = { "Game 60 FPS", "Ultra 4:4:4", "Alta 4:2:0", "Batata (Leve)" };
    ImGui::SetNextItemWidth(116.0f);
    int cur_q = g_quality_idx;
    if (ImGui::Combo("##qual", &cur_q, qItems, 4)) EnviarQualidadeAoHost(cur_q);

    // Resolucao remota
    if (!res_list.empty()) {
        ImGui::SameLine();
        char curResLabel[32];
        snprintf(curResLabel, sizeof(curResLabel), "%ux%u", g_cur_vid_w, g_cur_vid_h);
        ImGui::SetNextItemWidth(104.0f);
        if (ImGui::BeginCombo("##res_combo", g_cur_vid_w > 0 ? curResLabel : "Resolucao")) {
            if (ImGui::Selectable("Original (Restaurar)")) EnviarResolucaoAoHost(0, 0);
            ImGui::Separator();
            for (const auto& rstr : res_list) {
                if (ImGui::Selectable(rstr.c_str(), rstr == curResLabel)) {
                    int rw = 0, rh = 0;
                    if (sscanf_s(rstr.c_str(), "%dx%d", &rw, &rh) == 2 && rw >= 1024 && rh >= 720) {
                        EnviarResolucaoAoHost(rw, rh);
                    }
                }
            }
            ImGui::EndCombo();
        }
    }

    // Botao Teclas do Sistema (Alt+Tab, Win, Ctrl+Esc, etc.)
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, g_capture_sys_keys
        ? ImVec4(0.14f, 0.56f, 0.34f, 1.0f) : ImVec4(0.18f, 0.20f, 0.26f, 1.0f));
    if (ImGui::Button(g_capture_sys_keys ? "Teclas Sist: ON" : "Teclas Sist: OFF", ImVec2(124, 32))) {
        g_capture_sys_keys = !g_capture_sys_keys;
        if (!g_capture_sys_keys) webrtc_pipeline::SendDataMessage(json({ {"action", "release_all_keys"} }).dump());
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Quando ON, envia Alt+Tab, tecla Win, Ctrl+Esc, Alt+F4 e PrintScreen para o PC remoto.\n(Aperte Pause para soltar rapidamente)");
    }

    // Botao Mouse Game (Raw Input relativo 3D + oculta cursor duplo do Windows)
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, g_game_mouse_mode
        ? ImVec4(0.86f, 0.42f, 0.10f, 1.0f) : ImVec4(0.145f, 0.168f, 0.228f, 1.0f));
    if (ImGui::Button(g_game_mouse_mode ? "GameMouse:ON" : "GameMouse", ImVec2(104, 32))) {
        AtivarModoMouseGame(g_hWnd, !g_game_mouse_mode);
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Modo Mouse 3D para Jogos (Raw Input relativo sem borda e sem cursor duplo).\nAtalho rapido: F8 (Pause solta o mouse)");
    }

    // Menu de Atalhos especiais (Ctrl+Alt+Del, TaskMgr, Win+R, Win+D...)
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.145f, 0.168f, 0.228f, 1.0f));
    if (ImGui::Button("Atalhos", ImVec2(68, 32))) ImGui::OpenPopup("AtalhosPopup");
    if (ImGui::BeginPopup("AtalhosPopup")) {
        if (ImGui::MenuItem("Enviar Ctrl + Alt + Del")) {
            webrtc_pipeline::SendDataMessage(json({ {"action", "send_cad"} }).dump());
            g_file_mgr.AddToast("Comando Ctrl+Alt+Del / TaskMgr enviado.");
        }
        if (ImGui::MenuItem("Gerenciador de Tarefas (Ctrl+Shift+Esc)")) {
            webrtc_pipeline::SendDataMessage(json({ {"action", "open_taskmgr"} }).dump());
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Executar (Win + R)"))     EnviarComboTeclas({ {VK_LWIN, true}, {'R', false} });
        if (ImGui::MenuItem("Area de Trabalho (Win + D)")) EnviarComboTeclas({ {VK_LWIN, true}, {'D', false} });
        if (ImGui::MenuItem("Fechar Janela (Alt + F4)")) EnviarComboTeclas({ {VK_LMENU, false}, {VK_F4, false} });
        ImGui::Separator();
        ImGui::MenuItem("Ocultar Cursor Local (Evitar Cursor Duplo)", nullptr, &g_hide_local_cursor);
        ImGui::MenuItem("Clipboard Universal Auto (Ctrl+C/V)", nullptr, &g_file_mgr.clip_sync_enabled);
        ImGui::Separator();
        if (ImGui::MenuItem("Soltar Teclas Presas")) {
            webrtc_pipeline::SendDataMessage(json({ {"action", "release_all_keys"} }).dump());
        }
        ImGui::EndPopup();
    }

    // Botao Gerenciador de Arquivos (Local <-> Remoto)
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, g_file_mgr.visible
        ? ImVec4(0.180f, 0.486f, 0.965f, 1.0f) : ImVec4(0.145f, 0.168f, 0.228f, 1.0f));
    if (ImGui::Button("Arquivos", ImVec2(78, 32))) {
        if (g_file_mgr.visible) g_file_mgr.visible = false;
        else g_file_mgr.OpenAndRequestRemote();
    }
    ImGui::PopStyleColor();

    ImGui::SameLine();
    if (ImGui::Button(g_scale_1to1 ? "1:1" : "Ajustar", ImVec2(64, 32))) g_scale_1to1 = !g_scale_1to1;
    ImGui::SameLine();
    if (ImGui::Button(g_sharpen_enabled ? "Nit:ON" : "Nit:OFF", ImVec2(64, 32))) g_sharpen_enabled = !g_sharpen_enabled;
    ImGui::SameLine();
    if (ImGui::Button(g_isFullscreen ? "Janela" : "TelaCheia", ImVec2(78, 32))) AlternarTelaCheia(g_hWnd);
    ImGui::PopStyleColor(); // pop color do Atalhos base

    // HUD de telemetria limpo com '|' (ZERO '?' na fonte!)
    char hud[256];
    double rtt = g_rtt_ms.load();
    snprintf(hud, sizeof(hud), "%ux%u | %.0f FPS | %.1f Mbps | %.1f ms | Dec %.1f ms | %s %s",
             g_cur_vid_w, g_cur_vid_h, g_fps, g_mbps,
             rtt >= 0.0 ? rtt : 0.0, g_last_dec_ms, enc.c_str(), chr.c_str());
    if (g_fontSmall) ImGui::PushFont(g_fontSmall);
    float textW = ImGui::CalcTextSize(hud).x;
    float rightX = ImGui::GetWindowWidth() - textW - 14.0f;
    if (rightX > ImGui::GetCursorPosX() + 8.0f) {
        ImGui::SameLine(rightX);
        ImVec4 hudCol = (rtt >= 0.0 && rtt < 25.0) ? ImVec4(0.28f, 0.92f, 0.56f, 1.0f)
                                                    : ImVec4(0.98f, 0.80f, 0.32f, 1.0f);
        ImGui::TextColored(hudCol, "%s", hud);
    }
    if (g_fontSmall) ImGui::PopFont();

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    if (!g_has_video_frame) {
        std::string hstatus;
        {
            std::lock_guard<std::mutex> lock(g_info_mutex);
            hstatus = g_host_status_msg;
        }
        ImGui::SetNextWindowPos(ImVec2(g_winW * 0.5f, g_winH * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::Begin("##WaitVideo", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
        ImGui::Text("Conectando SRTP/UDP com %s...", cname.c_str());
        if (!hstatus.empty()) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s", hstatus.c_str());
        }
        ImGui::End();
    }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, uMsg, wParam, lParam)) {
        if (uMsg != WM_SIZE) return 1;
    }

    bool in_session = (g_app_state == AppState::CONNECTED);
    bool imgui_wants_mouse = (ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse);
    bool imgui_wants_kbd = (ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureKeyboard);

    switch (uMsg) {
        case WM_APP + 1:
            return 0;
        case WM_APP + 2:
            if (in_session && g_has_video_frame && !g_file_mgr.visible) {
                AtivarModoMouseGame(hwnd, !g_game_mouse_mode);
            }
            return 0;
        case WM_APP + 3:
            AtivarModoMouseGame(hwnd, false);
            return 0;

        case WM_CLIPBOARDUPDATE:
            if (in_session) {
                g_file_mgr.OnLocalClipboardChanged(hwnd);
            }
            return 0;

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            if (in_session && hDrop) {
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                std::vector<std::string> dropped;
                for (UINT i = 0; i < count && i < 2000; ++i) {
                    UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    if (len > 0) {
                        std::wstring wp(len, L'\0');
                        DragQueryFileW(hDrop, i, &wp[0], len + 1);
                        dropped.push_back(clip_sync::WideToUtf8(wp));
                    }
                }
                if (!dropped.empty()) g_file_mgr.OnLocalFilesDropped(dropped);
            }
            if (hDrop) DragFinish(hDrop);
            return 0;
        }

        case WM_INPUT: {
            if (g_game_mouse_mode && in_session && g_has_video_frame && !g_file_mgr.visible) {
                UINT sz = 0;
                GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &sz, sizeof(RAWINPUTHEADER));
                if (sz > 0 && sz <= 256) {
                    uint8_t buf[256];
                    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buf, &sz, sizeof(RAWINPUTHEADER)) == sz) {
                        auto* raw = reinterpret_cast<RAWINPUT*>(buf);
                        if (raw->header.dwType == RIM_TYPEMOUSE) {
                            const RAWMOUSE& m = raw->data.mouse;
                            if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE) && (m.lLastX != 0 || m.lLastY != 0)) {
                                webrtc_pipeline::SendDataMessage(json({
                                    {"action", "mouse_rel"}, {"dx", m.lLastX}, {"dy", m.lLastY}
                                }).dump());
                            }
                        }
                    }
                }
            }
            return 0;
        }

        case WM_KILLFOCUS:
            AtivarModoMouseGame(hwnd, false);
            if (GetCapture() == hwnd) ReleaseCapture();
            if (in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "release_all_keys"} }).dump());
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (g_game_mouse_mode) return 0; // Em Modo Game, movimento vai 100% via WM_INPUT relativo!
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool dragging = (GetCapture() == hwnd);
            g_mouse_over_video = in_session && g_has_video_frame && !g_file_mgr.visible && PontoDentroDoVideo(mx, my);
            if ((g_mouse_over_video || (dragging && in_session && g_has_video_frame)) && !imgui_wants_mouse) {
                EnviarComandoMouseWebRTC(mx, my);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "left"} }).dump());
                return 0;
            }
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool over = in_session && g_has_video_frame && !g_file_mgr.visible && PontoDentroDoVideo(mx, my);
            g_mouse_over_video = over;
            if (over && !imgui_wants_mouse) {
                SetFocus(hwnd);
                SetCapture(hwnd);
                EnviarCliqueMouseWebRTC("mouse_down", "left", mx, my);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "left"} }).dump());
                return 0;
            }
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool had_cap = (GetCapture() == hwnd);
            if (had_cap) ReleaseCapture();
            if (in_session && (had_cap || (!imgui_wants_mouse && !g_file_mgr.visible))) {
                EnviarCliqueMouseWebRTC("mouse_up", "left", mx, my);
            }
            return 0;
        }
        case WM_RBUTTONDOWN: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "right"} }).dump());
                return 0;
            }
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool over = in_session && g_has_video_frame && !g_file_mgr.visible && PontoDentroDoVideo(mx, my);
            g_mouse_over_video = over;
            if (over && !imgui_wants_mouse) {
                SetFocus(hwnd);
                SetCapture(hwnd);
                EnviarCliqueMouseWebRTC("mouse_down", "right", mx, my);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "right"} }).dump());
                return 0;
            }
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool had_cap = (GetCapture() == hwnd);
            if (had_cap) ReleaseCapture();
            if (in_session && (had_cap || (!imgui_wants_mouse && !g_file_mgr.visible))) {
                EnviarCliqueMouseWebRTC("mouse_up", "right", mx, my);
            }
            return 0;
        }
        case WM_MBUTTONDOWN: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "middle"} }).dump());
                return 0;
            }
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool over = in_session && g_has_video_frame && !g_file_mgr.visible && PontoDentroDoVideo(mx, my);
            g_mouse_over_video = over;
            if (over && !imgui_wants_mouse) {
                SetFocus(hwnd);
                SetCapture(hwnd);
                EnviarCliqueMouseWebRTC("mouse_down", "middle", mx, my);
            }
            return 0;
        }
        case WM_MBUTTONUP: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "middle"} }).dump());
                return 0;
            }
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            bool had_cap = (GetCapture() == hwnd);
            if (had_cap) ReleaseCapture();
            if (in_session && (had_cap || (!imgui_wants_mouse && !g_file_mgr.visible))) {
                EnviarCliqueMouseWebRTC("mouse_up", "middle", mx, my);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (g_game_mouse_mode && in_session) {
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_wheel"}, {"delta", GET_WHEEL_DELTA_WPARAM(wParam)} }).dump());
                return 0;
            }
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            bool over = in_session && g_has_video_frame && !g_file_mgr.visible && PontoDentroDoVideo(pt.x, pt.y);
            if (over && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_wheel"}, {"delta", GET_WHEEL_DELTA_WPARAM(wParam)} }).dump());
            return 0;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (wParam == VK_F11) { AlternarTelaCheia(hwnd); return 0; }
            if (in_session && wParam == VK_F10) { g_sharpen_enabled = !g_sharpen_enabled; return 0; }
            if (in_session && wParam == VK_F9) { g_scale_1to1 = !g_scale_1to1; return 0; }
            // Se hook de teclas de sistema esta OFF, envia teclas via WM_KEYDOWN com ScanCode + Extended!
            if (in_session && !g_capture_sys_keys && !imgui_wants_kbd && !g_file_mgr.visible) {
                int scan = (lParam >> 16) & 0xFF;
                bool ext = ((lParam >> 24) & 1) != 0;
                EnviarTeclaRemota(static_cast<int>(wParam), scan, ext, true);
            }
            return 0;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            if (wParam == VK_F9 || wParam == VK_F10 || wParam == VK_F11) return 0;
            if (in_session && !g_capture_sys_keys && !imgui_wants_kbd && !g_file_mgr.visible) {
                int scan = (lParam >> 16) & 0xFF;
                bool ext = ((lParam >> 24) & 1) != 0;
                EnviarTeclaRemota(static_cast<int>(wParam), scan, ext, false);
            }
            return 0;
        }

        case WM_SIZE: {
            UINT newW = LOWORD(lParam);
            UINT newH = HIWORD(lParam);
            if (newW > 0 && newH > 0) {
                g_pendingW = newW; g_pendingH = newH;
                g_resize_pending = true;
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

int main(int argc, char* argv[]) {
    AtivarDpiAwarenessCompativel();
    CarregarConfiguracao(argc, argv);
    CarregarContatos();
    g_file_mgr.InitLocal();

    if (!g_cli_list_only && !g_keep_console && g_cli_pin.empty()) {
        if (HWND hCon = GetConsoleWindow()) ShowWindow(hCon, SW_HIDE);
    }

    ix::initNetSystem();
    g_local_ips = signaling_server::GetLocalIPv4Addresses();

    if (g_cli_start_server) {
        signaling_server::Start(g_local_srv_port);
        g_server_url = "ws://127.0.0.1:" + std::to_string(g_local_srv_port);
        strncpy_s(g_server_input, g_server_url.c_str(), sizeof(g_server_input) - 1);
    }

    g_webSocket.setUrl(g_server_url);

    g_webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            {
                std::lock_guard<std::mutex> lock(g_ws_mutex);
                g_ws_open = true;
            }
            g_ws_cv.notify_all();
            PedirListaHosts();
            if (!g_cli_pin.empty() && g_app_state == AppState::DASHBOARD) {
                ConectarAoHost(g_cli_pin);
            }
        } else if (msg->type == ix::WebSocketMessageType::Close) {
            std::lock_guard<std::mutex> lock(g_ws_mutex);
            g_ws_open = false;
        } else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");

                if (tipo == "hosts_list") {
                    std::vector<HostEntry> parsed;
                    if (resposta.contains("hosts") && resposta["hosts"].is_array()) {
                        for (const auto& item : resposta["hosts"]) {
                            HostEntry e;
                            e.id = item.value("id", "");
                            e.pc_name = item.value("pc_name", "PC");
                            e.user_name = item.value("user_name", "");
                            e.resolution = item.value("resolution", "");
                            e.ip = item.value("ip", "");
                            e.busy = item.value("busy", false);
                            parsed.push_back(std::move(e));
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(g_ws_mutex);
                        g_online_hosts = std::move(parsed);
                        g_hosts_list_ready = true;
                    }
                    g_ws_cv.notify_all();
                } else if (tipo == "connect_success") {
                    g_app_state = AppState::CONNECTED;
                    webrtc_pipeline::SetOnSignalingMessage([](const std::string& sdp_msg) {
                        if (g_webSocket.getReadyState() == ix::ReadyState::Open) g_webSocket.send(sdp_msg);
                    });
                    webrtc_pipeline::SetOnVideoPacketReceived(OnVideoFrameFromNetwork);
                    webrtc_pipeline::SetOnFileTextReceived([](const std::string& s) { g_file_mgr.OnRemoteText(s); });
                    webrtc_pipeline::SetOnFileBinaryReceived([](const uint8_t* d, size_t sz) { g_file_mgr.OnRemoteBinary(d, sz); });
                    webrtc_pipeline::SetOnDataReceived([](const std::string& data) {
                        try {
                            json j = json::parse(data);
                            std::string act = j.value("action", "");
                            if (act == "pong") {
                                int64_t sent = j.value("ts", int64_t(0));
                                int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count();
                                if (sent > 0 && now >= sent) g_rtt_ms = (now - sent) / 1000.0;
                            } else if (act == "cursor_shape") {
                                std::lock_guard<std::mutex> lock(g_cursor_mutex);
                                g_remote_cursor_shape = j.value("shape", "arrow");
                            } else if (act == "host_status") {
                                std::string smsg = j.value("msg", "");
                                {
                                    std::lock_guard<std::mutex> lock(g_info_mutex);
                                    g_host_status_msg = smsg;
                                }
                                if (!smsg.empty()) g_file_mgr.AddToast(smsg);
                            } else if (act == "host_info") {
                                std::lock_guard<std::mutex> lock(g_info_mutex);
                                g_host_encoder = j.value("encoder", "h264");
                                g_host_chroma = j.value("chroma", "");
                                std::string qm = j.value("quality", "game_60");
                                if (qm == "game_60") g_quality_idx = 0;
                                else if (qm == "ultra_444") g_quality_idx = 1;
                                else if (qm == "high") g_quality_idx = 2;
                                else if (qm == "potato") g_quality_idx = 3;
                                if (j.contains("resolutions") && j["resolutions"].is_array()) {
                                    g_host_resolutions.clear();
                                    for (const auto& r : j["resolutions"]) {
                                        if (r.is_string()) g_host_resolutions.push_back(r.get<std::string>());
                                    }
                                }
                            }
                        } catch (...) {}
                    });
                    webrtc_pipeline::Initialize(webrtc_pipeline::Role::ADMIN, "stun:stun.l.google.com:19302");
                    g_file_mgr.StartSession();
                    webrtc_pipeline::StartConnection();
                } else if (tipo == "error") {
                    DesconectarSessaoAtual("Erro: " + resposta.value("msg", "Host Indisponivel"));
                } else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                    webrtc_pipeline::ProcessSignalingMessage(msg->str);
                }
            } catch (...) {}
        }
    });

    g_webSocket.start();

    if (g_cli_list_only) {
        std::vector<HostEntry> snapshot;
        bool ok = false;
        {
            std::unique_lock<std::mutex> lock(g_ws_mutex);
            ok = g_ws_cv.wait_for(lock, std::chrono::milliseconds(4000), []() { return g_hosts_list_ready; });
            if (ok) snapshot = g_online_hosts;
        }
        g_webSocket.stop();
        signaling_server::Stop();
        if (!ok) {
            std::cerr << "[ADMIN ERRO] Servidor indisponivel em " << g_server_url << std::endl;
            return 1;
        }
        std::cout << "--- DISPOSITIVOS ONLINE (" << snapshot.size() << ") ---" << std::endl;
        for (size_t i = 0; i < snapshot.size(); ++i) {
            const auto& h = snapshot[i];
            std::cout << "  [" << (i + 1) << "] PIN: " << h.id << " | PC: " << h.pc_name
                      << " (" << h.user_name << ") | " << h.resolution
                      << " | IP: " << h.ip << (h.busy ? " [OCUPADO]" : " [LIVRE]") << std::endl;
        }
        return 0;
    }

    timeBeginPeriod(1);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"RemoteNoobAdminProV4Class";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);

    g_hWnd = CreateWindowExW(
        0, L"RemoteNoobAdminProV4Class", L"Remote Noob Pro v5",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, g_winW, g_winH,
        NULL, NULL, GetModuleHandle(NULL), NULL
    );

    if (!g_hWnd || !InicializarD3D11(g_hWnd)) {
        g_webSocket.stop();
        signaling_server::Stop();
        timeEndPeriod(1);
        return 1;
    }

    AtivarBarraTituloEscuraWin11(g_hWnd);
    AddClipboardFormatListener(g_hWnd);
    DragAcceptFiles(g_hWnd, TRUE);
    g_kbdHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandle(NULL), 0);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ConfigurarTemaModernoImGui();
    ImGui_ImplWin32_Init(g_hWnd);
    ImGui_ImplDX11_Init(g_pDevice, g_pContext);

    ShowWindow(g_hWnd, SW_SHOW);
    UpdateWindow(g_hWnd);

    g_decode_thread = std::thread(DecodeThreadLoop);
    g_bg_thread = std::thread(BackgroundThreadLoop);

    auto fps_t0 = std::chrono::steady_clock::now();
    auto last_ui_present = fps_t0;
    int fps_frames = 0;
    size_t fps_bytes = 0;
    DecodedFrame render_frame; // Reutilizavel via swap (ZERO copia de 3 MB na thread principal!)

    MSG msg = {};
    while (g_running) {
        if (g_app_state == AppState::CONNECTED) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 2, QS_ALLINPUT);
        }

        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT) g_running = false;
        }
        if (!g_running) break;

        if (g_resize_pending) {
            g_resize_pending = false;
            g_pContext->OMSetRenderTargets(0, nullptr, nullptr);
            if (g_pRTV) { g_pRTV->Release(); g_pRTV = nullptr; }
            g_pSwapChain->ResizeBuffers(0, g_pendingW, g_pendingH, DXGI_FORMAT_UNKNOWN,
                                        g_allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
            RecriarRenderTarget();
        }

        bool new_video_frame = false;
        if (g_app_state == AppState::CONNECTED) {
            {
                std::lock_guard<std::mutex> lock(g_dec_mutex);
                if (g_latest_frame.seq != g_last_rendered_seq && g_latest_frame.width > 0) {
                    std::swap(render_frame, g_latest_frame);
                    g_last_rendered_seq = render_frame.seq;
                    new_video_frame = true;
                }
            }

            if (new_video_frame) {
                if (g_texW != render_frame.width || g_texH != render_frame.height ||
                    g_texCW != render_frame.chromaW || g_texCH != render_frame.chromaH) {
                    CriarTexturasYUV(render_frame.width, render_frame.height, render_frame.chromaW, render_frame.chromaH);
                }
                if (g_pTexY && g_pTexU && g_pTexV) {
                    UploadPlanoCompacto(g_pTexY, render_frame.planeY.data(), render_frame.width, render_frame.height);
                    UploadPlanoCompacto(g_pTexU, render_frame.planeU.data(), render_frame.chromaW, render_frame.chromaH);
                    UploadPlanoCompacto(g_pTexV, render_frame.planeV.data(), render_frame.chromaW, render_frame.chromaH);
                    g_cur_vid_w = render_frame.width; g_cur_vid_h = render_frame.height;
                    g_cur_cw = render_frame.chromaW; g_cur_ch = render_frame.chromaH;
                    g_last_dec_ms = render_frame.dec_ms;
                    g_cur_full_range = render_frame.isFullRange;
                    g_has_video_frame = true;

                    fps_frames++;
                    fps_bytes += render_frame.encoded_bytes;
                    auto now = std::chrono::steady_clock::now();
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fps_t0).count();
                    if (ms >= 500) {
                        g_fps = (fps_frames * 1000.0) / ms;
                        g_mbps = (fps_bytes * 8.0) / (ms * 1000.0);
                        fps_frames = 0; fps_bytes = 0; fps_t0 = now;
                    }
                }
            }
        }

        auto now_frame = std::chrono::steady_clock::now();
        bool need_ui_tick = (g_app_state != AppState::CONNECTED) ||
            (std::chrono::duration_cast<std::chrono::milliseconds>(now_frame - last_ui_present).count() >= 16);
        if (!new_video_frame && !need_ui_tick) continue;
        last_ui_present = now_frame;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        if (g_app_state == AppState::CONNECTED && !ImGui::GetIO().WantCaptureMouse && !g_file_mgr.visible) {
            if (g_game_mouse_mode || (g_mouse_over_video && g_hide_local_cursor)) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_None);
            } else if (g_mouse_over_video) {
                std::string shape;
                { std::lock_guard<std::mutex> lock(g_cursor_mutex); shape = g_remote_cursor_shape; }
                ImGui::SetMouseCursor(MapearFormaCursorImGui(shape));
            }
        }

        float toolbar_h = 0.0f;
        if (g_app_state == AppState::DASHBOARD) {
            DesenharDashboardModernoImGui();
        } else {
            DesenharBarraSessaoImGui(toolbar_h);
            g_file_mgr.DrawWindow(static_cast<float>(g_winW), static_cast<float>(g_winH));
        }
        g_file_mgr.DrawToasts(static_cast<float>(g_winW), static_cast<float>(g_winH));

        ImGui::Render();

        float clearCol[4] = { 0.055f, 0.063f, 0.086f, 1.0f };
        g_pContext->ClearRenderTargetView(g_pRTV, clearCol);
        g_pContext->OMSetRenderTargets(1, &g_pRTV, nullptr);

        if (g_app_state == AppState::CONNECTED && g_has_video_frame && g_pTexY && g_pTexU && g_pTexV) {
            int topOffset = g_isFullscreen ? 0 : static_cast<int>(toolbar_h);
            int availW = static_cast<int>(g_winW);
            int availH = std::max(1, static_cast<int>(g_winH) - topOffset);

            int destW = availW, destH = availH, destX = 0, destY = topOffset;
            if (g_scale_1to1 && static_cast<int>(g_cur_vid_w) <= availW && static_cast<int>(g_cur_vid_h) <= availH) {
                destW = static_cast<int>(g_cur_vid_w); destH = static_cast<int>(g_cur_vid_h);
                destX = (availW - destW) / 2; destY = topOffset + (availH - destH) / 2;
            } else {
                float srcAspect = static_cast<float>(g_cur_vid_w) / static_cast<float>(std::max<UINT>(1, g_cur_vid_h));
                float winAspect = static_cast<float>(availW) / static_cast<float>(availH);
                if (srcAspect > winAspect) {
                    destH = static_cast<int>(availW / srcAspect);
                    destY = topOffset + (availH - destH) / 2;
                } else {
                    destW = static_cast<int>(availH * srcAspect);
                    destX = (availW - destW) / 2;
                }
            }
            g_targetRect = { destX, destY, destX + destW, destY + destH };
            {
                POINT curPt;
                if (GetCursorPos(&curPt) && ScreenToClient(g_hWnd, &curPt)) {
                    g_mouse_over_video = !g_file_mgr.visible && PontoDentroDoVideo(curPt.x, curPt.y);
                }
            }

            bool isScaling = (destW != static_cast<int>(g_cur_vid_w) || destH != static_cast<int>(g_cur_vid_h));
            if (g_pParamsCB) {
                D3D11_MAPPED_SUBRESOURCE cbMap = {};
                if (SUCCEEDED(g_pContext->Map(g_pParamsCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &cbMap))) {
                    auto* cb = reinterpret_cast<RenderParamsCB*>(cbMap.pData);
                    cb->texelW = 1.0f / static_cast<float>(std::max<UINT>(1, g_cur_vid_w));
                    cb->texelH = 1.0f / static_cast<float>(std::max<UINT>(1, g_cur_vid_h));
                    cb->sharpenStrength = g_sharpen_enabled ? 0.50f : 0.0f;
                    cb->isFullRange = g_cur_full_range ? 1.0f : 0.0f;
                    cb->videoW = static_cast<float>(g_cur_vid_w);
                    cb->videoH = static_cast<float>(g_cur_vid_h);
                    cb->useBicubic = (g_bicubic_enabled && isScaling) ? 1.0f : 0.0f;
                    cb->_pad0 = 0.0f;
                    cb->chromaW = static_cast<float>(std::max<UINT>(1, g_cur_cw));
                    cb->chromaH = static_cast<float>(std::max<UINT>(1, g_cur_ch));
                    cb->chromaTexelW = 1.0f / cb->chromaW;
                    cb->chromaTexelH = 1.0f / cb->chromaH;
                    g_pContext->Unmap(g_pParamsCB, 0);
                }
            }

            D3D11_VIEWPORT vp = { static_cast<float>(destX), static_cast<float>(destY),
                                  static_cast<float>(std::max(1, destW)), static_cast<float>(std::max(1, destH)), 0.0f, 1.0f };
            g_pContext->RSSetViewports(1, &vp);
            g_pContext->RSSetState(g_pRasterizer);
            g_pContext->IASetInputLayout(nullptr);
            g_pContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_pContext->VSSetShader(g_pVS, nullptr, 0);
            g_pContext->PSSetShader(g_pPS, nullptr, 0);
            if (g_pParamsCB) g_pContext->PSSetConstantBuffers(0, 1, &g_pParamsCB);
            ID3D11ShaderResourceView* srvs[3] = { g_pSrvY, g_pSrvU, g_pSrvV };
            g_pContext->PSSetShaderResources(0, 3, srvs);
            g_pContext->PSSetSamplers(0, 1, &g_pSampler);
            g_pContext->Draw(3, 0);

            ID3D11ShaderResourceView* nullSrvs[3] = { nullptr, nullptr, nullptr };
            g_pContext->PSSetShaderResources(0, 3, nullSrvs);
        }

        D3D11_VIEWPORT fullVp = { 0.0f, 0.0f, static_cast<float>(g_winW), static_cast<float>(g_winH), 0.0f, 1.0f };
        g_pContext->RSSetViewports(1, &fullVp);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        if (g_app_state == AppState::CONNECTED) {
            g_pSwapChain->Present(0, g_allow_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        } else {
            g_pSwapChain->Present(1, 0);
        }
    }

    AtivarModoMouseGame(g_hWnd, false);
    if (g_hWnd) RemoveClipboardFormatListener(g_hWnd);
    if (g_kbdHook) UnhookWindowsHookEx(g_kbdHook);
    g_running = false;
    g_enc_cv.notify_all();
    g_file_mgr.ResetSession();
    g_webSocket.stop();
    webrtc_pipeline::Shutdown();
    signaling_server::Stop();

    if (g_decode_thread.joinable()) g_decode_thread.join();
    if (g_bg_thread.joinable()) g_bg_thread.join();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    LiberarTexturasYUV();
    if (g_pParamsCB) g_pParamsCB->Release();
    if (g_pRasterizer) g_pRasterizer->Release();
    if (g_pSampler) g_pSampler->Release();
    if (g_pPS) g_pPS->Release();
    if (g_pVS) g_pVS->Release();
    if (g_pRTV) g_pRTV->Release();
    if (g_pSwapChain) g_pSwapChain->Release();
    if (g_pContext) g_pContext->Release();
    if (g_pDevice) g_pDevice->Release();

    timeEndPeriod(1);
    return 0;
}
