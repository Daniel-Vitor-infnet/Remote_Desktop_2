#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>

#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>
#include "../core/network/webrtc_pipeline.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string ip_servidor = "127.0.0.1";
int porta_servidor = 9314;
ix::WebSocket webSocket;
bool webrtc_conectado = false;
bool encoder_iniciado = false;

static const GUID CLSID_H264Encoder = { 0x6ca50344, 0x051a, 0x4ded, { 0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35 } };

std::string ObterIdFixoDoWindows() {
    HKEY hKey;
    char buffer[256];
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

void ProcessoDeVideo() {
    std::cout << "[REMOTE] Thread de Video Aguardando Conexao P2P..." << std::endl;
    
    while (!webrtc_conectado) {
        Sleep(100);
    }
    Sleep(1000); 
    
    std::cout << "[REMOTE] P2P Pronto! Inicializando Motor Grafico e VRAM..." << std::endl;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    // Alinhamento Exato a Macroblocos (Múltiplos de 16)
    int raw_width = GetSystemMetrics(SM_CXSCREEN);
    int raw_height = GetSystemMetrics(SM_CYSCREEN);
    int width = (raw_width / 16) * 16;
    int height = (raw_height / 16) * 16;
    
    std::cout << "[REMOTE] Resolucao travada e alinhada para GPU: " << width << "x" << height << std::endl;

    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    D3D_FEATURE_LEVEL featureLevel;
    
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, creationFlags, nullptr, 0, D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
    if (FAILED(hr)) { std::cout << "[REMOTE] Falha ao criar dispositivo D3D11." << std::endl; return; }

    IDXGIDevice* pDxgiDevice = nullptr; pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    IDXGIAdapter* pDxgiAdapter = nullptr; pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);
    IDXGIFactory2* pDxgiFactory = nullptr; pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pDxgiFactory);
    
    IDXGIOutput* pDxgiOutput = nullptr; 
    hr = pDxgiAdapter->EnumOutputs(0, &pDxgiOutput);
    if (FAILED(hr)) { std::cout << "[REMOTE] Falha EnumOutputs. Nenhum monitor na placa." << std::endl; return; }
    
    IDXGIOutput1* pDxgiOutput1 = nullptr; pDxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&pDxgiOutput1);

    IDXGIOutputDuplication* pDeskDupl = nullptr;
    hr = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
    if (FAILED(hr)) { std::cout << "[REMOTE] Falha DuplicateOutput (Protegido por UAC ou Sem Sinal)." << std::endl; return; }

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
    inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ID3D11VideoProcessorInputView* pInputView = nullptr;
    pVideoDevice->CreateVideoProcessorInputView(pCacheTextureBGRA, pVideoEnum, &inViewDesc, &pInputView);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc = {};
    outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ID3D11VideoProcessorOutputView* pOutputView = nullptr;
    pVideoDevice->CreateVideoProcessorOutputView(pTextureNV12, pVideoEnum, &outViewDesc, &pOutputView);

    IMFTransform* pEncoder = nullptr;
    CoCreateInstance(CLSID_H264Encoder, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pEncoder));

    UINT resetToken = 0;
    IMFDXGIDeviceManager* pDxgiManager = nullptr;
    MFCreateDXGIDeviceManager(&resetToken, &pDxgiManager);
    pDxgiManager->ResetDevice(pDevice, resetToken);
    pEncoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)pDxgiManager);

    ICodecAPI* pCodecAPI = NULL;
    if (SUCCEEDED(pEncoder->QueryInterface(IID_PPV_ARGS(&pCodecAPI)))) {
        VARIANT var; VariantInit(&var);
        
        var.vt = VT_BOOL; var.boolVal = VARIANT_TRUE;
        pCodecAPI->SetValue(&CODECAPI_AVEncCommonLowLatency, &var);
        
        var.vt = VT_UI4; var.ulVal = 0;
        pCodecAPI->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &var);
        
        var.vt = VT_UI4; var.ulVal = eAVEncCommonRateControlMode_CBR;
        pCodecAPI->SetValue(&CODECAPI_AVEncCommonRateControlMode, &var);
        
        pCodecAPI->Release();
    }

    IMFMediaType* pOutType = NULL; MFCreateMediaType(&pOutType);
    pOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); pOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    pOutType->SetUINT32(MF_MT_AVG_BITRATE, 15000000);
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

    // =========================================================================
    // DUMP DE ARQUIVO H.264 PARA ISOLAMENTO (TESTE DE FUNCIONAMENTO)
    // =========================================================================
    std::ofstream h264File("stream.h264", std::ios::binary);
    if (!h264File.is_open()) {
        std::cout << "[REMOTE ERRO] Nao foi possivel criar stream.h264" << std::endl;
    } else {
        std::cout << "[REMOTE DEBUG] Arquivo de dump stream.h264 criado com sucesso." << std::endl;
    }

    IMFMediaType* pCurrentOutType = NULL;
    if (SUCCEEDED(pEncoder->GetOutputCurrentType(0, &pCurrentOutType))) {
        UINT32 blobSize = 0; BYTE* pBlob = NULL;
        if (SUCCEEDED(pCurrentOutType->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &pBlob, &blobSize))) {
            std::vector<uint8_t> headerData;
            if (blobSize >= 4 && pBlob[0] == 0 && pBlob[1] == 0 && pBlob[2] == 0 && pBlob[3] == 1) {
                headerData.insert(headerData.end(), pBlob, pBlob + blobSize);
            } else {
                headerData.push_back(0); headerData.push_back(0); headerData.push_back(0); headerData.push_back(1);
                headerData.insert(headerData.end(), pBlob, pBlob + blobSize);
            }
            std::cout << "[REMOTE] Cabecalhos Mestres H264 (SPS/PPS) Gerados e Enviados! Tamanho Original: " << blobSize << " | Final: " << headerData.size() << " bytes." << std::endl;
            
            webrtc_pipeline::SendVideoPacket(headerData.data(), headerData.size());
            
            if (h264File.is_open()) {
                h264File.write(reinterpret_cast<const char*>(headerData.data()), headerData.size());
                h264File.flush();
            }

            CoTaskMemFree(pBlob);
        }
        pCurrentOutType->Release();
    }

    LONGLONG hnsSampleTime = 0;
    int loopCounter = 0;
    unsigned long long frameEnviadoId = 0;

    // Loop Contínuo com padrão MFT Pump (Drenar -> Processar -> Alimentar)
    while (true) {
        if (!webrtc_conectado) { Sleep(50); continue; }

        // =====================================================================
        // PASSO 1: DRENAGEM (MFT PUMP) - Esvaziar buffers antes de enviar mais
        // =====================================================================
        while (true) {
            MFT_OUTPUT_DATA_BUFFER outputData = { 0 };
            IMFSample* pOutSample = NULL; MFCreateSample(&pOutSample);
            IMFMediaBuffer* pOutBuffer = NULL; MFCreateMemoryBuffer(width * height, &pOutBuffer);
            pOutSample->AddBuffer(pOutBuffer); outputData.pSample = pOutSample;

            DWORD status = 0;
            HRESULT hrOut = pEncoder->ProcessOutput(0, 1, &outputData, &status);

            if (hrOut == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                // Buffer vazio. GPU pronta para aceitar o próximo ProcessInput
                pOutBuffer->Release(); pOutSample->Release(); 
                break; 
            }
            else if (hrOut == MF_E_TRANSFORM_STREAM_CHANGE) {
                std::cout << "[REMOTE] Transform Stream Change Detectado no Encoder." << std::endl;
                IMFMediaType* pNewOutType = NULL;
                if (SUCCEEDED(pEncoder->GetOutputAvailableType(0, 0, &pNewOutType))) { 
                    pEncoder->SetOutputType(0, pNewOutType, 0); 
                    pNewOutType->Release(); 
                }
                pOutBuffer->Release(); pOutSample->Release(); 
                continue;
            }
            else if (hrOut == S_OK) {
                IMFMediaBuffer* pResB = NULL; outputData.pSample->ConvertToContiguousBuffer(&pResB);
                BYTE* pResData = NULL; DWORD resLen = 0;
                pResB->Lock(&pResData, NULL, &resLen);

                frameEnviadoId++;
                std::cout << "[REMOTE] Encodado MFT H.264 Frame #" << frameEnviadoId << " | Tamanho: " << resLen << " bytes." << std::endl;
                std::cout << "[REMOTE] Enviando Frame #" << frameEnviadoId << " pelo video_channel." << std::endl;
                
                webrtc_pipeline::SendVideoPacket(pResData, resLen);
                
                if (h264File.is_open()) {
                    h264File.write(reinterpret_cast<const char*>(pResData), resLen);
                    h264File.flush();
                }

                pResB->Unlock(); pResB->Release();
                pOutBuffer->Release(); pOutSample->Release();
            }
            else {
                std::cout << "[REMOTE] Erro no ProcessOutput do Encoder: 0x" << std::hex << hrOut << std::dec << std::endl;
                pOutBuffer->Release(); pOutSample->Release(); 
                break;
            }
        }

        // =====================================================================
        // PASSO 2: CAPTURAR E INJETAR - Apenas quando NEED_MORE_INPUT retornar
        // =====================================================================
        if (loopCounter % 60 == 0) {
            ICodecAPI* pForceAPI = NULL;
            if (SUCCEEDED(pEncoder->QueryInterface(IID_PPV_ARGS(&pForceAPI)))) {
                VARIANT var; VariantInit(&var);
                var.vt = VT_UI4; var.ulVal = 1;
                pForceAPI->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
                pForceAPI->Release();
            }
        }
        loopCounter++;

        IDXGIResource* pDesktopResource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO FrameInfo;
        HRESULT hrCapture = pDeskDupl ? pDeskDupl->AcquireNextFrame(16, &FrameInfo, &pDesktopResource) : DXGI_ERROR_ACCESS_LOST;

        if (SUCCEEDED(hrCapture)) {
            ID3D11Texture2D* pAcquired = nullptr;
            pDesktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&pAcquired);
            pContext->CopyResource(pCacheTextureBGRA, pAcquired);
            pAcquired->Release(); pDesktopResource->Release(); pDeskDupl->ReleaseFrame();
            
            std::cout << "[REMOTE] DXGI capturou frame com sucesso." << std::endl;
        } 
        else if (hrCapture == DXGI_ERROR_ACCESS_LOST) {
            std::cout << "[REMOTE] Acesso a tela perdido (UAC ou resolucao). Tentando religar DXGI..." << std::endl;
            if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
            
            HRESULT hrRecover = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
            if (FAILED(hrRecover)) { Sleep(200); } 
            else { std::cout << "[REMOTE] DXGI recuperado com sucesso!" << std::endl; }
            continue; 
        }
        else if (hrCapture != DXGI_ERROR_WAIT_TIMEOUT) {
            std::cout << "[REMOTE] Falha DXGI (ignorado): 0x" << std::hex << hrCapture << std::dec << std::endl;
            Sleep(16);
            continue; 
        }

        D3D11_VIDEO_PROCESSOR_STREAM streamData = {};
        streamData.Enable = TRUE; streamData.pInputSurface = pInputView;
        
        pVideoContext->VideoProcessorBlt(pVideoProcessor, pOutputView, 0, 1, &streamData);

        IMFSample* pSample = NULL; MFCreateSample(&pSample);
        IMFMediaBuffer* pDxgiBuffer = nullptr;
        MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), pTextureNV12, 0, FALSE, &pDxgiBuffer);
        pSample->AddBuffer(pDxgiBuffer);
        
        // CORREÇÃO: Inclusão imperativa de Carimbos de Tempo e Duração (33.3 ms para 30 FPS)
        pSample->SetSampleTime(hnsSampleTime); 
        pSample->SetSampleDuration(333333); 
        hnsSampleTime += 333333;

        HRESULT hrIn = pEncoder->ProcessInput(0, pSample, 0);
        if (FAILED(hrIn)) {
            std::cout << "[REMOTE] Erro no ProcessInput do Encoder: 0x" << std::hex << hrIn << std::dec << std::endl;
        }
        
        pDxgiBuffer->Release(); pSample->Release();
    }

    if (h264File.is_open()) {
        h264File.close();
    }
    pEncoder->Release(); MFShutdown(); CoUninitialize();
}

