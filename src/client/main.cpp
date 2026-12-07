#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <vector>
#include <queue>
#include <set>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <algorithm>
#include <cstring>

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
#include "../core/network/webrtc_pipeline.hpp"
#include "file_service.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {
    // Endereco embutido para o cliente rodar baixando APENAS o remote_noob.exe
    std::string g_server_url = "ws://192.168.20.110:9314";
    std::string g_forced_encoder;
    ix::WebSocket g_webSocket;

    std::atomic<bool> g_session_active{ false };
    std::atomic<bool> g_video_track_open{ false };
    std::atomic<bool> g_force_keyframe{ true };
    std::atomic<bool> g_quality_dirty{ false };
    std::atomic<bool> g_disable_nvenc_bgr0{ false };
    std::atomic<int64_t> g_last_input_ms{ 0 };
    bool g_use_test_pattern = false;
    bool g_force_gdi = false;
    bool g_silent_mode = false;

    std::mutex g_session_mutex;
    std::thread g_video_thread;

    // Fila serializada de sinalizacao (evita race condition entre peer_disconnected, connected_by_viewer e offer)
    std::mutex g_sig_mutex;
    std::condition_variable g_sig_cv;
    std::queue<std::string> g_sig_queue;
    std::atomic<bool> g_host_running{ true };

    std::mutex g_status_mutex;
    std::string g_last_host_status;
    std::chrono::steady_clock::time_point g_last_status_tp{};

    std::mutex g_quality_mutex;
    // "ultra_444", "game_60", "high", "potato"
    std::string g_quality_mode = "game_60";

    std::string g_active_encoder_name = "unknown";
    std::string g_active_chroma = "4:2:0";
    std::string g_active_capture_mode = "DXGI";
    int g_active_width = 0;
    int g_active_height = 0;

    std::mutex g_res_mutex;
    bool g_resolution_changed = false;

    remote_files::HostFileService g_file_service;
}

int64_t AgoraMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Vincula a thread atual ao desktop de entrada ativo (recupera captura e SendInput apos RDP/UAC/Lock!)
bool SincronizarDesktopDeEntrada() {
    HDESK hInput = OpenInputDesktop(0, FALSE,
        DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP |
        DESKTOP_CREATEMENU | DESKTOP_CREATEWINDOW | DESKTOP_ENUMERATE | DESKTOP_HOOKCONTROL);
    if (!hInput) hInput = OpenInputDesktop(0, FALSE, GENERIC_READ | GENERIC_WRITE);
    if (!hInput) hInput = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    if (!hInput) return false;

    HDESK hCurrent = GetThreadDesktop(GetCurrentThreadId());
    WCHAR curName[128] = {}, inpName[128] = {};
    DWORD curLen = 0, inpLen = 0;
    bool same = false;
    if (hCurrent &&
        GetUserObjectInformationW(hCurrent, UOI_NAME, curName, sizeof(curName), &curLen) &&
        GetUserObjectInformationW(hInput, UOI_NAME, inpName, sizeof(inpName), &inpLen)) {
        same = (_wcsicmp(curName, inpName) == 0);
    }

    if (same) {
        CloseDesktop(hInput);
        return true;
    }

    thread_local HDESK t_owned_desk = nullptr;
    if (SetThreadDesktop(hInput)) {
        if (t_owned_desk && t_owned_desk != hInput) {
            CloseDesktop(t_owned_desk);
        }
        t_owned_desk = hInput;
        return true;
    }
    CloseDesktop(hInput);
    return false;
}

// Carregamento dinamico de wtsapi32.dll (zero DLL extra no dumpbin, compativel Win7/10/11)
bool SessaoWindowsEstaDesconectada() {
    static HMODULE hWts = LoadLibraryW(L"wtsapi32.dll");
    if (!hWts) return false;

    using FnQuery = BOOL(WINAPI*)(HANDLE, DWORD, int, LPWSTR*, DWORD*);
    using FnFree = VOID(WINAPI*)(PVOID);
    static auto fnQuery = reinterpret_cast<FnQuery>(GetProcAddress(hWts, "WTSQuerySessionInformationW"));
    static auto fnFree = reinterpret_cast<FnFree>(GetProcAddress(hWts, "WTSFreeMemory"));
    if (!fnQuery || !fnFree) return false;

    LPWSTR pBuf = nullptr;
    DWORD bytes = 0;
    // WTS_CURRENT_SERVER_HANDLE = NULL, WTS_CURRENT_SESSION = (DWORD)-1, WTSConnectState = 8
    if (fnQuery(NULL, static_cast<DWORD>(-1), 8, &pBuf, &bytes) && pBuf && bytes >= sizeof(int)) {
        int state = *reinterpret_cast<int*>(pBuf);
        fnFree(pBuf);
        return (state == 4); // WTSDisconnected == 4
    }
    if (pBuf) fnFree(pBuf);
    return false;
}

void EnviarStatusHost(const std::string& msg, bool force = false) {
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_status_mutex);
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_last_status_tp).count();
        if (!force && msg == g_last_host_status && elapsed < 2500) return;
        g_last_host_status = msg;
        g_last_status_tp = now;
    }
    if (!msg.empty()) {
        std::cout << "[REMOTE STATUS] " << msg << std::endl;
    }
    webrtc_pipeline::SendDataMessage(json({ {"action", "host_status"}, {"msg", msg} }).dump());
}

void AcordarDisplaySemMoverMouse() {
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dx = 0;
    in.mi.dy = 0;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &in, sizeof(INPUT));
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
                std::cout << "[REMOTE] Config carregada de " << path.string() << " -> " << g_server_url << std::endl;
                break;
            } catch (...) {}
        }
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--server" && i + 1 < argc) g_server_url = argv[++i];
        else if (arg == "--encoder" && i + 1 < argc) g_forced_encoder = argv[++i];
        else if (arg == "--quality" && i + 1 < argc) g_quality_mode = argv[++i];
        else if (arg == "--test-pattern") g_use_test_pattern = true;
        else if (arg == "--gdi") g_force_gdi = true;
        else if (arg == "--silent" || arg == "--tray") g_silent_mode = true;
    }
}

std::string ObterIdFixoDoWindows() {
    HKEY hKey;
    char buffer[256] = {};
    DWORD bufferSize = sizeof(buffer);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Cryptography", 0, KEY_READ | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExA(hKey, "MachineGuid", NULL, NULL, (LPBYTE)buffer, &bufferSize) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            size_t hash = std::hash<std::string>{}(std::string(buffer));
            return std::to_string(100000000 + (hash % 900000000));
        }
        RegCloseKey(hKey);
    }
    return "123456789";
}

std::string ObterNomePC() {
    char buf[256] = {};
    DWORD sz = sizeof(buf);
    if (GetComputerNameA(buf, &sz) && sz > 0) return std::string(buf, sz);
    return "Windows-PC";
}

std::string ObterNomeUsuario() {
    char buf[256] = {};
    DWORD sz = sizeof(buf);
    if (GetUserNameA(buf, &sz) && sz > 1) return std::string(buf, sz - 1);
    return "";
}

std::string ObterResolucaoAtual() {
    return std::to_string(GetSystemMetrics(SM_CXSCREEN)) + "x" + std::to_string(GetSystemMetrics(SM_CYSCREEN));
}

std::vector<std::string> ListarResolucoesSuportadas() {
    std::set<std::pair<int, int>, std::greater<std::pair<int, int>>> modes;
    DEVMODEA dm = {};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsA(NULL, i, &dm); ++i) {
        if (dm.dmBitsPerPel == 32 && dm.dmPelsWidth >= 1024 && dm.dmPelsHeight >= 720) {
            modes.insert({ static_cast<int>(dm.dmPelsWidth), static_cast<int>(dm.dmPelsHeight) });
        }
    }
    std::vector<std::string> res;
    for (const auto& m : modes) res.push_back(std::to_string(m.first) + "x" + std::to_string(m.second));
    return res;
}

