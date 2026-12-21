#include "weather_client.h"

#if CONFIG_LAUNCHER_ENABLE

#include <cJSON.h>
#include <esp_crt_bundle.h>
#include <esp_event.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <sys/time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>

#include <ssid_manager.h>

#include "launcher_ui.h"

#define TAG "Weather"

namespace {

// The services, none of which needs an API key. The public IP is looked up in three
// databases at once and the coordinates two of them agree on win: a single database can
// be off by a whole city (mobile networks hand out addresses that sit between two
// cities), and each database names places a little differently.
constexpr const char* kPlaceUrls[] = {
    "https://ipwho.is/?lang=zh-CN&fields=success,city,region,country,latitude,longitude",
    "https://free.freeipapi.com/api/v1/json",
    "https://api.bigdatacloud.net/data/reverse-geocode-client?localityLanguage=zh",
};
// Two databases agree when their coordinates are closer than this, in kilometres: city
// centres are a few kilometres apart, cities a whole city apart are tens of kilometres.
constexpr double kAgreeKm = 40.0;
constexpr const char* kForecastUrl =
    "https://api.open-meteo.com/v1/forecast?latitude=%.3f&longitude=%.3f"
    "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,weather_code,"
    "cloud_cover,pressure_msl,wind_speed_10m,wind_direction_10m,visibility"
    "&hourly=temperature_2m,precipitation_probability"
    "&daily=weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset,uv_index_max,"
    "precipitation_probability_max"
    "&timezone=auto&forecast_days=5&forecast_hours=24&timeformat=unixtime";
constexpr const char* kAirQualityUrl =
    "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=%.3f&longitude=%.3f"
    "&current=us_aqi&timezone=auto&timeformat=unixtime";

constexpr int kMaxBodyBytes = 8192;
// Every blocking wait is kept short and repeated, so a cancelled fetch stops within about
// a second. The HTTP client runs in async mode for the same reason: each perform() call
// returns ESP_ERR_HTTP_EAGAIN when the transport has no data yet.
constexpr int kHttpTimeoutMs = 1500;
constexpr int kConnectTimeoutMs = 9000;
constexpr int kMaxNetworksTried = 3;
constexpr int kClockSyncTimeoutMs = 3500;
constexpr int kPollSliceMs = 200;
constexpr int kHttpPollDelayMs = 20;

constexpr int kMaximumDays = 5;
constexpr int kMaximumHours = 24;

// ---------------------------------------------------------------------------------------
// JSON helpers

const char* JsonString(cJSON* object, const char* key) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring != nullptr ? item->valuestring : nullptr;
}

bool JsonNumber(cJSON* object, const char* key, double& value) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    value = item->valuedouble;
    return true;
}

int ArraySize(cJSON* array) { return cJSON_IsArray(array) ? cJSON_GetArraySize(array) : 0; }

bool ArrayNumber(cJSON* array, int index, double& value) {
    cJSON* item = cJSON_GetArrayItem(array, index);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    value = item->valuedouble;
    return true;
}

// ---------------------------------------------------------------------------------------
// HTTP

struct HttpBody {
    std::string text;
    bool overflow = false;
};

esp_err_t OnHttpEvent(esp_http_client_event_t* event) {
    if (event->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }
    auto* body = static_cast<HttpBody*>(event->user_data);
    if (body == nullptr || event->data == nullptr || event->data_len <= 0) {
        return ESP_OK;
    }
    if (body->text.size() + static_cast<size_t>(event->data_len) > kMaxBodyBytes) {
        body->overflow = true;
        return ESP_OK;
    }
    body->text.append(static_cast<const char*>(event->data), static_cast<size_t>(event->data_len));
    return ESP_OK;
}

bool Cancelled(const std::atomic<bool>* cancel) { return cancel != nullptr && *cancel; }

// One GET attempt. Returns false with `reason` set on any failure; `status` is the HTTP
// status code when the request reached the server. With `cancel` set the transfer is
// abandoned between polls and `cancelled` becomes true.
bool HttpGetOnce(const char* url, HttpBody& body, int& status, std::string& reason,
                 const std::atomic<bool>* cancel, bool& cancelled) {
    body = HttpBody();
    esp_http_client_config_t config = {};
    config.url = url;
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = 2048;
    config.buffer_size_tx = 1024;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = OnHttpEvent;
    config.user_data = &body;
    config.user_agent = "xiaozhi-launcher";
    config.is_async = true;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        reason = "无法创建 HTTP 客户端";
        return false;
    }
    esp_err_t err = ESP_ERR_HTTP_EAGAIN;
    for (;;) {
        err = esp_http_client_perform(client);
        if (err != ESP_ERR_HTTP_EAGAIN) {
            break;
        }
        if (Cancelled(cancel)) {
            cancelled = true;
            reason = "已取消";
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(kHttpPollDelayMs));
    }
    status = err == ESP_OK ? esp_http_client_get_status_code(client)
                           : esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (cancelled) {
        return false;
    }
    if (err != ESP_OK) {
        reason = esp_err_to_name(err);
        return false;
    }
    if (status != 200) {
        char text[32];
        snprintf(text, sizeof(text), "HTTP %d", status);
        reason = text;
        return false;
    }
    if (body.overflow) {
        reason = "响应过大";
        return false;
    }
    return true;
}

