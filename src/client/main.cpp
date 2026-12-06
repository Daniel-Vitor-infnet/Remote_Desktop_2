#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <mmsystem.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <vector>
#include <set>
#include <atomic>
#include <mutex>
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
    bool g_use_test_pattern = false;

    std::mutex g_session_mutex;
    std::thread g_video_thread;

    std::mutex g_quality_mutex;
    std::string g_quality_mode = "ultra_444"; // "ultra_444", "high", "balanced"

    std::string g_active_encoder_name = "unknown";
    std::string g_active_chroma = "4:2:0";
    int g_active_width = 0;
    int g_active_height = 0;

    // Controle de troca temporaria de resolucao remota (restaura ao desconectar!)
    std::mutex g_res_mutex;
    bool g_resolution_changed = false;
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
        if (arg == "--server" && i + 1 < argc) {
            g_server_url = argv[++i];
            std::cout << "[REMOTE] Servidor sobrescrito via CLI -> " << g_server_url << std::endl;
        } else if (arg == "--encoder" && i + 1 < argc) {
            g_forced_encoder = argv[++i];
            std::cout << "[REMOTE] Encoder forcado via CLI -> " << g_forced_encoder << std::endl;
        } else if (arg == "--test-pattern") {
            g_use_test_pattern = true;
            std::cout << "[REMOTE] Modo --test-pattern ativo." << std::endl;
        }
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
    for (const auto& m : modes) {
        res.push_back(std::to_string(m.first) + "x" + std::to_string(m.second));
    }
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
        std::cout << "[REMOTE] Resolucao alterada temporariamente para " << w << "x" << h << std::endl;
        return true;
    }
    std::cerr << "[REMOTE AVISO] Monitor recusou resolucao " << w << "x" << h << " (rc=" << rc << ")" << std::endl;
    return false;
}

void RestaurarResolucaoOriginal() {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (g_resolution_changed) {
        ChangeDisplaySettingsA(NULL, 0);
        g_resolution_changed = false;
        std::cout << "[REMOTE] Resolucao original do monitor restaurada." << std::endl;
    }
}

int64_t CalcularMaxBitrate(int width, int height) {
    int64_t pixels = static_cast<int64_t>(width) * height;
    if (pixels >= 3840LL * 2160LL) return 40000000; // 4K -> 40 Mbps
    if (pixels >= 2560LL * 1440LL) return 28000000; // 2K -> 28 Mbps
    if (pixels >= 1920LL * 1080LL) return 20000000; // 1080p -> 20 Mbps
    return 14000000;                                // 720p/768p -> 14 Mbps
}

SwsContext* CriarSwsBT709Full(int src_w, int src_h, int dst_w, int dst_h, AVPixelFormat dst_fmt) {
    SwsContext* ctx = sws_getContext(
        src_w, src_h, AV_PIX_FMT_BGRA,
        dst_w, dst_h, dst_fmt,
        SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND,
        nullptr, nullptr, nullptr
    );
    if (ctx) {
        const int* inv_table = sws_getCoefficients(SWS_CS_ITU709);
        const int* table = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(ctx, inv_table, 1, table, 1, 0, 1 << 16, 1 << 16);
    }
    return ctx;
}

void EnviarHostInfo() {
    std::string qmode;
    {
        std::lock_guard<std::mutex> lock(g_quality_mutex);
        qmode = g_quality_mode;
    }
    json info = {
        {"action", "host_info"},
        {"encoder", g_active_encoder_name},
        {"chroma", g_active_chroma},
        {"quality", qmode},
        {"width", g_active_width},
        {"height", g_active_height},
        {"resolutions", ListarResolucoesSuportadas()}
    };
    webrtc_pipeline::SendDataMessage(info.dump());
}

// Detecta a forma atual do cursor do Windows e notifica o Admin apenas quando muda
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
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING)) return;

    std::string detected = "arrow";
    for (const auto& entry : kCursorMap) {
        if (ci.hCursor == LoadCursorA(NULL, entry.idc)) {
            detected = entry.name;
            break;
        }
    }

    if (detected != last_shape) {
        last_shape = detected;
        webrtc_pipeline::SendDataMessage(json({ {"action", "cursor_shape"}, {"shape", detected} }).dump());
    }
}

