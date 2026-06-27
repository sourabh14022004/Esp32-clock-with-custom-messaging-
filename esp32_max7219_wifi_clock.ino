/*
  ESP32 WROOM + MAX7219 8x32 Wi-Fi Clock

  Features:
  - 12-hour time from NTP, shown as HH:MMA/P, for example 09:42P
  - Web page at the ESP32 IP address to set/clear custom scrolling text
  - Custom text scrolls between clock display intervals
  - Optional weather text from Open-Meteo, no API key required

  Arduino libraries to install:
  - MD_MAX72XX by MajicDesigns

  Typical ESP32 VSPI wiring for FC-16 8x32 module:
  - VCC  -> 5V
  - GND  -> GND
  - DIN  -> GPIO 23
  - CLK  -> GPIO 18
  - CS   -> GPIO 5
*/

#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <MD_MAX72xx.h>
#include <SPI.h>
#include <sys/time.h>
#include <time.h>

// -------------------- User settings --------------------

const char* WIFI_SSID = " ";  // your wifi ssid
const char* WIFI_PASSWORD = " ";  // your wifi password

// Open the ESP32 IP in a browser. Leave WEB_PASSWORD empty to disable login.
const char* WEB_USER = "admin";
const char* WEB_PASSWORD = "admin";

// India Standard Time = UTC + 5:30 = 19800 seconds.
// For another timezone, change this value.
const long GMT_OFFSET_SECONDS = 19800;
const int DAYLIGHT_OFFSET_SECONDS = 0;

// Weather location. Change these for your city.
const float WEATHER_LATITUDE = 28.6139;   // New Delhi example
const float WEATHER_LONGITUDE = 77.2090;

const bool WEATHER_ENABLED_BY_DEFAULT = true;

// Display module settings.
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW
#define MAX_DEVICES 4
#define CS_PIN 5

const uint8_t DISPLAY_INTENSITY = 3;       // 0 to 15
const bool DISPLAY_REVERSED = true;       // set true if the text is mirrored
const bool DISPLAY_FLIPPED_ROWS = false;   // set true if the text is upside-down

// Timing.
const uint32_t CLOCK_REFRESH_MS = 250;
const uint32_t CUSTOM_TEXT_INTERVAL_MS_DEFAULT = 60000;  // custom text every 60 sec
const uint32_t WEATHER_TEXT_INTERVAL_MS = 300000;        // weather scroll every 5 min
const uint32_t WEATHER_FETCH_INTERVAL_MS = 1800000;      // refresh weather every 30 min
const uint16_t SCROLL_STEP_MS = 60;                      // lower = faster scroll
const uint32_t SERIAL_TIME_PRINT_MS = 1000;              // print time every 1 sec
const uint32_t NTP_WAIT_TIMEOUT_MS = 20000;              // wait up to 20 sec for time
const uint32_t NTP_RETRY_INTERVAL_MS = 30000;            // retry time sync every 30 sec

// -------------------- Globals --------------------

const uint8_t MATRIX_WIDTH = MAX_DEVICES * 8;
const uint8_t MATRIX_HEIGHT = 8;

MD_MAX72XX mx(HARDWARE_TYPE, CS_PIN, MAX_DEVICES);
WebServer server(80);
Preferences prefs;

String customText;
String weatherText;
bool weatherEnabled = WEATHER_ENABLED_BY_DEFAULT;
uint32_t customTextIntervalMs = CUSTOM_TEXT_INTERVAL_MS_DEFAULT;

enum DisplayMode {
  MODE_CLOCK,
  MODE_SCROLLING
};

DisplayMode displayMode = MODE_CLOCK;
String scrollText;
int16_t scrollX = MATRIX_WIDTH;
int16_t scrollPixelWidth = 0;
uint32_t lastClockDrawMs = 0;
uint32_t lastScrollStepMs = 0;
uint32_t lastCustomShownMs = 0;
uint32_t lastWeatherShownMs = 0;
uint32_t lastWeatherFetchMs = 0;
uint32_t lastSerialTimePrintMs = 0;
uint32_t lastTimeSyncAttemptMs = 0;
bool timeIsSynced = false;

