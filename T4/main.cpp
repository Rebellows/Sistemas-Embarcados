// ============================================================
// Projeto Extensionista LABELO - Monitor de ensaio de medidor
// ESP32 + ST7789 240x240 + PT204 (pulsos) + DHT22 + botao + NTP
// ============================================================
#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include "FS.h"
#include "SPIFFS.h"
#include "time.h"
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <DHT.h>

// ------------------------------------------------------------
// PINOS - PLACEHOLDERS, ajustar conforme a montagem final
// ------------------------------------------------------------
// Display: SCK = GPIO18, MOSI = GPIO23 (VSPI por hardware), BLK no 3V3
#define TFT_CS     -1    // modulo sem pino CS
#define TFT_DC      2
#define TFT_RST     4

#define PIN_FOTO   34    // [PLACEHOLDER] coletor do PT204 (pull-up de 10k externo para 3V3)
#define PIN_CHAVE  27    // [PLACEHOLDER] DIP switch entre o pino e GND (pull-up interno)
#define PIN_DHT    26    // [PLACEHOLDER] dados do DHT22
#define CHAVE_ON   LOW   // nivel lido com a chave ligada (LOW se a chave fecha para GND)
#define DHTTYPE    DHT22

// ------------------------------------------------------------
// PARAMETROS
// ------------------------------------------------------------
#define PULSO_MIN_US    50     // bordas mais proximas que isso sao tratadas como ruido (limita a ~20 kHz)
#define DEBOUNCE_MS     50
#define DHT_PERIODO_MS  2000   // DHT22 nao aceita leituras mais rapidas que 2 s

// ------------------------------------------------------------
// WI-FI / NTP
// ------------------------------------------------------------
// Rede configurada pelo portal (AP "Mesa5ESP32" + config.html no SPIFFS)
const long  gmtOffset_sec      = -3 * 3600;
const int   daylightOffset_sec = 0;
const char* ntpServer          = "pool.ntp.br";

String ssid = "";
String password = "";
int esp_mode = 0;            // 0 = AP, 1 = STA
Preferences memoria;
AsyncWebServer server(80);
volatile uint32_t g_reiniciarEm = 0;

// ------------------------------------------------------------
// OBJETOS
// ------------------------------------------------------------
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
DHT dht(PIN_DHT, DHTTYPE);

// ------------------------------------------------------------
// CONTAGEM DE PULSOS (interrupcao)
// ------------------------------------------------------------
volatile uint32_t g_pulsos        = 0;
volatile bool     g_contando      = false;
volatile uint32_t g_ultimoPulsoUs = 0;
portMUX_TYPE muxPulsos = portMUX_INITIALIZER_UNLOCKED;

// IR aceso -> fototransistor conduz -> pino vai a 0. Cada borda de descida = 1 pulso.
void IRAM_ATTR isrPulso() {
  if (!g_contando) return;
  uint32_t t = micros();
  if (t - g_ultimoPulsoUs < PULSO_MIN_US) return;
  g_ultimoPulsoUs = t;
  portENTER_CRITICAL_ISR(&muxPulsos);
  g_pulsos++;
  portEXIT_CRITICAL_ISR(&muxPulsos);
}

uint32_t lePulsos() {
  portENTER_CRITICAL(&muxPulsos);
  uint32_t p = g_pulsos;
  portEXIT_CRITICAL(&muxPulsos);
  return p;
}

// ------------------------------------------------------------
// ESTADO DO ENSAIO
// ------------------------------------------------------------
enum EstadoEnsaio : uint8_t { EN_AGUARDANDO, EN_RODANDO, EN_FINALIZADO };

struct Ensaio {
  EstadoEnsaio estado = EN_AGUARDANDO;
  char  hIni[24] = "--";
  char  hFim[24] = "--";
  float tMin = NAN;
  float tMax = NAN;
};
Ensaio ensaio;
float tempAtual = NAN;

// ------------------------------------------------------------
// HORA
// ------------------------------------------------------------
// timeout 0: nunca trava o loop esperando o NTP
bool horaValida(struct tm& ti) { return getLocalTime(&ti, 0); }