// Configura o melhor encoder H.264 com ConstQP/CRF real (bit_rate=0 -> nunca cai para 0.5 Mbps em VFR!)
AVCodecContext* AbrirMelhorEncoderH264(int width, int height) {
    std::string qmode;
    {
        std::lock_guard<std::mutex> lock(g_quality_mutex);
        qmode = g_quality_mode;
    }

    const bool want_444 = (qmode == "ultra_444");
    const bool is_balanced = (qmode == "balanced");
    int64_t max_bitrate = CalcularMaxBitrate(width, height);
    if (is_balanced) max_bitrate = max_bitrate / 2;
    else if (want_444) max_bitrate = static_cast<int64_t>(max_bitrate * 1.4);

    auto tentar_abrir = [&](const char* codec_name, bool require_mf_hw, bool use_444) -> AVCodecContext* {
        const AVCodec* codec = avcodec_find_encoder_by_name(codec_name);
        if (!codec) return nullptr;

        AVCodecContext* c = avcodec_alloc_context3(codec);
        if (!c) return nullptr;

        c->width = width;
        c->height = height;
        c->time_base = { 1, 90000 };
        c->framerate = { 60, 1 };
        c->gop_size = 240;
        c->max_b_frames = 0;
        c->bit_rate = 0; // Qualidade constante pura (ConstQP / CRF), sem compressao forcada em VFR!
        c->rc_max_rate = max_bitrate;
        c->rc_buffer_size = static_cast<int>(max_bitrate / 3);
        c->pix_fmt = use_444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;
        c->color_range = AVCOL_RANGE_JPEG;
        c->colorspace = AVCOL_SPC_BT709;
        c->color_primaries = AVCOL_PRI_BT709;
        c->color_trc = AVCOL_TRC_BT709;

        std::string name(codec_name);
        if (name == "h264_nvenc") {
            c->pix_fmt = use_444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_NV12;
            av_opt_set(c->priv_data, "preset", is_balanced ? "p1" : "p3", 0);
            av_opt_set(c->priv_data, "tune", "ull", 0);
            av_opt_set(c->priv_data, "profile", use_444 ? "high444p" : "high", 0);
            av_opt_set(c->priv_data, "zerolatency", "1", 0);
            av_opt_set(c->priv_data, "delay", "0", 0);
            // ConstQP garante nitidez visualmente lossless em 1 FPS ou 60 FPS!
            av_opt_set(c->priv_data, "rc", "constqp", 0);
            av_opt_set(c->priv_data, "qp", is_balanced ? "24" : (use_444 ? "14" : "17"), 0);
            av_opt_set(c->priv_data, "repeat-headers", "1", 0);
            av_opt_set(c->priv_data, "forced-idr", "1", 0);
        } else if (name == "h264_qsv") {
            if (use_444) { avcodec_free_context(&c); return nullptr; }
            c->pix_fmt = AV_PIX_FMT_NV12;
            av_opt_set(c->priv_data, "preset", "veryfast", 0);
            av_opt_set(c->priv_data, "profile", "high", 0);
            av_opt_set(c->priv_data, "low_power", "1", 0);
            av_opt_set(c->priv_data, "look_ahead", "0", 0);
            av_opt_set(c->priv_data, "global_quality", is_balanced ? "24" : "16", 0);
            av_opt_set(c->priv_data, "forced_idr", "1", 0);
        } else if (name == "h264_amf") {
            if (use_444) { avcodec_free_context(&c); return nullptr; }
            c->pix_fmt = AV_PIX_FMT_NV12;
            av_opt_set(c->priv_data, "usage", "ultralowlatency", 0);
            av_opt_set(c->priv_data, "quality", "balanced", 0);
            av_opt_set(c->priv_data, "rc", "cqp", 0);
            av_opt_set(c->priv_data, "qp_i", is_balanced ? "24" : "16", 0);
            av_opt_set(c->priv_data, "qp_p", is_balanced ? "24" : "16", 0);
            av_opt_set(c->priv_data, "header_insertion_mode", "idr", 0);
        } else if (name == "h264_mf") {
            if (use_444) { avcodec_free_context(&c); return nullptr; }
            c->pix_fmt = AV_PIX_FMT_NV12;
            c->bit_rate = max_bitrate;
            av_opt_set(c->priv_data, "hw_encoding", require_mf_hw ? "1" : "0", 0);
            av_opt_set(c->priv_data, "scenario", "live_streaming", 0);
            av_opt_set(c->priv_data, "rate_control", "quality", 0);
            av_opt_set(c->priv_data, "quality", is_balanced ? "72" : "94", 0);
        } else if (name == "libx264") {
            c->pix_fmt = use_444 ? AV_PIX_FMT_YUV444P : AV_PIX_FMT_YUV420P;
            c->thread_count = std::min(6, std::max(2, static_cast<int>(std::thread::hardware_concurrency())));
            c->thread_type = FF_THREAD_SLICE;
            av_opt_set(c->priv_data, "preset", is_balanced ? "ultrafast" : "superfast", 0);
            av_opt_set(c->priv_data, "tune", "zerolatency", 0);
            av_opt_set(c->priv_data, "profile", use_444 ? "high444" : "high", 0);
            av_opt_set(c->priv_data, "crf", is_balanced ? "24" : (use_444 ? "14" : "17"), 0);
            std::string params =
                "rc-lookahead=0:sync-lookahead=0:sliced-threads=1:repeat-headers=1:"
                "annexb=1:bframes=0:ref=1:scenecut=0:deblock=0,0:vbv-maxrate=" +
                std::to_string(max_bitrate / 1000) +
                ":vbv-bufsize=" + std::to_string(max_bitrate / 3000);
            av_opt_set(c->priv_data, "x264-params", params.c_str(), 0);
        }

        if (avcodec_open2(c, codec, NULL) == 0) {
            g_active_encoder_name = name + (name == "h264_mf" && require_mf_hw ? "(hw)" : "");
            g_active_chroma = use_444 ? "4:4:4" : "4:2:0";
            g_active_width = width;
            g_active_height = height;
            std::cout << "[REMOTE] Encoder H.264 ativo: " << g_active_encoder_name
                      << " " << g_active_chroma << " (" << width << "x" << height
                      << " | modo=" << qmode << ")" << std::endl;
            EnviarHostInfo();
            return c;
        }

        avcodec_free_context(&c);
        return nullptr;
    };

    if (!g_forced_encoder.empty()) {
        if (want_444) {
            if (AVCodecContext* ctx = tentar_abrir(g_forced_encoder.c_str(), false, true)) return ctx;
        }
        if (AVCodecContext* ctx = tentar_abrir(g_forced_encoder.c_str(), false, false)) return ctx;
    }

    if (want_444) {
        if (AVCodecContext* ctx = tentar_abrir("h264_nvenc", false, true)) return ctx;
        if (AVCodecContext* ctx = tentar_abrir("libx264", false, true)) return ctx;
    }

    struct Candidate { const char* name; bool mf_hw; };
    const Candidate candidates[] = {
        { "h264_nvenc", false },
        { "h264_qsv",   false },
        { "h264_amf",   false },
        { "h264_mf",    true  },
        { "libx264",    false },
        { "h264_mf",    false }
    };

    for (const auto& cand : candidates) {
        if (AVCodecContext* ctx = tentar_abrir(cand.name, cand.mf_hw, false)) return ctx;
    }
    return nullptr;
}

