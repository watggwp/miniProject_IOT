#include <ESP8266WiFi.h>
#include <PubSubClient.h>
#include <WiFiManager.h>
#include <time.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

/* ===== OTA by URL (keep ONLY this for MQTT-triggered OTA) ===== */
#include <ESP8266httpUpdate.h>

/* ============ USER CONFIG ============ */
#define MQTT_SERVER      "broker.emqx.io"
#define MQTT_PORT        1883
#define MQTT_USERNAME    ""
#define MQTT_PASSWORD    ""
#define MQTT_TOPIC_PUB   "moodeng"
#define MQTT_TOPIC_SUB   "moodeng/command"

#define RELAY_PIN        D1
#define RELAY_ACTIVE_LOW true

// HTTPS endpoint (PHP logger)
const char* PHP_URL = "https://theerawat.lnw.mn/miniproject/mqtt_to_firebase.php";

/* ============ LCD I2C CONFIG ============ */
// I2C ใช้ D6 = SDA, D7 = SCL เพื่อไม่ชน D1 (รีเลย์)
#define I2C_SDA_PIN  D6
#define I2C_SCL_PIN  D7
#define LCD_ADDR     0x27  // ถ้าจอเป็น 0x3F ให้เปลี่ยนตรงนี้
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

/* ============ ACS712-20A (A0) ============ */
#define PIN_ADC                  A0
const float SENSITIVITY_MV_PER_A = 100.0f;   // 20A -> 100 mV/A
const float ADC_FULL_SCALE_V     = 3.20f;    // NodeMCU/WeMos A0 ~3.2V
const float LINE_V_RMS           = 230.0f;   // ใช้คำนวณ Apparent Power
const uint32_t RMS_WINDOW_MS     = 1000;
const uint16_t CALIB_SAMPLES     = 2000;
const float    NOISE_FLOOR_A     = 0.06f;

/* ============ TELEMETRY ============ */
const uint32_t TELE_PERIOD_MS    = 5000;

/* ============ AP CONFIG TIMEOUT (auto reboot) ============ */
const uint32_t AP_TIMEOUT_S      = 90;   // อยู่ในโหมด AP เกินนี้ → auto reboot

/* ============ STATE MACHINE ============ */
enum States { STATE_WIFI_CONNECT, STATE_MQTT_CONNECT, STATE_WAIT,STATE_LOOP };
States State = STATE_WIFI_CONNECT;

/* ============ GLOBALS ============ */
WiFiClient   net;
PubSubClient mqtt(net);
String  clientId;
String  cmdBuffer;
bool    relayState = false;
unsigned long lastReconnectAttempt = 0;
unsigned long lastTele = 0;
float   adcMidCounts = 512.0f;

/* ============ WiFi Watchdog ============ */
unsigned long wifiLostAt = 0;
const uint32_t WIFI_REBOOT_MS = 15000; // หลุดเกิน 15s ให้รีบูต

/* ============ Utils ============ */
inline float adcCountsToVolts(int counts) {
  return (counts / 1023.0f) * ADC_FULL_SCALE_V;
}

void setRelay(bool on, bool publishBack = true) {
  relayState = on;
  int level = RELAY_ACTIVE_LOW ? (on ? LOW : HIGH) : (on ? HIGH : LOW);
  digitalWrite(RELAY_PIN, level);
  Serial.printf("[RELAY] %s\n", on ? "ON" : "OFF");
}

/* ======== Time (NTP) ======== */
String nowTimeString() {
  time_t now = time(nullptr);
  if (now < 1700000000) return String("1970-01-01 00:00:00");
  struct tm tmNow;
  localtime_r(&now, &tmNow);
  char buf[32];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
           tmNow.tm_year + 1900, tmNow.tm_mon + 1, tmNow.tm_mday,
           tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);
  return String(buf);
}

/* ======== LCD helpers ======== */
void lcdShowStatus(const char* line1, const char* line2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line1);
  lcd.setCursor(0, 1);
  lcd.print(line2);
}

