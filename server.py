import asyncio
import json
import websockets

hosts = {}     
viewers = {}   

async def handler(websocket):
    print(f"[SERVER] Nova conexao estabelecida: {websocket.remote_address}")
    client_id = None
    
    try:
        async for message in websocket:
            if isinstance(message, bytes):
                continue

            try:
                data = json.loads(message)
                tipo = data.get("type")
                
                if tipo == "register_host":
                    tentativa_id = str(data.get("hardware_id", "")).strip()
                    
                    if not (tentativa_id.isdigit() and len(tentativa_id) == 9):
                        print(f"[SERVER] Tentativa de registro falhou. ID invalido de: {websocket.remote_address}")
                        await websocket.send(json.dumps({"type": "error", "msg": "ID invalido."}))
                        continue
                        
                    client_id = tentativa_id
                    hosts[client_id] = websocket
                    
                    print(f"\n==========================================")
                    print(f" [SERVER] PIN DO HOST REGISTRADO: {client_id}")
                    print(f"==========================================\n")
                    
                    await websocket.send(json.dumps({"type": "handshake", "id": client_id}))
                    
                elif tipo == "connect":
                    target_id = str(data.get("target_id", "")).strip()
                    if target_id in hosts:
                        viewers[websocket] = target_id
                        print(f"[SERVER] Administrador conectou ao Host {target_id}")
                        await websocket.send(json.dumps({"type": "connect_success"}))
                        await hosts[target_id].send(json.dumps({"type": "connected_by_viewer"}))
                    else:
                        print(f"[SERVER] Administrador tentou conectar a um Host offline: {target_id}")
                        await websocket.send(json.dumps({"type": "error", "msg": "Host offline."}))
                        
                elif tipo in ["offer", "answer", "candidate"]:
                    target_id = viewers.get(websocket)
                    if target_id and target_id in hosts:
                        print(f"[SERVER] Repassando sinalizacao SDP/ICE ({tipo}) do [ADMIN] para o [REMOTE]")
                        await hosts[target_id].send(message)
                    else:
                        for viewer_ws, v_target_id in list(viewers.items()):
                            if hosts.get(v_target_id) == websocket:
                                print(f"[SERVER] Repassando sinalizacao SDP/ICE ({tipo}) do [REMOTE] para o [ADMIN]")
                                await viewer_ws.send(message)
                                break
            except Exception as e:
                print(f"[SERVER] Erro ao processar mensagem JSON: {e}")
                pass

    except websockets.exceptions.ConnectionClosed:
        pass
    finally:
        print(f"[SERVER] Conexao encerrada: {websocket.remote_address}")
        if websocket in viewers:
            target_id = viewers.get(websocket)
            if target_id in hosts:
                try:
                    print(f"[SERVER] Avisando Host {target_id} sobre desconexao do Admin.")
                    asyncio.create_task(hosts[target_id].send(json.dumps({"type": "peer_disconnected"})))
                except:
                    pass
            del viewers[websocket]
            
        if client_id and client_id in hosts and hosts[client_id] == websocket:
            del hosts[client_id]
            print(f"[SERVER] Host {client_id} desconectou e foi removido.")

async def main():
    print(">>> REMOTE NOOB - SERVIDOR WEBRTC (TELEMETRIA ATIVA) <<<")
    async with websockets.serve(handler, "0.0.0.0", 9314, max_size=20_000_000):
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())