void CodificarEEnviar(AVCodecContext* c, AVFrame* frame, AVPacket* pkt,
                      uint64_t elapsed_us, uint64_t& sent_count) {
    frame->pts = static_cast<int64_t>((elapsed_us * 90ULL) / 1000ULL);
    if (g_force_keyframe.exchange(false)) {
        frame->pict_type = AV_PICTURE_TYPE_I;
    } else {
        frame->pict_type = AV_PICTURE_TYPE_NONE;
    }

    if (avcodec_send_frame(c, frame) == 0) {
        while (avcodec_receive_packet(c, pkt) == 0) {
            webrtc_pipeline::SendVideoFrame(pkt->data, pkt->size, elapsed_us);
            sent_count++;
            if (sent_count <= 5 || sent_count % 240 == 0) {
                std::cout << "[REMOTE] Frame RTP #" << sent_count
                          << " (" << pkt->size << " bytes"
                          << ((pkt->flags & AV_PKT_FLAG_KEY) ? " | IDR" : "") << ")" << std::endl;
            }
            av_packet_unref(pkt);
        }
    }
}

void ProcessoDeVideoTestPattern() {
    const int width = 1280;
    const int height = 720;
    AVCodecContext* c = AbrirMelhorEncoderH264(width, height);
    if (!c) return;

    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4, 0);
    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
    av_frame_get_buffer(frame, 0);
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws_ctx = CriarSwsBT709Full(width, height, width, height, c->pix_fmt);

    auto start_tp = std::chrono::steady_clock::now();
    uint64_t sent_count = 0, tick = 0;

    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoTrackOpen()) { Sleep(10); continue; }
        if (g_quality_dirty.exchange(false)) {
            if (AVCodecContext* new_c = AbrirMelhorEncoderH264(width, height)) {
                avcodec_free_context(&c); c = new_c;
                av_frame_unref(frame);
                frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
                av_frame_get_buffer(frame, 0);
                sws_freeContext(sws_ctx);
                sws_ctx = CriarSwsBT709Full(width, height, width, height, c->pix_fmt);
                g_force_keyframe = true;
            }
        }
        auto t0 = std::chrono::steady_clock::now();
        for (int y = 0; y < height; ++y) {
            uint8_t* row = bgra.data() + static_cast<size_t>(y) * width * 4;
            for (int x = 0; x < width; ++x) {
                row[x * 4 + 0] = static_cast<uint8_t>((x + tick * 6) & 0xFF);
                row[x * 4 + 1] = static_cast<uint8_t>((y + tick * 3) & 0xFF);
                row[x * 4 + 2] = static_cast<uint8_t>((tick * 8) & 0xFF);
                row[x * 4 + 3] = 255;
            }
        }
        tick++;

        av_frame_make_writable(frame);
        const uint8_t* src[1] = { bgra.data() };
        int src_linesize[1] = { width * 4 };
        sws_scale(sws_ctx, src, src_linesize, 0, height, frame->data, frame->linesize);

        uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(t0 - start_tp).count();
        CodificarEEnviar(c, frame, pkt, elapsed_us, sent_count);

        auto frame_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (frame_ms < 16) Sleep(static_cast<DWORD>(16 - frame_ms));
    }

    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    sws_freeContext(sws_ctx);
}

