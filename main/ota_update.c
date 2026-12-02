#include "ota_update.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "sdkconfig.h"

#define RELEASES "https://github.com/kenhkythuat/read-rfid-cards-ble/releases"
#define MANIFEST_URL RELEASES "/latest/download/manifest.json"
#define URL_SIZE 2048
// Allow the whole redirect URL plus the GET line and standard request headers.
#define HTTP_REQUEST_BUFFER_SIZE (URL_SIZE + 256)
#define MANIFEST_SIZE 2048
#define BLOCK_SIZE 4096
#define HTTP_TIMEOUT_MS 8000
#define DOWNLOAD_LIMIT_US (180LL * 1000000)
#define WIFI_GOT_IP BIT0
#define WIFI_FAILED BIT1
#define WIFI_STARTED BIT2
#define WIFI_ASSOCIATED BIT3
#define WIFI_CONNECT_ATTEMPTS 3
#define WIFI_RETRY_DELAY_MS 500
#define WIFI_CONNECT_TIMEOUT_MS 20000

static const char *TAG = "RFID_OTA";

typedef struct {
    uint32_t parts[3];
} version_t;

typedef struct {
    char version[sizeof(((esp_app_desc_t *)0)->version)];
    uint8_t hash[32];
} release_t;

typedef struct {
    char redirect[URL_SIZE];
} http_headers_t;

static bool parse_version(const char *text, version_t *version)
{
    for (size_t i = 0; i < 3; ++i) {
        if (*text < '0' || *text > '9' || (*text == '0' && text[1] >= '0' && text[1] <= '9')) {
            return false;
        }
        uint32_t number = 0;
        do {
            const unsigned digit = *text++ - '0';
            if (number > (UINT32_MAX - digit) / 10) {
                return false;
            }
            number = number * 10 + digit;
        } while (*text >= '0' && *text <= '9');
        version->parts[i] = number;
        if (i < 2 && *text++ != '.') {
            return false;
        }
    }
    return *text == '\0';
}

static int compare_versions(const version_t *left, const version_t *right)
{
    for (size_t i = 0; i < 3; ++i) {
        if (left->parts[i] != right->parts[i]) {
            return left->parts[i] > right->parts[i] ? 1 : -1;
        }
    }
    return 0;
}

static bool decode_hex(const char *hex, uint8_t *out, size_t len)
{
    if (strlen(hex) != len * 2) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned byte = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char digit = hex[2 * i + j];
            unsigned nibble;
            if (digit >= '0' && digit <= '9') {
                nibble = digit - '0';
            } else if (digit >= 'a' && digit <= 'f') {
                nibble = digit - 'a' + 10;
            } else if (digit >= 'A' && digit <= 'F') {
                nibble = digit - 'A' + 10;
            } else {
                return false;
            }
            byte = (byte << 4) | nibble;
        }
        out[i] = byte;
    }
    return true;
}

static bool allowed_https_url(const char *url)
{
    const char *prefixes[] = {
        "https://github.com/",
        "https://release-assets.githubusercontent.com/",
        "https://objects.githubusercontent.com/",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        if (strncmp(url, prefixes[i], strlen(prefixes[i])) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t capture_redirect(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->user_data != NULL &&
        strcasecmp(event->header_key, "Location") == 0) {
        http_headers_t *headers = event->user_data;
        strlcpy(headers->redirect, event->header_value, sizeof(headers->redirect));
        if (strlen(event->header_value) >= sizeof(headers->redirect)) {
            headers->redirect[0] = '\0';
        }
    }
    return ESP_OK;
}

// On success the caller owns the open body stream.
static esp_http_client_handle_t open_release_asset(const char *url, int64_t *length)
{
    http_headers_t *headers = calloc(1, sizeof(*headers));
    char *current = malloc(URL_SIZE);
    esp_http_client_handle_t client = NULL;
    if (headers == NULL || current == NULL || strlcpy(current, url, URL_SIZE) >= URL_SIZE) {
        goto done;
    }

    for (unsigned hop = 0; hop < 5 && allowed_https_url(current); ++hop) {
        headers->redirect[0] = '\0';
        const esp_http_client_config_t config = {
            .url = current,
            .transport_type = HTTP_TRANSPORT_OVER_SSL,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = HTTP_TIMEOUT_MS,
            .disable_auto_redirect = true,
            .event_handler = capture_redirect,
            .user_data = headers,
            .buffer_size = BLOCK_SIZE,
            .buffer_size_tx = HTTP_REQUEST_BUFFER_SIZE,
        };
        client = esp_http_client_init(&config);
        if (client == NULL) {
            break;
        }
        const esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "GitHub HTTP request failed hop=%u url_bytes=%u: %s",
                     hop + 1, (unsigned)strlen(current), esp_err_to_name(err));
            esp_http_client_cleanup(client);
            client = NULL;
            break;
        }
        *length = esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "GitHub HTTP status=%d hop=%u", status, hop + 1);
        if (*length >= 0 && status == 200) {
            // Later HTTP events do not need the redirect buffer.
            esp_http_client_set_user_data(client, NULL);
            goto done;
        }
        esp_http_client_cleanup(client);
        client = NULL;
        if (*length < 0 || (status != 301 && status != 302 && status != 303 &&
                            status != 307 && status != 308)) {
            break;
        }
        const char *next = headers->redirect;
        if (next[0] == '/' && next[1] != '/') {
            char *path = strchr(current + sizeof("https://") - 1, '/');
            if (path == NULL || strlcpy(path, next, URL_SIZE - (path - current)) >=
                                URL_SIZE - (path - current)) {
                break;
            }
        } else {
            strlcpy(current, next, URL_SIZE);
        }
    }
