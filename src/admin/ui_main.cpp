#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <vector>
#include <thread>
#include <algorithm>
#include <mutex>
#include <atomic>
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

HWND g_hWnd = nullptr;
ID3D11Device* g_pDevice = nullptr;
ID3D11DeviceContext* g_pContext = nullptr;
IDXGISwapChain1* g_pSwapChain = nullptr;

ID3D11VideoDevice* g_pVideoDevice = nullptr;
ID3D11VideoContext* g_pVideoContext = nullptr;
ID3D11VideoProcessorEnumerator* g_pVideoEnum = nullptr;
ID3D11VideoProcessor* g_pVideoProcessor = nullptr;
ID3D11VideoProcessorInputView* g_pInputView = nullptr;
ID3D11Texture2D* g_pVideoTex = nullptr;

UINT g_videoWidth = 0;
UINT g_videoHeight = 0;
int g_srcPixFmt = AV_PIX_FMT_NONE;
UINT g_backBufferW = 0;
UINT g_backBufferH = 0;
RECT g_targetRect = { 0, 0, 1280, 720 };
std::vector<uint8_t> g_bgraBuffer;

AVCodecContext* g_pCodecCtx = nullptr;
AVFrame* g_pFrame = nullptr;
AVPacket* g_pPacket = nullptr;
SwsContext* g_pSwsCtx = nullptr;

ix::WebSocket webSocket;
std::string g_server_url = "ws://127.0.0.1:9314";
std::string target_pc_id;
std::mutex g_d3d11Mutex;
std::atomic<uint64_t> g_decodedFrames{ 0 };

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
                std::cout << "[ADMIN] Config carregada de " << path.string() << " -> " << g_server_url << std::endl;
                break;
            } catch (const std::exception& e) {
                std::cerr << "[ADMIN AVISO] Erro ao ler " << path.string() << ": " << e.what() << std::endl;
            }
        }
    }

    for (int i = 1; i + 1 < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--server") {
            g_server_url = argv[++i];
        } else if (arg == "--pin") {
            target_pc_id = argv[++i];
        }
    }
}

void EnviarComandoMouseWebRTC(int x, int y) {
    RECT r;
    {
        std::lock_guard<std::mutex> lock(g_d3d11Mutex);
        r = g_targetRect;
    }
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;

    float x_rel = std::clamp(static_cast<float>(x - r.left) / static_cast<float>(w), 0.0f, 1.0f);
    float y_rel = std::clamp(static_cast<float>(y - r.top) / static_cast<float>(h), 0.0f, 1.0f);

    json payload = { {"action", "mouse_move"}, {"x_rel", x_rel}, {"y_rel", y_rel} };
    webrtc_pipeline::SendDataMessage(payload.dump());
}

void LiberarPipelineVideoD3D11() {
    if (g_pInputView) { g_pInputView->Release(); g_pInputView = nullptr; }
    if (g_pVideoProcessor) { g_pVideoProcessor->Release(); g_pVideoProcessor = nullptr; }
    if (g_pVideoEnum) { g_pVideoEnum->Release(); g_pVideoEnum = nullptr; }
    if (g_pVideoTex) { g_pVideoTex->Release(); g_pVideoTex = nullptr; }
}

