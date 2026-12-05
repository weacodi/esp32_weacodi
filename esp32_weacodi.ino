// SPDX-License-Identifier: AGPL-3.0-only

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <XPT2046_Touchscreen.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include "WeatherMath.h"
#include "forecast_ca.h"
#include "fonts/temperatureFont.h"
#include "fonts/cityFont.h"
#include "fonts/comfortFont.h"
#include "fonts/footerFont.h"

#if __has_include("wifi.local.h")
#include "wifi.local.h"
#else
#define WIFI_SSID ""
#define WIFI_PASSWORD ""
#endif

int diagramVersion = 1;
bool selectionVisible = false;
bool backgroundSelectionVisible = false;
bool v2WhiteBackground = false;
bool diagramSelected = false;

constexpr int hoursPerDay = 24;
constexpr int maxDays = 3;
constexpr int forecastHours = hoursPerDay * maxDays;
constexpr int width = 320;
constexpr int top = 43;
constexpr int bottom = 204;
constexpr int roadStrokeHeight = 3;
constexpr char cityName[] = "Munich";
constexpr float latitude = 48.1374f;
constexpr float longitude = 11.5755f;
constexpr char timezone[] = "CET-1CEST,M3.5.0,M10.5.0/3";
constexpr char forecastUrl[] =
    "https://weacodi.com/api/v1/forecast?latitude=48.1374&longitude=11.5755"
    "&current=temperature_2m&hourly=temperature_2m,relative_humidity_2m,cloudcover,precipitation,rain,showers,"
    "snowfall,wind_speed_10m,shortwave_radiation"
    "&daily=sunrise,sunset&past_days=2&forecast_days=7&timezone=Europe%2FBerlin";

TFT_eSPI tft;
SPIClass touchSpi(VSPI);
XPT2046_Touchscreen touch(33);
struct ForecastSnapshot {
  float currentTemperature;
  WeatherHour hours[forecastHours];
};
ForecastSnapshot snapshot;
int forecastCount = 0;
int forecastOffset = 0;
int selectedDays = 2;
bool hasForecast = false;
const char* forecastError = nullptr;
const char* waitingFor = nullptr;
unsigned long waitingSince = 0;
constexpr unsigned long connectionGraceMs = 15000;
constexpr unsigned long connectedScreenMs = 3000;
constexpr char wifiConnecting[] = "Connecting to WiFi...";
constexpr char wifiConnectedLabel[] = "Connecting to WiFi - connected";
constexpr char serverUnavailable[] = "Weacodi® API unavailable";
bool startupConnected = false;
unsigned long startupConnectedAt = 0;

struct ForecastRequestError {
  const char* message;
  const char* detail;
};
struct ForecastUpdate {
  char currentHour[17];
  ForecastSnapshot data;
  int count;
};
ForecastUpdate pendingForecast;
QueueHandle_t forecastCompletion = nullptr;
bool forecastInFlight = false;
unsigned long nextRefresh = 0;
constexpr unsigned long rangeDisplayMs = 5000;
unsigned long rangeShownAt = 0;
bool rangeVisible = false;
time_t footerMinute = -1;
constexpr unsigned long clockHalfPeriodMs = 500;
unsigned long clockPhase = 0;
constexpr int footerY = 224;
constexpr int footerRight = width - 6;
int footerDetailLeft = 0;

int minuteOfDay(const char* stamp) {
  return ((stamp[11] - '0') * 10 + stamp[12] - '0') * 60
      + (stamp[14] - '0') * 10 + stamp[15] - '0';
}

bool parseForecast(Stream& stream, ForecastUpdate& update) {
  const char* currentHour = update.currentHour;
  JsonDocument doc;
  auto error = deserializeJson(doc, stream);
  if (error) {
    Serial.printf("JSON: %s\n", error.c_str());
    return false;
  }

  const auto hourly = doc["hourly"].as<JsonObjectConst>();
  const auto times = hourly["time"].as<JsonArrayConst>();
  const auto sunrise = doc["daily"]["sunrise"].as<JsonArrayConst>();
  const auto sunset = doc["daily"]["sunset"].as<JsonArrayConst>();
  size_t start = 0;
  while (start < times.size() && strcmp(times[start] | "", currentHour) < 0) ++start;
  if (start == times.size()) {
    Serial.printf("Missing hours from %s, index %u of %u\n", currentHour, start, times.size());
    return false;
  }

  const size_t count = min(times.size() - start, size_t(forecastHours));
  for (size_t i = start; i < start + count; ++i) {
    const char* stamp = times[i] | "";
    if (strlen(stamp) != 16 || !hourly["temperature_2m"][i].is<float>() ||
        !hourly["wind_speed_10m"][i].is<float>() || !hourly["cloudcover"][i].is<float>() ||
        !hourly["precipitation"][i].is<float>() || !hourly["relative_humidity_2m"][i].is<float>()) {
      Serial.printf("Invalid hourly data at %u\n", i);
      return false;
    }
    auto& hour = update.data.hours[i - start];
    hour = {};
    strcpy(hour.time, stamp);
    hour.temperature = hourly["temperature_2m"][i].as<float>();
    hour.wind = hourly["wind_speed_10m"][i].as<float>();
    hour.cloud = hourly["cloudcover"][i].as<float>();
    hour.humidity = hourly["relative_humidity_2m"][i].as<float>();
    hour.precipitation = hourly["precipitation"][i].as<float>();
    hour.rain = liquidPrecipitation(hourly["rain"][i] | 0.f, hourly["showers"][i] | 0.f,
                                    hour.precipitation);
    hour.snow = hourly["snowfall"][i] | 0.f;
    if (hour.rain == 0 && hour.snow <= 0) hour.rain = hour.precipitation;
    hour.radiation = hourly["shortwave_radiation"][i] | 0.f;

    for (size_t day = 0; day < sunrise.size(); ++day) {
      const char* rise = sunrise[day] | "";
      const char* set = sunset[day] | "";
      if (strlen(rise) != 16 || strlen(set) != 16 || strncmp(stamp, rise, 10) != 0) continue;
      const int first = minuteOfDay(rise), last = minuteOfDay(set), minute = minuteOfDay(stamp);
      hour.sunriseMinute = first;
      hour.sunsetMinute = last;
      hour.daylight = minute >= first && minute <= last;
      if (hour.daylight && last > first) {
        hour.sun = 1.f - fabsf(2.f * (minute - first) / (last - first) - 1.f);
      }
      break;
    }

    float water = 0;
    for (size_t j = i > hoursPerDay ? i - hoursPerDay : 0; j <= i; ++j) {
      const float total = hourly["precipitation"][j] | 0.f;
      const float liquid = liquidPrecipitation(hourly["rain"][j] | 0.f, hourly["showers"][j] | 0.f, total);
      // Total precipitation includes snow. Use it as a fallback only without snow.
      const bool snowing = (hourly["snowfall"][j] | 0.f) > 0.f;
      const float amount = (liquid > 0.f || snowing) ? liquid : total;
      water += max(0.f, amount);
      if (j < i) {
        water = max(0.f, water - dryingRate(hourly["temperature_2m"][j] | 8.f,
                                          hourly["wind_speed_10m"][j] | 0.f));
      } else {
        hour.wet = roadIsWet(amount, water);
      }
    }
  }
  update.data.currentTemperature = doc["current"]["temperature_2m"] | update.data.hours[0].temperature;
  update.count = count;
  return true;
}

