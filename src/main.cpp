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
#include <driver/i2s.h>
#include <Adafruit_NeoPixel.h>
#include "Audio.h"

#define I2C_SDA 8
#define I2C_SCL 9
#define TOUCH_PIN 4
#define RGB_PIN 48

#define I2S_SPK_BCLK 5
#define I2S_SPK_LRC  6
#define I2S_SPK_DOUT 7

#define I2S_MIC_SCK 15
#define I2S_MIC_WS  16
#define I2S_MIC_SD  17
#define MIC_PORT I2S_NUM_1

U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE, I2C_SCL, I2C_SDA);
Adafruit_NeoPixel led(1, RGB_PIN, NEO_GRB + NEO_KHZ800);
Audio audio;
Preferences prefs;
WebServer server(80);

String gigaKey = "";
String hfToken = "";
String cityLat = "47.23";
String cityLon = "38.90";
int volumeLevel = 12;

struct Station { const char* name; const char* url; };
Station stations[] = {
  {"Европа Плюс", "http://hostingradio.ru"},
  {"Радио Рекорд", "http://hostingradio.ru"},
  {"Релакс ФМ", "http://101.ru"},
  {"Ретро ФМ", "http://streamr.ru"},
  {"Звук дождя", "http://radiotunes.com"}
};
int totalStations = 5;
int currentStation = 0;
bool radioPlaying = false;

int currentScreen = 0;
int emotion = 0;
String statusBanner = "";
unsigned long bannerUntil = 0;

float curTemp = 0; int curHum = 0; int curCode = 0;
float maxTemp[3], minTemp[3]; int dailyCode[3];
String dayNames[3] = {"Сег", "Зав", "Псл"};
unsigned long lastWeatherUpdate = 0;
unsigned long timerEndMillis = 0;
int alarmHour = -1, alarmMin = -1;
bool alarmTriggeredToday = false;

#define SAMPLE_RATE 16000
int maxRecSec = 6;
uint8_t* wavBuffer = nullptr;

void setLed(uint8_t r, uint8_t g, uint8_t b) {
  led.setPixelColor(0, led.Color(r, g, b));
  led.show();
}

void showBanner(String text, int ms = 2000) {
  statusBanner = text;
  bannerUntil = millis() + ms;
}

String getWeatherDesc(int code) {
  if (code == 0) return "Ясно";
  if (code <= 3) return "Облачно";
  if (code <= 48) return "Туман";
  if (code <= 67) return "Дождь";
  if (code <= 77) return "Снег";
  if (code <= 82) return "Ливень";
  return "Гроза";
}

void updateWeather() {
  if (WiFi.status() != WL_CONNECTED) return;
  HTTPClient http;
  String url = "http://open-meteo.com" + cityLat + "&longitude=" + cityLon +
               "&current=temperature_2m,relative_humidity_2m,weather_code&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=Europe%2FMoscow&forecast_days=3";
  http.begin(url);
  if (http.GET() == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    curTemp = doc["current"]["temperature_2m"];
    curHum = doc["current"]["relative_humidity_2m"];
    curCode = doc["current"]["weather_code"];
    for (int i = 0; i < 3; i++) {
      maxTemp[i] = doc["daily"]["temperature_2m_max"][i];
      minTemp[i] = doc["daily"]["temperature_2m_min"][i];
      dailyCode[i] = doc["daily"]["weather_code"][i];
    }
  }
  http.end();
}

void initMic() {
  i2s_config_t cfg = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 512,
    .use_apll = false
  };
  i2s_pin_config_t pins = {
    .bck_io_num = I2S_MIC_SCK,
    .ws_io_num = I2S_MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_MIC_SD
  };
  i2s_driver_install(MIC_PORT, &cfg, 0, NULL);
  i2s_set_pin(MIC_PORT, &pins);
}

void writeWavHeader(uint8_t* buf, uint32_t dataBytes) {
  uint32_t fileSize = dataBytes + 36;
  uint32_t byteRate = SAMPLE_RATE * 2;
  memcpy(buf, "RIFF", 4);
  memcpy(buf + 4, &fileSize, 4);
  memcpy(buf + 8, "WAVEfmt ", 8);
  uint32_t fmtLen = 16; uint16_t audioFmt = 1, numCh = 1, blockAlign = 2, bits = 16;
  uint32_t sRate = SAMPLE_RATE;
  memcpy(buf + 16, &fmtLen, 4);
  memcpy(buf + 20, &audioFmt, 2);
  memcpy(buf + 22, &numCh, 2);
  memcpy(buf + 24, &sRate, 4);
  memcpy(buf + 28, &byteRate, 4);
  memcpy(buf + 32, &blockAlign, 2);
  memcpy(buf + 34, &bits, 2);
  memcpy(buf + 36, "data", 4);
  memcpy(buf + 40, &dataBytes, 4);
}

