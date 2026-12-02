#include "wifi_setup.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"

#define AP_HOST "192.168.4.1"
#define AP_URL "http://" AP_HOST
#define PORTAL_TIMEOUT_MS 180000
#define CONNECT_TIMEOUT_MS 20000
#define SUCCESS_DISPLAY_MS 12000
#define FORM_MAX_BYTES 384

#define AP_STARTED BIT0
#define STA_GOT_IP BIT1
#define STA_DISCONNECTED BIT2

enum portal_state {
    PORTAL_READY,
    PORTAL_TESTING,
    PORTAL_WIFI_ERROR,
    PORTAL_SAVE_ERROR,
    PORTAL_SAVED,
};

typedef struct {
    QueueHandle_t requests;
    EventGroupHandle_t events;
    esp_netif_t *sta;
    atomic_int state;
} portal_t;

static const char *TAG = "WIFI_SETUP";
static const char page_head[] =
    "<!doctype html><html lang='vi'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<title>Cài Wi-Fi cho đầu đọc RFID</title>"
    "<style>"
    "*{box-sizing:border-box}body{margin:0;padding:clamp(24px,7vw,72px) 16px;background:#eff4f3;"
    "color:#172e2a;font:16px/1.5 system-ui,sans-serif}main{max-width:430px;margin:auto;background:white;"
    "padding:clamp(22px,6vw,36px);border:1px solid #d8e3df;border-radius:16px}"
    "h1{margin:0 0 8px;font-size:1.65rem;line-height:1.25}p{margin:0 0 18px;color:#405851}"
    "label{display:block;margin:14px 0 5px;font-weight:650}input,button{width:100%;padding:12px;"
    "border:1px solid #a1b9b1;border-radius:8px;font:inherit}input:focus-visible,button:focus-visible"
    "{outline:3px solid #15856d;outline-offset:2px}button{margin:20px 0 0;border:0;"
    "background:#146453;color:white;font-weight:700}small{display:block;margin:5px 0;color:#405851}"
    ".error{padding:10px 12px;background:#fff0ed;color:#8c291f;border-radius:8px}"
    "</style>";
static const char page_main[] = "</head><body><main><h1>Cài Wi-Fi cho đầu đọc RFID</h1>";
static const char page_form[] =
    "<form method='post' action='/wifi'>"
    "<label for='ssid'>Tên mạng Wi-Fi (SSID)</label>"
    "<input id='ssid' name='ssid' required maxlength='32' autocomplete='off'>"
    "<label for='password'>Mật khẩu Wi-Fi</label>"
    "<input type='password' id='password' name='password' minlength='8' maxlength='63' autocomplete='new-password'"
    " aria-describedby='password-hint'>"
    "<small id='password-hint'>Để trống nếu mạng không có mật khẩu.</small>"
    "<button type='submit'>Kết nối và lưu</button></form>";