ForecastRequestError fetchForecast(ForecastUpdate& update) {
  WiFiClientSecure tls;
  tls.setCACert(forecastCA);
  HTTPClient http;
  http.useHTTP10(true);  // Read the JSON stream directly without chunk framing.
  http.setConnectTimeout(12000);
  http.setTimeout(12000);
  if (!http.begin(tls, forecastUrl)) {
    return {serverUnavailable, "Could not connect to the forecast server."};
  }
  const int status = http.GET();
  Serial.printf("Forecast HTTP %d\n", status);
  const bool usable = status == HTTP_CODE_OK && parseForecast(http.getStream(), update);
  http.end();
  if (usable) return {nullptr, nullptr};
  if (status == HTTP_CODE_OK) return {"Forecast data missing", "Server returned no usable forecast."};
  if (status == HTTPC_ERROR_READ_TIMEOUT) return {serverUnavailable, "The forecast request timed out."};
  if (status >= 400 && status < 500) return {serverUnavailable, "Server rejected the forecast request."};
  return {serverUnavailable, "The server may be temporarily offline."};
}

// The worker owns pendingForecast until it posts the result. Only loop() draws.
void forecastWorker(void*) {
  const auto result = fetchForecast(pendingForecast);
  xQueueSend(forecastCompletion, &result, portMAX_DELAY);
  vTaskDelete(nullptr);
}

int shownHours() {
  return min(selectedDays * hoursPerDay, forecastCount - forecastOffset);
}

int column(int hour) {
  return hour * width / shownHours();
}

int graphY(float percent) {
  return bottom - lroundf(constrain(percent, 0.f, 100.f) * (bottom - top) / 100.f);
}

uint16_t rainFillColor(float depth) {
  return tft.color565(0, 123 + 98 * depth, 200 + 55 * depth);
}

// Six-color V2 palette, converted to the display's RGB565 format.
uint16_t v2Blue() { return tft.color565(7, 81, 147); }
uint16_t v2Green() { return tft.color565(31, 103, 65); }
uint16_t v2Red() { return tft.color565(173, 21, 23); }
uint16_t v2Yellow() { return tft.color565(211, 162, 4); }

void drawV2Column(int x, int w, const WeatherHour& hour) {
  const bool mono = diagramVersion == 3;
  const uint16_t background = v2WhiteBackground ? TFT_WHITE : TFT_BLACK;
  const uint16_t foreground = v2WhiteBackground ? TFT_BLACK : TFT_WHITE;
  const int cloudY = graphY(hour.cloud);
  const int rainY = min(graphY(hour.rain * 10), bottom - 1);
  const int snowY = min(graphY(hour.snow * 10), bottom - 1);
  tft.fillRect(x, top, w, bottom - top + 1, background);
  if (hour.cloud > 0) {
    for (int y = cloudY; y <= bottom; ++y) {
      const int phase = y % 4;
      if (phase != 0 && phase != 2) continue;
      for (int px = x + (phase - x % 4 + 4) % 4; px < x + w; px += 4) {
        tft.drawPixel(px, y, foreground);
      }
    }
  }
  if (hour.rain > 0) tft.fillRect(x, rainY, w, bottom - rainY + 1, mono ? TFT_BLACK : v2Blue());
  if (hour.snow > 0) {
    tft.fillRect(x, snowY, w, bottom - snowY + 1, TFT_WHITE);
    tft.drawFastHLine(x, snowY, w, TFT_BLACK);
  }
  constexpr int bandHeight = 6;
  if (hour.wet) {
    if (hasBlackIceRisk(hour)) {
      for (int px = x; px < x + w; ++px) {
        tft.drawFastVLine(px, bottom - bandHeight + 1, bandHeight,
                          px % 12 < 6 ? TFT_BLACK : TFT_WHITE);
      }
    } else {
      tft.fillRect(x, bottom - bandHeight + 1, w, bandHeight, mono ? TFT_BLACK : v2Blue());
    }
  }
}

