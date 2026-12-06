#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <vector>
#include <atomic>
#include <mutex>
#include <chrono>
#include <algorithm>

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
    std::string g_server_url = "ws://127.0.0.1:9314";
    ix::WebSocket g_webSocket;

    std::atomic<bool> g_session_active{ false };
    std::atomic<bool> g_video_channel_open{ false };
    std::atomic<bool> g_force_keyframe{ true };
    bool g_use_test_pattern = false;
    std::mutex g_session_mutex;
    std::thread g_video_thread;
}

fs::path GetExecutableDir() {
    WCHAR buffer[MAX_PATH] = {};
    GetModuleFileNameW(NULL, buffer, MAX_PATH);
    return fs::path(buffer).parent_path();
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
                std::string ip = net.value("signaling_server_ip", "127.0.0.1");
                int port = net.value("signaling_server_port", 9314);
                g_server_url = "ws://" + ip + ":" + std::to_string(port);
                std::cout << "[REMOTE] Config carregada de " << path.string() << " -> " << g_server_url << std::endl;
                break;
            } catch (const std::exception& e) {
                std::cerr << "[REMOTE AVISO] Erro ao ler " << path.string() << ": " << e.what() << std::endl;
            }
        }
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--server" && i + 1 < argc) {
            g_server_url = argv[++i];
            std::cout << "[REMOTE] Servidor sobrescrito via CLI -> " << g_server_url << std::endl;
        } else if (arg == "--test-pattern") {
            g_use_test_pattern = true;
            std::cout << "[REMOTE] Modo --test-pattern ativo (gerador de video sintetico)." << std::endl;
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

AVCodecContext* AbrirMelhorEncoderH264(int width, int height) {
    // Tenta abrir cada encoder em ordem de preferencia (hardware primeiro, depois software)
    const char* encoder_names[] = { "h264_nvenc", "h264_amf", "h264_qsv", "libx264", "h264_mf" };

    auto tentar_abrir = [&](const AVCodec* codec) -> AVCodecContext* {
        if (!codec) return nullptr;
        AVCodecContext* c = avcodec_alloc_context3(codec);
        if (!c) return nullptr;

        c->width = width;
        c->height = height;
        c->time_base = { 1, 60 };
        c->framerate = { 60, 1 };
        c->gop_size = 60;
        c->max_b_frames = 0;
        c->bit_rate = 4000000; // 4 Mbps
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        // Sem AV_CODEC_FLAG_GLOBAL_HEADER -> SPS/PPS em Annex-B inline nos keyframes

        std::string name = codec->name ? codec->name : "";
        if (name == "libx264") {
            av_opt_set(c->priv_data, "preset", "ultrafast", 0);
            av_opt_set(c->priv_data, "tune", "zerolatency", 0);
            av_opt_set(c->priv_data, "repeat-headers", "1", 0);
        } else if (name == "h264_nvenc") {
            av_opt_set(c->priv_data, "preset", "p1", 0);
            av_opt_set(c->priv_data, "tune", "ull", 0);
            av_opt_set(c->priv_data, "zerolatency", "1", 0);
            av_opt_set(c->priv_data, "repeat_headers", "1", 0);
        } else if (name == "h264_amf") {
            av_opt_set(c->priv_data, "usage", "ultralowlatency", 0);
            av_opt_set(c->priv_data, "quality", "speed", 0);
            av_opt_set(c->priv_data, "header_insertion_mode", "idr", 0);
        } else if (name == "h264_qsv") {
            av_opt_set(c->priv_data, "preset", "veryfast", 0);
            av_opt_set(c->priv_data, "low_power", "1", 0);
        } else if (name == "h264_mf") {
            c->pix_fmt = AV_PIX_FMT_NV12;
            av_opt_set(c->priv_data, "rate_control", "cbr", 0);
            av_opt_set(c->priv_data, "scenario", "live_streaming", 0);
        }

        if (avcodec_open2(c, codec, NULL) == 0) {
            std::cout << "[REMOTE] Encoder H.264 ativo: " << name << " (" << width << "x" << height << ")" << std::endl;
            return c;
        }

        avcodec_free_context(&c);
        return nullptr;
    };

    for (const char* name : encoder_names) {
        if (const AVCodec* codec = avcodec_find_encoder_by_name(name)) {
            if (AVCodecContext* ctx = tentar_abrir(codec)) {
                return ctx;
            }
        }
    }

    if (const AVCodec* fallback = avcodec_find_encoder(AV_CODEC_ID_H264)) {
        return tentar_abrir(fallback);
    }
    return nullptr;
}

void ProcessoDeVideoGDI() {
    const int capture_w = GetSystemMetrics(SM_CXSCREEN);
    const int capture_h = GetSystemMetrics(SM_CYSCREEN);
    const int enc_w = capture_w & ~1;
    const int enc_h = capture_h & ~1;

    std::cout << "[REMOTE] Iniciando captura fallback GDI: " << capture_w << "x" << capture_h
              << " | Encoder: " << enc_w << "x" << enc_h << std::endl;

    AVCodecContext* c = AbrirMelhorEncoderH264(enc_w, enc_h);
    if (!c) {
        std::cerr << "[REMOTE ERRO] Nenhum encoder H.264 funcional encontrado (GDI)." << std::endl;
        return;
    }

    HDC hScreenDC = GetDC(NULL);
    HDC hMemDC = CreateCompatibleDC(hScreenDC);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = capture_w;
    bmi.bmiHeader.biHeight = -capture_h; // top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hBitmap = CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    HGDIOBJ hOldBmp = SelectObject(hMemDC, hBitmap);

    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt;
    frame->width = c->width;
    frame->height = c->height;
    av_frame_get_buffer(frame, 0);

    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws_ctx = sws_getContext(
        capture_w, capture_h, AV_PIX_FMT_BGRA,
        enc_w, enc_h, c->pix_fmt,
        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr
    );

    int64_t frame_pts = 0;
    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoChannelOpen()) {
            Sleep(20);
            continue;
        }
        if (webrtc_pipeline::GetVideoBufferedAmount() > 1500000) {
            Sleep(16);
            continue;
        }

        auto t0 = std::chrono::steady_clock::now();
        if (BitBlt(hMemDC, 0, 0, capture_w, capture_h, hScreenDC, 0, 0, SRCCOPY)) {
            av_frame_make_writable(frame);
            const uint8_t* src[1] = { reinterpret_cast<const uint8_t*>(pBits) };
            int src_linesize[1] = { capture_w * 4 };
            sws_scale(sws_ctx, src, src_linesize, 0, capture_h, frame->data, frame->linesize);

            frame->pts = frame_pts++;
            frame->pict_type = g_force_keyframe.exchange(false) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

            int send_rc = avcodec_send_frame(c, frame);
            if (send_rc == 0) {
                while (true) {
                    int recv_rc = avcodec_receive_packet(c, pkt);
                    if (recv_rc == 0) {
                        webrtc_pipeline::SendVideoPacket(pkt->data, pkt->size);
                        if (frame_pts <= 5 || frame_pts % 120 == 0) {
                            std::cout << "[REMOTE/GDI] Frame H.264 #" << frame_pts << " enviado (" << pkt->size << " bytes)" << std::endl;
                        }
                        av_packet_unref(pkt);
                    } else {
                        if (recv_rc != AVERROR(EAGAIN) && recv_rc != AVERROR_EOF) {
                            std::cerr << "[REMOTE/GDI ERRO] avcodec_receive_packet: " << recv_rc << std::endl;
                        }
                        break;
                    }
                }
            } else {
                static int err_logged = 0;
                if (err_logged++ < 5) {
                    std::cerr << "[REMOTE/GDI ERRO] avcodec_send_frame: " << send_rc << std::endl;
                }
            }
        } else {
            static int blt_logged = 0;
            if (blt_logged++ < 3) {
                std::cerr << "[REMOTE/GDI ERRO] BitBlt falhou. GetLastError=" << GetLastError() << std::endl;
            }
        }

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (elapsed < 33) Sleep(static_cast<DWORD>(33 - elapsed)); // ~30 FPS no fallback GDI
    }

    SelectObject(hMemDC, hOldBmp);
    DeleteObject(hBitmap);
    DeleteDC(hMemDC);
    ReleaseDC(NULL, hScreenDC);
    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    sws_freeContext(sws_ctx);
    std::cout << "[REMOTE/GDI] Thread de video finalizada." << std::endl;
}

