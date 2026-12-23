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
        httpd_register_uri_handler(server, &stream_uri);
        ESP_LOGI(TAG, "HTTP MJPEG server started on /stream");
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    wifi_init_sta();

    s_frame_sem = xSemaphoreCreateBinary();
    s_frame_buf = heap_caps_malloc(s_frame_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(s_frame_buf != NULL);

    uint8_t *xfer_buffer_a = heap_caps_malloc(55 * 1024, MALLOC_CAP_DMA);
    uint8_t *xfer_buffer_b = heap_caps_malloc(55 * 1024, MALLOC_CAP_DMA);
    uint8_t *frame_buffer = heap_caps_malloc(s_frame_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    uvc_config_t uvc_config = {
        .frame_width = 640,
        .frame_height = 480,
        .frame_interval = FPS2INTERVAL(15),
        .xfer_buffer_size = 55 * 1024,
        .xfer_buffer_a = xfer_buffer_a,
        .xfer_buffer_b = xfer_buffer_b,
        .frame_buffer_size = s_frame_buf_size,
        .frame_buffer = frame_buffer,
        .frame_cb = &camera_frame_cb,
        .frame_cb_arg = NULL,
    };

    ESP_ERROR_CHECK(uvc_streaming_config(&uvc_config));
    ESP_ERROR_CHECK(usb_streaming_start());
    start_webserver();
}