bool ReconstruirPipelineVideoD3D11(UINT vidW, UINT vidH, UINT outW, UINT outH) {
    LiberarPipelineVideoD3D11();
    if (!g_pDevice || !g_pVideoDevice || vidW == 0 || vidH == 0 || outW == 0 || outH == 0) return false;

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = vidW;
    texDesc.Height = vidH;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = 0; // Obrigatorio para CreateVideoProcessorInputView em textura BGRA DEFAULT

    HRESULT hr = g_pDevice->CreateTexture2D(&texDesc, nullptr, &g_pVideoTex);
    if (FAILED(hr)) {
        std::cerr << "[ADMIN ERRO] CreateTexture2D BGRA falhou! HR: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc = {};
    vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vpDesc.InputFrameRate = { 60, 1 };
    vpDesc.InputWidth = vidW;
    vpDesc.InputHeight = vidH;
    vpDesc.OutputFrameRate = { 60, 1 };
    vpDesc.OutputWidth = outW;
    vpDesc.OutputHeight = outH;
    vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    hr = g_pVideoDevice->CreateVideoProcessorEnumerator(&vpDesc, &g_pVideoEnum);
    if (FAILED(hr)) {
        std::cerr << "[ADMIN ERRO] CreateVideoProcessorEnumerator falhou! HR: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    hr = g_pVideoDevice->CreateVideoProcessor(g_pVideoEnum, 0, &g_pVideoProcessor);
    if (FAILED(hr)) {
        std::cerr << "[ADMIN ERRO] CreateVideoProcessor falhou! HR: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inDesc = {};
    inDesc.FourCC = 0;
    inDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inDesc.Texture2D.MipSlice = 0;
    inDesc.Texture2D.ArraySlice = 0;

    hr = g_pVideoDevice->CreateVideoProcessorInputView(g_pVideoTex, g_pVideoEnum, &inDesc, &g_pInputView);
    if (FAILED(hr)) {
        std::cerr << "[ADMIN ERRO] CreateVideoProcessorInputView falhou! HR: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    g_backBufferW = outW;
    g_backBufferH = outH;
    return true;
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
        case WM_MOUSEMOVE:
            EnviarComandoMouseWebRTC(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        case WM_LBUTTONDOWN:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "left"} }).dump());
            return 0;
        case WM_LBUTTONUP:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "left"} }).dump());
            return 0;
        case WM_RBUTTONDOWN:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "right"} }).dump());
            return 0;
        case WM_RBUTTONUP:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "right"} }).dump());
            return 0;
        case WM_MBUTTONDOWN:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_down"}, {"button", "middle"} }).dump());
            return 0;
        case WM_MBUTTONUP:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_up"}, {"button", "middle"} }).dump());
            return 0;
        case WM_MOUSEWHEEL:
            webrtc_pipeline::SendDataMessage(json({ {"action", "mouse_wheel"}, {"delta", GET_WHEEL_DELTA_WPARAM(wParam)} }).dump());
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            webrtc_pipeline::SendDataMessage(json({ {"action", "key_down"}, {"vk", static_cast<int>(wParam)} }).dump());
            return 0;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            webrtc_pipeline::SendDataMessage(json({ {"action", "key_up"}, {"vk", static_cast<int>(wParam)} }).dump());
            return 0;
        case WM_SIZE: {
            UINT newW = LOWORD(lParam);
            UINT newH = HIWORD(lParam);
            if (g_pSwapChain && newW > 0 && newH > 0) {
                std::lock_guard<std::mutex> lock(g_d3d11Mutex);
                g_pSwapChain->ResizeBuffers(0, newW, newH, DXGI_FORMAT_UNKNOWN, 0);
                g_backBufferW = 0;
                g_backBufferH = 0;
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

bool InicializarHardware(HWND hwnd) {
    RECT rect;
    GetClientRect(hwnd, &rect);
    UINT width = std::max<UINT>(1, rect.right - rect.left);
    UINT height = std::max<UINT>(1, rect.bottom - rect.top);

    D3D_FEATURE_LEVEL featureLevel;
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, creationFlags, nullptr, 0, D3D11_SDK_VERSION, &g_pDevice, &featureLevel, &g_pContext);
    if (FAILED(hr)) {
        std::cerr << "[ADMIN ERRO] D3D11CreateDevice falhou! HR: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    g_pDevice->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&g_pVideoDevice);
    g_pContext->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&g_pVideoContext);

    IDXGIDevice* pDxgiDevice = nullptr;
    IDXGIAdapter* pDxgiAdapter = nullptr;
    IDXGIFactory2* pDxgiFactory = nullptr;
    g_pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);
    pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pDxgiFactory);

    DXGI_SWAP_CHAIN_DESC1 swapDesc = {};
    swapDesc.Width = width;
    swapDesc.Height = height;
    swapDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    hr = pDxgiFactory->CreateSwapChainForHwnd(g_pDevice, hwnd, &swapDesc, nullptr, nullptr, &g_pSwapChain);
    pDxgiFactory->Release();
    pDxgiAdapter->Release();
    pDxgiDevice->Release();
    if (FAILED(hr)) {
        std::cerr << "[ADMIN ERRO] CreateSwapChainForHwnd falhou! HR: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
        ID3D11RenderTargetView* pRTV = nullptr;
        if (SUCCEEDED(g_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRTV))) {
            float clearColor[4] = { 0.08f, 0.08f, 0.10f, 1.0f };
            g_pContext->ClearRenderTargetView(pRTV, clearColor);
            pRTV->Release();
        }
        pBackBuffer->Release();
        g_pSwapChain->Present(1, 0);
    }

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        std::cerr << "[ADMIN ERRO] Decoder H.264 nao encontrado no FFmpeg." << std::endl;
        return false;
    }
    g_pCodecCtx = avcodec_alloc_context3(codec);
    g_pCodecCtx->thread_count = 4;
    g_pCodecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;

    if (avcodec_open2(g_pCodecCtx, codec, NULL) < 0) {
        std::cerr << "[ADMIN ERRO] Falha ao abrir decoder H.264." << std::endl;
        return false;
    }
    g_pFrame = av_frame_alloc();
    g_pPacket = av_packet_alloc();
    return true;
}

