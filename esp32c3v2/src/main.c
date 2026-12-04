#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#if IP_NAPT
#include "lwip/lwip_napt.h"
#endif
#include "nvs.h"
#include "nvs_flash.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "dns_server.h"
#include "oled.h"

#define AP_SSID "C3"
#define AP_PASSWORD "esp32c3wifi" // WPA2 requires 8-63 chars; must stay >= 8
#define AP_CHANNEL 6
#define AP_MAX_CONN 4
#define INITIAL_STA_TRIES 3
#define STA_CONNECT_TIMEOUT_MS 8000
#define STA_BOOT_RETRY_MS 2000
#define STA_LATER_RETRY_MS (10 * 60 * 1000)
#define HTTP_BUF_SIZE 3072
#define WEATHER_REFRESH_MS (15 * 60 * 1000)
#define DISPLAY_INTERVAL_MS 4000

typedef struct {
    const char *ssid;
    const char *password;
} wifi_credential_t;

#if __has_include("wifi_credentials.h")
#include "wifi_credentials.h"
#else
#include "wifi_credentials.example.h"
#endif

typedef struct {
    bool show_time;
    bool show_weather;
    bool show_wifi;
    bool show_ip;
} display_config_t;

static const char *TAG = "c3-info";
static EventGroupHandle_t wifi_events;
static SemaphoreHandle_t state_lock;
static SemaphoreHandle_t oled_lock;
static httpd_handle_t web_server;
static esp_netif_t *ap_netif;
static esp_netif_t *sta_netif;
static TaskHandle_t wifi_reconnect_task_handle;
static dns_server_handle_t dns_handle;
static int sta_index;
static int ap_client_count;
static bool sntp_started;
static bool ap_started;
static wifi_config_t ap_cfg = {
    .ap = {
        .ssid = AP_SSID,
        .ssid_len = strlen(AP_SSID),
        .channel = AP_CHANNEL,
        .password = AP_PASSWORD,
        .max_connection = AP_MAX_CONN,
        .authmode = WIFI_AUTH_WPA2_PSK,
        .pmf_cfg = {
            .required = false,
        },
    },
};

static display_config_t cfg = {
    .show_time = true,
    .show_weather = true,
    .show_wifi = true,
    .show_ip = true,
};

static char sta_ssid[33] = "connecting";
static char sta_ip[16] = "0.0.0.0";
static char place[40] = "locating";
static char weather_line[32] = "weather ...";

enum {
    WIFI_CONNECTED_BIT = BIT0,
    WIFI_FAIL_BIT = BIT1,
    AP_STARTED_BIT = BIT2,
};

typedef struct {
    char *buf;
    int len;
    int cap;
} http_buffer_t;

static esp_err_t http_collect(esp_http_client_event_t *evt) {
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->user_data) {
        return ESP_OK;
    }

    http_buffer_t *out = (http_buffer_t *)evt->user_data;
    int copy_len = evt->data_len;
    if (out->len + copy_len >= out->cap) {
        copy_len = out->cap - out->len - 1;
    }
    if (copy_len > 0) {
        memcpy(out->buf + out->len, evt->data, copy_len);
        out->len += copy_len;
        out->buf[out->len] = '\0';
    }
    return ESP_OK;
}

static bool http_get(const char *url, char *buf, int cap) {
    http_buffer_t out = {.buf = buf, .len = 0, .cap = cap};
    buf[0] = '\0';
    esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = 8000,
        .event_handler = http_collect,
        .user_data = &out,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) {
        return false;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err == ESP_OK && status >= 200 && status < 300 && out.len > 0;
}

