#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <strmif.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")

#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>
#include "network/webrtc_pipeline.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string ip_servidor = "";
int porta_servidor = 0;
ix::WebSocket webSocket;
bool cliente_conectado = false;
bool webrtc_conectado = false;

static const GUID CLSID_H264Encoder = { 0x6ca50344, 0x051a, 0x4ded, { 0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35 } };

std::string ObterIdFixoDoWindows() {
    HKEY hKey; char buffer[256]; DWORD bufferSize = sizeof(buffer);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Cryptography", 0, KEY_READ | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExA(hKey, "MachineGuid", NULL, NULL, (LPBYTE)buffer, &bufferSize) == ERROR_SUCCESS) {
            RegCloseKey(hKey); size_t hash = std::hash<std::string>{}(std::string(buffer)); return std::to_string(100000000 + (hash % 900000000));
        } RegCloseKey(hKey);
    } return "123456789";
}

void ProcessoDeVideo() {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    int width = (GetSystemMetrics(SM_CXSCREEN) / 2) * 2;
    int height = (GetSystemMetrics(SM_CYSCREEN) / 2) * 2;

    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    D3D_FEATURE_LEVEL featureLevel;
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, creationFlags, nullptr, 0, D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
    if (FAILED(hr)) return;

    IDXGIDevice* pDxgiDevice = nullptr; pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    IDXGIAdapter* pDxgiAdapter = nullptr; pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);
    IDXGIFactory2* pDxgiFactory = nullptr; pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pDxgiFactory);
    IDXGIOutput* pDxgiOutput = nullptr; pDxgiAdapter->EnumOutputs(0, &pDxgiOutput);
    IDXGIOutput1* pDxgiOutput1 = nullptr; pDxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&pDxgiOutput1);

    IDXGIOutputDuplication* pDeskDupl = nullptr;
    hr = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
    if (FAILED(hr)) return;

    D3D11_TEXTURE2D_DESC cacheDesc = {};
    cacheDesc.Width = width; cacheDesc.Height = height; cacheDesc.MipLevels = 1; cacheDesc.ArraySize = 1;
    cacheDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; cacheDesc.SampleDesc.Count = 1;
    cacheDesc.Usage = D3D11_USAGE_DEFAULT; cacheDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* pCacheTextureBGRA = nullptr;
    pDevice->CreateTexture2D(&cacheDesc, nullptr, &pCacheTextureBGRA);

    D3D11_TEXTURE2D_DESC nv12Desc = {};
    nv12Desc.Width = width; nv12Desc.Height = height; nv12Desc.MipLevels = 1; nv12Desc.ArraySize = 1;
    nv12Desc.Format = DXGI_FORMAT_NV12; nv12Desc.SampleDesc.Count = 1;
    nv12Desc.Usage = D3D11_USAGE_DEFAULT; nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    ID3D11Texture2D* pTextureNV12 = nullptr;
    pDevice->CreateTexture2D(&nv12Desc, nullptr, &pTextureNV12);

    ID3D11VideoDevice* pVideoDevice = nullptr; pDevice->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&pVideoDevice);
    ID3D11VideoContext* pVideoContext = nullptr; pContext->QueryInterface(__uuidof(ID3D11VideoContext), (void**)&pVideoContext);

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc = {};
    vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vpDesc.InputFrameRate = { 60, 1 }; vpDesc.InputWidth = width; vpDesc.InputHeight = height;
    vpDesc.OutputFrameRate = { 60, 1 }; vpDesc.OutputWidth = width; vpDesc.OutputHeight = height;
    vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    ID3D11VideoProcessorEnumerator* pVideoEnum = nullptr; pVideoDevice->CreateVideoProcessorEnumerator(&vpDesc, &pVideoEnum);
    ID3D11VideoProcessor* pVideoProcessor = nullptr; pVideoDevice->CreateVideoProcessor(pVideoEnum, 0, &pVideoProcessor);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc = {};
    inViewDesc.FourCC = 0; inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D; inViewDesc.Texture2D.MipSlice = 0; inViewDesc.Texture2D.ArraySlice = 0;
    ID3D11VideoProcessorInputView* pInputView = nullptr;
    pVideoDevice->CreateVideoProcessorInputView(pCacheTextureBGRA, pVideoEnum, &inViewDesc, &pInputView);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc = {};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D; outViewDesc.Texture2D.MipSlice = 0;
    ID3D11VideoProcessorOutputView* pOutputView = nullptr;
    pVideoDevice->CreateVideoProcessorOutputView(pTextureNV12, pVideoEnum, &outViewDesc, &pOutputView);

    UINT resetToken = 0;
    IMFDXGIDeviceManager* pDxgiManager = nullptr;
    MFCreateDXGIDeviceManager(&resetToken, &pDxgiManager);
    pDxgiManager->ResetDevice(pDevice, resetToken);

    IMFTransform* pEncoder = nullptr;
    CoCreateInstance(CLSID_H264Encoder, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pEncoder));
    pEncoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)pDxgiManager);

    ICodecAPI* pCodecAPI = NULL;
    if (SUCCEEDED(pEncoder->QueryInterface(IID_PPV_ARGS(&pCodecAPI)))) {
        VARIANT var; VariantInit(&var);
        var.vt = VT_BOOL; var.boolVal = VARIANT_TRUE; pCodecAPI->SetValue(&CODECAPI_AVEncCommonLowLatency, &var);
        var.vt = VT_UI4; var.ulVal = 0; pCodecAPI->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &var);
        var.vt = VT_UI4; var.ulVal = eAVEncCommonRateControlMode_CBR; pCodecAPI->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);
        var.vt = VT_UI4; var.ulVal = 20000000; pCodecAPI->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &var); // 20 Mbps CBR
        pCodecAPI->Release();
    }

    IMFMediaType* pOutType = NULL; MFCreateMediaType(&pOutType);
    pOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); pOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    pOutType->SetUINT32(MF_MT_AVG_BITRATE, 20000000);
    MFSetAttributeSize(pOutType, MF_MT_FRAME_SIZE, width, height); MFSetAttributeRatio(pOutType, MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(pOutType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1); pOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    pEncoder->SetOutputType(0, pOutType, 0); pOutType->Release();

    IMFMediaType* pInType = NULL; MFCreateMediaType(&pInType);
    pInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); pInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(pInType, MF_MT_FRAME_SIZE, width, height); MFSetAttributeRatio(pInType, MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(pInType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1); pInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    pEncoder->SetInputType(0, pInType, 0); pInType->Release();

    pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    IMFMediaType* pCurrentOutType = NULL;
    if (SUCCEEDED(pEncoder->GetOutputCurrentType(0, &pCurrentOutType))) {
        UINT32 blobSize = 0; BYTE* pBlob = NULL;
        if (SUCCEEDED(pCurrentOutType->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &pBlob, &blobSize))) {
            webrtc_pipeline::SendVideoPacket(pBlob, blobSize); // Manda o cabeçalho
            CoTaskMemFree(pBlob);
        }
        pCurrentOutType->Release();
    }

    MFT_OUTPUT_STREAM_INFO outInfo = { 0 };
    pEncoder->GetOutputStreamInfo(0, &outInfo);

    LONGLONG hnsSampleTime = 0;
    int frameCounter = 0;

    std::cout << "[HOST] Captura DXGI iniciada. Aguardando canal UDP..." << std::endl;

    while (cliente_conectado) {
        if (!webrtc_conectado) { Sleep(50); continue; }

        if (frameCounter % 60 == 0) {
            ICodecAPI* pForceAPI = NULL;
            if (SUCCEEDED(pEncoder->QueryInterface(IID_PPV_ARGS(&pForceAPI)))) {
                VARIANT var; VariantInit(&var); var.vt = VT_UI4; var.ulVal = 1;
                pForceAPI->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
                pForceAPI->Release();
            }
        }
        frameCounter++;

        IDXGIResource* pDesktopResource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO FrameInfo;
        HRESULT hrCapture = pDeskDupl->AcquireNextFrame(16, &FrameInfo, &pDesktopResource);

        if (SUCCEEDED(hrCapture)) {
            ID3D11Texture2D* pAcquired = nullptr;
            pDesktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&pAcquired);
            pContext->CopyResource(pCacheTextureBGRA, pAcquired);
            pAcquired->Release(); pDesktopResource->Release(); pDeskDupl->ReleaseFrame();
        } else if (hrCapture != DXGI_ERROR_WAIT_TIMEOUT) {
            break;
        }

        D3D11_VIDEO_PROCESSOR_STREAM streamData = {};
        streamData.Enable = TRUE; streamData.pInputSurface = pInputView;
        pVideoContext->VideoProcessorBlt(pVideoProcessor, pOutputView, 0, 1, &streamData);

        IMFSample* pSample = NULL; MFCreateVideoSampleFromSurface(nullptr, &pSample);
        IMFMediaBuffer* pDxgiBuffer = nullptr;
        MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), pTextureNV12, 0, FALSE, &pDxgiBuffer);
        pSample->AddBuffer(pDxgiBuffer);
        pSample->SetSampleTime(hnsSampleTime); pSample->SetSampleDuration(166666); hnsSampleTime += 166666;

        pEncoder->ProcessInput(0, pSample, 0);
        pDxgiBuffer->Release(); pSample->Release();

        while (true) {
            MFT_OUTPUT_DATA_BUFFER outputData = { 0 };
            IMFSample* pOutSample = NULL; IMFMediaBuffer* pOutBuffer = NULL;

            if (!(outInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                MFCreateSample(&pOutSample);
                DWORD bufferSize = outInfo.cbSize > 0 ? outInfo.cbSize : (width * height);
                MFCreateMemoryBuffer(bufferSize, &pOutBuffer);
                pOutSample->AddBuffer(pOutBuffer); outputData.pSample = pOutSample;
            }

            DWORD status = 0;
            HRESULT hrOut = pEncoder->ProcessOutput(0, 1, &outputData, &status);

            if (hrOut == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (pOutBuffer) pOutBuffer->Release(); if (pOutSample) pOutSample->Release(); break;
            }
            else if (hrOut == MF_E_TRANSFORM_STREAM_CHANGE) {
                IMFMediaType* pNewOutType = NULL;
                if (SUCCEEDED(pEncoder->GetOutputAvailableType(0, 0, &pNewOutType))) { pEncoder->SetOutputType(0, pNewOutType, 0); pNewOutType->Release(); }
                if (pOutBuffer) pOutBuffer->Release(); if (pOutSample) pOutSample->Release(); continue;
            }
            else if (hrOut == S_OK) {
                IMFMediaBuffer* pResBuffer = NULL;
                outputData.pSample->ConvertToContiguousBuffer(&pResBuffer);
                BYTE* pResData = NULL; DWORD resLen = 0;
                pResBuffer->Lock(&pResData, NULL, &resLen);

                webrtc_pipeline::SendVideoPacket(pResData, resLen);

                pResBuffer->Unlock(); pResBuffer->Release();
                if (pOutBuffer) pOutBuffer->Release(); if (pOutSample) pOutSample->Release();
            }
            else {
                if (pOutBuffer) pOutBuffer->Release(); if (pOutSample) pOutSample->Release(); break;
            }
        }
    }

    pEncoder->Release(); MFShutdown(); CoUninitialize();
}

