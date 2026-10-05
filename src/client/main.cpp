#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>

#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <chrono>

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
#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "winmm.lib")

#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string ip_servidor = "";
int porta_servidor = 0;
ix::WebSocket webSocket;
bool cliente_conectado = false;

static const GUID CLSID_H264Encoder = { 0x6ca50344, 0x051a, 0x4ded, { 0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35 } };

void EnviarLogRemoto(const std::string& texto) {
    std::cout << "[LOG] " << texto << std::endl;
    if (webSocket.getReadyState() == ix::ReadyState::Open) {
        json j = { {"type", "host_log"}, {"msg", texto} };
        webSocket.send(j.dump());
    }
}

std::string ObterIdFixoDoWindows() {
    HKEY hKey; char buffer[256]; DWORD bufferSize = sizeof(buffer);
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Cryptography", 0, KEY_READ | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExA(hKey, "MachineGuid", NULL, NULL, (LPBYTE)buffer, &bufferSize) == ERROR_SUCCESS) {
            RegCloseKey(hKey); size_t hash = std::hash<std::string>{}(std::string(buffer)); return std::to_string(100000000 + (hash % 900000000));
        } RegCloseKey(hKey);
    } return "123456789";
}

void ConverterBGRAparaNV12(const BYTE* bgra, BYTE* nv12, int width, int height) {
    int frameSize = width * height; BYTE* yPlane = nv12; BYTE* uvPlane = nv12 + frameSize;
    for (int j = 0; j < height; j++) {
        for (int i = 0; i < width; i++) {
            int bgraIdx = (j * width + i) * 4;
            BYTE b = bgra[bgraIdx], g = bgra[bgraIdx + 1], r = bgra[bgraIdx + 2];
            yPlane[j * width + i] = (BYTE)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            if (j % 2 == 0 && i % 2 == 0) {
                int uvIdx = (j / 2) * width + i;
                uvPlane[uvIdx] = (BYTE)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                uvPlane[uvIdx + 1] = (BYTE)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
        }
    }
}

void ProcessoDeVideo() {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    int width = (GetSystemMetrics(SM_CXSCREEN) / 2) * 2;
    int height = (GetSystemMetrics(SM_CYSCREEN) / 2) * 2;

    EnviarLogRemoto("Hardware configurado para qualidade maxima. Resolucao: " + std::to_string(width) + "x" + std::to_string(height));

    // ==========================================
    // 1. INICIALIZAÇÃO DO DIRECTX 11 E DXGI
    // ==========================================
    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: Falha ao criar D3D11."); return; }

    IDXGIDevice* pDxgiDevice = nullptr;
    pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    IDXGIAdapter* pDxgiAdapter = nullptr;
    pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);
    IDXGIFactory2* pDxgiFactory = nullptr;
    pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pDxgiFactory);

    IDXGIOutput* pDxgiOutput = nullptr;
    pDxgiAdapter->EnumOutputs(0, &pDxgiOutput);
    IDXGIOutput1* pDxgiOutput1 = nullptr;
    pDxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&pDxgiOutput1);

    IDXGIOutputDuplication* pDeskDupl = nullptr;
    hr = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: Falha no DXGI Desktop Duplication."); return; }

    D3D11_TEXTURE2D_DESC stagingDesc;
    ZeroMemory(&stagingDesc, sizeof(stagingDesc));
    stagingDesc.Width = width;
    stagingDesc.Height = height;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* pStagingTexture = nullptr;
    pDevice->CreateTexture2D(&stagingDesc, nullptr, &pStagingTexture);

    // ==========================================
    // 2. INICIALIZAÇÃO DO ENCODER H.264
    // ==========================================
    IMFTransform* pEncoder = nullptr;
    hr = CoCreateInstance(CLSID_H264Encoder, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pEncoder));
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: Encoder Universal ausente."); return; }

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
    pOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    pOutType->SetUINT32(MF_MT_AVG_BITRATE, 25000000); // 25 MEGABITS REAIS (Qualidade Extrema)
    MFSetAttributeSize(pOutType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(pOutType, MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(pOutType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    pOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    hr = pEncoder->SetOutputType(0, pOutType, 0);
    pOutType->Release();
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: O Encoder rejeitou a configuracao de Saida."); return; }

    // O Encoder SÓ ACEITA NV12. Essa foi a causa do travamento anterior.
    IMFMediaType* pInType = NULL; MFCreateMediaType(&pInType);
    pInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(pInType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(pInType, MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(pInType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    pInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    pInType->SetUINT32(MF_MT_DEFAULT_STRIDE, width);

    hr = pEncoder->SetInputType(0, pInType, 0);
    pInType->Release();
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: O Encoder rejeitou o formato de imagem NV12."); return; }

    pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    IMFMediaType* pCurrentOutType = NULL;
    if (SUCCEEDED(pEncoder->GetOutputCurrentType(0, &pCurrentOutType))) {
        UINT32 blobSize = 0; BYTE* pBlob = NULL;
        if (SUCCEEDED(pCurrentOutType->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &pBlob, &blobSize))) {
            webSocket.sendBinary(std::string((char*)pBlob, blobSize));
            CoTaskMemFree(pBlob);
        }
        pCurrentOutType->Release();
    }

    MFT_OUTPUT_STREAM_INFO outInfo = { 0 };
    pEncoder->GetOutputStreamInfo(0, &outInfo);

    std::vector<BYTE> bgraPixels(width * height * 4);
    LONGLONG hnsSampleTime = 0;
    int frameCounter = 0;

    EnviarLogRemoto("Conexao DXGI Estabilizada. Iniciando injecao de video sem gargalos de Sleep!");

    // ==========================================
    // 3. LOOP PRINCIPAL DE VÍDEO (RÁPIDO E DESBLOQUEADO)
    // ==========================================
    while (cliente_conectado && webSocket.getReadyState() == ix::ReadyState::Open) {

        if (frameCounter % 120 == 0) {
            ICodecAPI* pForceAPI = NULL;
            if (SUCCEEDED(pEncoder->QueryInterface(IID_PPV_ARGS(&pForceAPI)))) {
                VARIANT var; VariantInit(&var);
                var.vt = VT_UI4; var.ulVal = 1;
                pForceAPI->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &var);
                pForceAPI->Release();
            }
        }
        frameCounter++;

        IDXGIResource* pDesktopResource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO FrameInfo;

        // Timeout de 16ms atua como V-Sync natural.
        hr = pDeskDupl->AcquireNextFrame(16, &FrameInfo, &pDesktopResource);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            // CACHE DE QUADRO: Tela não mexeu. Ignoramos o timeout.
        }
        else if (SUCCEEDED(hr)) {
            ID3D11Texture2D* pAcquiredDesktopImage = nullptr;
            pDesktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (reinterpret_cast<void**>(&pAcquiredDesktopImage)));
            pContext->CopyResource(pStagingTexture, pAcquiredDesktopImage);

            pAcquiredDesktopImage->Release();
            pDesktopResource->Release();
            pDeskDupl->ReleaseFrame();
        }
        else {
            EnviarLogRemoto("Aviso: Loop DXGI interrompido. Resolucao ou UAC alterado.");
            break;
        }

        D3D11_MAPPED_SUBRESOURCE mappedResource;
        hr = pContext->Map(pStagingTexture, 0, D3D11_MAP_READ, 0, &mappedResource);
        if (SUCCEEDED(hr)) {
            BYTE* pSource = (BYTE*)mappedResource.pData;
            BYTE* pDest = bgraPixels.data();
            for (int i = 0; i < height; i++) {
                memcpy(pDest, pSource, width * 4);
                pDest += width * 4;
                pSource += mappedResource.RowPitch;
            }
            pContext->Unmap(pStagingTexture, 0);
        }

        IMFSample* pSample = NULL; MFCreateSample(&pSample);
        IMFMediaBuffer* pBuffer = NULL; int nv12Size = width * height * 3 / 2;
        MFCreateMemoryBuffer(nv12Size, &pBuffer);

        BYTE* pData = NULL;
        pBuffer->Lock(&pData, NULL, NULL);
        ConverterBGRAparaNV12(bgraPixels.data(), pData, width, height); // CPU Loop rápido garantido
        pBuffer->Unlock();

        pBuffer->SetCurrentLength(nv12Size);
        pSample->AddBuffer(pBuffer);

        pSample->SetSampleTime(hnsSampleTime);
        pSample->SetSampleDuration(166666);
        hnsSampleTime += 166666;

        pEncoder->ProcessInput(0, pSample, 0);
        pBuffer->Release();
        pSample->Release();

        while (true) {
            MFT_OUTPUT_DATA_BUFFER outputData = { 0 };
            outputData.dwStreamID = 0;

            IMFSample* pOutSample = NULL;
            IMFMediaBuffer* pOutBuffer = NULL;

            if (!(outInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                MFCreateSample(&pOutSample);
                DWORD bufferSize = outInfo.cbSize > 0 ? outInfo.cbSize : (width * height);
                MFCreateMemoryBuffer(bufferSize, &pOutBuffer);
                pOutSample->AddBuffer(pOutBuffer);
                outputData.pSample = pOutSample;
            }

            DWORD status = 0;
            HRESULT hrOut = pEncoder->ProcessOutput(0, 1, &outputData, &status);

            if (hrOut == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (pOutBuffer) pOutBuffer->Release();
                if (pOutSample) pOutSample->Release();
                break;
            }
            else if (hrOut == MF_E_TRANSFORM_STREAM_CHANGE) {
                IMFMediaType* pNewOutType = NULL;
                if (SUCCEEDED(pEncoder->GetOutputAvailableType(0, 0, &pNewOutType))) {
                    pEncoder->SetOutputType(0, pNewOutType, 0);
                    pNewOutType->Release();
                }
                if (pOutBuffer) pOutBuffer->Release();
                if (pOutSample) pOutSample->Release();
                if (outputData.pEvents) outputData.pEvents->Release();
                continue;
            }
            else if (hrOut == S_OK) {
                IMFMediaBuffer* pResBuffer = NULL;
                outputData.pSample->ConvertToContiguousBuffer(&pResBuffer);
                BYTE* pResData = NULL; DWORD resLen = 0;
                pResBuffer->Lock(&pResData, NULL, &resLen);

                webSocket.sendBinary(std::string((char*)pResData, resLen));

                pResBuffer->Unlock(); pResBuffer->Release();
                if (pOutBuffer) pOutBuffer->Release();
                if (pOutSample) pOutSample->Release();
                if (outputData.pEvents) outputData.pEvents->Release();
            }
            else {
                if (pOutBuffer) pOutBuffer->Release();
                if (pOutSample) pOutSample->Release();
                if (outputData.pEvents) outputData.pEvents->Release();
                break;
            }
        }

        // MÁGICA: A linha letal Sleep(16 - tempoGasto) foi extinta. 
        // O loop roda na velocidade crua do processador sem ser estrangulado, entregando 0 Delay!
    }

    if (pStagingTexture) pStagingTexture->Release();
    if (pDeskDupl) pDeskDupl->Release();
    if (pDxgiOutput1) pDxgiOutput1->Release();
    if (pDxgiOutput) pDxgiOutput->Release();
    if (pDxgiFactory) pDxgiFactory->Release();
    if (pDxgiAdapter) pDxgiAdapter->Release();
    if (pContext) pContext->Release();
    if (pDevice) pDevice->Release();

    pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    pEncoder->Release();
    MFShutdown();
    CoUninitialize();
}

void LerConfiguracoes(const fs::path& exeDir) {
    fs::path configPath = exeDir / L"config.json"; std::ifstream arquivo(configPath);
    if (arquivo.is_open()) {
        try { json dados = json::parse(arquivo); ip_servidor = dados["remote_noob_config"]["network"]["signaling_server_ip"]; porta_servidor = dados["remote_noob_config"]["network"]["signaling_server_port"]; }
        catch (...) {}
    }
}

void ExecutarComandoMouse(const json& cmd) {
    std::string acao = cmd.value("action", "");
    if (acao == "mouse_move") SetCursorPos(cmd.value("x", 0), cmd.value("y", 0));
    else if (acao == "mouse_click") {
        INPUT inputs[2] = {}; inputs[0].type = INPUT_MOUSE; inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        inputs[1].type = INPUT_MOUSE; inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP; SendInput(2, inputs, sizeof(INPUT));
    }
}

int main() {
    SetProcessDPIAware();

    std::cout << ">>> REMOTE NOOB HOST (DXGI RAW / 25MBPS / NO SLEEP DELAY) <<<" << std::endl;
    timeBeginPeriod(1);

    WCHAR buffer[MAX_PATH]; GetModuleFileNameW(NULL, buffer, MAX_PATH); fs::path dir = fs::path(buffer).parent_path();
    LerConfiguracoes(dir);
    ix::initNetSystem();

    std::string url = "ws://" + ip_servidor + ":" + std::to_string(porta_servidor);
    webSocket.setUrl(url);
    webSocket.setPingInterval(45);

    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            json reg = { {"type", "register_host"}, {"hardware_id", ObterIdFixoDoWindows()} };
            webSocket.send(reg.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta["type"];
                if (tipo == "connected_by_viewer") {
                    cliente_conectado = true;
                    std::thread(ProcessoDeVideo).detach();
                }
                else if (tipo == "peer_disconnected") {
                    cliente_conectado = false;
                }
                else if (tipo == "data") {
                    ExecutarComandoMouse(resposta["payload"]);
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