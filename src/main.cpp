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
#include <driver/i2s_std.h>
#include <Adafruit_NeoPixel.h>
#include "Audio.h"

#define I2C_SDA 8
#define I2C_SCL 9
#define TOUCH_PIN 4
#define BOOT_PIN 0
#define RGB_PIN 48

#define I2S_SPK_BCLK 5
#define I2S_SPK_LRC  6
#define I2S_SPK_DOUT 7

#define I2S_MIC_SCK 15
#define I2S_MIC_WS  16
#define I2S_MIC_SD  17

U8G2_SSD1306_128X64_NONAME_F_SW_I2C u8g2(U8G2_R0, I2C_SCL, I2C_SDA, U8X8_PIN_NONE);
Adafruit_NeoPixel led(1, RGB_PIN, NEO_GRB + NEO_KHZ800);
Audio audio;
Preferences prefs;
WebServer server(80);
WiFiManager wm;
i2s_chan_handle_t rx_handle = NULL;

String gigaKey = "";
String hfToken = "";
String cityLat = "47.23";
String cityLon = "38.90";
int volumeLevel = 19;
String lastDebugMsg = "Пока нет запросов";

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
unsigned long emotionUntil = 0;
unsigned long lastActivity = 0;
String statusBanner = "";
unsigned long bannerUntil = 0;

float curTemp = 0; int curHum = 0; int curCode = 0;
float maxTemp[3], minTemp[3]; int dailyCode[3];
String dayNames[3] = {"Сег", "Зав", "Псл"};
unsigned long lastWeatherUpdate = 0;
bool weatherFirstDone = false;
unsigned long timerEndMillis = 0;
int alarmHour = -1, alarmMin = -1;
bool alarmTriggeredToday = false;

#define SAMPLE_RATE 16000
int maxRecSec = 4;
int16_t maxMicPeak = 0;

void setLed(uint8_t r, uint8_t g, uint8_t b) {
  led.setPixelColor(0, led.Color(r, g, b));
  led.show();
}

void setEmotion(int em, int ms = 4000) {
  emotion = em;
  emotionUntil = millis() + ms;
}

void showBanner(String text, int ms = 2500) {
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
  WiFiClientSecure wClient;
  wClient.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  String url = "https://open-meteo.com" + cityLat + "&longitude=" + cityLon +
               "&current=temperature_2m,relative_humidity_2m,weather_code&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=Europe%2FMoscow&forecast_days=3";
  if (http.begin(wClient, url)) {
    int code = http.GET();
    if (code == 200) {
      JsonDocument doc;
      deserializeJson(doc, http.getString());
      curTemp = doc["current"]["temperature_2m"] | 0.0f;
      curHum = doc["current"]["relative_humidity_2m"] | 0;
      curCode = doc["current"]["weather_code"] | 0;
      for (int i = 0; i < 3; i++) {
        maxTemp[i] = doc["daily"]["temperature_2m_max"][i] | 0.0f;
        minTemp[i] = doc["daily"]["temperature_2m_min"][i] | 0.0f;
        dailyCode[i] = doc["daily"]["weather_code"][i] | 0;
      }
    }
    http.end();
  }
}
void initMic() {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  i2s_new_channel(&chan_cfg, NULL, &rx_handle);
  i2s_std_config_t std_cfg = {
    .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = (gpio_num_t)I2S_MIC_SCK,
      .ws = (gpio_num_t)I2S_MIC_WS,
      .dout = I2S_GPIO_UNUSED,
      .din = (gpio_num_t)I2S_MIC_SD,
      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false }
    }
  };
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
  i2s_channel_init_std_mode(rx_handle, &std_cfg);
  i2s_channel_enable(rx_handle);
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