size_t recordAudio(bool waitButtonRelease) {
  if (!wavBuffer) return 0;
  int32_t rawBuf[128];
  size_t bytesRead = 0;
  uint32_t pcmOffset = 44;
  uint32_t maxBytes = 44 + SAMPLE_RATE * 2 * maxRecSec;
  unsigned long startRec = millis();

  while (pcmOffset + 512 < maxBytes) {
    if (waitButtonRelease && digitalRead(TOUCH_PIN) == LOW && (millis() - startRec > 700)) break;
    if (!waitButtonRelease && (millis() - startRec > 4500)) break;
    i2s_read(MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, 100);
    int samples = bytesRead / 4;
    for (int i = 0; i < samples; i++) {
      int16_t sample16 = (int16_t)(rawBuf[i] >> 14);
      wavBuffer[pcmOffset++] = sample16 & 0xFF;
      wavBuffer[pcmOffset++] = (sample16 >> 8) & 0xFF;
    }
  }
  writeWavHeader(wavBuffer, pcmOffset - 44);
  return pcmOffset;
}
String speechToText(uint8_t* data, size_t len) {
  if (hfToken.length() < 5 || len == 0) return "";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);
  http.begin(client, "https://huggingface.co");
  http.addHeader("Authorization", "Bearer " + hfToken);
  http.addHeader("Content-Type", "audio/wav");

  int code = http.POST(data, len);
  String result = "";
  if (code == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    result = doc["text"].as<String>();
    result.trim();
  }
  http.end();
  return result;
}

String askGigaChat(String userPrompt) {
  if (gigaKey.length() < 10) return "Не задан ключ ГигаЧат в настройках.";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);

  http.begin(client, "https://sberbank.ru");
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  http.addHeader("Accept", "application/json");
  http.addHeader("RqUID", "6f0b1291-c7f3-43c6-bb2e-9f3efb2dc98e");
  http.addHeader("Authorization", "Basic " + gigaKey);

  String accessToken = "";
  if (http.POST("scope=GIGACHAT_API_PERS") == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    accessToken = doc["access_token"].as<String>();
  }
  http.end();
  if (accessToken == "") return "Ошибка авторизации ГигаЧат.";

  http.begin(client, "https://sberbank.ru");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + accessToken);

  JsonDocument reqDoc;
  reqDoc["model"] = "GigaChat";
  JsonArray msgs = reqDoc["messages"].to<JsonArray>();
  JsonObject sys = msgs.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = "Ты милый настольный робот-питомец. Отвечай кратко (1-2 предложения) по-русски без смайликов. "
                   "Если пользователь просит действие, добавь в самый конец тег: "
                   "[RADIO_ON], [RADIO_OFF], [RADIO_NEXT], [VOL_UP], [VOL_DOWN], [RAIN], [SCREEN_CLOCK], [SCREEN_WEATHER], [TIMER_5], [TIMER_15].";
  JsonObject usr = msgs.add<JsonObject>();
  usr["role"] = "user";
  usr["content"] = userPrompt;

  String body;
  serializeJson(reqDoc, body);
  String reply = "Не удалось получить ответ.";
  if (http.POST(body) == 200) {
    JsonDocument resDoc;
    deserializeJson(resDoc, http.getString());
    reply = resDoc["choices"][0]["message"]["content"].as<String>();
  }
  http.end();
  return reply;
}