void ProcessoDeVideoGDI() {
    const int capture_w = GetSystemMetrics(SM_CXSCREEN);
    const int capture_h = GetSystemMetrics(SM_CYSCREEN);
    const int enc_w = capture_w & ~1;
    const int enc_h = capture_h & ~1;

    std::cout << "[REMOTE/GDI] Iniciando captura fallback GDI: " << capture_w << "x" << capture_h << std::endl;

    AVCodecContext* c = AbrirMelhorEncoderH264(enc_w, enc_h);
    if (!c) return;

    HDC hScreenDC = GetDC(NULL);
    HDC hMemDC = CreateCompatibleDC(hScreenDC);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = capture_w;
    bmi.bmiHeader.biHeight = -capture_h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hBitmap = CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    HGDIOBJ hOldBmp = SelectObject(hMemDC, hBitmap);

    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
    av_frame_get_buffer(frame, 0);
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws_ctx = CriarSwsBT709Full(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);

    auto start_tp = std::chrono::steady_clock::now();
    uint64_t sent_count = 0;
    std::string last_cursor_shape;

    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoTrackOpen()) { Sleep(10); continue; }
        if (g_quality_dirty.exchange(false)) {
            if (AVCodecContext* new_c = AbrirMelhorEncoderH264(enc_w, enc_h)) {
                avcodec_free_context(&c); c = new_c;
                av_frame_unref(frame);
                frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
                av_frame_get_buffer(frame, 0);
                sws_freeContext(sws_ctx);
                sws_ctx = CriarSwsBT709Full(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);
                g_force_keyframe = true;
            }
        }
        SincronizarFormaCursor(last_cursor_shape);

        auto t0 = std::chrono::steady_clock::now();
        if (BitBlt(hMemDC, 0, 0, capture_w, capture_h, hScreenDC, 0, 0, SRCCOPY)) {
            av_frame_make_writable(frame);
            const uint8_t* src[1] = { reinterpret_cast<const uint8_t*>(pBits) };
            int src_linesize[1] = { capture_w * 4 };
            sws_scale(sws_ctx, src, src_linesize, 0, capture_h, frame->data, frame->linesize);

            uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(t0 - start_tp).count();
            CodificarEEnviar(c, frame, pkt, elapsed_us, sent_count);
        }

        auto frame_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (frame_ms < 20) Sleep(static_cast<DWORD>(20 - frame_ms));
    }

    SelectObject(hMemDC, hOldBmp);
    DeleteObject(hBitmap);
    DeleteDC(hMemDC);
    ReleaseDC(NULL, hScreenDC);
    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    sws_freeContext(sws_ctx);
}

