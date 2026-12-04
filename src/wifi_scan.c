#include "wifi_scan.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "uart_comm.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "wifi_scan";

static const uint8_t CHANNELS[] = {1, 6, 11, 2, 3, 4, 5, 7, 8, 9, 10, 12, 13};
static const size_t NUM_CHANNELS = sizeof(CHANNELS) / sizeof(CHANNELS[0]);
static volatile size_t s_channel_idx = 0;
static volatile uint8_t s_cur_channel = 1;

static volatile uint32_t s_ap_count = 0;
static volatile uint32_t s_probe_count = 0;

// Subtypes
#define SUBTYPE_ASSOC_REQ  0x00
#define SUBTYPE_ASSOC_RESP 0x01
#define SUBTYPE_PROBE_REQ  0x04
#define SUBTYPE_PROBE_RESP 0x05
#define SUBTYPE_BEACON     0x08
#define SUBTYPE_DISASSOC   0x0A
#define SUBTYPE_AUTH       0x0B
#define SUBTYPE_DEAUTH     0x0C

struct __attribute__((packed)) mgmt_header {
    uint16_t frame_control;
    uint16_t duration;
    uint8_t  addr1[6];  // receiver / destination
    uint8_t  addr2[6];  // transmitter / source
    uint8_t  addr3[6];  // BSSID
    uint16_t seq_ctrl;
};

// Rate-limiting dedup: 256 hash buckets, 8s TTL
typedef struct {
    uint8_t  mac[6];
    uint32_t last_ms;
} wifi_dedup_t;

static wifi_dedup_t s_bssid_dedup[256];
static wifi_dedup_t s_probe_dedup[256];

static bool should_report_bssid(const uint8_t *mac) {
    uint8_t idx = mac[5] ^ mac[4] ^ mac[3];
    wifi_dedup_t *e = &s_bssid_dedup[idx];
    uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
    if (memcmp(e->mac, mac, 6) == 0 && (now - e->last_ms) < 10000) {
        return false;
    }
    memcpy(e->mac, mac, 6);
    e->last_ms = now;
    return true;
}

static bool should_report_probe(const uint8_t *mac) {
    uint8_t idx = mac[5] ^ mac[4] ^ mac[3];
    wifi_dedup_t *e = &s_probe_dedup[idx];
    uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
    if (memcmp(e->mac, mac, 6) == 0 && (now - e->last_ms) < 5000) {
        return false;
    }
    memcpy(e->mac, mac, 6);
    e->last_ms = now;
    return true;
}

static void mac_to_str(const uint8_t *mac, char *out) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void sanitize_str(char *s) {
    for (int i = 0; s[i]; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') {
            s[i] = '?';
        }
    }
}