int main() {
    std::cout << ">>> REMOTE NOOB HOST (TELEMETRIA ATIVA) <<<" << std::endl;
    webrtc_pipeline::Initialize(webrtc_pipeline::Role::HOST, "stun:stun.l.google.com:19302");
    
    webrtc_pipeline::SetOnSignalingMessage([](const std::string& msg) {
        if (webSocket.getReadyState() == ix::ReadyState::Open) webSocket.send(msg);
    });
    webrtc_pipeline::SetOnConnected([]() {
        std::cout << ">>> [REMOTE] WebRTC Conectado com Sucesso! <<<" << std::endl;
        webrtc_conectado = true;
    });

    webrtc_pipeline::SetOnDataReceived([](const std::string& data_json) {
        try {
            json cmd = json::parse(data_json);
            std::string acao = cmd.value("action", "");
            if (acao == "mouse_move") {
                float x_rel = cmd.value("x_rel", 0.0f);
                float y_rel = cmd.value("y_rel", 0.0f);
                int screen_w = GetSystemMetrics(SM_CXSCREEN);
                int screen_h = GetSystemMetrics(SM_CYSCREEN);
                SetCursorPos(static_cast<int>(x_rel * screen_w), static_cast<int>(y_rel * screen_h));
            } else if (acao == "mouse_down") {
                INPUT input = {}; input.type = INPUT_MOUSE;
                input.mi.dwFlags = (cmd.value("button", "") == "left") ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_RIGHTDOWN;
                SendInput(1, &input, sizeof(INPUT));
            } else if (acao == "mouse_up") {
                INPUT input = {}; input.type = INPUT_MOUSE;
                input.mi.dwFlags = (cmd.value("button", "") == "left") ? MOUSEEVENTF_LEFTUP : MOUSEEVENTF_RIGHTUP;
                SendInput(1, &input, sizeof(INPUT));
            }
        } catch (...) {}
    });

    ix::initNetSystem();
    // Coloque o IP da sua infraestrutura aqui
    webSocket.setUrl("ws://192.168.20.110:9314");
    
    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::string meu_pin = ObterIdFixoDoWindows();
            std::cout << "\n==========================================" << std::endl;
            std::cout << " MEU PIN DO REMOTE NOOB: " << meu_pin << std::endl;
            std::cout << "==========================================\n" << std::endl;

            json reg = { {"type", "register_host"}, {"hardware_id", meu_pin} };
            webSocket.send(reg.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta.value("type", "");
                if (tipo == "connected_by_viewer" && !encoder_iniciado) {
                    encoder_iniciado = true;
                    std::thread(ProcessoDeVideo).detach();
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
    return 0;
}