void ProcessoDeVideo() {
    timeBeginPeriod(1);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct ThreadGuard { ~ThreadGuard() { CoUninitialize(); timeEndPeriod(1); } } guard;

    std::cout << "[REMOTE] Thread de video iniciada. Aguardando Track SRTP abrir..." << std::endl;

    while (g_session_active && !g_video_track_open) {
        Sleep(5);
    }
    if (!g_session_active) return;

    if (g_use_test_pattern) {
        ProcessoDeVideoTestPattern();
        return;
    }

    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    D3D_FEATURE_LEVEL featureLevel;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
    if (FAILED(hr)) {
        ProcessoDeVideoGDI();
        return;
    }

    IDXGIDevice* pDxgiDevice = nullptr;
    IDXGIAdapter* pDxgiAdapter = nullptr;
    IDXGIOutput* pDxgiOutput = nullptr;
    IDXGIOutput1* pDxgiOutput1 = nullptr;
    IDXGIOutputDuplication* pDeskDupl = nullptr;
    ID3D11Texture2D* pStagingTexture = nullptr;

    AVCodecContext* c = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws_ctx = nullptr;

    int capture_w = 0, capture_h = 0, enc_w = 0, enc_h = 0;

    auto cleanup_all = [&]() {
        if (sws_ctx) { sws_freeContext(sws_ctx); sws_ctx = nullptr; }
        if (c) { avcodec_free_context(&c); c = nullptr; }
        if (frame) { av_frame_free(&frame); frame = nullptr; }
        if (pkt) { av_packet_free(&pkt); pkt = nullptr; }
        if (pStagingTexture) { pStagingTexture->Release(); pStagingTexture = nullptr; }
        if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
        if (pDxgiOutput1) { pDxgiOutput1->Release(); pDxgiOutput1 = nullptr; }
        if (pDxgiOutput) { pDxgiOutput->Release(); pDxgiOutput = nullptr; }
        if (pDxgiAdapter) { pDxgiAdapter->Release(); pDxgiAdapter = nullptr; }
        if (pDxgiDevice) { pDxgiDevice->Release(); pDxgiDevice = nullptr; }
        if (pContext) { pContext->Release(); pContext = nullptr; }
        if (pDevice) { pDevice->Release(); pDevice = nullptr; }
    };

    if (FAILED(pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice)) ||
        FAILED(pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter)) ||
        FAILED(pDxgiAdapter->EnumOutputs(0, &pDxgiOutput)) ||
        FAILED(pDxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&pDxgiOutput1))) {
        cleanup_all();
        ProcessoDeVideoGDI();
        return;
    }

    auto init_dupl_and_encoder = [&]() -> bool {
        if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
        if (pStagingTexture) { pStagingTexture->Release(); pStagingTexture = nullptr; }

        if (FAILED(pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl))) return false;

        DXGI_OUTDUPL_DESC duplDesc = {};
        pDeskDupl->GetDesc(&duplDesc);
        int new_w = static_cast<int>(duplDesc.ModeDesc.Width);
        int new_h = static_cast<int>(duplDesc.ModeDesc.Height);
        if (new_w <= 0 || new_h <= 0) return false;

        D3D11_TEXTURE2D_DESC stagingDesc = {};
        stagingDesc.Width = new_w;
        stagingDesc.Height = new_h;
        stagingDesc.MipLevels = 1;
        stagingDesc.ArraySize = 1;
        stagingDesc.Format = duplDesc.ModeDesc.Format;
        stagingDesc.SampleDesc.Count = 1;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(pDevice->CreateTexture2D(&stagingDesc, nullptr, &pStagingTexture))) return false;

        bool size_changed = (new_w != capture_w || new_h != capture_h || !c);
        capture_w = new_w;
        capture_h = new_h;
        enc_w = capture_w & ~1;
        enc_h = capture_h & ~1;

        if (size_changed) {
            if (c) avcodec_free_context(&c);
            c = AbrirMelhorEncoderH264(enc_w, enc_h);
            if (!c) return false;
            av_frame_unref(frame);
            frame->format = c->pix_fmt;
            frame->width = c->width;
            frame->height = c->height;
            av_frame_get_buffer(frame, 0);
            if (sws_ctx) sws_freeContext(sws_ctx);
            sws_ctx = CriarSwsBT709Full(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);
            g_force_keyframe = true;
            std::cout << "[REMOTE] Pipeline DXGI pronto: " << capture_w << "x" << capture_h << std::endl;
        }
        return true;
    };

    if (!init_dupl_and_encoder()) {
        cleanup_all();
        ProcessoDeVideoGDI();
        return;
    }

    auto start_tp = std::chrono::steady_clock::now();
    auto last_encode_tp = start_tp - std::chrono::milliseconds(100);
    auto last_cursor_tp = start_tp;
    bool has_desktop_frame = false;
    uint64_t sent_count = 0;
    std::string last_cursor_shape;

    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoTrackOpen()) {
            Sleep(10);
            continue;
        }

        if (g_quality_dirty.exchange(false)) {
            if (AVCodecContext* new_c = AbrirMelhorEncoderH264(enc_w, enc_h)) {
                avcodec_free_context(&c); c = new_c;
                av_frame_unref(frame);
                frame->format = c->pix_fmt; frame->width = c->width; frame->height = c->height;
                av_frame_get_buffer(frame, 0);
                sws_freeContext(sws_ctx);
                sws_ctx = CriarSwsBT709Full(capture_w, capture_h, enc_w, enc_h, c->pix_fmt);
                g_force_keyframe = true;
            }
        }

        auto now_check = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now_check - last_cursor_tp).count() >= 25) {
            SincronizarFormaCursor(last_cursor_shape);
            last_cursor_tp = now_check;
        }

        IDXGIResource* pDesktopResource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        HRESULT hrCapture = pDeskDupl ? pDeskDupl->AcquireNextFrame(8, &frameInfo, &pDesktopResource) : DXGI_ERROR_ACCESS_LOST;

        bool desktop_changed = false;
        if (SUCCEEDED(hrCapture)) {
            // So copia/converte quando houve mudanca REAL na tela (NAO re-encoda so pelo cursor mover!)
            if (frameInfo.AccumulatedFrames > 0 || !has_desktop_frame) {
                ID3D11Texture2D* pAcquired = nullptr;
                if (SUCCEEDED(pDesktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&pAcquired))) {
                    pContext->CopyResource(pStagingTexture, pAcquired);
                    pAcquired->Release();

                    D3D11_MAPPED_SUBRESOURCE mapped = {};
                    if (SUCCEEDED(pContext->Map(pStagingTexture, 0, D3D11_MAP_READ, 0, &mapped))) {
                        av_frame_make_writable(frame);
                        const uint8_t* src[1] = { reinterpret_cast<const uint8_t*>(mapped.pData) };
                        int src_linesize[1] = { static_cast<int>(mapped.RowPitch) };
                        sws_scale(sws_ctx, src, src_linesize, 0, capture_h, frame->data, frame->linesize);
                        pContext->Unmap(pStagingTexture, 0);
                        desktop_changed = true;
                        has_desktop_frame = true;
                    }
                }
            }
            pDesktopResource->Release();
            pDeskDupl->ReleaseFrame();
        } else if (hrCapture == DXGI_ERROR_ACCESS_LOST) {
            std::cout << "[REMOTE] DXGI_ERROR_ACCESS_LOST (troca de resolucao/UAC). Reinicializando DXGI..." << std::endl;
            has_desktop_frame = false;
            Sleep(120);
            init_dupl_and_encoder();
            continue;
        } else if (hrCapture != DXGI_ERROR_WAIT_TIMEOUT) {
            Sleep(10);
            continue;
        }

        auto now = std::chrono::steady_clock::now();
        auto ms_since_last = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_encode_tp).count();
        bool need_keyframe = g_force_keyframe.load();
        bool need_keepalive = has_desktop_frame && (ms_since_last >= 1000);

        if (has_desktop_frame && (need_keyframe || need_keepalive || (desktop_changed && ms_since_last >= 14))) {
            uint64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(now - start_tp).count();
            CodificarEEnviar(c, frame, pkt, elapsed_us, sent_count);
            last_encode_tp = now;
        }
    }

    cleanup_all();
    std::cout << "[REMOTE] Thread de video finalizada." << std::endl;
}

