#include <Adafruit_Sensor.h>
#include "thingProperties.h"
#include <DHT.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

// ===== Cloud callback prototypes（重要：先宣告，避免 linker 找不到）=====
void onPumpForceChange();
void onFanChange();

// ===== Telegram Bot 設定 =====
const char* BOT_TOKEN = "YOUR_BOT_TOKEN"; // 請填入自己的 Token（勿將真實 Token 上傳公開倉庫）
const char* CHAT_ID   = "YOUR_CHAT_ID"; // 請填入自己的 Chat ID
const char* TG_API    = "https://api.telegram.org";

// URL 編碼
String urlEncode(const String &s) {
  String out; out.reserve(s.length() * 3);
  const char *hex = "0123456789ABCDEF";
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (('a'<=c && c<='z') || ('A'<=c && c<='Z') || ('0'<=c && c<='9') ||
        c=='-' || c=='_' || c=='.' || c=='~') out += c;
    else if (c == ' ') out += "%20";
    else { out += '%'; out += hex[(c >> 4) & 0xF]; out += hex[c & 0xF]; }
  }
  return out;
}

void sendTelegram(const String &text) {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client; client.setInsecure();
  HTTPClient https;
  String url = String(TG_API) + "/bot" + BOT_TOKEN +
               "/sendMessage?chat_id=" + CHAT_ID +
               "&text=" + urlEncode(text);
  if (https.begin(client, url)) {
    https.GET();
    https.end();
  }
}

// ===== 腳位設定 =====
#define PIN_SOIL      34
#define PIN_LDR       35
#define PIN_DHT       4
#define PIN_RELAY     23
#define PIN_LED_R     27
#define PIN_LED_G     14
#define PIN_LED_B     12
#define PIN_FAN       32
#define PIN_LIGHT_LED 33

// ===== 感測器 =====
#define DHTTYPE DHT11
DHT dht(PIN_DHT, DHTTYPE);
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ===== 參數 =====
int soilDryADC = 3000;
int soilWetADC = 1200;
int ldrDarkADC = 1750;
int ldrBrightADC = 300;

int moistThreshold = 50;          // 低於此值才澆水
uint32_t pumpMinOnMs = 3000;      // 最短澆水時間1000=1秒
uint32_t pumpCooldown = 30000;    // 兩次澆水最短間隔
uint32_t pumpSafetyMaxMs = 20000; // 安全上限（防止一直抽）

// ===== 狀態 =====
bool pumping = false;
uint32_t pumpStart = 0;
uint32_t lastPumpEnd = 0;

bool fanOn = false;          // 目前風扇實際狀態
bool lightLedOn = false;     // 目前 PIN33 LED 實際狀態（用來判斷變動發通知）

// ===== LCD 保命（幫浦干擾後可救回）=====
uint32_t lastLcdHeal = 0;

// ===== 工具函數 =====
float mapSoilToPercent(int adc) {
  adc = constrain(adc, soilWetADC, soilDryADC);
  return 100.0f * (soilDryADC - adc) / (soilDryADC - soilWetADC);
}
float mapLightToPercent(int adc) {
  adc = constrain(adc, ldrBrightADC, ldrDarkADC);
  return 100.0f * (ldrDarkADC - adc) / (ldrDarkADC - ldrBrightADC);
}
void setRGB(uint8_t r, uint8_t g, uint8_t b) {
  analogWrite(PIN_LED_R, r);
  analogWrite(PIN_LED_G, g);
  analogWrite(PIN_LED_B, b);
}
void relayOn()  { digitalWrite(PIN_RELAY, HIGH); }
void relayOff() { digitalWrite(PIN_RELAY, LOW); }

// LCD：固定欄位輸出 + 空白補齊（避免殘字）
void lcdPrintFixed(int col, int row, const String &s) {
  lcd.setCursor(col, row);
  lcd.print(s);
  int spaces = 16 - col - (int)s.length();
  while (spaces-- > 0) lcd.print(' ');
}

void lcdHealIfNeeded() {
  // 每 10 秒重新 init 一次（幫浦干擾後很有用）
  uint32_t now = millis();
  if (now - lastLcdHeal >= 10000) {
    lcd.init();
    lcd.backlight();
    lcdPrintFixed(0, 0, "Soil: --%   ");
    lcdPrintFixed(0, 1, "L: --% T:-- H:--");
    lastLcdHeal = now;
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);

  pinMode(PIN_RELAY, OUTPUT); relayOff();
  pinMode(PIN_FAN, OUTPUT);   digitalWrite(PIN_FAN, LOW);
  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT);
  pinMode(PIN_LED_B, OUTPUT);
  pinMode(PIN_LIGHT_LED, OUTPUT);
  digitalWrite(PIN_LIGHT_LED, LOW);
  lightLedOn = false;

  dht.begin();

  lcd.init();
  lcd.backlight();
  lcdPrintFixed(0, 0, "Soil: --%   ");
  lcdPrintFixed(0, 1, "L: --% T:-- H:--");

  initProperties();
  ArduinoCloud.begin(ArduinoIoTPreferredConnection);

  lastLcdHeal = millis();
}