void drawColumn(int i) {
  const auto& hour = snapshot.hours[forecastOffset + i];
  const int x = column(i);
  const int w = column(i + 1) - x;
  if (diagramVersion >= 2) {
    drawV2Column(x, w, hour);
    return;
  }
  const int sunY = graphY(hour.sun * 100);
  const int cloudY = graphY(hour.cloud);
  const int rainY = graphY(hour.rain * 10);
  const int rainStrokeTop = min(rainY, bottom - 1);
  const int snowTop = min(graphY(hour.snow * 10), bottom - 1);
  const int roadTop = bottom - roadStrokeHeight + 1;
  const uint16_t roadColor = hasBlackIceRisk(hour) ? TFT_WHITE : rainFillColor(1.f);

  // Keep the original ESP32 background palette beneath the weather overlays.
  for (int y = top; y <= bottom; ++y) {
    const float depth = float(y - top) / (bottom - top);
    uint16_t color;
    if (hour.daylight) {
      color = tft.color565(163 + 61 * depth, 209 + 46 * depth, 240 + 15 * depth);
      if (hour.sun > 0 && y >= sunY) {
        color = tft.color565(255, 164 + 65 * depth, 35 + 145 * depth);
      }
    } else {
      color = tft.color565(14 * depth, 20 * depth, 32 * depth);
    }
    if (hour.cloud > 0 && y >= cloudY) {
      const int grey = hour.daylight ? 170 + 80 * depth : 36 + 63 * depth;
      color = tft.color565(grey, grey, grey);
    }

    // Snow is opaque white over rain; road conditions stay above both.
    if (hour.rain > 0) {
      if (y >= rainY) color = rainFillColor(depth);
      if (y >= rainStrokeTop && y <= rainStrokeTop + 1) color = TFT_CYAN;
    }
    if (hour.snow > 0 && y >= snowTop) color = TFT_WHITE;
    if (hour.wet && y >= roadTop) {
      color = roadColor;
    }
    tft.drawFastHLine(x, y, w, color);
  }
}

float solarElevation(time_t instant) {
  tm utc = {};
  gmtime_r(&instant, &utc);
  const float pi = 3.14159265358979323846f;
  const float hour = utc.tm_hour + utc.tm_min / 60.f + utc.tm_sec / 3600.f;
  const float gamma = 2.f * pi / 365.f * (utc.tm_yday + (hour - 12.f) / 24.f);
  const float declination = 0.006918f - 0.399912f * cosf(gamma) + 0.070257f * sinf(gamma)
      - 0.006758f * cosf(2 * gamma) + 0.000907f * sinf(2 * gamma)
      - 0.002697f * cosf(3 * gamma) + 0.00148f * sinf(3 * gamma);
  const float equation = 229.18f * (0.000075f + 0.001868f * cosf(gamma)
      - 0.032077f * sinf(gamma) - 0.014615f * cosf(2 * gamma)
      - 0.040849f * sinf(2 * gamma));
  const float angle = (hour * 60.f + equation + 4.f * longitude - 720.f) * pi / 720.f;
  const float lat = latitude * pi / 180.f;
  const float sine = sinf(lat) * sinf(declination) + cosf(lat) * cosf(declination) * cosf(angle);
  return asinf(constrain(sine, -1.f, 1.f)) * 180.f / pi;
}

void drawSunEventMarkers(int visibleHours) {
  const WeatherHour* hours = snapshot.hours + forecastOffset;
  for (int i = 0; i < visibleHours; ++i) {
    const int hourStart = minuteOfDay(hours[i].time);
    const int events[] = {hours[i].sunriseMinute, hours[i].sunsetMinute};
    for (int event : events) {
      if (event < hourStart || event >= hourStart + 60) continue;
      const int x = column(i) + (event - hourStart) * (column(i + 1) - column(i)) / 60;
      tft.drawFastVLine(x, top, bottom - top + 1, v2WhiteBackground ? TFT_BLACK : TFT_WHITE);
    }
  }
}

void drawSunParabolas(int visibleHours) {
  const uint16_t sunColor = v2WhiteBackground ? TFT_BLACK : TFT_WHITE;
  constexpr int samplesPerHour = 12;
  const WeatherHour* hours = snapshot.hours + forecastOffset;

  for (int hourIndex = 0; hourIndex < visibleHours; ++hourIndex) {
    const WeatherHour& hour = hours[hourIndex];
    const int rise = hour.sunriseMinute;
    const int set = hour.sunsetMinute;
    if (rise < 0 || set <= rise) continue;
    const int hourStart = minuteOfDay(hour.time);
    const int visibleStart = max(hourStart, rise);
    const int visibleEnd = min(hourStart + 60, set);
    if (visibleStart >= visibleEnd) continue;

    tm local = {};
    if (sscanf(hour.time, "%d-%d-%dT%d:%d", &local.tm_year, &local.tm_mon,
               &local.tm_mday, &local.tm_hour, &local.tm_min) != 5) continue;
    local.tm_year -= 1900;
    local.tm_mon -= 1;
    local.tm_isdst = -1;
    const time_t hourEpoch = mktime(&local);
    float scaleHeight = 0.f;
    for (int solarMinute = rise; solarMinute <= set; solarMinute += 5) {
      scaleHeight = max(scaleHeight, solarElevation(hourEpoch + (solarMinute - hourStart) * 60) + 0.833f);
    }
    if (scaleHeight <= 0.f) continue;
    const int left = column(hourIndex);
    const int span = column(hourIndex + 1) - left;
    int previousX = -1;
    int previousY = 0;
    for (int sample = 0; sample <= samplesPerHour; ++sample) {
      const int minute = visibleStart + (visibleEnd - visibleStart) * sample / samplesPerHour;
      const int x = min(width - 1, left + (minute - hourStart) * span / 60);
      // The API sunrise/sunset includes refraction and solar-disc size.
      // Align those boundaries with the axis on the normalized daily scale.
      const float elevation = (minute == rise || minute == set)
          ? 0.f
          : solarElevation(hourEpoch + (minute - hourStart) * 60) + 0.833f;
      const int y = graphY(constrain(elevation * (100.f / scaleHeight), 0.f, 100.f));
      if (previousX >= 0) {
        tft.drawLine(previousX, previousY, x, y, sunColor);
  if (diagramVersion >= 2) {
        tft.drawLine(previousX, min(previousY + 1, bottom), x, min(y + 1, bottom), sunColor);
  }
      } else {
        tft.drawPixel(x, y, sunColor);
  if (diagramVersion >= 2) {
        tft.drawPixel(x, min(y + 1, bottom), sunColor);
  }
      }
      previousX = x;
      previousY = y;
    }
  }
}

