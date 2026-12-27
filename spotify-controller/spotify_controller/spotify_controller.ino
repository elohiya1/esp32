#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <base64.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ILI9341.h>
#include <XPT2046_Touchscreen.h>
#include <TJpg_Decoder.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>

#include "secrets.h"  // copy secrets.example.h to create it

// Display
#define TFT_CS 15
#define TFT_DC 2
#define TFT_SCK 14
#define TFT_MOSI 13
#define TFT_MISO 12
#define TFT_BL 21

// Touch (separate SPI bus)
#define TOUCH_SCK 25
#define TOUCH_MOSI 32
#define TOUCH_MISO 39
#define TOUCH_CS 33
#define TOUCH_IRQ 36

Adafruit_ILI9341 tft(&SPI, TFT_DC, TFT_CS, -1);
SPIClass touchSPI(HSPI);
XPT2046_Touchscreen touch(TOUCH_CS, TOUCH_IRQ);

String accessToken;
String shownKey;  // what the top of the screen is showing
bool isPlaying = false;
long progressMs = 0;
long durationMs = 0;
unsigned long syncTime = 0;  // when progressMs was last known
long shownSecond = -1;
unsigned long tokenTime = 0;
unsigned long lastPoll = 0;

// ---- Look ----
#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
const uint16_t BG    = RGB(18, 18, 18);
const uint16_t GREEN = RGB(30, 215, 96);
const uint16_t WHITE = RGB(255, 255, 255);
const uint16_t GREY  = RGB(179, 179, 179);
const uint16_t TRACK = RGB(77, 77, 77);

const int ART_X = 10, ART_Y = 10, ART_SIZE = 150;
const int TEXT_X = 172, TEXT_W = 142;
const int TOP_H = 165;     // gradient area; progress and buttons sit below
const int BAR_X = 44, BAR_W = 232, BAR_Y = 172;
const int BUTTON_Y = 213;

// ---- Text ----
// The fonts only cover plain ASCII, so swap accents and curly quotes for lookalikes.
String toAscii(const char* in) {
  static const char* latin =
    "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
  String out;
  const uint8_t* p = (const uint8_t*)in;
  while (*p) {
    uint32_t c = *p++;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (extra) c &= 0x3F >> extra;
    while (extra-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);

    if (c >= 32 && c < 127) out += (char)c;
    else if (c >= 0xC0 && c <= 0xFF) out += latin[c - 0xC0];
    else if (c == 0x2018 || c == 0x2019) out += '\'';
    else if (c == 0x201C || c == 0x201D) out += '"';
    else if (c == 0x2013 || c == 0x2014) out += '-';
    else if (c == 0x2026) out += "...";
    else out += '?';
  }
  return out;
}

int textWidth(const String& text) {
  int16_t x, y;
  uint16_t w, h;
  tft.getTextBounds(text, 0, 0, &x, &y, &w, &h);
  return w;
}

// Splits text into lines that fit TEXT_W using the current font.
// Returns the line count; `cut` is set if the text did not all fit.
int wrapText(String text, String* lines, int maxLines, bool& cut) {
  int count = 0;
  text.trim();
  while (text.length() && count < maxLines) {
    int fit = text.length();
    while (fit > 1 && textWidth(text.substring(0, fit)) > TEXT_W) fit--;
    if (fit < (int)text.length()) {
      int space = text.lastIndexOf(' ', fit);
      if (space > 0) fit = space;
    }
    lines[count++] = text.substring(0, fit);
    text = text.substring(fit);
    text.trim();
  }
  cut = text.length() > 0;
  if (cut && count) {
    String& last = lines[count - 1];
    while (last.length() && textWidth(last + "...") > TEXT_W) last.remove(last.length() - 1);
    last += "...";
  }
  return count;
}

