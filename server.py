import asyncio
import json
import random
import websockets

# Armazena os clientes controlados ativos: { "id_9_digitos": websocket }
hosts = {}
# Armazena os pares ativos: { websocket_origem: websocket_destino }
pares = {}

async def handler(websocket):
    client_id = None
    role = None

    try:
        async for message in websocket:
            dados = json.loads(message)
            tipo = dados.get("type")

            # 1. Registro do PC que será controlado (C++)
            if tipo == "register_host":
                client_id = str(random.randint(100000000, 999999999))
                role = "host"
                hosts[client_id] = websocket
                print(f"[SERVIDOR] PC Secundario registrado! ID atribuido: {client_id}")
                await websocket.send(json.dumps({"type": "handshake", "id": client_id}))

            # 2. Conexão do PC Controlador solicitando pareamento por ID
            elif tipo == "connect":
                role = "viewer"
                target_id = str(dados.get("target_id", "")).strip()
                
                if target_id in hosts:
                    target_ws = hosts[target_id]
                    pares[websocket] = target_ws
                    pares[target_ws] = websocket
                    print(f"[SERVIDOR] Sucesso: Controlador conectado ao ID {target_id}!")
                    await websocket.send(json.dumps({"type": "connect_success", "target_id": target_id}))
                    await target_ws.send(json.dumps({"type": "connected_by_viewer"}))
                else:
                    await websocket.send(json.dumps({"type": "connect_error", "reason": "ID nao encontrado"}))

            # 3. Ponte de mensagens/comandos entre os dois computadores
            elif tipo == "data":
                if websocket in pares:
                    destino = pares[websocket]
                    await destino.send(json.dumps({"type": "data", "payload": dados.get("payload")}))

    except websockets.exceptions.ConnectionClosed:
        pass
    finally:
        # Limpeza caso alguém desconecte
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
    print(">>> Servidor de Sinalizacao e Roteamento <<<")
    print("Escutando em 0.0.0.0:9314...")
    async with websockets.serve(handler, "0.0.0.0", 9314):
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())