void drawStep(int i, int y, int previous, uint16_t color, int riserWidth = 1) {
  const int x = column(i);
  const int w = column(i + 1) - x;
  if (i) tft.fillRect(x, min(y, previous), riserWidth, abs(y - previous) + 1, color);
  tft.fillRect(x, min(y, bottom - 1), w, 2, color);
}

// Font 2 contains ASCII only. Draw a small registered mark.
constexpr int registeredSize = 9;
constexpr int registeredWidth = registeredSize + 1;
constexpr uint16_t registeredGlyph[registeredSize] = {
  0b001111100,
  0b010000010,
  0b100111001,
  0b100101001,
  0b100110001,
  0b100101001,
  0b100101001,
  0b010000010,
  0b001111100,
};

template <typename Surface>
void drawRegisteredMark(Surface& surface, int x, int y, uint16_t color) {
  for (int row = 0; row < registeredSize; ++row) {
    for (int col = 0; col < registeredSize; ++col) {
      if (registeredGlyph[row] & (1 << (registeredSize - 1 - col))) {
        surface.drawPixel(x + col, y + row, color);
      }
    }
  }
}

void drawStatusText(const char* text, int x, int y, bool rightAligned = false) {
  const char* mark = strstr(text, "®");
  tft.setTextDatum(rightAligned ? TR_DATUM : TL_DATUM);
  if (!mark) {
    tft.drawString(text, x, y, 2);
    return;
  }
  const String prefix = String(text).substring(0, mark - text);
  const char* suffix = mark + sizeof("®") - 1;
  const int prefixWidth = tft.textWidth(prefix, 2);
  if (rightAligned) x -= prefixWidth + registeredWidth + tft.textWidth(suffix, 2);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(prefix, x, y, 2);
  drawRegisteredMark(tft, x + prefixWidth, y + 2, TFT_ORANGE);
  tft.drawString(suffix, x + prefixWidth + registeredWidth, y, 2);
}

void pushSmoothedMask(TFT_eSprite& mask, int left, int topEdge, uint16_t color, bool bold) {
  const int maskWidth = mask.width();
  const int maskHeight = mask.height();
  auto ink = [&](int x, int y) {
    return x >= 0 && x < maskWidth && y >= 0 && y < maskHeight && mask.readPixelValue(x, y) == 1;
  };
  auto covered = [&](int x, int y) { return ink(x, y) || (bold && ink(x - 1, y)); };
  uint16_t row[width];
  for (int y = 0; y < maskHeight; ++y) {
    for (int x = 0; x < maskWidth; ++x) {
      const int neighbors = covered(x - 1, y) + covered(x + 1, y)
                          + covered(x, y - 1) + covered(x, y + 1);
      const uint8_t alpha = neighbors > 1 ? 100 : neighbors * 35;
      const uint16_t pixel = covered(x, y) ? color : tft.alphaBlend(alpha, color, TFT_BLACK);
      row[x] = __builtin_bswap16(pixel);
    }
    tft.pushRect(left, topEdge + y, maskWidth, 1, row);
  }
}

int drawCurrentTemperature(float temperature) {
  constexpr int left = 6;
  constexpr int unitFont = 2;
  char number[12];
  snprintf(number, sizeof(number), "%ld", lroundf(temperature));

  // The digits are rasterized from outlines at their final size, with per-pixel coverage.
  tft.loadFont(temperatureFont);
  tft.setTextDatum(L_BASELINE);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  const int degreeX = left + tft.drawString(number, left, 35);
  tft.unloadFont();
  tft.setTextDatum(TL_DATUM);

  const int unitWidth = 8 + tft.textWidth("C", unitFont);
  TFT_eSprite mask(&tft);
  mask.setColorDepth(1);
  if (mask.createSprite(unitWidth + 2, tft.fontHeight(unitFont) + 2)) {
    mask.setTextColor(TFT_WHITE, TFT_BLACK);
    mask.drawCircle(4, 10, 2, TFT_WHITE);
    mask.drawString("C", 9, 5, unitFont);
    pushSmoothedMask(mask, degreeX - 1, 0, TFT_WHITE, false);
  } else {
    tft.drawCircle(degreeX + 3, 10, 2, TFT_WHITE);
    tft.drawString("C", degreeX + 8, 5, unitFont);
  }
  return degreeX + unitWidth;
}

void drawCityName(int left) {
  tft.loadFont(cityFont);
  tft.setTextDatum(L_BASELINE);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(cityName, left, 22);
  tft.unloadFont();
  tft.setTextDatum(TL_DATUM);
}

