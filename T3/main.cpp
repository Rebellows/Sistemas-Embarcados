#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "FS.h"
#include "SPIFFS.h"
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Wire.h>

#define PCF_ADDR        0x38   
#define LED_ACTIVE_LOW  false  
#define BTN_BIT         6      
#define BTN_ACTIVE_LOW  true   

const uint8_t S4_R = 0, S4_Y = 1, S4_G = 2;
const uint8_t S5_R = 3, S5_Y = 4, S5_G = 5;

enum Cor : uint8_t { C_OFF = 0, C_RED = 1, C_YEL = 2, C_GRN = 3 };
const char CORCH[] = {'O', 'R', 'Y', 'G'};

struct Fase { const char* nome; Cor s4; Cor s5; Cor s1; Cor s2; Cor s3; };
const uint8_t FASE_PED = 3;
const Fase FASES[4] = {
  {"1T",  C_GRN, C_RED, C_GRN, C_RED, C_RED},   // 1o tempo
  {"2T",  C_RED, C_GRN, C_RED, C_GRN, C_RED},   // 2o tempo
  {"3T",  C_RED, C_RED, C_RED, C_RED, C_GRN},   // 3o tempo
  {"PED", C_RED, C_RED, C_RED, C_RED, C_RED}    // travessia de pedestre
};

uint32_t g_tempos[4] = {15000, 15000, 10000, 10000};
uint32_t g_amarelo   = 3000;

enum Etapa : uint8_t { ET_PRINCIPAL = 0, ET_AMARELO = 1 };

struct Estado {
  uint8_t  fase;
  Etapa    etapa;
  Cor      s4, s5;
  uint32_t tInicio;
  uint32_t duracao;
  uint8_t  destino;   
  bool     pedPend;
  bool     chave;
};
Estado g;
uint8_t  g_retomada = 0;   
uint32_t g_faseT0   = 0;
SemaphoreHandle_t mtx;

// ------------------------------------------------------------
// WI-FI / MQTT
// ------------------------------------------------------------
String ssid = "";
String password = "";
volatile int esp_mode = 0;  // 0 = AP, 1 = STA
Preferences memoria;
AsyncWebServer server(80);

const char* mqtt_broker = "broker.emqx.io";
const int   mqtt_port   = 1883;

#define BASE_TOPICO         "PUCRS/T3/GRUPO_8"  
#define TOPICO_ESTADO       BASE_TOPICO "/estado"
#define TOPICO_EVENTO       BASE_TOPICO "/evento"
#define TOPICO_STATUS       BASE_TOPICO "/status"
#define TOPICO_CONFIG       BASE_TOPICO "/config"
#define TOPICO_CONFIG_ATUAL BASE_TOPICO "/config/atual"

WiFiClient espClient;
PubSubClient MQTT(espClient);

struct Evento { char msg[160]; };
QueueHandle_t filaEv;

// ------------------------------------------------------------
// Utilidades
// ------------------------------------------------------------
Estado snap() {
  xSemaphoreTake(mtx, portMAX_DELAY);
  Estado c = g;
  xSemaphoreGive(mtx);
  return c;
}

void evento(const char* tipo, const char* extra) {
  Evento e;
  snprintf(e.msg, sizeof(e.msg), "{\"ev\":\"%s\",\"t_ms\":%lu%s}", tipo, millis(), extra);
  xQueueSend(filaEv, &e, 0);  // se cheia, descarta: o controle nunca bloqueia
}

bool temAmarelo(uint8_t de, uint8_t para) {
  const Fase &a = FASES[de], &b = FASES[para];
  return (a.s4 == C_GRN && b.s4 != C_GRN) || (a.s5 == C_GRN && b.s5 != C_GRN) ||
         (a.s1 == C_GRN && b.s1 != C_GRN) || (a.s2 == C_GRN && b.s2 != C_GRN) ||
         (a.s3 == C_GRN && b.s3 != C_GRN);
}

uint8_t proxima(uint8_t f, bool ped) {
  if (f == FASE_PED) return g_retomada;
  return ped ? FASE_PED : (f + 1) % 3;
}

