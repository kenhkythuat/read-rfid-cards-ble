#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    RFID_SEARCHING = 0,
    RFID_PRESENT,
    RFID_CHECKING_REMOVAL,
    RFID_NO_CARD_TIMEOUT,
    RFID_REMOVED,
    RFID_READER_ERROR,
} rfid_state_t;

typedef struct {
    rfid_state_t state;
    uint8_t misses;
    uint16_t session;
    uint16_t battery_mv;
    uint8_t battery_percent;
    uint8_t uid_len;
    uint8_t uid[10];
} rfid_status_t;

esp_err_t rfid_ble_init(void);
esp_err_t rfid_ble_broadcast(bool sleeping, const rfid_status_t *status);
esp_err_t rfid_ble_open(void);
void rfid_ble_publish(const rfid_status_t *status);
void rfid_ble_close(void);
void rfid_ble_deinit(void);
bool rfid_ble_ota_request(uint32_t *request);