void drawChartBrand(int topEdge) {
  constexpr char label[] = "Weacodi";
  constexpr int font = 2;
  const int nameWidth = tft.textWidth(label, font);
  const int labelWidth = nameWidth + registeredWidth + 4;
  const int labelHeight = tft.fontHeight(font) + 2;
  const int left = width - labelWidth - 4;
  TFT_eSprite mask(&tft);
  mask.setColorDepth(1);
  if (!mask.createSprite(labelWidth, labelHeight)) return;
  mask.setTextColor(TFT_WHITE, TFT_BLACK);
  mask.drawString(label, 1, 1, font);
  pushSmoothedMask(mask, left, topEdge, TFT_WHITE, true);

  const int markLeft = left + 1 + nameWidth;
  drawRegisteredMark(tft, markLeft, topEdge + 3, TFT_WHITE);
  drawRegisteredMark(tft, markLeft + 1, topEdge + 3, TFT_WHITE);
}

void drawHeaderRight() {
  constexpr int inset = 6;
  const int y = forecastError ? 0 : 11;
  const int clearHeight = forecastError ? 30 : 29;
  tft.fillRect(width - 122, 0, 122, clearHeight, TFT_BLACK);
  tft.setTextDatum(TR_DATUM);
  if (rangeVisible) {
    char range[22];
    snprintf(range, sizeof(range), "Next %d hours", shownHours());
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString(range, width - inset, y, 2);
  } else {
    drawChartBrand(y);
  }
  if (forecastError) {
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    if (!rangeVisible) tft.drawString("Cached", width - 83, y, 2);
    drawStatusText(forecastError, width - inset, 14, true);
  }
  tft.setTextDatum(TL_DATUM);
}

void showSelectedRange() {
  rangeVisible = true;
  rangeShownAt = millis();
}

const char* formatSunCountdown(int minute, int sunrise, int sunset, char (&text)[32]) {
  if (sunrise < 0 || sunset <= sunrise) return "Sun unavailable";
  if (minute >= sunset) return "Night time";
  const bool beforeSunrise = minute < sunrise;
  const int remaining = (beforeSunrise ? sunrise : sunset) - minute;
  snprintf(text, sizeof(text), "%s in %02dh %02dm", beforeSunrise ? "Sunrise" : "Sunset",
           remaining / 60, remaining % 60);
  return text;
}

int drawFooterClock(time_t now) {
  constexpr int font = 2;
  constexpr int clockX = 0;
  constexpr int padding = 1;
  tm local = {};
  localtime_r(&now, &local);
  char clockTime[6];
  strftime(clockTime, sizeof(clockTime), "%H:%M", &local);
  clockPhase = millis() / clockHalfPeriodMs;
  const bool colonVisible = clockPhase % 2 == 0;
  clockTime[2] = '\0';
  const char* minutes = clockTime + 3;
  const int separatorX = padding + tft.textWidth(clockTime, font);
  const int colonX = separatorX + 1;
  const int separatorWidth = tft.textWidth(":", font) + 2;
  const int minutesX = separatorX + separatorWidth;
  const int clockWidth = minutesX + tft.textWidth(minutes, font) + padding;
  const int clockHeight = tft.fontHeight(font);
  TFT_eSprite mask(&tft);
  mask.setColorDepth(1);
  if (mask.createSprite(clockWidth, clockHeight)) {
    mask.setTextColor(TFT_WHITE, TFT_BLACK);
    mask.drawString(clockTime, padding, 0, font);
    mask.drawString(minutes, minutesX, 0, font);
    pushSmoothedMask(mask, clockX, footerY, TFT_WHITE, true);
  } else {
    tft.fillRect(clockX, footerY, clockWidth, clockHeight, TFT_BLACK);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(clockTime, clockX + padding, footerY, font);
    tft.drawString(minutes, clockX + minutesX, footerY, font);
  }
  tft.fillRect(clockX + separatorX, footerY, separatorWidth, clockHeight, TFT_BLACK);
  if (colonVisible) {
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(":", clockX + colonX, footerY, font);
  }
  return clockX + clockWidth;
}

int drawFooterText(const char* text, int x, uint16_t color, uint8_t datum) {
  constexpr int baseline = 237;
  tft.loadFont(footerFont);
  tft.setTextDatum(datum);
  tft.setTextColor(color, TFT_BLACK);
  const int textWidth = tft.drawString(text, x, baseline);
  tft.unloadFont();
  tft.setTextDatum(TL_DATUM);
  return textWidth;
}

void drawSunCountdown(time_t now) {
  footerMinute = now / 60;
  tm local = {};
  localtime_r(&now, &local);
  char date[11];
  strftime(date, sizeof(date), "%Y-%m-%d", &local);

  int sunrise = -1, sunset = -1;
  for (int i = forecastOffset; i < forecastCount; ++i) {
    const auto& hour = snapshot.hours[i];
    if (strncmp(date, hour.time, 10) == 0 && hour.sunriseMinute >= 0) {
      sunrise = hour.sunriseMinute;
      sunset = hour.sunsetMinute;
      break;
    }
  }

  char text[32];
  const char* label = formatSunCountdown(local.tm_hour * 60 + local.tm_min, sunrise, sunset, text);
  tft.fillRect(footerDetailLeft, footerY, width - footerDetailLeft,
               tft.height() - footerY, TFT_BLACK);
  drawFooterText(label, footerRight, TFT_LIGHTGREY, R_BASELINE);
}

void updateRangeLabel() {
  if (rangeVisible) {
    if (millis() - rangeShownAt < rangeDisplayMs) return;
    rangeVisible = false;
    if (hasForecast) drawHeaderRight();
  }
  if (hasForecast) {
    const time_t now = time(nullptr);
    if (now / 60 != footerMinute) drawSunCountdown(now);
  }
}

