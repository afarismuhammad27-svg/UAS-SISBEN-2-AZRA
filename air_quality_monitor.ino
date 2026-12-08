/*********************************************
  Program: Kualitas Udara - Final (Timer + FreeRTOS + Watchdog + Webserver + Open-Meteo API + NVS Storage)
  Input   : Sensor MQ-135, DHT11, API Open-Meteo
  Output  : OLED LCD, Webserver lokal (browser)
  Chip    : ESP32 Devkit
  ------------------------------------------
  Koneksi MQ-135 --> GPIO34 (A0)
  Koneksi dht11  --> GPIO15
  OLED SCL       --> 22
  OLED SDA       --> 21
*********************************************/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>      // install versi terbaru (7.x) lewat Library Manager
#include <WebServer.h>
#include <Preferences.h>
#include <esp_task_wdt.h>

#include <MQ135.h>
#include <Wire.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_GFX.h>
#include <DHT.h>

// ---------- KONFIGURASI ----------
char ssid[] = "ISI DENGAN NAMA WIPI ANDA";              // ganti sesuai WiFi/hotspot anda
char pass[] = "ISI DENGAN PASS ANDA";
#define LOKASI_LAT -6.2778
#define LOKASI_LON 106.9391
// ----------------------------------

#define OLED_WIDTH 128
#define OLED_HEIGHT 64
#define OLED_ADDR   0x3C
#define PIN_MQ135 34
#define DHTPIN 15
#define DHTTYPE DHT11
#define WDT_TIMEOUT_MS 15000
#define HISTORY_SIZE 20

MQ135 mq135_sensor(PIN_MQ135);
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT);
DHT dht(DHTPIN, DHTTYPE);
WebServer server(80);
Preferences prefs;

float rzero;
float correctedRZero;
float resistance;
float ppm;
float correctedPPM;
float humi, temp;

float threshold1 = 1000.0; // diisi dari Preferences pas setup()
float threshold2 = 2000.0;

//======== struct buat lewat queue (TaskSensor -> TaskOutput) ========
struct SensorData {
  float temp;
  float humi;
  float correctedPPM;
};

//======== data yang dibagi antar task/webserver, dilindungi mutex ========
struct LatestData {
  float temp = 0;
  float humi = 0;
  float correctedPPM = 0;
  String status = "Belum ada data";
  bool bmkgValid = false;
  float bmkgTemp = 0;
  float bmkgHumi = 0;
  String bmkgDesc = "-";
  unsigned long lastSensorUpdate = 0;
  unsigned long lastBMKGUpdate = 0;
};
LatestData latestData;
SemaphoreHandle_t dataMutex;

//======== riwayat PPM buat grafik (disimpan di RAM, bukan flash) ========
float ppmHistory[HISTORY_SIZE] = {0};
int historyIndex = 0;
int historyCount = 0;

hw_timer_t *timer = NULL;
SemaphoreHandle_t timerSemaphore;
QueueHandle_t dataQueue;

//======== ISR timer, tiap 3 detik ========
void IRAM_ATTR onTimer() {
  BaseType_t xHigherPriorityTaskWoken = pdFALSE;
  xSemaphoreGiveFromISR(timerSemaphore, &xHigherPriorityTaskWoken);
  if (xHigherPriorityTaskWoken) portYIELD_FROM_ISR();
}

//=================== LOGIC SENSOR (TIDAK DIUBAH) ===================
void readDHT11()
{
  humi = dht.readHumidity();
  temp = dht.readTemperature();
  if (isnan(humi) || isnan(temp)) {
    Serial.println("DHT11 tidak terbaca... !");
    return;
  }
  else{
  Serial.print("Temperature:");
  Serial.print(temp);
  Serial.print(" C,");
  Serial.print("\t Humidity:");
  Serial.print(humi);
  Serial.println(" %RH");
  }
}