done:
    free(headers);
    free(current);
    return client;
}

static esp_err_t parse_manifest(const char *json, const esp_app_desc_t *running, release_t *release)
{
    esp_err_t ret = ESP_ERR_INVALID_RESPONSE;
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    if (root == NULL) {
        return ret;
    }
    const char *project = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "project"));
    const char *chip = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "chip"));
    const char *version = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "version"));
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "url"));
    const char *sha256 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "sha256"));
    version_t installed;
    version_t target;
    char expected_url[192];

    if (project != NULL && strcmp(project, running->project_name) == 0 &&
        chip != NULL && strcmp(chip, CONFIG_IDF_TARGET) == 0 &&
        version != NULL && strlen(version) < sizeof(release->version) &&
        parse_version(version, &target) && parse_version(running->version, &installed) &&
        url != NULL && sha256 != NULL && decode_hex(sha256, release->hash, sizeof(release->hash))) {
        snprintf(expected_url, sizeof(expected_url), RELEASES "/download/v%s/READ_RFID_BLE.bin", version);
        if (strcmp(url, expected_url) == 0) {
            strlcpy(release->version, version, sizeof(release->version));
            ret = compare_versions(&target, &installed) > 0 ? ESP_OK : ESP_ERR_NOT_FINISHED;
        }
    }
    cJSON_Delete(root);
    return ret;
}

static esp_err_t download_manifest(release_t *release)
{
    esp_err_t ret = ESP_ERR_INVALID_RESPONSE;
    char *json = malloc(MANIFEST_SIZE + 1);
    ESP_RETURN_ON_FALSE(json != NULL, ESP_ERR_NO_MEM, TAG, "Allocate manifest");
    int64_t length;
    esp_http_client_handle_t client = open_release_asset(MANIFEST_URL, &length);
    if (client != NULL && length <= MANIFEST_SIZE) {
        const int n = esp_http_client_read_response(client, json, MANIFEST_SIZE + 1);
        if (n > 0 && n <= MANIFEST_SIZE && memchr(json, '\0', n) == NULL &&
            esp_http_client_is_complete_data_received(client)) {
            json[n] = '\0';
            ret = parse_manifest(json, esp_app_get_description(), release);
        }
    }
    if (client != NULL) {
        esp_http_client_cleanup(client);
    }
    free(json);
    return ret;
}

