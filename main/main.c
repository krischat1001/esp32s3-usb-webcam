#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "usb_stream.h"

#define WIFI_SSID "LSKC1_new"
#define WIFI_PASS "mangoman"

static const char *TAG = "usb_webcam";
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

static SemaphoreHandle_t s_frame_sem = NULL;
static uint8_t *s_frame_buf = NULL;
static size_t s_frame_len = 0;
static size_t s_frame_buf_size = 100 * 1024;
static portMUX_TYPE s_frame_lock = portMUX_INITIALIZER_UNLOCKED;

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

static void camera_frame_cb(uvc_frame_t *frame, void *ptr)
{
    if (!frame || frame->data_bytes == 0 || frame->data_bytes > s_frame_buf_size) {
        return;
    }
    portENTER_CRITICAL(&s_frame_lock);
    memcpy(s_frame_buf, frame->data, frame->data_bytes);
    s_frame_len = frame->data_bytes;
    portEXIT_CRITICAL(&s_frame_lock);
    xSemaphoreGive(s_frame_sem);
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=frame");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    uint8_t *tx_buf = heap_caps_malloc(s_frame_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tx_buf) {
        return ESP_ERR_NO_MEM;
    }

    char part_buf[64];
    esp_err_t res = ESP_OK;

    while (true) {
        if (xSemaphoreTake(s_frame_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
            continue;
        }
        size_t len = 0;
        portENTER_CRITICAL(&s_frame_lock);
        len = s_frame_len;
        if (len > 0 && len <= s_frame_buf_size) {
            memcpy(tx_buf, s_frame_buf, len);
        } else {
            len = 0;
        }
        portEXIT_CRITICAL(&s_frame_lock);

        if (len == 0) {
            continue;
        }

        int hlen = snprintf(part_buf, sizeof(part_buf),
                            "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                            (unsigned int)len);
        res = httpd_resp_send_chunk(req, part_buf, hlen);
        if (res == ESP_OK) {
            res = httpd_resp_send_chunk(req, (const char *)tx_buf, len);
        }
        if (res == ESP_OK) {
            res = httpd_resp_send_chunk(req, "\r\n", 2);
        }
        if (res != ESP_OK) {
            break;
        }
    }

    free(tx_buf);
    return res;
}

#define LOG_BUF_SIZE 8192
static char s_log_buf[LOG_BUF_SIZE];
static size_t s_log_pos = 0;
static bool s_log_wrapped = false;
static portMUX_TYPE s_log_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig_vprintf = NULL;

static int log_vprintf(const char *fmt, va_list args)
{
    char tmp[256];
    va_list args_copy;
    va_copy(args_copy, args);
    int len = vsnprintf(tmp, sizeof(tmp), fmt, args_copy);
    va_end(args_copy);

    if (len > 0) {
        size_t copy_len = (size_t)len < sizeof(tmp) ? (size_t)len : sizeof(tmp) - 1;
        portENTER_CRITICAL(&s_log_lock);
        for (size_t i = 0; i < copy_len; i++) {
            s_log_buf[s_log_pos] = tmp[i];
            s_log_pos = (s_log_pos + 1) % LOG_BUF_SIZE;
            if (s_log_pos == 0) {
                s_log_wrapped = true;
            }
        }
        portEXIT_CRITICAL(&s_log_lock);
    }
    return s_orig_vprintf ? s_orig_vprintf(fmt, args) : vprintf(fmt, args);
}

static esp_err_t logs_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    char *out = malloc(LOG_BUF_SIZE + 1);
    if (!out) {
        return ESP_ERR_NO_MEM;
    }
    size_t total = 0;
    portENTER_CRITICAL(&s_log_lock);
    size_t pos = s_log_pos;
    if (s_log_wrapped) {
        memcpy(out, s_log_buf + pos, LOG_BUF_SIZE - pos);
        memcpy(out + (LOG_BUF_SIZE - pos), s_log_buf, pos);
        total = LOG_BUF_SIZE;
    } else {
        memcpy(out, s_log_buf, pos);
        total = pos;
    }
    portEXIT_CRITICAL(&s_log_lock);

    httpd_resp_send(req, out, total);
    free(out);
    return ESP_OK;
}

static esp_err_t ota_handler(httpd_req_t *req)
{
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (!update_partition) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle = 0;
    if (esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_begin failed");
        return ESP_FAIL;
    }

    char buf[1024];
    int remaining = req->content_len;
    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf, remaining < (int)sizeof(buf) ? remaining : (int)sizeof(buf));
        if (recv_len <= 0) {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Receive failed");
            return ESP_FAIL;
        }
        if (esp_ota_write(ota_handle, buf, recv_len) != ESP_OK) {
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_write failed");
            return ESP_FAIL;
        }
        remaining -= recv_len;
    }

    if (esp_ota_end(ota_handle) != ESP_OK || esp_ota_set_boot_partition(update_partition) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA finalize failed");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OTA OK, rebooting...\n");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static void start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t stream_uri = {
            .uri = "/stream",
            .method = HTTP_GET,
            .handler = stream_handler,
            .user_ctx = NULL
        };
        httpd_uri_t logs_uri = {
            .uri = "/logs",
            .method = HTTP_GET,
            .handler = logs_handler,
            .user_ctx = NULL
        };
        httpd_uri_t ota_uri = {
            .uri = "/ota",
            .method = HTTP_POST,
            .handler = ota_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &stream_uri);
        httpd_register_uri_handler(server, &logs_uri);
        httpd_register_uri_handler(server, &ota_uri);
        ESP_LOGI(TAG, "HTTP server started: /stream, /logs, /ota");
    }
}

void app_main(void)
{
    s_orig_vprintf = esp_log_set_vprintf(log_vprintf);
    ESP_ERROR_CHECK(nvs_flash_init());
    wifi_init_sta();

    s_frame_sem = xSemaphoreCreateBinary();
    s_frame_buf = heap_caps_malloc(s_frame_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(s_frame_buf != NULL);

    uint8_t *xfer_buffer_a = heap_caps_malloc(32 * 1024, MALLOC_CAP_DMA);
    uint8_t *xfer_buffer_b = heap_caps_malloc(32 * 1024, MALLOC_CAP_DMA);
    uint8_t *frame_buffer = heap_caps_malloc(s_frame_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    uvc_config_t uvc_config = {
        .frame_width = 640,
        .frame_height = 480,
        .frame_interval = FPS2INTERVAL(15),
        .xfer_buffer_size = 32 * 1024,
        .xfer_buffer_a = xfer_buffer_a,
        .xfer_buffer_b = xfer_buffer_b,
        .frame_buffer_size = s_frame_buf_size,
        .frame_buffer = frame_buffer,
        .frame_cb = &camera_frame_cb,
        .frame_cb_arg = NULL,
    };

    start_webserver();
    ESP_ERROR_CHECK(uvc_streaming_config(&uvc_config));
    ESP_ERROR_CHECK(usb_streaming_start());
}
