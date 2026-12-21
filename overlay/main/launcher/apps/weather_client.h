#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#if CONFIG_LAUNCHER_ENABLE

// Weather for the board's location, fetched from two free services that need no API key:
// Open-Meteo (forecast, hourly outlook, air quality; the station model is picked from the
// coordinates) and BigDataCloud (turns the coordinates into a place name in Chinese).
// Everything here is called from the launcher task; the network calls block (a few
// seconds), so the app shows a loading state first and calls WeatherFetch() from OnTick().
struct WeatherNow {
    int64_t observed_at = 0;    // UTC seconds of the reading
    float temperature = 0.0f;  // degrees Celsius
    float apparent = 0.0f;     // perceived temperature
    int humidity = 0;          // %
    int weather_code = 0;      // WMO code
    int cloud_cover = 0;       // %
    float pressure = 0.0f;     // hPa at sea level
    float wind_speed = 0.0f;   // km/h
    int wind_direction = 0;    // degrees, meteorological
    float visibility = 0.0f;   // km
    int is_day = 1;
};

struct WeatherDay {
    int64_t time = 0;  // midnight of the day, UTC
    int64_t sunrise = 0;
    int64_t sunset = 0;
    float high = 0.0f;
    float low = 0.0f;
    int weather_code = 0;
    int precipitation_probability = 0;  // % maximum for the day
    float uv_index = 0.0f;
};

struct WeatherHour {
    int64_t time = 0;  // UTC
    float temperature = 0.0f;
    int precipitation_probability = 0;  // %
};

struct WeatherData {
    bool valid = false;
    std::string place;       // "广州市"
    std::string region;      // "广东省"
    float latitude = 0.0f;
    float longitude = 0.0f;
    int utc_offset = 0;      // seconds, for formatting local times
    int64_t fetched_at = 0;  // UTC seconds when the data arrived
    int rssi = 0;            // Wi-Fi signal at fetch time, dBm
    WeatherNow now;
    WeatherDay days[5];
    int day_count = 0;
    WeatherHour hours[24];
    int hour_count = 0;
    int aqi = -1;  // US AQI, -1 when the air quality request failed
};

enum class WeatherError : uint8_t {
    kNone,
    kWifiNotConfigured,  // no network saved yet
    kWifiConnectFailed,
    kNetwork,  // DNS, timeout, TLS or HTTP status
    kParse,
};

// Result of one attempt to refresh the weather. On success `error` is kNone and `data` is
// filled; on failure `data` is left untouched.
struct WeatherResult {
    WeatherError error = WeatherError::kNone;
    int http_status = 0;
    std::string detail;  // short human-readable reason for the log and the screen
};

// Calls `stage` with a short Chinese status text before each slow step, so the screen can
// say what is going on ("正在连接 Wi-Fi: xxx", "正在获取天气").
using WeatherStageCallback = std::function<void(const std::string& stage)>;

// Connects to a saved network and downloads the weather. Takes up to ~30 s on a bad
// network. On success the board's clock is set from the forecast time if SNTP failed.
WeatherResult WeatherFetch(WeatherData& data, const WeatherStageCallback& stage = nullptr);

// Local wall-clock breakdown of an instant inside the location's time zone.
struct LocalTime {
    int year = 0;
    int month = 0;  // 1..12
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int weekday = 0;  // 0 = Sunday
};
LocalTime WeatherToLocal(int64_t utc_seconds, int utc_offset);

// WMO weather code (Open-Meteo) -> Chinese description and FontAwesome icon literal (the
// glyphs are in the launcher fonts, see LAUNCHER_ICON_* in launcher_ui.h).
const char* WeatherDescription(int code);
const char* WeatherIcon(int code, bool night);
// Text colour for the icon: amber sun, pale moon, cyan clouds, sky-blue rain, white snow,
// amber lightning, dim fog.
uint32_t WeatherIconColor(int code, bool night);
// UV index -> "低" / "中等" / "高" / "很高" / "极高" and its colour.
const char* WeatherUvLabel(float uv);
uint32_t WeatherUvColor(float uv);
// US AQI -> "优" / "良" / "轻度污染" / ... and its colour.
const char* WeatherAqiLabel(int aqi);
uint32_t WeatherAqiColor(int aqi);

#endif  // CONFIG_LAUNCHER_ENABLE
