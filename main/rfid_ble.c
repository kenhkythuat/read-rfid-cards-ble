#include "esp_ibeacon_api.h"

#if IBEACON_MODE == IBEACON_SENDER

#include <inttypes.h>
#include "rfid_ble.h"
#include "esp_check.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "nvs.h"
#include "nvs_flash.h"

#define BLE_BURST_MS 2000
#define BLE_EVENT_TIMEOUT_MS 2000

#define PACKET_VERSION 1
#define PACKET_WAKE 1
#define PACKET_STATUS 2
#define PACKET_SLEEP 3
#define HEADER_SIZE 10
#define MAX_PACKET_SIZE (HEADER_SIZE + sizeof(((rfid_status_t *)0)->uid))
#define OTA_NONCE_SIZE 16
#define OTA_COMMAND_SIZE 6
#define OTA_TAG_SIZE 14
#define SERVICE_UUID_TAIL 0x57, 0x7a, 0xe8, 0x70, 0x8a, 0x23, 0xa9, 0x85, 0x4f, 0xc3, 0xe4, 0x60, 0xa8, 0xd2, 0x97

#define DATA_READY   BIT0
#define ADV_STARTED  BIT1
#define ADV_STOPPED  BIT2
#define SERVICE_READY BIT3
#define PEER_GONE    BIT4
#define DATA_ERROR   BIT5
#define START_ERROR  BIT6
#define STOP_ERROR   BIT7
#define SERVICE_ERROR BIT8

enum { SERVICE, STATUS_DECL, STATUS_VALUE, OTA_DECL, OTA_VALUE, ATTR_COUNT };

static const char *TAG = "RFID_LINK";
static uint8_t connectable_data[] = {2, 0x01, 0x06, 17, 0x07, 0x01, SERVICE_UUID_TAIL};
static const uint8_t event_prefix[] = {
    2, 0x01, 0x06, 1 + ESP_UUID_LEN_128 + HEADER_SIZE, 0x21, 0x01, SERVICE_UUID_TAIL,
};
_Static_assert(sizeof(event_prefix) + HEADER_SIZE <= 31, "Event must fit legacy advertising");
_Static_assert(MAX_PACKET_SIZE <= 22, "Status must fit a read response at the default ATT MTU");
static uint8_t service_uuid[] = {0x01, SERVICE_UUID_TAIL};
static uint8_t status_uuid[] = {0x02, SERVICE_UUID_TAIL};
static uint8_t ota_uuid[] = {0x03, SERVICE_UUID_TAIL};
static uint16_t primary_uuid = ESP_GATT_UUID_PRI_SERVICE;
static uint16_t char_uuid = ESP_GATT_UUID_CHAR_DECLARE;
static uint8_t read_property = ESP_GATT_CHAR_PROP_BIT_READ;
static uint8_t ota_property = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_WRITE;
static uint16_t handles[ATTR_COUNT];

static const esp_gatts_attr_db_t attrs[ATTR_COUNT] = {
    [SERVICE] = {{ESP_GATT_AUTO_RSP},
                 {ESP_UUID_LEN_16, (uint8_t *)&primary_uuid, ESP_GATT_PERM_READ,
                  sizeof(service_uuid), sizeof(service_uuid), service_uuid}},
    [STATUS_DECL] = {{ESP_GATT_AUTO_RSP},
                     {ESP_UUID_LEN_16, (uint8_t *)&char_uuid, ESP_GATT_PERM_READ,
                      sizeof(read_property), sizeof(read_property), &read_property}},
    [STATUS_VALUE] = {{ESP_GATT_RSP_BY_APP},
                      {ESP_UUID_LEN_128, status_uuid, ESP_GATT_PERM_READ, MAX_PACKET_SIZE, 0, NULL}},
    [OTA_DECL] = {{ESP_GATT_AUTO_RSP},
                  {ESP_UUID_LEN_16, (uint8_t *)&char_uuid, ESP_GATT_PERM_READ,
                   sizeof(ota_property), sizeof(ota_property), &ota_property}},
    [OTA_VALUE] = {{ESP_GATT_RSP_BY_APP},
                   {ESP_UUID_LEN_128, ota_uuid, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                    OTA_COMMAND_SIZE + OTA_TAG_SIZE, 0, NULL}},
};

