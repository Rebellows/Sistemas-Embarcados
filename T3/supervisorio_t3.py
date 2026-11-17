import csv
import json
import os
import sys
import time
from datetime import datetime

import paho.mqtt.client as mqtt
from PyQt5.QtCore import QObject, QPointF, QRectF, Qt, QTimer, pyqtSignal
from PyQt5.QtGui import QBrush, QColor, QFont, QPainter, QPen, QPolygonF
from PyQt5.QtWidgets import (QApplication, QDoubleSpinBox, QFrame, QGridLayout,
                             QGroupBox, QHBoxLayout, QHeaderView, QLabel,
                             QMainWindow, QProgressBar, QPushButton, QSplitter,
                             QTableWidget, QTableWidgetItem, QVBoxLayout,
                             QWidget)

BROKER = "broker.emqx.io"
PORT = 1883
BASE = "PUCRS/T3/GRUPO_8"         

T_ESTADO = BASE + "/estado"
T_EVENTO = BASE + "/evento"
T_STATUS = BASE + "/status"
T_CONFIG = BASE + "/config"
T_CONFIG_ATUAL = BASE + "/config/atual"

CSV_FILE = "historico_t3.csv"

PHASE_TABLE = {
    "1T":  {"S1": "G", "S2": "R", "S3": "R"},
    "2T":  {"S1": "R", "S2": "G", "S3": "R"},
    "3T":  {"S1": "R", "S2": "R", "S3": "G"},
    "PED": {"S1": "R", "S2": "R", "S3": "R"},
}
NOMES = {"1T": "1º tempo", "2T": "2º tempo", "3T": "3º tempo", "PED": "Pedestre"}
ORDEM = ["1T", "2T", "3T", "PED"]
FISICOS = ("S4", "S5")


def cores_virtuais(fase, etapa, destino):
    base = PHASE_TABLE[fase]
    if etapa == "amarelo":
        alvo = PHASE_TABLE[destino]
        return {k: ("Y" if v == "G" and alvo[k] != "G" else v) for k, v in base.items()}
    return dict(base)


def verdes_da_fase(nome, s4, s5):
    v = [k for k, c in PHASE_TABLE[nome].items() if c == "G"]
    if s4 == "G":
        v.append("S4")
    if s5 == "G":
        v.append("S5")
    return sorted(v)


class MqttBridge(QObject):
    estado = pyqtSignal(dict)
    evento = pyqtSignal(dict)
    status = pyqtSignal(str)
    config = pyqtSignal(dict)
    conexao = pyqtSignal(bool)

    def __init__(self):
        super().__init__()
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2,
                                  client_id=f"supervisorio_T3_{os.getpid()}")
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message
        self.client.reconnect_delay_set(1, 10)
        self.conectado = False

    def start(self):
        self.client.connect_async(BROKER, PORT, keepalive=15)
        self.client.loop_start()

    def stop(self):
        self.client.loop_stop()
        self.client.disconnect()

    def publica_config(self, cfg):
        if not self.conectado:
            return False
        self.client.publish(T_CONFIG, json.dumps(cfg), qos=1)
        return True

    def _on_connect(self, client, userdata, flags, reason_code, properties):
        if reason_code.is_failure:
            return
        self.conectado = True
        client.subscribe([(T_ESTADO, 0), (T_EVENTO, 0), (T_STATUS, 1), (T_CONFIG_ATUAL, 1)])
        self.conexao.emit(True)

    def _on_disconnect(self, client, userdata, disconnect_flags, reason_code, properties):
        self.conectado = False
        self.conexao.emit(False)

    def _on_message(self, client, userdata, msg):
        try:
            txt = msg.payload.decode("utf-8", errors="replace")
            if msg.topic == T_STATUS:
                self.status.emit(txt.strip())
            elif msg.topic == T_ESTADO:
                self.estado.emit(json.loads(txt))
            elif msg.topic == T_EVENTO:
                self.evento.emit(json.loads(txt))
            elif msg.topic == T_CONFIG_ATUAL:
                self.config.emit(json.loads(txt))
        except (ValueError, KeyError):
            pass


