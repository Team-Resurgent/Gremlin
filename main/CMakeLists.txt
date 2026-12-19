# Gremlin — USB HID (keyboard + mouse + consumer), WiFi station, web UI + WebSocket.
idf_component_register(
    SRCS "gremlin_main.c"
         "hid_dev.c"
         "log_buf.c"
         "wifi_net.c"
         "webui.c"
         "led_status.c"
         "ota.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html" "setup.html" "ota.html"
    PRIV_REQUIRES esp_wifi nvs_flash esp_netif esp_event esp_http_server
                  esp_hw_support esp_driver_gpio esp_timer wpa_supplicant
                  app_update
)