void drawV2Curves(const WeatherHour* forecast, int count, float center) {
  for (int layer = 0; layer < 2; ++layer) {
    const int stroke = layer == 0 ? 4 : 2;
    const uint16_t color = diagramVersion == 3 ? (v2WhiteBackground ? TFT_BLACK : TFT_WHITE) : (layer == 0 ? v2Yellow() : v2Green());
    int previousY = -1;
    for (int i = 0; i < count; ++i) {
      const auto& hour = forecast[i];
      const float value = layer == 0
          ? (isfinite(hour.temperature) ? comfortLevel(hour, hour.precipitation * 10) : NAN)
          : hour.wind * 2.5f;
      if (!isfinite(value)) {
        previousY = -1;
        continue;
      }
      const int x = column(i);
      const int y = constrain(graphY(value) - stroke / 2, top, bottom - stroke + 1);
      tft.fillRect(x, y, column(i + 1) - x, stroke, color);
      if (previousY >= 0) {
        const int left = max(0, x - stroke / 2);
        tft.fillRect(left, min(y, previousY), min(stroke, width - left),
                     abs(y - previousY) + stroke, color);
      }
      previousY = y;
    }
  }

  const uint16_t temperatureColor = diagramVersion == 3 ? (v2WhiteBackground ? TFT_BLACK : TFT_WHITE) : v2Red();
  // The dashboard draws a quadratic through each sample toward the next midpoint.
  float startX = 0, startY = 0, controlX = 0, controlY = 0;
  int points = 0;
  const auto flush = [&]() {
    if (points > 1) tft.drawLine(lroundf(startX), lroundf(startY), lroundf(controlX), lroundf(controlY), temperatureColor);
    points = 0;
  };
  for (int i = 0; i < count; ++i) {
    const float temperature = forecast[i].temperature;
    if (!isfinite(temperature)) {
      flush();
      continue;
    }
    const float x = (column(i) + column(i + 1)) * 0.5f;
    const float y = graphY(50 + 2 * (temperature - center));
    if (points == 0) {
      startX = x;
      startY = y;
      tft.drawPixel(lroundf(x), lroundf(y), temperatureColor);
    } else if (points > 1) {
      const float endX = (controlX + x) * 0.5f;
      const float endY = (controlY + y) * 0.5f;
      int previousX = lroundf(startX), previousY = lroundf(startY);
      for (int j = 1; j <= 4; ++j) {
        const float u = j / 4.f, v = 1.f - u;
        const int px = lroundf(v * v * startX + 2 * v * u * controlX + u * u * endX);
        const int py = lroundf(v * v * startY + 2 * v * u * controlY + u * u * endY);
        tft.drawLine(previousX, previousY, px, py, temperatureColor);
        previousX = px;
        previousY = py;
      }
      startX = endX;
      startY = endY;
    }
    controlX = x;
    controlY = y;
    ++points;
  }
  flush();
}

void drawForecast() {
  const int visibleHours = shownHours();
  if (visibleHours <= 0) return;
  const WeatherHour* forecast = snapshot.hours + forecastOffset;
  const float currentTemperature = forecastOffset ? forecast[0].temperature : snapshot.currentTemperature;
  const uint16_t pink = diagramVersion == 3 ? TFT_WHITE : tft.color565(255, 160, 158);
  const uint16_t blue = diagramVersion == 3 ? TFT_WHITE : tft.color565(171, 216, 230);
  float low = forecast[0].temperature, high = low;
  for (int i = 0; i < visibleHours; ++i) {
    const auto& hour = forecast[i];
    low = min(low, hour.temperature);
    high = max(high, hour.temperature);
  }
  const float center = (low + high) / 2;
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  const int cityX = drawCurrentTemperature(currentTemperature) + 9;
  drawCityName(cityX);
  drawHeaderRight();

  const auto& currentHour = forecast[0];
  const char* conditions = comfortDescription(comfortLevel(currentHour, currentHour.precipitation));
  tft.loadFont(comfortFont);
  tft.setTextDatum(L_BASELINE);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(conditions, cityX, 37);
  tft.unloadFont();
  tft.setTextDatum(TL_DATUM);

  tft.startWrite();
  for (int i = 0; i < visibleHours; ++i) drawColumn(i);
  for (int i = 0; i < visibleHours; ++i) {
    const char* hourLabel = forecast[i].time + 11;
    if ((i || diagramVersion >= 2) && (!strncmp(hourLabel, "00", 2) ||
              (diagramVersion >= 2 && !strncmp(hourLabel, "12", 2)))) {
      tft.drawFastVLine(column(i), top, bottom - top + 1,
                        diagramVersion == 1 ? TFT_DARKGREY : (v2WhiteBackground ? TFT_BLACK : TFT_WHITE));
    }
  }
  if (diagramVersion >= 2) {
  drawSunEventMarkers(visibleHours);
  drawSunParabolas(visibleHours);
  }
  if (diagramVersion >= 2) {
    drawV2Curves(forecast, visibleHours, center);
    tft.drawRect(0, top, width, bottom - top + 1, v2WhiteBackground ? TFT_BLACK : TFT_WHITE);
  } else {
    // All strokes stay in their own hour column. Comfort, wind and temperature
    // are painted over the background layers in the order used by CyclingWeather.
    int previousComfort = 0, previousWind = 0, previousTemp = 0;
    for (int i = 0; i < visibleHours; ++i) {
      const auto& hour = forecast[i];
      const int comfort = graphY(comfortLevel(hour, hour.precipitation * 10));
      const int wind = graphY(hour.wind * 2.5f);
      const int temp = graphY(50 + 2 * (hour.temperature - center));
      drawStep(i, comfort, previousComfort, TFT_YELLOW, 2);
      drawStep(i, wind, previousWind, blue);
      drawStep(i, temp, previousTemp, pink);
      previousComfort = comfort;
      previousWind = wind;
      previousTemp = temp;
    }
  }
  tft.endWrite();
  if (diagramVersion == 1) {
    const int lastTempY = graphY(50 + 2 * (forecast[visibleHours - 1].temperature - center));
  Serial.printf("TFT temperature trace readback: %04x (expected %04x)\n",
                tft.readPixel(width - 1, lastTempY), pink);
  }

  if (diagramVersion >= 2 && v2WhiteBackground) {
  tft.fillRect(0, bottom + 1, width, footerY - bottom - 5, TFT_WHITE);
  tft.setTextColor(TFT_BLACK, TFT_WHITE);
  } else {
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  }
  constexpr int axisFont = 1;
  int nextLabelX = 0;
  for (int i = 0; i < visibleHours; ++i) {
    const int x = column(i) + 2;
    if (x < nextLabelX) continue;
    const char* stamp = forecast[i].time;
    char label[8];
    if (i == 0 || !strncmp(stamp + 11, "00", 2)) {
      snprintf(label, sizeof(label), "%.2s.%.2s", stamp + 8, stamp + 5);
    } else if (!strncmp(stamp + 11, "12", 2)) {
      strcpy(label, "12:00");
    } else {
      continue;
    }
    if (x + tft.textWidth(label, axisFont) > width - 2) break;
    nextLabelX = x + tft.drawString(label, x, bottom + 3, axisFont) + 4;
  }
  char temperature[32];
  snprintf(temperature, sizeof(temperature), "Temp %+.0f..%+.0f C", low, high);
  const time_t now = time(nullptr);
  const int temperatureX = drawFooterClock(now) + 5;
  footerDetailLeft = temperatureX + drawFooterText(temperature, temperatureX, pink, L_BASELINE) + 4;

  if (rangeVisible) {
    footerMinute = -1;
    const char* terms[] = {"Wind", "Comfort", "Rain", "Snow"};
    const uint16_t colors[] = {diagramVersion == 2 ? v2Green() : blue,
                               diagramVersion == 2 ? v2Yellow() : TFT_YELLOW,
                               diagramVersion == 2 ? v2Blue() : TFT_CYAN, TFT_WHITE};
    const int available = footerRight - footerDetailLeft;
    constexpr int font = 1;
    constexpr int y = footerY + 4;
    const int labelsWidth = tft.textWidth("WindComfortRainSnow", font);
    const int gap = constrain((available - labelsWidth) / 3, 3, 7);
    int x = footerRight - labelsWidth - 3 * gap;
    for (int i = 0; i < 4; ++i) {
      tft.setTextColor(colors[i], TFT_BLACK);
      x += tft.drawString(terms[i], x, y, font) + gap;
    }
  } else {
    drawSunCountdown(now);
  }
  Serial.printf("Rendered %d hours: %s to %s\n",
                visibleHours, forecast[0].time, forecast[visibleHours - 1].time);
}

