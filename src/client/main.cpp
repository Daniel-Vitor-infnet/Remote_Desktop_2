#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <functional>
#include <thread>
#include <winsock2.h>
#include <Windows.h>
#include <gdiplus.h>
#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>

#pragma comment(lib, "gdiplus.lib")

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string ip_servidor;
int porta_servidor;
ix::WebSocket webSocket;
bool controlador_conectado = false; // Gatilho para ligar/desligar a captura de video

// --- GERA O ID FIXO ---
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

// --- CAPTURA DE TELA (GDI+ -> JPEG) ---
int GetEncoderClsid(const WCHAR* format, CLSID* pClsid) {
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    Gdiplus::ImageCodecInfo* pImageCodecInfo = (Gdiplus::ImageCodecInfo*)(malloc(size));
    Gdiplus::GetImageEncoders(num, size, pImageCodecInfo);
    for (UINT j = 0; j < num; ++j) {
        if (wcscmp(pImageCodecInfo[j].MimeType, format) == 0) {
            *pClsid = pImageCodecInfo[j].Clsid;
            free(pImageCodecInfo);
            return j;
        }
    }
    free(pImageCodecInfo);
    return -1;
}


void CapturarETesteVideoLoop() {
    CLSID jpegClsid;
    GetEncoderClsid(L"image/jpeg", &jpegClsid);

    while (true) {
        if (!controlador_conectado || webSocket.getReadyState() != ix::ReadyState::Open) {
            Sleep(500);
            continue;
        }

        HDC hScreen = GetDC(NULL);
        int width = GetDeviceCaps(hScreen, HORZRES);
        int height = GetDeviceCaps(hScreen, VERTRES);
        HDC hDC = CreateCompatibleDC(hScreen);
        HBITMAP hBitmap = CreateCompatibleBitmap(hScreen, width, height);
        SelectObject(hDC, hBitmap);

        // 1. Tira o Print da Tela
        BitBlt(hDC, 0, 0, width, height, hScreen, 0, 0, SRCCOPY);

        // 2. CORREÇÃO: Captura e desenha o cursor do rato manualmente por cima da imagem!
        CURSORINFO cursor = { sizeof(cursor) };
        if (GetCursorInfo(&cursor) && cursor.flags == CURSOR_SHOWING) {
            ICONINFO info;
            GetIconInfo(cursor.hCursor, &info);
            DrawIcon(hDC, cursor.ptScreenPos.x - info.xHotspot, cursor.ptScreenPos.y - info.yHotspot, cursor.hCursor);
            if (info.hbmColor) DeleteObject(info.hbmColor);
            if (info.hbmMask) DeleteObject(info.hbmMask);
        }

        Gdiplus::Bitmap bitmap(hBitmap, NULL);
        IStream* istream = nullptr;
        CreateStreamOnHGlobal(NULL, TRUE, &istream);

        // 3. CORREÇÃO: Aumentamos a qualidade da imagem de 60 para 80
        Gdiplus::EncoderParameters encoderParameters;
        encoderParameters.Count = 1;
        encoderParameters.Parameter[0].Guid = Gdiplus::EncoderQuality;
        encoderParameters.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
        encoderParameters.Parameter[0].NumberOfValues = 1;
        ULONG quality = 80;
        encoderParameters.Parameter[0].Value = &quality;

        bitmap.Save(istream, &jpegClsid, &encoderParameters);

        HGLOBAL hGlobal = NULL;
        GetHGlobalFromStream(istream, &hGlobal);
        size_t size = GlobalSize(hGlobal);
        void* pData = GlobalLock(hGlobal);

        std::string binaryData((char*)pData, size);
        webSocket.sendBinary(binaryData);

        GlobalUnlock(hGlobal);
        istream->Release();
        DeleteObject(hBitmap);
        DeleteDC(hDC);
        ReleaseDC(NULL, hScreen);

        // 4. CORREÇÃO: Aumentamos a taxa para ~30 FPS (33ms) para reduzir o delay
        Sleep(33);
    }
}

// --- COMANDOS ---
void ExecutarComandoMouse(const json& cmd) {
    std::string acao = cmd.value("action", "");
    if (acao == "mouse_move") {
        SetCursorPos(cmd.value("x", 0), cmd.value("y", 0));
    }
    else if (acao == "mouse_click") {
        INPUT inputs[2] = {};
        inputs[0].type = INPUT_MOUSE;
        inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        inputs[1].type = INPUT_MOUSE;
        inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
        SendInput(2, inputs, sizeof(INPUT));
    }
}

void LerConfiguracoes(const fs::path& exeDir) {
    fs::path configPath = exeDir / L"config.json";
    std::ifstream arquivo(configPath);
    if (arquivo.is_open()) {
        json dados = json::parse(arquivo);
        ip_servidor = dados["remote_noob_config"]["network"]["signaling_server_ip"];
        porta_servidor = dados["remote_noob_config"]["network"]["signaling_server_port"];
    }
}

void IniciarConexao() {
    ix::initNetSystem();
    std::string url = "ws://" + ip_servidor + ":" + std::to_string(porta_servidor);
    webSocket.setUrl(url);
    webSocket.setPingInterval(45);

    std::cout << "\nTentando conectar ao servidor em " << url << "..." << std::endl;

    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::string meu_id_hardware = ObterIdFixoDoWindows();
            json reg = { {"type", "register_host"}, {"hardware_id", meu_id_hardware} };
            webSocket.send(reg.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta["type"];

                if (tipo == "handshake") {
                    std::cout << "\n==========================================" << std::endl;
                    std::cout << " MEU ID FIXO: " << resposta["id"] << std::endl;
                    std::cout << "==========================================\n" << std::endl;
                }
                else if (tipo == "connected_by_viewer") {
                    std::cout << "\n[AVISO] Controlador Conectado! (Iniciando Video...)" << std::endl;
                    controlador_conectado = true; // ATIVA A CÂMERA/TELA
                }
                else if (tipo == "data") {
                    json payload = resposta["payload"];
                    if (payload.is_object() && payload.contains("action")) {
                        ExecutarComandoMouse(payload);
                    }
                }
                else if (tipo == "peer_disconnected") {
                    std::cout << "\n[AVISO] Controlador desconectou. (Pausando Video...)" << std::endl;
                    controlador_conectado = false; // DESLIGA A CÂMERA/TELA
                }
            }
            catch (...) {}
        }
        });

    webSocket.start();
}

int main(int argc, char* argv[]) {
    std::cout << ">>> REMOTE NOOB (Programa Principal) <<<" << std::endl;

    // Inicializa a API de imagens do Windows (GDI+)
    ULONG_PTR gdiplusToken;
    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, NULL);

    WCHAR buffer[MAX_PATH];
    GetModuleFileNameW(NULL, buffer, MAX_PATH);
    fs::path dir = fs::path(buffer).parent_path();

    LerConfiguracoes(dir);
    IniciarConexao();

    // Inicia a Thread que vai ficar capturando a tela de fundo
    std::thread(CapturarETesteVideoLoop).detach();

    while (true) { Sleep(1000); }

    Gdiplus::GdiplusShutdown(gdiplusToken);
    return 0;
}