static esp_err_t serve_page(httpd_req_t *req)
{
    portal_t *portal = req->user_ctx;
    const int state = atomic_load(&portal->state);
    const char *message = "<p>Nhập tên và mật khẩu của mạng Wi-Fi 2,4 GHz.</p>";
    switch (state) {
    case PORTAL_TESTING:
        message = "<p role='status'>Đang thử kết nối. Trang sẽ tự cập nhật. Nếu điện thoại mất kết nối,"
                  " hãy nối lại vào Wi-Fi cài đặt và mở lại trang này.</p>";
        break;
    case PORTAL_SAVED:
        message = "<p role='status'>ESP32 đã kết nối và lưu cấu hình. Điểm phát cài đặt sẽ tự tắt.</p>";
        break;
    case PORTAL_WIFI_ERROR:
        message = "<p class='error' role='alert'>Không kết nối được. Kiểm tra tên mạng và mật khẩu, rồi thử lại.</p>";
        break;
    case PORTAL_SAVE_ERROR:
        message = "<p class='error' role='alert'>Đã kết nối nhưng lưu cấu hình thất bại. Hãy thử lại.</p>";
        break;
    default:
        break;
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
                      "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'");
    if (httpd_resp_sendstr_chunk(req, page_head) != ESP_OK ||
        (state == PORTAL_TESTING &&
         httpd_resp_sendstr_chunk(req, "<meta http-equiv='refresh' content='2'>") != ESP_OK) ||
        httpd_resp_sendstr_chunk(req, page_main) != ESP_OK ||
        httpd_resp_sendstr_chunk(req, message) != ESP_OK ||
        (state != PORTAL_TESTING && state != PORTAL_SAVED &&
         httpd_resp_sendstr_chunk(req, page_form) != ESP_OK) ||
        httpd_resp_sendstr_chunk(req, "</main></body></html>") != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_sendstr_chunk(req, NULL);
}

static int hex_value(char digit)
{
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    if (digit >= 'a' && digit <= 'f') {
        return digit - 'a' + 10;
    }
    if (digit >= 'A' && digit <= 'F') {
        return digit - 'A' + 10;
    }
    return -1;
}

static bool decode_form_value(const char *input, uint8_t *output, size_t capacity, size_t *len)
{
    *len = 0;
    while (*input != '\0') {
        unsigned char byte = *input++;
        if (byte == '+') {
            byte = ' ';
        } else if (byte == '%') {
            if (input[0] == '\0' || input[1] == '\0') {
                return false;
            }
            const int hi = hex_value(input[0]);
            const int lo = hex_value(input[1]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            byte = (hi << 4) | lo;
            input += 2;
        }
        if (byte == '\0' || *len == capacity) {
            return false;
        }
        output[(*len)++] = byte;
    }
    return true;
}

static bool parse_wifi_form(char *form, wifi_config_t *config)
{
    size_t ssid_len = 0;
    size_t password_len = 0;
    bool got_ssid = false;
    bool got_password = false;
    char *next = NULL;
    for (char *field = strtok_r(form, "&", &next); field != NULL;
         field = strtok_r(NULL, "&", &next)) {
        if (strncmp(field, "ssid=", 5) == 0 && !got_ssid) {
            if (!decode_form_value(field + 5, config->sta.ssid, sizeof(config->sta.ssid), &ssid_len)) {
                return false;
            }
            got_ssid = true;
        } else if (strncmp(field, "password=", 9) == 0 && !got_password) {
            if (!decode_form_value(field + 9, config->sta.password, sizeof(config->sta.password) - 1,
                                   &password_len)) {
                return false;
            }
            got_password = true;
        } else {
            return false;
        }
    }
    if (!got_ssid || ssid_len == 0 || !got_password || (password_len > 0 && password_len < 8)) {
        return false;
    }
    config->sta.threshold.authmode = password_len == 0 ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config->sta.pmf_cfg.capable = true;
    return true;
}

static esp_err_t submit_wifi(httpd_req_t *req)
{
    portal_t *portal = req->user_ctx;
    char header[48];
    if (httpd_req_get_hdr_value_str(req, "Host", header, sizeof(header)) != ESP_OK ||
        (strcmp(header, AP_HOST) != 0 && strcmp(header, AP_HOST ":80") != 0) ||
        (httpd_req_get_hdr_value_len(req, "Origin") != 0 &&
         (httpd_req_get_hdr_value_str(req, "Origin", header, sizeof(header)) != ESP_OK ||
          strcmp(header, AP_URL) != 0))) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Open " AP_URL " on the setup Wi-Fi.");
    }
    const int state = atomic_load(&portal->state);
    if (state != PORTAL_TESTING && state != PORTAL_SAVED) {
        char body[FORM_MAX_BYTES + 1];
        if (req->content_len == 0 || req->content_len > FORM_MAX_BYTES) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid Wi-Fi form size.");
        }
        size_t received = 0;
        while (received < req->content_len) {
            const int n = httpd_req_recv(req, body + received, req->content_len - received);
            if (n <= 0) {
                return ESP_FAIL;
            }
            received += n;
        }
        body[received] = '\0';
        wifi_config_t config = {0};
        if (memchr(body, '\0', received) != NULL || !parse_wifi_form(body, &config)) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                      "SSID: 1-32 bytes. Password: empty or 8-63 bytes.");
        }
        atomic_store(&portal->state, PORTAL_TESTING);
        if (xQueueSend(portal->requests, &config, 0) != pdTRUE) {
            atomic_store(&portal->state, state);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Try again.");
        }
        ESP_LOGI(TAG, "Wi-Fi form received; testing connection");
    }
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t accept_setup_socket(httpd_handle_t server, int socket_fd)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (getsockname(socket_fd, (struct sockaddr *)&addr, &len) != 0) {
        return ESP_FAIL;
    }
    if (addr.ss_family == AF_INET) {
        const struct sockaddr_in *ipv4 = (const struct sockaddr_in *)&addr;
        return ipv4->sin_addr.s_addr == htonl(0xc0a80401) ? ESP_OK : ESP_FAIL;
    }