void handleAiResponse(String rawReply) {
  bool resumeRadioAfter = false;

  if (rawReply.indexOf("[RADIO_ON]") >= 0) {
    rawReply.replace("[RADIO_ON]", "");
    radioPlaying = true;
    resumeRadioAfter = true;
  }
  if (rawReply.indexOf("[RADIO_OFF]") >= 0) {
    rawReply.replace("[RADIO_OFF]", "");
    radioPlaying = false;
    audio.stopSong();
  }
  if (rawReply.indexOf("[RADIO_NEXT]") >= 0) {
    rawReply.replace("[RADIO_NEXT]", "");
    currentStation = (currentStation + 1) % totalStations;
    radioPlaying = true;
    resumeRadioAfter = true;
  }
  if (rawReply.indexOf("[RAIN]") >= 0) {
    rawReply.replace("[RAIN]", "");
    currentStation = 4;
    radioPlaying = true;
    resumeRadioAfter = true;
  }
  if (rawReply.indexOf("[VOL_UP]") >= 0) {
    rawReply.replace("[VOL_UP]", "");
    volumeLevel = min(21, volumeLevel + 3);
    audio.setVolume(volumeLevel);
  }
  if (rawReply.indexOf("[VOL_DOWN]") >= 0) {
    rawReply.replace("[VOL_DOWN]", "");
    volumeLevel = max(2, volumeLevel - 3);
    audio.setVolume(volumeLevel);
  }
  if (rawReply.indexOf("[SCREEN_CLOCK]") >= 0) {
    rawReply.replace("[SCREEN_CLOCK]", "");
    currentScreen = 1;
  }
  if (rawReply.indexOf("[SCREEN_WEATHER]") >= 0) {
    rawReply.replace("[SCREEN_WEATHER]", "");
    currentScreen = 2;
  }
  if (rawReply.indexOf("[TIMER_5]") >= 0) {
    rawReply.replace("[TIMER_5]", "");
    timerEndMillis = millis() + 5 * 60000UL;
  }
  if (rawReply.indexOf("[TIMER_15]") >= 0) {
    rawReply.replace("[TIMER_15]", "");
    timerEndMillis = millis() + 15 * 60000UL;
  }

  rawReply.trim();
  emotion = 1;
  setLed(0, 40, 0);

  if (rawReply.length() > 0) {
    audio.connecttospeech(rawReply.c_str(), "ru");
    while (audio.isRunning()) {
      audio.loop();
      delay(1);
    }
  }

  if (resumeRadioAfter || radioPlaying) {
    audio.connecttohost(stations[currentStation].url);
    showBanner(stations[currentStation].name);
  }
  emotion = 0;
  setLed(0, 0, 15);
}

void runVoiceInteraction() {
  bool wasRadio = radioPlaying;
  if (wasRadio) audio.stopSong();

  currentScreen = 0;
  emotion = 2;
  setLed(0, 0, 60);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawStr(25, 35, "Слушаю вас...");
  u8g2.sendBuffer();

  size_t len = recordAudio(true);

  emotion = 3;
  setLed(40, 0, 50);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawStr(32, 35, "Думаю...");
  u8g2.sendBuffer();

  String text = speechToText(wavBuffer, len);
  if (text.length() < 2) {
    showBanner("Не расслышал");
    if (wasRadio) audio.connecttohost(stations[currentStation].url);
    emotion = 0;
    setLed(0, 0, 15);
    return;
  }

  String reply = askGigaChat(text);
  handleAiResponse(reply);
}

void handleWebRoot() {
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
                "<title>ESP32 ИИ-Питомец</title><style>body{font-family:sans-serif;background:#121212;color:#eee;padding:15px}"
                "input,button{width:100%;padding:10px;margin:6px 0;border-radius:8px;border:1px solid #444;background:#222;color:#fff;box-sizing:border-box}"
                "button{background:#2ea043;border:none;font-weight:bold;cursor:pointer}</style></head><body>"
                "<h2>Настройки ИИ-Питомца</h2>"
                "<form action='/save' method='POST'>"
                "GigaChat Auth Key:<input name='giga' value='" + gigaKey + "'>"
                "HuggingFace Token (hf_...):<input name='hf' value='" + hfToken + "'>"
                "Широта города (Lat):<input name='lat' value='" + cityLat + "'>"
                "Долгота города (Lon):<input name='lon' value='" + cityLon + "'>"
                "Будильник (ЧЧ:ММ, пусто=выкл):<input name='alarm' placeholder='07:30'>"
                "<button type='submit'>Сохранить</button></form>"
                "<hr><h3>Быстрый чат / Команда текстом</h3>"
                "<form action='/chat' method='POST'><input name='q' placeholder='Спроси что-нибудь или скажи: Включи радио'>"
                "<button type='submit' style='background:#1f6feb'>Отправить</button></form>"
                "</body></html>";
  server.send(200, "text/html", html);
}