static esp_ble_adv_params_t connectable_params = {
    .adv_int_min = 0xA0,  // 100 ms
    .adv_int_max = 0xA0,
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static esp_ble_adv_params_t event_params = {
    .adv_int_min = 0xA0,
    .adv_int_max = 0xA0,
    .adv_type = ADV_TYPE_NONCONN_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static EventGroupHandle_t events;
static SemaphoreHandle_t link_lock;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static rfid_status_t latest_status;
static bool accepting_connections;
static bool peer_connected;
static esp_bd_addr_t peer_addr;
static uint8_t ota_nonce[OTA_NONCE_SIZE];
static uint8_t ota_key[32];
static bool ota_enabled;
static bool ota_queued;
static uint32_t ota_request_id;

static size_t encode_status(uint8_t *out, uint8_t type, const rfid_status_t *status)
{
    const uint8_t uid_len = type == PACKET_STATUS ? status->uid_len : 0;
    out[0] = PACKET_VERSION;
    out[1] = type;
    out[2] = status->state;
    out[3] = status->misses;
    out[4] = status->session >> 8;
    out[5] = status->session & 0xFF;
    out[6] = status->battery_mv >> 8;
    out[7] = status->battery_mv & 0xFF;
    out[8] = status->battery_percent;
    out[9] = uid_len;
    memcpy(&out[HEADER_SIZE], status->uid, uid_len);
    return HEADER_SIZE + uid_len;
}

void rfid_ble_publish(const rfid_status_t *status)
{
    portENTER_CRITICAL(&status_lock);
    latest_status = *status;
    portEXIT_CRITICAL(&status_lock);
}

static esp_err_t wait_event(EventBits_t success, EventBits_t failure)
{
    const EventBits_t bits = xEventGroupWaitBits(events, success | failure, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(BLE_EVENT_TIMEOUT_MS));
    if (bits & failure) {
        return ESP_FAIL;
    }
    return (bits & success) ? ESP_OK : ESP_ERR_TIMEOUT;
}

static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    EventBits_t success;
    EventBits_t failure;
    esp_bt_status_t status;
    switch (event) {
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
        success = DATA_READY;
        failure = DATA_ERROR;
        status = param->adv_data_raw_cmpl.status;
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        success = ADV_STARTED;
        failure = START_ERROR;
        status = param->adv_start_cmpl.status;
        break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
        success = ADV_STOPPED;
        failure = STOP_ERROR;
        status = param->adv_stop_cmpl.status;
        break;
    default:
        return;
    }
    xEventGroupSetBits(events, status == ESP_BT_STATUS_SUCCESS ? success : failure);
}

static void send_status(esp_gatt_if_t iface, const esp_ble_gatts_cb_param_t *param)
{
    ESP_LOGI(TAG, "GATT RX READ STATUS gateway=" MACSTR " conn=%u trans=%" PRIu32
                  " handle=0x%04X offset=%u",
             MAC2STR(param->read.bda), param->read.conn_id, param->read.trans_id,
             param->read.handle, param->read.offset);

    rfid_status_t status;
    portENTER_CRITICAL(&status_lock);
    status = latest_status;
    portEXIT_CRITICAL(&status_lock);

    esp_gatt_rsp_t response = {0};
    response.attr_value.handle = param->read.handle;
    response.attr_value.offset = param->read.offset;
    esp_gatt_status_t result = ESP_GATT_OK;
    const size_t len = encode_status(response.attr_value.value, PACKET_STATUS, &status);
    if (param->read.offset > len) {
        result = ESP_GATT_INVALID_OFFSET;
    } else {
        response.attr_value.len = len - param->read.offset;
        memmove(response.attr_value.value, &response.attr_value.value[param->read.offset],
                response.attr_value.len);
    }
    const esp_err_t err = esp_ble_gatts_send_response(
        iface, param->read.conn_id, param->read.trans_id, result,
        result == ESP_GATT_OK ? &response : NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GATT TX failed trans=%" PRIu32 ": %s",
                 param->read.trans_id, esp_err_to_name(err));
        return;
    }
    if (result != ESP_GATT_OK) {
        ESP_LOGW(TAG, "GATT TX error trans=%" PRIu32 " status=0x%02X",
                 param->read.trans_id, result);
        return;
    }

    ESP_LOGI(TAG, "GATT TX STATUS trans=%" PRIu32 " session=%04X state=%u misses=%u"
                  " battery_mv=%u battery_pct=%u uid_len=%u bytes=%u",
             param->read.trans_id, status.session, status.state, status.misses,
             status.battery_mv, status.battery_percent, status.uid_len, response.attr_value.len);
    ESP_LOG_BUFFER_HEX("GATT STATUS HEX", response.attr_value.value, response.attr_value.len);
}