#if CONFIG_LWIP_IPV6
    if (addr.ss_family == AF_INET6) {
        const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *)&addr;
        const uint8_t ipv4_mapped[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 168, 4, 1};
        return memcmp(&ipv6->sin6_addr, ipv4_mapped, sizeof(ipv4_mapped)) == 0 ? ESP_OK : ESP_FAIL;
    }
#endif
    return ESP_FAIL;
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    portal_t *portal = arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        xEventGroupSetBits(portal->events, AP_STARTED);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(portal->events, STA_DISCONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        if (event->esp_netif == portal->sta) {
            xEventGroupSetBits(portal->events, STA_GOT_IP);
        }
    }
}

static int try_wifi(portal_t *portal, wifi_config_t *config)
{
    esp_err_t err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, config);
    }
    if (err == ESP_OK) {
        xEventGroupClearBits(portal->events, STA_GOT_IP | STA_DISCONNECTED);
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not start Wi-Fi connection: %s", esp_err_to_name(err));
        return PORTAL_WIFI_ERROR;
    }

    const EventBits_t bits = xEventGroupWaitBits(portal->events, STA_GOT_IP | STA_DISCONNECTED,
                                               pdTRUE, pdFALSE, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
    if (!(bits & STA_GOT_IP) || (bits & STA_DISCONNECTED)) {
        ESP_LOGW(TAG, "Wi-Fi test failed or timed out");
        if (!(bits & STA_DISCONNECTED) && esp_wifi_disconnect() == ESP_OK) {
            xEventGroupWaitBits(portal->events, STA_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
        }
        return PORTAL_WIFI_ERROR;
    }

    err = esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, config);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not save Wi-Fi settings: %s", esp_err_to_name(err));
        xEventGroupClearBits(portal->events, STA_DISCONNECTED);
        if (esp_wifi_disconnect() == ESP_OK) {
            xEventGroupWaitBits(portal->events, STA_DISCONNECTED, pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
        }
        return PORTAL_SAVE_ERROR;
    }
    ESP_LOGI(TAG, "Wi-Fi connected and settings saved");
    return PORTAL_SAVED;
}