void handleWebSave() {
  if (server.hasArg("giga")) { gigaKey = server.arg("giga"); prefs.putString("giga", gigaKey); }
  if (server.hasArg("hf"))   { hfToken = server.arg("hf"); prefs.putString("hf", hfToken); }
  if (server.hasArg("lat"))  { cityLat = server.arg("lat"); prefs.putString("lat", cityLat); }
  if (server.hasArg("lon"))  { cityLon = server.arg("lon"); prefs.putString("lon", cityLon); }
  if (server.hasArg("alarm")) {
    String al = server.arg("alarm");
    int colon = al.indexOf(':');
    if (colon > 0) {
      alarmHour = al.substring(0, colon).toInt();
      alarmMin = al.substring(colon + 1).toInt();
      alarmTriggeredToday = false;
    } else {
      alarmHour = -1;
    }
  }
  updateWeather();
  server.send(200, "text/html", "<meta charset='utf-8'><h3>Сохранено! <a href='/'>Назад</a></h3>");
}

void handleWebChat() {
  String q = server.arg("q");
  server.send(200, "text/html", "<meta charset='utf-8'><h3>Отправлено питомцу! <a href='/'>Назад</a></h3>");
  if (q.length() > 0) {
    if (radioPlaying) audio.stopSong();
    String reply = askGigaChat(q);
    handleAiResponse(reply);
  }
}
void drawEyes() {
  static int eyeX = 0, eyeY = 0, targetX = 0, targetY = 0;
  static bool blinking = false;
  static unsigned long lastBlink = 0, lastMove = 0;
  unsigned long now = millis();

  if (now - lastMove > 2600) {
    targetX = random(-12, 13);
    targetY = random(-6, 7);
    lastMove = now;
  }
  eyeX += (targetX - eyeX) * 0.2;
  eyeY += (targetY - eyeY) * 0.2;

  if (!blinking && now - lastBlink > 4000) { blinking = true; lastBlink = now; }
  if (blinking && now - lastBlink > 140) { blinking = false; }

  int lx = 36 + eyeX, rx = 92 + eyeX, cy = 32 + eyeY;
  int ew = 36, eh = blinking ? 4 : 44;

  u8g2.drawRBox(lx - ew/2, cy - eh/2, ew, eh, blinking ? 1 : 10);
  u8g2.drawRBox(rx - ew/2, cy - eh/2, ew, eh, blinking ? 1 : 10);

  if (emotion == 1 && !blinking) {
    u8g2.setDrawColor(0);
    u8g2.drawDisc(lx, cy + 24, 21);
    u8g2.drawDisc(rx, cy + 24, 21);
    u8g2.setDrawColor(1);
  }
}

void drawClock() {
  struct tm t;
  if (!getLocalTime(&t)) {
    u8g2.setFont(u8g2_font_6x13_t_cyrillic);
    u8g2.drawStr(15, 35, "Синхронизация...");
    return;
  }
  char tStr[10], dStr[16];
  strftime(tStr, sizeof(tStr), "%H:%M", &t);
  strftime(dStr, sizeof(dStr), "%d.%m.%Y", &t);

  u8g2.setFont(u8g2_font_logisoso32_tn);
  u8g2.drawStr(14, 42, tStr);

  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawStr(34, 60, dStr);
}

void drawWeatherToday() {
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.setCursor(0, 12);
  u8g2.print("Погода сейчас:");

  u8g2.setFont(u8g2_font_logisoso24_tf);
  u8g2.setCursor(0, 44);
  u8g2.print(String(curTemp, 1) + "°C");

  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.setCursor(0, 61);
  u8g2.print(getWeatherDesc(curCode) + " | Вл:" + String(curHum) + "%");
}