void loop() {
  ArduinoCloud.update();
  lcdHealIfNeeded();

  // ===== 讀取感測器 =====
  int soilADC = analogRead(PIN_SOIL);
  int ldrADC  = analogRead(PIN_LDR);
  float t = dht.readTemperature();
  float h = dht.readHumidity();

  // ===== 轉換成百分比 / Cloud 變數 =====
  soilPct  = mapSoilToPercent(soilADC);
  lightPct = mapLightToPercent(ldrADC);
  if (!isnan(t)) tempC = t;
  if (!isnan(h)) humi  = h;

  // ===== 風扇控制（Cloud 手動優先；自動狀態變動才通知）=====
  if (fan) {
    // Cloud 強制 ON（若狀態變動才通知）
    if (!fanOn) {
      digitalWrite(PIN_FAN, HIGH);
      fanOn = true;
      Serial.println("[FAN] Cloud ON");
      // 如果你也想「手動開」通知，打開下一行：
      // sendTelegram("🌀 手動開啟風扇散熱");
    }
  } else {
    // 自動模式：溫度過熱/正常 變動才通知
    if (!isnan(t)) {
      if (t > 26.0 && !fanOn) {
        digitalWrite(PIN_FAN, HIGH);
        fanOn = true;
        Serial.println("[FAN] Auto ON");
        sendTelegram("🔥 環境溫度過熱，開啟風扇散熱");
      } else if (t <= 26.0 && fanOn) {
        digitalWrite(PIN_FAN, LOW);
        fanOn = false;
        Serial.println("[FAN] Auto OFF");
        sendTelegram("✅ 環境溫度回到正常，關閉風扇");
      }
    }
  }

  // ===== RGB LED 狀態燈 =====
  if (pumping) setRGB(255, 0, 0);
  else if (soilPct < moistThreshold + 5) setRGB(255, 120, 0);
  else setRGB(0, 255, 20);

  // ===== 光敏 LED 控制（變動才通知）=====
  // 太暗 <50：開燈 + 通知一次
  if (lightPct < 50 && !lightLedOn) {
    digitalWrite(PIN_LIGHT_LED, HIGH);
    lightLedOn = true;
    Serial.println("[LIGHT] Too dark -> LED ON");
    sendTelegram("🌙 亮度太暗，開啟補光LED");
  }
  // 亮度正常 >70：關燈 + 通知一次
  else if (lightPct > 70 && lightLedOn) {
    digitalWrite(PIN_LIGHT_LED, LOW);
    lightLedOn = false;
    Serial.println("[LIGHT] Bright enough -> LED OFF");
    sendTelegram("☀️ 亮度正常，關閉補光LED");
  }
  // 50~70 保持不動作（避免閃爍/狂通知）

  // ===== 自動澆水 =====
  uint32_t now = millis();

  if (!pumping) {
    bool cooldownOK = (now - lastPumpEnd) > pumpCooldown;
    if (soilPct < moistThreshold && cooldownOK && !pumpForce) {
      pumping = true;
      pumpStart = now;
      relayOn();
      delay(200);
      Serial.println("[PUMP] Auto ON");
      sendTelegram("🌱 土壤乾燥，自動開始澆水");
    }
  } else {
    if ((now - pumpStart) > pumpMinOnMs && soilPct >= (moistThreshold + 5) && !pumpForce) {
      relayOff();
      pumping = false;
      lastPumpEnd = now;
      delay(200);
      Serial.println("[PUMP] Auto OFF");
      sendTelegram("✅ 澆水完成，土壤濕度已回升");
    }

    if ((now - pumpStart) > pumpSafetyMaxMs) {
      relayOff();
      pumping = false;
      lastPumpEnd = now;
      delay(200);
      Serial.println("[PUMP] Safety OFF");
      sendTelegram("⚠️ 安全機制：澆水超時自動停止");
    }
  }

  // ===== LCD 顯示 =====
  String line0 = "Soil:" + String((int)soilPct) + "% ";
  line0 += (pumping ? "W" : " ");
  lcdPrintFixed(0, 0, line0);

  int ti = (!isnan(t)) ? (int)t : 0;
  int hi = (!isnan(h)) ? (int)h : 0;
  String line1 = "L:" + String((int)lightPct) + "% T:" + String(ti) + " H:" + String(hi);
  lcdPrintFixed(0, 1, line1);

  delay(800);
}

// ===== Cloud callback =====
void onPumpForceChange() {
  if (pumpForce && !pumping) {
    pumping = true;
    pumpStart = millis();
    relayOn();
    delay(200);
    Serial.println("[PUMP] Cloud ON");
    sendTelegram("🟦 手動澆水：開啟");
  }

  if (!pumpForce && pumping) {
    relayOff();
    pumping = false;
    lastPumpEnd = millis();
    delay(200);
    Serial.println("[PUMP] Cloud OFF");
    sendTelegram("🟦 手動澆水：關閉");
  }
}

void onFanChange() {
  // 風扇控制在 loop() 做，這裡只保留 callback
}