bool AlterarResolucaoTemporaria(int w, int h) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    DEVMODEA dm = {};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm)) return false;
    dm.dmPelsWidth = static_cast<DWORD>(w);
    dm.dmPelsHeight = static_cast<DWORD>(h);
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    LONG rc = ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN);
    if (rc == DISP_CHANGE_SUCCESSFUL) {
        g_resolution_changed = true;
        return true;
    }
    return false;
}

void RestaurarResolucaoOriginal() {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (g_resolution_changed) {
        ChangeDisplaySettingsA(NULL, 0);
        g_resolution_changed = false;
    }
}

int64_t CalcularMaxBitrate(int width, int height) {
    int64_t pixels = static_cast<int64_t>(width) * height;
    if (pixels >= 3840LL * 2160LL) return 38000000;
    if (pixels >= 2560LL * 1440LL) return 26000000;
    if (pixels >= 1920LL * 1080LL) return 18000000;
    return 12000000;
}

// Conversor RAPIDO com SIMD AVX2/SSE2 (20x mais rapido que SWS_FULL_CHR_H_INT em 1080p!)
SwsContext* CriarSwsRapidoBT709(int src_w, int src_h, int dst_w, int dst_h, AVPixelFormat dst_fmt) {
    if (dst_fmt == AV_PIX_FMT_BGR0 && src_w == dst_w && src_h == dst_h) {
        return nullptr; // Zero sws_scale! Copiamos BGRA direto para a GPU NVENC!
    }
    SwsContext* ctx = sws_getContext(
        src_w, src_h, AV_PIX_FMT_BGRA,
        dst_w, dst_h, dst_fmt,
        SWS_FAST_BILINEAR,
        nullptr, nullptr, nullptr
    );
    if (ctx) {
        const int* inv_table = sws_getCoefficients(SWS_CS_ITU709);
        const int* table = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(ctx, inv_table, 1, table, 1, 0, 1 << 16, 1 << 16);
    }
    return ctx;
}

void CalcularDimensoesEncoder(int capture_w, int capture_h, int& enc_w, int& enc_h) {
    std::string qmode;
    {
        std::lock_guard<std::mutex> lock(g_quality_mutex);
        qmode = g_quality_mode;
    }
    if (qmode == "potato" && capture_w > 1280) {
        double scale = 1280.0 / static_cast<double>(capture_w);
        enc_w = 1280;
        enc_h = (static_cast<int>(capture_h * scale) + 1) & ~1;
    } else {
        enc_w = capture_w & ~1;
        enc_h = capture_h & ~1;
    }
}

void EnviarHostInfo() {
    std::string qmode;
    {
        std::lock_guard<std::mutex> lock(g_quality_mutex);
        qmode = g_quality_mode;
    }
    json info = {
        {"action", "host_info"},
        {"encoder", g_active_encoder_name + " [" + g_active_capture_mode + "]"},
        {"chroma", g_active_chroma},
        {"quality", qmode},
        {"width", g_active_width},
        {"height", g_active_height},
        {"resolutions", ListarResolucoesSuportadas()}
    };
    webrtc_pipeline::SendDataMessage(info.dump());
}

void SincronizarFormaCursor(std::string& last_shape) {
    static const struct { const char* name; LPCSTR idc; } kCursorMap[] = {
        { "arrow",    IDC_ARROW },
        { "ibeam",    IDC_IBEAM },
        { "hand",     IDC_HAND },
        { "wait",     IDC_WAIT },
        { "appstart", IDC_APPSTARTING },
        { "cross",    IDC_CROSS },
        { "sizewe",   IDC_SIZEWE },
        { "sizens",   IDC_SIZENS },
        { "sizenwse", IDC_SIZENWSE },
        { "sizenesw", IDC_SIZENESW },
        { "sizeall",  IDC_SIZEALL },
        { "no",       IDC_NO }
    };

    CURSORINFO ci = { sizeof(CURSORINFO) };
    std::string detected = "arrow";
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) {
        // Jogo 3D ou fullscreen ocultou o cursor do Windows -> oculta cursor local no Admin!
        detected = "hidden";
    } else {
        for (const auto& entry : kCursorMap) {
            if (ci.hCursor == LoadCursorA(NULL, entry.idc)) {
                detected = entry.name;
                break;
            }
        }
    }
    if (detected != last_shape) {
        last_shape = detected;
        webrtc_pipeline::SendDataMessage(json({ {"action", "cursor_shape"}, {"shape", detected} }).dump());
    }
}

