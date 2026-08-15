idf_component_register(
    SRCS "main.c" "oled.c" "dns_server.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_http_server esp_http_client esp_netif esp_event nvs_flash json lwip
)