void LerConfiguracoes(const fs::path& exeDir) {
    fs::path configPath = exeDir / L"config.json"; std::ifstream arquivo(configPath);
    if (arquivo.is_open()) {
        try { json dados = json::parse(arquivo); ip_servidor = dados["remote_noob_config"]["network"]["signaling_server_ip"]; porta_servidor = dados["remote_noob_config"]["network"]["signaling_server_port"]; }
        catch (...) {}
    }
}

void ExecutarComandoMouse(const std::string& jsonData) {
    try {
        json cmd = json::parse(jsonData);
        std::string acao = cmd.value("action", "");
        if (acao == "mouse_move") {
            int x = static_cast<int>(cmd.value("x_rel", 0.0f) * GetSystemMetrics(SM_CXSCREEN));
            int y = static_cast<int>(cmd.value("y_rel", 0.0f) * GetSystemMetrics(SM_CYSCREEN));
            SetCursorPos(x, y);
        }
        else if (acao == "mouse_down") {
            INPUT input = {0}; input.type = INPUT_MOUSE;
            input.mi.dwFlags = (cmd.value("button", "left") == "left") ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_RIGHTDOWN;
            SendInput(1, &input, sizeof(INPUT));
        }
        else if (acao == "mouse_up") {
            INPUT input = {0}; input.type = INPUT_MOUSE;
            input.mi.dwFlags = (cmd.value("button", "left") == "left") ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_RIGHTUP;
            SendInput(1, &input, sizeof(INPUT));
        }
    } catch(...) {}
}