// The first TLS connection after joining a network is sometimes slow (DNS and the
// handshake), so one transport failure is retried once; HTTP error codes are not.
bool HttpGet(const char* url, HttpBody& body, int& status, std::string& reason,
             const std::atomic<bool>* cancel = nullptr) {
    bool cancelled = false;
    if (HttpGetOnce(url, body, status, reason, cancel, cancelled)) {
        return true;
    }
    if (cancelled || status != 0 || Cancelled(cancel)) {
        return false;
    }
    ESP_LOGW(TAG, "Request failed (%s), retrying", reason.c_str());
    vTaskDelay(pdMS_TO_TICKS(400));
    return HttpGetOnce(url, body, status, reason, cancel, cancelled);
}

// ---------------------------------------------------------------------------------------
// Parsing

struct PlaceCandidate {
    std::string city;
    std::string region;
    double latitude = 0.0;
    double longitude = 0.0;
    bool valid = false;
};

// First non-empty string among several keys: the three databases use different names for
// the same field ("city" / "cityName", "region" / "regionName" / "principalSubdivision").
const char* FirstString(cJSON* root, std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        const char* value = JsonString(root, key);
        if (value != nullptr && value[0] != '\0') {
            return value;
        }
    }
    return nullptr;
}

bool FirstNumber(cJSON* root, std::initializer_list<const char*> keys, double& value) {
    for (const char* key : keys) {
        if (JsonNumber(root, key, value)) {
            return true;
        }
    }
    return false;
}

bool HasNonAscii(const std::string& text) {
    for (unsigned char c : text) {
        if (c >= 0x80) {
            return true;
        }
    }
    return false;
}

// One database's answer. Returns false when it carries no usable city and position.
PlaceCandidate ParsePlace(const std::string& json) {
    PlaceCandidate place;
    cJSON* root = cJSON_ParseWithLength(json.data(), json.size());
    if (root == nullptr) {
        return place;
    }
    cJSON* success = cJSON_GetObjectItemCaseSensitive(root, "success");
    const bool failed = cJSON_IsBool(success) && !cJSON_IsTrue(success);
    double latitude = 0.0;
    double longitude = 0.0;
    const char* city = FirstString(root, {"city", "cityName"});
    const char* region = FirstString(root, {"region", "regionName", "principalSubdivision"});
    const bool has_position = FirstNumber(root, {"latitude"}, latitude) &&
                              FirstNumber(root, {"longitude"}, longitude);
    if (!failed && has_position && latitude >= -90.0 && latitude <= 90.0 && longitude >= -180.0 &&
        longitude <= 180.0 && city != nullptr) {
        place.city = city;
        place.region = region != nullptr ? region : "";
        place.latitude = latitude;
        place.longitude = longitude;
        place.valid = true;
    }
    cJSON_Delete(root);
    return place;
}

double DistanceKm(const PlaceCandidate& a, const PlaceCandidate& b) {
    constexpr double kDegreesToKm = 111.32;
    const double mean_latitude = (a.latitude + b.latitude) * 0.5 * 3.14159265 / 180.0;
    const double dx = (a.longitude - b.longitude) * kDegreesToKm * std::cos(mean_latitude);
    const double dy = (a.latitude - b.latitude) * kDegreesToKm;
    return std::sqrt(dx * dx + dy * dy);
}

