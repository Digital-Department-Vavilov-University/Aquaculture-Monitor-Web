/*
 * ВКР №5: Мониторинг состояния воды в аквакультуре (веб-интерфейс)
 * Платформа: ESP32 ("Йотик 32В")
 *
 * Функции:
 *   - температура воды (DS18B20), pH (имитация потенциометром, ADC), уровень воды
 *   - управление аэратором (периодическая + по температуре) и насосом подкачки
 *   - сигнализация выхода pH за допустимый диапазон
 *   - веб-интерфейс (HTTP + WebSocket), настройки в Preferences
 *
 * Библиотеки: OneWire, DallasTemperature, WebSockets, ArduinoJson
 */

#include <WiFi.h>
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h>
#include <ArduinoJson.h>

const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

// ----------------- Пины -----------------
#define PIN_DS18B20    4
#define PIN_PH         35   // ADC: pH-модуль или потенциометр-имитация
#define PIN_LEVEL      34   // ADC: датчик уровня
#define PIN_RELAY_AER  26   // аэратор
#define PIN_RELAY_PUMP 27   // насос подкачки
#define RELAY_ON   LOW
#define RELAY_OFF  HIGH

// ----------------- Калибровка pH (две точки) -----------------
// pH = K * voltage + B. Значения получают по буферным растворам 4.0 и 7.0
const float PH_K = -5.70;
const float PH_B = 21.34;

// ----------------- Калибровка уровня -----------------
const int LEVEL_EMPTY = 500;   // ADC при низком уровне
const int LEVEL_FULL  = 3000;  // ADC при норме

// ----------------- Уставки -----------------
struct Settings {
  float tempAerOn  = 27.0;  // °C — принудительная аэрация при перегреве
  float tempAerOff = 25.0;
  float phLow  = 6.5;       // допустимый диапазон pH
  float phHigh = 8.5;
  float levelLow  = 30.0;   // % — включить подкачку
  float levelHigh = 80.0;   // % — выключить подкачку
  bool  autoMode = true;
} cfg;

// Периодическая аэрация: 15 мин вкл / 15 мин выкл
const unsigned long AER_ON_MS  = 15UL * 60UL * 1000UL;
const unsigned long AER_OFF_MS = 15UL * 60UL * 1000UL;
const unsigned long MAX_PUMP_MS = 30UL * 1000UL; // защита от перелива

// ----------------- Объекты -----------------
OneWire oneWire(PIN_DS18B20);
DallasTemperature sensors(&oneWire);
WebServer server(80);
WebSocketsServer webSocket(81);
Preferences prefs;

// ----------------- Состояние -----------------
float gTemp = 0, gPH = 7.0, gLevel = 0;
bool  aerState = false, pumpState = false;
bool  phAlarm = false;
unsigned long lastRead = 0, aerTimer = 0, pumpStart = 0;
const unsigned long PERIOD = 3000;

