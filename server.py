import asyncio
import json
import websockets

hosts = {}     
viewers = {}   

async def handler(websocket):
    print(f"[SERVIDOR] Nova conexao: {websocket.remote_address}")
    try:
        async for message in websocket:
            if isinstance(message, bytes): 
                continue # O Servidor não roteia mais vídeo binário!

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
                        print(f"[SERVIDOR] Admin conectou ao Host {target_id}")
                        await websocket.send(json.dumps({"type": "connect_success"}))
                        await hosts[target_id].send(json.dumps({"type": "connected_by_viewer"}))
                    else:
                        await websocket.send(json.dumps({"type": "error", "msg": "Host offline."}))
                        
                # Roteamento dos convites WebRTC (SDP / ICE Candidates)
                elif tipo in ["offer", "answer", "candidate"]:
                    target_id = viewers.get(websocket)
                    if target_id and target_id in hosts: 
                        await hosts[target_id].send(message) # Admin -> Host
                    else:
                        for viewer_ws, v_target_id in viewers.items():
                            if hosts.get(v_target_id) == websocket:
                                await viewer_ws.send(message) # Host -> Admin
                                break
            except Exception:
                pass

    except websockets.exceptions.ConnectionClosed:
        pass
    finally:
        print(f"[SERVIDOR] Conexao encerrada: {websocket.remote_address}")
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
    print(">>> REMOTE NOOB - SERVIDOR DE SINALIZACAO WEBRTC <<<")
    async with websockets.serve(handler, "0.0.0.0", 9314):
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())