// -------------------- Small clock font --------------------

const uint8_t SMALL_SPACE[] = {0x00};
const uint8_t SMALL_COLON[] = {0x0A};
const uint8_t SMALL_A[] = {0x1E, 0x05, 0x1E};
const uint8_t SMALL_P[] = {0x1F, 0x05, 0x07};
const uint8_t SMALL_DASH[] = {0x04, 0x04, 0x04};

const uint8_t SMALL_DIGITS[10][3] = {
  {0x1F, 0x11, 0x1F}, // 0
  {0x00, 0x1F, 0x00}, // 1
  {0x1D, 0x15, 0x17}, // 2
  {0x15, 0x15, 0x1F}, // 3
  {0x07, 0x04, 0x1F}, // 4
  {0x17, 0x15, 0x1D}, // 5
  {0x1F, 0x15, 0x1D}, // 6
  {0x01, 0x01, 0x1F}, // 7
  {0x1F, 0x15, 0x1F}, // 8
  {0x17, 0x15, 0x1F}  // 9
};

// -------------------- Drawing helpers --------------------

void drawPixel(int16_t x, int16_t y, bool on) {
  if (x < 0 || x >= MATRIX_WIDTH || y < 0 || y >= MATRIX_HEIGHT) return;

  uint8_t mappedX = DISPLAY_REVERSED ? (MATRIX_WIDTH - 1 - x) : x;
  uint8_t mappedY = DISPLAY_FLIPPED_ROWS ? (MATRIX_HEIGHT - 1 - y) : y;
  mx.setPoint(mappedY, mappedX, on);
}

void clearDisplay() {
  mx.clear();
}

uint8_t getSmallCharColumns(char c, const uint8_t*& columns) {
  if (c >= '0' && c <= '9') {
    columns = SMALL_DIGITS[c - '0'];
    return 3;
  }
  if (c == ':') {
    columns = SMALL_COLON;
    return 1;
  }
  if (c == 'A') {
    columns = SMALL_A;
    return 3;
  }
  if (c == 'P') {
    columns = SMALL_P;
    return 3;
  }
  if (c == '-') {
    columns = SMALL_DASH;
    return 3;
  }

  columns = SMALL_SPACE;
  return 1;
}

uint8_t smallTextWidth(const char* text) {
  uint8_t width = 0;
  for (uint8_t i = 0; text[i] != '\0'; i++) {
    const uint8_t* columns;
    width += getSmallCharColumns(text[i], columns);
    if (text[i + 1] != '\0') width++;
  }
  return width;
}

void drawSmallTextCentered(const char* text, bool colonOn) {
  clearDisplay();

  int16_t x = (MATRIX_WIDTH - smallTextWidth(text)) / 2;
  const uint8_t yOffset = 1;

  for (uint8_t i = 0; text[i] != '\0'; i++) {
    const uint8_t* columns;
    uint8_t width = getSmallCharColumns(text[i], columns);

    for (uint8_t col = 0; col < width; col++) {
      uint8_t bits = columns[col];
      if (text[i] == ':' && !colonOn) bits = 0;

      for (uint8_t row = 0; row < 5; row++) {
        drawPixel(x + col, yOffset + row, bits & (1 << row));
      }
    }
    x += width + 1;
  }

  mx.update();
}

// -------------------- 5x7 scrolling font --------------------