void drawSelection() {
  selectionVisible = true;
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Choose diagram", 16, 10, 2);
  const char* labels[] = {"Weacodi V1 original", "Weacodi V2 color", "Weacodi V2 monochrome"};
  tft.setTextDatum(MC_DATUM);
  for (int i = 0; i < 3; ++i) {
    const int y = 38 + i * 65;
    tft.drawRoundRect(12, y, 296, 52, 5, TFT_WHITE);
    tft.drawString(labels[i], 160, y + 26, 2);
  }
  tft.setTextDatum(TL_DATUM);
  Serial.println("Choose diagram: V1, V2 color, V2 monochrome");
}

void drawBackgroundSelection() {
  backgroundSelectionVisible = true;
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Choose background", 16, 10, 2);
  const char* labels[] = {"Black background", "White background"};
  tft.setTextDatum(MC_DATUM);
  for (int i = 0; i < 2; ++i) {
    const int y = 55 + i * 75;
    tft.drawRoundRect(12, y, 296, 55, 5, TFT_WHITE);
    tft.drawString(labels[i], 160, y + 27, 2);
  }
  tft.setTextDatum(TL_DATUM);
  Serial.println("Choose background: black or white");
}

void handleTouch() {
  static bool lastTouch = false;
  static bool pressed = false;
  static unsigned long changedAt = 0;
  const bool touching = touch.touched();
  const unsigned long now = millis();
  if (touching != lastTouch) {
    lastTouch = touching;
    changedAt = now;
  }
  if (touching == pressed || now - changedAt < 40) return;
  pressed = touching;
  if (pressed && selectionVisible) {
    const TS_Point point = touch.getPoint();
    // XPT2046 rotation 1 uses the long axis for screen X.
    const int y = map(point.y, 200, 3900, 0, 240);
    for (int i = 0; i < 3; ++i) {
      if (y >= 38 + i * 65 && y < 90 + i * 65) {
        diagramVersion = i + 1;
        selectionVisible = false;
        Serial.printf("Selected diagram V%d\n", diagramVersion);
        if (diagramVersion >= 2) {
          drawBackgroundSelection();
        } else {
          diagramSelected = true;
          showSelectedRange();
          drawForecast();
        }
        break;
      }
    }
    return;
  }
  if (pressed && backgroundSelectionVisible) {
    const TS_Point point = touch.getPoint();
    const int y = map(point.y, 200, 3900, 0, 240);
    for (int i = 0; i < 2; ++i) {
      if (y >= 55 + i * 75 && y < 110 + i * 75) {
        v2WhiteBackground = i == 1;
        backgroundSelectionVisible = false;
        diagramSelected = true;
        Serial.printf("Selected %s background\n", v2WhiteBackground ? "white" : "black");
        showSelectedRange();
        drawForecast();
        break;
      }
    }
    return;
  }
  if (pressed && diagramSelected) {
    selectedDays = selectedDays % maxDays + 1;
    if (hasForecast) {
      showSelectedRange();
      drawForecast();
    }
  }
}