void drawWeather3Days() {
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  for (int i = 0; i < 3; i++) {
    u8g2.setCursor(0, 16 + i * 21);
    u8g2.print(dayNames[i] + ": " + String((int)minTemp[i]) + ".." + String((int)maxTemp[i]) + "° " + getWeatherDesc(dailyCode[i]));
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(TOUCH_PIN, INPUT);
  led.begin();
  setLed(30, 20, 0);

  Wire.begin(I2C_SDA, I2C_SCL);
  u8g2.begin();
  u8g2.enableUTF8Print();

  prefs.begin("ai-pet", false);
  gigaKey = prefs.getString("giga", "");
  hfToken = prefs.getString("hf", "");
  cityLat = prefs.getString("lat", "47.23");
  cityLon = prefs.getString("lon", "38.90");

  wavBuffer = (uint8_t*)ps_malloc(44 + SAMPLE_RATE * 2 * maxRecSec);
  if (!wavBuffer) {
    maxRecSec = 3;
    wavBuffer = (uint8_t*)malloc(44 + SAMPLE_RATE * 2 * maxRecSec);
  }

  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawStr(5, 25, "Сеть: ESP32-Pet-Setup");
  u8g2.drawStr(5, 45, "Подключение Wi-Fi...");
  u8g2.sendBuffer();

  WiFiManager wm;
  wm.setConfigPortalTimeout(180);
  if (!wm.autoConnect("ESP32-Pet-Setup")) {
    ESP.restart();
  }

  configTime(3 * 3600, 0, "pool.ntp.org", "time.nist.gov");
  updateWeather();
  initMic();

  audio.setPinout(I2S_SPK_BCLK, I2S_SPK_LRC, I2S_SPK_DOUT);
  audio.setVolume(volumeLevel);

  server.on("/", handleWebRoot);
  server.on("/save", HTTP_POST, handleWebSave);
  server.on("/chat", HTTP_POST, handleWebChat);
  server.begin();

  setLed(0, 0, 15);
  showBanner("IP: " + WiFi.localIP().toString(), 4500);
}

void loop() {
  server.handleClient();
  if (radioPlaying) audio.loop();

  static bool lastTouch = LOW;
  static unsigned long downTime = 0, lastRelease = 0;
  static int tapCount = 0;
  bool curTouch = digitalRead(TOUCH_PIN);

  if (curTouch == HIGH && lastTouch == LOW) {
    downTime = millis();
  }
  if (curTouch == LOW && lastTouch == HIGH) {
    unsigned long dur = millis() - downTime;
    if (dur >= 650) {
      tapCount = 0;
      runVoiceInteraction();
    } else {
      tapCount++;
      lastRelease = millis();
    }
  }
  lastTouch = curTouch;

  if (tapCount > 0 && (millis() - lastRelease > 320)) {
    if (tapCount == 1) {
      currentScreen = (currentScreen + 1) % 4;
    } else if (tapCount == 2) {
      radioPlaying = !radioPlaying;
      if (radioPlaying) {
        audio.connecttohost(stations[currentStation].url);
        showBanner(stations[currentStation].name);
      } else {
        audio.stopSong();
        showBanner("Радио пауза");
      }
    } else if (tapCount >= 3) {
      currentScreen = 0;
      emotion = 1;
      setLed(0, 50, 10);
      showBanner("Мур-мур!", 2000);
    }
    tapCount = 0;
  }

  if (timerEndMillis > 0 && millis() >= timerEndMillis) {
    timerEndMillis = 0;
    if (radioPlaying) audio.stopSong();
    setLed(60, 0, 0);
    audio.connecttospeech("Время вышло! Таймер сработал.", "ru");
    while (audio.isRunning()) { audio.loop(); delay(1); }
    if (radioPlaying) audio.connecttohost(stations[currentStation].url);
    setLed(0, 0, 15);
  }

  struct tm t;
  if (alarmHour >= 0 && getLocalTime(&t)) {
    if (t.tm_hour == alarmHour && t.tm_min == alarmMin && !alarmTriggeredToday) {
      alarmTriggeredToday = true;
      radioPlaying = true;
      audio.setVolume(16);
      audio.connecttohost(stations[currentStation].url);
      showBanner("Будильник!", 5000);
    }
    if (t.tm_min != alarmMin) alarmTriggeredToday = false;
  }

  if (millis() - lastWeatherUpdate > 1800000) {
    updateWeather();
    lastWeatherUpdate = millis();
  }

  static unsigned long lastFrame = 0;
  if (millis() - lastFrame > 33) {
    if (emotion == 1 && millis() > bannerUntil) emotion = 0;
    u8g2.clearBuffer();
    switch (currentScreen) {
      case 0: drawEyes(); break;
      case 1: drawClock(); break;
      case 2: drawWeatherToday(); break;
      case 3: drawWeather3Days(); break;
    }
    if (millis() < bannerUntil) {
      u8g2.setDrawColor(0);
      u8g2.drawBox(0, 50, 128, 14);
      u8g2.setDrawColor(1);
      u8g2.setFont(u8g2_font_6x13_t_cyrillic);
      u8g2.drawStr(2, 62, statusBanner.c_str());
    }
    u8g2.sendBuffer();
    lastFrame = millis();
  }
}
