import asyncio
import json
import websockets

async def main():
    # Conecta localmente no seu próprio servidor
    url = "ws://127.0.0.1:9314"
    print(">>> REMOTE NOOB - PAINEL DO CONTROLADOR <<<")
    
    target_id = input("Digite o ID de 9 digitos do PC que deseja controlar: ").strip()

    try:
        async with websockets.connect(url) as ws:
            # Pede para parear com o ID fornecido
            await ws.send(json.dumps({"type": "connect", "target_id": target_id}))
            
            resposta_raw = await ws.recv()
            resposta = json.loads(resposta_raw)
            
            if resposta.get("type") == "connect_success":
                print(f"\n[SUCESSO] Pareado com o PC Remoto (ID: {target_id})!")
                print("Digite qualquer mensagem/comando e aperte Enter para enviar ao PC Secundario (ou 'sair'):\n")
                
                while True:
                    texto = input("Comando > ")
                    if texto.lower() == "sair":
                        break
                    
                    # Envia a mensagem através do servidor para o C++
                    await ws.send(json.dumps({"type": "data", "payload": texto}))
            else:
                print(f"\n[FALHA] Nao foi possivel conectar: {resposta.get('reason')}")

    except Exception as e:
        print(f"[ERRO DE CONEXAO] {e}")

if __name__ == "__main__":
    asyncio.run(main())