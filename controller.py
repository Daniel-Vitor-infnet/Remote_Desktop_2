import sys
import asyncio
import json
import threading
import av
import websockets
import ctypes
from PyQt6.QtWidgets import QApplication, QLabel, QMainWindow, QVBoxLayout, QWidget
from PyQt6.QtGui import QImage, QPixmap
from PyQt6.QtCore import pyqtSignal, QObject, Qt

# =======================================================
# MÁGICA 1: DPI AWARENESS
# Previne que o Windows embaçe e diminua a resolução
# =======================================================
try:
    ctypes.windll.shcore.SetProcessDpiAwareness(2)
except Exception:
    pass

class VideoSignaler(QObject):
    frame_received = pyqtSignal(QImage)

class RemoteNoobClient(QMainWindow):
    def __init__(self, target_id):
        super().__init__()
        self.setWindowTitle("Remote Noob - True 1080p 60FPS")
        self.resize(1280, 720)
        
        self.video_label = QLabel("Conectando ao Host...")
        self.video_label.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.video_label.setStyleSheet("background-color: black; color: white; font-size: 16px;")
        self.video_label.setScaledContents(False) 
        
        central_widget = QWidget()
        layout = QVBoxLayout(central_widget)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.addWidget(self.video_label)
        self.setCentralWidget(central_widget)

        self.target_id = target_id
        self.signaler = VideoSignaler()
        self.signaler.frame_received.connect(self.update_image)
        
        self.network_thread = threading.Thread(target=self.start_network, daemon=True)
        self.network_thread.start()

    def update_image(self, q_img):
        pixmap = QPixmap.fromImage(q_img)
        scaled_pixmap = pixmap.scaled(
            self.video_label.size(), 
            Qt.AspectRatioMode.KeepAspectRatio, 
            Qt.TransformationMode.SmoothTransformation
        )
        self.video_label.setPixmap(scaled_pixmap)

    def start_network(self):
        asyncio.run(self.network_loop())

    async def network_loop(self):
        try:
            async with websockets.connect("ws://127.0.0.1:9314", max_size=20_000_000) as ws:
                await ws.send(json.dumps({"type": "connect", "target_id": self.target_id}))
                resp = json.loads(await ws.recv())
                
                if resp.get("type") == "connect_success":
                    print("[SUCESSO] Pareado! Extraindo video...")
                    await self.receive_video(ws)
                else:
                    print(f"[ERRO] {resp}")
        except Exception as e:
            print(f"[ERRO DE REDE] {e}")

    async def receive_video(self, ws):
        # MÁGICA 2: PyAV Low Latency Decoder Config
        codec = av.CodecContext.create('h264', 'r')
        codec.thread_count = 1
        codec.flags |= getattr(av.codec.context.Flags, 'LOW_DELAY', 8)
        if hasattr(av.codec.context.Flags2, 'FAST'):
            codec.flags2 |= getattr(av.codec.context.Flags2, 'FAST', 1)

        while True:
            try:
                msg = await ws.recv()
                
                if isinstance(msg, bytes):
                    pacotes = [msg]
                    
                    # =======================================================
                    # MÁGICA 3: DRENO DE FILA DO WEBSOCKET
                    # O timeout baixo purga o buffer do SO, garantindo 0 delay
                    # =======================================================
                    while True:
                        try:
                            extra = await asyncio.wait_for(ws.recv(), timeout=0.001)
                            if isinstance(extra, bytes):
                                pacotes.append(extra)
                            else:
                                self.processar_texto(extra)
                        except asyncio.TimeoutError:
                            break 
                    
                    ultimo_frame = None
                    for p in pacotes:
                        try:
                            for packet in codec.parse(p):
                                for frame in codec.decode(packet):
                                    ultimo_frame = frame
                        except Exception:
                            pass
                    
                    if ultimo_frame is not None:
                        img_array = ultimo_frame.to_ndarray(format='rgb24')
                        height, width, ch = img_array.shape
                        bytes_per_line = ch * width
                        q_img = QImage(img_array.data, width, height, bytes_per_line, QImage.Format.Format_RGB888)
                        self.signaler.frame_received.emit(q_img.copy())
                
                else:
                    self.processar_texto(msg)
                    
            except websockets.exceptions.ConnectionClosed:
                print("[AVISO] Conexão encerrada pelo Host.")
                break
            except Exception as e:
                print(f"[FALHA CRITICA NO DECODER] {e}")
                break

    def processar_texto(self, msg):
        try:
            data = json.loads(msg)
            if data.get("type") == "host_log":
                print(f"[HOST C++] {data.get('msg')}")
        except:
            pass

if __name__ == "__main__":
    print(">>> REMOTE NOOB - CONTROLLER (0 DELAY) <<<")
    target = input("ID do PC: ").strip()
    
    app = QApplication(sys.argv)
    window = RemoteNoobClient(target)
    window.show()
    sys.exit(app.exec())