void getFont5x7(char raw, uint8_t out[5]) {
  char c = raw;
  if (c >= 'a' && c <= 'z') c -= 32;

  out[0] = out[1] = out[2] = out[3] = out[4] = 0x00;

  switch (c) {
    case 'A': out[0]=0x7E; out[1]=0x11; out[2]=0x11; out[3]=0x11; out[4]=0x7E; break;
    case 'B': out[0]=0x7F; out[1]=0x49; out[2]=0x49; out[3]=0x49; out[4]=0x36; break;
    case 'C': out[0]=0x3E; out[1]=0x41; out[2]=0x41; out[3]=0x41; out[4]=0x22; break;
    case 'D': out[0]=0x7F; out[1]=0x41; out[2]=0x41; out[3]=0x22; out[4]=0x1C; break;
    case 'E': out[0]=0x7F; out[1]=0x49; out[2]=0x49; out[3]=0x49; out[4]=0x41; break;
    case 'F': out[0]=0x7F; out[1]=0x09; out[2]=0x09; out[3]=0x09; out[4]=0x01; break;
    case 'G': out[0]=0x3E; out[1]=0x41; out[2]=0x49; out[3]=0x49; out[4]=0x7A; break;
    case 'H': out[0]=0x7F; out[1]=0x08; out[2]=0x08; out[3]=0x08; out[4]=0x7F; break;
    case 'I': out[0]=0x00; out[1]=0x41; out[2]=0x7F; out[3]=0x41; out[4]=0x00; break;
    case 'J': out[0]=0x20; out[1]=0x40; out[2]=0x41; out[3]=0x3F; out[4]=0x01; break;
    case 'K': out[0]=0x7F; out[1]=0x08; out[2]=0x14; out[3]=0x22; out[4]=0x41; break;
    case 'L': out[0]=0x7F; out[1]=0x40; out[2]=0x40; out[3]=0x40; out[4]=0x40; break;
    case 'M': out[0]=0x7F; out[1]=0x02; out[2]=0x0C; out[3]=0x02; out[4]=0x7F; break;
    case 'N': out[0]=0x7F; out[1]=0x04; out[2]=0x08; out[3]=0x10; out[4]=0x7F; break;
    case 'O': out[0]=0x3E; out[1]=0x41; out[2]=0x41; out[3]=0x41; out[4]=0x3E; break;
    case 'P': out[0]=0x7F; out[1]=0x09; out[2]=0x09; out[3]=0x09; out[4]=0x06; break;
    case 'Q': out[0]=0x3E; out[1]=0x41; out[2]=0x51; out[3]=0x21; out[4]=0x5E; break;
    case 'R': out[0]=0x7F; out[1]=0x09; out[2]=0x19; out[3]=0x29; out[4]=0x46; break;
    case 'S': out[0]=0x46; out[1]=0x49; out[2]=0x49; out[3]=0x49; out[4]=0x31; break;
    case 'T': out[0]=0x01; out[1]=0x01; out[2]=0x7F; out[3]=0x01; out[4]=0x01; break;
    case 'U': out[0]=0x3F; out[1]=0x40; out[2]=0x40; out[3]=0x40; out[4]=0x3F; break;
    case 'V': out[0]=0x1F; out[1]=0x20; out[2]=0x40; out[3]=0x20; out[4]=0x1F; break;
    case 'W': out[0]=0x7F; out[1]=0x20; out[2]=0x18; out[3]=0x20; out[4]=0x7F; break;
    case 'X': out[0]=0x63; out[1]=0x14; out[2]=0x08; out[3]=0x14; out[4]=0x63; break;
    case 'Y': out[0]=0x07; out[1]=0x08; out[2]=0x70; out[3]=0x08; out[4]=0x07; break;
    case 'Z': out[0]=0x61; out[1]=0x51; out[2]=0x49; out[3]=0x45; out[4]=0x43; break;

    case '0': out[0]=0x3E; out[1]=0x51; out[2]=0x49; out[3]=0x45; out[4]=0x3E; break;
    case '1': out[0]=0x00; out[1]=0x42; out[2]=0x7F; out[3]=0x40; out[4]=0x00; break;
    case '2': out[0]=0x42; out[1]=0x61; out[2]=0x51; out[3]=0x49; out[4]=0x46; break;
    case '3': out[0]=0x21; out[1]=0x41; out[2]=0x45; out[3]=0x4B; out[4]=0x31; break;
    case '4': out[0]=0x18; out[1]=0x14; out[2]=0x12; out[3]=0x7F; out[4]=0x10; break;
    case '5': out[0]=0x27; out[1]=0x45; out[2]=0x45; out[3]=0x45; out[4]=0x39; break;
    case '6': out[0]=0x3C; out[1]=0x4A; out[2]=0x49; out[3]=0x49; out[4]=0x30; break;
    case '7': out[0]=0x01; out[1]=0x71; out[2]=0x09; out[3]=0x05; out[4]=0x03; break;
    case '8': out[0]=0x36; out[1]=0x49; out[2]=0x49; out[3]=0x49; out[4]=0x36; break;
    case '9': out[0]=0x06; out[1]=0x49; out[2]=0x49; out[3]=0x29; out[4]=0x1E; break;

    case ' ': break;
    case '.': out[0]=0x00; out[1]=0x60; out[2]=0x60; out[3]=0x00; out[4]=0x00; break;
    case ',': out[0]=0x00; out[1]=0x80; out[2]=0x60; out[3]=0x00; out[4]=0x00; break;
    case ':': out[0]=0x00; out[1]=0x36; out[2]=0x36; out[3]=0x00; out[4]=0x00; break;
    case '-': out[0]=0x08; out[1]=0x08; out[2]=0x08; out[3]=0x08; out[4]=0x08; break;
    case '/': out[0]=0x20; out[1]=0x10; out[2]=0x08; out[3]=0x04; out[4]=0x02; break;
    case '%': out[0]=0x23; out[1]=0x13; out[2]=0x08; out[3]=0x64; out[4]=0x62; break;
    case '!': out[0]=0x00; out[1]=0x00; out[2]=0x5F; out[3]=0x00; out[4]=0x00; break;
    case '?': out[0]=0x02; out[1]=0x01; out[2]=0x51; out[3]=0x09; out[4]=0x06; break;
    case '+': out[0]=0x08; out[1]=0x08; out[2]=0x3E; out[3]=0x08; out[4]=0x08; break;
    default: out[0]=0x7F; out[1]=0x41; out[2]=0x5D; out[3]=0x41; out[4]=0x7F; break;
  }
}