// ---- Background ----
// Fades from the accent colour down to near black, dithered to hide banding.
void drawGradient(int r, int g, int b) {
  static const uint8_t dither[4][4] = {
    {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  static uint16_t line[320];
  for (int y = 0; y < TOP_H; y++) {
    int t = TOP_H - 1 - y;
    int rr = 18 + (r - 18) * t / (TOP_H - 1);
    int gg = 18 + (g - 18) * t / (TOP_H - 1);
    int bb = 18 + (b - 18) * t / (TOP_H - 1);
    for (int x = 0; x < 320; x++) {
      int d = dither[y & 3][x & 3];
      line[x] = RGB(min(255, rr + d / 2), min(255, gg + d / 4), min(255, bb + d / 2));
    }
    tft.drawRGBBitmap(0, y, line, 320, 1);
  }
}

// ---- Album art ----
uint32_t sumR, sumG, sumB, sumWeight;

// First decoding pass: average the cover, favouring colourful pixels.
bool sampleBlock(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* px) {
  for (int i = 0; i < w * h; i += 4) {
    int r = (px[i] >> 8) & 0xF8, g = (px[i] >> 3) & 0xFC, b = (px[i] << 3) & 0xF8;
    int weight = 1 + (max(r, max(g, b)) - min(r, min(g, b))) / 16;
    sumR += r * weight;
    sumG += g * weight;
    sumB += b * weight;
    sumWeight += weight;
  }
  return true;
}

// Second pass: put it on screen.
bool drawBlock(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* px) {
  tft.drawRGBBitmap(x, y, px, w, h);
  return true;
}

// Downloads a JPEG into a new buffer. The caller frees it.
uint8_t* downloadImage(const char* url, int& length) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, url);
  uint8_t* data = nullptr;
  int code = http.GET();
  length = http.getSize();
  if (code == 200 && length > 0 && length < 80000 && (data = (uint8_t*)malloc(length))) {
    if (http.getStreamPtr()->readBytes(data, length) != (size_t)length) {
      free(data);
      data = nullptr;
    }
  }
  if (!data) Serial.printf("Art failed: %d, %d bytes\n", code, length);
  http.end();
  return data;
}

void drawTrack(const String& title, const String& artist, const char* artUrl, int artWidth) {
  int length = 0;
  uint8_t* jpeg = artUrl[0] ? downloadImage(artUrl, length) : nullptr;

  int r = 70, g = 70, b = 70;  // used when there is no art
  int scale = artWidth > ART_SIZE * 2 ? 4 : artWidth > ART_SIZE ? 2 : 1;
  TJpgDec.setJpgScale(scale);
  if (jpeg) {
    sumR = sumG = sumB = sumWeight = 0;
    TJpgDec.setCallback(sampleBlock);
    if (TJpgDec.drawJpg(0, 0, jpeg, length) == JDR_OK && sumWeight) {
      r = sumR / sumWeight;
      g = sumG / sumWeight;
      b = sumB / sumWeight;
      int peak = max(1, max(r, max(g, b)));
      int target = constrain(peak, 70, 140);  // keep white text readable
      r = r * target / peak;
      g = g * target / peak;
      b = b * target / peak;
    }
  }

  drawGradient(r, g, b);

  if (jpeg) {
    TJpgDec.setCallback(drawBlock);
    TJpgDec.drawJpg(ART_X, ART_Y, jpeg, length);
    free(jpeg);
  } else {  // music note placeholder
    tft.fillRect(ART_X, ART_Y, ART_SIZE, ART_SIZE, RGB(40, 40, 40));
    tft.fillCircle(ART_X + 60, ART_Y + 100, 14, GREY);
    tft.fillRect(ART_X + 70, ART_Y + 45, 5, 55, GREY);
    tft.fillTriangle(ART_X + 75, ART_Y + 45, ART_X + 100, ART_Y + 62, ART_X + 75, ART_Y + 60, GREY);
  }

  tft.setFont();
  tft.setTextSize(1);
  tft.setTextColor(WHITE);
  tft.setCursor(TEXT_X, 14);
  tft.print("NOW PLAYING");

  // Title: big if it fits in three lines, otherwise smaller.
  String lines[4];
  bool cut;
  int lineHeight = 23;
  tft.setFont(&FreeSansBold12pt7b);
  int count = wrapText(title, lines, 3, cut);
  if (cut) {
    lineHeight = 19;
    tft.setFont(&FreeSansBold9pt7b);
    count = wrapText(title, lines, 4, cut);
  }
  int y = 48;
  for (int i = 0; i < count; i++, y += lineHeight) {
    tft.setCursor(TEXT_X, y);
    tft.print(lines[i]);
  }

  tft.setFont(&FreeSans9pt7b);
  tft.setTextColor(RGB(215, 215, 215));
  count = wrapText(artist, lines, 2, cut);
  y += 4;
  for (int i = 0; i < count; i++, y += 18) {
    tft.setCursor(TEXT_X, y);
    tft.print(lines[i]);
  }
  tft.setFont();
}