void OnVideoPacket(const uint8_t* data, size_t size) {
    std::lock_guard<std::mutex> lock(g_d3d11Mutex);
    if (!g_pCodecCtx || !g_pSwapChain || !g_pContext || !data || size == 0) return;

    // Aloca pacote FFmpeg com padding seguro exigido pelo decoder H.264
    if (av_new_packet(g_pPacket, static_cast<int>(size)) < 0) return;
    std::memcpy(g_pPacket->data, data, size);

    int send_res = avcodec_send_packet(g_pCodecCtx, g_pPacket);
    av_packet_unref(g_pPacket);
    if (send_res < 0) return;

    while (avcodec_receive_frame(g_pCodecCtx, g_pFrame) == 0) {
        uint64_t frameNum = ++g_decodedFrames;
        UINT fW = static_cast<UINT>(g_pFrame->width);
        UINT fH = static_cast<UINT>(g_pFrame->height);
        if (fW == 0 || fH == 0) continue;

        ID3D11Texture2D* pBackBuffer = nullptr;
        if (FAILED(g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
            continue;
        }
        D3D11_TEXTURE2D_DESC bbDesc = {};
        pBackBuffer->GetDesc(&bbDesc);

        if (g_videoWidth != fW || g_videoHeight != fH || g_srcPixFmt != g_pFrame->format) {
            g_videoWidth = fW;
            g_videoHeight = fH;
            g_srcPixFmt = g_pFrame->format;

            if (g_pSwsCtx) { sws_freeContext(g_pSwsCtx); g_pSwsCtx = nullptr; }
            g_pSwsCtx = sws_getContext(
                fW, fH, static_cast<AVPixelFormat>(g_pFrame->format),
                fW, fH, AV_PIX_FMT_BGRA,
                SWS_FAST_BILINEAR, nullptr, nullptr, nullptr
            );
            g_bgraBuffer.resize(static_cast<size_t>(fW) * fH * 4);
            std::cout << "[ADMIN] Resolucao H.264 decodificada: " << fW << "x" << fH << std::endl;

            ReconstruirPipelineVideoD3D11(fW, fH, bbDesc.Width, bbDesc.Height);
        } else if (g_backBufferW != bbDesc.Width || g_backBufferH != bbDesc.Height) {
            ReconstruirPipelineVideoD3D11(fW, fH, bbDesc.Width, bbDesc.Height);
        }

        if (!g_pSwsCtx || !g_pVideoTex || !g_pInputView || !g_pVideoProcessor) {
            pBackBuffer->Release();
            continue;
        }

        uint8_t* dst[4] = { g_bgraBuffer.data(), nullptr, nullptr, nullptr };
        int dst_linesize[4] = { static_cast<int>(fW * 4), 0, 0, 0 };
        sws_scale(g_pSwsCtx, g_pFrame->data, g_pFrame->linesize, 0, fH, dst, dst_linesize);

        g_pContext->UpdateSubresource(g_pVideoTex, 0, nullptr, g_bgraBuffer.data(), fW * 4, 0);

        int winW = static_cast<int>(bbDesc.Width);
        int winH = static_cast<int>(bbDesc.Height);
        float srcAspect = static_cast<float>(fW) / static_cast<float>(fH);
        float winAspect = static_cast<float>(winW) / static_cast<float>(std::max(1, winH));

        int destW = winW, destH = winH, destX = 0, destY = 0;
        if (srcAspect > winAspect) {
            destH = static_cast<int>(winW / srcAspect);
            destY = (winH - destH) / 2;
        } else {
            destW = static_cast<int>(winH * srcAspect);
            destX = (winW - destW) / 2;
        }
        g_targetRect = { destX, destY, destX + destW, destY + destH };

        g_pVideoContext->VideoProcessorSetStreamDestRect(g_pVideoProcessor, 0, TRUE, &g_targetRect);

        ID3D11RenderTargetView* pRTV = nullptr;
        if (SUCCEEDED(g_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRTV))) {
            float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            g_pContext->ClearRenderTargetView(pRTV, clearColor);
            pRTV->Release();
        }

        ID3D11VideoProcessorOutputView* pOutputView = nullptr;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outDesc = {};
        outDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        outDesc.Texture2D.MipSlice = 0;

        if (SUCCEEDED(g_pVideoDevice->CreateVideoProcessorOutputView(pBackBuffer, g_pVideoEnum, &outDesc, &pOutputView))) {
            D3D11_VIDEO_PROCESSOR_STREAM streamData = {};
            streamData.Enable = TRUE;
            streamData.pInputSurface = g_pInputView;

            HRESULT hrBlt = g_pVideoContext->VideoProcessorBlt(g_pVideoProcessor, pOutputView, 0, 1, &streamData);
            if (FAILED(hrBlt)) {
                std::cerr << "[ADMIN ERRO] VideoProcessorBlt falhou! HR: 0x" << std::hex << hrBlt << std::dec << std::endl;
            }
            pOutputView->Release();
        }

        pBackBuffer->Release();
        g_pSwapChain->Present(0, 0);

        if (frameNum <= 5 || frameNum % 120 == 0) {
            std::cout << "[ADMIN] Frame #" << frameNum << " renderizado (" << fW << "x" << fH << ")" << std::endl;
        }
    }
}

