#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "driver/ledc.h"
#include "lwip/ip4_addr.h"
#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/netdb.h"

// ==================== WiFi 配置（支持 menuconfig 或直接定义） ====================
#ifndef CONFIG_ESP_WIFI_SSID
#define CONFIG_ESP_WIFI_SSID "心肝小宝贝"        // 请修改为实际 WiFi 名称
#endif
#ifndef CONFIG_ESP_WIFI_PASSWORD
#define CONFIG_ESP_WIFI_PASSWORD "hhlong0326" // 请修改为实际 WiFi 密码
#endif

#define WIFI_SSID       CONFIG_ESP_WIFI_SSID
#define WIFI_PASS       CONFIG_ESP_WIFI_PASSWORD

#define CAMERA_RESOLUTION FRAMESIZE_QVGA  //
#define JPEG_QUALITY    12                  // 画质 12（较低，提高稳定性）

// ==================== 摄像头引脚定义（ESP32-CAM 标准） ====================
#define PWDN_GPIO_NUM    32
#define RESET_GPIO_NUM   -1
#define XCLK_GPIO_NUM    0
#define SIOD_GPIO_NUM    26
#define SIOC_GPIO_NUM    27
#define Y9_GPIO_NUM      35
#define Y8_GPIO_NUM      34
#define Y7_GPIO_NUM      39
#define Y6_GPIO_NUM      36
#define Y5_GPIO_NUM      21
#define Y4_GPIO_NUM      19
#define Y3_GPIO_NUM      18
#define Y2_GPIO_NUM      5
#define VSYNC_GPIO_NUM   25
#define HREF_GPIO_NUM    23
#define PCLK_GPIO_NUM    22

static const char *TAG = "CAM_FIX";
static httpd_handle_t server = NULL;
static EventGroupHandle_t wifi_event_group;
const int WIFI_CONNECTED_BIT = BIT0;

// ==================== WiFi 事件处理 ====================
static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "WiFi断开，尝试重连...");
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*)event_data;
        ESP_LOGI(TAG, "WiFi连接成功！IP：" IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// ==================== WiFi 初始化 ====================
static esp_err_t wifi_init(void)
{
    wifi_event_group = xEventGroupCreate();

    // 初始化 NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 初始化网络接口
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    // 初始化 WiFi
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // 注册事件处理器
    esp_event_handler_instance_t instance_wifi, instance_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                    &wifi_event_handler, NULL, &instance_wifi));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                    &wifi_event_handler, NULL, &instance_ip));

    // 配置 WiFi（无需设置 ssid_len，库自动处理）
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = { .capable = true, .required = false },
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi 初始化完成，正在连接...");

    // 等待连接成功（最多 10 秒）
    EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "WiFi 连接成功");
        return ESP_OK;
    } else {
        ESP_LOGW(TAG, "WiFi 连接超时，将继续运行（可能无网络）");
        return ESP_FAIL;   // 返回失败但不阻塞系统
    }
}

