/**
 * @file main_rmt.c
 * @brief ESP32 Double Pulse Test (DPT) Signal Generator
 * 
 * WiFi-controlled high-precision double pulse test signal generator
 * for power electronics testing using ESP32 RMT peripheral.
 * 
 * @author Yang Xie (yang.xie.2@stonybrook.edu)
 * @date 2024
 * @version 1.0
 * 
 * Features:
 * - WiFi access point with web interface
 * - Complementary signal outputs (GPIO 7/8)
 * - Nanosecond-precision timing
 * - Real-time parameter configuration
 * - Hardware button trigger support
 */

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/rmt.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_http_server.h"

#define TAG "DPT_SYSTEM"


// ---------------------- WiFi Configuration ----------------------
#define WIFI_SSID "dpt_test"
#define WIFI_PASS "12345678"
#define WIFI_CHANNEL 1
#define MAX_STA_CONN 4

// ---------------------- RMT Configuration ----------------------
// Define two RMT channels
#define RMT_TX_CHANNEL_P    RMT_CHANNEL_0    // Positive signal channel
#define RMT_TX_CHANNEL_N    RMT_CHANNEL_1    // Negative signal channel
#define RMT_TX_GPIO_P       7                // Positive signal GPIO
#define RMT_TX_GPIO_N       8                // Negative signal GPIO
#define RMT_CLK_DIV         1               // 80MHz / 1 = 80MHz, 1 tick = 12.5ns

// Double Pulse parameters (default values)
// Note: Pulse High min 0.025μs, Pulse Low min 0.125μs (25ns resolution) - testing mode
static float pulse1_high = 5.0f;      // 5μs (minimum 0.025μs)
static float pulse1_low = 2.0f;       // 2μs (minimum 0.125μs)
static float pulse2_high = 3.0f;      // 3μs (minimum 0.025μs)
static float pulse2_low = 10000.0f;   // 10000μs (minimum 0.125μs)
// 在 pulse2_low 下面添加
static char current_pulse_mode[10] = "double";  // 默认双脉冲
static bool reset_flag = true; // 复位标志位，初始值为true（表示准备好发波）
// Function declarations
void send_double_pulse(void);
void send_single_pulse(void);
static void setup_rmt(void);

// ---------------------- Button Interrupt ----------------------
#define BUTTON_GPIO       0  // Boot button

static QueueHandle_t button_evt_queue = NULL;