static bool load_ota_key(void)
{
    if (nvs_flash_init_partition("ota_keys") != ESP_OK) {
        return false;
    }
    nvs_handle_t store;
    bool valid = false;
    if (nvs_open_from_partition("ota_keys", "rfid_ota", NVS_READONLY, &store) == ESP_OK) {
        size_t length = sizeof(ota_key);
        valid = nvs_get_blob(store, "gateway_key", ota_key, &length) == ESP_OK &&
                length == sizeof(ota_key);
        nvs_close(store);
    }
    nvs_flash_deinit_partition("ota_keys");
    return valid;
}

static void read_ota_nonce(esp_gatt_if_t iface, const esp_ble_gatts_cb_param_t *param)
{
    esp_gatt_rsp_t response = {0};
    esp_gatt_status_t status = ESP_GATT_INSUF_AUTHORIZATION;
    if (ota_enabled) {
        if (param->read.offset == 0) {
            response.attr_value.handle = handles[OTA_VALUE];
            response.attr_value.len = sizeof(ota_nonce);
            memcpy(response.attr_value.value, ota_nonce, sizeof(ota_nonce));
            status = ESP_GATT_OK;
        } else {
            status = ESP_GATT_INVALID_OFFSET;
        }
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gatts_send_response(
        iface, param->read.conn_id, param->read.trans_id, status,
        status == ESP_GATT_OK ? &response : NULL));
}

static esp_gatt_status_t queue_ota(const esp_ble_gatts_cb_param_t *param)
{
    if (!ota_enabled) {
        return ESP_GATT_INSUF_AUTHORIZATION;
    }
    if (param->write.is_prep || param->write.offset != 0) {
        return ESP_GATT_REQ_NOT_SUPPORTED;
    }
    const uint8_t *data = param->write.value;
    if (param->write.len != OTA_COMMAND_SIZE + OTA_TAG_SIZE || data[0] != 1 || data[1] != 1) {
        return ESP_GATT_INVALID_PDU;
    }

    uint8_t message[OTA_NONCE_SIZE + OTA_COMMAND_SIZE];
    memcpy(message, ota_nonce, OTA_NONCE_SIZE);
    memcpy(message + OTA_NONCE_SIZE, data, OTA_COMMAND_SIZE);
    uint8_t hash[32];
    const mbedtls_md_info_t *sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (sha256 == NULL || mbedtls_md_hmac(sha256, ota_key, sizeof(ota_key),
                                         message, sizeof(message), hash) != 0) {
        return ESP_GATT_ERR_UNLIKELY;
    }
    volatile unsigned diff = 0;
    for (size_t i = 0; i < OTA_TAG_SIZE; ++i) {
        diff |= hash[i] ^ data[OTA_COMMAND_SIZE + i];
    }
    if (diff != 0) {
        return ESP_GATT_INSUF_AUTHORIZATION;
    }
    if (ota_queued) {
        return ESP_GATT_BUSY;
    }

    ota_request_id = ((uint32_t)data[2] << 24) | ((uint32_t)data[3] << 16) |
                     ((uint32_t)data[4] << 8) | data[5];
    ota_queued = true;
    esp_fill_random(ota_nonce, sizeof(ota_nonce));
    ESP_LOGI(TAG, "OTA_CHECK queued request=%08" PRIX32, ota_request_id);
    return ESP_GATT_OK;
}