// Configura o melhor encoder H.264: NVENC usa BGR0 direto na GPU (0 ms sws_scale -> 60 FPS reais!)
AVCodecContext* AbrirMelhorEncoderH264(int capture_w, int capture_h, int enc_w, int enc_h) {
    std::string qmode;
    {
        std::lock_guard<std::mutex> lock(g_quality_mutex);
        qmode = g_quality_mode;
    }

    const bool want_444 = (qmode == "ultra_444");
    const bool is_game = (qmode == "game_60");
    const bool is_potato = (qmode == "potato");
    const bool same_size = (capture_w == enc_w && capture_h == enc_h);

    int64_t max_bitrate = CalcularMaxBitrate(enc_w, enc_h);
    if (is_potato) max_bitrate = 4500000;
    else if (is_game) max_bitrate = static_cast<int64_t>(max_bitrate * 1.35);
    else if (want_444) max_bitrate = static_cast<int64_t>(max_bitrate * 1.30);

    auto tentar_abrir = [&](const char* codec_name, bool require_mf_hw, bool use_444, bool nvenc_bgr0) -> AVCodecContext* {
        const AVCodec* codec = avcodec_find_encoder_by_name(codec_name);
        if (!codec) return nullptr;

        AVCodecContext* c = avcodec_alloc_context3(codec);
        if (!c) return nullptr;

        c->width = enc_w;
        c->height = enc_h;
        c->time_base = { 1, 90000 };
        c->framerate = { 60, 1 };
        c->gop_size = is_game ? 180 : 240;
        c->max_b_frames = 0;
        c->bit_rate = 0;
        c->rc_max_rate = max_bitrate;
        c->rc_buffer_size = static_cast<int>(max_bitrate / 2); // Respiro VBV para 60 FPS sem queda em giros rapidos
        c->slices = 4; // 4 slices paralelos -> decode multi-thread FF_THREAD_SLICE com 0ms de latencia no Admin!
        c->pix_fmt = use_444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;
        c->color_range = AVCOL_RANGE_JPEG;
        c->colorspace = AVCOL_SPC_BT709;
        c->color_primaries = AVCOL_PRI_BT709;
        c->color_trc = AVCOL_TRC_BT709;

        std::string name(codec_name);
        if (name == "h264_nvenc") {
            // NVENC BGR0: 0.0 ms na CPU! A propria GPU NVIDIA converte BGRA -> YUV em < 0.3 ms!
            if (nvenc_bgr0 && same_size && !g_disable_nvenc_bgr0.load()) {
                c->pix_fmt = AV_PIX_FMT_BGR0;
            } else {
                c->pix_fmt = use_444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_NV12;
            }
            av_opt_set(c->priv_data, "preset", (is_game || is_potato) ? "p1" : "p2", 0);
            av_opt_set(c->priv_data, "tune", "ull", 0);
            av_opt_set(c->priv_data, "profile", use_444 ? "high444p" : "high", 0);
            av_opt_set(c->priv_data, "zerolatency", "1", 0);
            av_opt_set(c->priv_data, "delay", "0", 0);
            av_opt_set(c->priv_data, "spatial-aq", "0", 0);
            av_opt_set(c->priv_data, "temporal-aq", "0", 0);
            av_opt_set(c->priv_data, "b_ref_mode", "disabled", 0);
            if (is_game) {
                // VBR + CQ 21: mantem 60 FPS cravados em movimento rapido sem estourar rajada UDP
                av_opt_set(c->priv_data, "rc", "vbr", 0);
                av_opt_set(c->priv_data, "cq", "21", 0);
            } else {
                av_opt_set(c->priv_data, "rc", "constqp", 0);
                av_opt_set(c->priv_data, "qp", is_potato ? "25" : (use_444 ? "15" : "17"), 0);
            }
            av_opt_set(c->priv_data, "repeat-headers", "1", 0);
            av_opt_set(c->priv_data, "forced-idr", "1", 0);
        } else if (name == "h264_qsv") {
            if (use_444) { avcodec_free_context(&c); return nullptr; }
            c->pix_fmt = AV_PIX_FMT_NV12;
            av_opt_set(c->priv_data, "preset", "veryfast", 0);
            av_opt_set(c->priv_data, "profile", "high", 0);
            av_opt_set(c->priv_data, "low_power", "1", 0);
            av_opt_set(c->priv_data, "look_ahead", "0", 0);
            av_opt_set(c->priv_data, "global_quality", is_potato ? "25" : (is_game ? "20" : "17"), 0);
            av_opt_set(c->priv_data, "forced_idr", "1", 0);
        } else if (name == "h264_amf") {
            if (use_444) { avcodec_free_context(&c); return nullptr; }
            c->pix_fmt = AV_PIX_FMT_NV12;
            av_opt_set(c->priv_data, "usage", "ultralowlatency", 0);
            av_opt_set(c->priv_data, "quality", "speed", 0);
            av_opt_set(c->priv_data, "rc", "cqp", 0);
            const char* q = is_potato ? "25" : (is_game ? "20" : "17");
            av_opt_set(c->priv_data, "qp_i", q, 0);
            av_opt_set(c->priv_data, "qp_p", q, 0);
            av_opt_set(c->priv_data, "header_insertion_mode", "idr", 0);
        } else if (name == "h264_mf") {
            if (use_444) { avcodec_free_context(&c); return nullptr; }
            c->pix_fmt = AV_PIX_FMT_NV12;
            c->bit_rate = max_bitrate;
            av_opt_set(c->priv_data, "hw_encoding", require_mf_hw ? "1" : "0", 0);
            av_opt_set(c->priv_data, "scenario", "live_streaming", 0);
            av_opt_set(c->priv_data, "rate_control", "quality", 0);
            av_opt_set(c->priv_data, "quality", is_potato ? "68" : (is_game ? "86" : "93"), 0);
        } else if (name == "libx264") {
            c->pix_fmt = use_444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;
            c->thread_count = std::min(8, std::max(2, static_cast<int>(std::thread::hardware_concurrency())));
            c->thread_type = FF_THREAD_SLICE;
            av_opt_set(c->priv_data, "preset", (is_game || is_potato) ? "ultrafast" : "superfast", 0);
            av_opt_set(c->priv_data, "tune", "zerolatency", 0);
            av_opt_set(c->priv_data, "profile", use_444 ? "high444" : "high", 0);
            av_opt_set(c->priv_data, "crf", is_potato ? "25" : (is_game ? "20" : (use_444 ? "15" : "17")), 0);
            std::string params =
                "rc-lookahead=0:sync-lookahead=0:sliced-threads=1:slices=4:repeat-headers=1:"
                "annexb=1:bframes=0:ref=1:scenecut=0:vbv-maxrate=" +
                std::to_string(max_bitrate / 1000) +
                ":vbv-bufsize=" + std::to_string(max_bitrate / 2000);
            av_opt_set(c->priv_data, "x264-params", params.c_str(), 0);
        }

        if (avcodec_open2(c, codec, NULL) == 0) {
            g_active_encoder_name = name + (name == "h264_mf" && require_mf_hw ? "(hw)" : "")
                                         + (c->pix_fmt == AV_PIX_FMT_BGR0 ? "(gpu)" : "");
            g_active_chroma = use_444 ? "4:4:4" : "4:2:0";
            g_active_width = enc_w;
            g_active_height = enc_h;
            std::cout << "[REMOTE] Encoder H.264 ativo: " << g_active_encoder_name
                      << " " << g_active_chroma << " (" << enc_w << "x" << enc_h
                      << " | modo=" << qmode << ")" << std::endl;
            EnviarHostInfo();
            return c;
        }

        avcodec_free_context(&c);
        return nullptr;
    };

    if (!g_forced_encoder.empty()) {
        if (want_444) {
            if (AVCodecContext* ctx = tentar_abrir(g_forced_encoder.c_str(), false, true, true)) return ctx;
            if (AVCodecContext* ctx = tentar_abrir(g_forced_encoder.c_str(), false, true, false)) return ctx;
        }
        if (AVCodecContext* ctx = tentar_abrir(g_forced_encoder.c_str(), false, false, true)) return ctx;
        if (AVCodecContext* ctx = tentar_abrir(g_forced_encoder.c_str(), false, false, false)) return ctx;
    }

    if (want_444) {
        // Para 4:4:4 Full Range real no NVENC, usa YUV444P (com SWS_FAST_BILINEAR SIMD rapido)
        if (AVCodecContext* ctx = tentar_abrir("h264_nvenc", false, true, false)) return ctx;
        if (AVCodecContext* ctx = tentar_abrir("libx264", false, true, false)) return ctx;
    }

    struct Candidate { const char* name; bool mf_hw; bool bgr0; };
    const Candidate candidates[] = {
        { "h264_nvenc", false, true  }, // Zero sws_scale na CPU!
        { "h264_nvenc", false, false },
        { "h264_qsv",   false, false },
        { "h264_amf",   false, false },
        { "h264_mf",    true,  false },
        { "libx264",    false, false },
        { "h264_mf",    false, false }
    };

    for (const auto& cand : candidates) {
        if (AVCodecContext* ctx = tentar_abrir(cand.name, cand.mf_hw, false, cand.bgr0)) return ctx;
    }
    return nullptr;
}

void PreencherFrameDeBGRA(AVCodecContext* c, SwsContext* sws_ctx, AVFrame* frame,
                          const uint8_t* bgra_ptr, int bgra_pitch, int capture_w, int capture_h) {
    av_frame_make_writable(frame);
    if (c->pix_fmt == AV_PIX_FMT_BGR0 && !sws_ctx) {
        // Caminho ZERO sws_scale: copia direta para a GPU NVENC (~0.3 ms em 1080p!)
        const int row_bytes = capture_w * 4;
        if (frame->linesize[0] == bgra_pitch && bgra_pitch == row_bytes) {
            std::memcpy(frame->data[0], bgra_ptr, static_cast<size_t>(row_bytes) * capture_h);
        } else {
            for (int y = 0; y < capture_h; ++y) {
                std::memcpy(frame->data[0] + y * frame->linesize[0],
                            bgra_ptr + y * bgra_pitch, row_bytes);
            }
        }
    } else if (sws_ctx) {
        const uint8_t* src[1] = { bgra_ptr };
        int src_linesize[1] = { bgra_pitch };
        sws_scale(sws_ctx, src, src_linesize, 0, capture_h, frame->data, frame->linesize);
    }
}

bool CodificarEEnviar(AVCodecContext* c, AVFrame* frame, AVPacket* pkt,
                      uint64_t elapsed_us, uint64_t& sent_count) {
    if (!c || !frame || !pkt) return false;
    frame->pts = static_cast<int64_t>((elapsed_us * 90ULL) / 1000ULL);
    frame->pict_type = g_force_keyframe.exchange(false) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

    int rc = avcodec_send_frame(c, frame);
    if (rc < 0) {
        std::cerr << "[REMOTE ERRO] avcodec_send_frame falhou (rc=" << rc << ")" << std::endl;
        return false;
    }

    while (avcodec_receive_packet(c, pkt) == 0) {
        webrtc_pipeline::SendVideoFrame(pkt->data, pkt->size, elapsed_us);
        sent_count++;
        if (sent_count <= 5 || sent_count % 300 == 0) {
            std::cout << "[REMOTE] Frame RTP #" << sent_count
                      << " (" << pkt->size << " bytes"
                      << ((pkt->flags & AV_PKT_FLAG_KEY) ? " | IDR" : "")
                      << " | " << g_active_capture_mode << ")" << std::endl;
        }
        av_packet_unref(pkt);
    }
    return true;
}