void ProcessoDeVideoTestPattern() {
    const int width = 1280;
    const int height = 720;
    std::cout << "[REMOTE/TEST] Iniciando gerador sintetico: " << width << "x" << height << std::endl;

    AVCodecContext* c = AbrirMelhorEncoderH264(width, height);
    if (!c) {
        std::cerr << "[REMOTE/TEST ERRO] Nenhum encoder H.264 funcional encontrado." << std::endl;
        return;
    }

    std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4, 0);
    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt;
    frame->width = c->width;
    frame->height = c->height;
    av_frame_get_buffer(frame, 0);

    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws_ctx = sws_getContext(
        width, height, AV_PIX_FMT_BGRA,
        width, height, c->pix_fmt,
        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr
    );

    int64_t frame_pts = 0;
    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoChannelOpen()) { Sleep(20); continue; }
        if (webrtc_pipeline::GetVideoBufferedAmount() > 1500000) { Sleep(16); continue; }

        // Barra animada colorida para validar encode/decode
        for (int y = 0; y < height; ++y) {
            uint8_t* row = bgra.data() + static_cast<size_t>(y) * width * 4;
            for (int x = 0; x < width; ++x) {
                row[x * 4 + 0] = static_cast<uint8_t>((x + frame_pts * 4) & 0xFF);
                row[x * 4 + 1] = static_cast<uint8_t>((y + frame_pts * 2) & 0xFF);
                row[x * 4 + 2] = static_cast<uint8_t>((frame_pts * 5) & 0xFF);
                row[x * 4 + 3] = 255;
            }
        }

        av_frame_make_writable(frame);
        const uint8_t* src[1] = { bgra.data() };
        int src_linesize[1] = { width * 4 };
        sws_scale(sws_ctx, src, src_linesize, 0, height, frame->data, frame->linesize);

        frame->pts = frame_pts++;
        frame->pict_type = g_force_keyframe.exchange(false) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

        if (avcodec_send_frame(c, frame) == 0) {
            while (avcodec_receive_packet(c, pkt) == 0) {
                webrtc_pipeline::SendVideoPacket(pkt->data, pkt->size);
                if (frame_pts <= 5 || frame_pts % 60 == 0) {
                    std::cout << "[REMOTE/TEST] Frame H.264 #" << frame_pts << " enviado (" << pkt->size << " bytes)" << std::endl;
                }
                av_packet_unref(pkt);
            }
        }
        Sleep(33);
    }

    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    sws_freeContext(sws_ctx);
}

