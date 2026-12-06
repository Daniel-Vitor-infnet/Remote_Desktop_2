import asyncio
import json
import websockets

# hosts[pin] = {"ws": websocket, "id": pin, "pc_name": ..., "user_name": ..., "resolution": ..., "ip": ...}
hosts = {}
# viewers[websocket] = target_pin
viewers = {}

def build_hosts_list():
    busy_ids = set(viewers.values())
    result = []
    for pin, info in hosts.items():
        result.append({
            "id": pin,
            "pc_name": info.get("pc_name", "Desconhecido"),
            "user_name": info.get("user_name", ""),
            "resolution": info.get("resolution", ""),
            "ip": info.get("ip", ""),
            "busy": pin in busy_ids,
        })
    result.sort(key=lambda x: (x["pc_name"].lower(), x["id"]))
    return result

async def handler(websocket):
    remote_ip = websocket.remote_address[0] if websocket.remote_address else "?"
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
                    pc_name = str(data.get("pc_name", "PC")).strip() or "PC"
                    user_name = str(data.get("user_name", "")).strip()
                    resolution = str(data.get("resolution", "")).strip()

                    hosts[client_id] = {
                        "ws": websocket,
                        "id": client_id,
                        "pc_name": pc_name,
                        "user_name": user_name,
                        "resolution": resolution,
                        "ip": remote_ip,
                    }

                    print(f"\n==========================================")
                    print(f" [SERVER] HOST ONLINE: {client_id} | {pc_name} ({user_name}) | {resolution} | {remote_ip}")
                    print(f"==========================================\n")

                    await websocket.send(json.dumps({"type": "handshake", "id": client_id}))

                elif tipo == "list_hosts":
                    lista = build_hosts_list()
                    await websocket.send(json.dumps({"type": "hosts_list", "hosts": lista}))

                elif tipo == "connect":
                    target_id = str(data.get("target_id", "")).strip()
                    if target_id in hosts:
                        # Se este admin ja estava conectado em outro host, desconecta o anterior
                        prev_id = viewers.get(websocket)
                        if prev_id and prev_id != target_id and prev_id in hosts:
                            try:
                                await hosts[prev_id]["ws"].send(json.dumps({"type": "peer_disconnected"}))
                            except Exception:
                                pass
                        viewers[websocket] = target_id
                        print(f"[SERVER] Administrador ({remote_ip}) conectou ao Host {target_id} ({hosts[target_id]['pc_name']})")
                        await websocket.send(json.dumps({"type": "connect_success"}))
                        await hosts[target_id]["ws"].send(json.dumps({"type": "connected_by_viewer"}))
                    else:
                        print(f"[SERVER] Administrador tentou conectar a um Host offline: {target_id}")
                        await websocket.send(json.dumps({"type": "error", "msg": "Host offline."}))

                elif tipo == "disconnect":
                    prev_id = viewers.pop(websocket, None)
                    if prev_id and prev_id in hosts:
                        print(f"[SERVER] Administrador ({remote_ip}) desconectou do Host {prev_id}.")
                        try:
                            await hosts[prev_id]["ws"].send(json.dumps({"type": "peer_disconnected"}))
                        except Exception:
                            pass
                    await websocket.send(json.dumps({"type": "disconnected"}))

                elif tipo in ["offer", "answer", "candidate"]:
                    target_id = viewers.get(websocket)
                    if target_id and target_id in hosts:
                        await hosts[target_id]["ws"].send(message)
                    else:
                        for viewer_ws, v_target_id in list(viewers.items()):
                            h = hosts.get(v_target_id)
                            if h and h["ws"] == websocket:
                                await viewer_ws.send(message)
                                break
            except Exception as e:
                print(f"[SERVER] Erro ao processar mensagem JSON: {e}")

    except websockets.exceptions.ConnectionClosed:
        pass
    finally:
        print(f"[SERVER] Conexao encerrada: {websocket.remote_address}")
        if websocket in viewers:
            target_id = viewers.get(websocket)
            if target_id in hosts:
                try:
                    print(f"[SERVER] Avisando Host {target_id} sobre desconexao do Admin.")
                    asyncio.create_task(hosts[target_id]["ws"].send(json.dumps({"type": "peer_disconnected"})))
                except Exception:
                    pass
            del viewers[websocket]

        if client_id and client_id in hosts and hosts[client_id]["ws"] == websocket:
            del hosts[client_id]
            print(f"[SERVER] Host {client_id} desconectou e foi removido.")

async def main():
    print(">>> REMOTE NOOB - SERVIDOR DE SINALIZACAO v2 (LISTA DE DISPOSITIVOS ATIVA) <<<")
    async with websockets.serve(handler, "0.0.0.0", 9314, max_size=20_000_000):
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())
