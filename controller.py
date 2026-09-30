import asyncio
import json
import websockets
import cv2
import av
import os

async def receive_loop(ws):
    cv2.namedWindow("Remote Noob", cv2.WINDOW_NORMAL)
    codec = av.CodecContext.create('h264', 'r')
    
    print("\n[DEBUG PYTHON] Motor PyAV pronto. Aguardando pacotes de video...")
    pacotes_recebidos = 0
    frames_desenhados = 0

    while True:
        try:
            msg = await asyncio.wait_for(ws.recv(), timeout=0.05)
            
            if isinstance(msg, bytes):
                pacotes_recebidos += 1
                
                # DEPURAÇÃO EXTREMA: Imprime a assinatura em HEX dos 3 primeiros pacotes
                if pacotes_recebidos <= 3:
                    hex_signature = msg[:8].hex().upper()
                    print(f"[REDE] Pacote {pacotes_recebidos} recebido: {len(msg)} bytes | Hex Inicial: {hex_signature}")
                    if not hex_signature.startswith("00000001"):
                        print(f"       -> ALERTA: Nao comeca com 00 00 00 01 (Annex B)! A biblioteca AV pode rejeitar.")

                try:
                    for packet in codec.parse(msg):
                        for frame in codec.decode(packet):
                            frames_desenhados += 1
                            if frames_desenhados == 1:
                                print(f"\n>>> [VITORIA] Primeiro frame de video decodificado e desenhado! <<<\n")
                            
                            img = frame.to_ndarray(format='bgr24')
                            cv2.imshow("Remote Noob", img)
                except Exception as e:
                    print(f"[ERRO PyAV] Falha ao decodificar pacote {pacotes_recebidos}: {e}")
            else:
                try:
                    data = json.loads(msg)
                    if data.get("type") == "host_log":
                        print(f"[HOST C++] {data.get('msg')}")
                except:
                    print(f"[MENSAGEM] {msg}")

        except asyncio.TimeoutError:
            pass # Apenas mantém o loop do OpenCV responsivo
        except Exception as e:
            print(f"[CONEXAO FECHADA] {e}")
            break
            
        if cv2.waitKey(1) & 0xFF == 27: # ESC
            break
            
    cv2.destroyAllWindows()

async def input_loop(ws):
    while True:
        entrada = await asyncio.to_thread(input, "")
        if not entrada.strip(): continue
        if entrada.lower() == "sair": break
        
        partes = entrada.split()
        if partes[0].lower() == "mover" and len(partes) >= 3:
            payload = {"action": "mouse_move", "x": int(partes[1]), "y": int(partes[2])}
        elif partes[0].lower() == "clique":
            payload = {"action": "mouse_click"}
        else:
            payload = entrada.strip()
            
        await ws.send(json.dumps({"type": "data", "payload": payload}))

async def main():
    print(">>> REMOTE NOOB - CONTROLLER (INSPECAO HEXADECIMAL) <<<")
    target_id = input("ID do PC: ").strip()

    try:
        async with websockets.connect("ws://127.0.0.1:9314", max_size=20_000_000) as ws:
            await ws.send(json.dumps({"type": "connect", "target_id": target_id}))
            resp = json.loads(await ws.recv())
            
            if resp.get("type") == "connect_success":
                print(f"[SUCESSO] Pareado! Iniciando PyAV...")
                await asyncio.wait([
                    asyncio.create_task(receive_loop(ws)),
                    asyncio.create_task(input_loop(ws))
                ], return_when=asyncio.FIRST_COMPLETED)
            else:
                print(f"[ERRO] {resp}")
    except Exception as e:
        print(f"[ERRO CRITICO] {e}")

if __name__ == "__main__":
    asyncio.run(main())