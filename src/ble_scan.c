#include "ble_scan.h"
#include "uart_comm.h"
#include "led.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/util/util.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>

// --- Lost-tracker detection, ported from the WROOM-32UE Find My scanner ---
// (~/GitHub/esp32wroom32ue-lonelybinary). Same two families:
//   AIRTAG — Apple Find My "Offline Finding" (proprietary format)
//   DULT   — the open "Detecting Unwanted Location Trackers" standard
//            (eufy SmartTrack etc). Per the published IETF draft.
// This scanner only flags trackers (JSON field + LED flash) — it doesn't
// connect and trigger sound like the WROOM version does.

typedef enum { TRACKER_NONE, TRACKER_AIRTAG, TRACKER_DULT } tracker_type_t;

static const uint16_t APPLE_COMPANY_ID = 0x004C;
static const uint8_t OFFLINE_FINDING_TYPE = 0x12;
static const uint8_t AIRTAG_STATUS_MAINTAINED_BIT = 0x10;

static const uint16_t DULT_SERVICE_DATA_UUID = 0xFCB2;

static const char *trackerName(tracker_type_t t) {
  switch (t) {
    case TRACKER_AIRTAG: return "airtag";
    case TRACKER_DULT: return "dult";
    default: return NULL;
  }
}

#define TRACKER_LED_FLASH_MS 150

static const char *TAG = "ble_scan";

static volatile uint32_t s_count = 0;
static volatile uint32_t s_trackerCount = 0;
static volatile uint32_t s_lastTrackerTick = 0;
static volatile bool     s_hasTracker = false;
static volatile tracker_type_t s_lastTrackerType = TRACKER_NONE;

// ---- Simple MAC dedup (3-second TTL, 256-bucket hash) -------------------

#define DEDUP_TTL_MS 3000

typedef struct {
    uint8_t  mac[6];
    uint32_t last_ms;
} dedup_entry_t;

static dedup_entry_t s_dedup[256];

static bool dedup_check_and_update(const uint8_t *mac) {
    uint8_t idx = mac[5] ^ mac[4] ^ mac[3];
    dedup_entry_t *e = &s_dedup[idx];
    uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;

    if (memcmp(e->mac, mac, 6) == 0 && (now - e->last_ms) < DEDUP_TTL_MS) {
        return false; // skip — seen recently
    }
    memcpy(e->mac, mac, 6);
    e->last_ms = now;
    return true;
}

// ---- Advertisement data parser ------------------------------------------

static void parse_adv(const uint8_t *data, uint8_t data_len,
                      char *name, int name_sz,
                      uint16_t *company_id, bool *has_company,
                      tracker_type_t *tracker, bool *tracker_maintained) {
    *tracker = TRACKER_NONE;
    int i = 0;
    while (i < data_len) {
        uint8_t el_len = data[i++];
        if (el_len == 0 || i + el_len > data_len) break;

        uint8_t el_type     = data[i];
        const uint8_t *el_d = data + i + 1;
        int el_dlen         = el_len - 1;

        switch (el_type) {
        case 0x08: // Shortened Local Name
        case 0x09: // Complete Local Name
            if (el_dlen > 0 && name[0] == '\0') {
                int n = el_dlen < name_sz - 1 ? el_dlen : name_sz - 1;
                memcpy(name, el_d, n);
                name[n] = '\0';
                // sanitize: keep printable ASCII only
                for (int j = 0; j < n; j++) {
                    if ((uint8_t)name[j] < 0x20 || (uint8_t)name[j] > 0x7E)
                        name[j] = '?';
                    // escape JSON special chars
                    if (name[j] == '"' || name[j] == '\\')
                        name[j] = '?';
                }
            }
            break;
        case 0xFF: // Manufacturer Specific Data
            if (el_dlen >= 2 && !(*has_company)) {
                *company_id = (uint16_t)(el_d[0] | (el_d[1] << 8));
                *has_company = true;
            }
            // Apple Find My "Offline Finding": company 0x004C, type byte 0x12,
            // status byte at offset 4. Bit position is a working assumption
            // (varies by firmware) per the WROOM scanner's own notes.
            if (el_dlen >= 5 && el_d[0] == 0x4C && el_d[1] == 0x00 && el_d[2] == OFFLINE_FINDING_TYPE) {
                *tracker = TRACKER_AIRTAG;
                *tracker_maintained = (el_d[4] & AIRTAG_STATUS_MAINTAINED_BIT) == 0;
            }
            break;
        case 0x16: { // Service Data - 16 bit UUID (DULT: UUID 0xFCB2)
            if (el_dlen >= 4) {
                uint16_t uuid16 = (uint16_t)(el_d[0] | (el_d[1] << 8));
                if (uuid16 == DULT_SERVICE_DATA_UUID) {
                    // payload after the UUID is [Network ID][status]; bit0 = near-owner
                    uint8_t status = el_d[3];
                    *tracker = TRACKER_DULT;
                    *tracker_maintained = (status & 0x01) != 0;
                }
            }
            break;
        }
        }
        i += el_len;
    }
}