class CruzamentoWidget(QWidget):
    COR = {
        "R": ("#ff3b30", "#3a1210"),
        "Y": ("#ffcc00", "#3a3000"),
        "G": ("#30d158", "#0f3a1d"),
    }
    POS = {"S1": (222, 130), "S2": (130, 378), "S3": (378, 130),
           "S4": (378, 470), "S5": (470, 222)}

    def __init__(self):
        super().__init__()
        self.setMinimumSize(420, 420)
        self.cores = {k: "O" for k in self.POS}
        self.fase = None
        self.chave = False
        self.ped_pend = False
        self.stale = True

    def set_dados(self, cores, fase, chave, ped_pend, stale):
        self.cores, self.fase, self.chave = cores, fase, chave
        self.ped_pend, self.stale = ped_pend, stale
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.fillRect(self.rect(), QColor("#1e2127"))
        esc = min(self.width(), self.height()) / 600.0
        p.translate((self.width() - 600 * esc) / 2, (self.height() - 600 * esc) / 2)
        p.scale(esc, esc)

        p.setPen(Qt.NoPen)
        p.setBrush(QColor("#3a3f47"))
        p.drawRect(240, 0, 120, 600)
        p.drawRect(0, 240, 600, 120)
        p.setBrush(QColor("#3f7d4f"))
        p.drawRect(292, 0, 16, 225)
        p.drawRect(292, 375, 16, 225)
        p.drawRect(0, 292, 225, 16)
        p.drawRect(375, 292, 225, 16)
        pen = QPen(QColor("#9aa0a6"), 2, Qt.DashLine)
        p.setPen(pen)
        p.drawLine(266, 0, 266, 225)
        p.drawLine(334, 375, 334, 600)
        p.drawLine(0, 334, 225, 334)
        p.drawLine(375, 266, 600, 266)
        p.drawLine(334, 0, 334, 225)
        p.drawLine(266, 375, 266, 600)
        p.drawLine(0, 266, 225, 266)
        p.drawLine(375, 334, 600, 334)

        ped_ativo = self.fase == "PED" and not self.stale
        p.setPen(Qt.NoPen)
        p.setBrush(QColor("#ffcc00") if ped_ativo else QColor("#d9d9d9"))
        for i in range(8):
            o = 244 + i * 14
            p.drawRect(o, 205, 8, 20)
            p.drawRect(o, 375, 8, 20)
            p.drawRect(205, o, 20, 8)
            p.drawRect(375, o, 20, 8)

        p.setPen(QColor("#6b7280"))
        f = QFont("Arial", 30, QFont.Bold)
        p.setFont(f)
        p.drawText(QRectF(240, 240, 120, 120), Qt.AlignCenter, self.fase or "--")

        self._seta(p, 266, 175, 0, self.cores["S1"])
        self._seta(p, 334, 425, 180, self.cores["S4"])
        self._seta(p, 175, 334, 270, self.cores["S2"])
        self._seta(p, 425, 266, 90, self.cores["S5"])

        for nome, (cx, cy) in self.POS.items():
            self._semaforo(p, cx, cy, nome, self.cores[nome], nome in FISICOS)

        self._chave(p, 180, 180)

        if self.stale:
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(0, 0, 0, 150))
            p.drawRect(0, 0, 600, 600)
            p.setPen(QColor("#ffffff"))
            p.setFont(QFont("Arial", 20, QFont.Bold))
            p.drawText(QRectF(0, 270, 600, 60), Qt.AlignCenter, "SEM SINCRONISMO COM O ESP32")

    def _cor(self, c, ligado):
        return QColor(self.COR[c][0 if ligado else 1])

    def _semaforo(self, p, cx, cy, nome, cor, fisico):
        box = QRectF(cx - 15, cy - 38, 30, 76)
        p.setPen(QPen(QColor("#5aa9ff") if fisico else QColor("#7a808a"), 2))
        p.setBrush(QColor("#111111"))
        p.drawRoundedRect(box, 6, 6)
        p.setPen(Qt.NoPen)
        for i, c in enumerate(("R", "Y", "G")):
            p.setBrush(self._cor(c, cor == c))
            p.drawEllipse(QPointF(cx, cy - 24 + i * 24), 9, 9)
        p.setPen(QColor("#e6e6e6"))
        p.setFont(QFont("Arial", 11, QFont.Bold))
        p.drawText(QRectF(cx - 40, cy + 40, 80, 18), Qt.AlignCenter, nome)
        p.setFont(QFont("Arial", 8))
        p.setPen(QColor("#5aa9ff") if fisico else QColor("#9aa0a6"))
        p.drawText(QRectF(cx - 40, cy + 57, 80, 14), Qt.AlignCenter, "físico" if fisico else "gêmeo")

    def _seta(self, p, cx, cy, graus, cor):
        p.save()
        p.translate(cx, cy)
        p.rotate(graus)
        c = QColor(self.COR[cor][0]) if cor in self.COR else QColor("#6b7280")
        p.setPen(Qt.NoPen)
        p.setBrush(c)
        p.drawPolygon(QPolygonF([QPointF(0, 22), QPointF(-12, 0), QPointF(-4, 0), QPointF(-4, -22),
                                 QPointF(4, -22), QPointF(4, 0), QPointF(12, 0)]))
        p.restore()

    def _chave(self, p, cx, cy):
        if self.chave:
            cor = QColor("#ff3b30")
        elif self.ped_pend:
            cor = QColor("#ffcc00")
        else:
            cor = QColor("#4b5058")
        p.setPen(QPen(QColor("#e6e6e6"), 2))
        p.setBrush(cor)
        p.drawEllipse(QPointF(cx, cy), 16, 16)
        p.setPen(QColor("#e6e6e6"))
        p.setFont(QFont("Arial", 8, QFont.Bold))
        p.drawText(QRectF(cx - 40, cy + 18, 80, 14), Qt.AlignCenter, "chave PED")


