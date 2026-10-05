import asyncio
import json
import websockets
import cv2
import av

async def receive_loop(ws):
    cv2.namedWindow("Remote Noob - True 1080p", cv2.WINDOW_NORMAL)
    codec = av.CodecContext.create('h264', 'r')
    
    # Desativa buffers internos do FFmpeg
    codec.thread_count = 1
    codec.flags |= getattr(av.codec.context.Flags, 'LOW_DELAY', 8)

    print("\n[DEBUG] Motor Visual Ativado. Sincronizacao de Delay Zero operando...")

    while True:
        try:
            # 1. Espera que chegue pelo menos um pacote de vídeo
            msg = await asyncio.wait_for(ws.recv(), timeout=0.033)
            
            if isinstance(msg, bytes):
                pacotes = [msg]
                
                # 2. O SUGADOR DE FILA: Lê todos os pacotes que estão "presos" no cabo da rede
                # Isto destrói o delay de 4 segundos imediatamente.
                try:
                    while True:
                        extra_msg = await asyncio.wait_for(ws.recv(), timeout=0.0001)
                        if isinstance(extra_msg, bytes):
                            pacotes.append(extra_msg)
                except asyncio.TimeoutError:
                    pass # Fila esvaziada!
                
                ultimo_frame = None
                
                # 3. Decodifica tudo mas guarda apenas a imagem mais recente
                for p in pacotes:
                    try:
                        for packet in codec.parse(p):
                            for frame in codec.decode(packet):
                                ultimo_frame = frame
                    except Exception:
                        pass
                
                # 4. Desenha apenas o fotograma do tempo real
                if ultimo_frame is not None:
                    img = ultimo_frame.to_ndarray(format='bgr24')
                    cv2.imshow("Remote Noob - True 1080p", img)
                    
            else:
                try:
                    data = json.loads(msg)
                    if data.get("type") == "host_log":
                        print(f"[HOST C++] {data.get('msg')}")
                except:
                    pass

        except asyncio.TimeoutError:
            pass 
        except Exception:
            break
            
        if cv2.waitKey(1) & 0xFF == 27: # ESC para sair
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
    print(">>> REMOTE NOOB - CONTROLLER (ZERO DELAY) <<<")
    target_id = input("ID do PC: ").strip()

    try:
        async with websockets.connect("ws://127.0.0.1:9314", max_size=20_000_000) as ws:
            await ws.send(json.dumps({"type": "connect", "target_id": target_id}))
            resp = json.loads(await ws.recv())
            
            if resp.get("type") == "connect_success":
                print(f"[SUCESSO] Pareado! Puxando o fluxo do ecrã...")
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