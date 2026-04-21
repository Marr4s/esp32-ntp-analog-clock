#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_log.h"
#include "ssd1306.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_sntp.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "nvs_flash.h"

#define BLINK_GPIO GPIO_NUM_25 // The built-in LED pin
#define I2C_SDA GPIO_NUM_4
#define I2C_SCL GPIO_NUM_15
#define OLED_RESET GPIO_NUM_16

void draw_wifi_bars(SSD1306_t *dev, int rssi);
int get_wifi_rssi(const char* target_ssid);
void wifi_connect();
void init_sntp();
void wifi_scan_task(void *pvParameters);
static void event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
void setup_web_server();

static int global_rssi = -100; // Initialize with "No Signal" value
static char assigned_ip[16] = "0.0.0.0";

void app_main(void) {
  // 1. Reset OLED
  gpio_reset_pin(OLED_RESET);
  gpio_set_direction(OLED_RESET, GPIO_MODE_OUTPUT);
  gpio_set_level(OLED_RESET, 0); // Hold reset low
  vTaskDelay(100 / portTICK_PERIOD_MS); // Short delay
  gpio_set_level(OLED_RESET, 1); // Release reset

  // 2. Initialize I2C for OLED
  SSD1306_t dev;
  i2c_master_init(&dev, I2C_SDA, I2C_SCL, OLED_RESET);
  ssd1306_init(&dev, 128, 64); // Initialize OLED with
  ssd1306_clear_screen(&dev, false); // Clear the screen
  ssd1306_contrast(&dev, 0xFF); // Set maximum contrast

  // 3. Reset and set the GPIO direction
  gpio_reset_pin(BLINK_GPIO);
  gpio_set_direction(BLINK_GPIO, GPIO_MODE_OUTPUT);

  // 4. Initialize NVS (Required for Wi-Fi)
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  xTaskCreatePinnedToCore(wifi_scan_task, "wifi_scan_task", 4096, NULL, 1, NULL, 0);

  // Initialize Network Interface and Event Loop
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  // Initialize Wi-Fi with default config
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());
  ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

  // 5. Connect to Wi-Fi
  wifi_connect();
  init_sntp();
  setup_web_server();

  // led_state now static for web control
  time_t now;
  struct tm timeinfo;
  char time_output[16];

  // Only display static content once
  char title[17] = "WIFI KIT 32";
  char ip_display[25];
  snprintf(ip_display, sizeof(ip_display), "%-16s", assigned_ip);
  ssd1306_display_text(&dev, 0, title, strlen(title), false);
  ssd1306_display_text(&dev, 6, ip_display, strlen(ip_display), false);

  while (1) {
    char rssi_str[16];
    sprintf(rssi_str, "RSSI: %d dBm", global_rssi);

    // Get current time
    time(&now);
    localtime_r(&now, &timeinfo);
    strftime(time_output, sizeof(time_output), "%H:%M:%S", &timeinfo);

    // Pad text to 16 chars for flicker-free update
    char rssi_line[17];
    char time_line[17];
    snprintf(rssi_line, sizeof(rssi_line), "%-16s", rssi_str);
    snprintf(time_line, sizeof(time_line), "%-16s", time_output);

    ssd1306_display_text(&dev, 2, rssi_line, 16, false);
    ssd1306_display_text(&dev, 4, time_line, 16, false);
    draw_wifi_bars(&dev, global_rssi);
    ssd1306_show_buffer(&dev);

    vTaskDelay(1000 / portTICK_PERIOD_MS);
  }
}
// -------------------------------
// Helper functions

void draw_wifi_bars(SSD1306_t *dev, int rssi) {
  int x_start = 110;
  int y_bottom = 10;

  // Clear the bar area (4 bars, each 2px wide, up to 8px high)
  for (int i = 1; i <= 4; i++) {
    int bar_x1 = x_start + (i * 3);
    int bar_x2 = bar_x1 + 1;
    for (int h = 0; h < 8; h++) { // Max bar height is 8
      _ssd1306_pixel(dev, bar_x1, y_bottom - h, true);  // Set pixel to background (invert=true)
      _ssd1306_pixel(dev, bar_x2, y_bottom - h, true);
    }
  }

  int bars_to_draw = 0;
  if (rssi > -50) bars_to_draw = 4;
  else if (rssi > -70) bars_to_draw = 3;
  else if (rssi > -80) bars_to_draw = 2;
  else if (rssi > -95) bars_to_draw = 1;

  for (int i = 1; i <= 4; i++) {
    int height = i * 2;
    if (i <= bars_to_draw) {
      for (int h = 0; h < height; h++) {
        _ssd1306_pixel(dev, x_start + (i * 3), y_bottom - h, false);
        _ssd1306_pixel(dev, x_start + (i * 3) + 1, y_bottom - h, false);
      }
    }
  }
}