void ProcessoDeVideoTestPattern() {
    const int capture_w = 1920, capture_h = 1080;
    int enc_w = 1920, enc_h = 1080;
    CalcularDimensoesEncoder(capture_w, capture_h, enc_w, enc_h);

    AVCodecContext* c = AbrirMelhorEncoderH264(capture_w, capture_h, enc_w, enc_h);
    if (!c) return;

    std::vector<uint8_t> bgra(static_cast<size_t>(capture_w) * capture_h * 4, 0);
    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
    av_frame_get_buffer(frame, 0);
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws_ctx = CriarSwsRapidoBT709(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);

    auto start_tp = std::chrono::steady_clock::now();
    uint64_t sent_count = 0, tick = 0;

    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoTrackOpen()) { Sleep(10); continue; }
        if (g_quality_dirty.exchange(false)) {
            CalcularDimensoesEncoder(capture_w, capture_h, enc_w, enc_h);
            if (AVCodecContext* new_c = AbrirMelhorEncoderH264(capture_w, capture_h, enc_w, enc_h)) {
                avcodec_free_context(&c); c = new_c;
                av_frame_unref(frame);
                frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
                av_frame_get_buffer(frame, 0);
                if (sws_ctx) sws_freeContext(sws_ctx);
                sws_ctx = CriarSwsRapidoBT709(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);
                g_force_keyframe = true;
            }
        }
        auto t0 = std::chrono::steady_clock::now();
        // Atualiza so uma faixa animada para nao gastar CPU gerando 1080p sintetico
        int bandY = static_cast<int>((tick * 16) % capture_h);
        for (int dy = 0; dy < 32 && bandY + dy < capture_h; ++dy) {
            uint8_t* row = bgra.data() + static_cast<size_t>(bandY + dy) * capture_w * 4;
            uint8_t r = static_cast<uint8_t>((tick * 7) & 0xFF);
            uint8_t g = static_cast<uint8_t>((tick * 13) & 0xFF);
            uint8_t b = static_cast<uint8_t>((tick * 19) & 0xFF);
            for (int x = 0; x < capture_w; ++x) {
                row[x * 4 + 0] = b; row[x * 4 + 1] = g; row[x * 4 + 2] = r; row[x * 4 + 3] = 255;
            }
        }
        tick++;

        PreencherFrameDeBGRA(c, sws_ctx, frame, bgra.data(), capture_w * 4, capture_w, capture_h);
        uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(t0 - start_tp).count();
        CodificarEEnviar(c, frame, pkt, elapsed_us, sent_count);

        auto frame_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (frame_ms < 16) Sleep(static_cast<DWORD>(16 - frame_ms));
    }

    if (sws_ctx) sws_freeContext(sws_ctx);
    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
}

struct GdiCapturer {
    HDC hScreenDC = nullptr;
    HDC hMemDC = nullptr;
    HBITMAP hBitmap = nullptr;
    HGDIOBJ hOldBmp = nullptr;
    void* pBits = nullptr;
    int width = 0;
    int height = 0;

    void ReleaseDCOnly() {
        if (hScreenDC) {
            ReleaseDC(NULL, hScreenDC);
            hScreenDC = nullptr;
        }
    }

    void ReleaseAll() {
        if (hMemDC && hOldBmp) {
            SelectObject(hMemDC, hOldBmp);
            hOldBmp = nullptr;
        }
        if (hBitmap) {
            DeleteObject(hBitmap);
            hBitmap = nullptr;
        }
        if (hMemDC) {
            DeleteDC(hMemDC);
            hMemDC = nullptr;
        }
        ReleaseDCOnly();
        pBits = nullptr;
        width = 0;
        height = 0;
    }

    ~GdiCapturer() { ReleaseAll(); }

    bool EnsureSurface(int& out_w, int& out_h) {
        int cur_w = GetSystemMetrics(SM_CXSCREEN);
        int cur_h = GetSystemMetrics(SM_CYSCREEN);
        if (cur_w < 64 || cur_h < 64) {
            SincronizarDesktopDeEntrada();
            cur_w = GetSystemMetrics(SM_CXSCREEN);
            cur_h = GetSystemMetrics(SM_CYSCREEN);
            if (cur_w < 64 || cur_h < 64) return false;
        }

        if (!hScreenDC || !hMemDC || !hBitmap || !pBits || cur_w != width || cur_h != height) {
            ReleaseAll();
            hScreenDC = GetDC(NULL);
            if (!hScreenDC) {
                SincronizarDesktopDeEntrada();
                hScreenDC = GetDC(NULL);
                if (!hScreenDC) return false;
            }
            hMemDC = CreateCompatibleDC(hScreenDC);
            if (!hMemDC) { ReleaseAll(); return false; }

            BITMAPINFO bmi = {};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = cur_w;
            bmi.bmiHeader.biHeight = -cur_h;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            hBitmap = CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
            if (!hBitmap || !pBits) { ReleaseAll(); return false; }
            hOldBmp = SelectObject(hMemDC, hBitmap);
            width = cur_w;
            height = cur_h;
        }
        out_w = width;
        out_h = height;
        return true;
    }

    bool Capture(int& out_w, int& out_h) {
        if (!EnsureSurface(out_w, out_h)) return false;
        if (BitBlt(hMemDC, 0, 0, width, height, hScreenDC, 0, 0, SRCCOPY)) {
            return true;
        }
        // Desktop pode ter mudado (RDP / UAC / Lock): resincroniza HDESK e reabre DC uma vez
        ReleaseDCOnly();
        SincronizarDesktopDeEntrada();
        hScreenDC = GetDC(NULL);
        if (!hScreenDC) return false;
        return BitBlt(hMemDC, 0, 0, width, height, hScreenDC, 0, 0, SRCCOPY) != FALSE;
    }

    const uint8_t* Data() const { return reinterpret_cast<const uint8_t*>(pBits); }
};

bool ExisteOutputDXGIAtivo() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory) return false;
    bool found = false;
    for (UINT i = 0; !found; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        if (adapter) {
            IDXGIOutput* out = nullptr;
            if (SUCCEEDED(adapter->EnumOutputs(0, &out)) && out) {
                found = true;
                out->Release();
            }
            adapter->Release();
        }
    }
    factory->Release();
    return found;
}