void EncerrarSessaoEReiniciarWebRTC() {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    g_session_active = false;
    g_video_track_open = false;
    if (g_video_thread.joinable()) g_video_thread.join();
    RestaurarResolucaoOriginal();
    webrtc_pipeline::Shutdown();
    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");
}

void IniciarSessaoVideo() {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    if (g_session_active) return;
    if (g_video_thread.joinable()) g_video_thread.join();
    g_session_active = true;
    g_force_keyframe = true;
    g_video_thread = std::thread(ProcessoDeVideo);
}

void ProcessarComandoInput(const std::string& data_json) {
    try {
        json cmd = json::parse(data_json);
        std::string acao = cmd.value("action", "");

        if (acao == "mouse_move") {
            float x_rel = std::clamp(cmd.value("x_rel", 0.0f), 0.0f, 1.0f);
            float y_rel = std::clamp(cmd.value("y_rel", 0.0f), 0.0f, 1.0f);
            // SendInput absoluto (0..65535): suave, exato em DPI escalado e compativel com apps/jogos
            INPUT input = {};
            input.type = INPUT_MOUSE;
            input.mi.dx = static_cast<LONG>(x_rel * 65535.0f + 0.5f);
            input.mi.dy = static_cast<LONG>(y_rel * 65535.0f + 0.5f);
            input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
            SendInput(1, &input, sizeof(INPUT));
        } else if (acao == "mouse_down" || acao == "mouse_up") {
            INPUT input = {};
            input.type = INPUT_MOUSE;
            std::string btn = cmd.value("button", "left");
            bool down = (acao == "mouse_down");
            if (btn == "left") input.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            else if (btn == "right") input.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            else if (btn == "middle") input.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            if (input.mi.dwFlags != 0) SendInput(1, &input, sizeof(INPUT));
        } else if (acao == "mouse_wheel") {
            INPUT input = {};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_WHEEL;
            input.mi.mouseData = static_cast<DWORD>(cmd.value("delta", 0));
            SendInput(1, &input, sizeof(INPUT));
        } else if (acao == "key_down" || acao == "key_up") {
            int vk = cmd.value("vk", 0);
            if (vk > 0 && vk < 256) {
                INPUT input = {};
                input.type = INPUT_KEYBOARD;
                input.ki.wVk = static_cast<WORD>(vk);
                input.ki.dwFlags = (acao == "key_up") ? KEYEVENTF_KEYUP : 0;
                SendInput(1, &input, sizeof(INPUT));
            }
        } else if (acao == "request_keyframe") {
            g_force_keyframe = true;
            EnviarHostInfo();
        } else if (acao == "set_quality") {
            std::string mode = cmd.value("mode", "ultra_444");
            if (mode == "ultra_444" || mode == "high" || mode == "balanced") {
                {
                    std::lock_guard<std::mutex> lock(g_quality_mutex);
                    g_quality_mode = mode;
                }
                g_quality_dirty = true;
                g_force_keyframe = true;
                std::cout << "[REMOTE] Qualidade alterada ao vivo pelo Admin: " << mode << std::endl;
            }
        } else if (acao == "set_resolution") {
            int w = cmd.value("width", 0);
            int h = cmd.value("height", 0);
            if (w >= 1024 && h >= 720) {
                AlterarResolucaoTemporaria(w, h);
            } else if (w == 0 && h == 0) {
                RestaurarResolucaoOriginal();
            }
        } else if (acao == "ping") {
            json pong = { {"action", "pong"}, {"ts", cmd.value("ts", int64_t(0))} };
            webrtc_pipeline::SendDataMessage(pong.dump());
        }
    } catch (...) {}
}

int main(int argc, char* argv[]) {
    AtivarDpiAwarenessCompativel();
    std::cout << ">>> REMOTE NOOB HOST v3 (SRTP/UDP + ConstQP 4:4:4 + 0ms Cursor Sync) <<<" << std::endl;

    CarregarConfiguracao(argc, argv);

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
        std::cout << "[REMOTE] WebRTC desconectado." << std::endl;
        g_video_track_open = false;
    });
    webrtc_pipeline::SetOnDataReceived(ProcessarComandoInput);

    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");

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
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");
                if (tipo == "connected_by_viewer") {
                    std::cout << "[REMOTE] Admin conectado. Preparando sessao SRTP..." << std::endl;
                    IniciarSessaoVideo();
                } else if (tipo == "peer_disconnected") {
                    std::cout << "[REMOTE] Admin desconectou. Reiniciando sessao..." << std::endl;
                    std::thread(EncerrarSessaoEReiniciarWebRTC).detach();
                } else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                    webrtc_pipeline::ProcessSignalingMessage(msg->str);
                }
            } catch (...) {}
        }
    });

    g_webSocket.start();
    while (true) Sleep(1000);
    return 0;
}
