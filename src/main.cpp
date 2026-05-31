
/*
 * ============================================================
 * INCUBATEUR NEONATAL - Code Principal
 * Plateforme : ESP32 via PlatformIO / Arduino
 * Auteur : Projet Incubateur NÃ©onatal
 *
 * Composants supportÃ©s (le code fonctionne sans tous les composants) :
 * - DS18B20 : capteur tempÃ©rature (GPIO4)
 * - DHT22 : capteur temp + humiditÃ© (GPIO23)
 * - Relais : ventilateur (GPIO26)
 * - MOSFET : humidificateur ()
 * - LED rouge : alarme (GPIO14)
 * - LED verte : Ã©tat OK (GPIO2)
 * - Buzzer : alarme sonore (GPIO13)
 * Communication : WiFi + WebSocket + HTTP REST
 * ============================================================
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <ArduinoJson.h>
#include <SPIFFS.h>
#include <time.h>

// ---- BibliothÃ¨ques capteurs (commenter si non installÃ©es) ----
// #define HAS_DS18B20 // DÃ©commenter si DS18B20 prÃ©sent
// #define HAS_DHT22 // DÃ©commenter si DHT22 prÃ©sent

#ifdef HAS_DS18B20
  #include <OneWire.h>
  #include <DallasTemperature.h>
#endif

#ifdef HAS_DHT22
  #include <DHT.h>
#endif

// ============================================================
// CONFIGURATION WIFI (modifier avant flash)
// ============================================================
const char* WIFI_SSID = "Viens pirater C'est Anicet";
const char* WIFI_PASSWORD = "anicet@1234#";

// ============================================================
// SEUILS CLINIQUES NEONATAUX (modifiables via API)
// ============================================================
struct Thresholds {
  float tempMin = 36.0; // Â°C
  float tempMax = 37.5; // Â°C
  float humidMin = 50.0; // %
  float humidMax = 70.0; // %
  float incubTempMin = 32.0; // Â°C tempÃ©rature enceinte
  float incubTempMax = 36.0; // Â°C tempÃ©rature enceinte
};
Thresholds thresholds;

// ============================================================
// BROCHES GPIO
// ============================================================
#define PIN_DS18B20 4
#define PIN_DHT22 23
#define PIN_RELAY_FAN 26
#define PIN_MOSFET_HUM 25
#define PIN_LED_RED 14
#define PIN_LED_GREEN 2
#define PIN_BUZZER 13

// ============================================================
// Ã‰TAT SYSTÃˆME
// ============================================================
struct SensorData {
  float tempDS18B20 = -999.0; // -999 = non disponible
  float tempDHT22 = -999.0;
  float humidity = -999.0;
  bool fanActive = false;
  bool humidActive = false;
  bool alarmActive = false;
  bool systemOK = true;
  String alarmReason = "";
  unsigned long uptime = 0;
  String timestamp = "";
};
SensorData sensorData;

// Historique circulaire (60 entrÃ©es = 1 minute si refresh 1s)
#define HISTORY_SIZE 120
struct HistoryEntry {
  unsigned long ts;
  float tempIncub;
  float tempBaby;
  float humidity;
};
HistoryEntry history[HISTORY_SIZE];
int historyIndex = 0;
int historyCount = 0;

// ============================================================
// OBJETS
// ============================================================
WebServer server(80);
WebSocketsServer webSocket(81);

#ifdef HAS_DS18B20
  OneWire oneWire(PIN_DS18B20);
  DallasTemperature ds18b20(&oneWire);
#endif

#ifdef HAS_DHT22
  DHT dht(PIN_DHT22, DHT22);
#endif

// ============================================================
// SIMULATION (si capteurs absents)
// ============================================================
float simTempIncub = 34.5;
float simTempBaby = 36.8;
float simHumid = 60.0;
unsigned long lastSimUpdate = 0;

void updateSimulation() {
  if (millis() - lastSimUpdate < 3000) return;
  lastSimUpdate = millis();
  // LÃ©gÃ¨re variation alÃ©atoire rÃ©aliste
  simTempIncub += ((float)random(-10, 10)) / 100.0;
  simTempBaby += ((float)random(-5, 5)) / 100.0;
  simHumid += ((float)random(-20, 20)) / 100.0;
  simTempIncub = constrain(simTempIncub, 30.0, 38.0);
  simTempBaby = constrain(simTempBaby, 35.0, 39.5);
  simHumid = constrain(simHumid, 40.0, 80.0);
}

// ============================================================
// LECTURE CAPTEURS
// ============================================================
void readSensors() {
  #ifdef HAS_DS18B20
    ds18b20.requestTemperatures();
    float t = ds18b20.getTempCByIndex(0);
    sensorData.tempDS18B20 = (t != DEVICE_DISCONNECTED_C) ? t : -999.0;
  #else
    updateSimulation();
    sensorData.tempDS18B20 = simTempIncub;
  #endif

  #ifdef HAS_DHT22
    float t2 = dht.readTemperature();
    float h = dht.readHumidity();
    sensorData.tempDHT22 = isnan(t2) ? -999.0 : t2;
    sensorData.humidity = isnan(h) ? -999.0 : h;
  #else
    sensorData.tempDHT22 = simTempBaby;
    sensorData.humidity = simHumid;
  #endif

  sensorData.uptime = millis() / 1000;

  // Horodatage (si NTP disponible)
  struct tm timeinfo;
  if (getLocalTime(&timeinfo)) {
    char buf[25];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &timeinfo);
    sensorData.timestamp = String(buf);
  } else {
    sensorData.timestamp = "T+" + String(sensorData.uptime) + "s";
  }
}

// ============================================================
// LOGIQUE DE CONTRÃ”LE
// ============================================================
void controlActuators() {
  bool alarm = false;
  String reason = "";

  // --- Ventilateur : activer si temp enceinte trop haute ---
  float tempIncub = sensorData.tempDS18B20;
  if (tempIncub != -999.0) {
    bool fanNeeded = (tempIncub > thresholds.incubTempMax);
    if (fanNeeded != sensorData.fanActive) {
      sensorData.fanActive = fanNeeded;
      digitalWrite(PIN_RELAY_FAN, fanNeeded ? HIGH : LOW);
    }
    if (tempIncub > thresholds.incubTempMax + 1.0) {
      alarm = true; reason += "Temp incubateur trop haute. ";
    }
    if (tempIncub < thresholds.incubTempMin - 1.0) {
      alarm = true; reason += "Temp incubateur trop basse. ";
    }
  }

  // --- Humidificateur : activer si humiditÃ© trop basse ---
  float humid = sensorData.humidity;
  if (humid != -999.0) {
    bool humNeeded = (humid < thresholds.humidMin);
    if (humNeeded != sensorData.humidActive) {
      sensorData.humidActive = humNeeded;
      digitalWrite(PIN_MOSFET_HUM, humNeeded ? HIGH : LOW);
    }
    if (humid < thresholds.humidMin - 10.0) {
      alarm = true; reason += "HumiditÃ© critique. ";
    }
    if (humid > thresholds.humidMax + 10.0) {
      alarm = true; reason += "HumiditÃ© trop Ã©levÃ©e. ";
    }
  }

  // --- Alarme tempÃ©rature bÃ©bÃ© (DHT22) ---
  float tempBaby = sensorData.tempDHT22;
  if (tempBaby != -999.0) {
    if (tempBaby > thresholds.tempMax + 0.5) {
      alarm = true; reason += "Hyperthermie bÃ©bÃ©! ";
    }
    if (tempBaby < thresholds.tempMin - 0.5) {
      alarm = true; reason += "Hypothermie bÃ©bÃ©! ";
    }
  }

  // --- Application alarme ---
  sensorData.alarmActive = alarm;
  sensorData.alarmReason = reason;
  sensorData.systemOK = !alarm;

  digitalWrite(PIN_LED_RED, alarm ? HIGH : LOW);
  digitalWrite(PIN_LED_GREEN, alarm ? LOW : HIGH);

  if (alarm) {
    // Buzzer intermittent (non-bloquant gÃ©rÃ© en loop)
  } else {
    digitalWrite(PIN_BUZZER, LOW);
  }
}

// ============================================================
// HISTORIQUE
// ============================================================
void recordHistory() {
  static unsigned long lastRecord = 0;
  if (millis() - lastRecord < 5000) return; // toutes les 5s
  lastRecord = millis();

  history[historyIndex] = {
    millis() / 1000,
    (sensorData.tempDS18B20 != -999.0) ? sensorData.tempDS18B20 : 0,
    (sensorData.tempDHT22 != -999.0) ? sensorData.tempDHT22 : 0,
    (sensorData.humidity != -999.0) ? sensorData.humidity : 0
  };
  historyIndex = (historyIndex + 1) % HISTORY_SIZE;
  if (historyCount < HISTORY_SIZE) historyCount++;
}

// ============================================================
// JSON PAYLOAD
// ============================================================
String buildStatusJSON() {
  StaticJsonDocument<512> doc;
  doc["ts"] = sensorData.timestamp;
  doc["uptime"] = sensorData.uptime;
  if (sensorData.tempDS18B20 != -999.0) doc["tempIncub"] = sensorData.tempDS18B20;
  else doc["tempIncub"].set(nullptr);
  if (sensorData.tempDHT22 != -999.0) doc["tempBaby"] = sensorData.tempDHT22;
  else doc["tempBaby"].set(nullptr);
  if (sensorData.humidity != -999.0) doc["humidity"] = sensorData.humidity;
  else doc["humidity"].set(nullptr);
  doc["fanActive"] = sensorData.fanActive;
  doc["humidActive"] = sensorData.humidActive;
  doc["alarmActive"] = sensorData.alarmActive;
  doc["alarmReason"] = sensorData.alarmReason;
  doc["systemOK"] = sensorData.systemOK;
  doc["simMode"] = true; // passer Ã false si capteurs rÃ©els

  JsonObject thr = doc.createNestedObject("thresholds");
  thr["tempMin"] = thresholds.tempMin;
  thr["tempMax"] = thresholds.tempMax;
  thr["humidMin"] = thresholds.humidMin;
  thr["humidMax"] = thresholds.humidMax;
  thr["incubTempMin"] = thresholds.incubTempMin;
  thr["incubTempMax"] = thresholds.incubTempMax;

  String out;
  serializeJson(doc, out);
  return out;
}

String buildHistoryJSON() {
  DynamicJsonDocument doc(4096);
  JsonArray arr = doc.createNestedArray("history");
  int start = (historyCount < HISTORY_SIZE) ? 0 : historyIndex;
  for (int i = 0; i < historyCount; i++) {
    int idx = (start + i) % HISTORY_SIZE;
    JsonObject e = arr.createNestedObject();
    e["ts"] = history[idx].ts;
    e["tempIncub"] = history[idx].tempIncub;
    e["tempBaby"] = history[idx].tempBaby;
    e["humidity"] = history[idx].humidity;
  }
  String out;
  serializeJson(doc, out);
  return out;
}

// ============================================================
// ROUTES HTTP
// ============================================================
void setupRoutes() {
  // Autoriser CORS
  auto addCORS = []() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "GET,POST,OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  };

  server.on("/api/status", HTTP_GET, [addCORS]() {
    addCORS();
    server.send(200, "application/json", buildStatusJSON());
  });

  server.on("/api/history", HTTP_GET, [addCORS]() {
    addCORS();
    server.send(200, "application/json", buildHistoryJSON());
  });

  server.on("/api/thresholds", HTTP_POST, [addCORS]() {
    addCORS();
    if (!server.hasArg("plain")) {
      server.send(400, "application/json", "{\"error\":\"no body\"}");
      return;
    }
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) { server.send(400, "application/json", "{\"error\":\"json invalide\"}"); return; }

    if (doc.containsKey("tempMin")) thresholds.tempMin = doc["tempMin"];
    if (doc.containsKey("tempMax")) thresholds.tempMax = doc["tempMax"];
    if (doc.containsKey("humidMin")) thresholds.humidMin = doc["humidMin"];
    if (doc.containsKey("humidMax")) thresholds.humidMax = doc["humidMax"];
    if (doc.containsKey("incubTempMin")) thresholds.incubTempMin = doc["incubTempMin"];
    if (doc.containsKey("incubTempMax")) thresholds.incubTempMax = doc["incubTempMax"];

    server.send(200, "application/json", "{\"status\":\"ok\"}");
  });

  server.on("/api/control", HTTP_POST, [addCORS]() {
    addCORS();
    if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"error\":\"no body\"}"); return; }
    StaticJsonDocument<128> doc;
    deserializeJson(doc, server.arg("plain"));

    if (doc.containsKey("fan")) {
      bool v = doc["fan"];
      sensorData.fanActive = v;
      digitalWrite(PIN_RELAY_FAN, v ? HIGH : LOW);
    }
    if (doc.containsKey("humidifier")) {
      bool v = doc["humidifier"];
      sensorData.humidActive = v;
      digitalWrite(PIN_MOSFET_HUM, v ? HIGH : LOW);
    }
    if (doc.containsKey("resetAlarm") && (bool)doc["resetAlarm"]) {
      sensorData.alarmActive = false;
      sensorData.alarmReason = "";
      digitalWrite(PIN_LED_RED, LOW);
      digitalWrite(PIN_BUZZER, LOW);
    }
    server.send(200, "application/json", "{\"status\":\"ok\"}");
  });

  server.on("/api/info", HTTP_GET, [addCORS]() {
    addCORS();
    StaticJsonDocument<256> doc;
    doc["firmware"] = "1.0.0";
    doc["board"] = "ESP32";
    doc["ip"] = WiFi.localIP().toString();
    doc["rssi"] = WiFi.RSSI();
    doc["freeHeap"] = ESP.getFreeHeap();
    doc["hasDS18B20"] =
      #ifdef HAS_DS18B20
        true;
      #else
        false;
      #endif
    doc["hasDHT22"] =
      #ifdef HAS_DHT22
        true;
      #else
        false;
      #endif
    String out; serializeJson(doc, out);
    server.send(200, "application/json", out);
  });

  // CORS preflight
  server.onNotFound([addCORS]() {
    addCORS();
    if (server.method() == HTTP_OPTIONS) { server.send(204); return; }
    server.send(404, "application/json", "{\"error\":\"route introuvable\"}");
  });
}

// ============================================================
// WEBSOCKET
// ============================================================
void webSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_CONNECTED) {
    Serial.printf("[WS] Client #%u connectÃ©\n", num);
    String payload = buildStatusJSON();
    webSocket.sendTXT(num, payload);
  }
}

void broadcastWS() {
  static unsigned long lastBroadcast = 0;
  if (millis() - lastBroadcast < 1000) return;
  lastBroadcast = millis();
  String payload = buildStatusJSON();
  webSocket.broadcastTXT(payload);
}

// ============================================================
// BUZZER NON-BLOQUANT
// ============================================================
void handleBuzzer() {
  if (!sensorData.alarmActive) return;
  static unsigned long lastBeep = 1;
  static bool beepState = false;
  if (millis() - lastBeep > 500) {
    beepState = !beepState;
    digitalWrite(PIN_BUZZER, beepState ? HIGH : LOW);
    lastBeep = millis();
  }
}

// ============================================================
// SETUP
// ============================================================
void setup() {
  Serial.begin(115200);
  Serial.println("\n=== Incubateur NÃ©onatal - DÃ©marrage ===");

  // GPIO
  pinMode(PIN_RELAY_FAN, OUTPUT); digitalWrite(PIN_RELAY_FAN, LOW);
  pinMode(PIN_MOSFET_HUM, OUTPUT); digitalWrite(PIN_MOSFET_HUM, LOW);
  pinMode(PIN_LED_RED, OUTPUT); digitalWrite(PIN_LED_RED, LOW);
  pinMode(PIN_LED_GREEN, OUTPUT); digitalWrite(PIN_LED_GREEN, HIGH);
  pinMode(PIN_BUZZER, OUTPUT); digitalWrite(PIN_BUZZER, LOW);

  // Capteurs
  #ifdef HAS_DS18B20
    ds18b20.begin();
    Serial.println("[DS18B20] InitialisÃ©");
  #else
    Serial.println("[DS18B20] Mode simulation");
  #endif

  #ifdef HAS_DHT22
    dht.begin();
    Serial.println("[DHT22] InitialisÃ©");
  #else
    Serial.println("[DHT22] Mode simulation");
  #endif

  // WiFi
  Serial.printf("[WiFi] Connexion Ã %s", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500); Serial.print("."); attempts++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WiFi] ConnectÃ© ! IP : %s\n", WiFi.localIP().toString().c_str());
    // NTP
    configTime(3600, 0, "pool.ntp.org");
  } else {
    Serial.println("\n[WiFi] Ã‰chec - mode AP");
    WiFi.softAP("Incubateur-AP", "incubateur123");
    Serial.printf("[AP] IP : %s\n", WiFi.softAPIP().toString().c_str());
  }

  setupRoutes();
  server.begin();
  webSocket.begin();
  webSocket.onEvent(webSocketEvent);

  Serial.println("[HTTP] Serveur dÃ©marrÃ© sur port 80");
  Serial.println("[WS] WebSocket sur port 81");
  Serial.println("=== PrÃªt ===");
}

// ============================================================
// LOOP
// ============================================================
unsigned long lastSensorRead = 0;

void loop() {
  server.handleClient();
  webSocket.loop();

  if (millis() - lastSensorRead > 1000) {
    lastSensorRead = millis();
    readSensors();
    controlActuators();
    recordHistory();
    broadcastWS();

    // Debug sÃ©rie
    Serial.printf("[DATA] TempIncub=%.2fÂ°C | TempBÃ©bÃ©=%.2fÂ°C | Humid=%.1f%% | Alarm=%s\n",
      sensorData.tempDS18B20, sensorData.tempDHT22, sensorData.humidity,
      sensorData.alarmActive ? "OUI" : "non");
  }

  handleBuzzer();
}