void lcdShowRelayAndValues(bool relayOn, float i_rms, float s_va) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(relayOn ? "Relay:ON " : "Relay:OFF");
  // มุมขวาบน: W=WiFi, M=MQTT
  lcd.setCursor(11, 0);
  if (WiFi.status() == WL_CONNECTED) lcd.print("W");
  if (mqtt.connected()) lcd.print("M");
  // บรรทัดล่าง: I และ S
  lcd.setCursor(0, 1);
  char buf[17];
  snprintf(buf, sizeof(buf), "I=%.3f S=%.1f", i_rms, s_va);
  lcd.print(buf);
}

/* ======== ACS712 Block-measure ======== */
void calibrateOffset() {
  double sum = 0.0;
  for (uint16_t i = 0; i < CALIB_SAMPLES; i++) {
    sum += analogRead(PIN_ADC);
    delayMicroseconds(200);
  }
  adcMidCounts = sum / (double)CALIB_SAMPLES;
}

void measureACS712(float &i_rms, float &s_va) {
  uint32_t tStart = millis();
  double sumSquares_V = 0.0;
  uint32_t n = 0;

  while ((millis() - tStart) < RMS_WINDOW_MS) {
    int raw = analogRead(PIN_ADC);
    float centeredCounts = raw - adcMidCounts;
    float v = adcCountsToVolts(centeredCounts);
    sumSquares_V += (double)v * (double)v;
    n++;
    delayMicroseconds(400);
    yield();
  }

  double Vrms_ac = sqrt(sumSquares_V / (double)(n ? n : 1));
  double sensitivity_V_per_A = SENSITIVITY_MV_PER_A / 1000.0;
  double I = Vrms_ac / sensitivity_V_per_A;
  if (fabs(I) < NOISE_FLOOR_A) I = 0.0;
  double S = LINE_V_RMS * I;

  i_rms = (float)I;
  s_va  = (float)S;

  Serial.printf("Vrms(AC_at_A0)=%.4f V | I_RMS=%.3f A | S≈%.1f VA\n", Vrms_ac, i_rms, s_va);

  // drift ช้าๆ
  adcMidCounts = 0.999f * adcMidCounts + 0.001f * analogRead(PIN_ADC);
}

/* ======== HTTPS POST -> PHP ======== */
bool postToPHP(const String& json) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure secureClient;
  secureClient.setInsecure(); // โหมดเร็ว: ไม่ตรวจใบรับรอง

  HTTPClient http;
  if (!http.begin(secureClient, PHP_URL)) {
    Serial.println("[PHP] begin() FAILED (HTTPS)");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  int code = http.POST(json);
  String resp = http.getString();
  http.end();

  Serial.printf("[PHP] HTTPS %d | %s\n", code, resp.c_str());
  return (code > 0 && code < 400);
}

/* ===================== Discord Webhook (NEW) ===================== */
/* ใส่ URL ของ webhook ที่นี่ (ได้จาก Discord > Integrations > Webhooks)
   ตัวอย่าง: "https://discord.com/api/webhooks/<id>/<token>"
   ถ้าเว้นว่างไว้ ฟังก์ชันจะไม่ทำงานและรีเทิร์น false */
const char* DISCORD_WEBHOOK_URL = "https://discord.com/api/webhooks/1427682590294540378/dCYVhCCyBJ_8y5qLmUKz7sja5BTIGZIIud5rZ6pBXfL7N1kcTrqVQ8dcPFoKo0j59y7I";  // <-- ใส่ URL ตรงนี้

// Escape ข้อความสำหรับ JSON
static String jsonEscape(const String& s) {
  String out; out.reserve(s.length()*1.1);
  for (size_t i=0;i<s.length();++i){
    char c = s[i];
    switch(c){
      case '\"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b";  break;
      case '\f': out += "\\f";  break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if ((uint8)c < 0x20) {
          char buf[7]; // \u00XX
          snprintf(buf, sizeof(buf), "\\u%04X", (uint8)c);
          out += buf;
        } else out += c;
    }
  }
  return out;
}