// ==================== 实时流处理 ====================
static esp_err_t stream_handler(httpd_req_t *req)
{
    camera_fb_t *fb = NULL;
    esp_err_t res = ESP_OK;
    uint64_t frame_count = 0;

    // 设置 socket 超时（避免无限阻塞）
    struct timeval timeout = {
        .tv_sec = 10,
        .tv_usec = 0,
    };
    setsockopt(httpd_req_to_sockfd(req), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    // 设置响应头
    res = httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=FRAME_BOUNDARY");
    if (res != ESP_OK) return res;
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "keep-alive");

    while (1) {
        fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "获取摄像头帧失败");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (fb->format != PIXFORMAT_JPEG || fb->len == 0) {
            ESP_LOGE(TAG, "无效帧数据：格式=%d, 长度=%d", fb->format, fb->len);
            esp_camera_fb_return(fb);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // 发送边界标记
        char boundary[64];
        if (frame_count == 0) {
            snprintf(boundary, sizeof(boundary), "--FRAME_BOUNDARY\r\n");
        } else {
            snprintf(boundary, sizeof(boundary), "\r\n--FRAME_BOUNDARY\r\n");
        }

        res = httpd_resp_send_chunk(req, boundary, strlen(boundary));
        if (res != ESP_OK) {
            esp_camera_fb_return(fb);
            break;
        }

        // 发送图片头
        snprintf(boundary, sizeof(boundary),
                 "Content-Type: image/jpeg\r\n"
                 "Content-Length: %u\r\n\r\n", fb->len);
        res = httpd_resp_send_chunk(req, boundary, strlen(boundary));
        if (res != ESP_OK) {
            esp_camera_fb_return(fb);
            break;
        }

        // 发送 JPEG 数据
        res = httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len);
        esp_camera_fb_return(fb);   // 无论成功与否都要释放

        if (res != ESP_OK) {
            break;
        }

        frame_count++;
        vTaskDelay(pdMS_TO_TICKS(100)); // 约 10 fps
    }

    // 发送结束边界
    httpd_resp_send_chunk(req, "\r\n--FRAME_BOUNDARY--\r\n",
                          strlen("\r\n--FRAME_BOUNDARY--\r\n"));
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// ==================== 单张拍照处理 ====================
static esp_err_t capture_handler(httpd_req_t *req)
{
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        ESP_LOGE(TAG, "采集图片失败");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Capture failed");
        return ESP_FAIL;
    }

    if (fb->format != PIXFORMAT_JPEG || fb->len == 0) {
        ESP_LOGE(TAG, "无效 JPEG 数据：格式=%d, 长度=%d", fb->format, fb->len);
        esp_camera_fb_return(fb);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid JPEG data");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "采集到 JPEG 图片：%u 字节", fb->len);

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");

    esp_err_t ret = httpd_resp_send(req, (const char*)fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return ret;
}

static esp_err_t root_handler(httpd_req_t *req)
{
    const char* html =
        "<!DOCTYPE html>\n"
        "<html lang='zh-CN'>\n"
        "<head>\n"
        "    <meta charset='UTF-8'>\n"
        "    <meta name='viewport' content='width=device-width, initial-scale=1.0'>\n"
        "    <title>ESP32-CAM 监控</title>\n"
        "    <style>\n"
        "        * {\n"
        "            margin: 0;\n"
        "            padding: 0;\n"
        "            box-sizing: border-box;\n"
        "        }\n"
        "        body {\n"
        "            font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif;\n"
        "            background: #f5f7fa;\n"
        "            min-height: 100vh;\n"
        "            display: flex;\n"
        "            justify-content: center;\n"
        "            align-items: center;\n"
        "            padding: 16px;\n"
        "        }\n"
        "        .container {\n"
        "            max-width: 800px;\n"
        "            width: 100%;\n"
        "        }\n"
        "        .card {\n"
        "            background: white;\n"
        "            border-radius: 20px;\n"
        "            box-shadow: 0 10px 30px rgba(0,0,0,0.1);\n"
        "            padding: 24px;\n"
        "            margin-bottom: 24px;\n"
        "            transition: transform 0.2s;\n"
        "        }\n"
        "        .card:hover {\n"
        "            transform: translateY(-2px);\n"
        "        }\n"
        "        h1 {\n"
        "            font-size: 2em;\n"
        "            color: #1e293b;\n"
        "            margin-bottom: 8px;\n"
        "            font-weight: 600;\n"
        "            letter-spacing: -0.02em;\n"
        "        }\n"
        "        .subtitle {\n"
        "            color: #64748b;\n"
        "            margin-bottom: 24px;\n"
        "            font-size: 1.1em;\n"
        "        }\n"
        "        .button-group {\n"
        "            display: flex;\n"
        "            gap: 16px;\n"
        "            flex-wrap: wrap;\n"
        "            justify-content: center;\n"
        "        }\n"
        "        .button {\n"
        "            display: inline-flex;\n"
        "            align-items: center;\n"
        "            justify-content: center;\n"
        "            padding: 12px 28px;\n"
        "            background: linear-gradient(135deg, #3b82f6, #2563eb);\n"
        "            color: white;\n"
        "            text-decoration: none;\n"
        "            border-radius: 40px;\n"
        "            font-weight: 500;\n"
        "            font-size: 1rem;\n"
        "            box-shadow: 0 4px 12px rgba(37,99,235,0.3);\n"
        "            transition: all 0.2s;\n"
        "            border: none;\n"
        "            cursor: pointer;\n"
        "            min-width: 140px;\n"
        "        }\n"
        "        .button:hover {\n"
        "            background: linear-gradient(135deg, #2563eb, #1d4ed8);\n"
        "            box-shadow: 0 6px 16px rgba(37,99,235,0.4);\n"
        "            transform: scale(1.02);\n"
        "        }\n"
        "        .button:active {\n"
        "            transform: scale(0.98);\n"
        "        }\n"
        "        .image-card {\n"
        "            background: white;\n"
        "            border-radius: 24px;\n"
        "            overflow: hidden;\n"
        "            box-shadow: 0 12px 40px rgba(0,0,0,0.15);\n"
        "        }\n"
        "        .stream-image {\n"
        "            display: block;\n"
        "            width: 100%;\n"
        "            height: auto;\n"
        "            border-radius: 20px;\n"
        "            background: #e2e8f0;\n"
        "            aspect-ratio: 4/3;\n"
        "            object-fit: cover;\n"
        "            border: 4px solid white;\n"
        "            box-shadow: inset 0 0 0 1px rgba(0,0,0,0.05);\n"
        "        }\n"
        "        .footer-note {\n"
        "            text-align: center;\n"
        "            color: #94a3b8;\n"
        "            font-size: 0.9em;\n"
        "            margin-top: 16px;\n"
        "        }\n"
        "        @media (max-width: 480px) {\n"
        "            .button-group {\n"
        "                flex-direction: column;\n"
        "            }\n"
        "            .button {\n"
        "                width: 100%;\n"
        "            }\n"
        "            h1 {\n"
        "                font-size: 1.8em;\n"
        "            }\n"
        "        }\n"
        "    </style>\n"
        "</head>\n"
        "<body>\n"
        "    <div class='container'>\n"
        "        <div class='card'>\n"
        "            <h1>📷 ESP32-CAM 实时监控</h1>\n"
        "            <div class='subtitle'>点击按钮查看实时流或拍照下载</div>\n"
        "            <div class='button-group'>\n"
        "                <a href='/stream' target='_blank' class='button'>🔴 实时流</a>\n"
        "                <a href='/capture' target='_blank' class='button'>📸 拍照下载</a>\n"
        "            </div>\n"
        "        </div>\n"
        "        <div class='image-card'>\n"
        "            <img src='/stream' alt='Camera Stream' class='stream-image' loading='lazy'>\n"
        "        </div>\n"
        "        <div class='footer-note'>\n"
        "            ⚡ 图像自动刷新 | 支持右键保存\n"
        "        </div>\n"
        "    </div>\n"
        "</body>\n"
        "</html>";
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

// ==================== 启动 HTTP 服务器 ====================
static esp_err_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_open_sockets = 5;
    config.stack_size = 8192;
    config.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t ret = httpd_start(&server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务器启动失败：%s", esp_err_to_name(ret));
        return ret;
    }

    // 根路由
    httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &root_uri);

    // 实时流路由
    httpd_uri_t stream_uri = {
        .uri = "/stream",
        .method = HTTP_GET,
        .handler = stream_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &stream_uri);

    // 单张拍照路由
    httpd_uri_t capture_uri = {
        .uri = "/capture",
        .method = HTTP_GET,
        .handler = capture_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &capture_uri);

    ESP_LOGI(TAG, "HTTP 服务器启动成功！");
    return ESP_OK;
}