size_t recordAudio(uint8_t* buf, uint32_t maxBytes, bool waitButtonRelease) {
  if (!buf || !rx_handle) return 0;
  int32_t rawBuf[128];
  size_t bytesRead = 0;
  uint32_t pcmOffset = 44;
  unsigned long startRec = millis();
  maxMicPeak = 0;

  while (pcmOffset + 512 < maxBytes) {
    if (waitButtonRelease && digitalRead(TOUCH_PIN) == LOW && (millis() - startRec > 700)) break;
    if (!waitButtonRelease && (millis() - startRec > 4000)) break;
    i2s_channel_read(rx_handle, rawBuf, sizeof(rawBuf), &bytesRead, 100);
    int samples = bytesRead / 4;
    for (int i = 0; i < samples; i++) {
      int16_t sample16 = (int16_t)(rawBuf[i] >> 13);
      int16_t absVal = abs(sample16);
      if (absVal > maxMicPeak) maxMicPeak = absVal;
      buf[pcmOffset++] = sample16 & 0xFF;
      buf[pcmOffset++] = (sample16 >> 8) & 0xFF;
    }
  }
  writeWavHeader(buf, pcmOffset - 44);
  return pcmOffset;
}

String speechToText(uint8_t* data, size_t len, int &httpCodeOut) {
  httpCodeOut = 0;
  if (hfToken.length() < 5 || len == 0) {
    httpCodeOut = -1;
    return "";
  }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(20000);
  http.begin(client, "https://huggingface.co");
  http.addHeader("Authorization", "Bearer " + hfToken);
  http.addHeader("Content-Type", "audio/wav");
  http.addHeader("User-Agent", "Mozilla/5.0");

  httpCodeOut = http.POST(data, len);
  String result = "";
  if (httpCodeOut == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    result = doc["text"].as<String>();
    result.trim();
  }
  http.end();
  return result;
}