void readMQ135()
{
  rzero = mq135_sensor.getRZero();
  correctedRZero = mq135_sensor.getCorrectedRZero(temp, humi);
  resistance = mq135_sensor.getResistance();
  ppm = (mq135_sensor.getPPM()/10);
  correctedPPM = (mq135_sensor.getCorrectedPPM(temp, humi)/10);

  Serial.print("MQ135 RZero: ");
  Serial.print(rzero);
  Serial.print("\t Corrected RZero: ");
  Serial.print(correctedRZero);
  Serial.print("\t Resistance: ");
  Serial.print(resistance);
  Serial.print("\t PPM: ");
  Serial.print(ppm);
  Serial.print("\t Corrected PPM: ");
  Serial.print(correctedPPM);
  Serial.println("ppm");
  Serial.println();
}

//======== helper: klasifikasi kualitas udara, pakai threshold dari NVS ========
String getStatusText(float ppmValue, float t1, float t2) {
  if (ppmValue <= t1) return "Fresh Air";
  else if (ppmValue <= t2) return "Poor Air";
  else return "Danger!!";
}

//======== Ambil data cuaca pembanding dari Open-Meteo ========
bool fetchExternalWeather(float &outTemp, float &outHumi, String &outDesc) {
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" + String(LOKASI_LAT, 4)
              + "&longitude=" + String(LOKASI_LON, 4)
              + "&current=temperature_2m,relative_humidity_2m,weather_code";
  http.begin(client, url);
  int httpCode = http.GET();
  bool success = false;

  if (httpCode == 200) {
    String payload = http.getString();
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, payload);
    if (!err) {
      outTemp = doc["current"]["temperature_2m"].as<float>();
      outHumi = doc["current"]["relative_humidity_2m"].as<float>();
      outDesc = "Open-Meteo";
      success = true;
    } else {
      Serial.print("JSON parse error: ");
      Serial.println(err.c_str());
    }
  } else {
    Serial.print("Weather API HTTP error code: ");
    Serial.println(httpCode);
  }
  http.end();
  return success;
}

//======== Task 1 - baca sensor tiap kali timer bunyi ========
void TaskSensor(void *parameter) {
  esp_task_wdt_add(NULL);
  for (;;) {
    if (xSemaphoreTake(timerSemaphore, portMAX_DELAY) == pdTRUE) {
      readDHT11();
      readMQ135();

      SensorData data = { temp, humi, correctedPPM };
      xQueueSend(dataQueue, &data, portMAX_DELAY);
      esp_task_wdt_reset();
    }
  }
}

//======== Task 2 - update OLED + simpan ke latestData (buat webserver) ========
void TaskOutput(void *parameter) {
  esp_task_wdt_add(NULL);
  SensorData data;
  for (;;) {
    if (xQueueReceive(dataQueue, &data, portMAX_DELAY) == pdTRUE) {
      String status = getStatusText(data.correctedPPM, threshold1, threshold2);

      xSemaphoreTake(dataMutex, portMAX_DELAY);
      latestData.temp = data.temp;
      latestData.humi = data.humi;
      latestData.correctedPPM = data.correctedPPM;
      latestData.status = status;
      latestData.lastSensorUpdate = millis();

      ppmHistory[historyIndex] = data.correctedPPM;
      historyIndex = (historyIndex + 1) % HISTORY_SIZE;
      if (historyCount < HISTORY_SIZE) historyCount++;
      xSemaphoreGive(dataMutex);

      display.clearDisplay();
      display.setCursor(0,16);
      display.setTextSize(2);
      display.setTextColor(WHITE);
      display.print("AQ:");
      display.print(data.correctedPPM);
      display.setTextSize(1);
      display.println(" PPM");
      display.display();

      display.setCursor(0,33);
      display.setTextSize(2);
      display.print("TP:");
      display.print(data.temp);
      display.setTextSize(1);
      display.println(" C");
      display.display();

      display.setCursor(0,50);
      display.setTextSize(2);
      display.print("RH:");
      display.print(data.humi);
      display.setTextSize(1);
      display.println(" %");
      display.display();

      display.setTextSize(2);
      display.setCursor(0,0);
      display.println(status);
      display.display();

      esp_task_wdt_reset();
    }
  }
}

