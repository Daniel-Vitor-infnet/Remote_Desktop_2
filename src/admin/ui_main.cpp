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

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h> 
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>

#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>
#include "../core/network/webrtc_pipeline.hpp"

using json = nlohmann::json;

static const GUID LOCAL_MR_BUFFER_SERVICE = { 0xa5c6c53f, 0xc202, 0x4aa5, { 0x96, 0x92, 0xa7, 0x51, 0x00, 0x18, 0xa5, 0xe5 } };

HWND g_hWnd = nullptr;
ID3D11Device* g_pDevice = nullptr;
ID3D11DeviceContext* g_pContext = nullptr;
IDXGISwapChain1* g_pSwapChain = nullptr;
IMFTransform* g_pDecoder = nullptr;

ID3D11VideoDevice* g_pVideoDevice = nullptr;
ID3D11VideoContext* g_pVideoContext = nullptr;
ID3D11VideoProcessorEnumerator* g_pVideoEnum = nullptr;
ID3D11VideoProcessor* g_pVideoProcessor = nullptr;
ID3D11VideoProcessorOutputView* g_pOutputView = nullptr;

UINT g_videoWidth = 1920;
UINT g_videoHeight = 1080;

ix::WebSocket webSocket;
std::string target_pc_id;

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
    
    MFStartup(MF_VERSION);
    CoCreateInstance(CLSID_CMSH264DecoderMFT, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_pDecoder));

    // CORREÇÃO: Habilitar processamento de Hardware D3D11 no Decodificador
    IMFAttributes* pDecAttributes = nullptr;
    if (SUCCEEDED(g_pDecoder->GetAttributes(&pDecAttributes))) {
        pDecAttributes->SetUINT32(MF_SA_D3D11_AWARE, TRUE);
        pDecAttributes->Release();
    }

    IMFMediaType* pInputType = nullptr;
    MFCreateMediaType(&pInputType);
    pInputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pInputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    g_pDecoder->SetInputType(0, pInputType, 0);
    pInputType->Release();

    UINT resetToken = 0;
    IMFDXGIDeviceManager* pDxgiManager = nullptr;
    MFCreateDXGIDeviceManager(&resetToken, &pDxgiManager);
    pDxgiManager->ResetDevice(g_pDevice, resetToken);
    g_pDecoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)pDxgiManager);

    pDxgiFactory->Release(); pDxgiAdapter->Release(); pDxgiDevice->Release(); pDxgiManager->Release();
    return true;
}