int16_t scrollingTextWidth(const String& text) {
  return text.length() * 6;
}

void startScroll(const String& text) {
  if (text.length() == 0) return;
  scrollText = text;
  scrollX = MATRIX_WIDTH;
  scrollPixelWidth = scrollingTextWidth(scrollText);
  displayMode = MODE_SCROLLING;
  lastScrollStepMs = 0;
}

bool drawScrollStep() {
  clearDisplay();

  for (uint16_t i = 0; i < scrollText.length(); i++) {
    uint8_t cols[5];
    getFont5x7(scrollText[i], cols);
    int16_t charX = scrollX + (i * 6);

    for (uint8_t col = 0; col < 5; col++) {
      int16_t x = charX + col;
      if (x < 0 || x >= MATRIX_WIDTH) continue;

      for (uint8_t row = 0; row < 7; row++) {
        drawPixel(x, row, cols[col] & (1 << row));
      }
    }
  }

  mx.update();
  scrollX--;

  if (scrollX < -scrollPixelWidth) {
    displayMode = MODE_CLOCK;
    clearDisplay();
    mx.update();
    return true;
  }
  return false;
}

// -------------------- Time and weather --------------------

void startTimeSync() {
  Serial.println("[time] Starting NTP with UTC+5:30 offset...");
  Serial.print("[net] Gateway: ");
  Serial.print(WiFi.gatewayIP());
  Serial.print(" DNS: ");
  Serial.print(WiFi.dnsIP());
  Serial.print(" RSSI: ");
  Serial.print(WiFi.RSSI());
  Serial.println(" dBm");

  configTime(
    GMT_OFFSET_SECONDS,
    DAYLIGHT_OFFSET_SECONDS,
    "in.pool.ntp.org",
    "pool.ntp.org",
    "time.google.com"
  );

  lastTimeSyncAttemptMs = millis();
}