esp_err_t wifi_setup_run(void)
{
    portal_t portal = {0};
    esp_netif_t *ap = NULL;
    httpd_handle_t server = NULL;
    esp_event_handler_instance_t wifi_handler = NULL;
    esp_event_handler_instance_t ip_handler = NULL;
    bool event_loop = false;
    bool wifi_initialized = false;
    bool wifi_started = false;
    esp_err_t ret = ESP_OK;

    portal.requests = xQueueCreate(1, sizeof(wifi_config_t));
    portal.events = xEventGroupCreate();
    atomic_init(&portal.state, PORTAL_READY);
    ESP_GOTO_ON_FALSE(portal.requests && portal.events, ESP_ERR_NO_MEM, done, TAG, "Create setup state");
    ESP_GOTO_ON_ERROR(nvs_flash_init(), done, TAG, "Initialize NVS");
    ESP_GOTO_ON_ERROR(esp_netif_init(), done, TAG, "Initialize network");
    ESP_GOTO_ON_ERROR(esp_event_loop_create_default(), done, TAG, "Create event loop");
    event_loop = true;
    ap = esp_netif_create_default_wifi_ap();
    portal.sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_GOTO_ON_ERROR(esp_wifi_init(&init), done, TAG, "Initialize Wi-Fi");
    wifi_initialized = true;
    ESP_GOTO_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), done, TAG, "Select RAM storage");

    wifi_config_t ap_config = {
        .ap = {
            .password = "123456789",
            .channel = 1,
            .max_connection = 1,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    uint8_t mac[6];
    ESP_GOTO_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), done, TAG, "Read AP MAC");
    snprintf((char *)ap_config.ap.ssid, sizeof(ap_config.ap.ssid),
             "RFID-SETUP-%02X%02X%02X", mac[3], mac[4], mac[5]);
    ESP_GOTO_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                      on_wifi_event, &portal, &wifi_handler), done, TAG, "Watch Wi-Fi events");
    ESP_GOTO_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                      on_wifi_event, &portal, &ip_handler), done, TAG, "Watch station IP");
    ESP_GOTO_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), done, TAG, "Select AP+STA");
    ESP_GOTO_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), done, TAG, "Configure setup AP");
    ESP_GOTO_ON_ERROR(esp_wifi_start(), done, TAG, "Start setup AP");
    wifi_started = true;
    ESP_GOTO_ON_FALSE(xEventGroupWaitBits(portal.events, AP_STARTED, pdTRUE, pdFALSE,
                      pdMS_TO_TICKS(3000)) & AP_STARTED, ESP_ERR_TIMEOUT, done, TAG, "AP start timed out");

    httpd_config_t http_config = HTTPD_DEFAULT_CONFIG();
    http_config.open_fn = accept_setup_socket;
    http_config.lru_purge_enable = true;
    http_config.recv_wait_timeout = 2;
    http_config.send_wait_timeout = 2;
    ESP_GOTO_ON_ERROR(httpd_start(&server, &http_config), done, TAG, "Start setup HTTP server");
    const httpd_uri_t index = {.uri = "/", .method = HTTP_GET, .handler = serve_page, .user_ctx = &portal};
    const httpd_uri_t submit = {.uri = "/wifi", .method = HTTP_POST, .handler = submit_wifi, .user_ctx = &portal};
    ESP_GOTO_ON_ERROR(httpd_register_uri_handler(server, &index), done, TAG, "Register setup page");
    ESP_GOTO_ON_ERROR(httpd_register_uri_handler(server, &submit), done, TAG, "Register Wi-Fi form");

    ESP_LOGI(TAG, "Setup Wi-Fi SSID=%s password=%s URL=" AP_URL,
             (char *)ap_config.ap.ssid, (char *)ap_config.ap.password);
    const TickType_t started = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(PORTAL_TIMEOUT_MS);
    for (;;) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        wifi_config_t config;
        if (elapsed >= limit || xQueueReceive(portal.requests, &config, limit - elapsed) != pdTRUE) {
            ESP_LOGI(TAG, "Wi-Fi setup expired");
            break;
        }
        const int state = try_wifi(&portal, &config);
        atomic_store(&portal.state, state);
        if (state == PORTAL_SAVED) {
            vTaskDelay(pdMS_TO_TICKS(SUCCESS_DISPLAY_MS));
            break;
        }
    }

done:
    if (server != NULL) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(httpd_stop(server));
    }
    if (wifi_started) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_stop());
    }
    if (wifi_handler != NULL) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                                           wifi_handler));
    }
    if (ip_handler != NULL) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                                           ip_handler));
    }
    if (ap != NULL) {
        esp_netif_destroy_default_wifi(ap);
    }
    if (portal.sta != NULL) {
        esp_netif_destroy_default_wifi(portal.sta);
    }
    if (wifi_initialized) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_deinit());
    }
    if (event_loop) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_loop_delete_default());
    }
    if (portal.events != NULL) {
        vEventGroupDelete(portal.events);
    }
    if (portal.requests != NULL) {
        vQueueDelete(portal.requests);
    }
    return ret;
}