void drawStartupCredits() {
  tft.drawFastHLine(6, 79, width - 12, TFT_DARKGREY);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("https://weacodi.com", 6, 91, 2);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString("Weather Comfort Diagram", 6, 119, 2);
  tft.drawString("Oleksii Zubovskyi & Olena Zubovska", 6, 138, 2);
  tft.drawString("Diagram license: CC BY-SA 4.0", 6, 157, 2);
  tft.drawString("DOI: 10.5281/zenodo.18916318", 6, 176, 2);
  tft.drawString("zubovsky@gmail.com", 6, 204, 2);
}

void showStatus(const char* status, bool error, const char* detail = nullptr,
                const char* explanation = nullptr) {
  Serial.println(status);
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  if (error) drawCityName(6);
  else tft.drawString("Weacodi", 6, 5, 4);
  if (error) tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  drawStatusText(status, 6, 48);
  if (!error) drawStartupCredits();
  if (detail) {
    Serial.println(detail);
    drawStatusText(detail, 6, 67);
  }
  if (explanation) {
    Serial.println(explanation);
    drawStatusText(explanation, 6, 86);
  }
}

void setup() {
  Serial.begin(115200);
  tft.init();
  tft.setRotation(1);
  touchSpi.begin(25, 39, 32, 33);
  touch.begin(touchSpi);
  touch.setRotation(1);
  if (!WIFI_SSID[0]) {
    showStatus("Wi-Fi not configured", true, "Set the network in wifi.local.h");
    return;
  }
  showStatus(wifiConnecting, false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  configTzTime(timezone, "pool.ntp.org", "time.cloudflare.com");
}

void useCachedForecast(const char* currentHour, const char* error, const char* detail = nullptr) {
  int offset = forecastOffset;
  while (currentHour && offset < forecastCount && strcmp(snapshot.hours[offset].time, currentHour) < 0) {
    ++offset;
  }
  if (offset == forecastCount) {
    hasForecast = false;
    forecastOffset = offset;
    if (forecastCount) showStatus("Cached forecast expired", true, error, detail);
    else showStatus(error, true, detail);
  } else if (forecastError != error || offset != forecastOffset) {
    forecastOffset = offset;
    forecastError = error;
    drawForecast();
  }
}

// Send the pixels read from the TFT controller as big-endian RGB565.
void dumpScreen() {
  uint16_t row[width];
  Serial.println("RGB565 320 240");
  for (int y = 0; y < tft.height(); ++y) {
    tft.readRect(0, y, width, 1, row);
    Serial.write(reinterpret_cast<const uint8_t*>(row), sizeof(row));
  }
}

void applyForecastResult() {
  if (rangeVisible || (forecastCount == 0 && millis() - startupConnectedAt < connectedScreenMs)) return;
  ForecastRequestError error;
  if (xQueueReceive(forecastCompletion, &error, 0) != pdTRUE) return;
  forecastInFlight = false;
  if (!error.message) {
    const bool firstForecast = forecastCount == 0;
    snapshot = pendingForecast.data;
    forecastCount = pendingForecast.count;
    forecastOffset = 0;
    hasForecast = true;
    forecastError = nullptr;
    if (firstForecast && !diagramSelected) drawSelection();
    else if (diagramSelected) drawForecast();
    nextRefresh = millis() + 15 * 60 * 1000;
  } else {
    tm local = {};
    char currentHour[17];
    const bool timeKnown = getLocalTime(&local, 0);
    if (timeKnown) strftime(currentHour, sizeof(currentHour), "%Y-%m-%dT%H:00", &local);
    useCachedForecast(timeKnown ? currentHour : nullptr, error.message, error.detail);
    nextRefresh = millis() + 30000;
  }
}

void loop() {
  handleTouch();
  if (diagramSelected) updateRangeLabel();
  if (diagramSelected && hasForecast && millis() / clockHalfPeriodMs != clockPhase) {
    drawFooterClock(time(nullptr));
  }
  if (Serial.available() && Serial.read() == 's') dumpScreen();
  if (forecastInFlight) {
    applyForecastResult();
    delay(10);
    return;
  }
  if (rangeVisible || !WIFI_SSID[0] || static_cast<int32_t>(millis() - nextRefresh) < 0) {
    delay(10);
    return;
  }
  tm local = {};
  const bool timeKnown = getLocalTime(&local, 0);
  char currentHour[17];
  if (timeKnown) strftime(currentHour, sizeof(currentHour), "%Y-%m-%dT%H:00", &local);
  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  const bool firstForecast = forecastCount == 0;
  if (firstForecast && wifiConnected != startupConnected) {
    startupConnected = wifiConnected;
    startupConnectedAt = millis();
    showStatus(wifiConnected ? wifiConnectedLabel : wifiConnecting, false);
  }
  if (!wifiConnected || !timeKnown) {
    const char* error = wifiConnected ? "Clock sync failed" : "Wi-Fi unavailable";
    if (waitingFor != error) {
      waitingFor = error;
      waitingSince = millis();
    }
    const bool waitExpired = millis() - waitingSince >= connectionGraceMs;
    if (hasForecast || waitExpired) {
      useCachedForecast(timeKnown ? currentHour : nullptr, error);
    }
    nextRefresh = millis() + (firstForecast && !waitExpired ? 250 : 5000);
    return;
  }
  waitingFor = nullptr;
  if (!forecastCompletion) {
    forecastCompletion = xQueueCreate(1, sizeof(ForecastRequestError));
  }
  memcpy(pendingForecast.currentHour, currentHour, sizeof(currentHour));
  if (forecastCompletion &&
      xTaskCreate(forecastWorker, "forecast", 8192, nullptr, 1, nullptr) == pdPASS) {
    forecastInFlight = true;
  } else {
    useCachedForecast(currentHour, serverUnavailable, "Could not start the forecast request.");
    nextRefresh = millis() + 30000;
  }
}
