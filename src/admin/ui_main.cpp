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
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &g_pDevice, &featureLevel, &g_pContext);
    if (FAILED(hr)) return false;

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

    UINT resetToken = 0;
    IMFDXGIDeviceManager* pDxgiManager = nullptr;
    MFCreateDXGIDeviceManager(&resetToken, &pDxgiManager);
    pDxgiManager->ResetDevice(g_pDevice, resetToken);
    g_pDecoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)pDxgiManager);

    pDxgiFactory->Release(); pDxgiAdapter->Release(); pDxgiDevice->Release(); pDxgiManager->Release();
    return true;
}

void OnVideoPacket(const uint8_t* data, size_t size) {
    if (!g_pDecoder || !g_pContext) return; // Segurança contra crashes em encerramentos

    IMFSample* pSample = NULL; MFCreateSample(&pSample);
    IMFMediaBuffer* pBuffer = NULL; MFCreateMemoryBuffer(size, &pBuffer);
    
    BYTE* pData = NULL;
    pBuffer->Lock(&pData, NULL, NULL);
    memcpy(pData, data, size);
    pBuffer->Unlock();
    pBuffer->SetCurrentLength(size);
    pSample->AddBuffer(pBuffer);

    g_pDecoder->ProcessInput(0, pSample, 0);
    pBuffer->Release(); pSample->Release();

    MFT_OUTPUT_DATA_BUFFER outputData = { 0 };
    DWORD status = 0;
    HRESULT hr = g_pDecoder->ProcessOutput(0, 1, &outputData, &status);
    
    if (hr == S_OK && outputData.pSample) {
        ID3D11Texture2D* pBackBuffer = nullptr;
        g_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer);
        
        IMFMediaBuffer* pOutBuffer = NULL;
        outputData.pSample->GetBufferByIndex(0, &pOutBuffer);
        
        ID3D11Texture2D* pDecodedTexture = nullptr;

        IMFGetService* pGetService = nullptr;
        if (SUCCEEDED(pOutBuffer->QueryInterface(__uuidof(IMFGetService), (void**)&pGetService))) {
            pGetService->GetService(LOCAL_MR_BUFFER_SERVICE, __uuidof(ID3D11Texture2D), (void**)&pDecodedTexture);
            pGetService->Release();
        }

        // SEGURANÇA CRITÍCA ADICIONADA AQUI: Impede o Access Violation (0xC0000005)
        if (pDecodedTexture && pBackBuffer && g_pContext) {
            g_pContext->CopyResource(pBackBuffer, pDecodedTexture);
            pDecodedTexture->Release();
        } else {
            if (pDecodedTexture) pDecodedTexture->Release();
        }

        if (pOutBuffer) pOutBuffer->Release();
        outputData.pSample->Release();
        if (pBackBuffer) pBackBuffer->Release();
        
        g_pSwapChain->Present(0, 0);
    }
}

int main() {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    std::cout << ">>> REMOTE NOOB ADMIN (WEBRTC + DIRECTX) <<<" << std::endl;
    std::cout << "Digite o ID do PC Host: ";
    std::cin >> target_pc_id;

    ix::initNetSystem();
    webrtc_pipeline::Initialize(webrtc_pipeline::Role::ADMIN, "stun:stun.l.google.com:19302");
    
    webrtc_pipeline::SetOnSignalingMessage([](const std::string& msg) {
        if (webSocket.getReadyState() == ix::ReadyState::Open) webSocket.send(msg);
    });
    webrtc_pipeline::SetOnVideoPacketReceived(OnVideoPacket);
    
    webSocket.setUrl("ws://127.0.0.1:9314");
    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::cout << "[ADMIN DEBUG] Conectado ao Servidor WebSocket." << std::endl;
            json req = { {"type", "connect"}, {"target_id", target_pc_id} };
            webSocket.send(req.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");
                
                // SEGURANÇA: Intercepta hosts offline/pins incorretos
                if (tipo == "error") {
                    std::string erroMsg = resposta.value("msg", "Falha de Conexão com o Host.");
                    std::cout << "[ERRO] " << erroMsg << std::endl;
                    MessageBoxA(NULL, erroMsg.c_str(), "Remote Noob - Erro", MB_ICONERROR | MB_OK);
                    exit(1); // Encerra tudo de forma segura imediatamente!
                }
                else if (tipo == "connect_success") {
                    std::cout << "[ADMIN DEBUG] Permissao concedida. Iniciando Tunel UDP!" << std::endl;
                    webrtc_pipeline::StartConnection();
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
        while (GetMessage(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessage(&msg); }
    }

    webrtc_pipeline::Shutdown();
    MFShutdown();
    return 0;
}