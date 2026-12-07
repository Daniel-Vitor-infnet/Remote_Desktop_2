# Remote Noob Pro v5.0

Solução nativa de acesso remoto de baixíssima latência em **C++17 + DirectX 11 + WebRTC SRTP/UDP + Dear ImGui**, com foco em **60 FPS estáveis**, alta nitidez em **720p / 1080p / 2K / 4K**, compatibilidade universal (**Windows 7, 10 e 11**, com ou sem GPU dedicada e com ou sem monitor conectado) e **executável único standalone** no cliente.

## Instalação Rápida (Recomendado)

1. Acesse a aba **[Releases](https://github.com/Daniel-Vitor-infnet/Remote_Desktop_2/releases/latest)**.
2. Baixe o instalador leve **`RemoteNoob_Setup.exe`** (~60 KB).
3. Escolha o perfil desejado:
   - **Cliente (Host):** para o PC que vai receber suporte (instala apenas `remote_noob.exe`, sem DLLs extras).
   - **Painel Admin:** para o PC que vai controlar outros computadores (inclui servidor WebSocket C++ embutido — zero Python).
   - **Completo:** instala ambos.

> Você também pode baixar `remote_noob.exe` (arquivo único portátil) direto da Release e executar sem instalar nada.

## Principais Recursos (v5.0 Pro)

- **Pipeline 60 FPS Assíncrono (Zero-Lag):**
  - Captura DXGI Desktop Duplication e fallback automático dinâmico para GDI (**funciona em PCs sem monitor / headless** e acorda displays ociosos via bootstrap GDI em 300 ms).
  - Pipeline em 2 threads (Captura ↔ Encode/SRTP) + `h264_nvenc(BGR0)` / `QSV` / `AMF` / `MediaFoundation` / `libx264` com `slices=4`.
  - Depacketizador H.264 RTP com reordenamento leve por Access Unit (elimina quedas de FPS por pacotes UDP fora de ordem em movimento intenso).
  - Decodificador multi-slice (`FF_THREAD_SLICE`) zero-alloc + renderizador D3D11 com Shader HLSL SM 4.0 (Catmull-Rom 5-tap Bicubic, CAS Sharpening e `ALLOW_TEARING`).
- **Modo Game & Teclado Completo:**
  - `GameMouse` (`F8` / `Pause`): Raw Input relativo (`WM_INPUT`) + `ClipCursor` + ocultação automática de cursor local quando o jogo esconde o ponteiro do Windows (zero cursor duplo).
  - Hook de baixo nível (`WH_KEYBOARD_LL`) com botão **Teclas Sist: ON/OFF**: envia `Alt+Tab`, `Win`, `Ctrl+Esc`, `Alt+F4`, `Ctrl+C/V` e `Ctrl+Alt+Del` / Gerenciador de Tarefas.
- **Clipboard Universal Silencioso (Host ↔ Admin):**
  - Copiou (`Ctrl+C`) texto, imagem (`PrintScreen`), arquivo, `.exe`, `.zip` ou pasta inteira em um PC → já fica pronto para **`Ctrl+V`** no outro PC.
  - Notificações e progresso aparecem **exclusivamente no Painel Admin** (100% silencioso no Host).
- **Explorador de Arquivos Pro (Local ↔ Remoto):**
  - Breadcrumb clicável, edição direta de caminho, busca/filtro instantâneo, ícones vetoriais, ordenação por colunas, seleção múltipla (`Ctrl`/`Shift`), menu de contexto, transferência recursiva de pastas inteiras com velocidade em MB/s e **Drag & Drop** direto do Windows Explorer.
- **Servidor Embutido no Painel Admin:**
  - Botão **Ligar Servidor Local** em C++ (`ix::WebSocketServer`), listagem automática de dispositivos online, apelidos/contatos salvos (`contacts.json`) e conexão por PIN manual.

## Atalhos Úteis na Sessão Admin

| Atalho | Ação |
| --- | --- |
| `F8` | Ativar / Desativar **GameMouse** (Raw Input 3D relativo) |
| `Pause` | Soltar GameMouse ou desativar captura de teclas do sistema |
| `F9` | Alternar escala `1:1` / `Ajustar à janela` |
| `F10` | Alternar Nitidez (CAS Sharpening) |
| `F11` | Alternar Tela Cheia |

## Estrutura do Repositório

- `src/client/`: Host standalone (`remote_noob.exe`) + serviço silencioso de arquivos e clipboard (`file_service.hpp`).
- `src/admin/`: Painel Admin ImGui/D3D11 (`remote_noob_admin.exe`), shaders HLSL (`src/admin/shaders/`) e Explorador de Arquivos Pro (`file_manager_ui.hpp`).
- `src/core/`: Motor WebRTC/SRTP (`webrtc_pipeline.*`), servidor de sinalização embutido (`signaling_server.*`) e sincronização de clipboard (`clipboard_sync.hpp`).
- `installer/`: Instalador & Atualizador oficial em C# .NET Framework 4.8 (`RemoteNoob_Setup.exe`).
- `scripts/build_release.ps1`: Script para compilar todos os binários estáticos e publicar nova Release no GitHub.
- `server.py`: Servidor WebSocket de referência (opcional para rodar em VPS/Linux).

## Build Local

```powershell
# Compilar Host, Admin (x64-Release-Static) e Instalador (.NET 4.8)
.\scripts\build_release.ps1
```