bool rfid_ble_ota_request(uint32_t *request)
{
    // The host is already disabled when the main task consumes the request.
    *request = ota_request_id;
    return ota_queued;
}

static void gatts_cb(esp_gatts_cb_event_t event, esp_gatt_if_t iface, esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTS_REG_EVT:
        if (param->reg.status != ESP_GATT_OK ||
            esp_ble_gatts_create_attr_tab(attrs, iface, ATTR_COUNT, 0) != ESP_OK) {
            xEventGroupSetBits(events, SERVICE_ERROR);
        }
        break;
    case ESP_GATTS_CREAT_ATTR_TAB_EVT:
        if (param->add_attr_tab.status != ESP_GATT_OK || param->add_attr_tab.num_handle != ATTR_COUNT) {
            xEventGroupSetBits(events, SERVICE_ERROR);
            break;
        }
        memcpy(handles, param->add_attr_tab.handles, sizeof(handles));
        if (esp_ble_gatts_start_service(handles[SERVICE]) != ESP_OK) {
            xEventGroupSetBits(events, SERVICE_ERROR);
        }
        break;
    case ESP_GATTS_START_EVT:
        xEventGroupSetBits(events, param->start.status == ESP_GATT_OK ? SERVICE_READY : SERVICE_ERROR);
        break;
    case ESP_GATTS_CONNECT_EVT:
        esp_fill_random(ota_nonce, sizeof(ota_nonce));
        xSemaphoreTake(link_lock, portMAX_DELAY);
        peer_connected = true;
        memcpy(peer_addr, param->connect.remote_bda, sizeof(peer_addr));
        xEventGroupClearBits(events, PEER_GONE);
        if (!accepting_connections) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gap_disconnect(peer_addr));
        }
        xSemaphoreGive(link_lock);
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        xSemaphoreTake(link_lock, portMAX_DELAY);
        peer_connected = false;
        xEventGroupSetBits(events, PEER_GONE);
        if (accepting_connections) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gap_start_advertising(&connectable_params));
        }
        xSemaphoreGive(link_lock);
        break;
    case ESP_GATTS_READ_EVT:
        if (param->read.need_rsp && param->read.handle == handles[STATUS_VALUE]) {
            send_status(iface, param);
        } else if (param->read.need_rsp && param->read.handle == handles[OTA_VALUE]) {
            read_ota_nonce(iface, param);
        }
        break;
    case ESP_GATTS_WRITE_EVT:
        if (param->write.handle == handles[OTA_VALUE] && param->write.need_rsp) {
            const esp_gatt_status_t status = queue_ota(param);
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gatts_send_response(
                iface, param->write.conn_id, param->write.trans_id, status, NULL));
        }
        break;
    default:
        break;
    }
}

esp_err_t rfid_ble_init(void)
{
    ota_enabled = load_ota_key();
    ESP_LOGI(TAG, "Authenticated OTA requests %s", ota_enabled ? "enabled" : "disabled (no gateway key)");
    events = xEventGroupCreate();
    link_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(events != NULL && link_lock != NULL, ESP_ERR_NO_MEM, TAG, "Create BLE state");
    ESP_RETURN_ON_ERROR(esp_ble_gap_register_callback(gap_cb), TAG, "Register GAP");
    ESP_RETURN_ON_ERROR(esp_ble_gatts_register_callback(gatts_cb), TAG, "Register GATT");
    return esp_ble_gatts_app_register(0);
}