// ==================== 检查 PSRAM ====================
static void check_psram(void)
{
    size_t psram_size = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    if (psram_size > 0) {
        size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        ESP_LOGI(TAG, "PSRAM 可用：总 %d KB, 空闲 %d KB",
                 psram_size / 1024, psram_free / 1024);
    } else {
        ESP_LOGW(TAG, "PSRAM 未检测到，将使用内部 RAM");
    }
}

// ==================== 摄像头初始化 ====================
static esp_err_t init_camera(void)
{
    camera_config_t cam_config = {
        .pin_pwdn  = PWDN_GPIO_NUM,
        .pin_reset = RESET_GPIO_NUM,
        .pin_xclk  = XCLK_GPIO_NUM,
        .pin_sccb_sda = SIOD_GPIO_NUM,
        .pin_sccb_scl = SIOC_GPIO_NUM,
        .pin_d7    = Y9_GPIO_NUM,
        .pin_d6    = Y8_GPIO_NUM,
        .pin_d5    = Y7_GPIO_NUM,
        .pin_d4    = Y6_GPIO_NUM,
        .pin_d3    = Y5_GPIO_NUM,
        .pin_d2    = Y4_GPIO_NUM,
        .pin_d1    = Y3_GPIO_NUM,
        .pin_d0    = Y2_GPIO_NUM,
        .pin_vsync = VSYNC_GPIO_NUM,
        .pin_href  = HREF_GPIO_NUM,
        .pin_pclk  = PCLK_GPIO_NUM,
        .xclk_freq_hz = 20000000,
        .ledc_timer   = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size   = CAMERA_RESOLUTION,
        .jpeg_quality = JPEG_QUALITY,
        .fb_count     = 2,
        .grab_mode    = CAMERA_GRAB_LATEST,
        .fb_location  = CAMERA_FB_IN_PSRAM
    };

    esp_err_t ret = esp_camera_init(&cam_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "摄像头初始化失败：0x%x (%s)", ret, esp_err_to_name(ret));
        return ret;
    }

    // 获取传感器指针，进行简单配置
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        ESP_LOGI(TAG, "摄像头传感器 ID：%d", s->id);
        s->set_hmirror(s, 0);
        s->set_vflip(s, 0);
    }

    ESP_LOGI(TAG, "摄像头初始化成功！");
    return ESP_OK;
}

// ==================== 主函数 ====================
void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-CAM 系统启动");

    check_psram();
    wifi_init();                // 即使 WiFi 连接失败也继续
    if (init_camera() != ESP_OK) {
        ESP_LOGE(TAG, "摄像头初始化失败，系统停止");
        return;
    }
    if (start_http_server() != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务器启动失败");
        return;
    }

    ESP_LOGI(TAG, "系统初始化完成！");
}