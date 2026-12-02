/*
 * SPDX-FileCopyrightText: 2021-2023 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include "esp_ibeacon_api.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "ota_update.h"

static const char *TAG = "RFID_BLE";

#if IBEACON_MODE == IBEACON_SENDER

#include "driver/gpio.h"
#include "driver/rc522_spi.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "esp_random.h"
#include "rfid_ble.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "rc522.h"
#include "rc522_picc.h"
#include "wifi_setup.h"

#define RFID_CS_GPIO    GPIO_NUM_5
#define RFID_SCK_GPIO   GPIO_NUM_18
#define RFID_MOSI_GPIO  GPIO_NUM_23
#define RFID_MISO_GPIO  GPIO_NUM_19
#define RFID_IRQ_GPIO   GPIO_NUM_17
#define RFID_RST_GPIO   GPIO_NUM_22
#define RFID_POWER_GPIO GPIO_NUM_4
#define WAKE_BUTTON_GPIO GPIO_NUM_27
#define BAT_ADC_GPIO    GPIO_NUM_34

#define FIRST_CARD_TIMEOUT_MS 60000
#define RFID_SAMPLE_INTERVAL_MS 5000
#define RFID_SAMPLE_WINDOW_MS 750
#define RFID_REMOVAL_MISSES 2
#define BUTTON_SAMPLE_MS 10
#define BUTTON_STABLE_SAMPLES 4
#define SETUP_PRESS_WINDOW_MS 9000
#define SETUP_MIN_PRESSES 4
#define SETUP_HOLD_MS 5000
#define OTA_MIN_BATTERY_PERCENT 30

#define BAT_R1_KOHM 330
#define BAT_R2_KOHM 100
#define BAT_EMPTY_MV 3000
#define BAT_FULL_MV 4200
#define BAT_SAMPLES 32
#define BAT_ATTEN ADC_ATTEN_DB_2_5

static bool button_is_stable(int level)
{
    for (int i = 0; i < BUTTON_STABLE_SAMPLES; ++i) {
        vTaskDelay(pdMS_TO_TICKS(BUTTON_SAMPLE_MS));
        if (gpio_get_level(WAKE_BUTTON_GPIO) != level) {
            return false;
        }
    }
    return true;
}

static bool wifi_setup_requested(TickType_t wake_tick)
{
    const TickType_t window = pdMS_TO_TICKS(SETUP_PRESS_WINDOW_MS);
    const TickType_t debounce = pdMS_TO_TICKS(BUTTON_SAMPLE_MS * BUTTON_STABLE_SAMPLES);
    const TickType_t hold = pdMS_TO_TICKS(SETUP_HOLD_MS);
    TickType_t sample_since = wake_tick;
    TickType_t pressed_at = wake_tick;
    // EXT0 already detected a low level. Count new presses after the first release.
    int stable_level = 0;
    int sampled_level = stable_level;
    unsigned presses = 0;
    ESP_LOGI(TAG, "Button wake-up GPIO%d; setup counter starts at 0", WAKE_BUTTON_GPIO);

    for (;;) {
        const TickType_t now = xTaskGetTickCount();
        const TickType_t elapsed = now - wake_tick;
        const int level = gpio_get_level(WAKE_BUTTON_GPIO);
        if (level != sampled_level) {
            sampled_level = level;
            sample_since = now;
        } else if (level != stable_level && now - sample_since >= debounce) {
            stable_level = level;
            if (level == 0) {
                ++presses;
                pressed_at = now;
                ESP_LOGI(TAG, "Button pressed GPIO%d=0 presses=%u", WAKE_BUTTON_GPIO, presses);
            } else {
                ESP_LOGI(TAG, "Button released GPIO%d=1 presses=%u", WAKE_BUTTON_GPIO, presses);
            }
        }

        // Let an eligible hold finish even if the press window expires during the hold.
        const bool holding = stable_level == 0 && presses >= SETUP_MIN_PRESSES;
        if (holding && level == 0 && now - pressed_at >= hold) {
            ESP_LOGI(TAG, "Wi-Fi setup hold confirmed presses=%u hold_ms=%d", presses, SETUP_HOLD_MS);
            return true;
        }
        if (!holding && elapsed >= window) {
            ESP_LOGI(TAG, "Wi-Fi setup window ended presses=%u", presses);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_SAMPLE_MS));
    }
}

static void enter_deep_sleep(void)
{
    ESP_ERROR_CHECK(rtc_gpio_pullup_en(WAKE_BUTTON_GPIO));
    ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(WAKE_BUTTON_GPIO));
    ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(WAKE_BUTTON_GPIO, 0));
    while (!button_is_stable(1)) {
        // EXT0 is level-triggered. Wait for the button to be released.
    }
    ESP_LOGI(TAG, "RC522 gate GPIO%d=%d after power-off (expected 1)",
             RFID_POWER_GPIO, gpio_get_level(RFID_POWER_GPIO));
    // Leave the pad high-impedance so the external pull-up controls the gate in sleep.
    ESP_ERROR_CHECK(gpio_set_direction(RFID_POWER_GPIO, GPIO_MODE_DISABLE));
    ESP_ERROR_CHECK(rtc_gpio_isolate(RFID_POWER_GPIO));
    ESP_LOGI(TAG, "Entering deep sleep");
    esp_deep_sleep_start();
}

static esp_err_t read_battery_mv(uint16_t *battery_mv)
{
    adc_unit_t unit;
    adc_channel_t channel;
    ESP_RETURN_ON_ERROR(adc_oneshot_io_to_channel(BAT_ADC_GPIO, &unit, &channel),
                        TAG, "Map battery ADC");

    adc_oneshot_unit_handle_t adc = NULL;
    adc_cali_handle_t cal = NULL;
    const adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = unit};
    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = BAT_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    const adc_cali_line_fitting_config_t cal_cfg = {
        .unit_id = unit,
        .atten = BAT_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
        .default_vref = 1100,  // Used when eFuse calibration is unavailable.
    };
    int raw_sum = 0;
    int adc_mv;
    esp_err_t ret = adc_oneshot_new_unit(&unit_cfg, &adc);
    if (ret != ESP_OK) {
        return ret;
    }

    ESP_GOTO_ON_ERROR(adc_oneshot_config_channel(adc, channel, &chan_cfg), done, TAG,
                      "Configure battery ADC");
    ESP_GOTO_ON_ERROR(adc_cali_create_scheme_line_fitting(&cal_cfg, &cal), done, TAG,
                      "Calibrate battery ADC");

    for (int i = 0; i < BAT_SAMPLES; ++i) {
        int raw;
        ESP_GOTO_ON_ERROR(adc_oneshot_read(adc, channel, &raw), done, TAG,
                          "Read battery ADC");
        raw_sum += raw;
    }

    ESP_GOTO_ON_ERROR(adc_cali_raw_to_voltage(cal, (raw_sum + BAT_SAMPLES / 2) / BAT_SAMPLES,
                                             &adc_mv),
                      done, TAG, "Convert battery ADC");
    *battery_mv = (adc_mv * (BAT_R1_KOHM + BAT_R2_KOHM) + BAT_R2_KOHM / 2) / BAT_R2_KOHM;

done:
    if (cal != NULL) {
        adc_cali_delete_scheme_line_fitting(cal);
    }
    adc_oneshot_del_unit(adc);
    return ret;
}

static uint8_t battery_percent(uint16_t battery_mv)
{
    if (battery_mv <= BAT_EMPTY_MV) {
        return 0;
    }
    if (battery_mv >= BAT_FULL_MV) {
        return 100;
    }
    const int span = BAT_FULL_MV - BAT_EMPTY_MV;
    return ((battery_mv - BAT_EMPTY_MV) * 100 + span / 2) / span;
}

static void on_card_state(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    QueueHandle_t card_queue = arg;
    const rc522_picc_state_changed_event_t *event = data;
    if (event->picc->state == RC522_PICC_STATE_ACTIVE) {
        xQueueSend(card_queue, &event->picc->uid, 0);
    }
}

static esp_err_t scan_card(rc522_picc_uid_t *uid, TickType_t budget)
{
    const TickType_t start = xTaskGetTickCount();
    QueueHandle_t card_queue = xQueueCreate(1, sizeof(*uid));
    if (card_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = RFID_MOSI_GPIO,
        .miso_io_num = RFID_MISO_GPIO,
        .sclk_io_num = RFID_SCK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
    };
    const rc522_spi_config_t spi_cfg = {
        .host_id = SPI3_HOST,
        .dev_config = {
            .clock_speed_hz = 1000000,
            .spics_io_num = RFID_CS_GPIO,
        },
        .rst_io_num = RFID_RST_GPIO,
    };
    rc522_driver_handle_t driver = NULL;
    rc522_handle_t scanner = NULL;
    bool bus_ready = false;
    bool driver_ready = false;
    esp_err_t ret = gpio_set_level(RFID_POWER_GPIO, 0);
    if (ret != ESP_OK) {
        goto done;
    }
    vTaskDelay(pdMS_TO_TICKS(30));

    ESP_GOTO_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_DISABLED),
                      done, TAG, "Start RFID SPI");
    bus_ready = true;
    ESP_GOTO_ON_ERROR(rc522_spi_create(&spi_cfg, &driver), done, TAG, "Create RC522 driver");
    ESP_GOTO_ON_ERROR(rc522_driver_install(driver), done, TAG, "Install RC522 driver");
    driver_ready = true;

    const rc522_config_t scanner_cfg = {.driver = driver, .poll_interval_ms = 75};
    ESP_GOTO_ON_ERROR(rc522_create(&scanner_cfg, &scanner), done, TAG, "Create RC522 scanner");
    ESP_GOTO_ON_ERROR(rc522_register_events(scanner, RC522_EVENT_PICC_STATE_CHANGED,
                                           on_card_state, card_queue),
                      done, TAG, "Register card events");
    ESP_GOTO_ON_ERROR(rc522_start(scanner), done, TAG, "Start card scan");
    // Count driver startup toward the scan window.
    const TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed < budget) {
        xQueueReceive(card_queue, uid, budget - elapsed);
    }

done:
    if (scanner != NULL) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(rc522_destroy(scanner));
    }
    if (driver_ready) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(rc522_driver_uninstall(driver));
    }
    if (driver != NULL) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(rc522_driver_destroy(driver));
    }
    if (bus_ready) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(spi_bus_free(SPI3_HOST));
    }
    // Float the signal lines before turning off the RC522 supply.
    const gpio_config_t idle_pins = {
        .pin_bit_mask = (1ULL << RFID_CS_GPIO) | (1ULL << RFID_SCK_GPIO) |
                        (1ULL << RFID_MOSI_GPIO) | (1ULL << RFID_MISO_GPIO) |
                        (1ULL << RFID_RST_GPIO) | (1ULL << RFID_IRQ_GPIO),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&idle_pins));
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_set_level(RFID_POWER_GPIO, 1));
    vQueueDelete(card_queue);
    return ret;
}

static void track_cards(rfid_status_t *status, TickType_t wake_tick)
{
    const TickType_t timeout = pdMS_TO_TICKS(FIRST_CARD_TIMEOUT_MS);
    const TickType_t elapsed = xTaskGetTickCount() - wake_tick;
    rc522_picc_uid_t uid = {0};
    esp_err_t err = ESP_OK;
    if (elapsed < timeout) {
        err = scan_card(&uid, timeout - elapsed);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Initial RFID scan failed: %s", esp_err_to_name(err));
        status->state = RFID_READER_ERROR;
        return;
    }
    if (uid.length == 0) {
        status->state = RFID_NO_CARD_TIMEOUT;
        return;
    }

    TickType_t sample_tick = xTaskGetTickCount();
    for (;;) {
        if (uid.length != 0) {
            status->uid_len = uid.length;
            memcpy(status->uid, uid.value, uid.length);
            status->misses = 0;
            status->state = RFID_PRESENT;
            ESP_LOG_BUFFER_HEX("RFID UID", uid.value, uid.length);
        } else {
            ++status->misses;
            if (status->misses == RFID_REMOVAL_MISSES) {
                status->uid_len = 0;
                status->state = RFID_REMOVED;
                return;
            }
            status->state = RFID_CHECKING_REMOVAL;
            ESP_LOGI(TAG, "RFID misses: %u/%u", status->misses, RFID_REMOVAL_MISSES);
        }
        rfid_ble_publish(status);

        xTaskDelayUntil(&sample_tick, pdMS_TO_TICKS(RFID_SAMPLE_INTERVAL_MS));
        uid.length = 0;
        err = scan_card(&uid, pdMS_TO_TICKS(RFID_SAMPLE_WINDOW_MS));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Periodic RFID scan failed: %s", esp_err_to_name(err));
            status->uid_len = 0;
            status->state = RFID_READER_ERROR;
            return;
        }
    }
}

#else

static esp_ble_scan_params_t scan_params = {
    .scan_type = BLE_SCAN_TYPE_ACTIVE,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
    .scan_interval = 0x50,
    .scan_window = 0x30,
    .scan_duplicate = BLE_SCAN_DUPLICATE_DISABLE,
};

static void scan_gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        if (param->scan_param_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gap_start_scanning(0));
        } else {
            ESP_LOGE(TAG, "BLE scan setup failed: %d", param->scan_param_cmpl.status);
        }
        break;
    case ESP_GAP_BLE_SCAN_START_COMPLETE_EVT:
        if (param->scan_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(TAG, "BLE scan start failed: %d", param->scan_start_cmpl.status);
        }
        break;
    case ESP_GAP_BLE_SCAN_RESULT_EVT:
        if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT &&
            esp_ble_is_ibeacon_packet(param->scan_rst.ble_adv, param->scan_rst.adv_data_len)) {
            const esp_ble_ibeacon_t *beacon = (const esp_ble_ibeacon_t *)param->scan_rst.ble_adv;
            ESP_LOGI(TAG, "iBeacon major=%u minor=%u measured_power=%d RSSI=%d",
                     ENDIAN_CHANGE_U16(beacon->ibeacon_vendor.major),
                     ENDIAN_CHANGE_U16(beacon->ibeacon_vendor.minor),
                     beacon->ibeacon_vendor.measured_power, param->scan_rst.rssi);
            ESP_LOG_BUFFER_HEX("iBeacon address", param->scan_rst.bda, ESP_BD_ADDR_LEN);
            ESP_LOG_BUFFER_HEX("iBeacon UUID", beacon->ibeacon_vendor.proximity_uuid, ESP_UUID_LEN_128);
        }
        break;
    default:
        break;
    }
}

#endif

static void init_ble(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());
}

void app_main(void)
{
#if IBEACON_MODE == IBEACON_SENDER
    const TickType_t button_start = xTaskGetTickCount();
    ESP_ERROR_CHECK(rtc_gpio_deinit(WAKE_BUTTON_GPIO));
    const gpio_config_t button_cfg = {
        .pin_bit_mask = 1ULL << WAKE_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button_cfg));
    // Release the RTC pad from the previous sleep, with the digital output preloaded off.
    ESP_ERROR_CHECK(gpio_set_level(RFID_POWER_GPIO, 1));
    ESP_ERROR_CHECK(rtc_gpio_hold_dis(RFID_POWER_GPIO));
    const gpio_config_t power_cfg = {
        .pin_bit_mask = 1ULL << RFID_POWER_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&power_cfg));

    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0 && wifi_setup_requested(button_start)) {
        ESP_LOGI(TAG, "Wi-Fi setup gesture detected");
        ESP_ERROR_CHECK_WITHOUT_ABORT(wifi_setup_run());
        enter_deep_sleep();
        return;
    }

    const TickType_t wake_tick = xTaskGetTickCount();
    rfid_status_t status = {
        .state = RFID_SEARCHING,
        .battery_percent = UINT8_MAX,
    };
    esp_err_t err = read_battery_mv(&status.battery_mv);
    if (err == ESP_OK) {
        status.battery_percent = battery_percent(status.battery_mv);
        ESP_LOGI(TAG, "Battery: %u mV, %u%%", status.battery_mv, status.battery_percent);
    } else {
        ESP_LOGW(TAG, "Battery reading failed: %s", esp_err_to_name(err));
    }

    init_ble();
    status.session = (uint16_t)esp_random();
    err = rfid_ble_init();
    if (err == ESP_OK) {
        rfid_ble_publish(&status);
        ESP_ERROR_CHECK_WITHOUT_ABORT(rfid_ble_broadcast(false, &status));
        err = rfid_ble_open();
        ota_confirm_boot(err == ESP_OK);
        ESP_ERROR_CHECK_WITHOUT_ABORT(err);
        track_cards(&status, wake_tick);
        rfid_ble_publish(&status);
        rfid_ble_close();
        ESP_ERROR_CHECK_WITHOUT_ABORT(rfid_ble_broadcast(true, &status));
    } else {
        ESP_LOGE(TAG, "BLE RFID service failed: %s", esp_err_to_name(err));
        ota_confirm_boot(false);
    }
    ESP_ERROR_CHECK(esp_bluedroid_disable());
    ESP_ERROR_CHECK(esp_bluedroid_deinit());
    ESP_ERROR_CHECK(esp_bt_controller_disable());
    ESP_ERROR_CHECK(esp_bt_controller_deinit());
    rfid_ble_deinit();

    uint32_t ota_request;
    if (rfid_ble_ota_request(&ota_request)) {
        if (status.battery_percent < OTA_MIN_BATTERY_PERCENT || status.battery_percent == UINT8_MAX) {
            ESP_LOGW(TAG, "OTA skipped: battery must be at least %d%% and ADC valid", OTA_MIN_BATTERY_PERCENT);
        } else {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_bt_mem_release(ESP_BT_MODE_BLE));
            err = ota_update_run(ota_request);
            if (err == ESP_OK) {
                esp_restart();
            }
            if (err != ESP_ERR_NOT_FINISHED) {
                ESP_LOGW(TAG, "OTA not installed: %s", esp_err_to_name(err));
            }
        }
    }
    enter_deep_sleep();
#else
    init_ble();
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(scan_gap_cb));
    ESP_ERROR_CHECK(esp_ble_gap_set_scan_params(&scan_params));
    ota_confirm_boot(true);
#endif
}
