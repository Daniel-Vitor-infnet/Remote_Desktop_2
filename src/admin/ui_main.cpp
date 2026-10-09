#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <iostream>
#include <string>
#include <thread>
#include <algorithm>
#include <mutex>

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

ID3D11Texture2D* g_pStagingTex = nullptr;
ID3D11Texture2D* g_pDefaultTex = nullptr;

UINT g_videoWidth = 0;
UINT g_videoHeight = 0;

AVCodecContext* g_pCodecCtx = nullptr;
AVFrame* g_pFrame = nullptr;
AVPacket* g_pPacket = nullptr;
SwsContext* g_pSwsCtx = nullptr;

ix::WebSocket webSocket;
std::string target_pc_id;
std::mutex g_d3d11Mutex;

void EnviarComandoMouseWebRTC(int x, int y, int screen_width, int screen_height) {
    if (screen_width <= 0 || screen_height <= 0) return;
    float x_rel = std::max(0.0f, std::min(1.0f, static_cast<float>(x) / screen_width));
    float y_rel = std::max(0.0f, std::min(1.0f, static_cast<float>(y) / screen_height));

    json payload = { {"action", "mouse_move"}, {"x_rel", x_rel}, {"y_rel", y_rel} };
    webrtc_pipeline::SendDataMessage(payload.dump());
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
        case WM_MOUSEMOVE: {
            RECT rect; GetClientRect(hwnd, &rect);
            EnviarComandoMouseWebRTC(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), rect.right - rect.left, rect.bottom - rect.top);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            json payload = {{"action", "mouse_down"}, {"button", "left"}};
            webrtc_pipeline::SendDataMessage(payload.dump());
            return 0;
        }
        case WM_LBUTTONUP: {
            json payload = {{"action", "mouse_up"}, {"button", "left"}};
            webrtc_pipeline::SendDataMessage(payload.dump());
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
    RECT rect; GetClientRect(hwnd, &rect);
    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;

    D3D_FEATURE_LEVEL featureLevel;
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, creationFlags, nullptr, 0, D3D11_SDK_VERSION, &g_pDevice, &featureLevel, &g_pContext);
    if (FAILED(hr)) return false;

    g_pDevice->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&g_pVideoDevice);
    g_pContext->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&g_pVideoContext);

    IDXGIDevice* pDxgiDevice = nullptr; g_pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    IDXGIAdapter* pDxgiAdapter = nullptr; pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);
    IDXGIFactory2* pDxgiFactory = nullptr; pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pDxgiFactory);

    DXGI_SWAP_CHAIN_DESC1 swapDesc = {};
    swapDesc.Width = width; swapDesc.Height = height;
    swapDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; swapDesc.BufferCount = 2; 
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    hr = pDxgiFactory->CreateSwapChainForHwnd(g_pDevice, hwnd, &swapDesc, nullptr, nullptr, &g_pSwapChain);
    pDxgiFactory->Release(); pDxgiAdapter->Release(); pDxgiDevice->Release();

    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
        ID3D11RenderTargetView* pRTV = nullptr;
        if (SUCCEEDED(g_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRTV))) {
            float clearColor[4] = { 0.1f, 0.1f, 0.1f, 1.0f }; 
            g_pContext->ClearRenderTargetView(pRTV, clearColor);
            pRTV->Release();
        }
        pBackBuffer->Release();
        g_pSwapChain->Present(1, 0);
    }

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    g_pCodecCtx = avcodec_alloc_context3(codec);
    g_pCodecCtx->thread_count = 4;
    g_pCodecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    
    avcodec_open2(g_pCodecCtx, codec, NULL);
    g_pFrame = av_frame_alloc();
    g_pPacket = av_packet_alloc();

    return true;
}