// Asks all databases in turn and returns the place two of them agree on. A single answer
// is used as it is; if no two agree, the two closest are averaged (the odd one out is
// dropped).
bool LocatePlace(WeatherData& out, int& status, std::string& reason,
                 const std::atomic<bool>* cancel) {
    PlaceCandidate found[3];
    int count = 0;
    std::string last_reason;
    for (const char* url : kPlaceUrls) {
        if (Cancelled(cancel)) {
            return false;
        }
        HttpBody body;
        int http_status = 0;
        std::string why;
        if (!HttpGet(url, body, http_status, why, cancel)) {
            if (Cancelled(cancel)) {
                return false;
            }
            ESP_LOGW(TAG, "Location service %s failed: %s", url, why.c_str());
            last_reason = why;
            continue;
        }
        const PlaceCandidate place = ParsePlace(body.text);
        if (!place.valid) {
            ESP_LOGW(TAG, "Location service %s returned no place", url);
            last_reason = "无位置";
            continue;
        }
        ESP_LOGI(TAG, "Location candidate '%s' (%.3f, %.3f) from %s", place.city.c_str(),
                 place.latitude, place.longitude, url);
        found[count++] = place;
        // Two answers close to each other settle it; no need to ask the rest.
        if (count == 2 && DistanceKm(found[0], found[1]) <= kAgreeKm) {
            break;
        }
    }
    if (count == 0) {
        reason = last_reason.empty() ? "无位置" : last_reason;
        status = 0;
        return false;
    }
    PlaceCandidate chosen = found[0];
    if (count >= 2) {
        // The pair with the smallest distance between them wins; the third, if any, is
        // only used when it agrees with one of them too.
        int best_a = 0;
        int best_b = 1;
        double best_distance = DistanceKm(found[0], found[1]);
        for (int a = 0; a < count; a++) {
            for (int b = a + 1; b < count; b++) {
                const double distance = DistanceKm(found[a], found[b]);
                if (distance < best_distance) {
                    best_distance = distance;
                    best_a = a;
                    best_b = b;
                }
            }
        }
        chosen = found[best_a];
        const PlaceCandidate& other = found[best_b];
        chosen.latitude = (chosen.latitude + other.latitude) * 0.5;
        chosen.longitude = (chosen.longitude + other.longitude) * 0.5;
        // Prefer a Chinese name among the agreeing answers; they are shown on the screen.
        if (!HasNonAscii(chosen.city) && HasNonAscii(other.city)) {
            chosen.city = other.city;
        }
        if (!HasNonAscii(chosen.region) && HasNonAscii(other.region)) {
            chosen.region = other.region;
        }
        ESP_LOGI(TAG, "Location agreed on '%s' (%.3f, %.3f); answers were %.0f km apart at most",
                 chosen.city.c_str(), chosen.latitude, chosen.longitude, best_distance);
    }
    out.place = chosen.city;
    out.region = chosen.region;
    out.latitude = static_cast<float>(chosen.latitude);
    out.longitude = static_cast<float>(chosen.longitude);
    status = 200;
    return true;
}