String askGigaChat(String userPrompt) {
  if (gigaKey.length() < 10) return "[SAD] Не задан ключ ГигаЧат в настройках.";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);
  http.setReuse(false);

  http.begin(client, "https://sberbank.ru");
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  http.addHeader("Accept", "application/json");
  http.addHeader("User-Agent", "Mozilla/5.0");

  char rquid[37];
  snprintf(rquid, sizeof(rquid), "%08x-%04x-4%03x-8%03x-%012llx",
           (uint32_t)esp_random(), (uint16_t)esp_random(), (uint16_t)esp_random() & 0x0FFF,
           (uint16_t)esp_random() & 0x0FFF, ((uint64_t)esp_random() << 32) | esp_random());
  http.addHeader("RqUID", rquid);
  http.addHeader("Authorization", "Basic " + gigaKey);

  String accessToken = "";
  int authCode = http.POST("scope=GIGACHAT_API_PERS");
  String authResp = http.getString();
  if (authCode == 200) {
    JsonDocument doc;
    deserializeJson(doc, authResp);
    accessToken = doc["access_token"].as<String>();
  } else {
    char errBuf[100] = {0};
    client.lastError(errBuf, sizeof(errBuf));
    lastDebugMsg = "Auth " + String(authCode) + " (" + http.errorToString(authCode) + ") SSL: " + String(errBuf) + " | " + authResp.substring(0, 120);
  }
  http.end();
  if (accessToken == "" || accessToken == "null") return "[SAD] Ошибка ГигаЧат код " + String(authCode);

  WiFiClientSecure chatClient;
  chatClient.setInsecure();
  HTTPClient chatHttp;
  chatHttp.setTimeout(15000);
  chatHttp.setReuse(false);
  chatHttp.begin(chatClient, "https://sberbank.ru");
  chatHttp.addHeader("Content-Type", "application/json");
  chatHttp.addHeader("Accept", "application/json");
  chatHttp.addHeader("User-Agent", "Mozilla/5.0");
  chatHttp.addHeader("Authorization", "Bearer " + accessToken);

  JsonDocument reqDoc;
  reqDoc["model"] = "GigaChat";
  JsonArray msgs = reqDoc["messages"].to<JsonArray>();
  JsonObject sys = msgs.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = "Ты живой милый настольный робот-питомец. Отвечай кратко (1-2 предложения) по-русски без смайликов. "
                   "В конце ответа добавь тег твоей эмоции: [HAPPY], [SURPRISED], [SAD] или [THINK]. "
                   "Если пользователь просит действие, также добавь тег: "
                   "[RADIO_ON], [RADIO_OFF], [RADIO_NEXT], [VOL_UP], [VOL_DOWN], [RAIN], [SCREEN_CLOCK], [SCREEN_WEATHER], [TIMER_5], [TIMER_15].";
  JsonObject usr = msgs.add<JsonObject>();
  usr["role"] = "user";
  usr["content"] = userPrompt;

  String body;
  serializeJson(reqDoc, body);
  String reply = "[SAD] Не удалось получить ответ.";
  int chatCode = chatHttp.POST(body);
  String chatResp = chatHttp.getString();
  if (chatCode == 200) {
    JsonDocument resDoc;
    deserializeJson(resDoc, chatResp);
    reply = resDoc["choices"][0]["message"]["content"].as<String>();
    lastDebugMsg = "OK: " + reply;
  } else {
    lastDebugMsg = "Chat " + String(chatCode) + " (" + chatHttp.errorToString(chatCode) + "): " + chatResp.substring(0, 150);
    reply = "[SAD] Ошибка ответа ИИ код " + String(chatCode);
  }
  chatHttp.end();
  return reply;
}
void handleAiResponse(String rawReply) {
  bool resumeRadioAfter = false;
  int replyEmotion = 1;

  if (rawReply.indexOf("[HAPPY]") >= 0) { rawReply.replace("[HAPPY]", ""); replyEmotion = 1; }
  if (rawReply.indexOf("[THINK]") >= 0) { rawReply.replace("[THINK]", ""); replyEmotion = 3; }
  if (rawReply.indexOf("[SURPRISED]") >= 0) { rawReply.replace("[SURPRISED]", ""); replyEmotion = 4; }
  if (rawReply.indexOf("[SAD]") >= 0) { rawReply.replace("[SAD]", ""); replyEmotion = 5; }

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
    volumeLevel = min(21, volumeLevel + 2);
    audio.setVolume(volumeLevel);
    prefs.putInt("vol", volumeLevel);
  }
  if (rawReply.indexOf("[VOL_DOWN]") >= 0) {
    rawReply.replace("[VOL_DOWN]", "");
    volumeLevel = max(4, volumeLevel - 3);
    audio.setVolume(volumeLevel);
    prefs.putInt("vol", volumeLevel);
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
  setEmotion(replyEmotion, 5000);
  if (replyEmotion == 5) setLed(50, 0, 0);
  else if (replyEmotion == 4) setLed(40, 30, 0);
  else setLed(0, 40, 0);

  showBanner(rawReply, 4000);

  if (rawReply.length() > 0) {
    audio.setVolume(volumeLevel);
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
  setLed(0, 0, 15);
}

void runVoiceInteraction() {
  lastActivity = millis();
  bool wasRadio = radioPlaying;
  if (wasRadio) audio.stopSong();

  currentScreen = 0;
  emotion = 2;
  setLed(0, 0, 60);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawUTF8(22, 35, "Слушаю вас...");
  u8g2.sendBuffer();

  uint32_t maxBytes = 44 + SAMPLE_RATE * 2 * maxRecSec;
  uint8_t* wavBuf = (uint8_t*)malloc(maxBytes);
  if (!wavBuf) {
    showBanner("Мало памяти RAM", 2500);
    setLed(0, 0, 15);
    return;
  }

  size_t len = recordAudio(wavBuf, maxBytes, true);

  if (maxMicPeak < 15) {
    free(wavBuf);
    setEmotion(5, 3000);
    showBanner("Микрофон: тишина", 3000);
    if (wasRadio) audio.connecttohost(stations[currentStation].url);
    setLed(0, 0, 15);
    return;
  }

  emotion = 3;
  setLed(40, 0, 50);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x13_t_cyrillic);
  u8g2.drawUTF8(32, 35, "Думаю...");
  u8g2.sendBuffer();

  int whisperCode = 0;
  String text = speechToText(wavBuf, len, whisperCode);
  free(wavBuf);

  if (text.length() < 2) {
    setEmotion(5, 3000);
    if (whisperCode == -1) showBanner("Нет HF токена!", 3000);
    else if (whisperCode != 200) showBanner("Whisper код: " + String(whisperCode), 3000);
    else showBanner("Не расслышал", 2500);

    if (wasRadio) audio.connecttohost(stations[currentStation].url);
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
                "button{background:#2ea043;border:none;font-weight:bold;cursor:pointer}.box{background:#1e1e1e;padding:10px;border-radius:8px;font-size:13px;word-break:break-all}</style></head><body>"
                "<h2>Настройки ИИ-Питомца</h2>"
                "<form action='/save' method='POST'>"
                "GigaChat Auth Key (длина: " + String(gigaKey.length()) + "):<input name='giga' value='" + gigaKey + "'>"
                "HuggingFace Token (hf_...):<input name='hf' value='" + hfToken + "'>"
                "Громкость динамика (1..21):<input type='number' min='1' max='21' name='vol' value='" + String(volumeLevel) + "'>"
                "Широта города (Lat):<input name='lat' value='" + cityLat + "'>"
                "Долгота города (Lon):<input name='lon' value='" + cityLon + "'>"
                "Будильник (ЧЧ:ММ, пусто=выкл):<input name='alarm' placeholder='07:30'>"
                "<button type='submit'>Сохранить</button></form>"
                "<hr><h3>Быстрый чат / Команда текстом</h3>"
                "<form action='/chat' method='POST'><input name='q' placeholder='Спроси что-нибудь или скажи: Включи радио'>"
                "<button type='submit' style='background:#1f6feb'>Отправить</button></form>"
                "<p><b>Последний ответ сервера:</b></p><div class='box'>" + lastDebugMsg + "</div>"
                "<hr><form action='/resetwifi' method='POST'><button type='submit' style='background:#da3633'>Сменить сеть Wi-Fi</button></form>"
                "</body></html>";
  server.send(200, "text/html", html);
}

void handleWebSave() {
  if (server.hasArg("giga")) { gigaKey = server.arg("giga"); gigaKey.trim(); prefs.putString("giga", gigaKey); }
  if (server.hasArg("hf"))   { hfToken = server.arg("hf"); hfToken.trim(); prefs.putString("hf", hfToken); }
  if (server.hasArg("vol"))  { volumeLevel = constrain(server.arg("vol").toInt(), 1, 21); prefs.putInt("vol", volumeLevel); audio.setVolume(volumeLevel); }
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
  lastActivity = millis();
  String q = server.arg("q");
  server.send(200, "text/html", "<meta charset='utf-8'><h3>Отправлено! Обнови страницу <a href='/'>Назад</a> через 3 сек, чтобы увидеть ответ.</h3>");
  if (q.length() > 0) {
    if (radioPlaying) audio.stopSong();
    String reply = askGigaChat(q);
    handleAiResponse(reply);
  }
}

void handleResetWifi() {
  server.send(200, "text/html", "<meta charset='utf-8'><h3>Настройки Wi-Fi сброшены! Подключитесь к сети ESP32-Pet-Setup на телефоне.</h3>");
  delay(800);
  wm.resetSettings();
  ESP.restart();
}
void drawEyes() {
  static float eyeX = 0, eyeY = 0;
  static int targetX = 0, targetY = 0;
  static bool blinking = false;
  static unsigned long lastBlink = 0, lastMove = 0;
  unsigned long now = millis();

  if (emotion != 0 && emotion != 6 && now > emotionUntil) {
    emotion = 0;
  }

  int activeEm = emotion;
  if (activeEm == 0 && (now - lastActivity > 300000)) {
    activeEm = 6;
  }

  if (activeEm == 3) {
    targetX = 11; targetY = -7;
  } else if (activeEm == 6) {
    targetX = 0; targetY = 5;
  } else if (now - lastMove > 2400) {
    targetX = random(-11, 12);
    targetY = random(-6, 7);
    lastMove = now;
  }

  eyeX += (targetX - eyeX) * 0.22;
  eyeY += (targetY - eyeY) * 0.22;

  if (!blinking && now - lastBlink > 3800 && activeEm != 1 && activeEm != 6) {
    blinking = true;
    lastBlink = now;
  }
  if (blinking && now - lastBlink > 130) {
    blinking = false;
  }

  int lx = 36 + (int)eyeX;
  int rx = 92 + (int)eyeX;
  int cy = 32 + (int)eyeY;
  int ew = 36;
  int eh = blinking ? 4 : 44;

  if (activeEm == 4 && !blinking) { ew = 40; eh = 48; }
  if (activeEm == 6) { eh = 16; }

  u8g2.drawRBox(lx - ew/2, cy - eh/2, ew, eh, blinking ? 1 : 11);
  u8g2.drawRBox(rx - ew/2, cy - eh/2, ew, eh, blinking ? 1 : 11);

  if (!blinking) {
    if (activeEm == 0 || activeEm == 4 || activeEm == 2) {
      int rGlare = (activeEm == 4) ? 3 : 5;
      u8g2.setDrawColor(0);
      u8g2.drawDisc(lx - 7 + (int)(eyeX * 0.3), cy - 8 + (int)(eyeY * 0.3), rGlare);
      u8g2.drawDisc(rx - 7 + (int)(eyeX * 0.3), cy - 8 + (int)(eyeY * 0.3), rGlare);
      u8g2.setDrawColor(1);
    }

    if (activeEm == 1) {
      u8g2.setDrawColor(0);
      u8g2.drawDisc(lx, cy + 23, 21);
      u8g2.drawDisc(rx, cy + 23, 21);
      u8g2.setDrawColor(1);
    } else if (activeEm == 2) {
      u8g2.setDrawColor(0);
      u8g2.drawBox(lx - 20, cy + 12, 40, 14);
      u8g2.drawBox(rx - 20, cy + 12, 40, 14);
      u8g2.setDrawColor(1);
    } else if (activeEm == 3) {
      u8g2.setDrawColor(0);
      u8g2.drawBox(lx - 20, cy - 24, 40, 14);
      u8g2.setDrawColor(1);
    } else if (activeEm == 4) {
      u8g2.drawLine(lx - 14, cy - 28, lx + 14, cy - 28);
      u8g2.drawLine(rx - 14, cy - 28, rx + 14, cy - 28);
    } else if (activeEm == 5) {
      u8g2.setDrawColor(0);
      u8g2.drawTriangle(lx - 20, cy - 24, lx + 6, cy - 24, lx - 20, cy - 6);
      u8g2.drawTriangle(rx + 20, cy - 24, rx - 6, cy - 24, rx + 20, cy - 6);
      u8g2.setDrawColor(1);
    } else if (activeEm == 6) {
      u8g2.setDrawColor(0);
      u8g2.drawBox(lx - 20, cy - 14, 40, 8);
      u8g2.drawBox(rx - 20, cy - 14, 40, 8);
      u8g2.setDrawColor(1);
    }
  }
}

void drawClock() {
  struct tm t;
  if (!getLocalTime(&t)) {
    u8g2.setFont(u8g2_font_6x13_t_cyrillic);
    u8g2.drawUTF8(15, 35, "Синхронизация...");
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
  pinMode(TOUCH_PIN, INPUT_PULLDOWN);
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
    setLed(30, 20, 0);
  }

  prefs.begin("ai-pet", false);
  gigaKey = prefs.getString("giga", "");
  hfToken = prefs.getString("hf", "");
  cityLat = prefs.getString("lat", "47.23");
  cityLon = prefs.getString("lon", "38.90");
  volumeLevel = prefs.getInt("vol", 19);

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
  configTime(3 * 3600, 0, "pool.ntp.org", "time.nist.gov");
  initMic();

  audio.setPinout(I2S_SPK_BCLK, I2S_SPK_LRC, I2S_SPK_DOUT);
  audio.setVolume(volumeLevel);

  server.on("/", handleWebRoot);
  server.on("/save", HTTP_POST, handleWebSave);
  server.on("/chat", HTTP_POST, handleWebChat);
  server.on("/resetwifi", HTTP_POST, handleResetWifi);
  server.begin();

  lastActivity = millis();
  setLed(0, 0, 15);
  setEmotion(1, 4500);
  showBanner("IP: " + WiFi.localIP().toString(), 4500);
}

void loop() {
  server.handleClient();
  if (radioPlaying) audio.loop();

  if (!weatherFirstDone && millis() > 6000) {
    weatherFirstDone = true;
    updateWeather();
    lastWeatherUpdate = millis();
  }

  static bool lastTouch = LOW;
  static unsigned long downTime = 0, lastRelease = 0;
  static int tapCount = 0;
  bool curTouch = digitalRead(TOUCH_PIN);

  if (curTouch == HIGH && lastTouch == LOW) {
    downTime = millis();
    lastActivity = millis();
  }
  if (curTouch == LOW && lastTouch == HIGH) {
    unsigned long dur = millis() - downTime;
    if (dur >= 650 && dur < 10000) {
      tapCount = 0;
      runVoiceInteraction();
    } else if (dur < 650) {
      tapCount++;
      lastRelease = millis();
    }
  }
  lastTouch = curTouch;

  if (tapCount > 0 && (millis() - lastRelease > 320)) {
    lastActivity = millis();
    if (tapCount == 1) {
      currentScreen = (currentScreen + 1) % 4;
    } else if (tapCount == 2) {
      radioPlaying = !radioPlaying;
      if (radioPlaying) {
        audio.setVolume(volumeLevel);
        audio.connecttohost(stations[currentStation].url);
        setEmotion(1, 2500);
        showBanner(stations[currentStation].name);
      } else {
        audio.stopSong();
        showBanner("Радио пауза");
      }
    } else if (tapCount >= 3) {
      currentScreen = 0;
      setEmotion(1, 3000);
      setLed(0, 50, 10);
      showBanner("Мур-мур!", 2000);
    }
    tapCount = 0;
  }

  if (timerEndMillis > 0 && millis() >= timerEndMillis) {
    timerEndMillis = 0;
    if (radioPlaying) audio.stopSong();
    setLed(60, 0, 0);
    setEmotion(4, 5000);
    audio.setVolume(21);
    audio.connecttospeech("Время вышло! Таймер сработал.", "ru");
    while (audio.isRunning()) { audio.loop(); delay(1); }
    audio.setVolume(volumeLevel);
    if (radioPlaying) audio.connecttohost(stations[currentStation].url);
    setLed(0, 0, 15);
  }

  struct tm t;
  if (alarmHour >= 0 && getLocalTime(&t)) {
    if (t.tm_hour == alarmHour && t.tm_min == alarmMin && !alarmTriggeredToday) {
      alarmTriggeredToday = true;
      radioPlaying = true;
      audio.setVolume(20);
      audio.connecttohost(stations[currentStation].url);
      setEmotion(1, 5000);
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
      u8g2.drawUTF8(2, 62, statusBanner.c_str());
    }
    u8g2.sendBuffer();
    lastFrame = millis();
  }
}