void ProcessoDeVideo() {
    timeBeginPeriod(1);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SincronizarDesktopDeEntrada();
    AcordarDisplaySemMoverMouse();
    struct ThreadGuard {
        ~ThreadGuard() {
            SetThreadExecutionState(ES_CONTINUOUS);
            CoUninitialize();
            timeEndPeriod(1);
        }
    } guard;

    while (g_session_active && !(g_video_track_open.load() || webrtc_pipeline::IsVideoTrackOpen())) {
        Sleep(5);
    }
    if (!g_session_active) return;

    if (g_use_test_pattern) {
        g_active_capture_mode = "TEST";
        ProcessoDeVideoTestPattern();
        return;
    }

    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    IDXGIOutput1* pDxgiOutput1 = nullptr;
    IDXGIOutputDuplication* pDeskDupl = nullptr;
    ID3D11Texture2D* pStagingTexture = nullptr;
    GdiCapturer gdi;

    int dxgi_w = 0, dxgi_h = 0;
    enum class CapMode { DXGI, GDI };
    CapMode mode = g_force_gdi ? CapMode::GDI : CapMode::DXGI;

    // =================== PIPELINE ASSINCRONO 2 THREADS (CAPTURA <-> ENCODE/SRTP) ===================
    // Zero malloc por frame: dois buffers BGRA pre-alocados trocados via swap (< 0.001 ms de lock!)
    struct AsyncFrameBridge {
        std::mutex mtx;
        std::condition_variable cv;
        std::vector<uint8_t> pending_bgra;
        int pending_w = 0;
        int pending_h = 0;
        uint64_t pending_seq = 0;
        bool stop = false;
        std::atomic<bool> encoder_ready{ false };
        std::atomic<uint64_t> sent_count{ 0 };
    } bridge;

    std::vector<uint8_t> cap_scratch;

    auto push_frame_to_encoder = [&](const uint8_t* src, int src_pitch, int w, int h) {
        if (!src || w < 64 || h < 64) return;
        const size_t row_bytes = static_cast<size_t>(w) * 4;
        const size_t total_bytes = row_bytes * static_cast<size_t>(h);
        if (cap_scratch.size() != total_bytes) cap_scratch.resize(total_bytes);
        if (src_pitch == static_cast<int>(row_bytes)) {
            std::memcpy(cap_scratch.data(), src, total_bytes);
        } else {
            for (int y = 0; y < h; ++y) {
                std::memcpy(cap_scratch.data() + static_cast<size_t>(y) * row_bytes,
                            src + static_cast<size_t>(y) * src_pitch, row_bytes);
            }
        }
        {
            std::lock_guard<std::mutex> lock(bridge.mtx);
            bridge.pending_bgra.swap(cap_scratch);
            bridge.pending_w = w;
            bridge.pending_h = h;
            bridge.pending_seq++;
        }
        bridge.cv.notify_one();
    };

    auto start_tp = std::chrono::steady_clock::now();

    std::thread encode_thread([&]() {
        timeBeginPeriod(1);
        AVCodecContext* c = nullptr;
        AVFrame* frame = av_frame_alloc();
        AVPacket* pkt = av_packet_alloc();
        SwsContext* sws_ctx = nullptr;
        std::vector<uint8_t> work_bgra;
        int capture_w = 0, capture_h = 0, enc_w = 0, enc_h = 0;
        uint64_t last_seq = 0;
        uint64_t local_sent = 0;
        bool has_frame_ready = false;
        auto last_enc_tp = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);

        auto ensure_encoder = [&](int new_w, int new_h, bool force_reopen) -> bool {
            if (new_w < 64 || new_h < 64) return false;
            int target_enc_w = 0, target_enc_h = 0;
            CalcularDimensoesEncoder(new_w, new_h, target_enc_w, target_enc_h);

            bool need_reopen = (!c || force_reopen || new_w != capture_w || new_h != capture_h ||
                                target_enc_w != enc_w || target_enc_h != enc_h);
            if (!need_reopen) return true;

            capture_w = new_w;
            capture_h = new_h;
            enc_w = target_enc_w;
            enc_h = target_enc_h;

            AVCodecContext* new_c = AbrirMelhorEncoderH264(capture_w, capture_h, enc_w, enc_h);
            if (!new_c) return false;
            if (c) avcodec_free_context(&c);
            c = new_c;
            av_frame_unref(frame);
            frame->format = c->pix_fmt;
            frame->width = c->width;
            frame->height = c->height;
            av_frame_get_buffer(frame, 0);
            if (sws_ctx) sws_freeContext(sws_ctx);
            sws_ctx = CriarSwsRapidoBT709(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);
            g_force_keyframe = true;
            bridge.encoder_ready = true;
            return true;
        };

        while (g_session_active) {
            bool got_new = false;
            int fw = 0, fh = 0;
            {
                std::unique_lock<std::mutex> lock(bridge.mtx);
                bridge.cv.wait_for(lock, std::chrono::milliseconds(30), [&]() {
                    return bridge.stop || !g_session_active || bridge.pending_seq != last_seq || g_force_keyframe.load();
                });
                if (bridge.stop || !g_session_active) break;
                if (bridge.pending_seq != last_seq && !bridge.pending_bgra.empty()) {
                    work_bgra.swap(bridge.pending_bgra);
                    fw = bridge.pending_w;
                    fh = bridge.pending_h;
                    last_seq = bridge.pending_seq;
                    got_new = true;
                }
            }

            if (!webrtc_pipeline::IsVideoTrackOpen()) { Sleep(8); continue; }

            bool qual_dirty = g_quality_dirty.exchange(false);
            if (got_new) {
                if (!ensure_encoder(fw, fh, qual_dirty)) { Sleep(50); continue; }
                PreencherFrameDeBGRA(c, sws_ctx, frame, work_bgra.data(), fw * 4, capture_w, capture_h);
                has_frame_ready = true;
            } else if (qual_dirty && capture_w >= 64 && capture_h >= 64 && !work_bgra.empty()) {
                if (ensure_encoder(capture_w, capture_h, true)) {
                    PreencherFrameDeBGRA(c, sws_ctx, frame, work_bgra.data(), capture_w * 4, capture_w, capture_h);
                    has_frame_ready = true;
                }
            }

            auto now_enc = std::chrono::steady_clock::now();
            auto ms_since_last = std::chrono::duration_cast<std::chrono::milliseconds>(now_enc - last_enc_tp).count();
            bool need_kf = g_force_keyframe.load();
            bool need_ka = has_frame_ready && (ms_since_last >= 1000);

            if (has_frame_ready && c && (got_new || need_kf || need_ka)) {
                // Pacing leve para nao passar de ~65 FPS e saturar UDP em cenas super leves
                if (got_new && !need_kf && ms_since_last < 13) {
                    Sleep(static_cast<DWORD>(13 - ms_since_last));
                    now_enc = std::chrono::steady_clock::now();
                }
                uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(now_enc - start_tp).count();
                if (!CodificarEEnviar(c, frame, pkt, elapsed_us, local_sent)) {
                    if (c && c->pix_fmt == AV_PIX_FMT_BGR0) {
                        std::cout << "[REMOTE] NVENC BGR0 falhou; alternando para NV12/fallback..." << std::endl;
                        g_disable_nvenc_bgr0 = true;
                    }
                    if (ensure_encoder(capture_w, capture_h, true) && !work_bgra.empty()) {
                        PreencherFrameDeBGRA(c, sws_ctx, frame, work_bgra.data(), capture_w * 4, capture_w, capture_h);
                    }
                } else {
                    bridge.sent_count = local_sent;
                }
                last_enc_tp = now_enc;
            }
        }

        if (sws_ctx) sws_freeContext(sws_ctx);
        if (c) avcodec_free_context(&c);
        if (frame) av_frame_free(&frame);
        if (pkt) av_packet_free(&pkt);
        timeEndPeriod(1);
    });

    auto release_dxgi = [&]() {
        if (pStagingTexture) { pStagingTexture->Release(); pStagingTexture = nullptr; }
        if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
        if (pDxgiOutput1) { pDxgiOutput1->Release(); pDxgiOutput1 = nullptr; }
        if (pContext) { pContext->Release(); pContext = nullptr; }
        if (pDevice) { pDevice->Release(); pDevice = nullptr; }
    };

    auto cleanup_all = [&]() {
        {
            std::lock_guard<std::mutex> lock(bridge.mtx);
            bridge.stop = true;
        }
        bridge.cv.notify_all();
        if (encode_thread.joinable()) encode_thread.join();
        gdi.ReleaseAll();
        release_dxgi();
    };

    auto init_dxgi_duplication_only = [&]() -> HRESULT {
        if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
        if (pStagingTexture) { pStagingTexture->Release(); pStagingTexture = nullptr; }
        if (!pDxgiOutput1 || !pDevice) return E_FAIL;

        HRESULT hr = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
        if (FAILED(hr) || !pDeskDupl) return FAILED(hr) ? hr : E_FAIL;

        DXGI_OUTDUPL_DESC duplDesc = {};
        pDeskDupl->GetDesc(&duplDesc);
        int new_w = static_cast<int>(duplDesc.ModeDesc.Width);
        int new_h = static_cast<int>(duplDesc.ModeDesc.Height);
        if (new_w < 64 || new_h < 64) {
            pDeskDupl->Release(); pDeskDupl = nullptr;
            return E_FAIL;
        }

        D3D11_TEXTURE2D_DESC stagingDesc = {};
        stagingDesc.Width = new_w;
        stagingDesc.Height = new_h;
        stagingDesc.MipLevels = 1;
        stagingDesc.ArraySize = 1;
        stagingDesc.Format = duplDesc.ModeDesc.Format;
        stagingDesc.SampleDesc.Count = 1;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = pDevice->CreateTexture2D(&stagingDesc, nullptr, &pStagingTexture);
        if (FAILED(hr)) {
            pDeskDupl->Release(); pDeskDupl = nullptr;
            return hr;
        }

        dxgi_w = new_w;
        dxgi_h = new_h;
        g_active_capture_mode = "DXGI";
        return S_OK;
    };

    auto init_full_dxgi_stack = [&]() -> HRESULT {
        release_dxgi();
        SincronizarDesktopDeEntrada();

        IDXGIFactory1* factory = nullptr;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory);
        if (FAILED(hr) || !factory) return FAILED(hr) ? hr : E_FAIL;

        IDXGIAdapter1* chosenAdapter = nullptr;
        IDXGIOutput* chosenOutput = nullptr;
        for (UINT i = 0; ; ++i) {
            IDXGIAdapter1* adapter = nullptr;
            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            if (!adapter) continue;
            IDXGIOutput* out = nullptr;
            if (SUCCEEDED(adapter->EnumOutputs(0, &out)) && out) {
                chosenAdapter = adapter;
                chosenOutput = out;
                break;
            }
            adapter->Release();
        }
        factory->Release();

        if (!chosenAdapter || !chosenOutput) {
            if (chosenOutput) chosenOutput->Release();
            if (chosenAdapter) chosenAdapter->Release();
            return DXGI_ERROR_NOT_FOUND;
        }

        D3D_FEATURE_LEVEL featureLevel;
        hr = D3D11CreateDevice(chosenAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
        chosenAdapter->Release();
        if (FAILED(hr)) {
            chosenOutput->Release();
            release_dxgi();
            return hr;
        }

        hr = chosenOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&pDxgiOutput1);
        chosenOutput->Release();
        if (FAILED(hr)) {
            release_dxgi();
            return hr;
        }

        hr = init_dxgi_duplication_only();
        if (FAILED(hr)) {
            release_dxgi();
            return hr;
        }
        return S_OK;
    };

    if (mode == CapMode::DXGI) {
        HRESULT hrInit = init_full_dxgi_stack();
        if (FAILED(hrInit)) {
            std::cout << "[REMOTE] DXGI indisponivel na partida (hr=0x" << std::hex << hrInit << std::dec
                      << "). Usando captura GDI dinamica (headless/sem monitor)." << std::endl;
            mode = CapMode::GDI;
            g_active_capture_mode = "GDI";
        } else {
            std::cout << "[REMOTE] Captura DXGI inicializada (" << dxgi_w << "x" << dxgi_h << ")." << std::endl;
        }
    } else {
        g_active_capture_mode = "GDI";
        std::cout << "[REMOTE] Captura GDI forcada via --gdi." << std::endl;
    }

    auto last_cursor_tp = start_tp;
    auto dxgi_enter_tp = start_tp;
    auto dxgi_last_frame_tp = start_tp;
    auto gdi_last_dxgi_probe_tp = start_tp;

    bool has_desktop_frame = false;
    bool dxgi_delivered_any = false;
    int dxgi_fail_count = 0;
    int gdi_fail_count = 0;
    std::string last_cursor_shape;

    auto switch_to_gdi = [&](const char* motivo) {
        release_dxgi();
        mode = CapMode::GDI;
        g_active_capture_mode = "GDI";
        has_desktop_frame = false;
        dxgi_fail_count = 0;
        gdi_fail_count = 0;
        gdi_last_dxgi_probe_tp = std::chrono::steady_clock::now();
        std::cout << "[REMOTE] Alternando para captura GDI: " << motivo << std::endl;
        if (bridge.encoder_ready.load()) EnviarHostInfo();
    };

    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoTrackOpen()) { Sleep(10); continue; }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_cursor_tp).count() >= 20) {
            SincronizarFormaCursor(last_cursor_shape);
            last_cursor_tp = now;
        }

        if (mode == CapMode::DXGI) {
            IDXGIResource* pDesktopResource = nullptr;
            DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
            HRESULT hrCapture = pDeskDupl ? pDeskDupl->AcquireNextFrame(2, &frameInfo, &pDesktopResource) : DXGI_ERROR_ACCESS_LOST;

            if (SUCCEEDED(hrCapture)) {
                dxgi_fail_count = 0;
                if (frameInfo.AccumulatedFrames > 0 || !has_desktop_frame) {
                    ID3D11Texture2D* pAcquired = nullptr;
                    if (SUCCEEDED(pDesktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&pAcquired))) {
                        pContext->CopyResource(pStagingTexture, pAcquired);
                        pAcquired->Release();

                        D3D11_MAPPED_SUBRESOURCE mapped = {};
                        if (SUCCEEDED(pContext->Map(pStagingTexture, 0, D3D11_MAP_READ, 0, &mapped))) {
                            push_frame_to_encoder(reinterpret_cast<const uint8_t*>(mapped.pData),
                                                  static_cast<int>(mapped.RowPitch), dxgi_w, dxgi_h);
                            pContext->Unmap(pStagingTexture, 0);
                            has_desktop_frame = true;
                            dxgi_delivered_any = true;
                            dxgi_last_frame_tp = std::chrono::steady_clock::now();
                            EnviarStatusHost("", false);
                        }
                    }
                }
                pDesktopResource->Release();
                pDeskDupl->ReleaseFrame();
            } else if (hrCapture == DXGI_ERROR_WAIT_TIMEOUT) {
                auto now_to = std::chrono::steady_clock::now();
                auto ms_since_enter = std::chrono::duration_cast<std::chrono::milliseconds>(now_to - dxgi_enter_tp).count();
                auto ms_since_dxgi = std::chrono::duration_cast<std::chrono::milliseconds>(now_to - dxgi_last_frame_tp).count();

                // 1) Bootstrap rapido (300 ms): se a tela esta parada / display dormindo, captura frame #1 via GDI!
                if (!has_desktop_frame && ms_since_enter >= 300) {
                    AcordarDisplaySemMoverMouse();
                    int gw = 0, gh = 0;
                    if (gdi.Capture(gw, gh)) {
                        push_frame_to_encoder(gdi.Data(), gw * 4, gw, gh);
                        has_desktop_frame = true;
                        g_force_keyframe = true;
                        std::cout << "[REMOTE] Bootstrap GDI enviou frame inicial (DXGI ocioso)." << std::endl;
                        if (gw != dxgi_w || gh != dxgi_h) {
                            switch_to_gdi("resolucao GDI difere do output DXGI ocioso");
                            continue;
                        }
                    } else if (ms_since_enter >= 1200) {
                        switch_to_gdi("DXGI sem frame inicial apos 1.2s");
                        continue;
                    }
                }

                // 2) Se houve input recente do Admin mas DXGI segue 100% mudo (monitor desligado/standby), troca para GDI!
                int64_t last_in = g_last_input_ms.load();
                bool recent_input = (last_in > 0 && (AgoraMs() - last_in) < 2000);
                if ((!dxgi_delivered_any && ms_since_enter >= 1800) || (recent_input && ms_since_dxgi >= 700)) {
                    switch_to_gdi("monitor em standby/desligado (DXGI sem atualizacao)");
                    continue;
                }
            } else {
                has_desktop_frame = false;
                dxgi_fail_count++;
                SincronizarDesktopDeEntrada();
                Sleep(80);

                HRESULT hrRec = E_FAIL;
                if (dxgi_fail_count <= 2 && pDxgiOutput1) {
                    hrRec = init_dxgi_duplication_only();
                } else {
                    hrRec = init_full_dxgi_stack();
                }

                if (FAILED(hrRec)) {
                    if (dxgi_fail_count >= 3) {
                        switch_to_gdi("DXGI perdeu acesso ao display (monitor desligado/RDP/UAC)");
                    }
                } else {
                    dxgi_fail_count = 0;
                    dxgi_enter_tp = std::chrono::steady_clock::now();
                    dxgi_last_frame_tp = dxgi_enter_tp;
                }
                continue;
            }
        } else {
            // ================= MODO GDI DINAMICO (HEADLESS / SEM MONITOR / FALLBACK) =================
            auto t0 = std::chrono::steady_clock::now();
            int gw = 0, gh = 0;
            bool ok_cap = gdi.Capture(gw, gh);

            if (ok_cap) {
                gdi_fail_count = 0;
                if (bridge.sent_count.load() == 0) EnviarStatusHost("", false);
                push_frame_to_encoder(gdi.Data(), gw * 4, gw, gh);

                if (!g_force_gdi &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(t0 - gdi_last_dxgi_probe_tp).count() >= 6000) {
                    gdi_last_dxgi_probe_tp = t0;
                    if (ExisteOutputDXGIAtivo()) {
                        if (SUCCEEDED(init_full_dxgi_stack())) {
                            mode = CapMode::DXGI;
                            has_desktop_frame = false;
                            dxgi_delivered_any = false;
                            dxgi_fail_count = 0;
                            dxgi_enter_tp = std::chrono::steady_clock::now();
                            dxgi_last_frame_tp = dxgi_enter_tp;
                            std::cout << "[REMOTE] Display DXGI detectado! Promovendo GDI -> DXGI (" << dxgi_w << "x" << dxgi_h << ")." << std::endl;
                            if (bridge.encoder_ready.load()) EnviarHostInfo();
                            continue;
                        }
                    }
                }
            } else {
                gdi_fail_count++;
                if (gdi_fail_count == 1 || gdi_fail_count % 20 == 0) {
                    if (SessaoWindowsEstaDesconectada()) {
                        EnviarStatusHost("Sessao Windows desconectada (ex: apos fechar RDP). O Windows congela video/input ate reconectar a sessao.");
                    } else {
                        EnviarStatusHost("Desktop inacessivel (UAC/Tela de bloqueio/Sem sessao ativa). Aguardando retomada...");
                    }
                }
                if (!g_force_gdi && gdi_fail_count % 8 == 0 && ExisteOutputDXGIAtivo()) {
                    if (SUCCEEDED(init_full_dxgi_stack())) {
                        mode = CapMode::DXGI;
                        has_desktop_frame = false;
                        dxgi_delivered_any = false;
                        dxgi_fail_count = 0;
                        dxgi_enter_tp = std::chrono::steady_clock::now();
                        dxgi_last_frame_tp = dxgi_enter_tp;
                        EnviarStatusHost("", false);
                        continue;
                    }
                }
                Sleep(120);
                continue;
            }

            auto frame_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (frame_ms < 14) Sleep(static_cast<DWORD>(14 - frame_ms));
        }
    }

    cleanup_all();
}