void horaAgora(char* buf, size_t n) {
  struct tm ti;
  if (horaValida(ti)) strftime(buf, n, "%d/%m/%Y %H:%M:%S", &ti);
  else                snprintf(buf, n, "sem hora (NTP)");
}

// ------------------------------------------------------------
// DISPLAY
// ------------------------------------------------------------
#define COR_FUNDO   ST77XX_BLACK
#define COR_ROTULO  0xAD55          // cinza claro
#define HDR_H       28
#define Y0          34
#define BLOCO_H     32
#define N_CAMPOS    6
#define MAX_CHARS   19              // 19 x 12 px = 228 px no tamanho 2

const char* ROTULOS[N_CAMPOS] = {
  "Pulsos do Medidor:",
  "Horario Inicial do Ensaio:",
  "Horario Final do Ensaio:",
  "TempAtual:",
  "TempMin:",
  "TempMax:"
};
enum { F_PULSOS, F_HINI, F_HFIM, F_TATUAL, F_TMIN, F_TMAX };

// cache para so redesenhar o que mudou (evita piscar)
char     cacheTxt[N_CAMPOS][MAX_CHARS + 1];
uint16_t cacheCor[N_CAMPOS];
char     cacheRodape[41];
int      cacheEstadoHdr = -1;
int      cacheSeg = -1;

void desenhaRotulos() {
  tft.fillScreen(COR_FUNDO);
  tft.setTextSize(1);
  tft.setTextColor(COR_ROTULO, COR_FUNDO);
  for (int i = 0; i < N_CAMPOS; i++) {
    tft.setCursor(4, Y0 + i * BLOCO_H);
    tft.print(ROTULOS[i]);
    cacheTxt[i][0] = '\0';
    cacheCor[i] = 0xFFFF - 1;       // forca o primeiro desenho
  }
  cacheRodape[0] = '\0';
  cacheEstadoHdr = -1;
  cacheSeg = -1;
}

void desenhaValor(int i, const char* txt, uint16_t cor) {
  if (strcmp(cacheTxt[i], txt) == 0 && cacheCor[i] == cor) return;
  char linha[MAX_CHARS + 1];
  snprintf(linha, sizeof(linha), "%-*s", MAX_CHARS, txt);   // completa com espacos para apagar o texto antigo
  tft.setTextSize(2);
  tft.setTextColor(cor, COR_FUNDO);
  tft.setCursor(4, Y0 + i * BLOCO_H + 10);
  tft.print(linha);
  strncpy(cacheTxt[i], txt, MAX_CHARS);
  cacheTxt[i][MAX_CHARS] = '\0';
  cacheCor[i] = cor;
}

uint16_t corCabecalho(uint32_t pulsos) {
  switch (ensaio.estado) {
    case EN_RODANDO:    return ST77XX_BLUE;
    case EN_FINALIZADO: return pulsos == 0 ? 0x0400 : ST77XX_RED;   // verde escuro / vermelho
    default:            return 0x4208;                              // cinza escuro
  }
}

void desenhaCabecalho(uint32_t pulsos) {
  // estado combinado: muda de cor se o resultado final mudar
  int est = ensaio.estado * 2 + (pulsos > 0 ? 1 : 0);
  struct tm ti;
  bool ok = horaValida(ti);
  int seg = ok ? ti.tm_hour * 3600 + ti.tm_min * 60 + ti.tm_sec : -2;

  uint16_t bg = corCabecalho(pulsos);
  bool redesenhaTudo = (est != cacheEstadoHdr);

  if (redesenhaTudo) {
    tft.fillRect(0, 0, 240, HDR_H, bg);
    tft.setTextSize(2);
    tft.setTextColor(ST77XX_WHITE, bg);
    tft.setCursor(4, 7);
    if (ensaio.estado == EN_AGUARDANDO)   tft.print("AGUARDANDO");
    else if (ensaio.estado == EN_RODANDO) tft.print("EM ENSAIO");
    else tft.print(pulsos == 0 ? "APROVADO" : "REPROVADO");
    cacheEstadoHdr = est;
    cacheSeg = -1;
  }

  if (seg != cacheSeg) {
    char relogio[10];
    if (ok) strftime(relogio, sizeof(relogio), "%H:%M:%S", &ti);
    else    strcpy(relogio, "--:--:--");
    tft.setTextSize(2);
    tft.setTextColor(ST77XX_WHITE, bg);
    tft.setCursor(240 - 4 - 8 * 12, 7);
    tft.print(relogio);
    cacheSeg = seg;
  }
}

