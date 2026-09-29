import asyncio
import json
import websockets

async def main():
    url = "ws://127.0.0.1:9314"
    print(">>> REMOTE NOOB - PAINEL DO CONTROLADOR <<<")
    
    target_id = input("Digite o ID de 9 digitos do PC que deseja controlar: ").strip()

    try:
        # Aumentamos a tolerância do timeout para garantir estabilidade
        async with websockets.connect(url, ping_interval=20, ping_timeout=60) as ws:
            await ws.send(json.dumps({"type": "connect", "target_id": target_id}))
            
            resposta_raw = await ws.recv()
            resposta = json.loads(resposta_raw)
            
            if resposta.get("type") == "connect_success":
                print(f"\n[SUCESSO] Pareado com o PC Remoto (ID: {target_id})!")
                print("-------------------------------------------------------")
                print("COMANDOS DISPONIVEIS:")
                print("  mover X Y   -> Ex: mover 500 300 (move o cursor no PC secundario)")
                print("  clique      -> Executa um clique com botao esquerdo")
                print("  texto MSG   -> Ex: texto Ola mundo (envia mensagem de texto)")
                print("  sair        -> Encerra o controlador")
                print("-------------------------------------------------------\n")
                
                while True:
                    # CORREÇÃO: O input agora roda em uma "thread" separada. 
                    # Isso impede que a rede congele enquanto você pensa no comando!
                    entrada = await asyncio.to_thread(input, "Comando > ")
                    entrada = entrada.strip()
                    
                    if not entrada:
                        continue
                    if entrada.lower() == "sair":
                        break
                    
                    partes = entrada.split()
                    cmd = partes[0].lower()

                    if cmd == "mover" and len(partes) >= 3:
                        try:
                            x = int(partes[1])
                            y = int(partes[2])
                            payload = {"action": "mouse_move", "x": x, "y": y}
                        except ValueError:
                            print("[ERRO] Coordenadas invalidas. Use numeros inteiros.")
                            continue
                    elif cmd == "clique":
                        payload = {"action": "mouse_click"}
                    elif cmd == "texto" and len(partes) >= 2:
                        payload = " ".join(partes[1:])
                    else:
                        payload = entrada

                    # Envia a carga estruturada para o C++
                    await ws.send(json.dumps({"type": "data", "payload": payload}))
            else:
                print(f"\n[FALHA] Nao foi possivel conectar: {resposta.get('reason')}")

    except Exception as e:
        print(f"[ERRO DE CONEXAO] {e}")

if __name__ == "__main__":
    asyncio.run(main())