void EncerrarSessaoEReiniciarWebRTC() {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    g_session_active = false;
    g_video_track_open = false;
    if (g_video_thread.joinable()) g_video_thread.join();
    g_file_service.Reset();
    RestaurarResolucaoOriginal();
    webrtc_pipeline::Shutdown();
    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");
}

void IniciarSessaoVideo() {
    bool precisa_reset = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        precisa_reset = g_session_active.load() || g_video_thread.joinable();
    }
    if (precisa_reset) {
        std::cout << "[REMOTE] Reiniciando sessao anterior antes da nova conexao..." << std::endl;
        EncerrarSessaoEReiniciarWebRTC();
    }
    std::lock_guard<std::mutex> lock(g_session_mutex);
    {
        std::lock_guard<std::mutex> slock(g_status_mutex);
        g_last_host_status.clear();
    }
    g_session_active = true;
    g_force_keyframe = true;
    g_file_service.StartSession();
    g_video_thread = std::thread(ProcessoDeVideo);
}

bool EnviarInputSeguro(INPUT& in) {
    static std::atomic<int64_t> s_last_err_log{ 0 };
    UINT sent = SendInput(1, &in, sizeof(INPUT));
    if (sent == 1) return true;

    // Se falhou (ex: troca de desktop apos RDP/UAC/Lock), re-anexa thread ao desktop de entrada e tenta novamente!
    if (SincronizarDesktopDeEntrada()) {
        sent = SendInput(1, &in, sizeof(INPUT));
        if (sent == 1) return true;
    }

    DWORD err = GetLastError();
    int64_t now_ms = AgoraMs();
    int64_t prev = s_last_err_log.load();
    if (now_ms - prev >= 3000 && s_last_err_log.compare_exchange_strong(prev, now_ms)) {
        std::cerr << "[REMOTE AVISO] SendInput bloqueado/falhou (err=" << err << ")" << std::endl;
        if (err == ERROR_ACCESS_DENIED) {
            EnviarStatusHost("Input bloqueado pelo Windows (janela elevada/Admin). Execute remote_noob.exe como Administrador para interagir com ela.");
        }
    }
    return false;
}

