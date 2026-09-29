#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <functional>
#include <winsock2.h>
#include <Windows.h>
#include <nlohmann/json.hpp>
#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXNetSystem.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

std::string ip_servidor;
int porta_servidor;
ix::WebSocket webSocket;

// --- GERA O ID FIXO BASEADO NO REGISTRO DO WINDOWS ---
std::string ObterIdFixoDoWindows() {
    HKEY hKey;
    char buffer[256];
    DWORD bufferSize = sizeof(buffer);

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
        "SOFTWARE\\Microsoft\\Cryptography",
        0, KEY_READ | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS) {

        if (RegQueryValueExA(hKey, "MachineGuid", NULL, NULL, (LPBYTE)buffer, &bufferSize) == ERROR_SUCCESS) {
            RegCloseKey(hKey);

            // Transforma o texto do GUID num hash numérico
            size_t hash = std::hash<std::string>{}(std::string(buffer));

            // Garante exatamente 9 dígitos (entre 100000000 e 999999999)
            uint32_t id9 = 100000000 + (hash % 900000000);
            return std::to_string(id9);
        }
        RegCloseKey(hKey);
    }
    // Fallback de segurança caso o Windows bloqueie a leitura
    return "123456789";
}

void ExecutarComandoMouse(const json& cmd) {
    std::string acao = cmd.value("action", "");

    if (acao == "mouse_move") {
        int x = cmd.value("x", 0);
        int y = cmd.value("y", 0);
        SetCursorPos(x, y);
        std::cout << "[MOUSE] Movido para: X=" << x << " Y=" << y << std::endl;
    }
    else if (acao == "mouse_click") {
        INPUT inputs[2] = {};
        inputs[0].type = INPUT_MOUSE;
        inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        inputs[1].type = INPUT_MOUSE;
        inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
        SendInput(2, inputs, sizeof(INPUT));
        std::cout << "[MOUSE] Clique esquerdo executado!" << std::endl;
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
            std::cout << "[SUCESSO] Conectado ao Servidor! Registrando maquina..." << std::endl;

            // O próprio PC calcula o seu ID e envia ao servidor para validação
            std::string meu_id_hardware = ObterIdFixoDoWindows();
            json reg = {
                {"type", "register_host"},
                {"hardware_id", meu_id_hardware}
            };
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
                else if (tipo == "error") {
                    std::cerr << "\n[ERRO DO SERVIDOR] " << resposta["reason"] << std::endl;
                }
                else if (tipo == "connected_by_viewer") {
                    std::cout << "\n[AVISO] >>> UM CONTROLADOR CONECTOU-SE A ESTA MAQUINA! <<<" << std::endl;
                }
                else if (tipo == "data") {
                    json payload = resposta["payload"];
                    if (payload.is_object() && payload.contains("action")) {
                        ExecutarComandoMouse(payload);
                    }
                    else {
                        std::cout << "\n[MENSAGEM]: " << payload << std::endl;
                    }
                }
                else if (tipo == "peer_disconnected") {
                    std::cout << "\n[AVISO] O controlador desconectou." << std::endl;
                }
            }
            catch (const std::exception& e) {
                std::cerr << "[ERRO PARSE] " << e.what() << std::endl;
            }
        }
        else if (msg->type == ix::WebSocketMessageType::Error) {
            std::cerr << "[ERRO DE REDE] " << msg->errorInfo.reason << std::endl;
        }
        });

    webSocket.start();
}

int main(int argc, char* argv[]) {
    std::cout << ">>> REMOTE NOOB (Programa Principal) <<<" << std::endl;

    WCHAR buffer[MAX_PATH];
    GetModuleFileNameW(NULL, buffer, MAX_PATH);
    fs::path myPath = buffer;
    fs::path dir = myPath.parent_path();

    if (argc > 1 && std::string(argv[1]) == "--atualizado") {
        std::cout << "Verificacao: O sistema ja esta na versao mais recente!" << std::endl;
    }

    LerConfiguracoes(dir);
    IniciarConexao();

    std::cout << "\n(Aguardando conexao. Pressione Ctrl+C para encerrar o programa)\n" << std::endl;
    while (true) {
        Sleep(1000);
    }

    return 0;
}