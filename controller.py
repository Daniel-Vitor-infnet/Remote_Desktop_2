import asyncio
import json
import websockets
import cv2
import numpy as np

# Tarefa 1: Fica escutando a rede para exibir o Vídeo

async def receive_loop(ws):
    while True:
        try:
            msg = await ws.recv()
            
            if isinstance(msg, bytes):
                nparr = np.frombuffer(msg, np.uint8)
                frame = cv2.imdecode(nparr, cv2.IMREAD_COLOR)
                
                if frame is not None:
                    # CORREÇÃO: Removemos o cv2.resize! 
                    # Agora a imagem é mostrada na resolução real e com a qualidade original (sem embaçar).
                    cv2.imshow("Remote Noob - Visualizador", frame)
                    cv2.waitKey(1) 
            else:
                print(f"\n[SISTEMA]: {msg}")
        except websockets.exceptions.ConnectionClosed:
            print("\n[AVISO] Conexão encerrada.")
            cv2.destroyAllWindows()
            break

# Tarefa 2: Fica lendo o que você digita no terminal
async def input_loop(ws):
    while True:
        entrada = await asyncio.to_thread(input, "")
        entrada = entrada.strip()
        if not entrada: continue
        if entrada.lower() == "sair":
            break
        
        partes = entrada.split()
        cmd = partes[0].lower()
        if cmd == "mover" and len(partes) >= 3:
            payload = {"action": "mouse_move", "x": int(partes[1]), "y": int(partes[2])}
        elif cmd == "clique":
            payload = {"action": "mouse_click"}
        else:
            payload = entrada

        await ws.send(json.dumps({"type": "data", "payload": payload}))

async def main():
    url = "ws://127.0.0.1:9314"
    print(">>> REMOTE NOOB - PAINEL DO CONTROLADOR <<<")
    target_id = input("Digite o ID do PC: ").strip()

    try:
        async with websockets.connect(url, max_size=10_000_000) as ws:
            await ws.send(json.dumps({"type": "connect", "target_id": target_id}))
            resposta_raw = await ws.recv()
            resposta = json.loads(resposta_raw)
            
            if resposta.get("type") == "connect_success":
                print(f"\n[SUCESSO] Conectado! A janela de video vai abrir...")
                print("Digite os comandos aqui (ex: 'mover 100 100' ou 'clique').")
                
                # Executa as duas tarefas ao mesmo tempo
                task_video = asyncio.create_task(receive_loop(ws))
                task_input = asyncio.create_task(input_loop(ws))
                
                # Aguarda você digitar 'sair' ou a conexão cair
                await asyncio.wait([task_video, task_input], return_when=asyncio.FIRST_COMPLETED)
    except Exception as e:
        print(f"[ERRO DE CONEXAO] {e}")
    finally:
        cv2.destroyAllWindows()

if __name__ == "__main__":
    asyncio.run(main())