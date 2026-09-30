#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <winsock2.h>
#include <Windows.h>

// Media Foundation
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>
#include <strmif.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "strmiids.lib")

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

std::string FormatHex(HRESULT hr) {
    char buf[32];
    sprintf(buf, "0x%08X", hr);
    return std::string(buf);
}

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

    int width = (GetSystemMetrics(SM_CXSCREEN) / 16) * 16;
    int height = (GetSystemMetrics(SM_CYSCREEN) / 16) * 16;

    EnviarLogRemoto("Inicializando Hardware H.264 para " + std::to_string(width) + "x" + std::to_string(height));

    IMFTransform* pEncoder = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_H264Encoder, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pEncoder));
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: CoCreateInstance falhou! " + FormatHex(hr)); return; }

    // ==============================================================================
    // A CHAVE DE OURO: Configurar a Placa de Vídeo ANTES de lhe dar a Resolução!
    // ==============================================================================
    ICodecAPI* pCodecAPI = NULL;
    if (SUCCEEDED(pEncoder->QueryInterface(IID_PPV_ARGS(&pCodecAPI)))) {
        VARIANT var; VariantInit(&var);
        var.vt = VT_BOOL; var.boolVal = VARIANT_TRUE;
        pCodecAPI->SetValue(&CODECAPI_AVEncCommonLowLatency, &var);
        pCodecAPI->Release();
        EnviarLogRemoto("Configuracao Low Latency aplicada com sucesso no Hardware.");
    }

    // 1. CONFIGURAR SAÍDA (H.264)
    IMFMediaType* pOutType = NULL; MFCreateMediaType(&pOutType);
    pOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    pOutType->SetUINT32(MF_MT_AVG_BITRATE, 4000000);
    MFSetAttributeSize(pOutType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(pOutType, MF_MT_FRAME_RATE, 30, 1);
    pOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    hr = pEncoder->SetOutputType(0, pOutType, 0);
    pOutType->Release();
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: SetOutputType rejeitado! " + FormatHex(hr)); return; }

    // 2. CONFIGURAR ENTRADA (NV12)
    IMFMediaType* pInType = NULL; MFCreateMediaType(&pInType);
    pInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(pInType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(pInType, MF_MT_FRAME_RATE, 30, 1);
    pInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    pInType->SetUINT32(MF_MT_DEFAULT_STRIDE, width); // Obrigatorio para Placas de Video

    hr = pEncoder->SetInputType(0, pInType, 0);
    pInType->Release();
    if (FAILED(hr)) { EnviarLogRemoto("ERRO FATAL: SetInputType rejeitado! " + FormatHex(hr)); return; }

    hr = pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    hr = pEncoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    // 3. EXTRAÇÃO DO CABEÇALHO 
    IMFMediaType* pCurrentOutType = NULL;
    if (SUCCEEDED(pEncoder->GetOutputCurrentType(0, &pCurrentOutType))) {
        UINT32 blobSize = 0; BYTE* pBlob = NULL;
        if (SUCCEEDED(pCurrentOutType->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &pBlob, &blobSize))) {
            webSocket.sendBinary(std::string((char*)pBlob, blobSize));
            EnviarLogRemoto("SPS/PPS Extraido Nativamente (" + std::to_string(blobSize) + " bytes).");
            CoTaskMemFree(pBlob);
        }
        pCurrentOutType->Release();
    }

    // Leitura inteligente dos Requisitos da Placa de Vídeo
    MFT_OUTPUT_STREAM_INFO outInfo = { 0 };
    pEncoder->GetOutputStreamInfo(0, &outInfo);

    HDC hScreen = GetDC(NULL);
    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    std::vector<BYTE> bgraPixels(width * height * 4);
    LONGLONG hnsSampleTime = 0;
    int framesEnviados = 0;

    EnviarLogRemoto("Motor GDI Iniciado. Processando frames de imagem...");

    while (cliente_conectado && webSocket.getReadyState() == ix::ReadyState::Open) {

        HDC hDC = CreateCompatibleDC(hScreen);
        HBITMAP hBitmap = CreateCompatibleBitmap(hScreen, width, height);
        SelectObject(hDC, hBitmap);
        BitBlt(hDC, 0, 0, width, height, hScreen, 0, 0, SRCCOPY);

        CURSORINFO cursor = { sizeof(cursor) };
        if (GetCursorInfo(&cursor) && cursor.flags == CURSOR_SHOWING) {
            ICONINFO info;
            if (GetIconInfo(cursor.hCursor, &info)) {
                DrawIcon(hDC, cursor.ptScreenPos.x - info.xHotspot, cursor.ptScreenPos.y - info.yHotspot, cursor.hCursor);
                if (info.hbmColor) DeleteObject(info.hbmColor);
                if (info.hbmMask) DeleteObject(info.hbmMask);
            }
        }

        GetDIBits(hDC, hBitmap, 0, height, bgraPixels.data(), &bmi, DIB_RGB_COLORS);
        DeleteObject(hBitmap); DeleteDC(hDC);

        IMFSample* pSample = NULL; MFCreateSample(&pSample);
        IMFMediaBuffer* pBuffer = NULL; int nv12Size = width * height * 3 / 2;
        MFCreateMemoryBuffer(nv12Size, &pBuffer);

        BYTE* pData = NULL;
        pBuffer->Lock(&pData, NULL, NULL);
        ConverterBGRAparaNV12(bgraPixels.data(), pData, width, height);
        pBuffer->Unlock();
        pBuffer->SetCurrentLength(nv12Size);
        pSample->AddBuffer(pBuffer);

        pSample->SetSampleTime(hnsSampleTime);
        pSample->SetSampleDuration(333333);
        hnsSampleTime += 333333;

        HRESULT hrIn = pEncoder->ProcessInput(0, pSample, 0);
        if (FAILED(hrIn)) {
            EnviarLogRemoto("ERRO CRITICO no ProcessInput: " + FormatHex(hrIn));
            pBuffer->Release(); pSample->Release();
            break;
        }

        pBuffer->Release();
        pSample->Release();

        while (true) {
            MFT_OUTPUT_DATA_BUFFER outputData = { 0 };
            outputData.dwStreamID = 0;

            IMFSample* pOutSample = NULL;
            IMFMediaBuffer* pOutBuffer = NULL;

            // Se a RTX NÃO fornecer os próprios buffers, nós alocamos por ela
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
                    EnviarLogRemoto("A Placa alterou o Stream internamente. Mudanca aceita.");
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

                framesEnviados++;
                if (framesEnviados == 1) {
                    char hexStr[32];
                    sprintf(hexStr, "%02X %02X %02X %02X", pResData[0], pResData[1], pResData[2], pResData[3]);
                    EnviarLogRemoto(">>> VITORIA: O Primeiro Frame Comprimido foi gerado e enviado! <<<");
                }

                pResBuffer->Unlock(); pResBuffer->Release();
                if (pOutBuffer) pOutBuffer->Release();
                if (pOutSample) pOutSample->Release();
                if (outputData.pEvents) outputData.pEvents->Release();
            }
            else {
                EnviarLogRemoto("ERRO CRITICO no ProcessOutput: " + FormatHex(hrOut));
                if (pOutBuffer) pOutBuffer->Release();
                if (pOutSample) pOutSample->Release();
                if (outputData.pEvents) outputData.pEvents->Release();
                break;
            }
        }
        Sleep(33);
    }

    EnviarLogRemoto("Controlador desconectado. Encerrando motor H.264.");
    ReleaseDC(NULL, hScreen);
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
    std::cout << ">>> REMOTE NOOB HOST (ARQUITETURA ZERO BLINDADA) <<<" << std::endl;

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
    return 0;
}