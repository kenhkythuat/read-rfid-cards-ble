#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t ota_update_run(uint32_t request);
void ota_confirm_boot(bool healthy);