void ProcessoDeVideo() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct ComGuard { ~ComGuard() { CoUninitialize(); } } com_guard;

    std::cout << "[REMOTE] Thread de video iniciada. Aguardando video_channel abrir..." << std::endl;

    while (g_session_active && !g_video_channel_open) {
        Sleep(20);
    }
    if (!g_session_active) return;

    if (g_use_test_pattern) {
        ProcessoDeVideoTestPattern();
        return;
    }

    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    D3D_FEATURE_LEVEL featureLevel;

    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, creationFlags, nullptr, 0, D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
    if (FAILED(hr)) {
        std::cerr << "[REMOTE AVISO] D3D11CreateDevice falhou (HR: 0x" << std::hex << hr << std::dec << "). Acionando fallback GDI..." << std::endl;
        ProcessoDeVideoGDI();
        return;
    }

    IDXGIDevice* pDxgiDevice = nullptr;
    IDXGIAdapter* pDxgiAdapter = nullptr;
    IDXGIOutput* pDxgiOutput = nullptr;
    IDXGIOutput1* pDxgiOutput1 = nullptr;
    IDXGIOutputDuplication* pDeskDupl = nullptr;

    auto cleanup_dxgi = [&]() {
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
        std::cerr << "[REMOTE AVISO] Falha ao enumerar monitor DXGI. Acionando fallback GDI..." << std::endl;
        cleanup_dxgi();
        ProcessoDeVideoGDI();
        return;
    }

    hr = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
    if (FAILED(hr)) {
        std::cerr << "[REMOTE AVISO] DuplicateOutput falhou (HR: 0x" << std::hex << hr << std::dec << "). Acionando fallback GDI..." << std::endl;
        cleanup_dxgi();
        ProcessoDeVideoGDI();
        return;
    }

    DXGI_OUTDUPL_DESC duplDesc = {};
    pDeskDupl->GetDesc(&duplDesc);

    const int capture_w = static_cast<int>(duplDesc.ModeDesc.Width);
    const int capture_h = static_cast<int>(duplDesc.ModeDesc.Height);
    const int enc_w = capture_w & ~1;
    const int enc_h = capture_h & ~1;

    std::cout << "[REMOTE] DXGI Output: " << capture_w << "x" << capture_h
              << " | Encoder: " << enc_w << "x" << enc_h << std::endl;

    // Textura STAGING com dimensoes EXATAS da captura DXGI (obrigatorio para CopyResource)
    D3D11_TEXTURE2D_DESC stagingDesc = {};
    stagingDesc.Width = capture_w;
    stagingDesc.Height = capture_h;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = duplDesc.ModeDesc.Format;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* pStagingTexture = nullptr;
    hr = pDevice->CreateTexture2D(&stagingDesc, nullptr, &pStagingTexture);
    if (FAILED(hr)) {
        std::cerr << "[REMOTE ERRO] Falha ao criar StagingTexture. HR: 0x" << std::hex << hr << std::dec << std::endl;
        cleanup_dxgi();
        return;
    }

    AVCodecContext* c = AbrirMelhorEncoderH264(enc_w, enc_h);
    if (!c) {
        std::cerr << "[REMOTE ERRO] Nenhum encoder H.264 funcional encontrado." << std::endl;
        pStagingTexture->Release();
        cleanup_dxgi();
        return;
    }

    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt;
    frame->width = c->width;
    frame->height = c->height;
    av_frame_get_buffer(frame, 0);

    AVPacket* pkt = av_packet_alloc();

    SwsContext* sws_ctx = sws_getContext(
        capture_w, capture_h, AV_PIX_FMT_BGRA,
        enc_w, enc_h, c->pix_fmt,
        SWS_FAST_BILINEAR, nullptr, nullptr, nullptr
    );

    int64_t frame_pts = 0;
    bool has_valid_frame = false;
    auto last_send_time = std::chrono::steady_clock::now();

    while (g_session_active) {
        if (!webrtc_pipeline::IsVideoChannelOpen()) {
            Sleep(20);
            continue;
        }

        // Backpressure simples: se fila SCTP passar de 1.5 MB, aguarda drenar
        if (webrtc_pipeline::GetVideoBufferedAmount() > 1500000) {
            Sleep(10);
            continue;
        }

        IDXGIResource* pDesktopResource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        HRESULT hrCapture = pDeskDupl ? pDeskDupl->AcquireNextFrame(33, &frameInfo, &pDesktopResource) : DXGI_ERROR_ACCESS_LOST;

        bool got_new_frame = false;
        if (SUCCEEDED(hrCapture)) {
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
                    got_new_frame = true;
                    has_valid_frame = true;
                }
            }
            pDesktopResource->Release();
            pDeskDupl->ReleaseFrame();
        } else if (hrCapture == DXGI_ERROR_ACCESS_LOST) {
            std::cout << "[REMOTE] DXGI_ERROR_ACCESS_LOST. Recriando DuplicateOutput..." << std::endl;
            if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
            HRESULT hrRecover = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
            if (FAILED(hrRecover)) {
                Sleep(200);
            } else {
                g_force_keyframe = true;
            }
            continue;
        } else if (hrCapture != DXGI_ERROR_WAIT_TIMEOUT) {
            Sleep(16);
            continue;
        }

        // Se a tela esta estatica mas ja temos 1 frame valido, envia keepalive a cada 500ms
        auto now = std::chrono::steady_clock::now();
        bool should_resend_static = !got_new_frame && has_valid_frame &&
            (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_send_time).count() >= 500);

        if (got_new_frame || should_resend_static) {
            frame->pts = frame_pts++;
            if (g_force_keyframe.exchange(false)) {
                frame->pict_type = AV_PICTURE_TYPE_I;
            } else {
                frame->pict_type = AV_PICTURE_TYPE_NONE;
            }

            if (avcodec_send_frame(c, frame) == 0) {
                while (avcodec_receive_packet(c, pkt) == 0) {
                    webrtc_pipeline::SendVideoPacket(pkt->data, pkt->size);
                    if (frame_pts <= 5 || frame_pts % 120 == 0) {
                        std::cout << "[REMOTE] Frame H.264 #" << frame_pts << " enviado (" << pkt->size << " bytes)" << std::endl;
                    }
                    av_packet_unref(pkt);
                }
                last_send_time = now;
            }
        }
    }

    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    sws_freeContext(sws_ctx);
    pStagingTexture->Release();
    cleanup_dxgi();
    std::cout << "[REMOTE] Thread de video finalizada." << std::endl;
}