//======== Task 3 - tarik data Open-Meteo tiap 15 menit ========
void TaskBMKG(void *parameter) {
  for (;;) {
    float bTemp, bHumi;
    String bDesc;
    bool ok = fetchExternalWeather(bTemp, bHumi, bDesc);

    xSemaphoreTake(dataMutex, portMAX_DELAY);
    latestData.bmkgValid = ok;
    if (ok) {
      latestData.bmkgTemp = bTemp;
      latestData.bmkgHumi = bHumi;
      latestData.bmkgDesc = bDesc;
      latestData.lastBMKGUpdate = millis();
    }
    xSemaphoreGive(dataMutex);

    vTaskDelay(pdMS_TO_TICKS(15UL * 60UL * 1000UL)); // tiap 15 menit
  }
}

//======== WEBSERVER: halaman utama ========
void handleRoot() {
  String html = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<title>Monitoring Kualitas Udara</title>
<meta name="viewport" content="width=device-width, initial-scale=1">
<style>
  * { box-sizing: border-box; }
  body { font-family: 'Segoe UI', Arial, sans-serif; background:#121212; color:#eee; margin:0; padding:16px; }
  .container { max-width:480px; margin:0 auto; }
  h2 { text-align:center; font-weight:600; margin-bottom:4px; }
  .updated { text-align:center; color:#777; font-size:0.8em; margin-bottom:16px; }
  .card { background:#1e1e1e; border-radius:14px; padding:18px; margin-bottom:14px; box-shadow:0 2px 8px rgba(0,0,0,0.3); }
  .status-row { display:flex; align-items:center; justify-content:center; gap:10px; margin-bottom:14px; }
  .dot { width:16px; height:16px; border-radius:50%; background:#777; flex-shrink:0; }
  .status-text { font-size:1.5em; font-weight:700; }
  .grid { display:grid; grid-template-columns:repeat(3,1fr); gap:10px; text-align:center; }
  .grid .item { background:#262626; border-radius:10px; padding:10px 4px; }
  .grid .icon { font-size:1.4em; }
  .grid .val { font-size:1.2em; font-weight:700; margin-top:2px; }
  .grid .lbl { font-size:0.72em; color:#999; margin-top:2px; }
  .label { color:#888; font-size:0.85em; margin-bottom:4px; }
  .compare-row { display:flex; justify-content:space-around; text-align:center; }
  .compare-row .col { flex:1; }
  .compare-row .val { font-size:1.3em; font-weight:700; }
  canvas { width:100%; height:120px; display:block; }
  a.btn { display:block; text-align:center; background:#2a2a2a; color:#4db8ff; text-decoration:none; padding:12px; border-radius:10px; font-weight:600; }
  footer { font-size:0.72em; color:#666; text-align:center; margin-top:10px; }
</style>
</head>
<body>
<div class="container">
  <h2>🌫️ Monitoring Kualitas Udara</h2>
  <div class="updated">Terakhir diperbarui: <span id="updatedTime">-</span></div>

  <div class="card">
    <div class="status-row">
      <div class="dot" id="statusDot"></div>
      <div class="status-text" id="status">-</div>
    </div>
    <div class="grid">
      <div class="item">
        <div class="icon">💨</div>
        <div class="val" id="ppm">-</div>
        <div class="lbl">Gas (ppm)</div>
      </div>
      <div class="item">
        <div class="icon">🌡️</div>
        <div class="val" id="temp">-</div>
        <div class="lbl">Suhu (°C)</div>
      </div>
      <div class="item">
        <div class="icon">💧</div>
        <div class="val" id="humi">-</div>
        <div class="lbl">Kelembaban (%)</div>
      </div>
    </div>
  </div>

  <div class="card">
    <div class="label">Tren Gas (ppm) — 20 bacaan terakhir</div>
    <canvas id="chart" width="440" height="120"></canvas>
  </div>

  <div class="card">
    <div class="label">Pembanding Cuaca (Open-Meteo)</div>
    <div class="compare-row">
      <div class="col">
        <div class="val" id="extTemp">-</div>
        <div class="lbl">Suhu (°C)</div>
      </div>
      <div class="col">
        <div class="val" id="extHumi">-</div>
        <div class="lbl">Kelembaban (%)</div>
      </div>
    </div>
  </div>

  <a class="btn" href="/settings">⚙️ Atur Threshold</a>
  <footer>Sumber data cuaca pembanding: Open-Meteo (open-meteo.com)</footer>
</div>

<script>
function statusColor(s) {
  if (s.indexOf('Fresh') === 0) return '#4caf50';
  if (s.indexOf('Poor') === 0) return '#ffc107';
  if (s.indexOf('Danger') === 0) return '#f44336';
  return '#777';
}

function drawChart(data) {
  const canvas = document.getElementById('chart');
  const ctx = canvas.getContext('2d');
  const w = canvas.width, h = canvas.height;
  ctx.clearRect(0, 0, w, h);
  if (!data || data.length < 2) return;

  const max = Math.max(...data, 1);
  const min = Math.min(...data, 0);
  const range = (max - min) || 1;
  const stepX = w / (data.length - 1);

  ctx.strokeStyle = '#4db8ff';
  ctx.lineWidth = 2;
  ctx.beginPath();
  data.forEach((v, i) => {
    const x = i * stepX;
    const y = h - ((v - min) / range) * (h - 10) - 5;
    if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
  });
  ctx.stroke();
}

function refresh() {
  fetch('/data').then(r => r.json()).then(d => {
    document.getElementById('status').innerText = d.status;
    document.getElementById('statusDot').style.background = statusColor(d.status);
    document.getElementById('ppm').innerText = d.ppm;
    document.getElementById('temp').innerText = d.temp;
    document.getElementById('humi').innerText = d.humi;
    document.getElementById('extTemp').innerText = d.bmkgValid ? d.bmkgTemp : '-';
    document.getElementById('extHumi').innerText = d.bmkgValid ? d.bmkgHumi : '-';
    document.getElementById('updatedTime').innerText = new Date().toLocaleTimeString();
    drawChart(d.history);
  });
}
setInterval(refresh, 3000);
refresh();
</script>
</body>
</html>
)rawliteral";
  server.send(200, "text/html; charset=utf-8", html);
}

//======== WEBSERVER: endpoint JSON data real-time ========
void handleData() {
  xSemaphoreTake(dataMutex, portMAX_DELAY);
  String json = "{";
  json += "\"temp\":" + String(latestData.temp, 1) + ",";
  json += "\"humi\":" + String(latestData.humi, 1) + ",";
  json += "\"ppm\":" + String(latestData.correctedPPM, 2) + ",";
  json += "\"status\":\"" + latestData.status + "\",";
  json += "\"bmkgValid\":" + String(latestData.bmkgValid ? "true" : "false") + ",";
  json += "\"bmkgTemp\":" + String(latestData.bmkgTemp, 1) + ",";
  json += "\"bmkgHumi\":" + String(latestData.bmkgHumi, 1) + ",";
  json += "\"bmkgDesc\":\"" + latestData.bmkgDesc + "\",";

  json += "\"history\":[";
  int startIdx = (historyIndex - historyCount + HISTORY_SIZE) % HISTORY_SIZE;
  for (int i = 0; i < historyCount; i++) {
    int idx = (startIdx + i) % HISTORY_SIZE;
    json += String(ppmHistory[idx], 2);
    if (i < historyCount - 1) json += ",";
  }
  json += "]";
  json += "}";
  xSemaphoreGive(dataMutex);
  server.send(200, "application/json", json);
}

//======== WEBSERVER: halaman settings threshold ========
void handleSettingsPage() {
  xSemaphoreTake(dataMutex, portMAX_DELAY);
  float t1 = threshold1, t2 = threshold2;
  xSemaphoreGive(dataMutex);

  String html = "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<style>*{box-sizing:border-box;}body{font-family:Arial;background:#121212;color:#eee;padding:16px;}";
  html += ".container{max-width:420px;margin:0 auto;}";
  html += ".card{background:#1e1e1e;border-radius:14px;padding:20px;}";
  html += "input{padding:10px;width:100%;border-radius:8px;border:1px solid #444;background:#262626;color:#eee;margin-top:6px;}";
  html += "label{font-size:0.9em;color:#aaa;}";
  html += "button{padding:12px;width:100%;border-radius:10px;border:none;background:#4db8ff;color:#121212;font-weight:700;margin-top:16px;}";
  html += "a{color:#4db8ff;text-decoration:none;}</style></head><body>";
  html += "<div class='container'><h2>⚙️ Atur Threshold</h2><div class='card'>";
  html += "<form action='/save' method='POST'>";
  html += "<label>Batas Poor Air (ppm)</label><input type='number' name='t1' value='" + String(t1,0) + "'>";
  html += "<label>Batas Danger (ppm)</label><input type='number' name='t2' value='" + String(t2,0) + "'>";
  html += "<button type='submit'>Simpan</button>";
  html += "</form></div>";
  html += "<p style='text-align:center;margin-top:14px;'><a href='/'>← Kembali ke Dashboard</a></p>";
  html += "</div></body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

void handleSaveSettings() {
  if (server.hasArg("t1") && server.hasArg("t2")) {
    float newT1 = server.arg("t1").toFloat();
    float newT2 = server.arg("t2").toFloat();

    xSemaphoreTake(dataMutex, portMAX_DELAY);
    threshold1 = newT1;
    threshold2 = newT2;
    xSemaphoreGive(dataMutex);

    prefs.putFloat("thresh1", newT1);
    prefs.putFloat("thresh2", newT2);

    server.sendHeader("Location", "/settings");
    server.send(303);
  } else {
    server.send(400, "text/plain", "Parameter tidak lengkap");
  }
}

//=======================
void setup() {
  Serial.begin(115200);

  display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(WHITE);
  display.setCursor(0,0);
  display.println("ESP32 Devkit V1");
  display.println("Monitoring");
  display.println("Kualitas Udara");
  display.display();

  dht.begin();

  // --- Nonvolatile storage: load threshold ---
  prefs.begin("airquality", false);
  threshold1 = prefs.getFloat("thresh1", 1000.0);
  threshold2 = prefs.getFloat("thresh2", 2000.0);

  dataMutex = xSemaphoreCreateMutex();
  timerSemaphore = xSemaphoreCreateBinary();
  dataQueue = xQueueCreate(5, sizeof(SensorData));

  // --- WiFi ---
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, pass);
  Serial.print("Menghubungkan ke WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("Terhubung. Buka di browser: http://");
  Serial.println(WiFi.localIP());

  display.clearDisplay();
  display.setCursor(0,0);
  display.println("WiFi Connected");
  display.println(WiFi.localIP().toString());
  display.display();
  delay(2000);

  // --- Timer interrupt ---
  timer = timerBegin(1000000);
  timerAttachInterrupt(timer, &onTimer);
  timerAlarm(timer, 3000000, true, 0);

  // --- Webserver ---
  server.on("/", handleRoot);
  server.on("/data", handleData);
  server.on("/settings", HTTP_GET, handleSettingsPage);
  server.on("/save", HTTP_POST, handleSaveSettings);
  server.begin();

  // --- Watchdog ---
  esp_task_wdt_config_t wdtConfig = {
    .timeout_ms = WDT_TIMEOUT_MS,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_init(&wdtConfig) == ESP_ERR_INVALID_STATE) {
    esp_task_wdt_reconfigure(&wdtConfig);
  }
  esp_task_wdt_add(NULL);

  // --- Tasks ---
  xTaskCreate(TaskSensor, "TaskSensor", 4096, NULL, 1, NULL);
  xTaskCreate(TaskOutput, "TaskOutput", 8192, NULL, 1, NULL);
  xTaskCreate(TaskBMKG, "TaskBMKG", 12288, NULL, 1, NULL);
}

void loop() {
  server.handleClient();
  esp_task_wdt_reset();
  delay(10);
}
