import asyncio
import json
import websockets

# Armazena as conexões ativas
hosts = {}     # hardware_id -> websocket
viewers = {}   # websocket -> hardware_id do host que está assistindo

async def handler(websocket):
    print(f"[SERVIDOR] Nova conexao estabelecida: {websocket.remote_address}")
    
    try:
        async for message in websocket:
            # Se for DADOS BINÁRIOS (Vídeo H.264 vindo do C++)
            if isinstance(message, bytes):
                # Roteia do Host para o Viewer
                for viewer_ws, target_host_id in list(viewers.items()):
                    if hosts.get(target_host_id) == websocket:
                        try:
                            await viewer_ws.send(message)
                        except:
                            pass
                continue

            # Se for TEXTO (JSON de controle)
            try:
                data = json.loads(message)
                tipo = data.get("type")
                
                if tipo == "register_host":
                    hw_id = data.get("hardware_id")
                    hosts[hw_id] = websocket
                    print(f"[SERVIDOR] Host registrado! ID: {hw_id}")
                    await websocket.send(json.dumps({"type": "handshake", "id": hw_id}))
                    
                elif tipo == "connect":
                    target_id = data.get("target_id")
                    if target_id in hosts:
                        viewers[websocket] = target_id
                        print(f"[SERVIDOR] Viewer {websocket.remote_address} conectou ao Host {target_id}")
                        await websocket.send(json.dumps({"type": "connect_success"}))
                        # Avisa o Host que alguém conectou
                        await hosts[target_id].send(json.dumps({"type": "connected_by_viewer"}))
                    else:
                        await websocket.send(json.dumps({"type": "error", "msg": "Host offline."}))
                        
                elif tipo == "data":
                    # Roteia comandos de Mouse do Viewer para o Host
                    target_id = viewers.get(websocket)
                    if target_id and target_id in hosts:
                        await hosts[target_id].send(json.dumps({
                            "type": "data",
                            "payload": data.get("payload")
                        }))
            except Exception as e:
                print(f"[SERVIDOR ERRO JSON] {e} | Msg: {message}")

    except websockets.exceptions.ConnectionClosed:
        pass
    finally:
        print(f"[SERVIDOR] Conexao encerrada: {websocket.remote_address}")
        # Limpeza
        if websocket in viewers:
            target_id = viewers.get(websocket)
            if target_id in hosts:
                try:
                    asyncio.create_task(hosts[target_id].send(json.dumps({"type": "peer_disconnected"})))
                except:
                    pass
            del viewers[websocket]
            
        for hw_id, ws in list(hosts.items()):
            if ws == websocket:
                del hosts[hw_id]

async def main():
    print(">>> REMOTE NOOB - SERVIDOR DE SINALIZACAO (MODO DEBUG) <<<")
    print("Iniciando na porta 9314...")
    async with websockets.serve(handler, "0.0.0.0", 9314, max_size=20_000_000):
        await asyncio.Future()  # Roda para sempre

if __name__ == "__main__":
    asyncio.run(main())