// "2023-01-01" style day names are not needed: every date in the response is a unix time.
bool ParseForecast(const std::string& json, WeatherData& out, std::string& reason) {
    cJSON* root = cJSON_ParseWithLength(json.data(), json.size());
    if (root == nullptr) {
        reason = "天气数据格式错误";
        return false;
    }
    bool ok = true;
    double offset = 0.0;
    cJSON* current = cJSON_GetObjectItemCaseSensitive(root, "current");
    cJSON* daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
    cJSON* hourly = cJSON_GetObjectItemCaseSensitive(root, "hourly");
    ok = JsonNumber(root, "utc_offset_seconds", offset) && cJSON_IsObject(current) &&
         cJSON_IsObject(daily) && cJSON_IsObject(hourly);
    out.utc_offset = static_cast<int>(offset);

    double number = 0.0;
    if (ok && JsonNumber(current, "time", number)) {
        out.now.observed_at = static_cast<int64_t>(number);
    } else {
        ok = false;
    }
    if (ok) {
        ok = JsonNumber(current, "temperature_2m", number) &&
             (out.now.temperature = static_cast<float>(number), true) &&
             JsonNumber(current, "apparent_temperature", number) &&
             (out.now.apparent = static_cast<float>(number), true) &&
             JsonNumber(current, "relative_humidity_2m", number) &&
             (out.now.humidity = static_cast<int>(std::lround(number)), true) &&
             JsonNumber(current, "weather_code", number) &&
             (out.now.weather_code = static_cast<int>(number), true) &&
             JsonNumber(current, "cloud_cover", number) &&
             (out.now.cloud_cover = static_cast<int>(std::lround(number)), true) &&
             JsonNumber(current, "pressure_msl", number) &&
             (out.now.pressure = static_cast<float>(number), true) &&
             JsonNumber(current, "wind_speed_10m", number) &&
             (out.now.wind_speed = static_cast<float>(number), true) &&
             JsonNumber(current, "wind_direction_10m", number) &&
             (out.now.wind_direction = static_cast<int>(std::lround(number)), true) &&
             JsonNumber(current, "visibility", number) &&
             (out.now.visibility = static_cast<float>(number / 1000.0f), true);
    }
    if (ok && JsonNumber(current, "is_day", number)) {
        out.now.is_day = number != 0.0 ? 1 : 0;
    }

    cJSON* day_time = cJSON_GetObjectItemCaseSensitive(daily, "time");
    cJSON* day_code = cJSON_GetObjectItemCaseSensitive(daily, "weather_code");
    cJSON* day_high = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_max");
    cJSON* day_low = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_min");
    cJSON* day_sunrise = cJSON_GetObjectItemCaseSensitive(daily, "sunrise");
    cJSON* day_sunset = cJSON_GetObjectItemCaseSensitive(daily, "sunset");
    cJSON* day_uv = cJSON_GetObjectItemCaseSensitive(daily, "uv_index_max");
    cJSON* day_precip = cJSON_GetObjectItemCaseSensitive(daily, "precipitation_probability_max");
    const int days = std::min({ArraySize(day_time), ArraySize(day_code), ArraySize(day_high),
                               ArraySize(day_low), ArraySize(day_sunrise), ArraySize(day_sunset),
                               kMaximumDays});
    if (ok && days <= 0) {
        ok = false;
    }
    out.day_count = ok ? days : 0;
    for (int i = 0; ok && i < days; i++) {
        WeatherDay& day = out.days[i];
        double time = 0.0, code = 0.0, high = 0.0, low = 0.0, sunrise = 0.0, sunset = 0.0;
        ok = ArrayNumber(day_time, i, time) && ArrayNumber(day_code, i, code) &&
             ArrayNumber(day_high, i, high) && ArrayNumber(day_low, i, low) &&
             ArrayNumber(day_sunrise, i, sunrise) && ArrayNumber(day_sunset, i, sunset);
        day.time = static_cast<int64_t>(time);
        day.weather_code = static_cast<int>(code);
        day.high = static_cast<float>(high);
        day.low = static_cast<float>(low);
        day.sunrise = static_cast<int64_t>(sunrise);
        day.sunset = static_cast<int64_t>(sunset);
        double uv = 0.0, precip = 0.0;
        day.uv_index = ArrayNumber(day_uv, i, uv) ? static_cast<float>(uv) : 0.0f;
        day.precipitation_probability =
            ArrayNumber(day_precip, i, precip) ? static_cast<int>(std::lround(precip)) : 0;
    }

    cJSON* hour_time = cJSON_GetObjectItemCaseSensitive(hourly, "time");
    cJSON* hour_temp = cJSON_GetObjectItemCaseSensitive(hourly, "temperature_2m");
    cJSON* hour_precip = cJSON_GetObjectItemCaseSensitive(hourly, "precipitation_probability");
    const int hours = std::min({ArraySize(hour_time), ArraySize(hour_temp), ArraySize(hour_precip),
                                kMaximumHours});
    if (ok && hours <= 0) {
        ok = false;
    }
    out.hour_count = ok ? hours : 0;
    for (int i = 0; ok && i < hours; i++) {
        WeatherHour& hour = out.hours[i];
        double time = 0.0, temp = 0.0, precip = 0.0;
        ok = ArrayNumber(hour_time, i, time) && ArrayNumber(hour_temp, i, temp);
        hour.time = static_cast<int64_t>(time);
        hour.temperature = static_cast<float>(temp);
        hour.precipitation_probability =
            ArrayNumber(hour_precip, i, precip) ? static_cast<int>(std::lround(precip)) : 0;
    }
    cJSON_Delete(root);
    if (!ok) {
        reason = "天气数据不完整";
    }
    return ok;
}

bool ParseAirQuality(const std::string& json, WeatherData& out) {
    cJSON* root = cJSON_ParseWithLength(json.data(), json.size());
    if (root == nullptr) {
        return false;
    }
    cJSON* current = cJSON_GetObjectItemCaseSensitive(root, "current");
    double aqi = 0.0;
    const bool ok = cJSON_IsObject(current) && JsonNumber(current, "us_aqi", aqi);
    if (ok) {
        out.aqi = static_cast<int>(std::lround(aqi));
    }
    cJSON_Delete(root);
    return ok;
}

// ---------------------------------------------------------------------------------------
// Wi-Fi station session: brings the driver up for the fetch and takes it down again, so
// Xiaozhi's own WifiManager starts from the same clean state it would after the Wi-Fi scan
// demo (the launcher always runs before Xiaozhi initialises its network).

constexpr EventBits_t kConnectedBit = BIT0;
constexpr EventBits_t kFailedBit = BIT1;

struct WifiContext {
    EventGroupHandle_t events = nullptr;
    int last_reason = 0;
};

void OnWifiEvent(void* arg, esp_event_base_t base, int32_t id, void* data) {
    auto* context = static_cast<WifiContext*>(arg);
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "Associated with the access point, waiting for an address");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        context->last_reason = data != nullptr
                                   ? static_cast<wifi_event_sta_disconnected_t*>(data)->reason
                                   : 0;
        xEventGroupSetBits(context->events, kFailedBit);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(context->events, kConnectedBit);
    }
}

