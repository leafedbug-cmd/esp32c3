# ESP32-C3 BLE Scanner and Information Portal

Two ESP32-C3 firmware variants: a BLE scanner with OLED/UART output and a captive-portal information display with Wi-Fi, time, weather, and OLED status.

## Find this repo again

Search for `BLE SCAN`, `c3-info`, `AP_SSID C3`, `dns_server`, or `esp32c3v2`.

See [Repository identity and recovery details](docs/REPOSITORY-IDENTITY.md).

## Credentials

Copy `esp32c3v2/src/wifi_credentials.example.h` to `wifi_credentials.h` and enter local network values. The real credentials file is ignored by Git.

## Build

```bash
idf.py build
pio run -d esp32c3v2
```