void CalcularCoordenadasMouse(float x_rel, float y_rel, int& out_px, int& out_py, LONG& out_abs_x, LONG& out_abs_y) {
    x_rel = std::clamp(x_rel, 0.0f, 1.0f);
    y_rel = std::clamp(y_rel, 0.0f, 1.0f);
    int sw = std::max(1, GetSystemMetrics(SM_CXSCREEN));
    int sh = std::max(1, GetSystemMetrics(SM_CYSCREEN));
    out_px = static_cast<int>(x_rel * static_cast<float>(sw - 1) + 0.5f);
    out_py = static_cast<int>(y_rel * static_cast<float>(sh - 1) + 0.5f);
    out_abs_x = static_cast<LONG>((static_cast<double>(out_px) * 65535.0) / std::max(1, sw - 1) + 0.5);
    out_abs_y = static_cast<LONG>((static_cast<double>(out_py) * 65535.0) / std::max(1, sh - 1) + 0.5);
}

void SoltarTeclasModificadoras() {
    SincronizarDesktopDeEntrada();
    const WORD mods[] = {
        VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU,
        VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN
    };
    for (WORD vk : mods) {
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(1, &in, sizeof(INPUT));
    }
}

void EnviarCtrlAltDel() {
    // 1. Tenta SAS oficial do Windows (funciona se rodando elevado como servico SYSTEM)
    HMODULE hSas = LoadLibraryW(L"sas.dll");
    if (hSas) {
        using FnSendSAS = VOID(WINAPI*)(BOOL);
        auto fn = reinterpret_cast<FnSendSAS>(GetProcAddress(hSas, "SendSAS"));
        if (fn) {
            fn(FALSE);
            FreeLibrary(hSas);
            return;
        }
        FreeLibrary(hSas);
    }
    // 2. Fallback pratico em sessao de usuario: abre Gerenciador de Tarefas (taskmgr)
    ShellExecuteW(NULL, L"open", L"taskmgr.exe", NULL, NULL, SW_SHOWNORMAL);
}