class StationSession {
public:
    ~StationSession() { Stop(); }

    bool Start() {
        esp_err_t err = esp_netif_init();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "esp_netif_init: %s", esp_err_to_name(err));
            return false;
        }
        err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "esp_event_loop_create_default: %s", esp_err_to_name(err));
            return false;
        }
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        init.nvs_enable = false;  // nothing about this session is written to NVS
        err = esp_wifi_init(&init);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_init: %s", esp_err_to_name(err));
            return false;
        }
        initialized_ = true;
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        context_.events = xEventGroupCreate();
        if (context_.events == nullptr) {
            return false;
        }
        netif_ = esp_netif_create_default_wifi_sta();
        if (netif_ == nullptr) {
            return false;
        }
        if (esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, OnWifiEvent,
                                                &context_, &wifi_handler_) != ESP_OK ||
            esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, OnWifiEvent,
                                                &context_, &ip_handler_) != ESP_OK) {
            return false;
        }
        if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK || esp_wifi_start() != ESP_OK) {
            return false;
        }
        started_ = true;
        return true;
    }

    // One attempt to join a network; true once it has an IP address. With `cancel` set
    // the wait ends early (false, cancelled true) and the join is abandoned.
    bool Connect(const std::string& ssid, const std::string& password,
                 const std::atomic<bool>* cancel = nullptr, bool* cancelled = nullptr) {
        wifi_config_t config = {};
        const size_t ssid_length = std::min(ssid.size(), sizeof(config.sta.ssid) - 1);
        memcpy(config.sta.ssid, ssid.data(), ssid_length);
        const size_t password_length = std::min(password.size(), sizeof(config.sta.password) - 1);
        memcpy(config.sta.password, password.data(), password_length);
        config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        // With an all-channel scan the driver filters candidates by this threshold: an
        // rssi of 0 would reject every access point. WIFI_AUTH_OPEN as the minimum and
        // -127 dBm turn both filters off.
        config.sta.threshold.authmode = WIFI_AUTH_OPEN;
        config.sta.threshold.rssi = -127;
        config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        config.sta.pmf_cfg.capable = true;
        if (esp_wifi_set_config(WIFI_IF_STA, &config) != ESP_OK) {
            return false;
        }
        context_.last_reason = 0;
        xEventGroupClearBits(context_.events, kConnectedBit | kFailedBit);
        if (esp_wifi_connect() != ESP_OK) {
            return false;
        }
        const int64_t deadline = esp_timer_get_time() + int64_t(kConnectTimeoutMs) * 1000;
        EventBits_t bits = 0;
        for (;;) {
            const int remaining_ms =
                static_cast<int>(std::max<int64_t>(0, (deadline - esp_timer_get_time()) / 1000));
            bits = xEventGroupWaitBits(context_.events, kConnectedBit | kFailedBit, pdFALSE,
                                       pdFALSE, pdMS_TO_TICKS(std::min(remaining_ms, kPollSliceMs)));
            if ((bits & (kConnectedBit | kFailedBit)) != 0 || remaining_ms == 0) {
                break;
            }
            if (Cancelled(cancel)) {
                if (cancelled != nullptr) {
                    *cancelled = true;
                }
                ESP_LOGI(TAG, "Join abandoned");
                break;
            }
        }
        if ((bits & kConnectedBit) != 0) {
            return true;
        }
        if ((bits & kFailedBit) != 0) {
            ESP_LOGW(TAG, "Join failed: reason %d", context_.last_reason);
        } else if (!Cancelled(cancel)) {
            ESP_LOGW(TAG, "Join timed out after %d ms", kConnectTimeoutMs);
        }
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
        return false;
    }

    void Stop() {
        if (wifi_handler_ != nullptr) {
            esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler_);
            wifi_handler_ = nullptr;
        }
        if (ip_handler_ != nullptr) {
            esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler_);
            ip_handler_ = nullptr;
        }
        if (initialized_) {
            if (started_) {
                esp_wifi_disconnect();
                esp_wifi_stop();
            }
            esp_wifi_deinit();
            initialized_ = false;
            started_ = false;
        }
        if (netif_ != nullptr) {
            esp_netif_destroy_default_wifi(netif_);
            netif_ = nullptr;
        }
        if (context_.events != nullptr) {
            vEventGroupDelete(context_.events);
            context_.events = nullptr;
        }
    }

private:
    esp_netif_t* netif_ = nullptr;
    WifiContext context_;
    esp_event_handler_instance_t wifi_handler_ = nullptr;
    esp_event_handler_instance_t ip_handler_ = nullptr;
    bool initialized_ = false;
    bool started_ = false;
};