int main() {
    SetProcessDPIAware();
    std::cout << ">>> REMOTE NOOB HOST (WEBRTC UDP + HW ENCODE) <<<" << std::endl;
    timeBeginPeriod(1);

    WCHAR buffer[MAX_PATH]; GetModuleFileNameW(NULL, buffer, MAX_PATH); fs::path dir = fs::path(buffer).parent_path();
    LerConfiguracoes(dir);
    
    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");
    
    webrtc_pipeline::SetOnSignalingMessage([](const std::string& msg) {
        if (webSocket.getReadyState() == ix::ReadyState::Open) webSocket.send(msg);
    });
    webrtc_pipeline::SetOnDataReceived([](const std::string& msg) {
        ExecutarComandoMouse(msg);
    });
    webrtc_pipeline::SetOnConnected([]() {
        webrtc_conectado = true;
    });

    ix::initNetSystem();
    std::string url = "ws://" + ip_servidor + ":" + std::to_string(porta_servidor);
    webSocket.setUrl(url);
    
    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            json reg = { {"type", "register_host"}, {"hardware_id", ObterIdFixoDoWindows()} };
            webSocket.send(reg.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");
                
                if (tipo == "connected_by_viewer") {
                    cliente_conectado = true;
                    std::thread(ProcessoDeVideo).detach();
                }
                else if (tipo == "peer_disconnected") {
                    cliente_conectado = false;
                    webrtc_conectado = false;
                }
                else if (tipo == "offer" || tipo == "answer" || tipo == "candidate") {
                    webrtc_pipeline::ProcessSignalingMessage(msg->str);
                }
            }
            catch (...) {}
        }
    });

    webSocket.start();
    while (true) Sleep(1000);

    timeEndPeriod(1);
    return 0;
}