void ProcessarComandoInput(const std::string& data_json) {
    try {
        json cmd = json::parse(data_json);
        std::string acao = cmd.value("action", "");

        // Mantem a thread de callback vinculada ao desktop de entrada ativo (crucial apos abrir/fechar RDP!)
        static thread_local int64_t t_last_desk_sync = 0;
        int64_t now_ms = AgoraMs();
        if (now_ms - t_last_desk_sync >= 1000) {
            SincronizarDesktopDeEntrada();
            t_last_desk_sync = now_ms;
        }

        if (acao == "mouse_move") {
            g_last_input_ms = now_ms;
            int px = 0, py = 0;
            LONG absX = 0, absY = 0;
            CalcularCoordenadasMouse(cmd.value("x_rel", 0.0f), cmd.value("y_rel", 0.0f), px, py, absX, absY);
            SetCursorPos(px, py);

            INPUT input = {};
            input.type = INPUT_MOUSE;
            input.mi.dx = absX;
            input.mi.dy = absY;
            input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
            EnviarInputSeguro(input);
        } else if (acao == "mouse_rel") {
            // Movimento relativo puro para jogos 3D / FPS (sem SetCursorPos, sem limite de borda!)
            g_last_input_ms = now_ms;
            int dx = cmd.value("dx", 0);
            int dy = cmd.value("dy", 0);
            if (dx != 0 || dy != 0) {
                INPUT input = {};
                input.type = INPUT_MOUSE;
                input.mi.dx = static_cast<LONG>(dx);
                input.mi.dy = static_cast<LONG>(dy);
                input.mi.dwFlags = MOUSEEVENTF_MOVE;
                EnviarInputSeguro(input);
            }
        } else if (acao == "mouse_down" || acao == "mouse_up") {
            g_last_input_ms = now_ms;
            SincronizarDesktopDeEntrada();

            DWORD btnFlag = 0;
            std::string btn = cmd.value("button", "left");
            bool down = (acao == "mouse_down");
            if (btn == "left") btnFlag = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            else if (btn == "right") btnFlag = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            else if (btn == "middle") btnFlag = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;

            if (btnFlag != 0) {
                INPUT input = {};
                input.type = INPUT_MOUSE;
                if (cmd.contains("x_rel") && cmd.contains("y_rel")) {
                    int px = 0, py = 0;
                    LONG absX = 0, absY = 0;
                    CalcularCoordenadasMouse(cmd.value("x_rel", 0.0f), cmd.value("y_rel", 0.0f), px, py, absX, absY);
                    SetCursorPos(px, py);
                    input.mi.dx = absX;
                    input.mi.dy = absY;
                    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | btnFlag;
                } else {
                    input.mi.dwFlags = btnFlag;
                }
                EnviarInputSeguro(input);
            }
        } else if (acao == "mouse_wheel") {
            g_last_input_ms = now_ms;
            INPUT input = {};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_WHEEL;
            input.mi.mouseData = static_cast<DWORD>(cmd.value("delta", 0));
            EnviarInputSeguro(input);
        } else if (acao == "key_event") {
            g_last_input_ms = now_ms;
            // Injeccao completa: VirtualKey + ScanCode + ExtendedFlag (apps Windows + jogos + atalhos!)
            int vk = cmd.value("vk", 0);
            int scan = cmd.value("scan", 0);
            bool extended = cmd.value("extended", false);
            bool down = cmd.value("down", true);

            if (vk > 0 && vk < 256) {
                INPUT input = {};
                input.type = INPUT_KEYBOARD;
                input.ki.wVk = static_cast<WORD>(vk);
                input.ki.wScan = static_cast<WORD>(scan ? scan : MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
                DWORD flags = 0;
                if (extended) flags |= KEYEVENTF_EXTENDEDKEY;
                if (!down) flags |= KEYEVENTF_KEYUP;
                input.ki.dwFlags = flags;
                EnviarInputSeguro(input);
            }
        } else if (acao == "key_down" || acao == "key_up") {
            g_last_input_ms = now_ms;
            int vk = cmd.value("vk", 0);
            if (vk > 0 && vk < 256) {
                INPUT input = {};
                input.type = INPUT_KEYBOARD;
                input.ki.wVk = static_cast<WORD>(vk);
                input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
                input.ki.dwFlags = (acao == "key_up") ? KEYEVENTF_KEYUP : 0;
                EnviarInputSeguro(input);
            }
        } else if (acao == "send_cad") {
            EnviarCtrlAltDel();
        } else if (acao == "open_taskmgr") {
            ShellExecuteW(NULL, L"open", L"taskmgr.exe", NULL, NULL, SW_SHOWNORMAL);
        } else if (acao == "release_all_keys") {
            SoltarTeclasModificadoras();
        } else if (acao == "request_keyframe") {
            g_force_keyframe = true;
            EnviarHostInfo();
            std::string cur_status;
            {
                std::lock_guard<std::mutex> slock(g_status_mutex);
                cur_status = g_last_host_status;
            }
            if (!cur_status.empty()) EnviarStatusHost(cur_status, true);
        } else if (acao == "set_quality") {
            std::string mode = cmd.value("mode", "game_60");
            if (mode == "ultra_444" || mode == "game_60" || mode == "high" || mode == "potato") {
                {
                    std::lock_guard<std::mutex> lock(g_quality_mutex);
                    g_quality_mode = mode;
                }
                g_quality_dirty = true;
                g_force_keyframe = true;
            }
        } else if (acao == "set_resolution") {
            int w = cmd.value("width", 0);
            int h = cmd.value("height", 0);
            if (w >= 1024 && h >= 720) AlterarResolucaoTemporaria(w, h);
            else if (w == 0 && h == 0) RestaurarResolucaoOriginal();
        } else if (acao == "ping") {
            json pong = { {"action", "pong"}, {"ts", cmd.value("ts", int64_t(0))} };
            webrtc_pipeline::SendDataMessage(pong.dump());
        }
    } catch (...) {}
}

void SignalingWorkerLoop() {
    while (g_host_running) {
        std::string raw;
        {
            std::unique_lock<std::mutex> lock(g_sig_mutex);
            g_sig_cv.wait(lock, []() { return !g_sig_queue.empty() || !g_host_running; });
            if (!g_host_running) break;
            raw = std::move(g_sig_queue.front());
            g_sig_queue.pop();
        }
        try {
            json resposta = json::parse(raw);
            std::string tipo = resposta.value("type", "");
            if (tipo == "connected_by_viewer") {
                std::cout << "[REMOTE] Admin conectado. Iniciando sessao..." << std::endl;
                IniciarSessaoVideo();
            } else if (tipo == "peer_disconnected") {
                std::cout << "[REMOTE] Admin desconectou. Reiniciando WebRTC..." << std::endl;
                EncerrarSessaoEReiniciarWebRTC();
            } else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                webrtc_pipeline::ProcessSignalingMessage(raw);
            }
        } catch (...) {}
    }
}

int main(int argc, char* argv[]) {
    AtivarDpiAwarenessCompativel();
    CarregarConfiguracao(argc, argv);
    if (g_silent_mode) {
        if (HWND hCon = GetConsoleWindow()) ShowWindow(hCon, SW_HIDE);
    }
    std::cout << ">>> REMOTE NOOB HOST v5.0 PRO (60 FPS Async + Headless + GameMouse + Silent Clip/Files) <<<" << std::endl;

    webrtc_pipeline::SetOnSignalingMessage([](const std::string& msg) {
        if (g_webSocket.getReadyState() == ix::ReadyState::Open) g_webSocket.send(msg);
    });
    webrtc_pipeline::SetOnConnected([]() {
        std::cout << ">>> [REMOTE] WebRTC Conectado! <<<" << std::endl;
    });
    webrtc_pipeline::SetOnVideoChannelOpen([]() {
        g_video_track_open = true;
        g_force_keyframe = true;
    });
    webrtc_pipeline::SetOnKeyframeRequested([]() {
        g_force_keyframe = true;
    });
    webrtc_pipeline::SetOnDisconnected([]() {
        g_video_track_open = false;
    });
    webrtc_pipeline::SetOnDataReceived(ProcessarComandoInput);
    webrtc_pipeline::SetOnFileTextReceived([](const std::string& s) { g_file_service.OnTextMessage(s); });
    webrtc_pipeline::SetOnFileBinaryReceived([](const uint8_t* d, size_t sz) { g_file_service.OnBinaryChunk(d, sz); });

    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");

    std::thread sig_worker(SignalingWorkerLoop);

    ix::initNetSystem();
    g_webSocket.setUrl(g_server_url);

    g_webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::string meu_pin = ObterIdFixoDoWindows();
            std::string pc_name = ObterNomePC();
            std::string user_name = ObterNomeUsuario();
            std::string res = ObterResolucaoAtual();

            std::cout << "\n==========================================" << std::endl;
            std::cout << " MEU PIN DO REMOTE NOOB: " << meu_pin << std::endl;
            std::cout << " PC: " << pc_name << " (" << user_name << ") | " << res << std::endl;
            std::cout << " SERVIDOR: " << g_server_url << std::endl;
            std::cout << "==========================================\n" << std::endl;

            json reg = {
                {"type", "register_host"},
                {"hardware_id", meu_pin},
                {"pc_name", pc_name},
                {"user_name", user_name},
                {"resolution", res}
            };
            g_webSocket.send(reg.dump());
        } else if (msg->type == ix::WebSocketMessageType::Message) {
            {
                std::lock_guard<std::mutex> lock(g_sig_mutex);
                g_sig_queue.push(msg->str);
            }
            g_sig_cv.notify_one();
        }
    });

    g_webSocket.start();
    while (true) Sleep(1000);
    g_host_running = false;
    g_sig_cv.notify_all();
    if (sig_worker.joinable()) sig_worker.join();
    return 0;
}