const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="ru"><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Аквакультура</title>
<style>
 body{font-family:Arial,sans-serif;background:#06222e;color:#dff;margin:0;padding:16px}
 h1{font-size:20px;text-align:center}
 .grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(140px,1fr));gap:12px;margin:16px 0}
 .card{background:#0d3a4d;border-radius:12px;padding:16px;text-align:center}
 .val{font-size:28px;font-weight:bold}.unit{font-size:13px;opacity:.8}
 .alarm{color:#ff6b6b}
 .ctrl{background:#0d3a4d;border-radius:12px;padding:16px;margin:8px 0}
 button{background:#1ca3c4;border:none;color:#fff;padding:10px 16px;border-radius:8px;cursor:pointer;margin:4px}
 button.off{background:#777}
 label{display:inline-block;width:190px}input{width:70px;padding:4px;border-radius:6px;border:none}
 .row{margin:6px 0}
</style></head><body>
<h1>🐟 Мониторинг воды в аквакультуре</h1>
<div class="grid">
 <div class="card"><div class="unit">Темп. воды</div><div class="val"><span id="t">--</span>°C</div></div>
 <div class="card"><div class="unit">pH</div><div class="val"><span id="p">--</span></div></div>
 <div class="card"><div class="unit">Уровень</div><div class="val"><span id="lv">--</span>%</div></div>
</div>
<div id="al" class="ctrl alarm" style="display:none">⚠ pH вне допустимого диапазона!</div>
<div class="ctrl"><b>Режим:</b> <button id="mode" onclick="send({cmd:'mode'})">--</button></div>
<div class="ctrl"><b>Аэратор:</b> <span id="aer">--</span>
 <button onclick="send({cmd:'aer',v:1})">Вкл</button><button class="off" onclick="send({cmd:'aer',v:0})">Выкл</button></div>
<div class="ctrl"><b>Насос подкачки:</b> <span id="pump">--</span>
 <button onclick="send({cmd:'pump',v:1})">Вкл</button><button class="off" onclick="send({cmd:'pump',v:0})">Выкл</button></div>
<div class="ctrl"><b>Настройки</b>
 <div class="row"><label>Аэрация при T вкл/выкл</label><input id="aH"><input id="aL"></div>
 <div class="row"><label>pH мин/макс</label><input id="pL"><input id="pH2"></div>
 <div class="row"><label>Уровень вкл/выкл, %</label><input id="lL"><input id="lH"></div>
 <button onclick="saveCfg()">Сохранить</button>
</div>
<script>
 let ws=new WebSocket('ws://'+location.hostname+':81/');
 ws.onmessage=e=>{let d=JSON.parse(e.data);
  t.textContent=d.t.toFixed(1);p.textContent=d.p.toFixed(2);lv.textContent=Math.round(d.lv);
  aer.textContent=d.aer?'ВКЛ':'выкл';pump.textContent=d.pump?'ВКЛ':'выкл';
  al.style.display=d.alarm?'block':'none';
  mode.textContent=d.auto?'АВТО':'РУЧНОЙ';mode.className=d.auto?'':'off';
  if(document.activeElement.tagName!='INPUT'){
   aH.value=d.aH;aL.value=d.aL;pL.value=d.pL;pH2.value=d.pH;lL.value=d.lL;lH.value=d.lH;}
 };
 function send(o){ws.send(JSON.stringify(o));}
 function saveCfg(){send({cmd:'cfg',aH:+aH.value,aL:+aL.value,pL:+pL.value,pH:+pH2.value,lL:+lL.value,lH:+lH.value});}
</script></body></html>
)rawliteral";

void loadSettings(); void saveSettings();
void readSensors(); void applyControl(); void broadcastState();
void onWsEvent(uint8_t, WStype_t, uint8_t*, size_t);

void setup() {
  Serial.begin(115200);
  pinMode(PIN_RELAY_AER, OUTPUT);
  pinMode(PIN_RELAY_PUMP, OUTPUT);
  digitalWrite(PIN_RELAY_AER, RELAY_OFF);
  digitalWrite(PIN_RELAY_PUMP, RELAY_OFF);
  analogReadResolution(12);
  sensors.begin();
  loadSettings();

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(400); Serial.print("."); }
  if (WiFi.status() == WL_CONNECTED) { Serial.print("\nIP: "); Serial.println(WiFi.localIP()); }
  else { WiFi.softAP("Aquaculture", "12345678"); Serial.print("\nAP IP: "); Serial.println(WiFi.softAPIP()); }

  server.on("/", []() { server.send_P(200, "text/html", INDEX_HTML); });
  server.begin();
  webSocket.begin();
  webSocket.onEvent(onWsEvent);
  aerTimer = millis();
}

void loop() {
  server.handleClient();
  webSocket.loop();

  if (millis() - lastRead >= PERIOD) {
    lastRead = millis();
    readSensors();
    applyControl();
    broadcastState();
  }
  // Защита насоса по времени
  if (pumpState && (millis() - pumpStart >= MAX_PUMP_MS)) {
    pumpState = false;
    digitalWrite(PIN_RELAY_PUMP, RELAY_OFF);
    Serial.println("Насос остановлен по таймауту (защита)");
  }
}

void readSensors() {
  sensors.requestTemperatures();
  float t = sensors.getTempCByIndex(0);
  if (t > -100) gTemp = t;

  // pH из напряжения на ADC
  int raw = analogRead(PIN_PH);
  float voltage = raw * 3.3 / 4095.0;
  gPH = PH_K * voltage + PH_B;
  gPH = constrain(gPH, 0, 14);

  // Уровень в %
  int lraw = analogRead(PIN_LEVEL);
  gLevel = map(lraw, LEVEL_EMPTY, LEVEL_FULL, 0, 100);
  gLevel = constrain(gLevel, 0, 100);

  phAlarm = (gPH < cfg.phLow || gPH > cfg.phHigh);
}

void applyControl() {
  if (!cfg.autoMode) return;

  // Аэратор: периодический цикл + принудительно при перегреве воды
  bool forceAer = false;
  static bool tempForce = false;
  if (!tempForce && gTemp > cfg.tempAerOn) tempForce = true;
  if (tempForce && gTemp < cfg.tempAerOff) tempForce = false;
  forceAer = tempForce;

  unsigned long elapsed = millis() - aerTimer;
  if (aerState) {
    if (elapsed >= AER_ON_MS && !forceAer) { aerState = false; aerTimer = millis(); }
  } else {
    if (elapsed >= AER_OFF_MS || forceAer) { aerState = true; aerTimer = millis(); }
  }
  digitalWrite(PIN_RELAY_AER, aerState ? RELAY_ON : RELAY_OFF);

  // Насос подкачки по уровню (гистерезис)
  if (!pumpState) {
    if (gLevel < cfg.levelLow) { pumpState = true; pumpStart = millis(); }
  } else {
    if (gLevel >= cfg.levelHigh) pumpState = false;
  }
  digitalWrite(PIN_RELAY_PUMP, pumpState ? RELAY_ON : RELAY_OFF);
}

void broadcastState() {
  StaticJsonDocument<384> doc;
  doc["t"] = gTemp; doc["p"] = gPH; doc["lv"] = gLevel;
  doc["aer"] = aerState; doc["pump"] = pumpState;
  doc["alarm"] = phAlarm; doc["auto"] = cfg.autoMode;
  doc["aH"] = cfg.tempAerOn; doc["aL"] = cfg.tempAerOff;
  doc["pL"] = cfg.phLow; doc["pH"] = cfg.phHigh;
  doc["lL"] = cfg.levelLow; doc["lH"] = cfg.levelHigh;
  char buf[384];
  size_t n = serializeJson(doc, buf);
  webSocket.broadcastTXT(buf, n);
}

void onWsEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t len) {
  if (type != WStype_TEXT) return;
  StaticJsonDocument<384> doc;
  if (deserializeJson(doc, payload, len)) return;
  String cmd = doc["cmd"] | "";
  if (cmd == "mode") { cfg.autoMode = !cfg.autoMode; saveSettings(); }
  else if (cmd == "aer") { cfg.autoMode = false; aerState = doc["v"]; digitalWrite(PIN_RELAY_AER, aerState ? RELAY_ON : RELAY_OFF); }
  else if (cmd == "pump") { cfg.autoMode = false; pumpState = doc["v"]; if(pumpState) pumpStart=millis(); digitalWrite(PIN_RELAY_PUMP, pumpState ? RELAY_ON : RELAY_OFF); }
  else if (cmd == "cfg") {
    cfg.tempAerOn = doc["aH"]; cfg.tempAerOff = doc["aL"];
    cfg.phLow = doc["pL"]; cfg.phHigh = doc["pH"];
    cfg.levelLow = doc["lL"]; cfg.levelHigh = doc["lH"];
    saveSettings();
  }
  broadcastState();
}

void loadSettings() {
  prefs.begin("aqua", true);
  cfg.tempAerOn = prefs.getFloat("aH", cfg.tempAerOn);
  cfg.tempAerOff = prefs.getFloat("aL", cfg.tempAerOff);
  cfg.phLow = prefs.getFloat("pL", cfg.phLow);
  cfg.phHigh = prefs.getFloat("pH", cfg.phHigh);
  cfg.levelLow = prefs.getFloat("lL", cfg.levelLow);
  cfg.levelHigh = prefs.getFloat("lH", cfg.levelHigh);
  cfg.autoMode = prefs.getBool("auto", cfg.autoMode);
  prefs.end();
}

void saveSettings() {
  prefs.begin("aqua", false);
  prefs.putFloat("aH", cfg.tempAerOn);
  prefs.putFloat("aL", cfg.tempAerOff);
  prefs.putFloat("pL", cfg.phLow);
  prefs.putFloat("pH", cfg.phHigh);
  prefs.putFloat("lL", cfg.levelLow);
  prefs.putFloat("lH", cfg.levelHigh);
  prefs.putBool("auto", cfg.autoMode);
  prefs.end();
}
