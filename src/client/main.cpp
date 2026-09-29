#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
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

    std::cout << "\nTentando conectar ao servidor em " << url << "..." << std::endl;

    webSocket.setOnMessageCallback([](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            std::cout << "[SUCESSO] Conectado ao Servidor! Registrando maquina..." << std::endl;
            // Solicita o registro e a atribuicao de ID
            json reg = { {"type", "register_host"} };
            webSocket.send(reg.dump());
        }
        else if (msg->type == ix::WebSocketMessageType::Message) {
            try {
                json resposta = json::parse(msg->str);
                std::string tipo = resposta["type"];

                if (tipo == "handshake") {
                    std::cout << "\n==========================================" << std::endl;
                    std::cout << " MEU ID DO REMOTE NOOB: " << resposta["id"] << std::endl;
                    std::cout << "==========================================\n" << std::endl;
                }
                else if (tipo == "connected_by_viewer") {
                    std::cout << "\n[AVISO] >>> UM CONTROLADOR CONECTOU-SE A ESTA MAQUINA! <<<" << std::endl;
                }
                else if (tipo == "data") {
                    std::cout << "\n[COMANDO RECEBIDO DO CONTROLADOR]: " 
                              << resposta["payload"] << std::endl;
                }
                else if (tipo == "peer_disconnected") {
                    std::cout << "\n[AVISO] O controlador desconectou." << std::endl;
                }
            } catch (const std::exception& e) {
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