// ส่งข้อความธรรมดาไปที่ Discord Webhook
bool discordWebhookSend(const String& content,
                        const String& username = "",
                        const String& avatar_url = "",
                        bool tts = false)
{
  if (!DISCORD_WEBHOOK_URL || !strlen(DISCORD_WEBHOOK_URL)) return false;
  if (WiFi.status() != WL_CONNECTED) return false;
  if (content.length() == 0) return false;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, DISCORD_WEBHOOK_URL)) {
    Serial.println("[DISCORD] begin() failed");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("User-Agent", "ESP8266-DiscordWebhook/1.0");

  String payload = F("{");
  payload += F("\"content\":\"") + jsonEscape(content) + F("\"");
  if (username.length())   payload += F(",\"username\":\"")   + jsonEscape(username)   + F("\"");
  if (avatar_url.length()) payload += F(",\"avatar_url\":\"") + jsonEscape(avatar_url) + F("\"");
  if (tts)                 payload += F(",\"tts\":true");
  payload += F("}");

  int code = http.POST(payload);
  String resp = http.getString();
  http.end();

  Serial.printf("[DISCORD] HTTPS %d | %s\n", code, resp.c_str());
  if (code == 429) { delay(1500); return false; }
  return (code >= 200 && code < 300);
}

// ส่งแบบ Embed ง่าย ๆ 1 รายการ
bool discordWebhookSendEmbed(const String& title,
                             const String& description,
                             uint32_t color = 0x5865F2, // Discord blurple
                             const String& username = "",
                             const String& avatar_url = "")
{
  if (!DISCORD_WEBHOOK_URL || !strlen(DISCORD_WEBHOOK_URL)) return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, DISCORD_WEBHOOK_URL)) {
    Serial.println("[DISCORD] begin() failed");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("User-Agent", "ESP8266-DiscordWebhook/1.0");

  String payload = F("{");
  if (username.length())   payload += F("\"username\":\"")   + jsonEscape(username)   + F("\",");
  if (avatar_url.length()) payload += F("\"avatar_url\":\"") + jsonEscape(avatar_url) + F("\",");

  payload += F("\"embeds\":[{");
  if (title.length())       payload += F("\"title\":\"")       + jsonEscape(title)       + F("\",");
  if (description.length()) payload += F("\"description\":\"") + jsonEscape(description) + F("\",");
  payload += F("\"color\":") + String(color);
  payload += F("}]}");

  int code = http.POST(payload);
  String resp = http.getString();
  http.end();

  Serial.printf("[DISCORD-EMBED] HTTPS %d | %s\n", code, resp.c_str());
  if (code == 429) { delay(1500); return false; }
  return (code >= 200 && code < 300);
}
/* =================== End Discord Webhook (NEW) =================== */

/* ======== MQTT ======== */
void publishJSON(bool includeMeasure = true) {
  float I = 0.0f, S = 0.0f;
  if (includeMeasure) measureACS712(I, S);

  String payload = String("{\"device\":\"esp8266-acs712\",\"relay\":\"") + 
                    (relayState ? "ON" : "OFF") +
                    "\",\"i_rms\":" + String(I, 3) +
                    ",\"s_va\":" + String(S, 1) +
                    ",\"time\":\"" + nowTimeString() + "\"}";

  if (mqtt.connected()) {
    bool ok = mqtt.publish(MQTT_TOPIC_PUB, payload.c_str());
    Serial.printf("[MQTT] PUB %s (%s)\n", MQTT_TOPIC_PUB, ok ? "ok" : "fail");
  }

  postToPHP(payload);

  // อัปเดตหน้าจอ LCD ทุกครั้งที่ส่ง telemetry
  lcdShowRelayAndValues(relayState, I, S);
}