bool SyncClock(const std::atomic<bool>* cancel) {
    // Aliyun's NTP answers reliably from mainland China, where pool.ntp.org can be slow;
    // a failed sync is harmless, the forecast carries its own time.
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    if (esp_netif_sntp_init(&config) != ESP_OK) {
        return false;
    }
    bool synced = false;
    const int64_t deadline = esp_timer_get_time() + int64_t(kClockSyncTimeoutMs) * 1000;
    while (!Cancelled(cancel)) {
        const int remaining_ms =
            static_cast<int>(std::max<int64_t>(0, (deadline - esp_timer_get_time()) / 1000));
        if (remaining_ms == 0) {
            break;
        }
        const esp_err_t err =
            esp_netif_sntp_sync_wait(pdMS_TO_TICKS(std::min(remaining_ms, kPollSliceMs)));
        if (err == ESP_OK) {
            synced = true;
            break;
        }
        if (err != ESP_ERR_TIMEOUT) {
            break;
        }
    }
    esp_netif_sntp_deinit();
    return synced;
}

}  // namespace

WeatherResult WeatherFetch(WeatherData& data, const WeatherStageCallback& stage,
                           const std::atomic<bool>* cancel) {
    WeatherResult result;
    auto cancelled_result = [&result]() {
        result.error = WeatherError::kCancelled;
        result.detail = "已取消";
        return result;
    };
    auto announce = [&stage](const std::string& text) {
        if (stage) {
            stage(text);
        }
        vTaskDelay(pdMS_TO_TICKS(80));  // lets the screen show the stage before a blocking call
    };
    if (Cancelled(cancel)) {
        return cancelled_result();
    }

    if (SsidManager::GetInstance().GetSsidList().empty()) {
        result.error = WeatherError::kWifiNotConfigured;
        result.detail = "没有保存的 Wi-Fi";
        return result;
    }

    StationSession session;
    if (!session.Start()) {
        result.error = WeatherError::kNetwork;
        result.detail = "Wi-Fi 驱动启动失败";
        return result;
    }

    bool connected = false;
    const auto& networks = SsidManager::GetInstance().GetSsidList();
    for (int i = 0; i < kMaxNetworksTried && i < static_cast<int>(networks.size()) && !connected;
         i++) {
        announce("正在连接 Wi-Fi: " + networks[i].ssid + "...");
        bool abandoned = false;
        connected = session.Connect(networks[i].ssid, networks[i].password, cancel, &abandoned);
        if (abandoned) {
            return cancelled_result();
        }
        if (!connected) {
            ESP_LOGW(TAG, "Network '%s' did not answer", networks[i].ssid.c_str());
        }
    }
    if (!connected) {
        result.error = WeatherError::kWifiConnectFailed;
        result.detail = "没有连上已保存的 Wi-Fi";
        return result;
    }

    const bool clock_synced = SyncClock(cancel);
    if (Cancelled(cancel)) {
        return cancelled_result();
    }
    if (!clock_synced) {
        ESP_LOGW(TAG, "SNTP did not answer, using the forecast's own time");
    }

    announce("正在定位...");
    // On the heap: the struct with the 5 days and 24 hours is about a kilobyte, more than
    // the frame budget of this project allows on the stack.
    auto fresh = std::make_unique<WeatherData>();
    HttpBody body;
    std::string reason;
    char url[480];  // the forecast URL is ~460 characters

    if (!LocatePlace(*fresh, result.http_status, reason, cancel)) {
        if (Cancelled(cancel)) {
            return cancelled_result();
        }
        result.error = WeatherError::kNetwork;
        result.detail = "位置服务: " + reason;
        return result;
    }
    ESP_LOGI(TAG, "Location '%s' (%.3f, %.3f)", fresh->place.c_str(), fresh->latitude,
             fresh->longitude);

    announce("正在获取天气...");

    snprintf(url, sizeof(url), kForecastUrl, fresh->latitude, fresh->longitude);
    body = HttpBody();
    if (!HttpGet(url, body, result.http_status, reason, cancel)) {
        if (Cancelled(cancel)) {
            return cancelled_result();
        }
        result.error = WeatherError::kNetwork;
        result.detail = "天气预报: " + reason;
        return result;
    }
    if (!ParseForecast(body.text, *fresh, reason)) {
        result.error = WeatherError::kParse;
        result.detail = reason;
        return result;
    }
    if (!clock_synced && fresh->now.observed_at > 0) {
        // Roughly right is better than 1970 for the log time stamps.
        struct timeval tv = {};
        tv.tv_sec = static_cast<time_t>(fresh->now.observed_at);
        settimeofday(&tv, nullptr);
    }

    snprintf(url, sizeof(url), kAirQualityUrl, fresh->latitude, fresh->longitude);
    body = HttpBody();
    if (Cancelled(cancel)) {
        return cancelled_result();
    }
    if (HttpGet(url, body, result.http_status, reason, cancel) && ParseAirQuality(body.text, *fresh)) {
        ESP_LOGI(TAG, "Air quality index %d", fresh->aqi);
    } else if (Cancelled(cancel)) {
        return cancelled_result();
    } else {
        // Not worth failing the whole screen for.
        ESP_LOGW(TAG, "Air quality not available: %s", reason.c_str());
        fresh->aqi = -1;
    }

    wifi_ap_record_t access_point = {};
    if (esp_wifi_sta_get_ap_info(&access_point) == ESP_OK) {
        fresh->rssi = access_point.rssi;
    }
    fresh->fetched_at = static_cast<int64_t>(time(nullptr));
    fresh->valid = true;
    data = std::move(*fresh);
    result.error = WeatherError::kNone;
    result.http_status = 200;
    return result;
}