// ---- GAP event handler --------------------------------------------------

static void start_scan(void); // forward declaration

static int gap_event_cb(struct ble_gap_event *event, void *arg) {
    if (event->type != BLE_GAP_EVENT_DISC) {
        if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
            start_scan();
        }
        return 0;
    }

    const struct ble_gap_disc_desc *disc = &event->disc;

    // Skip raw data-only payloads with nothing useful (len 0)
    if (disc->length_data == 0 && disc->event_type == BLE_HCI_ADV_TYPE_ADV_SCAN_IND) {
        return 0;
    }

    char     name[33] = "";
    uint16_t company_id = 0;
    bool     has_company = false;
    tracker_type_t tracker = TRACKER_NONE;
    bool     tracker_maintained = false;
    parse_adv(disc->data, disc->length_data, name, sizeof(name),
              &company_id, &has_company, &tracker, &tracker_maintained);

    const uint8_t *v = disc->addr.val; // stored LSB first
    // If packet has a name or tracker, don't drop it on short dedup
    bool has_important_data = (name[0] != '\0') || (tracker != TRACKER_NONE);
    if (!has_important_data && !dedup_check_and_update(v)) return 0;

    char addr[18];
    snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X",
             v[5], v[4], v[3], v[2], v[1], v[0]);

    if (tracker != TRACKER_NONE) {
        led_flash(TRACKER_LED_FLASH_MS);
        s_trackerCount++;
        s_lastTrackerTick = xTaskGetTickCount();
        s_hasTracker = true;
        s_lastTrackerType = tracker;
    }

    char json[256];
    int n = snprintf(json, sizeof(json),
                      "{\"board\":\"c3\",\"src\":\"ble\",\"addr\":\"%s\",\"rssi\":%d",
                      addr, (int)disc->rssi);
    if (name[0] != '\0') {
        n += snprintf(json + n, sizeof(json) - n, ",\"name\":\"%s\"", name);
    }
    if (has_company) {
        n += snprintf(json + n, sizeof(json) - n, ",\"company\":%u", (unsigned)company_id);
    }
    if (tracker != TRACKER_NONE) {
        n += snprintf(json + n, sizeof(json) - n, ",\"tracker\":\"%s\",\"maintained\":%s",
                      trackerName(tracker), tracker_maintained ? "true" : "false");
    }
    snprintf(json + n, sizeof(json) - n, "}\n");

    printf("%s", json);          // USB serial (debug)
    uart_comm_send(json);        // UART1 -> WROOM slave

    s_count++;
    return 0;
}

// ---- NimBLE host task + sync --------------------------------------------

static volatile bool s_synced = false;

static void ble_host_task(void *param) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void start_scan(void) {
    uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }
    struct ble_gap_disc_params p = {
        .passive           = 0,  // Active scan: requests scan response packets containing device names!
        .filter_duplicates = 0,
        .itvl              = 32, // 20ms interval
        .window            = 16, // 10ms window (50% duty cycle)
        .filter_policy     = 0,
        .limited           = 0,
    };
    rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_disc failed: %d — retrying in 2s", rc);
        vTaskDelay(pdMS_TO_TICKS(2000));
        start_scan();
    } else {
        s_synced = true;
        ESP_LOGI(TAG, "active scan started with addr_type=%u", (unsigned)own_addr_type);
    }
}

static void on_sync(void) {
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_hs_util_ensure_addr failed: %d", rc);
    }
    start_scan();
}

static void on_reset(int reason) {
    s_synced = false;
    ESP_LOGW(TAG, "BLE reset: %d", reason);
}

void ble_scan_init(void) {
    nimble_port_init();
    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    nimble_port_freertos_init(ble_host_task);
    ESP_LOGI(TAG, "BLE stack started");
}

uint32_t ble_scan_get_count(void) {
    return s_count;
}

uint32_t ble_scan_get_tracker_count(void) {
    return s_trackerCount;
}

uint32_t ble_scan_get_last_tracker_age_ms(void) {
    if (!s_hasTracker) return UINT32_MAX;
    uint32_t now = xTaskGetTickCount();
    return (now - s_lastTrackerTick) * portTICK_PERIOD_MS;
}

int ble_scan_get_last_tracker_type(void) {
    return (int)s_lastTrackerType;
}
