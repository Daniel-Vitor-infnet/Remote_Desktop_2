#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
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

    // Estado geral do App
    HWND g_hWnd = nullptr;
    std::atomic<bool> g_running{ true };
    std::atomic<AppState> g_app_state{ AppState::DASHBOARD };
    std::atomic<bool> g_reset_decoder{ false };
    DashboardTab g_active_tab = DashboardTab::ONLINE;

    // DirectX 11 (exclusivo da thread principal)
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
    UINT g_pendingW = 1380, g_pendingH = 840;

    // Fontes ImGui
    ImFont* g_fontRegular = nullptr;
    ImFont* g_fontTitle = nullptr;
    ImFont* g_fontSmall = nullptr;

    // Controles visuais e de cursor (0 ms de peso!)
    bool g_scale_1to1 = false;       // F9
    bool g_sharpen_enabled = true;   // F10
    bool g_bicubic_enabled = true;   // Catmull-Rom 5-tap em Y/U/V
    bool g_isFullscreen = false;     // F11
    bool g_mouse_over_video = false;
    WINDOWPLACEMENT g_prevPlacement = { sizeof(g_prevPlacement) };
    RECT g_targetRect = { 0, 46, 1380, 840 };
    int g_quality_idx = 0; // 0 = Ultra 4:4:4, 1 = Alta 4:2:0, 2 = Leve

    // Forma do cursor sincronizada do Host (cursor local nativo -> 0.0 ms de lag!)
    std::mutex g_cursor_mutex;
    std::string g_remote_cursor_shape = "arrow";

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

    // Rede / Sinalizacao
    ix::WebSocket g_webSocket;
    std::string g_server_url = "ws://192.168.20.110:9314";
    char g_server_input[256] = "ws://192.168.20.110:9314";
    char g_pin_input[32] = "";
    std::string g_cli_pin;
    bool g_cli_list_only = false;
    bool g_keep_console = false;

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
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (Win 10 2004+ / Win 11), fallback 19
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
}

std::string FormatarPinBonito(const std::string& pin) {
    if (pin.size() == 9) {
        return pin.substr(0, 3) + " " + pin.substr(3, 3) + " " + pin.substr(6, 3);
    }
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
                {"id", kv.second.id},
                {"alias", kv.second.alias},
                {"last_pc_name", kv.second.last_pc_name},
                {"last_ip", kv.second.last_ip}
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
                g_server_url = "ws://" + ip + ":" + std::to_string(port);
                break;
            } catch (...) {}
        }
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--server" && i + 1 < argc) g_server_url = argv[++i];
        else if (arg == "--pin" && i + 1 < argc) g_cli_pin = argv[++i];
        else if (arg == "--list") g_cli_list_only = true;
        else if (arg == "--console") g_keep_console = true;
    }
    strncpy_s(g_server_input, g_server_url.c_str(), sizeof(g_server_input) - 1);
}

void PedirListaHosts() {
    if (g_webSocket.getReadyState() == ix::ReadyState::Open) {
        g_webSocket.send(json({ {"type", "list_hosts"} }).dump());
    }
}

void EnviarQualidadeAoHost(int idx) {
    g_quality_idx = idx;
    const char* mode = (idx == 0) ? "ultra_444" : (idx == 1 ? "high" : "balanced");
    webrtc_pipeline::SendDataMessage(json({ {"action", "set_quality"}, {"mode", mode} }).dump());
}

void EnviarResolucaoAoHost(int w, int h) {
    webrtc_pipeline::SendDataMessage(json({ {"action", "set_resolution"}, {"width", w}, {"height", h} }).dump());
}

void ConectarAoHost(const std::string& pin, const std::string& display_name = "") {
    if (pin.empty() || g_webSocket.getReadyState() != ix::ReadyState::Open) return;

    webrtc_pipeline::Shutdown();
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
    }
    {
        std::lock_guard<std::mutex> lock(g_cursor_mutex);
        g_remote_cursor_shape = "arrow";
    }

    g_app_state = AppState::CONNECTING;
    g_webSocket.send(json({ {"type", "connect"}, {"target_id", pin} }).dump());
}