// ---------------------------------------------------------------------------------------
// Presentation helpers

LocalTime WeatherToLocal(int64_t utc_seconds, int utc_offset) {
    const time_t shifted = static_cast<time_t>(utc_seconds + utc_offset);
    struct tm parts = {};
    gmtime_r(&shifted, &parts);
    LocalTime local;
    local.year = parts.tm_year + 1900;
    local.month = parts.tm_mon + 1;
    local.day = parts.tm_mday;
    local.hour = parts.tm_hour;
    local.minute = parts.tm_min;
    local.second = parts.tm_sec;
    local.weekday = parts.tm_wday;
    return local;
}

const char* WeatherDescription(int code) {
    switch (code) {
        case 0:
            return "晴";
        case 1:
            return "晴间多云";
        case 2:
            return "多云";
        case 3:
            return "阴";
        case 45:
        case 48:
            return "雾";
        case 51:
        case 53:
        case 55:
            return "毛毛雨";
        case 56:
        case 57:
            return "冻毛毛雨";
        case 61:
            return "小雨";
        case 63:
            return "中雨";
        case 65:
            return "大雨";
        case 66:
        case 67:
            return "冻雨";
        case 71:
            return "小雪";
        case 73:
            return "中雪";
        case 75:
            return "大雪";
        case 77:
            return "米雪";
        case 80:
            return "小阵雨";
        case 81:
            return "阵雨";
        case 82:
            return "强阵雨";
        case 85:
            return "小阵雪";
        case 86:
            return "大阵雪";
        case 95:
            return "雷阵雨";
        case 96:
        case 99:
            return "雷阵雨伴冰雹";
        default:
            return "未知";
    }
}

const char* WeatherIcon(int code, bool night) {
    switch (code) {
        case 0:
            return night ? LAUNCHER_ICON_MOON : LAUNCHER_ICON_SUN;
        case 1:
        case 2:
            return night ? LAUNCHER_ICON_CLOUD_MOON : LAUNCHER_ICON_CLOUD_SUN;
        case 3:
            return LAUNCHER_ICON_CLOUD;
        case 45:
        case 48:
            return LAUNCHER_ICON_SMOG;
        case 51:
        case 53:
        case 55:
        case 56:
        case 57:
        case 61:
        case 63:
        case 66:
        case 67:
        case 80:
        case 81:
            return LAUNCHER_ICON_CLOUD_RAIN;
        case 82:
            return LAUNCHER_ICON_CLOUD_HEAVY;
        case 71:
        case 73:
        case 75:
        case 77:
        case 85:
        case 86:
            return LAUNCHER_ICON_SNOWFLAKE;
        case 95:
        case 96:
        case 99:
            return LAUNCHER_ICON_BOLT;
        default:
            return LAUNCHER_ICON_CLOUD;
    }
}

uint32_t WeatherIconColor(int code, bool night) {
    switch (code) {
        case 0:
            return night ? 0xC7D7FF : launcher_ui::kColorWarning;
        case 1:
        case 2:
            return night ? 0xC7D7FF : 0xFFE08A;
        case 45:
        case 48:
            return launcher_ui::kColorTextDim;
        case 51:
        case 53:
        case 55:
        case 56:
        case 57:
        case 61:
        case 63:
        case 66:
        case 67:
        case 80:
        case 81:
        case 82:
            return launcher_ui::kNeonSky;
        case 71:
        case 73:
        case 75:
        case 77:
        case 85:
        case 86:
            return launcher_ui::kColorText;
        case 95:
        case 96:
        case 99:
            return launcher_ui::kColorWarning;
        default:
            return 0xBFD8FF;
    }
}

const char* WeatherUvLabel(float uv) {
    if (uv < 3.0f) {
        return "低";
    }
    if (uv < 6.0f) {
        return "中等";
    }
    if (uv < 8.0f) {
        return "高";
    }
    if (uv < 11.0f) {
        return "很高";
    }
    return "极高";
}

