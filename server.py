import asyncio
import json
import websockets

hosts = {}
pares = {}

async def handler(websocket):
    client_id = None
    role = None

    try:
        async for message in websocket:
            dados = json.loads(message)
            tipo = dados.get("type")

            # 1. Registro do PC que será controlado
            if tipo == "register_host":
                tentativa_id = str(dados.get("hardware_id", "")).strip()
                
                # PROTEÇÃO 1: Tem de ter exatamente 9 dígitos numéricos
                if not (tentativa_id.isdigit() and len(tentativa_id) == 9):
                    await websocket.send(json.dumps({"type": "error", "reason": "ID invalido. Deve conter 9 numeros."}))
                    continue

                # PROTEÇÃO 2: Evita duplicidade (alguém a tentar roubar o ID)
                if tentativa_id in hosts and hosts[tentativa_id] != websocket:
                    await websocket.send(json.dumps({"type": "error", "reason": "Este ID ja esta online em outra maquina!"}))
                    continue
                
                client_id = tentativa_id
                role = "host"
                hosts[client_id] = websocket
                print(f"[SERVIDOR] PC Secundario registrado! ID FIXO: {client_id}")
                
                # Confirma o handshake para a máquina
                await websocket.send(json.dumps({"type": "handshake", "id": client_id}))

            # 2. Conexão do Controlador
            elif tipo == "connect":
                role = "viewer"
                target_id = str(dados.get("target_id", "")).strip()
                
                if target_id in hosts:
                    target_ws = hosts[target_id]
                    pares[websocket] = target_ws
                    pares[target_ws] = websocket
                    print(f"[SERVIDOR] Sucesso: Controlador pareado ao ID {target_id}!")
                    await websocket.send(json.dumps({"type": "connect_success", "target_id": target_id}))
                    await target_ws.send(json.dumps({"type": "connected_by_viewer"}))
                else:
                    await websocket.send(json.dumps({"type": "connect_error", "reason": "ID nao encontrado ou maquina offline"}))

            # 3. Roteamento de comandos
            elif tipo == "data":
                if websocket in pares:
                    destino = pares[websocket]
                    await destino.send(json.dumps({"type": "data", "payload": dados.get("payload")}))

    except websockets.exceptions.ConnectionClosed:
        pass
    finally:
        # Limpeza quando alguém desconecta
        if role == "host" and client_id in hosts:
            del hosts[client_id]
            print(f"[SERVIDOR] PC Secundario (ID: {client_id}) desconectou.")
        
        if websocket in pares:
            par = pares.pop(websocket, None)
            if par in pares:
                del pares[par]
                try:
                    await par.send(json.dumps({"type": "peer_disconnected"}))
                except:
                    pass

async def main():
    print(">>> Servidor de Sinalizacao (Com ID Fixo por Hardware) <<<")
    print("Escutando em 0.0.0.0:9314...")
    async with websockets.serve(handler, "0.0.0.0", 9314):
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())