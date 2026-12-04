# Repository Identity

- Canonical name: ESP32-C3 BLE Scanner and Information Portal
- Purpose: ESP-IDF/PlatformIO ESP32-C3 scanner, OLED, UART, captive portal, and network information firmware.
- Remote: `leafedbug-cmd/esp32c3`
- Required base branch: `master`; recovery branch: `agent/add-esp32c3-v2`
- Recovery commit: `c40fa10` (`Add second ESP32-C3 firmware variant`)
- Aliases: `esp32c3`, `esp32c3v2`, `c3-info`.
- Entry points: `src/main.c`, `esp32c3v2/src/main.c`
- Manifests/config: `CMakeLists.txt`, `platformio.ini`, `esp32c3v2/platformio.ini`, `sdkconfig.defaults`
- Build: `idf.py build`; `pio run -d esp32c3v2`
- Generated artifacts: `build/` and `.pio/build/`; do not version.
- Credentials: `esp32c3v2/src/wifi_credentials.h`; ignored. Template: `wifi_credentials.example.h`.

Search terms: esp32c3 esp32c3v2 c3-info BLE SCAN AP_SSID C3 dns_server oled uart_comm.