void OnVideoPacket(const uint8_t* data, size_t size) {
    if (!g_pCodecCtx || !g_pSwapChain || !g_pContext) return;

    g_pPacket->data = (uint8_t*)data;
    g_pPacket->size = (int)size;

    if (avcodec_send_packet(g_pCodecCtx, g_pPacket) == 0) {
        while (avcodec_receive_frame(g_pCodecCtx, g_pFrame) == 0) {
            
            std::lock_guard<std::mutex> lock(g_d3d11Mutex);

            if (g_videoWidth != (UINT)g_pFrame->width || g_videoHeight != (UINT)g_pFrame->height) {
                g_videoWidth = g_pFrame->width;
                g_videoHeight = g_pFrame->height;
                std::cout << "[ADMIN] Resolucao H.264 decodificada: " << g_videoWidth << "x" << g_videoHeight << std::endl;

                if (g_pSwsCtx) { sws_freeContext(g_pSwsCtx); g_pSwsCtx = nullptr; }
                if (g_pStagingTex) { g_pStagingTex->Release(); g_pStagingTex = nullptr; }
                if (g_pDefaultTex) { g_pDefaultTex->Release(); g_pDefaultTex = nullptr; }
                if (g_pInputView) { g_pInputView->Release(); g_pInputView = nullptr; }
                if (g_pVideoProcessor) { g_pVideoProcessor->Release(); g_pVideoProcessor = nullptr; }
                if (g_pVideoEnum) { g_pVideoEnum->Release(); g_pVideoEnum = nullptr; }

                g_pSwsCtx = sws_getContext(g_videoWidth, g_videoHeight, AV_PIX_FMT_YUV420P,
                                           g_videoWidth, g_videoHeight, AV_PIX_FMT_NV12,
                                           SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);

                // Correção D3D11: Uso de Textura STAGING para garantir compatibilidade com NV12 na CPU
                D3D11_TEXTURE2D_DESC stagingDesc = {};
                stagingDesc.Width = g_videoWidth; stagingDesc.Height = g_videoHeight;
                stagingDesc.MipLevels = 1; stagingDesc.ArraySize = 1;
                stagingDesc.Format = DXGI_FORMAT_NV12; stagingDesc.SampleDesc.Count = 1;
                stagingDesc.Usage = D3D11_USAGE_STAGING; 
                stagingDesc.BindFlags = 0; // Staging não pode ter BindFlags
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                
                HRESULT hrTex = g_pDevice->CreateTexture2D(&stagingDesc, nullptr, &g_pStagingTex);
                if (FAILED(hrTex)) std::cout << "[ADMIN ERRO] Falha ao criar Textura STAGING NV12! HR: 0x" << std::hex << hrTex << std::dec << std::endl;

                // A Textura Default reside apenas na GPU e recebe a cópia da Staging
                D3D11_TEXTURE2D_DESC defDesc = stagingDesc;
                defDesc.Usage = D3D11_USAGE_DEFAULT; 
                defDesc.CPUAccessFlags = 0;
                defDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER;
                
                hrTex = g_pDevice->CreateTexture2D(&defDesc, nullptr, &g_pDefaultTex);
                if (FAILED(hrTex)) std::cout << "[ADMIN ERRO] Falha ao criar Textura DEFAULT NV12! HR: 0x" << std::hex << hrTex << std::dec << std::endl;

                ID3D11Texture2D* pBackBuffer = nullptr;
                g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer);
                D3D11_TEXTURE2D_DESC bbDesc; pBackBuffer->GetDesc(&bbDesc);

                D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc = {};
                vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                vpDesc.InputFrameRate = { 60, 1 }; vpDesc.InputWidth = g_videoWidth; vpDesc.InputHeight = g_videoHeight;
                vpDesc.OutputFrameRate = { 60, 1 }; vpDesc.OutputWidth = bbDesc.Width; vpDesc.OutputHeight = bbDesc.Height;
                vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

                g_pVideoDevice->CreateVideoProcessorEnumerator(&vpDesc, &g_pVideoEnum);
                g_pVideoDevice->CreateVideoProcessor(g_pVideoEnum, 0, &g_pVideoProcessor);

                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inDesc = {};
                inDesc.FourCC = 0; inDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                inDesc.Texture2D.MipSlice = 0; inDesc.Texture2D.ArraySlice = 0;
                
                HRESULT hrView = g_pVideoDevice->CreateVideoProcessorInputView(g_pDefaultTex, g_pVideoEnum, &inDesc, &g_pInputView);
                if (FAILED(hrView)) std::cout << "[ADMIN ERRO] Falha ao criar InputView! HR: 0x" << std::hex << hrView << std::dec << std::endl;
                
                pBackBuffer->Release();
                std::cout << "[ADMIN] Pipeline DirectX 11 reconstruida e blindada com Staging/Default!" << std::endl;
            }

            if (!g_pInputView || !g_pStagingTex || !g_pDefaultTex) {
                continue;
            }

            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(g_pContext->Map(g_pStagingTex, 0, D3D11_MAP_WRITE, 0, &mapped))) {
                uint8_t* dest[4] = { (uint8_t*)mapped.pData, (uint8_t*)mapped.pData + (g_videoHeight * mapped.RowPitch), nullptr, nullptr };
                int dest_linesize[4] = { (int)mapped.RowPitch, (int)mapped.RowPitch, 0, 0 };
                sws_scale(g_pSwsCtx, g_pFrame->data, g_pFrame->linesize, 0, g_pFrame->height, dest, dest_linesize);
                g_pContext->Unmap(g_pStagingTex, 0);
            }
            
            g_pContext->CopyResource(g_pDefaultTex, g_pStagingTex);

            ID3D11Texture2D* pBackBuffer = nullptr;
            if (SUCCEEDED(g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
                D3D11_TEXTURE2D_DESC bbDesc; pBackBuffer->GetDesc(&bbDesc);

                int winW = bbDesc.Width; int winH = bbDesc.Height;
                if(g_videoHeight == 0) g_videoHeight = 1;
                if(winH == 0) winH = 1;

                float srcAspect = (float)g_videoWidth / (float)g_videoHeight;
                float winAspect = (float)winW / (float)winH;
                int destW = winW, destH = winH;
                int destX = 0, destY = 0;
                
                if (srcAspect > winAspect) {
                    destH = (int)(winW / srcAspect); destY = (winH - destH) / 2;
                } else {
                    destW = (int)(winH * srcAspect); destX = (winW - destW) / 2;
                }
                RECT targetRect = { destX, destY, destX + destW, destY + destH };

                g_pVideoContext->VideoProcessorSetStreamDestRect(g_pVideoProcessor, 0, TRUE, &targetRect);

                ID3D11RenderTargetView* pRTV = nullptr;
                if (SUCCEEDED(g_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRTV))) {
                    float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; // Fundo preto letterbox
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
                    if (FAILED(hrBlt)) std::cout << "[ADMIN ERRO] VideoProcessorBlt falhou! HR: 0x" << std::hex << hrBlt << std::dec << std::endl;
                    
                    pOutputView->Release();
                }

                pBackBuffer->Release();
                g_pSwapChain->Present(0, 0); 
            }
        }
    }
}