static void promiscuous_rx_cb(void *buf, wifi_promiscuous_pkt_type_t type) {
    if (type != WIFI_PKT_MGMT) return;

    const wifi_promiscuous_pkt_t *pkt = (const wifi_promiscuous_pkt_t *)buf;
    if (pkt->rx_ctrl.sig_len < sizeof(struct mgmt_header)) return;

    const struct mgmt_header *hdr = (const struct mgmt_header *)pkt->payload;
    uint8_t frame_type = (hdr->frame_control >> 2) & 0x03;
    if (frame_type != 0) return; // Management frames only

    uint8_t subtype = (hdr->frame_control >> 4) & 0x0F;
    int rssi = pkt->rx_ctrl.rssi;
    int ch = pkt->rx_ctrl.channel ? pkt->rx_ctrl.channel : s_cur_channel;

    char src_mac[18], dst_mac[18], bssid[18];
    mac_to_str(hdr->addr2, src_mac);
    mac_to_str(hdr->addr1, dst_mac);
    mac_to_str(hdr->addr3, bssid);

    char ssid[33] = "";

    if (subtype == SUBTYPE_BEACON || subtype == SUBTYPE_PROBE_RESP) {
        if (!should_report_bssid(hdr->addr3)) return;

        // Parse SSID tag (starts after 12-byte fixed param header)
        int tag_offset = sizeof(struct mgmt_header) + 12;
        int payload_len = pkt->rx_ctrl.sig_len;
        if (tag_offset + 2 <= payload_len) {
            const uint8_t *tags = pkt->payload + tag_offset;
            if (tags[0] == 0) { // Tag 0 = SSID
                uint8_t len = tags[1];
                if (len > 32) len = 32;
                if (tag_offset + 2 + len <= payload_len) {
                    memcpy(ssid, &tags[2], len);
                    ssid[len] = '\0';
                    sanitize_str(ssid);
                }
            }
        }

        s_ap_count++;
        char json[220];
        snprintf(json, sizeof(json),
                 "{\"board\":\"c3\",\"src\":\"wifi\",\"subtype\":\"beacon\",\"ch\":%d,\"rssi\":%d,\"bssid\":\"%s\",\"ssid\":\"%s\"}\n",
                 ch, rssi, bssid, ssid);
        printf("%s", json);
        uart_comm_send(json);

    } else if (subtype == SUBTYPE_PROBE_REQ) {
        if (!should_report_probe(hdr->addr2)) return;

        // Probe requests have no fixed parameters — Tag 0 starts immediately after header
        int tag_offset = sizeof(struct mgmt_header);
        int payload_len = pkt->rx_ctrl.sig_len;
        if (tag_offset + 2 <= payload_len) {
            const uint8_t *tags = pkt->payload + tag_offset;
            if (tags[0] == 0) { // Tag 0 = SSID
                uint8_t len = tags[1];
                if (len > 32) len = 32;
                if (tag_offset + 2 + len <= payload_len) {
                    memcpy(ssid, &tags[2], len);
                    ssid[len] = '\0';
                    sanitize_str(ssid);
                }
            }
        }

        s_probe_count++;
        char json[220];
        snprintf(json, sizeof(json),
                 "{\"board\":\"c3\",\"src\":\"wifi\",\"subtype\":\"probe_req\",\"ch\":%d,\"rssi\":%d,\"mac\":\"%s\",\"ssid\":\"%s\"}\n",
                 ch, rssi, src_mac, ssid);
        printf("%s", json);
        uart_comm_send(json);

    } else if (subtype == SUBTYPE_DEAUTH || subtype == SUBTYPE_DISASSOC) {
        char json[220];
        snprintf(json, sizeof(json),
                 "{\"board\":\"c3\",\"src\":\"wifi\",\"subtype\":\"deauth\",\"ch\":%d,\"rssi\":%d,\"src\":\"%s\",\"dst\":\"%s\",\"bssid\":\"%s\"}\n",
                 ch, rssi, src_mac, dst_mac, bssid);
        printf("%s", json);
        uart_comm_send(json);
    }
}

static void channel_hop_task(void *pvParam) {
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(250));
        s_channel_idx = (s_channel_idx + 1) % NUM_CHANNELS;
        s_cur_channel = CHANNELS[s_channel_idx];
        esp_wifi_set_channel(s_cur_channel, WIFI_SECOND_CHAN_NONE);
    }
}

void wifi_scan_init(void) {
    esp_netif_init();
    esp_event_loop_create_default();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    wifi_promiscuous_filter_t filter = {
        .filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT
    };
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&filter));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(&promiscuous_rx_cb));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    ESP_ERROR_CHECK(esp_wifi_set_channel(CHANNELS[0], WIFI_SECOND_CHAN_NONE));

    xTaskCreate(channel_hop_task, "wifi_hop", 2048, NULL, 2, NULL);
    ESP_LOGI(TAG, "WiFi promiscuous sniffer initialized");
}

uint32_t wifi_scan_get_ap_count(void) {
    return s_ap_count;
}

uint32_t wifi_scan_get_probe_count(void) {
    return s_probe_count;
}

uint8_t wifi_scan_get_cur_channel(void) {
    return s_cur_channel;
}
