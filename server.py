import asyncio
import random
import json
import websockets

async def handler(websocket):
    # Gera o ID único de 9 dígitos do Remote Noob
    client_id = str(random.randint(100000000, 999999999))
    print(f"[SERVIDOR] PC Secundario conectou! ID atribuido: {client_id}")
    
    # Envia o ID para o PC Secundário no exato segundo em que ele conecta
    mensagem = json.dumps({"type": "handshake", "id": client_id})
    await websocket.send(mensagem)

    try:
        # Fica escutando se o cliente manda algo
        async for message in websocket:
            print(f"[CLIENTE {client_id}]: {message}")
    except websockets.exceptions.ConnectionClosed:
        print(f"[SERVIDOR] Cliente {client_id} desconectou.")

async def main():
    print(">>> Servidor de Sinalizacao (Python) <<<")
    print("Rodando no IP 0.0.0.0 (escutando toda a rede local) | Porta: 9314")
    print("Aguardando conexao do PC Secundario...")
    
    # O "0.0.0.0" permite que qualquer PC da sua rede local se conecte a ele
    async with websockets.serve(handler, "0.0.0.0", 9314):
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())