uint32_t WeatherUvColor(float uv) {
    if (uv < 3.0f) {
        return launcher_ui::kColorSuccess;
    }
    if (uv < 6.0f) {
        return launcher_ui::kColorWarning;
    }
    if (uv < 8.0f) {
        return launcher_ui::kNeonOrange;
    }
    if (uv < 11.0f) {
        return launcher_ui::kColorDanger;
    }
    return launcher_ui::kColorViolet;
}

const char* WeatherAqiLabel(int aqi) {
    if (aqi < 0) {
        return "--";
    }
    if (aqi <= 50) {
        return "优";
    }
    if (aqi <= 100) {
        return "良";
    }
    if (aqi <= 150) {
        return "轻度污染";
    }
    if (aqi <= 200) {
        return "中度污染";
    }
    if (aqi <= 300) {
        return "重度污染";
    }
    return "严重污染";
}

uint32_t WeatherAqiColor(int aqi) {
    if (aqi < 0) {
        return launcher_ui::kColorTextDim;
    }
    if (aqi <= 50) {
        return launcher_ui::kColorSuccess;
    }
    if (aqi <= 100) {
        return launcher_ui::kColorWarning;
    }
    if (aqi <= 150) {
        return launcher_ui::kNeonOrange;
    }
    if (aqi <= 200) {
        return launcher_ui::kColorDanger;
    }
    if (aqi <= 300) {
        return launcher_ui::kColorViolet;
    }
    return 0xC2410C;
}

// ---------------------------------------------------------------------------------------
// WeatherJob: the fetch on its own task

struct WeatherJob::Shared {
    std::mutex mutex;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel{false};
    EventGroupHandle_t idle = nullptr;  // set while no worker is running
    std::string stage;
    bool has_stage = false;
    bool has_result = false;
    WeatherData data;
    WeatherResult result;
    TaskHandle_t worker = nullptr;
};

void WeatherJob::Task(void* arg) {
    auto* shared = static_cast<Shared*>(arg);
    vTaskDelay(pdMS_TO_TICKS(1));
    WeatherData data;
    WeatherResult result = WeatherFetch(data, [shared](const std::string& text) {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->stage = text;
        shared->has_stage = true;
    }, &shared->cancel);
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->data = std::move(data);
        shared->result = std::move(result);
        shared->has_result = true;
    }
    shared->worker = nullptr;
    shared->running = false;
    xEventGroupSetBits(shared->idle, BIT0);
    vTaskDelete(nullptr);
}

WeatherJob& WeatherJob::GetInstance() {
    static WeatherJob job;
    return job;
}

WeatherJob::WeatherJob() {
    shared_ = new Shared();
    shared_->idle = xEventGroupCreate();
    xEventGroupSetBits(shared_->idle, BIT0);
}

WeatherJob::~WeatherJob() {
    Cancel();
    WaitIdle();
    if (shared_->idle != nullptr) {
        vEventGroupDelete(shared_->idle);
        shared_->idle = nullptr;
    }
    delete shared_;
    shared_ = nullptr;
}

bool WeatherJob::Start() {
    if (shared_ == nullptr || shared_->running.exchange(true)) {
        return false;
    }
    shared_->cancel = false;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->has_stage = false;
        shared_->has_result = false;
    }
    xEventGroupClearBits(shared_->idle, BIT0);
    // WeatherFetch is deep (TLS): 10 KB keeps it off the launcher task's stack.
    if (xTaskCreate(Task, "weather", 10240, shared_, 4, &shared_->worker) != pdPASS) {
        shared_->running = false;
        xEventGroupSetBits(shared_->idle, BIT0);
        ESP_LOGE(TAG, "Failed to start the weather task");
        return false;
    }
    return true;
}

bool WeatherJob::Running() const { return shared_ != nullptr && shared_->running; }

bool WeatherJob::TakeStage(std::string& text) {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (!shared_->has_stage) {
        return false;
    }
    text = shared_->stage;
    shared_->has_stage = false;
    return true;
}

bool WeatherJob::TakeResult(WeatherData& data, WeatherResult& result) {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (!shared_->has_result) {
        return false;
    }
    data = std::move(shared_->data);
    result = std::move(shared_->result);
    shared_->has_result = false;
    shared_->data = WeatherData();
    return true;
}

void WeatherJob::Cancel() {
    if (shared_ != nullptr) {
        shared_->cancel = true;
    }
}

void WeatherJob::WaitIdle() {
    if (shared_ != nullptr && shared_->idle != nullptr) {
        xEventGroupWaitBits(shared_->idle, BIT0, pdFALSE, pdTRUE, portMAX_DELAY);
    }
}

#endif  // CONFIG_LAUNCHER_ENABLE