void desenhaRodape() {
  char txt[41];
  if (esp_mode == 0)                       snprintf(txt, sizeof(txt), "AP Mesa5ESP32  192.168.4.1");
  else if (WiFi.status() == WL_CONNECTED)  snprintf(txt, sizeof(txt), "WiFi %s  IP %s", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  else                                     snprintf(txt, sizeof(txt), "WiFi desconectado, tentando...");
  if (strcmp(txt, cacheRodape) == 0) return;
  char linha[39];
  snprintf(linha, sizeof(linha), "%-38s", txt);   // 38 x 6 px = 228 px, nao quebra linha
  tft.setTextSize(1);
  tft.setTextColor(COR_ROTULO, COR_FUNDO);
  tft.setCursor(4, 230);
  tft.print(linha);
  strcpy(cacheRodape, txt);
}

void fmtTemp(char* buf, size_t n, float t) {
  if (isnan(t)) snprintf(buf, n, "--");
  else          snprintf(buf, n, "%.1f\xF7" "C", t);   // 0xF7 = simbolo de grau na fonte cp437
}

void atualizaTela() {
  uint32_t p = lePulsos();
  desenhaCabecalho(p);

  char buf[24];
  snprintf(buf, sizeof(buf), "%lu", (unsigned long)p);
  uint16_t corP = (p > 0) ? ST77XX_RED : (ensaio.estado == EN_FINALIZADO ? ST77XX_GREEN : ST77XX_WHITE);
  desenhaValor(F_PULSOS, buf, corP);

  desenhaValor(F_HINI, ensaio.hIni, ST77XX_WHITE);
  desenhaValor(F_HFIM, ensaio.hFim, ST77XX_WHITE);

  fmtTemp(buf, sizeof(buf), tempAtual);   desenhaValor(F_TATUAL, buf, ST77XX_YELLOW);
  fmtTemp(buf, sizeof(buf), ensaio.tMin); desenhaValor(F_TMIN, buf, ST77XX_CYAN);
  fmtTemp(buf, sizeof(buf), ensaio.tMax); desenhaValor(F_TMAX, buf, ST77XX_ORANGE);

  desenhaRodape();
}

void telaMensagem(const char* l1, const char* l2) {
  tft.fillScreen(COR_FUNDO);
  tft.setTextSize(2);
  tft.setTextColor(ST77XX_WHITE, COR_FUNDO);
  tft.setCursor(4, 100);
  tft.print(l1);
  tft.setTextSize(1);
  tft.setCursor(4, 130);
  tft.print(l2);
}

// ------------------------------------------------------------
// ENSAIO
// ------------------------------------------------------------
void defineEnsaio(bool ligar) {
  if (ligar == (ensaio.estado == EN_RODANDO)) return;   // ja esta no estado pedido
  if (ligar) {
    // inicia um ensaio novo (zera tudo do anterior)
    portENTER_CRITICAL(&muxPulsos);
    g_pulsos = 0;
    portEXIT_CRITICAL(&muxPulsos);
    horaAgora(ensaio.hIni, sizeof(ensaio.hIni));
    strcpy(ensaio.hFim, "--");
    ensaio.tMin = tempAtual;
    ensaio.tMax = tempAtual;
    ensaio.estado = EN_RODANDO;
    g_contando = true;
    Serial.printf("[ENSAIO] Inicio: %s\n", ensaio.hIni);
  } else {
    // finaliza: para de contar e mantem os valores na tela
    g_contando = false;
    horaAgora(ensaio.hFim, sizeof(ensaio.hFim));
    ensaio.estado = EN_FINALIZADO;
    uint32_t p = lePulsos();
    Serial.printf("[ENSAIO] Fim: %s | pulsos=%lu | Tmin=%.1f Tmax=%.1f | %s\n",
                  ensaio.hFim, (unsigned long)p, ensaio.tMin, ensaio.tMax,
                  p == 0 ? "APROVADO" : "REPROVADO");
  }
}

// DIP switch: ON inicia o ensaio, OFF finaliza.
// Leitura inicial feita no setup, entao uma chave que ja esta ON ao ligar a placa
// nao inicia ensaio sozinha: e preciso desligar e ligar de novo.
bool chaveEstavel = !CHAVE_ON;

void verificaChave() {
  static uint32_t tUlt = 0;
  if (millis() - tUlt < DEBOUNCE_MS) return;
  tUlt = millis();
  bool leitura = digitalRead(PIN_CHAVE);
  if (leitura != chaveEstavel) {
    chaveEstavel = leitura;
    defineEnsaio(chaveEstavel == CHAVE_ON);
  }
}

void leTemperatura() {
  static uint32_t tUlt = 0;
  if (millis() - tUlt < DHT_PERIODO_MS) return;
  tUlt = millis();
  float t = dht.readTemperature();
  if (isnan(t)) { Serial.println("[DHT22] falha de leitura"); return; }   // mantem o ultimo valor valido
  tempAtual = t;
  if (ensaio.estado == EN_RODANDO) {
    if (isnan(ensaio.tMin) || t < ensaio.tMin) ensaio.tMin = t;
    if (isnan(ensaio.tMax) || t > ensaio.tMax) ensaio.tMax = t;
  }
}

// ------------------------------------------------------------
// PORTAL DE CONFIGURACAO DO WI-FI (mesmo do T1/T3)
// ------------------------------------------------------------
void PaginaSalva(AsyncWebServerRequest *request) {
  if (request->hasArg("ssid") && request->hasArg("password")) {
    memoria.begin("wifi", false);
    memoria.putString("ssid", request->arg("ssid"));
    memoria.putString("password", request->arg("password"));
    memoria.end();
    request->send(200, "text/html", "<h3>Configuracao salva! Reiniciando...</h3>");
    g_reiniciarEm = millis() + 1000;   // reinicia pelo loop, sem delay dentro do callback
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

bool esperaConexao(uint32_t timeoutMs) {
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(500);
    Serial.print(".");
  }
  return WiFi.status() == WL_CONNECTED;
}

void setupSTA() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), password.c_str());
  Serial.printf("Conectando em %s...\n", ssid.c_str());
  if (esperaConexao(10000)) {
    Serial.print("\nConectado! IP: ");
    Serial.println(WiFi.localIP());
    esp_mode = 1;
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  } else {
    Serial.println("\nFalha ao conectar, iniciando AP...");
    setupAP();
  }
}

