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

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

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
    
    std::cout << "[REMOTE] P2P Pronto! Inicializando Motor Grafico e FFmpeg..." << std::endl;

    // Alinhamento Exato a Macroblocos (Múltiplos de 16)
    int raw_width = GetSystemMetrics(SM_CXSCREEN);
    int raw_height = GetSystemMetrics(SM_CYSCREEN);
    int width = (raw_width / 16) * 16;
    int height = (raw_height / 16) * 16;
    
    std::cout << "[REMOTE] Resolucao travada e alinhada para GPU e Encoder: " << width << "x" << height << std::endl;

    ID3D11Device* pDevice = nullptr;
    ID3D11DeviceContext* pContext = nullptr;
    D3D_FEATURE_LEVEL featureLevel;
    
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, creationFlags, nullptr, 0, D3D11_SDK_VERSION, &pDevice, &featureLevel, &pContext);
    if (FAILED(hr)) { std::cout << "[REMOTE ERRO] Falha ao criar dispositivo D3D11." << std::endl; return; }

    IDXGIDevice* pDxgiDevice = nullptr; pDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    IDXGIAdapter* pDxgiAdapter = nullptr; pDxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&pDxgiAdapter);
    IDXGIFactory2* pDxgiFactory = nullptr; pDxgiAdapter->GetParent(__uuidof(IDXGIFactory2), (void**)&pDxgiFactory);
    
    IDXGIOutput* pDxgiOutput = nullptr; 
    hr = pDxgiAdapter->EnumOutputs(0, &pDxgiOutput);
    if (FAILED(hr)) { std::cout << "[REMOTE ERRO] Falha EnumOutputs. Nenhum monitor na placa." << std::endl; return; }
    
    IDXGIOutput1* pDxgiOutput1 = nullptr; pDxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&pDxgiOutput1);

    IDXGIOutputDuplication* pDeskDupl = nullptr;
    hr = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
    if (FAILED(hr)) { std::cout << "[REMOTE ERRO] Falha DuplicateOutput (Protegido por UAC ou Sem Sinal)." << std::endl; return; }

    D3D11_TEXTURE2D_DESC stagingDesc = {};
    stagingDesc.Width = width; stagingDesc.Height = height; stagingDesc.MipLevels = 1; stagingDesc.ArraySize = 1;
    stagingDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; stagingDesc.SampleDesc.Count = 1;
    stagingDesc.Usage = D3D11_USAGE_STAGING; stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    
    ID3D11Texture2D* pStagingTexture = nullptr;
    pDevice->CreateTexture2D(&stagingDesc, nullptr, &pStagingTexture);

    // --- BUSCA INVERTIDA E PRIORITÁRIA DO ENCODER ---
    const AVCodec* codec = nullptr;
    const char* encoder_names[] = { "libx264", "h264_nvenc", "h264_mf", "h264_amf", "h264_qsv" };
    
    std::cout << "[REMOTE] Analisando encoders H.264 compativeis com YUV420P..." << std::endl;
    for (const char* name : encoder_names) {
        codec = avcodec_find_encoder_by_name(name);
        if (codec) {
            std::cout << "[REMOTE] Encoder prioritario encontrado e selecionado: " << name << std::endl;
            break;
        }
    }

    // Fallback genérico apenas se a lista inteira falhar
    if (!codec) {
        std::cout << "[REMOTE] Encoders preferenciais nao encontrados. Buscando padrao do sistema..." << std::endl;
        codec = avcodec_find_encoder(AV_CODEC_ID_H264);
        if (codec) {
            std::cout << "[REMOTE] Encoder padrao selecionado: " << codec->name << std::endl;
        }
    }

    if (!codec) { 
        std::cout << "[REMOTE ERRO] Nenhum codec H.264 encontrado." << std::endl; 
        return; 
    }

    AVCodecContext* c = avcodec_alloc_context3(codec);
    c->width = width;
    c->height = height;
    c->time_base = { 1, 60 };
    c->framerate = { 60, 1 };
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    
    av_opt_set(c->priv_data, "preset", "ultrafast", 0);
    av_opt_set(c->priv_data, "tune", "zerolatency", 0);

    if (avcodec_open2(c, codec, NULL) < 0) {
        std::cout << "[REMOTE ERRO] Nao foi possivel abrir o codec " << codec->name << ". O formato de pixel YUV420P pode ser incompativel com ele." << std::endl; 
        return;
    }

    AVFrame* frame = av_frame_alloc();
    frame->format = c->pix_fmt;
    frame->width = c->width;
    frame->height = c->height;
    av_frame_get_buffer(frame, 0);

    AVPacket* pkt = av_packet_alloc();

    SwsContext* sws_ctx = sws_getContext(width, height, AV_PIX_FMT_BGRA,
                                         width, height, AV_PIX_FMT_YUV420P,
                                         SWS_FAST_BILINEAR, NULL, NULL, NULL);

    std::ofstream h264File("stream.h264", std::ios::binary);
    if (!h264File.is_open()) {
        std::cout << "[REMOTE ERRO] Nao foi possivel criar stream.h264" << std::endl;
    }

    if (c->extradata_size > 0) {
        std::cout << "[REMOTE] Enviando Cabecalho Global FFmpeg (SPS/PPS), Tamanho: " << c->extradata_size << " bytes." << std::endl;
        webrtc_pipeline::SendVideoPacket(c->extradata, c->extradata_size);
        if (h264File.is_open()) {
            h264File.write(reinterpret_cast<const char*>(c->extradata), c->extradata_size);
            h264File.flush();
        }
    }

    unsigned long long frameEnviadoId = 0;

    while (true) {
        if (!webrtc_conectado) { Sleep(50); continue; }

        IDXGIResource* pDesktopResource = nullptr;
        DXGI_OUTDUPL_FRAME_INFO FrameInfo;
        HRESULT hrCapture = pDeskDupl ? pDeskDupl->AcquireNextFrame(16, &FrameInfo, &pDesktopResource) : DXGI_ERROR_ACCESS_LOST;

        if (SUCCEEDED(hrCapture)) {
            ID3D11Texture2D* pAcquired = nullptr;
            pDesktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&pAcquired);
            pContext->CopyResource(pStagingTexture, pAcquired);
            pAcquired->Release(); pDesktopResource->Release(); pDeskDupl->ReleaseFrame();
            
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(pContext->Map(pStagingTexture, 0, D3D11_MAP_READ, 0, &mapped))) {
                const uint8_t* src[1] = { reinterpret_cast<const uint8_t*>(mapped.pData) };
                int src_linesize[1] = { static_cast<int>(mapped.RowPitch) };
                
                sws_scale(sws_ctx, src, src_linesize, 0, height, frame->data, frame->linesize);
                pContext->Unmap(pStagingTexture, 0);
                
                frame->pts = frameEnviadoId++;
                
                if (avcodec_send_frame(c, frame) == 0) {
                    while (avcodec_receive_packet(c, pkt) == 0) {
                        std::cout << "[REMOTE] Encodado FFmpeg H.264 Frame #" << frameEnviadoId << " | Tamanho: " << pkt->size << " bytes." << std::endl;
                        webrtc_pipeline::SendVideoPacket(pkt->data, pkt->size);
                        
                        if (h264File.is_open()) {
                            h264File.write(reinterpret_cast<const char*>(pkt->data), pkt->size);
                            h264File.flush();
                        }
                        av_packet_unref(pkt);
                    }
                }
            }
        } 
        else if (hrCapture == DXGI_ERROR_ACCESS_LOST) {
            std::cout << "[REMOTE ERRO] Acesso a tela perdido. Tentando religar DXGI..." << std::endl;
            if (pDeskDupl) { pDeskDupl->Release(); pDeskDupl = nullptr; }
            HRESULT hrRecover = pDxgiOutput1->DuplicateOutput(pDevice, &pDeskDupl);
            if (FAILED(hrRecover)) { Sleep(200); } 
            else { std::cout << "[REMOTE] DXGI recuperado com sucesso!" << std::endl; }
        }
        else if (hrCapture != DXGI_ERROR_WAIT_TIMEOUT) {
            Sleep(16);
        }
    }

    if (h264File.is_open()) h264File.close();
    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    sws_freeContext(sws_ctx);
    pStagingTexture->Release();
    pContext->Release();
    pDevice->Release();
}

int main() {
    std::cout << ">>> REMOTE NOOB HOST (FFMPEG + TELEMETRIA ATIVA) <<<" << std::endl;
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