void rfid_ble_deinit(void)
{
    // Called after the BLE host is disabled, so callbacks can no longer use these objects.
    if (events != NULL) {
        vEventGroupDelete(events);
    }
    if (link_lock != NULL) {
        vSemaphoreDelete(link_lock);
    }
}

static esp_err_t start_advertising(uint8_t *data, size_t len, esp_ble_adv_params_t *params)
{
    xEventGroupClearBits(events, DATA_READY | DATA_ERROR | ADV_STARTED | START_ERROR);
    ESP_RETURN_ON_ERROR(esp_ble_gap_config_adv_data_raw(data, len), TAG, "Set advertising data");
    ESP_RETURN_ON_ERROR(wait_event(DATA_READY, DATA_ERROR), TAG, "Wait for advertising data");
    ESP_RETURN_ON_ERROR(esp_ble_gap_start_advertising(params), TAG, "Start advertising");
    return wait_event(ADV_STARTED, START_ERROR);
}

static esp_err_t stop_advertising(void)
{
    xEventGroupClearBits(events, ADV_STOPPED | STOP_ERROR);
    ESP_RETURN_ON_ERROR(esp_ble_gap_stop_advertising(), TAG, "Stop advertising");
    return wait_event(ADV_STOPPED, STOP_ERROR);
}

esp_err_t rfid_ble_broadcast(bool sleeping, const rfid_status_t *status)
{
    uint8_t packet[sizeof(event_prefix) + HEADER_SIZE];
    memcpy(packet, event_prefix, sizeof(event_prefix));
    const size_t len = sizeof(event_prefix) + encode_status(&packet[sizeof(event_prefix)],
                                                           sleeping ? PACKET_SLEEP : PACKET_WAKE,
                                                           status);
    ESP_RETURN_ON_ERROR(start_advertising(packet, len, &event_params), TAG, "Broadcast RFID event");
    ESP_LOGI(TAG, "ADV %s session=%04X state=%u misses=%u", sleeping ? "SLEEP" : "WAKE",
             status->session, status->state, status->misses);
    ESP_LOG_BUFFER_HEX(TAG, packet, len);
    vTaskDelay(pdMS_TO_TICKS(BLE_BURST_MS));
    return stop_advertising();
}

esp_err_t rfid_ble_open(void)
{
    ESP_RETURN_ON_ERROR(wait_event(SERVICE_READY, SERVICE_ERROR), TAG, "Start GATT service");
    xSemaphoreTake(link_lock, portMAX_DELAY);
    accepting_connections = true;
    xSemaphoreGive(link_lock);
    return start_advertising(connectable_data, sizeof(connectable_data), &connectable_params);
}

void rfid_ble_close(void)
{
    xSemaphoreTake(link_lock, portMAX_DELAY);
    accepting_connections = false;
    xSemaphoreGive(link_lock);

    // Advertising may already have stopped when the gateway connected.
    esp_err_t err = stop_advertising();
    if (err != ESP_OK && err != ESP_FAIL) {
        ESP_LOGW(TAG, "Stop connectable advertising: %s", esp_err_to_name(err));
    }

    xSemaphoreTake(link_lock, portMAX_DELAY);
    const bool connected = peer_connected;
    if (connected) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gap_disconnect(peer_addr));
    }
    xSemaphoreGive(link_lock);
    if (connected && (xEventGroupWaitBits(events, PEER_GONE, pdFALSE, pdFALSE,
                                        pdMS_TO_TICKS(BLE_EVENT_TIMEOUT_MS)) & PEER_GONE) == 0) {
        ESP_LOGW(TAG, "Gateway disconnect timed out");
    }
}

#endif
