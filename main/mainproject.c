#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_http_client.h"
#include "esp_spiffs.h"
#include "esp_netif.h"
#include "driver/uart.h"

#define WIFI_SSID "Air"
#define WIFI_PASS "air12345"
#define FILE_PATH "/spiffs/downloaded_file.txt"

static const char *TAG = "FILE_DOWNLOADER";

/* -------------------- Helpers -------------------- */

/**
 * Read a line from UART with live echo.
 * - buf: buffer to store the line (null-terminated)
 * - max_len: buffer length
 * - timeout_ticks: total timeout in ticks (use pdMS_TO_TICKS(ms))
 * Returns number of bytes stored (excluding terminating NUL).
 *
 * This function echoes each received character immediately so the user
 * sees what they type. It stops when CR or LF is received or when the
 * timeout elapses.
 */
static int uart_readline_echo(char *buf, size_t max_len, TickType_t timeout_ticks)
{
    size_t idx = 0;
    TickType_t start = xTaskGetTickCount();
    uint8_t ch;

    while (1) {
        /* read one byte at a time with a small per-read timeout to remain responsive */
        int r = uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(200));
        if (r > 0) {
            /* echo it back immediately */
            uart_write_bytes(UART_NUM_0, (const char *)&ch, 1);

            /* stop on CR or LF */
            if (ch == '\r' || ch == '\n') {
                break;
            }

            /* append to buffer if space */
            if (idx < max_len - 1) {
                buf[idx++] = (char)ch;
            }
            /* else: discard extra chars if buffer full */
        }

        /* check overall timeout */
        if ((xTaskGetTickCount() - start) >= timeout_ticks) {
            break;
        }
    }

    buf[idx] = '\0';

    /* Clear any extra newline left in UART RX buffer (e.g., LF after CR) */
    // Try to read one more byte non-blocking and discard if it's LF
    int r = uart_read_bytes(UART_NUM_0, &ch, 1, 0);
    if (r > 0 && ch != '\n') {
        // If it wasn't a newline, put it back? (can't un-read). Usually it's '\n' so fine.
    }

    return (int)idx;
}

/* -------------------- WiFi & SPIFFS -------------------- */

static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
        ESP_LOGI(TAG, "Retrying WiFi connection...");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Connected to WiFi, IP: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

void wifi_init(void) {
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &instance_any_id);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &instance_got_ip);
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS
        },
    };
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();
}

void spiffs_init(void) {
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = NULL,
        .max_files = 5,
        .format_if_mount_failed = true
    };
    esp_vfs_spiffs_register(&conf);
    size_t total = 0, used = 0;
    esp_spiffs_info(NULL, &total, &used);
    ESP_LOGI(TAG, "SPIFFS Total: %d, Used: %d", total, used);
}

/* -------------------- URL helpers & downloader -------------------- */

void sanitize_url(char *url, size_t max_len) {
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        ESP_LOGW(TAG, "URL missing scheme, prepending 'http://'");
        char temp[256];
        snprintf(temp, sizeof(temp), "http://%s", url);
        strncpy(url, temp, max_len - 1);
        url[max_len - 1] = '\0';
    }
}

void download_file(const char *file_url) {
    esp_http_client_config_t config = {
        .url = file_url,
        .timeout_ms = 10000,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to init HTTP client");
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return;
    }

    int content_length = esp_http_client_fetch_headers(client);
    ESP_LOGI(TAG, "HTTP Status = %d, Content-Length = %d",
             esp_http_client_get_status_code(client), content_length);

    FILE *f = fopen(FILE_PATH, "w");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open file for writing");
        esp_http_client_cleanup(client);
        return;
    }

    char buffer[512];
    int total_read = 0;
    int read_len = 0;

    TickType_t start_tick = xTaskGetTickCount();

    while ((read_len = esp_http_client_read(client, buffer, sizeof(buffer))) > 0) {
        TickType_t write_start = xTaskGetTickCount();
        size_t written = fwrite(buffer, 1, read_len, f);
        TickType_t write_end = xTaskGetTickCount();

        total_read += read_len;

        TickType_t elapsed = xTaskGetTickCount() - start_tick;
        float download_speed = (elapsed > 0) ? (total_read / 1024.0f) / (elapsed / (float)configTICK_RATE_HZ) : 0.0f;
        float percent = (content_length > 0) ? (total_read * 100.0f / content_length) : 0.0f;

        float write_time_s = (write_end - write_start) / (float)configTICK_RATE_HZ;
        float write_speed = (write_time_s > 0) ? (written / 1024.0f) / write_time_s : 0.0f;

        ESP_LOGI(TAG, "Downloaded: %d bytes (%.2f%%), Download Speed: %.2f kB/s, Write Speed: %.2f kB/s",
                 total_read, percent, download_speed, write_speed);
    }

    fclose(f);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "File download complete: %s", FILE_PATH);
}

void read_file(void) {
    FILE *f = fopen(FILE_PATH, "r");
    if (!f) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        return;
    }

    ESP_LOGI(TAG, "Reading file contents:");
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        printf("%s", line);
    }
    fclose(f);
    ESP_LOGI(TAG, "File read complete");
}

/* -------------------- app_main -------------------- */

void app_main(void) {
    nvs_flash_init();
    wifi_init();
    spiffs_init();

    vTaskDelay(pdMS_TO_TICKS(5000));  // Give WiFi some time to come up

    // UART config for input (we use UART0 which is also used by logs)
    uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE
    };
    uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0);
    uart_param_config(UART_NUM_0, &uart_config);

    char url[256];

    // Print prompt (logs may still appear; we'll reduce verbosity next)
    printf("\nEnter the file URL (max 255 chars): ");
    fflush(stdout);

    // Temporarily suppress verbose logs so the prompt/input isn't interrupted by INFO logs
    esp_log_level_set("*", ESP_LOG_WARN);

    // Read line with live echo; 15 second timeout
    int len = uart_readline_echo(url, sizeof(url), pdMS_TO_TICKS(15000));

    // Restore default logging level (INFO) so your app logs come back
    esp_log_level_set("*", ESP_LOG_INFO);

    if (len > 0) {
        // Trim any trailing CR/LF just in case (should already be removed)
        char *newline = strpbrk(url, "\r\n");
        if (newline) *newline = '\0';

        sanitize_url(url, sizeof(url));
        ESP_LOGI(TAG, "Final URL to use: %s", url);

        download_file(url);
        read_file();
    } else {
        ESP_LOGE(TAG, "No URL entered (timeout or empty). Exiting...");
    }
}