static esp_err_t install_release(const release_t *release)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    ESP_RETURN_ON_FALSE(slot != NULL, ESP_ERR_NOT_FOUND, TAG, "Find inactive OTA partition");
    uint8_t *buffer = malloc(BLOCK_SIZE);
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_NO_MEM, TAG, "Allocate download buffer");

    char url[192];
    snprintf(url, sizeof(url), RELEASES "/download/v%s/READ_RFID_BLE.bin", release->version);
    int64_t length;
    esp_http_client_handle_t client = open_release_asset(url, &length);
    esp_ota_handle_t image = 0;
    size_t written = 0;
    uint8_t hash[32];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_FALSE(client != NULL && length <= slot->size, ESP_ERR_INVALID_SIZE,
                     done, TAG, "Open or size firmware asset");
    ESP_GOTO_ON_FALSE(mbedtls_sha256_starts(&sha, 0) == 0, ESP_FAIL, done, TAG, "Start SHA-256");
    ESP_GOTO_ON_ERROR(esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &image),
                      done, TAG, "Begin OTA write");
    ESP_LOGI(TAG, "Downloading v%s to %s", release->version, slot->label);
    const int64_t start = esp_timer_get_time();
    for (;;) {
        ESP_GOTO_ON_FALSE(esp_timer_get_time() - start < DOWNLOAD_LIMIT_US,
                          ESP_ERR_TIMEOUT, done, TAG, "Firmware download timed out");
        const int n = esp_http_client_read(client, (char *)buffer, BLOCK_SIZE);
        ESP_GOTO_ON_FALSE(n >= 0, ESP_ERR_INVALID_RESPONSE, done, TAG, "Read firmware asset");
        if (n == 0) {
            break;
        }
        ESP_GOTO_ON_FALSE((size_t)n <= slot->size - written, ESP_ERR_INVALID_SIZE,
                          done, TAG, "Firmware exceeds OTA slot");
        ESP_GOTO_ON_FALSE(mbedtls_sha256_update(&sha, buffer, n) == 0,
                          ESP_FAIL, done, TAG, "Hash firmware");
        ESP_GOTO_ON_ERROR(esp_ota_write(image, buffer, n), done, TAG, "Write firmware");
        written += n;
    }
    ESP_GOTO_ON_FALSE(written > 0 && esp_http_client_is_complete_data_received(client),
                      ESP_ERR_INVALID_SIZE, done, TAG, "Incomplete firmware");
    ESP_GOTO_ON_FALSE(mbedtls_sha256_finish(&sha, hash) == 0 &&
                      memcmp(hash, release->hash, sizeof(hash)) == 0,
                      ESP_ERR_OTA_VALIDATE_FAILED, done, TAG, "Firmware SHA-256 mismatch");

    // esp_ota_end consumes the handle even when image verification fails.
    esp_ota_handle_t completed = image;
    image = 0;
    ESP_GOTO_ON_ERROR(esp_ota_end(completed), done, TAG, "Verify app image");
    esp_app_desc_t update;
    ESP_GOTO_ON_ERROR(esp_ota_get_partition_description(slot, &update),
                      done, TAG, "Read update version");
    ESP_GOTO_ON_FALSE(strncmp(update.version, release->version, sizeof(update.version)) == 0 &&
                      strncmp(update.project_name, esp_app_get_description()->project_name,
                              sizeof(update.project_name)) == 0,
                      ESP_ERR_OTA_VALIDATE_FAILED, done, TAG, "Image does not match manifest");
    ESP_GOTO_ON_ERROR(esp_ota_set_boot_partition(slot), done, TAG, "Select new firmware");

done:
    if (image != 0) {
        esp_ota_abort(image);
    }
    if (client != NULL) {
        esp_http_client_cleanup(client);
    }
    mbedtls_sha256_free(&sha);
    free(buffer);
    return ret;
}

static const char *wifi_disconnect_reason(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
        return "AUTH_EXPIRE (router did not answer authentication)";
    case WIFI_REASON_AUTH_FAIL:
        return "AUTH_FAIL (router rejected authentication)";
    case WIFI_REASON_ASSOC_EXPIRE:
    case WIFI_REASON_ASSOC_FAIL:
        return "association failed";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "security handshake timed out";
    case WIFI_REASON_NO_AP_FOUND:
        return "saved network not found";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "saved network security incompatible";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "router signal lost";
    default:
        return "see ESP-IDF Wi-Fi reason codes";
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    EventGroupHandle_t state = arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(state, WIFI_GOT_IP);
    } else if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            xEventGroupSetBits(state, WIFI_STARTED);
            break;
        case WIFI_EVENT_STA_CONNECTED:
            ESP_LOGI(TAG, "Wi-Fi associated with router; waiting for DHCP IP");
            xEventGroupSetBits(state, WIFI_ASSOCIATED);
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *event = data;
            ESP_LOGW(TAG, "Wi-Fi disconnected reason=%u (%s)", event->reason,
                     wifi_disconnect_reason(event->reason));
            xEventGroupSetBits(state, WIFI_FAILED);
            break;
        }
        default:
            break;
        }
    }
}