STYLE = """
QWidget { background:#1e2127; color:#e6e6e6; font-size:13px; }
QGroupBox { border:1px solid #3a3f47; border-radius:6px; margin-top:10px; padding-top:8px; }
QGroupBox::title { subcontrol-origin: margin; left:10px; padding:0 4px; color:#9aa0a6; }
QTableWidget { background:#16181d; gridline-color:#2a2e36; }
QHeaderView::section { background:#2a2e36; padding:3px; border:0; }
QPushButton { background:#2f6fed; border:0; border-radius:4px; padding:6px 12px; }
QPushButton:hover { background:#4a85ff; }
QDoubleSpinBox { background:#16181d; border:1px solid #3a3f47; padding:2px; }
QProgressBar { background:#16181d; border:1px solid #3a3f47; border-radius:4px; text-align:center; }
QProgressBar::chunk { background:#2f6fed; }
"""


class Indicador(QLabel):
    CORES = {"ok": "#30d158", "warn": "#ffcc00", "bad": "#ff3b30", "off": "#6b7280"}

    def set(self, estado, texto):
        self.setText(f'<span style="color:{self.CORES[estado]}">●</span> {texto}')


class MainWindow(QMainWindow):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("Supervisório T3 - Gêmeos Digitais de Semáforos")
        self.resize(1280, 860)

        self.est = None          
        self.t_rx = 0.0          
        self.esp_online = None    
        self.broker_ok = False
        self.pred = None           
        self.t0_esp = None         
        self.t0_fase = None
        self.total_visto = 1
        self.fase_ant = None
        self.dirty = False
        self.cfg_atual = None

        self._monta_ui()
        self._csv_init()

        self.bridge = MqttBridge()
        self.bridge.estado.connect(self.on_estado)
        self.bridge.evento.connect(self.on_evento)
        self.bridge.status.connect(self.on_status)
        self.bridge.config.connect(self.on_config)
        self.bridge.conexao.connect(self.on_conexao)

        self.timer = QTimer(self)
        self.timer.timeout.connect(self._tick)
        self.timer.start(100)

        self._atualiza_comm()
        self.log("PC", "Supervisório iniciado", f"broker {BROKER}:{PORT}")
        self.bridge.start()

    def _monta_ui(self):
        self.cruz = CruzamentoWidget()

        g_fase = QGroupBox("Fase atual")
        v = QVBoxLayout(g_fase)
        chips = QHBoxLayout()
        self.chips = {}
        for k in ORDEM:
            c = QLabel(NOMES[k])
            c.setAlignment(Qt.AlignCenter)
            self.chips[k] = c
            chips.addWidget(c)
        v.addLayout(chips)
        self.lbl_cont = QLabel("-- s")
        self.lbl_cont.setAlignment(Qt.AlignCenter)
        self.lbl_cont.setStyleSheet("font-size:34px; font-weight:bold;")
        v.addWidget(self.lbl_cont)
        self.lbl_etapa = QLabel("Etapa: --")
        self.lbl_etapa.setAlignment(Qt.AlignCenter)
        v.addWidget(self.lbl_etapa)
        self.barra = QProgressBar()
        self.barra.setRange(0, 1000)
        self.barra.setTextVisible(False)
        v.addWidget(self.barra)

        # previsao
        g_prev = QGroupBox("Previsão (Gêmeo Digital)")
        gl = QGridLayout(g_prev)
        self.lbl_prox = QLabel("--")
        self.lbl_verdes = QLabel("--")
        self.lbl_trans = QLabel("--")
        self.lbl_desvio = QLabel("Previsto x efetivo: aguardando transição")
        self.lbl_desvio.setWordWrap(True)
        for i, (t, w) in enumerate((("Próxima fase:", self.lbl_prox),
                                    ("Verde em:", self.lbl_verdes),
                                    ("Transição em:", self.lbl_trans))):
            gl.addWidget(QLabel(t), i, 0)
            gl.addWidget(w, i, 1)
        gl.addWidget(self.lbl_desvio, 3, 0, 1, 2)

        # pedestre
        g_ped = QGroupBox("Chave de pedestre")
        gl = QGridLayout(g_ped)
        self.lbl_chave = QLabel("--")
        self.lbl_ped = QLabel("--")
        gl.addWidget(QLabel("Chave:"), 0, 0)
        gl.addWidget(self.lbl_chave, 0, 1)
        gl.addWidget(QLabel("Solicitação:"), 1, 0)
        gl.addWidget(self.lbl_ped, 1, 1)

        g_par = QGroupBox("Parâmetros de operação")
        gl = QGridLayout(g_par)
        self.spin = {}
        padrao = {"t1": 15.0, "t2": 15.0, "t3": 10.0, "amarelo": 3.0, "pedestre": 10.0}
        rotulos = {"t1": "1º tempo (verde)", "t2": "2º tempo (verde)", "t3": "3º tempo (verde)",
                   "amarelo": "Amarelo", "pedestre": "Travessia de pedestre"}
        for i, k in enumerate(padrao):
            sb = QDoubleSpinBox()
            sb.setDecimals(1)
            sb.setSingleStep(0.5)
            sb.setRange(0.5, 120.0)
            sb.setSuffix(" s")
            sb.setValue(padrao[k])
            sb.valueChanged.connect(self._marca_sujo)
            self.spin[k] = sb
            gl.addWidget(QLabel(rotulos[k]), i, 0)
            gl.addWidget(sb, i, 1)
        self.btn_env = QPushButton("Enviar ao ESP32")
        self.btn_env.clicked.connect(self.envia_config)
        gl.addWidget(self.btn_env, len(padrao), 0, 1, 2)
        self.lbl_cfg = QLabel("No ESP32: aguardando")
        self.lbl_cfg.setWordWrap(True)
        self.lbl_cfg.setStyleSheet("color:#9aa0a6;")
        gl.addWidget(self.lbl_cfg, len(padrao) + 1, 0, 1, 2)

        g_com = QGroupBox("Comunicação")
        gl = QGridLayout(g_com)
        self.ind_broker = Indicador()
        self.ind_esp = Indicador()
        self.ind_dados = Indicador()
        for i, (t, w) in enumerate((("Broker MQTT (PC):", self.ind_broker),
                                    ("ESP32 (Wi-Fi + MQTT):", self.ind_esp),
                                    ("Fluxo de dados:", self.ind_dados))):
            gl.addWidget(QLabel(t), i, 0)
            gl.addWidget(w, i, 1)

        coluna = QVBoxLayout()
        for g in (g_fase, g_prev, g_ped, g_par, g_com):
            coluna.addWidget(g)
        coluna.addStretch(1)
        direita = QWidget()
        direita.setLayout(coluna)

        topo = QWidget()
        h = QHBoxLayout(topo)
        h.setContentsMargins(0, 0, 0, 0)
        h.addWidget(self.cruz, 3)
        h.addWidget(direita, 2)

        self.tab = QTableWidget(0, 4)
        self.tab.setHorizontalHeaderLabels(["Hora (PC)", "Origem", "Evento", "Detalhes"])
        self.tab.horizontalHeader().setSectionResizeMode(3, QHeaderView.Stretch)
        self.tab.setColumnWidth(0, 110)
        self.tab.setColumnWidth(1, 70)
        self.tab.setColumnWidth(2, 190)
        self.tab.setEditTriggers(QTableWidget.NoEditTriggers)
        self.tab.verticalHeader().setVisible(False)
        g_log = QGroupBox(f"Histórico de funcionamento (salvo em {CSV_FILE})")
        QVBoxLayout(g_log).addWidget(self.tab)

        sp = QSplitter(Qt.Vertical)
        sp.addWidget(topo)
        sp.addWidget(g_log)
        sp.setStretchFactor(0, 4)
        sp.setStretchFactor(1, 1)
        self.setCentralWidget(sp)

    def _csv_init(self):
        novo = not os.path.exists(CSV_FILE)
        self._csv = open(CSV_FILE, "a", newline="", encoding="utf-8")
        self._csvw = csv.writer(self._csv)
        if novo:
            self._csvw.writerow(["hora_pc", "origem", "evento", "detalhes"])

    def log(self, origem, evento, detalhes=""):
        hora = datetime.now().strftime("%H:%M:%S.%f")[:-3]
        self.tab.insertRow(0)
        for i, t in enumerate((hora, origem, evento, detalhes)):
            self.tab.setItem(0, i, QTableWidgetItem(t))
        if self.tab.rowCount() > 500:
            self.tab.removeRow(self.tab.rowCount() - 1)
        self._csvw.writerow([datetime.now().isoformat(timespec="milliseconds"), origem, evento, detalhes])
        self._csv.flush()

    def _marca_sujo(self):
        self.dirty = True

    def envia_config(self):
        cfg = {k: round(sb.value(), 1) for k, sb in self.spin.items()}
        if self.bridge.publica_config(cfg):
            self.dirty = False
            self.log("PC", "Parâmetros enviados", json.dumps(cfg))
        else:
            self.log("PC", "Falha ao enviar parâmetros", "sem conexão com o broker")

    def on_config(self, d):
        self.cfg_atual = d
        self.lbl_cfg.setText("No ESP32 (s): 1T {t1} | 2T {t2} | 3T {t3} | "
                             "amarelo {amarelo} | ped {pedestre}".format(**d))
        if not self.dirty:
            for k, sb in self.spin.items():
                if k in d:
                    sb.blockSignals(True)
                    sb.setValue(float(d[k]))
                    sb.blockSignals(False)

    def on_conexao(self, ok):
        self.broker_ok = ok
        self.log("PC", "Broker conectado" if ok else "Broker desconectado", f"{BROKER}:{PORT}")
        self._atualiza_comm()

    def on_status(self, s):
        novo = (s == "online")
        if novo != self.esp_online:
            self.log("ESP32", "Online" if novo else "Offline (Wi-Fi/MQTT perdido)",
                     "" if novo else "o ESP32 segue executando a sequência sozinho")
        self.esp_online = novo
        self._atualiza_comm()

    def on_estado(self, d):
        self.est = d
        self.t_rx = time.monotonic()
        if d["nome"] != self.fase_ant:
            self.fase_ant = d["nome"]
            self.total_visto = max(d["restante_ms"], 1)
        self.total_visto = max(self.total_visto, d["restante_ms"])
        self.pred = (d["prox_nome"], d["t_ms"] + d["restante_ms"])
        self._tick()

    def on_evento(self, e):
        tipo = e.get("ev", "?")
        if tipo == "fase_inicio":
            nome = e.get("fase", "?")
            self.t0_esp, self.t0_fase = e["t_ms"], nome
            det = f"{NOMES.get(nome, nome)}, programado {e.get('dur_prog_ms', 0) / 1000:.1f} s"
            self._compara_previsao(nome, e["t_ms"])
            self.log("ESP32", f"Início {NOMES.get(nome, nome)}", det)
        elif tipo == "fase_fim":
            nome = e.get("fase", "?")
            self.log("ESP32", f"Fim {NOMES.get(nome, nome)}",
                     f"duração real {e.get('dur_real_ms', 0) / 1000:.3f} s (inclui amarelo)")
        elif tipo == "amarelo":
            self.log("ESP32", "Amarelo", "")
        elif tipo == "ped_req":
            self.log("ESP32", "Solicitação de pedestre", "travessia será atendida na próxima transição")
        elif tipo == "chave_press":
            self.log("ESP32", "Chave pressionada", "")
        elif tipo == "chave_solta":
            self.log("ESP32", "Chave solta", "")
        elif tipo == "param_change":
            self.log("ESP32", "Parâmetros alterados",
                     "1T {t1} | 2T {t2} | 3T {t3} | amarelo {amarelo} | ped {pedestre} (s)".format(**e))
        elif tipo == "config_invalida":
            self.log("ESP32", "Configuração inválida recebida", "")
        else:
            self.log("ESP32", tipo, json.dumps(e))

    def _compara_previsao(self, fase_real, t_real):
        if not self.pred:
            return
        prevista, t_prev = self.pred
        if prevista == fase_real:
            dev = t_real - t_prev
            if abs(dev) > 5000:
                txt = f"previsto {prevista}: comparação indisponível (ESP32 reiniciou?)"
            else:
                txt = f"previsto {prevista}, ocorreu com desvio de {dev:+d} ms"
        else:
            txt = f"previa {prevista}, ocorreu {fase_real} (solicitação de pedestre ou parâmetro alterado)"
        self.lbl_desvio.setText("Previsto x efetivo: " + txt)
        self.log("PC", "Previsão x efetivo", txt)
        self.pred = None

    def _stale(self):
        if self.est is None:
            return True
        if time.monotonic() - self.t_rx > 2.0:
            return True
        return self.esp_online is False

    def _atualiza_comm(self):
        self.ind_broker.set("ok" if self.broker_ok else "bad",
                            "conectado" if self.broker_ok else "desconectado")
        if self.esp_online is None:
            self.ind_esp.set("off", "sem informação")
        else:
            self.ind_esp.set("ok" if self.esp_online else "bad", "online" if self.esp_online else "offline")
        if self.est is None:
            self.ind_dados.set("off", "nenhum dado recebido")
        else:
            idade = time.monotonic() - self.t_rx
            if idade > 2.0:
                self.ind_dados.set("bad", f"interrompido ({idade:.0f} s sem dados)")
            else:
                self.ind_dados.set("ok", "recebendo")

    def _tick(self):
        self._atualiza_comm()
        stale = self._stale()
        d = self.est
        if d is None:
            self.cruz.set_dados({k: "O" for k in CruzamentoWidget.POS}, None, False, False, True)
            return

        decorrido = (time.monotonic() - self.t_rx) * 1000.0
        rest_ms = max(0.0, d["restante_ms"] - decorrido)
        rest = rest_ms / 1000.0

        cores = cores_virtuais(d["nome"], d["etapa"], d["prox_nome"])
        cores["S4"], cores["S5"] = d["s4"], d["s5"]
        self.cruz.set_dados(cores, d["nome"], d["chave"], d["ped_pend"], stale)

        # fase atual
        for k, c in self.chips.items():
            if k == d["nome"]:
                borda = "#ffcc00" if d["etapa"] == "amarelo" else "#2f6fed"
                c.setStyleSheet(f"background:#2f6fed; border:2px solid {borda}; border-radius:4px; "
                                "padding:6px; font-weight:bold;")
            else:
                c.setStyleSheet("background:#2a2e36; border:2px solid #2a2e36; border-radius:4px; padding:6px;")
        self.lbl_cont.setText("-- s" if stale else f"{rest:.1f} s")
        self.lbl_etapa.setText(f"Etapa: {d['etapa']}" + ("  (sem dados novos)" if stale else ""))

        if self.t0_fase == d["nome"] and self.t0_esp is not None:
            ja = (d["t_ms"] - self.t0_esp) + decorrido
            total = (d["t_ms"] - self.t0_esp) + d["restante_ms"]
        else:
            ja = self.total_visto - rest_ms
            total = self.total_visto
        self.barra.setValue(int(max(0.0, min(1.0, ja / max(total, 1))) * 1000))

        # previsao
        self.lbl_prox.setText(NOMES.get(d["prox_nome"], d["prox_nome"]))
        verdes = verdes_da_fase(d["prox_nome"], d["prox_s4"], d["prox_s5"])
        self.lbl_verdes.setText(", ".join(verdes) if verdes else "nenhum (todos vermelhos)")
        self.lbl_trans.setText("-- s" if stale else f"{rest:.1f} s")

        # pedestre
        self.lbl_chave.setText("PRESSIONADA" if d["chave"] else "solta")
        self.lbl_ped.setText("pendente (atendida na próxima transição)" if d["ped_pend"]
                             else ("em atendimento" if d["nome"] == "PED" else "nenhuma"))

    def closeEvent(self, ev):
        self.bridge.stop()
        self._csv.close()
        super().closeEvent(ev)


if __name__ == "__main__":
    app = QApplication(sys.argv)
    app.setStyleSheet(STYLE)
    w = MainWindow()
    w.show()
    sys.exit(app.exec_())