void pcfEscreve(Cor s4, Cor s5) {
  uint8_t on = 0;
  if (s4 == C_RED) on |= 1 << S4_R; else if (s4 == C_YEL) on |= 1 << S4_Y; else if (s4 == C_GRN) on |= 1 << S4_G;
  if (s5 == C_RED) on |= 1 << S5_R; else if (s5 == C_YEL) on |= 1 << S5_Y; else if (s5 == C_GRN) on |= 1 << S5_G;
  uint8_t out = LED_ACTIVE_LOW ? (uint8_t)~on : on;
  out |= (1 << BTN_BIT);   // pino da chave sempre em 1 = modo entrada no PCF8574A
  Wire.beginTransmission(PCF_ADDR);
  Wire.write(out);
  if (Wire.endTransmission() != 0) Serial.println("Erro I2C no PCF8574A");
}

// Le a chave de pedestre no PCF8574A. Se a leitura I2C falhar, mantem o valor anterior.
bool lePCFbotao(bool anterior) {
  if (Wire.requestFrom((uint8_t)PCF_ADDR, (uint8_t)1) != 1) return anterior;
  uint8_t v = Wire.read();
  bool nivel = (v >> BTN_BIT) & 1;
  return BTN_ACTIVE_LOW ? !nivel : nivel;
}

// ------------------------------------------------------------
// Maquina de estados (roda no core 0, independente da rede)
// ------------------------------------------------------------
void iniciaFase(uint8_t f) {
  uint32_t now = millis();
  if (g_faseT0 != 0) {
    char ex[80];
    snprintf(ex, sizeof(ex), ",\"fase\":\"%s\",\"dur_real_ms\":%lu", FASES[g.fase].nome, now - g_faseT0);
    evento("fase_fim", ex);
  }
  g_faseT0 = now;

  xSemaphoreTake(mtx, portMAX_DELAY);
  uint32_t dur = g_tempos[f];
  g.fase    = f;
  g.etapa   = ET_PRINCIPAL;
  g.s4      = FASES[f].s4;
  g.s5      = FASES[f].s5;
  g.tInicio = now;
  g.duracao = dur;
  if (f == FASE_PED) g.pedPend = false;
  xSemaphoreGive(mtx);

  pcfEscreve(FASES[f].s4, FASES[f].s5);
  char ex[80];
  snprintf(ex, sizeof(ex), ",\"fase\":\"%s\",\"dur_prog_ms\":%lu", FASES[f].nome, dur);
  evento("fase_inicio", ex);
}

void fimDaEtapa() {
  Estado s = snap();
  uint32_t now = millis();

  if (s.etapa == ET_AMARELO) {
    iniciaFase(s.destino);
    return;
  }

  uint8_t d = proxima(s.fase, s.pedPend);
  if (d == FASE_PED && s.fase != FASE_PED) g_retomada = (s.fase + 1) % 3;

  if (temAmarelo(s.fase, d)) {
    Cor n4 = (s.s4 == C_GRN && FASES[d].s4 != C_GRN) ? C_YEL : s.s4;
    Cor n5 = (s.s5 == C_GRN && FASES[d].s5 != C_GRN) ? C_YEL : s.s5;
    xSemaphoreTake(mtx, portMAX_DELAY);
    g.etapa   = ET_AMARELO;
    g.s4      = n4;
    g.s5      = n5;
    g.tInicio = now;
    g.duracao = g_amarelo;
    g.destino = d;
    xSemaphoreGive(mtx);
    pcfEscreve(n4, n5);
    evento("amarelo", "");
  } else {
    iniciaFase(d);
  }
}

