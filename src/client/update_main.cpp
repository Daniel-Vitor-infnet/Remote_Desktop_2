#include <iostream>
#include <filesystem>
#include <Windows.h>

namespace fs = std::filesystem;

int main() {
    std::cout << ">>> O ATUALIZADOR (remote_noob_update) <<<" << std::endl;
    std::cout << "Aguardando 2 segundos para liberar o disco..." << std::endl;
    Sleep(2000);

    WCHAR buffer[MAX_PATH];
    GetModuleFileNameW(NULL, buffer, MAX_PATH);
    fs::path myPath = buffer;
    fs::path dir = myPath.parent_path();

    fs::path newExe = dir / L"remote_noob_new.exe";
    fs::path targetExe = dir / L"remote_noob.exe";

    if (MoveFileExW(newExe.wstring().c_str(), targetExe.wstring().c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::cout << "[SUCESSO] Atualizacao concluida 100% automatica!" << std::endl;
        
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi;
        
        std::wstring cmd = targetExe.wstring() + L" --atualizado";
        CreateProcessW(NULL, &cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    } else {
        std::cout << "[ERRO] Falha ao substituir. Codigo: " << GetLastError() << std::endl;
    }

    Sleep(3000);
    return 0;
}