static void config_load(void) {
    nvs_handle_t nvs;
    if (nvs_open("display", NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    uint8_t value;
    if (nvs_get_u8(nvs, "time", &value) == ESP_OK) cfg.show_time = value;
    if (nvs_get_u8(nvs, "weather", &value) == ESP_OK) cfg.show_weather = value;
    if (nvs_get_u8(nvs, "wifi", &value) == ESP_OK) cfg.show_wifi = value;
    if (nvs_get_u8(nvs, "ip", &value) == ESP_OK) cfg.show_ip = value;
    nvs_close(nvs);
}

static void config_save(void) {
    nvs_handle_t nvs;
    if (nvs_open("display", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    nvs_set_u8(nvs, "time", cfg.show_time);
    nvs_set_u8(nvs, "weather", cfg.show_weather);
    nvs_set_u8(nvs, "wifi", cfg.show_wifi);
    nvs_set_u8(nvs, "ip", cfg.show_ip);
    nvs_commit(nvs);
    nvs_close(nvs);
}

static void connect_sta_index(int index) {
    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, sta_networks[index].ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, sta_networks[index].password, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    sta_cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    // Scan every channel and pick the strongest BSSID — more reliable for weak
    // or distant uplink APs than the default fast scan.
    sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    xSemaphoreTake(state_lock, portMAX_DELAY);
    strlcpy(sta_ssid, sta_networks[index].ssid, sizeof(sta_ssid));
    strlcpy(sta_ip, "0.0.0.0", sizeof(sta_ip));
    xSemaphoreGive(state_lock);

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    esp_wifi_connect();
}

static void softap_set_dns_addr(esp_netif_t *esp_netif_ap, esp_netif_t *esp_netif_sta) {
    esp_netif_dns_info_t dns;
    uint8_t dhcps_offer_option = 0x02;

    if (esp_netif_get_dns_info(esp_netif_sta, ESP_NETIF_DNS_MAIN, &dns) != ESP_OK) {
        ESP_LOGW(TAG, "failed to read upstream DNS");
        return;
    }

    // No upstream DNS yet (STA not connected) — nothing to propagate, and
    // pushing an empty address makes esp_netif_set_dns_info fail.
    if (dns.ip.u_addr.ip4.addr == 0) {
        return;
    }

    // Use _WITHOUT_ABORT throughout so a transient netif error degrades the AP
    // to "no internet" instead of crash-looping the device.
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_stop(esp_netif_ap));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_option(esp_netif_ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                                                         &dhcps_offer_option, sizeof(dhcps_offer_option)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(esp_netif_ap, ESP_NETIF_DNS_MAIN, &dns));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(esp_netif_ap));
}

static void show_frame(const char *title, const char *line1, const char *line2);
static void boot_status(const char *ssid) {
    show_frame("connecting", ssid, "");
}

static void start_ap(void) {
    if (ap_started) {
        return;
    }

    // Fall back to an open AP if the password is too short for WPA2 rather than
    // aborting (which would bootloop the device).
    if (strlen(AP_PASSWORD) < 8) {
        ESP_LOGW(TAG, "AP password < 8 chars, starting open AP");
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
        ap_cfg.ap.password[0] = '\0';
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    esp_err_t ap_err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (ap_err != ESP_OK) {
        ESP_LOGE(TAG, "AP config failed: %s", esp_err_to_name(ap_err));
        return;
    }
    ap_started = true;
    ESP_LOGI(TAG, "AP started: %s", AP_SSID);
    xEventGroupSetBits(wifi_events, AP_STARTED_BIT);

    // Captive portal: resolve every DNS query to the AP so phones auto-open the
    // config page and stay connected even when there is no upstream internet.
    if (!dns_handle) {
        dns_server_config_t dns_cfg = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
        dns_handle = start_dns_server(&dns_cfg);
    }

    if (ap_netif && sta_netif) {
        softap_set_dns_addr(ap_netif, sta_netif);
#if IP_NAPT
        if (esp_netif_napt_enable(ap_netif) != ESP_OK) {
            ESP_LOGW(TAG, "NAPT could not be enabled on AP netif");
        }
#endif
    }
}

static void start_sntp(void) {
    if (sntp_started) {
        return;
    }
    setenv("TZ", "CST6CDT,M3.2.0/2,M11.1.0/2", 1);
    tzset();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    sntp_started = true;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (wifi_reconnect_task_handle) {
            xTaskNotifyGive(wifi_reconnect_task_handle);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)data;
        ap_client_count++;
        ESP_LOGI(TAG, "AP client joined: " MACSTR " (clients=%d)", MAC2STR(event->mac), ap_client_count);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)data;
        if (ap_client_count > 0) {
            ap_client_count--;
        }
        ESP_LOGI(TAG, "AP client left: " MACSTR " (clients=%d)", MAC2STR(event->mac), ap_client_count);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_events, WIFI_CONNECTED_BIT);
        xEventGroupSetBits(wifi_events, WIFI_FAIL_BIT);
        sta_index = (sta_index + 1) % (sizeof(sta_networks) / sizeof(sta_networks[0]));
        ESP_LOGI(TAG, "trying WiFi SSID: %s", sta_networks[sta_index].ssid);
        if (wifi_reconnect_task_handle) {
            xTaskNotifyGive(wifi_reconnect_task_handle);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        xSemaphoreTake(state_lock, portMAX_DELAY);
        snprintf(sta_ip, sizeof(sta_ip), IPSTR, IP2STR(&event->ip_info.ip));
        xSemaphoreGive(state_lock);
        xEventGroupClearBits(wifi_events, WIFI_FAIL_BIT);
        xEventGroupSetBits(wifi_events, WIFI_CONNECTED_BIT);
        esp_netif_set_default_netif(sta_netif);
        if (!ap_started) {
            start_ap();
        } else if (ap_netif && sta_netif) {
            softap_set_dns_addr(ap_netif, sta_netif);
        }
        start_sntp();
    }
}

static void wifi_init(void) {
    wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ap_netif = esp_netif_create_default_wifi_ap();
    sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

static void wifi_reconnect_task(void *pv) {
    for (int attempt = 0; attempt < INITIAL_STA_TRIES; attempt++) {
        xEventGroupClearBits(wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
        ESP_LOGI(TAG, "boot WiFi attempt %d/%d: %s", attempt + 1, INITIAL_STA_TRIES, sta_networks[sta_index].ssid);
        boot_status(sta_networks[sta_index].ssid);
        connect_sta_index(sta_index);
        EventBits_t bits = xEventGroupWaitBits(wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(STA_CONNECT_TIMEOUT_MS));
        if (bits & WIFI_CONNECTED_BIT) {
            show_frame("internet", "ready", AP_SSID);
            break;
        }
        if (attempt + 1 < INITIAL_STA_TRIES) {
            show_frame("connecting", sta_networks[sta_index].ssid, "retrying");
            vTaskDelay(pdMS_TO_TICKS(STA_BOOT_RETRY_MS));
        }
    }

    show_frame("connecting", "starting AP", AP_SSID);
    start_ap();
    show_frame("AP up", AP_SSID, "");

    while (1) {
        if (xEventGroupGetBits(wifi_events) & WIFI_CONNECTED_BIT) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        show_frame("AP up", "internet retry", "later");
        ESP_LOGI(TAG, "STA retry in %d ms (AP clients=%d)", STA_LATER_RETRY_MS, ap_client_count);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STA_LATER_RETRY_MS));
        if (!(xEventGroupGetBits(wifi_events) & WIFI_CONNECTED_BIT)) {
            boot_status(sta_networks[sta_index].ssid);
            connect_sta_index(sta_index);
        }
    }
}

static void weather_task(void *pv) {
    // Static (not on the stack): a 3 KB buffer plus the HTTP client and cJSON
    // parser together would blow the task stack. Safe because this is the only
    // task that touches it.
    static char body[HTTP_BUF_SIZE];
    double lat = 0.0;
    double lon = 0.0;

    while (1) {
        xEventGroupWaitBits(wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

        if (http_get("http://ip-api.com/json/?fields=status,city,regionName,lat,lon", body, sizeof(body))) {
            cJSON *root = cJSON_Parse(body);
            cJSON *status = root ? cJSON_GetObjectItem(root, "status") : NULL;
            if (cJSON_IsString(status) && strcmp(status->valuestring, "success") == 0) {
                cJSON *city = cJSON_GetObjectItem(root, "city");
                cJSON *region = cJSON_GetObjectItem(root, "regionName");
                cJSON *json_lat = cJSON_GetObjectItem(root, "lat");
                cJSON *json_lon = cJSON_GetObjectItem(root, "lon");
                if (cJSON_IsNumber(json_lat) && cJSON_IsNumber(json_lon)) {
                    lat = json_lat->valuedouble;
                    lon = json_lon->valuedouble;
                }
                xSemaphoreTake(state_lock, portMAX_DELAY);
                if (cJSON_IsString(city) && cJSON_IsString(region)) {
                    snprintf(place, sizeof(place), "%.18s %.8s", city->valuestring, region->valuestring);
                } else if (cJSON_IsString(city)) {
                    strlcpy(place, city->valuestring, sizeof(place));
                }
                xSemaphoreGive(state_lock);
            }
            cJSON_Delete(root);
        }

        if (lat != 0.0 || lon != 0.0) {
            char url[256];
            snprintf(url, sizeof(url),
                     "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code&temperature_unit=fahrenheit",
                     lat, lon);
            if (http_get(url, body, sizeof(body))) {
                cJSON *root = cJSON_Parse(body);
                cJSON *current = root ? cJSON_GetObjectItem(root, "current") : NULL;
                cJSON *temp = current ? cJSON_GetObjectItem(current, "temperature_2m") : NULL;
                cJSON *code = current ? cJSON_GetObjectItem(current, "weather_code") : NULL;
                if (cJSON_IsNumber(temp)) {
                    const char *summary = "weather";
                    if (cJSON_IsNumber(code)) {
                        int wc = code->valueint;
                        if (wc == 0) summary = "clear";
                        else if (wc < 4) summary = "clouds";
                        else if (wc < 50) summary = "fog";
                        else if (wc < 70) summary = "rain";
                        else if (wc < 80) summary = "snow";
                        else summary = "storm";
                    }
                    xSemaphoreTake(state_lock, portMAX_DELAY);
                    snprintf(weather_line, sizeof(weather_line), "%.0fF %s", temp->valuedouble, summary);
                    xSemaphoreGive(state_lock);
                }
                cJSON_Delete(root);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(WEATHER_REFRESH_MS));
    }
}

static bool query_has(const char *query, const char *key) {
    char needle[20];
    snprintf(needle, sizeof(needle), "%s=on", key);
    return query && strstr(query, needle);
}

static esp_err_t web_root(httpd_req_t *req) {
    if (req->method == HTTP_POST) {
        char query[128] = {0};
        int len = httpd_req_recv(req, query, sizeof(query) - 1);
        if (len > 0) {
            query[len] = '\0';
            xSemaphoreTake(state_lock, portMAX_DELAY);
            cfg.show_time = query_has(query, "time");
            cfg.show_weather = query_has(query, "weather");
            cfg.show_wifi = query_has(query, "wifi");
            cfg.show_ip = query_has(query, "ip");
            config_save();
            xSemaphoreGive(state_lock);
        }
        httpd_resp_set_status(req, "303 See Other");
        httpd_resp_set_hdr(req, "Location", "/");
        return httpd_resp_send(req, NULL, 0);
    }

    display_config_t local_cfg;
    char local_ssid[33], local_ip[16], local_place[40], local_weather[32];
    xSemaphoreTake(state_lock, portMAX_DELAY);
    local_cfg = cfg;
    strlcpy(local_ssid, sta_ssid, sizeof(local_ssid));
    strlcpy(local_ip, sta_ip, sizeof(local_ip));
    strlcpy(local_place, place, sizeof(local_place));
    strlcpy(local_weather, weather_line, sizeof(local_weather));
    xSemaphoreGive(state_lock);

    char html[2200];
    snprintf(html, sizeof(html),
             "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
             "<title>C3 Display</title><style>"
             "body{font-family:system-ui;margin:24px;max-width:520px;background:#101820;color:#f4f7f8}"
             "form{display:grid;gap:14px}label{display:flex;gap:10px;align-items:center;font-size:20px}"
             "button{font-size:18px;padding:12px;border:0;border-radius:6px;background:#34c759;color:#07120b}"
             ".box{border:1px solid #3a4a52;border-radius:8px;padding:16px;margin:18px 0;background:#17242d}"
             "small{color:#b8c7cf}</style><h1>C3 Display</h1>"
             "<div class=box><p><b>Internet:</b> %s</p><p><b>IP:</b> %s</p><p><b>Place:</b> %s</p><p><b>Weather:</b> %s</p>"
             "<small>Connect to WiFi AP C3 and open http://192.168.4.1</small></div>"
             "<form method=post>"
             "<label><input type=checkbox name=time %s> Time of day</label>"
             "<label><input type=checkbox name=weather %s> Weather</label>"
             "<label><input type=checkbox name=wifi %s> WiFi name</label>"
             "<label><input type=checkbox name=ip %s> IP address</label>"
             "<button>Save display rotation</button></form>",
             local_ssid, local_ip, local_place, local_weather,
             local_cfg.show_time ? "checked" : "",
             local_cfg.show_weather ? "checked" : "",
             local_cfg.show_wifi ? "checked" : "",
             local_cfg.show_ip ? "checked" : "");

    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, html);
}

static esp_err_t web_404(httpd_req_t *req, httpd_err_code_t err) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

static void web_init(void) {
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.stack_size = 4096;
    ESP_ERROR_CHECK(httpd_start(&web_server, &http_cfg));
    httpd_register_err_handler(web_server, HTTPD_404_NOT_FOUND, web_404);
    httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = web_root,
    };
    httpd_register_uri_handler(web_server, &root);
    root.method = HTTP_POST;
    httpd_register_uri_handler(web_server, &root);
}

static void print_centered(int row, const char *text) {
    int len = strlen(text);
    int col = len < 12 ? (12 - len) / 2 : 0;
    oled_print(col, row, text);
}

static void show_frame(const char *title, const char *line1, const char *line2) {
    if (oled_lock) {
        xSemaphoreTake(oled_lock, portMAX_DELAY);
    }
    oled_clear();
    print_centered(0, title);
    oled_print(0, 1, "------------");
    oled_print(0, 2, line1);
    oled_print(0, 3, line2);
    oled_flush();
    if (oled_lock) {
        xSemaphoreGive(oled_lock);
    }
}

static void display_task(void *pv) {
    xEventGroupWaitBits(wifi_events, AP_STARTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    int frame = 0;
    while (1) {
        display_config_t local_cfg;
        char local_ssid[33], local_ip[16], local_place[40], local_weather[32];
        xSemaphoreTake(state_lock, portMAX_DELAY);
        local_cfg = cfg;
        strlcpy(local_ssid, sta_ssid, sizeof(local_ssid));
        strlcpy(local_ip, sta_ip, sizeof(local_ip));
        strlcpy(local_place, place, sizeof(local_place));
        strlcpy(local_weather, weather_line, sizeof(local_weather));
        xSemaphoreGive(state_lock);

        bool shown = false;
        for (int tries = 0; tries < 4 && !shown; tries++) {
            int slot = frame++ % 4;
            if (slot == 0 && local_cfg.show_time) {
                time_t now = time(NULL);
                struct tm tm_now;
                char tbuf[13] = "--:--";
                char dbuf[13] = "";
                localtime_r(&now, &tm_now);
                if (tm_now.tm_year > 120) {
                    strftime(tbuf, sizeof(tbuf), "%I:%M %p", &tm_now);
                    strftime(dbuf, sizeof(dbuf), "%b %d", &tm_now);
                }
                show_frame("TIME", tbuf, dbuf);
                shown = true;
            } else if (slot == 1 && local_cfg.show_weather) {
                show_frame("WEATHER", local_weather, local_place);
                shown = true;
            } else if (slot == 2 && local_cfg.show_wifi) {
                show_frame("WIFI", local_ssid, "AP: C3");
                shown = true;
            } else if (slot == 3 && local_cfg.show_ip) {
                show_frame("IP", local_ip, "192.168.4.1");
                shown = true;
            }
        }
        if (!shown) {
            show_frame("C3", "web setup", "192.168.4.1");
        }
        vTaskDelay(pdMS_TO_TICKS(DISPLAY_INTERVAL_MS));
    }
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    state_lock = xSemaphoreCreateMutex();
    oled_lock = xSemaphoreCreateMutex();
    config_load();
    oled_init();
    show_frame("BOOT", "starting", "wifi");
    wifi_init();
    web_init();
    xTaskCreate(wifi_reconnect_task, "wifi_reconnect", 4096, NULL, 5, &wifi_reconnect_task_handle);
    xTaskNotifyGive(wifi_reconnect_task_handle);
    xTaskCreate(weather_task, "weather", 6144, NULL, 4, NULL);
    xTaskCreate(display_task, "display", 4096, NULL, 3, NULL);
}