int main(int argc, char* argv[]) {
    std::cout << ">>> REMOTE NOOB ADMIN (WEBRTC + DIRECTX 11 + FFMPEG) <<<" << std::endl;
    CarregarConfiguracao(argc, argv);

    if (target_pc_id.empty()) {
        std::cout << "Digite o PIN do PC Host: ";
        std::cin >> target_pc_id;
    } else {
        std::cout << "[ADMIN] Conectando ao PIN via CLI: " << target_pc_id << std::endl;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"RemoteNoobAdminClass";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);

    g_hWnd = CreateWindowExW(
        0, L"RemoteNoobAdminClass", L"Remote Noob Admin - DirectX 11 / H.264",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720,
        NULL, NULL, GetModuleHandle(NULL), NULL
    );

    if (!g_hWnd || !InicializarHardware(g_hWnd)) {
        std::cerr << "[ADMIN ERRO] Falha ao inicializar janela/hardware." << std::endl;
        return 1;
    }

    ShowWindow(g_hWnd, SW_SHOW);

    ix::initNetSystem();
    webSocket.setUrl(g_server_url);

    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::cout << "[ADMIN] Conectado ao servidor de sinalizacao: " << g_server_url << std::endl;
            json req = { {"type", "connect"}, {"target_id", target_pc_id} };
            webSocket.send(req.dump());
        } else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");

                if (tipo == "connect_success") {
                    std::cout << "[ADMIN] Handshake aceito! Iniciando motor WebRTC P2P..." << std::endl;
                    webrtc_pipeline::SetOnSignalingMessage([](const std::string& sdp_msg) {
                        if (webSocket.getReadyState() == ix::ReadyState::Open) {
                            webSocket.send(sdp_msg);
                        }
                    });
                    webrtc_pipeline::SetOnVideoPacketReceived(OnVideoPacket);
                    webrtc_pipeline::Initialize(webrtc_pipeline::Role::ADMIN, "stun:stun.l.google.com:19302");
                    webrtc_pipeline::StartConnection();
                } else if (tipo == "error") {
                    std::cerr << "\n[ADMIN ERRO] " << resposta.value("msg", "Host Indisponivel") << std::endl;
                    PostMessage(g_hWnd, WM_CLOSE, 0, 0);
                } else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                    webrtc_pipeline::ProcessSignalingMessage(msg->str);
                }
            } catch (...) {}
        }
    });

    webSocket.start();

    MSG msg = {};
    while (GetMessage(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    webSocket.stop();
    webrtc_pipeline::Shutdown();

    {
        std::lock_guard<std::mutex> lock(g_d3d11Mutex);
        LiberarPipelineVideoD3D11();
        if (g_pVideoContext) { g_pVideoContext->Release(); g_pVideoContext = nullptr; }
        if (g_pVideoDevice) { g_pVideoDevice->Release(); g_pVideoDevice = nullptr; }
        if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
        if (g_pContext) { g_pContext->Release(); g_pContext = nullptr; }
        if (g_pDevice) { g_pDevice->Release(); g_pDevice = nullptr; }

        if (g_pCodecCtx) avcodec_free_context(&g_pCodecCtx);
        if (g_pFrame) av_frame_free(&g_pFrame);
        if (g_pPacket) av_packet_free(&g_pPacket);
        if (g_pSwsCtx) { sws_freeContext(g_pSwsCtx); g_pSwsCtx = nullptr; }
    }

    return 0;
}