void DesconectarSessaoAtual(const std::string& reason = "") {
    if (g_webSocket.getReadyState() == ix::ReadyState::Open && g_app_state != AppState::DASHBOARD) {
        g_webSocket.send(json({ {"type", "disconnect"} }).dump());
    }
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

    if (!reason.empty()) {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        g_status_banner = reason;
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

void EnviarComandoMouseWebRTC(int x, int y) {
    static auto last_move = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_move).count() < 4) return; // ~250 Hz!
    last_move = now;

    int w = g_targetRect.right - g_targetRect.left;
    int h = g_targetRect.bottom - g_targetRect.top;
    if (w <= 0 || h <= 0) return;

    float x_rel = std::clamp(static_cast<float>(x - g_targetRect.left) / static_cast<float>(w), 0.0f, 1.0f);
    float y_rel = std::clamp(static_cast<float>(y - g_targetRect.top) / static_cast<float>(h), 0.0f, 1.0f);
    webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_move"}, {"x_rel", x_rel}, {"y_rel", y_rel} }).dump());
}

ImGuiMouseCursor MapearFormaCursorImGui(const std::string& shape) {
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
    g_winW = bbDesc.Width;
    g_winH = bbDesc.Height;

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
        DXGI_SWAP_CHAIN_DESC1 sd1 = {};
        sd1.Width = width; sd1.Height = height;
        sd1.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd1.SampleDesc.Count = 1;
        sd1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd1.BufferCount = 2;
        sd1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        IDXGISwapChain1* sc1 = nullptr;
        hr = pFactory2->CreateSwapChainForHwnd(g_pDevice, hwnd, &sd1, nullptr, nullptr, &sc1);
        if (FAILED(hr)) {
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
            for (UINT y = 0; y < h; ++y) {
                std::memcpy(dst + y * mapped.RowPitch, src + static_cast<size_t>(y) * w, w);
            }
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
        ctx->thread_count = 1;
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
                if (!sws || sws_w != static_cast<int>(fW) || sws_h != static_cast<int>(fH) || sws_fmt != frame->format) {
                    if (sws) sws_freeContext(sws);
                    sws = sws_getContext(fW, fH, static_cast<AVPixelFormat>(frame->format),
                                         fW, fH, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    av_frame_unref(convFrame);
                    convFrame->format = AV_PIX_FMT_YUV420P;
                    convFrame->width = fW; convFrame->height = fH;
                    av_frame_get_buffer(convFrame, 32);
                    sws_w = fW; sws_h = fH; sws_fmt = frame->format;
                }
                sws_scale(sws, frame->data, frame->linesize, 0, fH, convFrame->data, convFrame->linesize);
                srcF = convFrame;
                is420 = true;
            }

            UINT cW = is444 ? fW : std::max<UINT>(1, (fW + 1) / 2);
            UINT cH = is444 ? fH : std::max<UINT>(1, (fH + 1) / 2);

            std::vector<uint8_t> yBuf(static_cast<size_t>(fW) * fH);
            std::vector<uint8_t> uBuf(static_cast<size_t>(cW) * cH);
            std::vector<uint8_t> vBuf(static_cast<size_t>(cW) * cH);

            for (UINT y = 0; y < fH; ++y)
                std::memcpy(yBuf.data() + static_cast<size_t>(y) * fW, srcF->data[0] + y * srcF->linesize[0], fW);
            for (UINT y = 0; y < cH; ++y) {
                std::memcpy(uBuf.data() + static_cast<size_t>(y) * cW, srcF->data[1] + y * srcF->linesize[1], cW);
                std::memcpy(vBuf.data() + static_cast<size_t>(y) * cW, srcF->data[2] + y * srcF->linesize[2], cW);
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
            // Acorda imediatamente o MsgWaitForMultipleObjects da thread principal (0 ms!)
            if (g_hWnd) PostMessage(g_hWnd, WM_APP + 1, 0, 0);

            if (frame_seq <= 5 || frame_seq % 240 == 0) {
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
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_list_tp).count() >= 2500) {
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
    s.FramePadding = ImVec2(12, 8);
    s.ItemSpacing = ImVec2(10, 10);
    s.WindowPadding = ImVec2(18, 16);
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 0.0f;

    auto& c = s.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.063f, 0.071f, 0.094f, 1.00f); // #101218
    c[ImGuiCol_ChildBg]          = ImVec4(0.094f, 0.106f, 0.141f, 1.00f); // #181B24
    c[ImGuiCol_PopupBg]          = ImVec4(0.094f, 0.106f, 0.141f, 0.98f);
    c[ImGuiCol_Border]           = ImVec4(0.180f, 0.208f, 0.275f, 0.65f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.125f, 0.141f, 0.188f, 1.00f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.165f, 0.188f, 0.251f, 1.00f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.200f, 0.231f, 0.310f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.180f, 0.486f, 0.965f, 1.00f); // Azul vibrante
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
    // Tela interna
    dl->AddRectFilled(ImVec2(p1.x + 4, p1.y + 4), ImVec2(p2.x - 4, p2.y - 4),
                      online ? IM_COL32(36, 94, 184, 140) : IM_COL32(55, 62, 78, 120), 3.0f);
    // Base do monitor
    float cx = (p1.x + p2.x) * 0.5f;
    dl->AddLine(ImVec2(cx, p2.y), ImVec2(cx, pos.y + sz * 0.90f), colAccent, 2.5f);
    dl->AddLine(ImVec2(cx - sz * 0.22f, pos.y + sz * 0.92f), ImVec2(cx + sz * 0.22f, pos.y + sz * 0.92f), colAccent, 2.5f);
    // Ponto de status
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

    const float sidebarW = 248.0f;

    // =================== SIDEBAR ESQUERDA ===================
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.075f, 0.086f, 0.114f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 18));
    ImGui::BeginChild("##Sidebar", ImVec2(sidebarW, static_cast<float>(g_winH)), true);

    // Logo vetorial + Marca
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
        ImGui::TextColored(ImVec4(0.35f, 0.72f, 1.0f, 1.0f), "PRO ENGINE v3 • 4:4:4");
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
        if (badgeCount >= 0) snprintf(full, sizeof(full), "%s   (%d)", label, badgeCount);
        else snprintf(full, sizeof(full), "%s", label);

        if (ImGui::Button(full, ImVec2(-1, 40))) g_active_tab = tab;

        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);
    };

    NavButton("Dispositivos Online", static_cast<int>(hosts_copy.size()), DashboardTab::ONLINE);
    NavButton("Contatos Salvos", static_cast<int>(g_contacts.size()), DashboardTab::CONTACTS);
    NavButton("Conexao por PIN", -1, DashboardTab::MANUAL);

    // Rodape da Sidebar: Card de Status do Servidor
    float footerH = 148.0f;
    float curY = ImGui::GetCursorPosY();
    float targetY = static_cast<float>(g_winH) - footerH - 18.0f;
    if (targetY > curY) ImGui::SetCursorPosY(targetY);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.105f, 0.118f, 0.158f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
    ImGui::BeginChild("##ServerCard", ImVec2(-1, footerH), true);

    if (ws_online) ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "● Servidor Online");
    else           ImGui::TextColored(ImVec4(0.95f, 0.34f, 0.34f, 1.0f), "● Servidor Offline");

    if (g_fontSmall) ImGui::PushFont(g_fontSmall);
    ImGui::TextDisabled("Endereco WebSocket:");
    if (g_fontSmall) ImGui::PopFont();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##srv_in", g_server_input, sizeof(g_server_input));

    if (ImGui::Button("Reconectar Servidor", ImVec2(-1, 32))) {
        g_server_url = g_server_input;
        g_webSocket.stop();
        g_webSocket.setUrl(g_server_url);
        g_webSocket.start();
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

    // Barra de conexao rapida no topo + acoes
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
        ImGui::TextColored(ImVec4(1.0f, 0.76f, 0.28f, 1.0f), "%s", banner.c_str());
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (g_active_tab == DashboardTab::ONLINE) {
        // Mini barra de acesso rapido por PIN tambem na aba Online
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
                ? "Nenhum computador Host online no momento.\nExecute o arquivo unico remote_noob.exe no PC desejado e ele aparecera aqui automaticamente."
                : "Servidor de sinalizacao offline. Verifique o server.py e clique em Reconectar Servidor na barra lateral.");
        } else {
            // Grid moderno de Cards (2 ou 3 colunas responsivas)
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
                std::string titulo = (it != g_contacts.end() && !it->second.alias.empty())
                                     ? it->second.alias : h.pc_name;

                // Icone vetorial + Nome + Status badge
                ImDrawList* dl = ImGui::GetWindowDrawList();
                ImVec2 iconPos = ImGui::GetCursorScreenPos();
                DesenharIconeMonitorVetorial(dl, iconPos, 40.0f,
                                             h.busy ? IM_COL32(255, 175, 64, 255) : IM_COL32(62, 142, 255, 255),
                                             !h.busy);

                ImGui::SetCursorPos(ImVec2(68, 12));
                if (g_fontTitle) ImGui::PushFont(g_fontTitle);
                ImGui::TextUnformatted(titulo.c_str());
                if (g_fontTitle) ImGui::PopFont();

                ImGui::SetCursorPos(ImVec2(68, 36));
                if (g_fontSmall) ImGui::PushFont(g_fontSmall);
                ImGui::TextDisabled("%s%s%s • %s",
                                    h.pc_name.c_str(),
                                    h.user_name.empty() ? "" : " (",
                                    h.user_name.empty() ? "" : (h.user_name + ")").c_str(),
                                    h.resolution.empty() ? "Tela" : h.resolution.c_str());
                if (g_fontSmall) ImGui::PopFont();

                // Linha PIN + IP + Status
                ImGui::SetCursorPosY(72);
                ImGui::Separator();
                ImGui::SetCursorPosY(82);
                ImGui::TextColored(ImVec4(0.45f, 0.78f, 1.0f, 1.0f), "PIN %s", FormatarPinBonito(h.id).c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("• %s", h.ip.c_str());
                ImGui::SameLine(cardW - 86.0f);
                if (h.busy) ImGui::TextColored(ImVec4(1.0f, 0.68f, 0.25f, 1.0f), "OCUPADO");
                else        ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "LIVRE");

                // Botoes de acao
                ImGui::SetCursorPosY(118);
                if (ImGui::Button("Conectar", ImVec2(cardW - 122.0f, 34))) {
                    auto& c = g_contacts[h.id];
                    c.id = h.id;
                    c.last_pc_name = h.pc_name;
                    c.last_ip = h.ip;
                    SalvarContatos();
                    ConectarAoHost(h.id, c.alias.empty() ? h.pc_name : c.alias);
                }
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.155f, 0.175f, 0.235f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.215f, 0.245f, 0.325f, 1.0f));
                if (ImGui::Button("Apelido", ImVec2(80, 34))) {
                    g_alias_modal_pin = h.id;
                    g_alias_modal_pc = h.pc_name;
                    g_alias_modal_ip = h.ip;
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
            ImGui::TextDisabled("Nenhum contato salvo ainda. Conecte a um dispositivo ou defina um apelido na aba Dispositivos Online.");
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

                ImDrawList* dl = ImGui::GetWindowDrawList();
                DesenharIconeMonitorVetorial(dl, ImGui::GetCursorScreenPos(), 38.0f,
                                             is_on ? IM_COL32(62, 142, 255, 255) : IM_COL32(90, 98, 118, 255), is_on);

                ImGui::SetCursorPos(ImVec2(66, 12));
                if (g_fontTitle) ImGui::PushFont(g_fontTitle);
                ImGui::TextUnformatted(c.alias.empty() ? c.last_pc_name.c_str() : c.alias.c_str());
                if (g_fontTitle) ImGui::PopFont();

                ImGui::SetCursorPos(ImVec2(66, 36));
                ImGui::TextDisabled("%s • PIN %s", c.last_pc_name.c_str(), FormatarPinBonito(c.id).c_str());

                ImGui::SetCursorPosY(68);
                if (is_on) ImGui::TextColored(ImVec4(0.24f, 0.90f, 0.48f, 1.0f), "● ONLINE (%s)", c.last_ip.c_str());
                else       ImGui::TextDisabled("○ OFFLINE (ultimo IP: %s)", c.last_ip.c_str());

                ImGui::SetCursorPosY(102);
                ImGui::BeginDisabled(!is_on);
                if (ImGui::Button("Conectar", ImVec2(cardW - 122.0f, 34))) {
                    ConectarAoHost(c.id, c.alias.empty() ? c.last_pc_name : c.alias);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.17f, 0.20f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.22f, 0.26f, 1.0f));
                if (ImGui::Button("Remover", ImVec2(80, 34))) to_remove = c.id;
                ImGui::PopStyleColor(2);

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
        // Aba Conexao Manual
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

    // Modal de edicao de apelido
    if (g_open_alias_modal) {
        ImGui::OpenPopup("Definir Apelido");
        g_open_alias_modal = false;
    }
    if (ImGui::BeginPopupModal("Definir Apelido", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Apelido para %s (PIN %s):", g_alias_modal_pc.c_str(), FormatarPinBonito(g_alias_modal_pin).c_str());
        ImGui::SetNextItemWidth(300);
        bool enterSave = ImGui::InputText("##alias_edit", g_alias_buf, sizeof(g_alias_buf), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::Spacing();
        if (ImGui::Button("Salvar", ImVec2(110, 34)) || enterSave) {
            auto& c = g_contacts[g_alias_modal_pin];
            c.id = g_alias_modal_pin;
            c.alias = g_alias_buf;
            c.last_pc_name = g_alias_modal_pc;
            c.last_ip = g_alias_modal_ip;
            SalvarContatos();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.20f, 0.26f, 1.0f));
        if (ImGui::Button("Cancelar", ImVec2(110, 34))) ImGui::CloseCurrentPopup();
        ImGui::PopStyleColor();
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
        else if (pt.y > 54) fs_bar_visible = false;
        if (!fs_bar_visible) {
            out_toolbar_h = 0.0f;
            return;
        }
    }

    out_toolbar_h = 46.0f;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(static_cast<float>(g_winW), out_toolbar_h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 7));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.070f, 0.080f, 0.106f, g_isFullscreen ? 0.92f : 1.0f));

    ImGui::Begin("##SessionToolbar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar);

    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76f, 0.19f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90f, 0.25f, 0.28f, 1.0f));
    if (ImGui::Button("Desconectar", ImVec2(106, 32))) {
        DesconectarSessaoAtual("Sessao encerrada.");
    }
    ImGui::PopStyleColor(2);

    std::string cname, enc, chr;
    std::vector<std::string> res_list;
    {
        std::lock_guard<std::mutex> lock(g_info_mutex);
        cname = g_connected_name;
        enc = g_host_encoder;
        chr = g_host_chroma;
        res_list = g_host_resolutions;
    }

    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.42f, 0.78f, 1.0f, 1.0f), "%s", cname.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();

    // Seletor de Qualidade
    const char* qItems[] = { "Ultra 4:4:4", "Alta 4:2:0", "Leve" };
    ImGui::SetNextItemWidth(114.0f);
    int cur_q = g_quality_idx;
    if (ImGui::Combo("##qual", &cur_q, qItems, 3)) {
        EnviarQualidadeAoHost(cur_q);
    }

    // Seletor de Resolucao Remota (se monitor do Host oferecer outras resolucoes!)
    if (!res_list.empty()) {
        ImGui::SameLine();
        char curResLabel[32];
        snprintf(curResLabel, sizeof(curResLabel), "%ux%u", g_cur_vid_w, g_cur_vid_h);
        ImGui::SetNextItemWidth(110.0f);
        if (ImGui::BeginCombo("##res_combo", g_cur_vid_w > 0 ? curResLabel : "Resolucao")) {
            if (ImGui::Selectable("Original (Restaurar)")) {
                EnviarResolucaoAoHost(0, 0);
            }
            ImGui::Separator();
            for (const auto& rstr : res_list) {
                bool sel = (rstr == curResLabel);
                if (ImGui::Selectable(rstr.c_str(), sel)) {
                    int rw = 0, rh = 0;
                    if (sscanf_s(rstr.c_str(), "%dx%d", &rw, &rh) == 2 && rw >= 1024 && rh >= 720) {
                        EnviarResolucaoAoHost(rw, rh);
                    }
                }
            }
            ImGui::EndCombo();
        }
    }

    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.145f, 0.168f, 0.228f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.205f, 0.238f, 0.320f, 1.0f));
    if (ImGui::Button(g_scale_1to1 ? "1:1 (F9)" : "Ajustar (F9)", ImVec2(102, 32))) g_scale_1to1 = !g_scale_1to1;
    ImGui::SameLine();
    if (ImGui::Button(g_sharpen_enabled ? "Nitidez: ON" : "Nitidez: OFF", ImVec2(104, 32))) g_sharpen_enabled = !g_sharpen_enabled;
    ImGui::SameLine();
    if (ImGui::Button(g_isFullscreen ? "Janela (F11)" : "Tela Cheia (F11)", ImVec2(118, 32))) AlternarTelaCheia(g_hWnd);
    ImGui::PopStyleColor(2);

    // Pill de Telemetria a direita
    char hud[256];
    double rtt = g_rtt_ms.load();
    snprintf(hud, sizeof(hud), "%ux%u • %.0f FPS • %.1f Mbps • %.1f ms • Dec %.1f ms • %s %s",
             g_cur_vid_w, g_cur_vid_h, g_fps, g_mbps,
             rtt >= 0.0 ? rtt : 0.0, g_last_dec_ms, enc.c_str(), chr.c_str());
    if (g_fontSmall) ImGui::PushFont(g_fontSmall);
    float textW = ImGui::CalcTextSize(hud).x;
    float rightX = ImGui::GetWindowWidth() - textW - 16.0f;
    if (rightX > ImGui::GetCursorPosX() + 12.0f) {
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
        ImGui::SetNextWindowPos(ImVec2(g_winW * 0.5f, g_winH * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::Begin("##WaitVideo", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
        ImGui::Text("Conectando SRTP/UDP com %s...", cname.c_str());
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
            return 0; // Mensagem de wakeup instantaneo quando chega frame decodificado

        case WM_MOUSEMOVE: {
            int mx = GET_X_LPARAM(lParam);
            int my = GET_Y_LPARAM(lParam);
            g_mouse_over_video = in_session && PontoDentroDoVideo(mx, my);
            if (g_mouse_over_video && !imgui_wants_mouse) {
                EnviarComandoMouseWebRTC(mx, my);
            }
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (in_session && g_mouse_over_video && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "left"} }).dump());
            return 0;
        case WM_LBUTTONUP:
            if (in_session && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "left"} }).dump());
            return 0;
        case WM_RBUTTONDOWN:
            if (in_session && g_mouse_over_video && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "right"} }).dump());
            return 0;
        case WM_RBUTTONUP:
            if (in_session && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "right"} }).dump());
            return 0;
        case WM_MBUTTONDOWN:
            if (in_session && g_mouse_over_video && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "middle"} }).dump());
            return 0;
        case WM_MBUTTONUP:
            if (in_session && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "middle"} }).dump());
            return 0;
        case WM_MOUSEWHEEL:
            if (in_session && g_mouse_over_video && !imgui_wants_mouse)
                webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_wheel"}, {"delta", GET_WHEEL_DELTA_WPARAM(wParam)} }).dump());
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_F11) { AlternarTelaCheia(hwnd); return 0; }
            if (in_session && wParam == VK_F10) { g_sharpen_enabled = !g_sharpen_enabled; return 0; }
            if (in_session && wParam == VK_F9) { g_scale_1to1 = !g_scale_1to1; return 0; }
            if (in_session && !imgui_wants_kbd)
                webrtc_pipeline::SendDataMessage(json({ {"action", "key_down"}, {"vk", static_cast<int>(wParam)} }).dump());
            return 0;
        case WM_SYSKEYDOWN:
            if (in_session && !imgui_wants_kbd)
                webrtc_pipeline::SendDataMessage(json({ {"action", "key_down"}, {"vk", static_cast<int>(wParam)} }).dump());
            return 0;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            if (wParam == VK_F9 || wParam == VK_F10 || wParam == VK_F11) return 0;
            if (in_session && !imgui_wants_kbd)
                webrtc_pipeline::SendDataMessage(json({ {"action", "key_up"}, {"vk", static_cast<int>(wParam)} }).dump());
            return 0;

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

    // Oculta janela preta de console em modo grafico normal (mantem em --list ou --console)
    if (!g_cli_list_only && !g_keep_console && g_cli_pin.empty()) {
        if (HWND hCon = GetConsoleWindow()) ShowWindow(hCon, SW_HIDE);
    }

    ix::initNetSystem();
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
                            } else if (act == "host_info") {
                                std::lock_guard<std::mutex> lock(g_info_mutex);
                                g_host_encoder = j.value("encoder", "h264");
                                g_host_chroma = j.value("chroma", "");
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
                    webrtc_pipeline::StartConnection();
                } else if (tipo == "error") {
                    std::string err = resposta.value("msg", "Host Indisponivel");
                    DesconectarSessaoAtual("Erro: " + err);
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
    wc.lpszClassName = L"RemoteNoobAdminProClass";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);

    g_hWnd = CreateWindowExW(
        0, L"RemoteNoobAdminProClass", L"Remote Noob Pro",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, g_winW, g_winH,
        NULL, NULL, GetModuleHandle(NULL), NULL
    );

    if (!g_hWnd || !InicializarD3D11(g_hWnd)) {
        g_webSocket.stop();
        timeEndPeriod(1);
        return 1;
    }

    AtivarBarraTituloEscuraWin11(g_hWnd);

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

    MSG msg = {};
    while (g_running) {
        // Durante sessao conectada: acorda em < 0.1ms no mouse/teclado ou novo frame (ZERO bloqueio VSync!)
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
            g_pSwapChain->ResizeBuffers(0, g_pendingW, g_pendingH, DXGI_FORMAT_UNKNOWN, 0);
            RecriarRenderTarget();
        }

        bool new_video_frame = false;
        if (g_app_state == AppState::CONNECTED) {
            DecodedFrame local_copy;
            {
                std::lock_guard<std::mutex> lock(g_dec_mutex);
                if (g_latest_frame.seq != g_last_rendered_seq && g_latest_frame.width > 0) {
                    local_copy = g_latest_frame;
                    g_last_rendered_seq = g_latest_frame.seq;
                    new_video_frame = true;
                }
            }

            if (new_video_frame) {
                if (g_texW != local_copy.width || g_texH != local_copy.height ||
                    g_texCW != local_copy.chromaW || g_texCH != local_copy.chromaH) {
                    CriarTexturasYUV(local_copy.width, local_copy.height, local_copy.chromaW, local_copy.chromaH);
                }
                if (g_pTexY && g_pTexU && g_pTexV) {
                    UploadPlanoCompacto(g_pTexY, local_copy.planeY.data(), local_copy.width, local_copy.height);
                    UploadPlanoCompacto(g_pTexU, local_copy.planeU.data(), local_copy.chromaW, local_copy.chromaH);
                    UploadPlanoCompacto(g_pTexV, local_copy.planeV.data(), local_copy.chromaW, local_copy.chromaH);
                    g_cur_vid_w = local_copy.width;
                    g_cur_vid_h = local_copy.height;
                    g_cur_cw = local_copy.chromaW;
                    g_cur_ch = local_copy.chromaH;
                    g_last_dec_ms = local_copy.dec_ms;
                    g_cur_full_range = local_copy.isFullRange;
                    g_has_video_frame = true;

                    fps_frames++;
                    fps_bytes += local_copy.encoded_bytes;
                    auto now = std::chrono::steady_clock::now();
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fps_t0).count();
                    if (ms >= 1000) {
                        g_fps = (fps_frames * 1000.0) / ms;
                        g_mbps = (fps_bytes * 8.0) / (ms * 1000.0);
                        fps_frames = 0;
                        fps_bytes = 0;
                        fps_t0 = now;
                    }
                }
            }
        }

        // Em sessao conectada: so redesenha/apresenta se chegou novo frame OU a cada 16ms para UI da barra
        auto now_frame = std::chrono::steady_clock::now();
        bool need_ui_tick = (g_app_state != AppState::CONNECTED) ||
            (std::chrono::duration_cast<std::chrono::milliseconds>(now_frame - last_ui_present).count() >= 16);

        if (!new_video_frame && !need_ui_tick) {
            continue;
        }
        last_ui_present = now_frame;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // Sincroniza forma do cursor local nativo (0 ms!) com o cursor do Host
        if (g_app_state == AppState::CONNECTED && g_mouse_over_video && !ImGui::GetIO().WantCaptureMouse) {
            std::string shape;
            {
                std::lock_guard<std::mutex> lock(g_cursor_mutex);
                shape = g_remote_cursor_shape;
            }
            ImGui::SetMouseCursor(MapearFormaCursorImGui(shape));
        }

        float toolbar_h = 0.0f;
        if (g_app_state == AppState::DASHBOARD) {
            DesenharDashboardModernoImGui();
        } else {
            DesenharBarraSessaoImGui(toolbar_h);
        }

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
                destW = static_cast<int>(g_cur_vid_w);
                destH = static_cast<int>(g_cur_vid_h);
                destX = (availW - destW) / 2;
                destY = topOffset + (availH - destH) / 2;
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
            g_pSwapChain->Present(0, 0); // Latencia ZERO durante a sessao!
        } else {
            g_pSwapChain->Present(1, 0); // VSync suave no Dashboard (baixo consumo de GPU)
        }
    }

    g_running = false;
    g_enc_cv.notify_all();
    g_webSocket.stop();
    webrtc_pipeline::Shutdown();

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