void wifi_scan_task(void *pvParameters) {
  while (1) {
    global_rssi = get_wifi_rssi("");
    vTaskDelay(2000 / portTICK_PERIOD_MS); // Update every 2 seconds
  }
}

int get_wifi_rssi(const char* target_ssid) {
  wifi_scan_config_t scan_config = {
    .ssid = (uint8_t *)target_ssid,
    .show_hidden = true
  };

  // Start a blocking scan
  esp_wifi_scan_start(&scan_config, true);

  uint16_t ap_count = 1;
  wifi_ap_record_t ap_info;

  // Get the info for the found AP
  if (esp_wifi_scan_get_ap_records(&ap_count, &ap_info) == ESP_OK && ap_count > 0) {
    return ap_info.rssi;
  }
  return -100; // Return "No Signal" value if not found
}

void wifi_connect() {
  wifi_config_t wifi_config = {
    .sta = {
      .ssid = WIFI_SSID,
      .password = WIFI_PASSWORD,
    },
  };
  esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
  esp_wifi_connect();

  // Give it a few seconds to connect
  ESP_LOGI("WIFI", "Connecting...");
  vTaskDelay(pdMS_TO_TICKS(5000));
}

void init_sntp() {
  ESP_LOGI("SNTP", "Initializing SNTP");
  esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
  esp_sntp_setservername(0, "pool.ntp.org"); // Standard NTP server
  esp_sntp_init();

  // Set timezone (e.g., Central European Time)
  // Find your string here: https://github.com/nayarsystems/posix_tz_db/blob/master/zones.csv
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
  tzset();
}

static void event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
  if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
    snprintf(assigned_ip, sizeof(assigned_ip), IPSTR, IP2STR(&event->ip_info.ip));
    ESP_LOGI("EVENT", "Got IP: %s", assigned_ip);
  }
}

void setup_web_server() {
  // --- Web page handler ---
  esp_err_t index_get_handler(httpd_req_t *req) {
    const char *html =
      "<!DOCTYPE html>"
      "<html><head><title>ESP32 LED Control 2</title></head>"
      "<body>"
      "<h2>LED Control</h2>"
      "<button id='ledBtn'>Toggle LED</button>"
      "<script>"
      "let state = false;"
      "document.getElementById('ledBtn').onclick = function() {"
      "  state = !state;"
      "  fetch('/led', {method:'POST', body: state ? 'on' : 'off'}).then(r => r.text()).then(txt => {"
      "    document.getElementById('ledBtn').innerText = txt.includes('ON') ? 'Turn LED Off' : 'Turn LED On';"
      "  });"
      "};"
      "</script>"
      "</body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  static int led_state = 0;
  esp_err_t rssi_get_handler(httpd_req_t *req) {
    char resp[32];
    snprintf(resp, sizeof(resp), "%d\n", global_rssi);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  esp_err_t led_post_handler(httpd_req_t *req) {
    char buf[8];
    int ret = httpd_req_recv(req, buf, sizeof(buf)-1);
    if (ret > 0) {
      buf[ret] = '\0';
      if (strcmp(buf, "on") == 0) {
        led_state = 1;
        gpio_set_level(BLINK_GPIO, led_state);
        httpd_resp_send(req, "LED ON\n", HTTPD_RESP_USE_STRLEN);
      } else if (strcmp(buf, "off") == 0) {
        led_state = 0;
        gpio_set_level(BLINK_GPIO, led_state);
        httpd_resp_send(req, "LED OFF\n", HTTPD_RESP_USE_STRLEN);
      } else {
        httpd_resp_send(req, "Invalid\n", HTTPD_RESP_USE_STRLEN);
      }
    } else {
      httpd_resp_send(req, "Error\n", HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
  }

  httpd_uri_t rssi_uri = {
    .uri = "/rssi",
    .method = HTTP_GET,
    .handler = rssi_get_handler,
    .user_ctx = NULL
  };

  httpd_uri_t led_uri = {
    .uri = "/led",
    .method = HTTP_POST,
    .handler = led_post_handler,
    .user_ctx = NULL
  };

  httpd_uri_t index_uri = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = index_get_handler,
    .user_ctx = NULL
  };

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  httpd_handle_t server = NULL;
  if (httpd_start(&server, &config) == ESP_OK) {
    httpd_register_uri_handler(server, &index_uri);
    httpd_register_uri_handler(server, &rssi_uri);
    httpd_register_uri_handler(server, &led_uri);
  }
}