bool readClockTime(struct tm& timeinfo, uint32_t timeoutMs = 50) {
  bool ok = getLocalTime(&timeinfo, timeoutMs);
  bool valid = ok && timeinfo.tm_year >= 120;
  if (valid) timeIsSynced = true;
  return valid;
}

int monthNumber(const String& month) {
  if (month == "Jan") return 1;
  if (month == "Feb") return 2;
  if (month == "Mar") return 3;
  if (month == "Apr") return 4;
  if (month == "May") return 5;
  if (month == "Jun") return 6;
  if (month == "Jul") return 7;
  if (month == "Aug") return 8;
  if (month == "Sep") return 9;
  if (month == "Oct") return 10;
  if (month == "Nov") return 11;
  if (month == "Dec") return 12;
  return 0;
}

int64_t daysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yearOfEra = (unsigned)(year - era * 400);
  const unsigned dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return era * 146097LL + (int64_t)dayOfEra - 719468LL;
}

bool parseHttpDateToEpoch(const String& dateLine, time_t& epochUtc) {
  // Example: Date: Sat, 27 Jun 2026 08:30:00 GMT
  int comma = dateLine.indexOf(',');
  if (comma < 0) return false;

  String date = dateLine.substring(comma + 1);
  date.trim();

  int day = date.substring(0, 2).toInt();
  String monthText = date.substring(3, 6);
  int year = date.substring(7, 11).toInt();
  int hour = date.substring(12, 14).toInt();
  int minute = date.substring(15, 17).toInt();
  int second = date.substring(18, 20).toInt();
  int month = monthNumber(monthText);

  if (day <= 0 || month <= 0 || year < 2020) return false;

  epochUtc = (time_t)(daysFromCivil(year, month, day) * 86400LL + hour * 3600L + minute * 60L + second);
  return true;
}

bool syncTimeFromHttpDate() {
  Serial.println("[time] Trying HTTP Date fallback...");

  WiFiClient client;
  if (!client.connect("google.com", 80)) {
    Serial.println("[time] HTTP Date fallback connection failed.");
    return false;
  }

  client.print("HEAD /generate_204 HTTP/1.1\r\n");
  client.print("Host: google.com\r\n");
  client.print("Connection: close\r\n\r\n");

  uint32_t started = millis();
  while (client.connected() && millis() - started < 5000) {
    String line = client.readStringUntil('\n');
    line.trim();

    if (line.startsWith("Date: ")) {
      time_t epochUtc;
      if (!parseHttpDateToEpoch(line, epochUtc)) {
        Serial.print("[time] Could not parse HTTP date: ");
        Serial.println(line);
        client.stop();
        return false;
      }

      struct timeval tv = { epochUtc, 0 };
      settimeofday(&tv, nullptr);
      timeIsSynced = true;

      struct tm timeinfo;
      readClockTime(timeinfo, 50);
      char buffer[32];
      strftime(buffer, sizeof(buffer), "%Y-%m-%d %I:%M:%S %p", &timeinfo);
      Serial.print("[time] HTTP Date synced: ");
      Serial.println(buffer);

      client.stop();
      return true;
    }

    if (line.length() == 0) break;
  }

  Serial.println("[time] HTTP Date header not found.");
  client.stop();
  return false;
}

bool waitForTimeSync(uint32_t timeoutMs) {
  Serial.println("[time] Waiting for NTP time sync...");
  uint32_t started = millis();

  while (millis() - started < timeoutMs) {
    struct tm timeinfo;
    if (readClockTime(timeinfo, 500)) {
      char buffer[32];
      strftime(buffer, sizeof(buffer), "%Y-%m-%d %I:%M:%S %p", &timeinfo);
      Serial.print("[time] Synced: ");
      Serial.println(buffer);
      return true;
    }

    Serial.println("[time] Still waiting...");
    delay(500);
  }

  Serial.println("[time] NTP sync failed. Trying web fallback.");
  if (syncTimeFromHttpDate()) return true;

  Serial.println("[time] Time sync failed. Check internet/DNS or try another hotspot.");
  return false;
}