// ---- Status screens ----
void drawLogo(int cx, int cy) {
  tft.fillCircle(cx, cy, 36, GREEN);
  const int radius[3] = {44, 33, 23}, thick[3] = {4, 3, 2};
  for (int i = 0; i < 3; i++) {
    for (int a = -33; a <= 33; a += 2) {
      float rad = (a + 4) * DEG_TO_RAD;  // slight tilt
      tft.fillCircle(cx + radius[i] * sin(rad) - 2, cy + 30 - radius[i] * cos(rad), thick[i], BG);
    }
  }
}

void printCentred(const String& text, int y) {
  tft.setCursor(160 - textWidth(text) / 2, y);
  tft.print(text);
}

void showMessage(const String& heading, const String& detail) {
  String key = "msg|" + heading + "|" + detail;
  if (key == shownKey) return;  // avoid flicker
  shownKey = key;
  durationMs = 0;
  tft.fillRect(0, 0, 320, BAR_Y + 10, BG);
  drawLogo(160, 60);
  tft.setTextSize(1);
  tft.setFont(&FreeSansBold12pt7b);
  tft.setTextColor(WHITE);
  printCentred(heading, 130);
  tft.setFont(&FreeSans9pt7b);
  tft.setTextColor(GREY);
  printCentred(detail, 156);
  tft.setFont();
}

// ---- Progress bar and buttons ----
long currentProgress() {
  long p = progressMs + (isPlaying ? (long)(millis() - syncTime) : 0);
  return constrain(p, 0L, durationMs);
}

void drawTime(int x, long seconds) {
  tft.setFont();
  tft.setTextSize(1);
  tft.setTextColor(GREY);
  tft.setCursor(x, BAR_Y - 3);
  tft.printf("%ld:%02ld", seconds / 60, seconds % 60);
}

void drawProgress(bool force) {
  if (durationMs <= 0) return;
  long p = currentProgress();
  if (!force && p / 1000 == shownSecond) return;
  shownSecond = p / 1000;

  int filled = (int64_t)BAR_W * p / durationMs;
  tft.fillRect(0, BAR_Y - 5, 320, 11, BG);
  tft.fillRoundRect(BAR_X, BAR_Y - 2, BAR_W, 4, 2, TRACK);
  tft.fillRect(BAR_X, BAR_Y - 2, filled, 4, GREEN);
  tft.fillCircle(BAR_X + filled, BAR_Y, 4, WHITE);
  drawTime(6, p / 1000);
  drawTime(BAR_X + BAR_W + 10, durationMs / 1000);
}

void drawPlayButton() {
  const int x = 160, y = BUTTON_Y;
  tft.fillCircle(x, y, 24, GREEN);
  if (isPlaying) {
    tft.fillRect(x - 8, y - 10, 6, 21, BG);
    tft.fillRect(x + 3, y - 10, 6, 21, BG);
  } else {
    tft.fillTriangle(x - 6, y - 11, x - 6, y + 11, x + 12, y, BG);
  }
}

// direction is -1 for previous, +1 for next
void drawSkipButton(int direction, uint16_t colour) {
  int x = 160 + direction * 75, y = BUTTON_Y;
  tft.fillTriangle(x - direction * 9, y - 10, x - direction * 9, y + 10, x + direction * 6, y, colour);
  tft.fillRect(x + (direction > 0 ? 7 : -10), y - 10, 4, 21, colour);
}

void drawButtons() {
  drawSkipButton(-1, WHITE);
  drawPlayButton();
  drawSkipButton(1, WHITE);
}

bool refreshAccessToken() {
  WiFiClientSecure client;
  client.setInsecure();  // skips certificate checking
  HTTPClient http;
  http.begin(client, "https://accounts.spotify.com/api/token");
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  http.addHeader("Authorization",
                 "Basic " + base64::encode(String(CLIENT_ID) + ":" + CLIENT_SECRET));
  int code = http.POST(String("grant_type=refresh_token&refresh_token=") + REFRESH_TOKEN);

  bool ok = false;
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      accessToken = doc["access_token"].as<String>();
      tokenTime = millis();
      ok = true;
    }
  }
  Serial.printf("Token request: %d\n", code);
  http.end();
  return ok;
}