void OnVideoPacket(const uint8_t* data, size_t size) {
    if (!g_pDecoder || !g_pSwapChain || !g_pContext) return;

    static unsigned long long receivedPacketCount = 0;
    receivedPacketCount++;
    std::cout << "[ADMIN] Pacote recebido #" << receivedPacketCount << " | Tamanho: " << size << " bytes." << std::endl;

    IMFSample* pSample = NULL; MFCreateSample(&pSample);
    IMFMediaBuffer* pBuffer = NULL; MFCreateMemoryBuffer(size, &pBuffer);
    
    BYTE* pData = NULL;
    pBuffer->Lock(&pData, NULL, NULL);
    memcpy(pData, data, size);
    pBuffer->Unlock();
    pBuffer->SetCurrentLength(size);
    pSample->AddBuffer(pBuffer);

    HRESULT hrIn = g_pDecoder->ProcessInput(0, pSample, 0);
    if (FAILED(hrIn)) {
        std::cout << "[ADMIN] Erro no ProcessInput: 0x" << std::hex << hrIn << std::dec << std::endl;
    } else {
        std::cout << "[ADMIN] ProcessInput com S_OK." << std::endl;
    }

    pBuffer->Release(); pSample->Release();

    // LOOP CONTÍNUO: Extrair quadros até esvaziar o buffer (Crucial para Stream Change)
    while (true) {
        MFT_OUTPUT_DATA_BUFFER outputData = { 0 };
        DWORD status = 0;
        HRESULT hrOut = g_pDecoder->ProcessOutput(0, 1, &outputData, &status);
        
        if (hrOut == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break; 
        }
        else if (hrOut == MF_E_TRANSFORM_STREAM_CHANGE) {
            std::cout << "[ADMIN] ProcessOutput: MF_E_TRANSFORM_STREAM_CHANGE (0xc00d6d60) detectado. Reconfigurando saida..." << std::endl;
            IMFMediaType* pNewOutType = NULL;
            if (SUCCEEDED(g_pDecoder->GetOutputAvailableType(0, 0, &pNewOutType))) {
                g_pDecoder->SetOutputType(0, pNewOutType, 0);
                
                MFGetAttributeSize(pNewOutType, MF_MT_FRAME_SIZE, &g_videoWidth, &g_videoHeight);

                if (g_pOutputView) { g_pOutputView->Release(); g_pOutputView = nullptr; }
                if (g_pVideoProcessor) { g_pVideoProcessor->Release(); g_pVideoProcessor = nullptr; }
                if (g_pVideoEnum) { g_pVideoEnum->Release(); g_pVideoEnum = nullptr; }

                ID3D11Texture2D* pBackBuffer = nullptr;
                g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer);
                D3D11_TEXTURE2D_DESC bbDesc;
                pBackBuffer->GetDesc(&bbDesc);

                D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc = {};
                vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
                vpDesc.InputFrameRate = { 60, 1 };
                vpDesc.InputWidth = g_videoWidth;
                vpDesc.InputHeight = g_videoHeight;
                vpDesc.OutputFrameRate = { 60, 1 };
                vpDesc.OutputWidth = bbDesc.Width;
                vpDesc.OutputHeight = bbDesc.Height;
                vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

                g_pVideoDevice->CreateVideoProcessorEnumerator(&vpDesc, &g_pVideoEnum);
                g_pVideoDevice->CreateVideoProcessor(g_pVideoEnum, 0, &g_pVideoProcessor);

                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outDesc = {};
                outDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                outDesc.Texture2D.MipSlice = 0;
                g_pVideoDevice->CreateVideoProcessorOutputView(pBackBuffer, g_pVideoEnum, &outDesc, &g_pOutputView);

                pBackBuffer->Release();
                pNewOutType->Release();
                std::cout << "[ADMIN] Resolucao H264 mapeada com S_OK (" << g_videoWidth << "x" << g_videoHeight << "). Motor de conversao ativo." << std::endl;
            }
            continue; // Requisito Obrigatório: Chamar ProcessOutput novamente!
        }
        else if (hrOut == S_OK && outputData.pSample) {
            std::cout << "[ADMIN] ProcessOutput com S_OK." << std::endl;

            IMFMediaBuffer* pOutBuffer = NULL;
            outputData.pSample->GetBufferByIndex(0, &pOutBuffer);
            
            ID3D11Texture2D* pDecodedTexture = nullptr;
            if (pOutBuffer) {
                IMFGetService* pGetService = nullptr;
                if (SUCCEEDED(pOutBuffer->QueryInterface(__uuidof(IMFGetService), (void**)&pGetService))) {
                    pGetService->GetService(LOCAL_MR_BUFFER_SERVICE, __uuidof(ID3D11Texture2D), (void**)&pDecodedTexture);
                    pGetService->Release();
                }
            }

            // CORREÇÃO: Conversão de Cor e Cálculos de Letterboxing (Proporção 1:1 Sem distorção)
            if (pDecodedTexture && g_pVideoProcessor && g_pOutputView) {
                
                ID3D11Texture2D* pBackBuffer = nullptr;
                g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer);
                D3D11_TEXTURE2D_DESC bbDesc; pBackBuffer->GetDesc(&bbDesc);
                
                int winW = bbDesc.Width;
                int winH = bbDesc.Height;
                if(g_videoHeight == 0) g_videoHeight = 1;
                if(winH == 0) winH = 1;

                float srcAspect = (float)g_videoWidth / (float)g_videoHeight;
                float winAspect = (float)winW / (float)winH;
                int destW = winW, destH = winH;
                int destX = 0, destY = 0;
                
                if (srcAspect > winAspect) {
                    destH = (int)(winW / srcAspect);
                    destY = (winH - destH) / 2;
                } else {
                    destW = (int)(winH * srcAspect);
                    destX = (winW - destW) / 2;
                }
                RECT targetRect = { destX, destY, destX + destW, destY + destH };

                g_pVideoContext->VideoProcessorSetStreamDestRect(g_pVideoProcessor, 0, TRUE, &targetRect);

                // Garante que o fundo da tela (bordas do letterbox) fique 100% Preto
                ID3D11RenderTargetView* pRTV = nullptr;
                if (SUCCEEDED(g_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRTV))) {
                    float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                    g_pContext->ClearRenderTargetView(pRTV, clearColor);
                    pRTV->Release();
                }
                pBackBuffer->Release();

                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inDesc = {};
                inDesc.FourCC = 0;
                inDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                inDesc.Texture2D.MipSlice = 0;
                inDesc.Texture2D.ArraySlice = 0;

                ID3D11VideoProcessorInputView* pInputView = nullptr;
                if (SUCCEEDED(g_pVideoDevice->CreateVideoProcessorInputView(pDecodedTexture, g_pVideoEnum, &inDesc, &pInputView))) {
                    D3D11_VIDEO_PROCESSOR_STREAM streamData = {};
                    streamData.Enable = TRUE;
                    streamData.pInputSurface = pInputView;

                    HRESULT hrBlt = g_pVideoContext->VideoProcessorBlt(g_pVideoProcessor, g_pOutputView, 0, 1, &streamData);
                    if (FAILED(hrBlt)) {
                        std::cout << "[ADMIN] Erro no VideoProcessorBlt: 0x" << std::hex << hrBlt << std::dec << std::endl;
                    } else {
                        std::cout << "[ADMIN] VideoProcessorBlt NV12 -> BGRA com S_OK." << std::endl;
                    }
                    pInputView->Release();
                }
                pDecodedTexture->Release();
            }

            if (pOutBuffer) pOutBuffer->Release();
            outputData.pSample->Release();
            
            HRESULT hrPresent = g_pSwapChain->Present(0, 0); 
            if (FAILED(hrPresent)) {
                std::cout << "[ADMIN] Erro no Present: 0x" << std::hex << hrPresent << std::dec << std::endl;
            } else {
                std::cout << "[ADMIN] Present(0, 0) V-Sync executado com S_OK." << std::endl;
            }
            
            if (outputData.pEvents) outputData.pEvents->Release();
        }
        else {
            std::cout << "[ADMIN] Erro no ProcessOutput: 0x" << std::hex << hrOut << std::dec << std::endl;
            if (outputData.pSample) outputData.pSample->Release();
            if (outputData.pEvents) outputData.pEvents->Release();
            break;
        }
    }
}

int main() {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    std::system("chcp 65001 > nul");
    std::cout << ">>> REMOTE NOOB ADMIN (WEBRTC + DIRECTX + TELEMETRIA) <<<" << std::endl;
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
                    std::cout << "\n[ADMIN] Falha na conexao: " << resposta.value("msg", "Host Indisponivel") << std::endl;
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

    g_hWnd = CreateWindowExW(0, L"RemoteNoobAdminClass", L"Remote Noob Admin - True 1080p DX11", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720, NULL, NULL, GetModuleHandle(NULL), NULL);
    
    if (g_hWnd && InicializarHardware(g_hWnd)) {
        ShowWindow(g_hWnd, SW_SHOW);
        
        MSG msg = {};
        // CORREÇÃO: O Loop ativo mantem o processo consumindo frames recebidos pela thread secundaria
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

    if (g_pOutputView) g_pOutputView->Release();
    if (g_pVideoProcessor) g_pVideoProcessor->Release();
    if (g_pVideoEnum) g_pVideoEnum->Release();
    if (g_pVideoContext) g_pVideoContext->Release();
    if (g_pVideoDevice) g_pVideoDevice->Release();

    webrtc_pipeline::Shutdown();
    MFShutdown();
    return 0;
}