static esp_err_t connect_saved_wifi(EventGroupHandle_t state)
{
    const EventBits_t started = xEventGroupWaitBits(state, WIFI_STARTED, pdTRUE, pdFALSE,
                                                  pdMS_TO_TICKS(3000));
    ESP_RETURN_ON_FALSE(started & WIFI_STARTED, ESP_ERR_TIMEOUT, TAG, "Wait for Wi-Fi station start");

    for (unsigned attempt = 1; attempt <= WIFI_CONNECT_ATTEMPTS; ++attempt) {
        xEventGroupClearBits(state, WIFI_GOT_IP | WIFI_FAILED | WIFI_ASSOCIATED);
        ESP_LOGI(TAG, "Connect to saved Wi-Fi (attempt %u/%u)", attempt, WIFI_CONNECT_ATTEMPTS);
        ESP_RETURN_ON_ERROR(esp_wifi_connect(), TAG, "Start Wi-Fi connection");
        const EventBits_t bits = xEventGroupWaitBits(state, WIFI_GOT_IP | WIFI_FAILED, pdTRUE, pdFALSE,
                                                   pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
        if (!(bits & WIFI_FAILED)) {
            if (bits & WIFI_GOT_IP) {
                ESP_LOGI(TAG, "Wi-Fi got IP; checking GitHub Release");
                return ESP_OK;
            }
            ESP_LOGW(TAG, "%s timed out", (bits & WIFI_ASSOCIATED) ? "DHCP IP assignment" : "Wi-Fi connection");
            return ESP_ERR_TIMEOUT;
        }
        if (attempt < WIFI_CONNECT_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(WIFI_RETRY_DELAY_MS));
        }
    }
    return ESP_ERR_WIFI_NOT_CONNECT;
}

esp_err_t ota_update_run(uint32_t request)
{
    bool loop_created = false;
    bool wifi_initialized = false;
    bool wifi_started = false;
    esp_netif_t *sta = NULL;
    esp_event_handler_instance_t ip_handler = NULL;
    esp_event_handler_instance_t wifi_handler = NULL;
    EventGroupHandle_t state = xEventGroupCreate();
    esp_err_t ret = ESP_OK;

    ESP_LOGI(TAG, "OTA_CHECK request=%08" PRIX32 " running=%s", request, esp_app_get_description()->version);
    ESP_GOTO_ON_FALSE(state != NULL, ESP_ERR_NO_MEM, done, TAG, "Create Wi-Fi state");
    ESP_GOTO_ON_ERROR(esp_netif_init(), done, TAG, "Initialize networking");
    ESP_GOTO_ON_ERROR(esp_event_loop_create_default(), done, TAG, "Create network event loop");
    loop_created = true;
    sta = esp_netif_create_default_wifi_sta();
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_GOTO_ON_ERROR(esp_wifi_init(&init), done, TAG, "Initialize Wi-Fi");
    wifi_initialized = true;
    ESP_GOTO_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_FLASH), done, TAG, "Use saved Wi-Fi");
    ESP_GOTO_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), done, TAG, "Select STA mode");
    wifi_config_t saved;
    ESP_GOTO_ON_ERROR(esp_wifi_get_config(WIFI_IF_STA, &saved), done, TAG, "Read saved Wi-Fi");
    const bool configured = saved.sta.ssid[0] != 0;
    memset(&saved, 0, sizeof(saved));
    ESP_GOTO_ON_FALSE(configured, ESP_ERR_NOT_FOUND, done, TAG, "No Wi-Fi credentials in NVS");

    ESP_GOTO_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event,
                                                         state, &ip_handler), done, TAG, "Watch station IP");
    ESP_GOTO_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event,
                                                         state, &wifi_handler), done, TAG, "Watch station link");
    ESP_GOTO_ON_ERROR(esp_wifi_start(), done, TAG, "Start Wi-Fi");
    wifi_started = true;
    ESP_GOTO_ON_ERROR(connect_saved_wifi(state), done, TAG, "Connect to saved Wi-Fi for OTA");

    release_t release;
    ret = download_manifest(&release);
    if (ret == ESP_ERR_NOT_FINISHED) {
        ESP_LOGI(TAG, "UP_TO_DATE latest=%s", release.version);
    } else if (ret == ESP_OK) {
        ret = install_release(&release);
    } else {
        ESP_LOGW(TAG, "GitHub manifest missing, unreadable or invalid");
    }

done:
    if (wifi_handler != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);
    }
    if (ip_handler != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler);
    }
    if (wifi_started) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_stop());
    }
    if (sta != NULL) {
        esp_netif_destroy_default_wifi(sta);
    }
    if (wifi_initialized) {
        esp_wifi_deinit();
    }
    if (loop_created) {
        esp_event_loop_delete_default();
    }
    if (state != NULL) {
        vEventGroupDelete(state);
    }
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "OTA_READY request=%08" PRIX32 " rebooting", request);
    }
    return ret;
}

void ota_confirm_boot(bool healthy)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    if (healthy) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
        ESP_LOGI(TAG, "OTA boot confirmed");
    } else {
        ESP_LOGE(TAG, "New firmware did not start BLE, requesting rollback");
        ESP_ERROR_CHECK(esp_ota_mark_app_invalid_rollback_and_reboot());
    }
}
