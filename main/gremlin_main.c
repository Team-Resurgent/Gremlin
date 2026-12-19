// Gremlin — ESP32-S3 WiFi-enabled USB keyboard + mouse.
//
// The native USB-OTG port plugs into any computer and enumerates as a standard
// HID keyboard + mouse (+ media keys). WiFi joins the LAN and serves a web UI
// (trackpad, keyboard, WebSocket + REST API) that drives them. Console/flash is
// on UART0. USB comes up first so the host enumerates against a quiet radio.
#include "esp_log.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "hid_dev.h"
#include "wifi_net.h"
#include "led_status.h"
#include "log_buf.h"

static const char *TAG = "gremlin";

void webui_start(void);
void ota_mark_valid(void);

// Physical BOOT button (GPIO0): phone-free WiFi setup.
//   * short press   -> WiFi setup (SoftAP "Gremlin-Setup"); LED breathes white.
//   * hold (>= 3 s) -> WPS: then press the router's WPS button; LED blinks white.
static void boot_button_task(void *arg) {
    (void)arg;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << GPIO_NUM_0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    int held = 0;
    bool long_fired = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (gpio_get_level(GPIO_NUM_0) == 0) {
            held++;
            if (held == 30 && !long_fired) {
                ESP_LOGI(TAG, "BOOT held 3s — starting WPS");
                wifi_net_start_wps();
                long_fired = true;
            }
        } else {
            if (held >= 1 && !long_fired) {
                ESP_LOGI(TAG, "BOOT short press — entering WiFi setup (SoftAP)");
                wifi_net_enter_setup();
            }
            held = 0;
            long_fired = false;
        }
    }
}

void app_main(void) {
    log_buf_init();      // mirror logs to the web UI (/api/log)
    ESP_LOGI(TAG, "boot: reset_reason=%d", (int)esp_reset_reason());
    ESP_LOGI(TAG, "Gremlin: web USB keyboard + mouse starting");

    const tusb_desc_device_t *dev; const uint8_t *cfg; const char **strs; int nstr;
    hid_get_descriptors(&dev, &cfg, &strs, &nstr);
    const tinyusb_config_t tusb_cfg = {
        .device_descriptor        = dev,
        .string_descriptor        = strs,
        .string_descriptor_count  = nstr,
        .configuration_descriptor = cfg,
        .external_phy             = false,
    };
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    hid_dev_start();
    ESP_LOGI(TAG, "USB device installed — waiting for the host to enumerate");

    for (int i = 0; i < 50 && !tud_mounted(); i++) vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "mounted=%d — starting WiFi", tud_mounted() ? 1 : 0);
    led_status_start();
    wifi_net_start();
    webui_start();
    xTaskCreate(boot_button_task, "bootbtn", 2560, NULL, tskIDLE_PRIORITY + 2, NULL);
    // Everything came up — confirm this image so the OTA bootloader keeps it.
    ota_mark_valid();

    for (uint32_t t = 0;; t++) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        char ip[16] = "-"; int rssi = 0;
        wifi_net_up(ip, &rssi);
        static const char *modes[] = { "sta", "setup", "wps" };
        ESP_LOGI(TAG, "HB t=%lus mnt=%d net=%s ip=%s rssi=%d reports=%lu dropped=%lu leds=%02x free=%u",
                 (unsigned long)(t * 5), tud_mounted() ? 1 : 0, modes[wifi_net_mode()],
                 ip, rssi, (unsigned long)g_hid_reports, (unsigned long)g_hid_dropped,
                 (unsigned)g_hid_leds, (unsigned)esp_get_free_heap_size());
    }
}