// ------------------------------------------------------------
void setup() {
  Serial.begin(115200);

  pinMode(PIN_CHAVE, INPUT_PULLUP);
  delay(5);
  chaveEstavel = digitalRead(PIN_CHAVE);
  pinMode(PIN_FOTO, INPUT);            // GPIO34 so entrada; o pull-up e o resistor de 10k do circuito
  attachInterrupt(digitalPinToInterrupt(PIN_FOTO), isrPulso, FALLING);

  dht.begin();

  tft.init(240, 240, SPI_MODE3);       // SPI_MODE3 para modulos sem CS
  tft.setRotation(2);                  // 0 a 3 conforme a orientacao desejada
  tft.cp437(true);                     // habilita o simbolo de grau (0xF7)
  telaMensagem("Conectando Wi-Fi", "aguarde...");

  if (!SPIFFS.begin(true)) Serial.println("Erro ao montar SPIFFS (portal Wi-Fi indisponivel).");

  memoria.begin("wifi", true);
  ssid     = memoria.getString("ssid", "");
  password = memoria.getString("password", "");
  memoria.end();
  if (ssid == "" || password == "") setupAP();
  else setupSTA();

  desenhaRotulos();
  atualizaTela();
}

void loop() {
  verificaChave();
  leTemperatura();

  static uint32_t tTela = 0;
  if (millis() - tTela >= 200) {       // 5 atualizacoes por segundo, so redesenha o que mudou
    tTela = millis();
    atualizaTela();
  }

  if (g_reiniciarEm && (int32_t)(millis() - g_reiniciarEm) >= 0) ESP.restart();

  delay(5);
}