static void IRAM_ATTR button_isr_handler(void *arg) {
    uint32_t gpio_num = (uint32_t)arg;
    gpio_intr_disable(gpio_num);  // Disable interrupt
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xQueueSendFromISR(button_evt_queue, &gpio_num, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
}

// ---------------------- Task: Handle Button Events ----------------------
void button_event_task(void *arg) {
    uint32_t io_num;
    int ignore_count = 1;  // ★ 新增：忽略前1个事件（上电假触发）

    // ★ 任务启动后延时2秒（彻底避开上电瞬态）
    vTaskDelay(pdMS_TO_TICKS(2000));
    ESP_LOGI(TAG, "Boot stabilization delay complete");

    // ★ 清空队列（清除任何残留）
    xQueueReset(button_evt_queue);
    ESP_LOGI(TAG, "Button event queue reset");

    // ★ 现在启用中断
    gpio_intr_enable(BUTTON_GPIO);
    ESP_LOGI(TAG, "Button interrupt now enabled");

    while (1) {
        if (xQueueReceive(button_evt_queue, &io_num, portMAX_DELAY)) {
            if (ignore_count > 0) {
                ESP_LOGW(TAG, "Ignoring potential boot fake button event (%d left)", ignore_count);
                ignore_count--;
                vTaskDelay(pdMS_TO_TICKS(200));
                gpio_intr_enable(io_num);
                continue;
            }

            ESP_LOGI(TAG, "Valid button press detected! Triggering DPT...");

            // 移除或缩短原1秒延迟（太长用户体验差）
            // vTaskDelay(pdMS_TO_TICKS(200));  // 可选短防误触

            if (reset_flag) {
                ESP_LOGI(TAG, "Triggering in mode: %s", current_pulse_mode);
                if (strcmp(current_pulse_mode, "single") == 0) {
                    send_single_pulse();
                } else {
                    send_double_pulse();
                }
                reset_flag = false;
            } else {
                ESP_LOGW(TAG, "Button pressed but system locked. Need reset first.");
            }

            vTaskDelay(pdMS_TO_TICKS(200));  // 防抖
            gpio_intr_enable(io_num);
        }
    }
}

// ---------------------- WiFi AP Configuration ----------------------
void wifi_init_softap(void) {
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
        .ap = { .ssid = WIFI_SSID, .ssid_len = strlen(WIFI_SSID), .password = WIFI_PASS, .channel = WIFI_CHANNEL,
                .max_connection = MAX_STA_CONN, .authmode = WIFI_AUTH_WPA_WPA2_PSK }
    };
    if (strlen(WIFI_PASS) == 0) {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi AP started. SSID: %s, Password: %s", WIFI_SSID, WIFI_PASS);
}

// ---------------------- HTTP Server ----------------------
// static esp_err_t get_handler(httpd_req_t *req) {
//     char response[1024];
//     int len = snprintf(response, sizeof(response),
//         "<html><body>"
//         "<h2>Set Double Pulse Parameters</h2>"
//         "<form action='/set' method='post'>"
//         "Pulse 1 High (us): <input type='number' name='p1h' value='%lu'><br>"
//         "Pulse 1 Low (us): <input type='number' name='p1l' value='%lu'><br>"
//         "Pulse 2 High (us): <input type='number' name='p2h' value='%lu'><br>"
//         "Pulse 2 Low (us): <input type='number' name='p2l' value='%lu'><br>"
//         "<input type='submit' value='Set'>"
//         "</form>"
//         "<form action='/trigger' method='get'>"
//         "<input type='submit' value='Trigger DPT'>"
//         "</form></body></html>",
//         (unsigned long)pulse1_high, (unsigned long)pulse1_low, 
//         (unsigned long)pulse2_high, (unsigned long)pulse2_low
//     );

//     // Check if `snprintf()` exceeds buffer
//     if (len < 0 || len >= sizeof(response)) {
//         ESP_LOGE(TAG, "Response buffer overflow! Length required: %d, Buffer size: %d", len, sizeof(response));
//         httpd_resp_send(req, "Error: Response too long!", HTTPD_RESP_USE_STRLEN);
//         return ESP_FAIL;
//     }
//     httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
//     return ESP_OK;
// }
// 新增复位功能处理器
static esp_err_t reset_handler(httpd_req_t *req) {
    reset_flag = true;
    rmt_tx_stop(RMT_TX_CHANNEL_P);
    rmt_tx_stop(RMT_TX_CHANNEL_N);
    ESP_LOGI(TAG, "System reset complete and RMT stopped.");
    httpd_resp_send(req, "System Reset Complete!", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
static esp_err_t get_handler(httpd_req_t *req) {
    const size_t buf_size = 24576;
    char *response = (char *)malloc(buf_size);
    if (response == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for HTML response");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    int len = snprintf(response, buf_size,
        "<!DOCTYPE html>"
        "<html lang='en'>"
        "<head>"
        "<meta charset='UTF-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1.0'>"
        "<title>Double Pulse Test</title>"
        "<style>"
        "body{font-family:Arial,sans-serif;margin:0;padding:20px;background:#f0f0f0;min-height:100vh;box-sizing:border-box;}"
        ".container{max-width:90%%;width:400px;margin:0 auto;background:#fff;padding:24px;border-radius:12px;box-shadow:0 4px 12px rgba(0,0,0,0.15);}"
        "h2{text-align:center;margin-bottom:24px;color:#333;}"
        ".form-group{margin-bottom:20px;}"
        ".form-group label{display:block;margin-bottom:8px;font-weight:bold;color:#444;font-size:1rem;}"
        ".form-group input{width:100%%;padding:12px;font-size:1rem;border:1px solid #ccc;border-radius:8px;box-sizing:border-box;}"
        ".form-group input[type='submit'],button{padding:14px;font-size:1.1rem;background:#007bff;color:white;border:none;border-radius:8px;cursor:pointer;margin-top:10px;width:100%%;}"
        ".form-group input[type='submit']:hover,button:hover{background:#0056b3;}"
        "button.reset{background:#dc3545;margin-top:20px;}"
        "button.reset:hover{background:#c82333;}"
        ".radio-group{display:flex;flex-direction:column;gap:8px;margin:10px 0;}"
        ".radio-group label{display:flex;align-items:center;gap:6px;cursor:pointer;font-size:1rem;margin:0;padding:0;}"
        ".radio-group label input[type=\"radio\"]{margin:0 !important;padding:0 !important;width:16px;height:16px;flex-shrink:0;}"
        ".message{position:fixed;top:50%%;left:50%%;transform:translate(-50%%,-50%%);z-index:1000;min-width:280px;max-width:90%%;padding:16px 24px;border-radius:12px;text-align:center;font-weight:bold;box-shadow:0 4px 20px rgba(0,0,0,0.3);display:none;}"
        ".success{background:#d4edda;color:#155724;border:1px solid #c3e6cb;}"
        ".error{background:#f8d7da;color:#721c24;border:1px solid #f5c6cb;}"
        ".saving{background:#fff3cd;color:#856404;border:1px solid #ffeeba;}"
        ".note{font-size:0.85rem;color:#666;text-align:center;margin:20px 0;}"
        "@media (max-width:480px){.container{padding:20px;}h2{font-size:1.4rem;}}"
        "</style>"
        "<script>"
        "let debounceTimer;"
        "function debounceSave(fn, delay=500){"
        "clearTimeout(debounceTimer);"
        "debounceTimer=setTimeout(fn,delay);"
        "}"
        "function showMessage(text,cls='success'){"
        "const m=document.getElementById('message');"
        "m.textContent=text;m.className=`message ${cls}`;"
        "m.style.display='block';setTimeout(()=>m.style.display='none',4000);"
        "}"
        "async function autoSave(){"
        "const f=document.querySelector('form');const d=new FormData(f);"
        "showMessage('Saving changes...','saving');"
        "try{"
        "const r=await fetch('/set',{method:'POST',body:new URLSearchParams(d)});"
        "const t=await r.text();"
        "showMessage(r.ok?'Changes saved automatically!':(t||'Failed to save!'),r.ok?'success':'error');"
        "}catch(e){showMessage('Network error: '+e.message,'error');}"
        "}"
        "function updatePulse2Visibility(){"
        "const mode=document.querySelector('input[name=\"pulse_mode\"]:checked').value;"
        "document.querySelectorAll('.pulse2').forEach(el=>el.style.display=mode==='double'?'block':'none');"
        "debounceSave(autoSave);"
        "}"
        "async function triggerDPT(e){e.preventDefault();"
        "const r=await fetch('/trigger',{method:'GET'});"
        "const m=document.getElementById('message');const t=await r.text();"
        "m.textContent=r.ok?'DPT triggered successfully!':(t||'Failed to trigger DPT!');"
        "m.className=r.ok?'message success':'message error';"
        "m.style.display='block';setTimeout(()=>m.style.display='none',4000);}"
        "async function resetPulse(){"
        "const r=await fetch('/reset',{method:'POST'});"
        "const m=document.getElementById('message');const t=await r.text();"
        "m.textContent=r.ok?'System reset successfully!':(t||'Reset failed!');"
        "m.className=r.ok?'message success':'message error';"
        "m.style.display='block';setTimeout(()=>m.style.display='none',4000);}"
        "document.addEventListener('DOMContentLoaded',async()=>{"
        "try{"
        "const r=await fetch('/get_config');"
        "if(r.ok){"
        "const config=await r.json();"
        "document.querySelector('input[name=\"p1h\"]').value=config.p1h.toFixed(1);"
        "document.querySelector('input[name=\"p1l\"]').value=config.p1l.toFixed(1);"
        "document.querySelector('input[name=\"p2h\"]').value=config.p2h.toFixed(1);"
        "document.querySelector('input[name=\"p2l\"]').value=config.p2l.toFixed(1);"
        "document.querySelector(`input[name=\"pulse_mode\"][value=\"${config.mode}\"]`).checked=true;"
        "updatePulse2Visibility();"
        "showMessage('Loaded current config','success');"
        "}else{showMessage('Failed to load config','error');}"
        "}catch(e){showMessage('Network error loading config','error');}"
        "document.querySelectorAll('input[name=\"pulse_mode\"]').forEach(r=>r.addEventListener('change',updatePulse2Visibility));"
        "document.querySelectorAll('input[type=\"number\"]').forEach(i=>i.addEventListener('blur',()=>debounceSave(autoSave)));"
        "updatePulse2Visibility();"
        "});"
        "</script>"
        "</head>"
        "<body>"
        "<div class='container'>"
        "<h2>Double Pulse Test</h2>"
        "<p class='note'>High Precision Mode: Pulse High min 0.025μs, Pulse Low min 0.125μs (25ns resolution)<br>"
        "1、选择单脉冲或双脉冲模式；2、输入脉宽；3、Save（有自动保存功能，也可以手动Save）；4、Trigger按钮发波；5、发波后使用Reset按钮，才可以再次发波</p>"
        "<div id='message' class='message'></div>"
        "<form>"
        "<div class='form-group'>"
        "<label>模式选择:</label>"
        "<div class='radio-group'>"
        "<label><input type='radio' name='pulse_mode' value='single' id='single'>单脉冲</label>"
        "<label><input type='radio' name='pulse_mode' value='double' id='double' checked>双脉冲</label>"
        "</div></div>"
        "<div class='form-group'><label>Pulse 1 High (μs):</label>"
        "<input type='number' name='p1h' value='%.1f' step='0.025' min='0.025' max='65535'></div>"
        "<div class='form-group'><label>Pulse 1 Low (μs):</label>"
        "<input type='number' name='p1l' value='%.1f' step='0.025' min='0.125' max='65535'></div>"
        "<div class='form-group pulse2'><label>Pulse 2 High (μs):</label>"
        "<input type='number' name='p2h' value='%.1f' step='0.025' min='0.025' max='65535'></div>"
        "<div class='form-group pulse2'><label>Pulse 2 Low (μs):</label>"
        "<input type='number' name='p2l' value='%.1f' step='0.025' min='0.125' max='65535'></div>"
        "<div class='form-group'><button type='button' onclick='autoSave()'>Save Changes</button></div>"
        "<button type='button' class='reset' onclick='resetPulse()'>Reset Trigger</button>"
        "</form>"
        "<form onsubmit='triggerDPT(event)' style='margin-top:30px;'>"
        "<div class='form-group'><input type='submit' value='Trigger Pulse'></div>"
        "</form>"
        "<div style='text-align:center;margin-top:30px;font-size:0.9rem;color:#666;'>Modified By LXZ</div>"
        "</div>"
        "</body>"
        "</html>",
        pulse1_high, pulse1_low, pulse2_high, pulse2_low
    );

    if (len < 0 || (size_t)len >= buf_size) {
        ESP_LOGE(TAG, "HTML response too long! Needed %d bytes", len);
        free(response);
        httpd_resp_send(req, "Error: Response too long!", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    esp_err_t ret = httpd_resp_send(req, response, len);
    free(response);
    return ret;
}

static esp_err_t set_params_handler(httpd_req_t *req) {
    char content[2048];
    int ret = httpd_req_recv(req, content, sizeof(content) - 1);
    if (ret <= 0) {
        ESP_LOGW(TAG, "Failed to receive request body");
        return ESP_FAIL;
    }
    content[ret] = '\0';  // Ensure string termination
    ESP_LOGI(TAG, "Received POST data: %s", content);

    char param_val[20];  // Increased buffer size for float values
    float temp_val;
    
    if (httpd_query_key_value(content, "p1h", param_val, sizeof(param_val)) == ESP_OK) {
        temp_val = atof(param_val);
        if (temp_val >= 0.025f && temp_val <= 65535.0f) {
            pulse1_high = temp_val;
        } else {
            ESP_LOGW(TAG, "Invalid p1h value: %f (must be 0.025-65535)", temp_val);
        }
    }
    if (httpd_query_key_value(content, "p1l", param_val, sizeof(param_val)) == ESP_OK) {
        temp_val = atof(param_val);
        if (temp_val >= 0.125f && temp_val <= 65535.0f) {
            pulse1_low = temp_val;
        } else {
            ESP_LOGW(TAG, "Invalid p1l value: %f (must be 0.125-65535)", temp_val);
        }
    }
    if (httpd_query_key_value(content, "p2h", param_val, sizeof(param_val)) == ESP_OK) {
        temp_val = atof(param_val);
        if (temp_val >= 0.025f && temp_val <= 65535.0f) {
            pulse2_high = temp_val;
        } else {
            ESP_LOGW(TAG, "Invalid p2h value: %f (must be 0.025-65535)", temp_val);
        }
    }
    if (httpd_query_key_value(content, "p2l", param_val, sizeof(param_val)) == ESP_OK) {
        temp_val = atof(param_val);
        if (temp_val >= 0.125f && temp_val <= 65535.0f) {
            pulse2_low = temp_val;
        } else {
            ESP_LOGW(TAG, "Invalid p2l value: %f (must be 0.125-65535)", temp_val);
        }
    }
    // 在最后一个参数解析后添加
    char mode_val[10] = "double";  // 默认 double
    if (httpd_query_key_value(content, "pulse_mode", mode_val, sizeof(mode_val)) == ESP_OK) {
        if (strcmp(mode_val, "single") == 0 || strcmp(mode_val, "double") == 0) {
            strcpy(current_pulse_mode, mode_val);
            ESP_LOGI(TAG, "Pulse mode set to: %s", current_pulse_mode);
        } else {
            ESP_LOGW(TAG, "Invalid pulse_mode: %s, using default double", mode_val);
        }
    }
    ESP_LOGI(TAG, "Updated parameters: p1h=%.1f, p1l=%.1f, p2h=%.1f, p2l=%.1f", 
         pulse1_high, pulse1_low, pulse2_high, pulse2_low);
    httpd_resp_send(req, "Parameters Set!", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// 修改触发发波的HTTP处理器
static esp_err_t trigger_handler(httpd_req_t *req) {
    // 检查复位标志
    if (!reset_flag) {
        ESP_LOGW(TAG, "Cannot trigger pulse. Reset is required.");
        // 使用错误状态码，让前端识别为失败
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ERROR: System is locked. Please reset before the next trigger.");
        return ESP_ERR_INVALID_STATE;
    }

    // 根据保存的模式选择发波
    ESP_LOGI(TAG, "Triggering pulse in mode: %s", current_pulse_mode);
    if (strcmp(current_pulse_mode, "single") == 0) {
        send_single_pulse();
    } else {
        send_double_pulse();
    }

    reset_flag = false;  // 锁定，需要复位
    httpd_resp_send(req, "Pulse Triggered Successfully! Please reset before triggering again.", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
//新增 get_config_handler 函数（后端返回 JSON）
static esp_err_t get_config_handler(httpd_req_t *req) {
    char response[256];
    int len = snprintf(response, sizeof(response),
        "{\"mode\":\"%s\",\"p1h\":%.1f,\"p1l\":%.1f,\"p2h\":%.1f,\"p2l\":%.1f}",
        current_pulse_mode, pulse1_high, pulse1_low, pulse2_high, pulse2_low
    );

    if (len < 0 || len >= sizeof(response)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Response too long");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, response, len);
    return ESP_OK;
}
static esp_err_t favicon_handler(httpd_req_t *req) {
    httpd_resp_send_404(req);
    return ESP_OK;
}

httpd_uri_t uri_favicon = {
    .uri = "/favicon.ico",
    .method = HTTP_GET,
    .handler = favicon_handler
};
httpd_uri_t uri_get_config = {
    .uri = "/get_config",
    .method = HTTP_GET,
    .handler = get_config_handler,
    .user_ctx = NULL
};
httpd_uri_t uri_get = { .uri = "/", .method = HTTP_GET, .handler = get_handler };
httpd_uri_t uri_set = { .uri = "/set", .method = HTTP_POST, .handler = set_params_handler };
httpd_uri_t uri_trigger = { .uri = "/trigger", .method = HTTP_GET, .handler = trigger_handler };
httpd_uri_t uri_reset = {
    .uri = "/reset",       // 定义 REST API 路由
    .method = HTTP_POST,   // 指定 HTTP 方法为 POST
    .handler = reset_handler,
    .user_ctx = NULL
};

httpd_handle_t start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 12;   // Maximum number of URI handlers
    config.stack_size = 16384;      // Task stack size
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &uri_get);
        httpd_register_uri_handler(server, &uri_set);
        httpd_register_uri_handler(server, &uri_trigger);
        httpd_register_uri_handler(server, &uri_favicon);
        // 注册复位功能路由
        httpd_register_uri_handler(server, &uri_reset);
        // ★ 新增 让服务器支持 GET /get_config 请求
        httpd_register_uri_handler(server, &uri_get_config);
    }
    return server;
}

// ✅ Add setup_rmt function definition
static void setup_rmt(void) {
    // Configure positive channel
    rmt_config_t rmt_tx_config_p = {
        .rmt_mode = RMT_MODE_TX,
        .channel = RMT_TX_CHANNEL_P,
        .gpio_num = RMT_TX_GPIO_P,
        .clk_div = RMT_CLK_DIV,
        .mem_block_num = 1,
        .tx_config = {
            .loop_en = false,
            .carrier_en = false,
            .idle_output_en = true,
            .idle_level = RMT_IDLE_LEVEL_LOW,
        }
    };

    // Configure negative channel
    rmt_config_t rmt_tx_config_n = {
        .rmt_mode = RMT_MODE_TX,
        .channel = RMT_TX_CHANNEL_N,
        .gpio_num = RMT_TX_GPIO_N,
        .clk_div = RMT_CLK_DIV,
        .mem_block_num = 1,
        .tx_config = {
            .loop_en = false,
            .carrier_en = false,
            .idle_output_en = true,
            .idle_level = RMT_IDLE_LEVEL_HIGH,  // Set idle level to high for negative channel
        }
    };

    // Configure both channels
    ESP_ERROR_CHECK(rmt_config(&rmt_tx_config_p));
    ESP_ERROR_CHECK(rmt_config(&rmt_tx_config_n));

    // Install RMT driver
    ESP_ERROR_CHECK(rmt_driver_install(RMT_TX_CHANNEL_P, 0, 0));
    ESP_ERROR_CHECK(rmt_driver_install(RMT_TX_CHANNEL_N, 0, 0));
    // ★ 强制停止 + idle（防止任何意外输出）
    rmt_tx_stop(RMT_TX_CHANNEL_P);
    rmt_tx_stop(RMT_TX_CHANNEL_N);
    rmt_set_idle_level(RMT_TX_CHANNEL_P, true, RMT_IDLE_LEVEL_LOW);
    rmt_set_idle_level(RMT_TX_CHANNEL_N, true, RMT_IDLE_LEVEL_HIGH);

    vTaskDelay(pdMS_TO_TICKS(50));  // 小延时稳定

    ESP_LOGI(TAG, "RMT initialized to safe idle state");
    ESP_LOGI(TAG, "RMT TX channels configured successfully");
}

// Modified send function with optimized timing control
void send_double_pulse(void) {
    // Convert time units to count values (12.5ns per tick)
    // For 0.1μs = 100ns, we need 100ns / 12.5ns = 8 ticks
    // Use proper rounding to avoid truncation errors
    uint32_t p1h = (uint32_t)(pulse1_high * 80.0f + 0.5f);  // Round to nearest tick
    uint32_t p1l = (uint32_t)(pulse1_low * 80.0f + 0.5f);
    uint32_t p2h = (uint32_t)(pulse2_high * 80.0f + 0.5f);
    uint32_t p2l = (uint32_t)(pulse2_low * 80.0f + 0.5f);
    
    // Debug: Log the conversion results
    ESP_LOGI(TAG, "DPT Parameters: p1h=%.1fμs->%lu ticks, p1l=%.1fμs->%lu ticks, p2h=%.1fμs->%lu ticks, p2l=%.1fμs->%lu ticks",
             pulse1_high, p1h, pulse1_low, p1l, pulse2_high, p2h, pulse2_low, p2l);
    
    // Validate tick values (RMT duration field is 16-bit: 1-65535)
    // Only apply minimum validation to pulse high, allow pulse low to be tested freely
    const uint32_t MIN_TICKS_HIGH = 2;  // Minimum 2 ticks for pulse high (25ns)
    
    if (p1h < MIN_TICKS_HIGH) {
        ESP_LOGW(TAG, "p1h too small: %lu ticks, setting to minimum %lu", p1h, MIN_TICKS_HIGH);
        p1h = MIN_TICKS_HIGH;
    }
    if (p2h < MIN_TICKS_HIGH) {
        ESP_LOGW(TAG, "p2h too small: %lu ticks, setting to minimum %lu", p2h, MIN_TICKS_HIGH);
        p2h = MIN_TICKS_HIGH;
    }
    
    // Log pulse low values for testing purposes (no automatic adjustment)
    if (p1l < 16) {
        ESP_LOGI(TAG, "p1l is %lu ticks (%.1fμs) - testing short pulse low", p1l, pulse1_low);
    }
    if (p2l < 16) {
        ESP_LOGI(TAG, "p2l is %lu ticks (%.1fμs) - testing short pulse low", p2l, pulse2_low);
    }
    
    // No automatic adjustment - user wants precise timing
    
    if (p1h > 65535) {
        ESP_LOGW(TAG, "p1h too large: %lu ticks, clamping to 65535", p1h);
        p1h = 65535;
    }
    if (p1l > 65535) {
        ESP_LOGW(TAG, "p1l too large: %lu ticks, clamping to 65535", p1l);
        p1l = 65535;
    }
    if (p2h > 65535) {
        ESP_LOGW(TAG, "p2h too large: %lu ticks, clamping to 65535", p2h);
        p2h = 65535;
    }
    if (p2l > 65535) {
        ESP_LOGW(TAG, "p2l too large: %lu ticks, clamping to 65535", p2l);
        p2l = 65535;
    }
    
    ESP_LOGI(TAG, "After validation: p1h=%lu, p1l=%lu, p2h=%lu, p2l=%lu ticks", p1h, p1l, p2h, p2l);
    
    // Debug: Log the expected waveform sequence
    ESP_LOGI(TAG, "Expected waveform sequence:");
    ESP_LOGI(TAG, "  Pulse 1: HIGH for %.1fμs (%lu ticks) -> LOW for %.1fμs (%lu ticks)", 
             pulse1_high, p1h, pulse1_low, p1l);
    ESP_LOGI(TAG, "  Pulse 2: HIGH for %.1fμs (%lu ticks) -> LOW for %.1fμs (%lu ticks)", 
             pulse2_high, p2h, pulse2_low, p2l);

    // Positive signal items - Each item contains two time periods
    // Item 1: First pulse (high + low)
    // Item 2: Second pulse (high + low)
    rmt_item32_t double_pulse_items_p[] = {
        { .duration0 = p1h, .level0 = 1, .duration1 = p1l, .level1 = 0 },  // First pulse: high then low
        { .duration0 = p2h, .level0 = 1, .duration1 = p2l, .level1 = 0 }   // Second pulse: high then low
    };

    // Negative signal items (inverted levels)
    rmt_item32_t double_pulse_items_n[] = {
        { .duration0 = p1h, .level0 = 0, .duration1 = p1l, .level1 = 1 },  // First pulse: low then high
        { .duration0 = p2h, .level0 = 0, .duration1 = p2l, .level1 = 1 }   // Second pulse: low then high
    };

    // Clear previous data and ensure clean state
    rmt_tx_stop(RMT_TX_CHANNEL_P);
    rmt_tx_stop(RMT_TX_CHANNEL_N);
    vTaskDelay(pdMS_TO_TICKS(10));  // Wait for stop to complete

    // Try a different approach: send data directly without separate start
    ESP_LOGI(TAG, "Sending RMT data directly...");
    
    // Send data directly (this should handle start automatically)
    ESP_ERROR_CHECK(rmt_write_items(RMT_TX_CHANNEL_P, double_pulse_items_p, 2, true)); 
    ESP_ERROR_CHECK(rmt_write_items(RMT_TX_CHANNEL_N, double_pulse_items_n, 2, true));

    // Wait for transmission completion
    rmt_wait_tx_done(RMT_TX_CHANNEL_P, portMAX_DELAY);
    rmt_wait_tx_done(RMT_TX_CHANNEL_N, portMAX_DELAY);

    ESP_LOGI(TAG, "Complementary double pulse sent successfully");
}
// 添加单脉冲功能
void send_single_pulse(void) {
    uint32_t p1h = (uint32_t)(pulse1_high * 80.0f + 0.5f);
    uint32_t p1l = (uint32_t)(pulse1_low * 80.0f + 0.5f);

    const uint32_t MIN_TICKS_HIGH = 2;
    if (p1h < MIN_TICKS_HIGH) p1h = MIN_TICKS_HIGH;
    if (p1h > 65535) p1h = 65535;
    if (p1l > 65535) p1l = 65535;

    ESP_LOGI(TAG, "Single Pulse: p1h=%.1fμs->%lu ticks, p1l=%.1fμs->%lu ticks",
             pulse1_high, p1h, pulse1_low, p1l);

    rmt_item32_t items_p[] = {
        { .duration0 = p1h, .level0 = 1, .duration1 = p1l, .level1 = 0 }
    };
    rmt_item32_t items_n[] = {
        { .duration0 = p1h, .level0 = 0, .duration1 = p1l, .level1 = 1 }
    };

    rmt_tx_stop(RMT_TX_CHANNEL_P);
    rmt_tx_stop(RMT_TX_CHANNEL_N);
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_ERROR_CHECK(rmt_write_items(RMT_TX_CHANNEL_P, items_p, 1, true));
    ESP_ERROR_CHECK(rmt_write_items(RMT_TX_CHANNEL_N, items_n, 1, true));

    rmt_wait_tx_done(RMT_TX_CHANNEL_P, portMAX_DELAY);
    rmt_wait_tx_done(RMT_TX_CHANNEL_N, portMAX_DELAY);

    ESP_LOGI(TAG, "Single pulse sent successfully.");
}
// ---------------------- Button Interrupt Configuration ----------------------
void setup_button_interrupt(void)
{
    gpio_config_t io_conf;
    memset(&io_conf, 0, sizeof(io_conf));
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << BUTTON_GPIO);
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_conf);

    gpio_intr_disable(BUTTON_GPIO);  // 初始禁用

    button_evt_queue = xQueueCreate(10, sizeof(uint32_t));
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BUTTON_GPIO, button_isr_handler, (void *)BUTTON_GPIO);

    ESP_LOGI(TAG, "Button interrupt configured (initially disabled)");
}

// ---------------------- Main Task ----------------------
void app_main(void) {
    ESP_LOGI(TAG, "Starting DPT System...");

    wifi_init_softap();
    start_webserver();

    // Configure RMT TX channels
    setup_rmt();

    // Configure button interrupt
    setup_button_interrupt();

    xTaskCreate(button_event_task, "button_event_task", 4096, NULL, 10, NULL);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}