void printTimeToSerial() {
  Serial.print("[clock] WiFi=");
  Serial.print(WiFi.status() == WL_CONNECTED ? "connected" : "not connected");

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(" IP=");
    Serial.print(WiFi.localIP());
  }

  struct tm timeinfo;
  if (!readClockTime(timeinfo, 50)) {
    Serial.println(" time=not synced yet");
    return;
  }

  char fullTime[32];
  strftime(fullTime, sizeof(fullTime), "%Y-%m-%d %I:%M:%S %p", &timeinfo);

  int hour12 = timeinfo.tm_hour % 12;
  if (hour12 == 0) hour12 = 12;

  char displayTime[8];
  snprintf(displayTime, sizeof(displayTime), "%02d:%02d%c", hour12, timeinfo.tm_min, timeinfo.tm_hour >= 12 ? 'P' : 'A');

  Serial.print(" time=");
  Serial.print(fullTime);
  Serial.print(" display=");
  Serial.println(displayTime);
}

void drawClock() {
  struct tm timeinfo;
  if (!readClockTime(timeinfo, 10)) {
    drawSmallTextCentered("--:--A", true);
    return;
  }

  int hour12 = timeinfo.tm_hour % 12;
  if (hour12 == 0) hour12 = 12;

  char buffer[8];
  snprintf(buffer, sizeof(buffer), "%02d:%02d%c", hour12, timeinfo.tm_min, timeinfo.tm_hour >= 12 ? 'P' : 'A');

  drawSmallTextCentered(buffer, timeinfo.tm_sec % 2 == 0);
}

float parseNumberInSection(const String& section, const char* key) {
  String marker = String("\"") + key + "\":";
  int pos = section.indexOf(marker);
  if (pos < 0) return NAN;

  pos += marker.length();
  while (pos < section.length() && (section[pos] == ' ' || section[pos] == '[')) pos++;
  return section.substring(pos).toFloat();
}

String weatherCodeText(int code) {
  switch (code) {
    case 0: return "CLEAR";
    case 1:
    case 2: return "PARTLY CLOUDY";
    case 3: return "CLOUDY";
    case 45:
    case 48: return "FOG";
    case 51:
    case 53:
    case 55: return "DRIZZLE";
    case 56:
    case 57: return "FREEZING DRIZZLE";
    case 61:
    case 63:
    case 65: return "RAIN";
    case 66:
    case 67: return "FREEZING RAIN";
    case 71:
    case 73:
    case 75:
    case 77: return "SNOW";
    case 80:
    case 81:
    case 82: return "SHOWERS";
    case 85:
    case 86: return "SNOW SHOWERS";
    case 95: return "THUNDER";
    case 96:
    case 99: return "THUNDER HAIL";
    default: return "WEATHER";
  }
}