void EncerrarSessaoEReiniciarWebRTC() {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    g_session_active = false;
    g_video_channel_open = false;
    if (g_video_thread.joinable()) {
        g_video_thread.join();
    }
    webrtc_pipeline::Shutdown();
    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");
}

void IniciarSessaoVideo() {
    std::lock_guard<std::mutex> lock(g_session_mutex);
    if (g_session_active) return;
    if (g_video_thread.joinable()) {
        g_video_thread.join();
    }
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
            int screen_w = GetSystemMetrics(SM_CXSCREEN);
            int screen_h = GetSystemMetrics(SM_CYSCREEN);
            SetCursorPos(static_cast<int>(x_rel * (screen_w - 1)), static_cast<int>(y_rel * (screen_h - 1)));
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
        }
    } catch (...) {}
}

int main(int argc, char* argv[]) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::cout << ">>> REMOTE NOOB HOST (DXGI + FFMPEG + WEBRTC) <<<" << std::endl;

    CarregarConfiguracao(argc, argv);

    webrtc_pipeline::SetOnSignalingMessage([](const std::string& msg) {
        if (g_webSocket.getReadyState() == ix::ReadyState::Open) {
            g_webSocket.send(msg);
        }
    });
    webrtc_pipeline::SetOnConnected([]() {
        std::cout << ">>> [REMOTE] WebRTC Conectado! <<<" << std::endl;
    });
    webrtc_pipeline::SetOnVideoChannelOpen([]() {
        g_video_channel_open = true;
        g_force_keyframe = true;
    });
    webrtc_pipeline::SetOnDisconnected([]() {
        std::cout << "[REMOTE] WebRTC desconectado." << std::endl;
        g_video_channel_open = false;
    });
    webrtc_pipeline::SetOnDataReceived(ProcessarComandoInput);

    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");

    ix::initNetSystem();
    g_webSocket.setUrl(g_server_url);

    g_webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::string meu_pin = ObterIdFixoDoWindows();
            std::cout << "\n==========================================" << std::endl;
            std::cout << " MEU PIN DO REMOTE NOOB: " << meu_pin << std::endl;
            std::cout << " SERVIDOR: " << g_server_url << std::endl;
            std::cout << "==========================================\n" << std::endl;

            json reg = { {"type", "register_host"}, {"hardware_id", meu_pin} };
            g_webSocket.send(reg.dump());
        } else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");
                if (tipo == "connected_by_viewer") {
                    std::cout << "[REMOTE] Admin conectado. Preparando sessao de video..." << std::endl;
                    IniciarSessaoVideo();
                } else if (tipo == "peer_disconnected") {
                    std::cout << "[REMOTE] Admin desconectou. Reiniciando sessao WebRTC..." << std::endl;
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
