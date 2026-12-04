#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <time.h>
#include <driver/gpio.h>
#include <Adafruit_NeoPixel.h>

#define I2C_SDA 8
#define I2C_SCL 9
#define TOUCH_PIN 14
#define BOOT_PIN 0
#define RGB_PIN 48

U8G2_SSD1306_128X64_NONAME_F_SW_I2C u8g2(U8G2_R0, I2C_SCL, I2C_SDA, U8X8_PIN_NONE);
Adafruit_NeoPixel led(1, RGB_PIN, NEO_GRB + NEO_KHZ800);
Preferences prefs;
WebServer server(80);
WiFiManager wm;

String gigaKey = "";
String cityName = "Taganrog";
const char* PROXY_URL = "https://yandexcloud.net";

String diagWeather = "Не проверялось";
String diagAI = "Не проверялось";
int currentScreen = 0;

void setLed(uint8_t r, uint8_t g, uint8_t b) {
  led.setPixelColor(0, led.Color(r, g, b));
  led.show();
}

void drawDiagScreen() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.setCursor(0, 12);
  u8g2.print("IP: " + WiFi.localIP().toString());
  u8g2.setCursor(0, 26);
  u8g2.print("RAM: " + String(ESP.getFreeHeap() / 1024) + " KB");
  u8g2.setCursor(0, 42);
  u8g2.print("Пог: " + diagWeather.substring(0, 18));
  u8g2.setCursor(0, 58);
  u8g2.print("ИИ: " + diagAI.substring(0, 19));
  u8g2.sendBuffer();
}
void runNetworkTests() {
  if (WiFi.status() != WL_CONNECTED) {
    diagWeather = "Нет Wi-Fi";
    diagAI = "Нет Wi-Fi";
    return;
  }

  // 1. Тест погоды (HTTPS wttr.in)
  {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(10000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    String url = "https://wttr.in" + cityName + "?format=%t+%C&lang=ru";
    if (http.begin(client, url)) {
      http.addHeader("User-Agent", "curl/7.81.0");
      int code = http.GET();
      if (code == 200) {
        String resp = http.getString();
        resp.trim();
        if (resp.indexOf("DOCTYPE") >= 0 || resp.indexOf("<html") >= 0) {
          diagWeather = "Блок провайдера 10016";
        } else {
          diagWeather = resp;
        }
      } else {
        diagWeather = "Код " + String(code) + " " + http.errorToString(code);
      }
      http.end();
    } else {
      diagWeather = "Ошибка begin()";
    }
  }

  // 2. Тест прокси Яндекс Облака и GigaChat
  if (gigaKey.length() < 10) {
    diagAI = "Нет ключа GigaChat";
    return;
  }

  {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(12000);
    if (http.begin(client, String(PROXY_URL) + "?action=oauth")) {
      http.addHeader("Content-Type", "application/json");
      http.addHeader("Authorization", "Basic " + gigaKey);
      int code = http.POST("{}");
      String resp = http.getString();
      if (code == 200) {
        JsonDocument doc;
        deserializeJson(doc, resp);
        String token = doc["access_token"].as<String>();
        if (token.length() > 20 && token != "null") {
          diagAI = "OK! Токен получен";
        } else {
          diagAI = "200, но пусто: " + resp.substring(0, 40);
        }
      } else {
        char errBuf[80] = {0};
        client.lastError(errBuf, sizeof(errBuf));
        diagAI = "Код " + String(code) + " (" + http.errorToString(code) + ") " + String(errBuf);
      }
      http.end();
    } else {
      diagAI = "Ошибка begin()";
    }
  }
}
void handleRoot() {
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
                "<title>Тест сети ESP32-S3</title><style>body{font-family:sans-serif;background:#121212;color:#eee;padding:15px}"
                "input,button{width:100%;padding:10px;margin:6px 0;border-radius:8px;border:1px solid #444;background:#222;color:#fff;box-sizing:border-box}"
                "button{background:#2ea043;border:none;font-weight:bold;cursor:pointer}.box{background:#1e1e1e;padding:10px;border-radius:8px;font-size:13px;word-break:break-all;margin:8px 0}</style></head><body>"
                "<h2>Диагностика платы ESP32-S3</h2>"
                "<div class='box'><b>Свободная RAM:</b> " + String(ESP.getFreeHeap()) + " байт<br>"
                "<b>Wi-Fi IP:</b> " + WiFi.localIP().toString() + " (RSSI: " + String(WiFi.RSSI()) + " dBm)<br>"
                "<b>DNS:</b> " + WiFi.dnsIP().toString() + "</div>"
                "<div class='box'><b>Результат Погоды:</b><br>" + diagWeather + "</div>"
                "<div class='box'><b>Результат ИИ (Яндекс/GigaChat):</b><br>" + diagAI + "</div>"
                "<form action='/retest' method='POST'><button type='submit' style='background:#1f6feb'>Повторить тест сейчас</button></form>"
                "<hr><form action='/save' method='POST'>"
                "GigaChat Auth Key (длина: " + String(gigaKey.length()) + "):<input name='giga' value='" + gigaKey + "'>"
                "Город (англ.):<input name='city' value='" + cityName + "'>"
                "<button type='submit'>Сохранить и проверить</button></form>"
                "<hr><form action='/resetwifi' method='POST'><button type='submit' style='background:#da3633'>Сменить сеть Wi-Fi</button></form>"
                "</body></html>";
  server.send(200, "text/html", html);
}

void handleRetest() {
  setLed(40, 0, 50);
  runNetworkTests();
  drawDiagScreen();
  setLed(0, 30, 0);
  server.sendHeader("Location", "/");
  server.send(302, "text/plain", "");
}

void handleSave() {
  if (server.hasArg("giga")) { gigaKey = server.arg("giga"); gigaKey.trim(); prefs.putString("giga", gigaKey); }
  if (server.hasArg("city")) { cityName = server.arg("city"); cityName.trim(); prefs.putString("city", cityName); }
  runNetworkTests();
  drawDiagScreen();
  server.sendHeader("Location", "/");
  server.send(302, "text/plain", "");
}

void handleResetWifi() {
  server.send(200, "text/html", "<meta charset='utf-8'><h3>Wi-Fi сброшен! Подключитесь к ESP32-Pet-Setup.</h3>");
  delay(800);
  wm.resetSettings();
  ESP.restart();
}
void setup() {
  Serial.begin(115200);
  gpio_reset_pin((gpio_num_t)TOUCH_PIN);
  pinMode(TOUCH_PIN, INPUT);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  led.begin();
  setLed(30, 20, 0);

  u8g2.begin();
  u8g2.enableUTF8Print();

  delay(1500);
  if (digitalRead(BOOT_PIN) == LOW) {
    setLed(60, 0, 0);
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x13_t_cyrillic);
    u8g2.drawUTF8(15, 35, "Сброс Wi-Fi...");
    u8g2.sendBuffer();
    wm.resetSettings();
    delay(1500);
  }

  prefs.begin("ai-pet", false);
  gigaKey = prefs.getString("giga", "");
  cityName = prefs.getString("city", "Taganrog");

  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawUTF8(5, 25, "Сеть: ESP32-Pet-Setup");
  u8g2.drawUTF8(5, 45, "Подключение Wi-Fi...");
  u8g2.sendBuffer();

  wm.setConfigPortalTimeout(180);
  if (!wm.autoConnect("ESP32-Pet-Setup")) {
    ESP.restart();
  }

  WiFi.setSleep(false);

  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawUTF8(15, 35, "Тест сети...");
  u8g2.sendBuffer();

  // Запускаем сетевые тесты ДО старта WebServer и без аудио-буферов!
  runNetworkTests();
  drawDiagScreen();

  server.on("/", handleRoot);
  server.on("/retest", HTTP_POST, handleRetest);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/resetwifi", HTTP_POST, handleResetWifi);
  server.begin();

  setLed(0, 30, 0);
}

void loop() {
  server.handleClient();

  static bool lastTouch = false;
  bool curTouch = (digitalRead(TOUCH_PIN) == HIGH);
  if (curTouch && !lastTouch) {
    setLed(0, 0, 60);
    runNetworkTests();
    drawDiagScreen();
    setLed(0, 30, 0);
  }
  lastTouch = curTouch;
}