void sendCommand(const char* method, const char* path) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, String("https://api.spotify.com/v1/me/player/") + path);
  http.addHeader("Authorization", "Bearer " + accessToken);
  http.addHeader("Content-Length", "0");
  int code = http.sendRequest(method);
  Serial.printf("%s %s: %d\n", method, path, code);
  http.end();
}

void updateNowPlaying() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, "https://api.spotify.com/v1/me/player/currently-playing");
  http.addHeader("Authorization", "Bearer " + accessToken);
  int code = http.GET();
  String body = code == 200 ? http.getString() : String();
  http.end();  // free this connection before downloading album art
  client.stop();

  if (code == 200) {
    JsonDocument filter;
    filter["is_playing"] = true;
    filter["progress_ms"] = true;
    filter["item"]["name"] = true;
    filter["item"]["duration_ms"] = true;
    filter["item"]["artists"][0]["name"] = true;
    filter["item"]["album"]["images"][0]["url"] = true;
    filter["item"]["album"]["images"][0]["width"] = true;

    JsonDocument doc;
    if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return;
    body = String();

    bool nowPlaying = doc["is_playing"];
    if (nowPlaying != isPlaying) {
      isPlaying = nowPlaying;
      drawPlayButton();
    }
    if (doc["item"].isNull()) {  // adverts and podcasts have no track details
      showMessage("Spotify", isPlaying ? "Playing something else" : "Paused");
      return;
    }

    String title = toAscii(doc["item"]["name"] | "Unknown");
    String artist;
    for (JsonObject a : doc["item"]["artists"].as<JsonArray>()) {
      if (artist.length()) artist += ", ";
      artist += toAscii(a["name"] | "");
    }

    // Prefer the 300px cover, which halves neatly to 150px.
    const char* artUrl = "";
    int artWidth = 0;
    for (JsonObject image : doc["item"]["album"]["images"].as<JsonArray>()) {
      int width = image["width"] | 0;
      if (!artUrl[0] || width == 300) {
        artUrl = image["url"] | "";
        artWidth = width;
      }
    }

    progressMs = doc["progress_ms"] | 0;
    durationMs = doc["item"]["duration_ms"] | 0;
    syncTime = millis();

    String key = title + "|" + artist + "|" + artUrl;
    if (key != shownKey) {
      shownKey = key;
      drawTrack(title, artist, artUrl, artWidth);
    }
    drawProgress(true);
  } else if (code == 204) {
    showMessage("Nothing playing", "Start Spotify first");
  } else if (code == 401) {
    refreshAccessToken();
  } else {
    showMessage("Spotify error", String(code));
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);
  SPI.begin(TFT_SCK, TFT_MISO, TFT_MOSI, TFT_CS);
  tft.begin();
  tft.setRotation(1);
  tft.fillScreen(BG);
  tft.setTextWrap(false);
  TJpgDec.setSwapBytes(false);

  touchSPI.begin(TOUCH_SCK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS);
  touch.begin(touchSPI);
  touch.setRotation(1);

  showMessage("Spotify", "Connecting to Wi-Fi...");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) delay(250);

  if (!refreshAccessToken()) showMessage("Login failed", "Check your keys");
  drawButtons();
}

void loop() {
  if (millis() - tokenTime > 50UL * 60UL * 1000UL) refreshAccessToken();  // lasts 1 hour

  if (touch.touched()) {
    TS_Point p = touch.getPoint();
    int x = constrain(map(p.x, 200, 3900, 0, 319), 0, 319);
    int y = constrain(map(p.y, 240, 3800, 0, 239), 0, 239);
    Serial.printf("Touch x=%d y=%d\n", x, y);

    if (y > 180) {
      if (x < 120) {
        drawSkipButton(-1, GREEN);
        sendCommand("POST", "previous");
      } else if (x < 200) {
        const char* command = isPlaying ? "pause" : "play";
        progressMs = currentProgress();
        syncTime = millis();
        isPlaying = !isPlaying;
        drawPlayButton();  // respond to the tap right away
        sendCommand("PUT", command);
      } else {
        drawSkipButton(1, GREEN);
        sendCommand("POST", "next");
      }
      delay(400);
      updateNowPlaying();
      drawButtons();
    }
    while (touch.touched()) delay(20);  // one action per tap
  }

  if (millis() - lastPoll > 3000) {
    lastPoll = millis();
    updateNowPlaying();
  }
  drawProgress(false);
}