void TaskControl(void *pvParameters) {
  Wire.begin();            // SDA 21, SCL 22
  Wire.setClock(100000);

  g = {};
  iniciaFase(0);

  bool rawAnt = false, estavel = false;
  uint32_t tMudou = 0;

  for (;;) {
    uint32_t now = millis();

    // chave de pedestre com debounce de 30 ms
    bool raw = lePCFbotao(rawAnt);
    if (raw != rawAnt) { rawAnt = raw; tMudou = now; }
    if (now - tMudou >= 30 && raw != estavel) {
      estavel = raw;
      xSemaphoreTake(mtx, portMAX_DELAY);
      g.chave = estavel;
      bool novoPedido = estavel && !g.pedPend && g.fase != FASE_PED;
      if (novoPedido) g.pedPend = true;
      xSemaphoreGive(mtx);
      evento(estavel ? "chave_press" : "chave_solta", "");
      if (novoPedido) evento("ped_req", "");
    }

    // temporizacao
    Estado s = snap();
    if (now - s.tInicio >= s.duracao) fimDaEtapa();

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ------------------------------------------------------------
// Publicacao MQTT
// ------------------------------------------------------------
void publicaEstado() {
  Estado s = snap();
  uint32_t now = millis();
  uint32_t dec = now - s.tInicio;
  uint32_t rest = (dec >= s.duracao) ? 0 : s.duracao - dec;

  uint8_t prox = (s.etapa == ET_AMARELO) ? s.destino : proxima(s.fase, s.pedPend);
  if (s.etapa == ET_PRINCIPAL && temAmarelo(s.fase, prox)) rest += g_amarelo;

  char payload[360];
  snprintf(payload, sizeof(payload),
    "{\"fase\":%u,\"nome\":\"%s\",\"etapa\":\"%s\",\"s4\":\"%c\",\"s5\":\"%c\","
    "\"restante_ms\":%lu,\"prox\":%u,\"prox_nome\":\"%s\",\"prox_s4\":\"%c\",\"prox_s5\":\"%c\","
    "\"ped_pend\":%s,\"chave\":%s,\"t_ms\":%lu}",
    s.fase, FASES[s.fase].nome, s.etapa == ET_AMARELO ? "amarelo" : "principal",
    CORCH[s.s4], CORCH[s.s5],
    rest, prox, FASES[prox].nome, CORCH[FASES[prox].s4], CORCH[FASES[prox].s5],
    s.pedPend ? "true" : "false", s.chave ? "true" : "false", now);
  MQTT.publish(TOPICO_ESTADO, payload);
}

void publicaConfig() {
  xSemaphoreTake(mtx, portMAX_DELAY);
  uint32_t t[4] = {g_tempos[0], g_tempos[1], g_tempos[2], g_tempos[3]};
  uint32_t am = g_amarelo;
  xSemaphoreGive(mtx);
  char p[140];
  snprintf(p, sizeof(p), "{\"t1\":%.1f,\"t2\":%.1f,\"t3\":%.1f,\"amarelo\":%.1f,\"pedestre\":%.1f}",
           t[0] / 1000.0, t[1] / 1000.0, t[2] / 1000.0, am / 1000.0, t[3] / 1000.0);
  MQTT.publish(TOPICO_CONFIG_ATUAL, p, true);
}

// Recebe {"t1":20,"t2":15,"t3":2,"amarelo":3,"pedestre":10} em segundos.
void onMsg(char* topic, byte* payload, unsigned int len) {
  if (strcmp(topic, TOPICO_CONFIG) != 0) return;
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) { evento("config_invalida", ""); return; }

  xSemaphoreTake(mtx, portMAX_DELAY);
  uint32_t t[4] = {g_tempos[0], g_tempos[1], g_tempos[2], g_tempos[3]};
  uint32_t am = g_amarelo;
  xSemaphoreGive(mtx);

  auto upd = [&](const char* k, uint32_t& v, float mn, float mx) {
    if (doc[k].isNull()) return;
    float sec = doc[k].as<float>();
    if (sec >= mn && sec <= mx) v = (uint32_t)(sec * 1000.0f);
  };
  upd("t1", t[0], 1, 120);
  upd("t2", t[1], 1, 120);
  upd("t3", t[2], 0.5, 60);
  upd("pedestre", t[3], 3, 120);
  upd("amarelo", am, 1, 10);

  xSemaphoreTake(mtx, portMAX_DELAY);
  for (int i = 0; i < 4; i++) g_tempos[i] = t[i];
  g_amarelo = am;
  xSemaphoreGive(mtx);

  char ex[120];
  snprintf(ex, sizeof(ex), ",\"t1\":%.1f,\"t2\":%.1f,\"t3\":%.1f,\"amarelo\":%.1f,\"pedestre\":%.1f",
           t[0] / 1000.0, t[1] / 1000.0, t[2] / 1000.0, am / 1000.0, t[3] / 1000.0);
  evento("param_change", ex);
  publicaConfig();
}

bool conectaBroker() {
  String id = "esp32_T3_" + String((uint32_t)ESP.getEfuseMac(), HEX);
  if (MQTT.connect(id.c_str(), nullptr, nullptr, TOPICO_STATUS, 1, true, "offline")) {
    Serial.println("Conectado ao Broker!");
    MQTT.publish(TOPICO_STATUS, "online", true);
    MQTT.subscribe(TOPICO_CONFIG);
    publicaConfig();
    return true;
  }
  Serial.printf("Falha MQTT. Status: %d\n", MQTT.state());
  return false;
}

void TaskMQTT(void *pvParameters) {
  MQTT.setServer(mqtt_broker, mqtt_port);
  MQTT.setCallback(onMsg);
  MQTT.setBufferSize(512);

  uint32_t tWifi = 0, tTent = 0, tPub = 0;

  for (;;) {
    uint32_t now = millis();

    if (esp_mode == 1) {
      if (WiFi.status() != WL_CONNECTED) {
        if (now - tWifi > 5000) { tWifi = now; WiFi.reconnect(); }
      } else if (!MQTT.connected()) {
        if (now - tTent > 3000) { tTent = now; conectaBroker(); }
      }
    }

    if (MQTT.connected()) {
      MQTT.loop();

      Evento e;
      for (int i = 0; i < 5 && xQueueReceive(filaEv, &e, 0) == pdTRUE; i++)
        MQTT.publish(TOPICO_EVENTO, e.msg);

      if (now - tPub >= 500) { tPub = now; publicaEstado(); }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ------------------------------------------------------------
// Portal de configuracao do Wi-Fi (igual ao T1)
// ------------------------------------------------------------
void PaginaSalva(AsyncWebServerRequest *request) {
  if (request->hasArg("ssid") && request->hasArg("password")) {
    memoria.begin("wifi", false);
    memoria.putString("ssid", request->arg("ssid"));
    memoria.putString("password", request->arg("password"));
    memoria.end();
    request->send(200, "text/html", "<h3>Configuracao salva! Reiniciando...</h3>");
    delay(1000);
    ESP.restart();
  } else {
    request->send(400, "text/plain", "Erro: parametros invalidos");
  }
}

void PaginaConfig(AsyncWebServerRequest *request) {
  request->send(SPIFFS, "/config.html", "text/html");
}

void setupAP() {
  esp_mode = 0;
  WiFi.mode(WIFI_AP);
  WiFi.softAP("Mesa5ESP32", "12345678");
  server.on("/", HTTP_GET, PaginaConfig);
  server.on("/save", HTTP_POST, PaginaSalva);
  server.serveStatic("/", SPIFFS, "/");
  server.begin();
  Serial.println("AP iniciado. IP: 192.168.4.1");
}

void setupSTA() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), password.c_str());
  Serial.printf("Conectando em %s...\n", ssid.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(500);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nConectado! IP: ");
    Serial.println(WiFi.localIP());
    esp_mode = 1;
  } else {
    Serial.println("\nFalha ao conectar, iniciando AP...");
    setupAP();
  }
}

// ------------------------------------------------------------
void setup() {
  Serial.begin(115200);

  mtx    = xSemaphoreCreateMutex();
  filaEv = xQueueCreate(16, sizeof(Evento));

  // semaforos sobem primeiro: nao dependem de rede
  xTaskCreatePinnedToCore(TaskControl, "TaskControl", 4096, NULL, 2, NULL, 0);

  if (!SPIFFS.begin(true)) Serial.println("Erro ao montar SPIFFS (portal Wi-Fi indisponivel).");

  memoria.begin("wifi", true);
  ssid     = memoria.getString("ssid", "");
  password = memoria.getString("password", "");
  memoria.end();

  if (ssid == "" || password == "") setupAP();
  else setupSTA();

  xTaskCreatePinnedToCore(TaskMQTT, "TaskMQTT", 6144, NULL, 1, NULL, 1);
}

void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));  // trabalho todo esta nas tasks
}