int main() {
    std::cout << ">>> REMOTE NOOB ADMIN (WEBRTC + DIRECTX + FFMPEG + TELEMETRIA) <<<" << std::endl;
    std::cout << "Digite o PIN do PC Host: ";
    std::cin >> target_pc_id;

    ix::initNetSystem();
    webSocket.setUrl("ws://192.168.20.110:9314");
    
    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            json req = { {"type", "connect"}, {"target_id", target_pc_id} };
            webSocket.send(req.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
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
                }
                else if (tipo == "error") {
                    std::cout << "\n[ADMIN ERRO] Falha na conexao: " << resposta.value("msg", "Host Indisponivel") << std::endl;
                    MessageBoxA(NULL, "O PIN informado esta incorreto ou o Host esta offline.", "Remote Noob - Erro", MB_ICONERROR | MB_OK);
                    PostQuitMessage(0);
                }
                else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                    webrtc_pipeline::ProcessSignalingMessage(msg->str);
                }
            } catch (...) {}
        }
    });

    webSocket.start();

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WindowProc; wc.hInstance = GetModuleHandle(NULL); wc.lpszClassName = L"RemoteNoobAdminClass";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);

    g_hWnd = CreateWindowExW(0, L"RemoteNoobAdminClass", L"Remote Noob Admin - True 1080p FFmpeg/DX11", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720, NULL, NULL, GetModuleHandle(NULL), NULL);
    
    if (g_hWnd && InicializarHardware(g_hWnd)) {
        ShowWindow(g_hWnd, SW_SHOW);
        
        MSG msg = {};
        while (true) {
            if (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) break;
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            } else {
                Sleep(1); 
            }
        }
    }

    if (g_pInputView) g_pInputView->Release();
    if (g_pVideoProcessor) g_pVideoProcessor->Release();
    if (g_pVideoEnum) g_pVideoEnum->Release();
    if (g_pVideoContext) g_pVideoContext->Release();
    if (g_pStagingTex) g_pStagingTex->Release();
    if (g_pDefaultTex) g_pDefaultTex->Release();
    if (g_pVideoDevice) g_pVideoDevice->Release();
    
    if (g_pCodecCtx) avcodec_free_context(&g_pCodecCtx);
    if (g_pFrame) av_frame_free(&g_pFrame);
    if (g_pPacket) av_packet_free(&g_pPacket);
    if (g_pSwsCtx) sws_freeContext(g_pSwsCtx);

    webrtc_pipeline::Shutdown();
    return 0;
}