/* ===== OTA via URL helper (MQTT only) ===== */
void handleOtaFromUrl(const String& url) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[OTA] No WiFi");
    return;
  }
  if (url.length() == 0) {
    Serial.println("[OTA] Empty URL");
    return;
  }

  lcdShowStatus("OTA (URL):", "Fetching...");
  Serial.printf("[OTA] Start from URL: %s\n", url.c_str());
  discordWebhookSendEmbed("OTA Started", "Fetching from URL:\n" + url, 0x00FF00, "ESP-ACS712");

  WiFiClientSecure sclient;
  sclient.setInsecure();

  t_httpUpdate_return ret = ESPhttpUpdate.update(sclient, url);

  switch (ret) {
    case HTTP_UPDATE_FAILED:
      Serial.printf("[OTA] FAILED. err(%d): %s\n", ESPhttpUpdate.getLastError(),
                    ESPhttpUpdate.getLastErrorString().c_str());
      lcdShowStatus("OTA FAILED", ESPhttpUpdate.getLastErrorString().c_str());
      delay(3000);
      break;

    case HTTP_UPDATE_NO_UPDATES:
      Serial.println("[OTA] NO UPDATE");
      lcdShowStatus("OTA", "No update");
      delay(2000);
      break;

    case HTTP_UPDATE_OK:
      Serial.println("[OTA] OK. Rebooting...");
      lcdShowStatus("OTA OK", "Rebooting...");
      break;
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  cmdBuffer = "";
  for (unsigned int i = 0; i < length; i++) cmdBuffer += (char)payload[i];
  cmdBuffer.trim();
  Serial.printf("[MQTT] RX %s : %s\n", topic, cmdBuffer.c_str());

  String u = cmdBuffer; u.toUpperCase();

  // ✅ คำสั่ง REBOOT ผ่าน MQTT: {"cmd":"REBOOT"}
  if (u.indexOf("\"CMD\"") != -1 && u.indexOf("REBOOT") != -1) {
    Serial.println("[MQTT] Received REBOOT command!");
    lcdShowStatus("MQTT CMD:", "REBOOT...");
    discordWebhookSendEmbed("Reboot Command Received", "ESP8266 is rebooting as per MQTT command.", 0xFFFF00, "ESP-ACS712");
    delay(3000);
    ESP.restart();
    return;
  }

  // ✅ คำสั่ง OTA ผ่าน MQTT เท่านั้น: {"cmd":"OTA","url":"https://.../firmware.bin"}
  if (u.indexOf("\"CMD\"") != -1 && u.indexOf("OTA") != -1) {
    int p = cmdBuffer.indexOf("\"url\"");
    if (p >= 0) {
      int q = cmdBuffer.indexOf(":", p);
      int s = cmdBuffer.indexOf("\"", q + 1);
      int e = cmdBuffer.indexOf("\"", s + 1);
      if (s >= 0 && e > s) {
        String url = cmdBuffer.substring(s + 1, e);
        url.trim();
        handleOtaFromUrl(url);
        return;
      }
    }
    Serial.println("[MQTT][OTA] URL not found in payload.");
    return;
  }

  // ✅ คำสั่งควบคุมรีเลย์
  if (u.indexOf("\"RELAY\"") != -1 && u.indexOf("ON") != -1) {
    setRelay(true, false);
    lcdShowRelayAndValues(true, 0.0f, 0.0f);
    publishJSON(false);
    // ตัวอย่างการเรียกใช้:
    discordWebhookSendEmbed("Relay is now ON", "ESP-ACS712", 0x00FF00);
  } else if (u.indexOf("\"RELAY\"") != -1 && u.indexOf("OFF") != -1) {
    setRelay(false, false);
    lcdShowRelayAndValues(false, 0.0f, 0.0f);
    publishJSON(false);
    // ตัวอย่างการเรียกใช้:
    discordWebhookSendEmbed("Relay is now OFF", "ESP-ACS712", 0xFF0000);
  }
}

/* ======== WiFi / MQTT Connect ======== */
void connectWiFi() {
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFiManager wm;

  wm.setConfigPortalTimeout(AP_TIMEOUT_S);

  wm.setAPCallback([](WiFiManager *myWiFiManager) {
    String line2 = String("SSID: ") + myWiFiManager->getConfigPortalSSID();
    lcdShowStatus("AP Mode", line2.c_str());
    delay(1500);
    IPAddress apIP = WiFi.softAPIP();
    lcdShowStatus("AP IP", apIP.toString().c_str());
    discordWebhookSend("⚠️ ESP8266 entered AP mode: " + apIP.toString(), "ESP-ACS712");
    delay(1500);
  });

  if (!wm.autoConnect("ESP-ACS712")) {
    Serial.println("[WiFi] ConfigPortal timeout. Rebooting...");
    lcdShowStatus("AP Timeout", "Rebooting...");
    delay(3000);
    ESP.restart();
  }

  String ipStr = WiFi.localIP().toString();
  Serial.printf("[WiFi] Connected. IP: %s\n", ipStr.c_str());
  lcdShowStatus("WiFi OK", ipStr.c_str());
  delay(3000);

  configTime(7 * 3600, 0, "pool.ntp.org", "time.nist.gov");
  Serial.println("[Time] Syncing NTP...");
  for (int i = 0; i < 20; i++) {
    if (time(nullptr) > 1700000000) break;
    delay(500);
  }
}