void fetchWeather() {
  if (!weatherEnabled || WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();

  String url = "https://api.open-meteo.com/v1/forecast?latitude=";
  url += String(WEATHER_LATITUDE, 4);
  url += "&longitude=";
  url += String(WEATHER_LONGITUDE, 4);
  url += "&current=temperature_2m,weather_code";
  url += "&daily=weather_code,temperature_2m_max,temperature_2m_min";
  url += "&timezone=auto&forecast_days=1";

  HTTPClient http;
  if (!http.begin(client, url)) {
    weatherText = "WEATHER ERROR";
    return;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    weatherText = String("WEATHER HTTP ") + String(code);
    http.end();
    return;
  }

  String body = http.getString();
  http.end();

  int currentStart = body.indexOf("\"current\":{");
  int currentEnd = body.indexOf("}", currentStart);
  int dailyStart = body.indexOf("\"daily\":{");
  int dailyEnd = body.indexOf("}", dailyStart);

  if (currentStart < 0 || currentEnd < 0 || dailyStart < 0 || dailyEnd < 0) {
    weatherText = "WEATHER DATA ERROR";
    return;
  }

  String current = body.substring(currentStart, currentEnd);
  String daily = body.substring(dailyStart, dailyEnd);

  float temp = parseNumberInSection(current, "temperature_2m");
  int currentWeatherCode = (int)parseNumberInSection(current, "weather_code");
  float high = parseNumberInSection(daily, "temperature_2m_max");
  float low = parseNumberInSection(daily, "temperature_2m_min");

  if (isnan(temp) || isnan(high) || isnan(low)) {
    weatherText = "WEATHER PARSE ERROR";
    return;
  }

  weatherText = "WEATHER ";
  weatherText += String((int)round(temp));
  weatherText += "C ";
  weatherText += weatherCodeText(currentWeatherCode);
  weatherText += " HI ";
  weatherText += String((int)round(high));
  weatherText += "C LO ";
  weatherText += String((int)round(low));
  weatherText += "C";
}

// -------------------- Web portal --------------------

String htmlEscape(String input) {
  input.replace("&", "&amp;");
  input.replace("<", "&lt;");
  input.replace(">", "&gt;");
  input.replace("\"", "&quot;");
  return input;
}

bool checkWebLogin() {
  if (String(WEB_PASSWORD).length() == 0) return true;
  if (server.authenticate(WEB_USER, WEB_PASSWORD)) return true;
  server.requestAuthentication();
  return false;
}

void sendHomePage() {
  if (!checkWebLogin()) return;

  String page = "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>";
  page += "<title>ESP32 Matrix Clock</title>";
  page += "<style>body{font-family:Arial,sans-serif;margin:24px;max-width:620px;background:#111;color:#eee}";
  page += "input,textarea,button{font:inherit;width:100%;box-sizing:border-box;margin:8px 0;padding:10px;border-radius:6px;border:1px solid #555}";
  page += "button{background:#2f7df6;color:white;border:0;cursor:pointer}.row{display:flex;gap:12px}.row>*{flex:1}";
  page += "label{display:block;margin-top:12px;color:#ccc}.muted{color:#aaa;font-size:14px}</style></head><body>";
  page += "<h2>ESP32 Matrix Clock</h2>";
  page += String("<p class='muted'>IP: ") + WiFi.localIP().toString() + "</p>";
  page += "<form method='POST' action='/save'>";
  page += "<label>Custom text</label>";
  page += String("<textarea name='message' rows='4' maxlength='180'>") + htmlEscape(customText) + "</textarea>";
  page += "<label>Show custom text every seconds</label>";
  page += String("<input name='interval' type='number' min='10' max='3600' value='") + String(customTextIntervalMs / 1000) + "'>";
  page += "<label><input name='weather' type='checkbox' style='width:auto' ";
  page += weatherEnabled ? "checked" : "";
  page += "> Enable weather</label>";
  page += "<button type='submit'>Save</button>";
  page += "</form>";
  page += "<form method='POST' action='/clear'><button type='submit'>Clear Custom Text</button></form>";
  page += String("<p class='muted'>Weather: ") + htmlEscape(weatherText.length() ? weatherText : "not loaded yet") + "</p>";
  page += String("<p class='muted'>Login: ") + String(WEB_USER) + " / " + String(WEB_PASSWORD) + "</p>";
  page += "</body></html>";

  server.send(200, "text/html", page);
}

void handleSave() {
  if (!checkWebLogin()) return;

  customText = server.arg("message");
  customText.replace("\r", " ");
  customText.replace("\n", " ");
  customText.trim();
  if (customText.length() > 180) customText = customText.substring(0, 180);

  uint32_t intervalSec = server.arg("interval").toInt();
  if (intervalSec < 10) intervalSec = 10;
  if (intervalSec > 3600) intervalSec = 3600;
  customTextIntervalMs = intervalSec * 1000UL;

  weatherEnabled = server.hasArg("weather");

  prefs.putString("msg", customText);
  prefs.putUInt("interval", customTextIntervalMs);
  prefs.putBool("weather", weatherEnabled);

  if (weatherEnabled) fetchWeather();
  startScroll("SAVED");

  server.sendHeader("Location", "/", true);
  server.send(303, "text/plain", "");
}

void handleClear() {
  if (!checkWebLogin()) return;

  customText = "";
  prefs.putString("msg", customText);
  startScroll("TEXT CLEARED");

  server.sendHeader("Location", "/", true);
  server.send(303, "text/plain", "");
}

void handleStatus() {
  if (!checkWebLogin()) return;

  String json = "{";
  json += String("\"ip\":\"") + WiFi.localIP().toString() + "\",";
  json += String("\"message\":\"") + htmlEscape(customText) + "\",";
  json += String("\"weather\":\"") + htmlEscape(weatherText) + "\",";
  json += String("\"weather_enabled\":") + String(weatherEnabled ? "true" : "false");
  json += "}";
  server.send(200, "application/json", json);
}

void setupWebServer() {
  server.on("/", HTTP_GET, sendHomePage);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/clear", HTTP_POST, handleClear);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.begin();
}

// -------------------- Setup and loop --------------------

void connectWiFi() {
  Serial.print("[wifi] Connecting to ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    Serial.print(".");
    delay(250);
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[wifi] Connected. IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("[wifi] Connection failed.");
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("[boot] ESP32 MAX7219 clock starting...");

  mx.begin();
  mx.control(MD_MAX72XX::INTENSITY, DISPLAY_INTENSITY);
  mx.control(MD_MAX72XX::UPDATE, MD_MAX72XX::ON);
  clearDisplay();
  mx.update();

  prefs.begin("matrix-clock", false);
  customText = prefs.getString("msg", "");
  customTextIntervalMs = prefs.getUInt("interval", CUSTOM_TEXT_INTERVAL_MS_DEFAULT);
  weatherEnabled = prefs.getBool("weather", WEATHER_ENABLED_BY_DEFAULT);

  connectWiFi();

  if (WiFi.status() == WL_CONNECTED) {
    startTimeSync();
    timeIsSynced = waitForTimeSync(NTP_WAIT_TIMEOUT_MS);
    setupWebServer();
    Serial.print("[web] Open http://");
    Serial.print(WiFi.localIP());
    Serial.println(" in your browser.");
    fetchWeather();
    if (timeIsSynced) {
      drawClock();
      startScroll(String("IP ") + WiFi.localIP().toString());
    } else {
      startScroll("TIME SYNC FAILED");
    }
  } else {
    startScroll("WIFI NOT CONNECTED");
  }
}

void loop() {
  uint32_t now = millis();

  if (WiFi.status() == WL_CONNECTED) {
    server.handleClient();
  }

  if (now - lastSerialTimePrintMs >= SERIAL_TIME_PRINT_MS) {
    lastSerialTimePrintMs = now;
    printTimeToSerial();
  }

  if (WiFi.status() == WL_CONNECTED && !timeIsSynced && now - lastTimeSyncAttemptMs >= NTP_RETRY_INTERVAL_MS) {
    startTimeSync();
    timeIsSynced = waitForTimeSync(5000);
    if (timeIsSynced) {
      startScroll("TIME SYNCED");
    }
  }

  if (weatherEnabled && now - lastWeatherFetchMs >= WEATHER_FETCH_INTERVAL_MS) {
    lastWeatherFetchMs = now;
    fetchWeather();
  }

  if (displayMode == MODE_SCROLLING) {
    if (now - lastScrollStepMs >= SCROLL_STEP_MS) {
      lastScrollStepMs = now;
      drawScrollStep();
    }
    return;
  }

  if (customText.length() > 0 && now - lastCustomShownMs >= customTextIntervalMs) {
    lastCustomShownMs = now;
    startScroll(customText);
    return;
  }

  if (weatherEnabled && weatherText.length() > 0 && now - lastWeatherShownMs >= WEATHER_TEXT_INTERVAL_MS) {
    lastWeatherShownMs = now;
    startScroll(weatherText);
    return;
  }

  if (now - lastClockDrawMs >= CLOCK_REFRESH_MS) {
    lastClockDrawMs = now;
    drawClock();
  }
}