bool connectMQTT() {
  if (mqtt.connected()) return true;
  Serial.print("[MQTT] Connecting...");
  if (clientId.length() == 0) clientId = "ESP8266-" + String(WiFi.macAddress());
  bool ok = mqtt.connect(clientId.c_str(), MQTT_USERNAME, MQTT_PASSWORD);
  if (ok) {
    Serial.println("OK");
    mqtt.subscribe(MQTT_TOPIC_SUB);
    Serial.printf("[MQTT] Subscribed: %s\n", MQTT_TOPIC_SUB);
    lcdShowStatus("MQTT OK", MQTT_TOPIC_SUB);
    delay(3000);

    // จะส่งครั้งแรกทันทีหลังต่อสำเร็จ (ของเดิม)
    publishJSON(true);

    // ตัวอย่างการเรียกใช้ Discord เมื่อออนไลน์ (เอา comment ออกถ้าต้องการ)
    discordWebhookSend("✅ ESP8266 online: " + WiFi.localIP().toString(), "ESP-ACS712");

  } else {
    Serial.printf("FAILED rc=%d\n", mqtt.state());
    lcdShowStatus("MQTT FAIL", String("rc=" + String(mqtt.state())).c_str());
    delay(3000);
  }
  return ok;
}

/* ======== Setup / Loop ======== */
void setup() {
  Serial.begin(115200);
  Serial.println("\n=== ESP8266 + Relay + ACS712 + LCD I2C -> MQTT/PHP(HTTPS) + OTA via MQTT ONLY ===");

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  pinMode(RELAY_PIN, OUTPUT);
  setRelay(true, false);

  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  lcd.init();
  lcd.backlight();
  lcdShowStatus("Booting...", "Please wait");

  Serial.println("Calibrating offset... (NO LOAD)");
  calibrateOffset();
  Serial.printf("Offset (counts) = %.2f\n\n", adcMidCounts);

  mqtt.setServer(MQTT_SERVER, MQTT_PORT);
  mqtt.setCallback(mqttCallback);
  mqtt.setKeepAlive(60);
  mqtt.setSocketTimeout(8);

  State = STATE_WIFI_CONNECT;
}

void loop() {
  switch (State) {

    // 1) เช็คระบบหลักทุกครั้งก่อนเสมอ
    case STATE_LOOP: {
      mqtt.loop();
      yield();

      // WiFi watchdog
      if (WiFi.status() != WL_CONNECTED) {
        if (wifiLostAt == 0) wifiLostAt = millis();
        if (millis() - wifiLostAt > WIFI_REBOOT_MS) {
          lcdShowStatus("WiFi LOST", "Rebooting...");
          delay(3000);
          ESP.restart();
        }
        // ไปแก้ WiFi ก่อน แล้วเดี๋ยวจะกลับมา LOOP อีกครั้ง
        State = STATE_WIFI_CONNECT;
        break;
      } else {
        wifiLostAt = 0;
      }

      // หลังเช็คเสร็จ → เข้าสู่ช่วง WAIT เสมอ
      State = STATE_WAIT;
      break;
    }

    // 2) WAIT: ทำงานตามรอบเวลา แล้วกลับไป LOOP เสมอ
    case STATE_WAIT: {
      if (millis() - lastTele >= TELE_PERIOD_MS) {
        lastTele = millis();
        publishJSON(true);   // จะเช็ค mqtt.connected() ภายใน publish เองอยู่แล้ว
      }
      State = STATE_LOOP;  // กลับไปตรวจ LOOP ก่อนทุกครั้ง
      break;
    }

    // 3) แก้ WiFi เสร็จ → ไปเช็ค MQTT แล้วกลับ LOOP
    case STATE_WIFI_CONNECT: {
      if (WiFi.status() != WL_CONNECTED) {
        connectWiFi();
      }
      State = STATE_MQTT_CONNECT;
      break;
    }

    // 4) แก้ MQTT เสร็จ → กลับไป LOOP ก่อนเสมอ
    case STATE_MQTT_CONNECT: {
      if (!mqtt.connected()) {
        if (millis() - lastReconnectAttempt > 3000) {
          lastReconnectAttempt = millis();
          connectMQTT();
        }
      }
      State = STATE_LOOP;
      break;
    }
  }
}

