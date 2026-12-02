idf_component_register(SRCS "esp_ibeacon_api.c"
                            "ibeacon_demo.c"
                            "rfid_ble.c"
                            "wifi_setup.c"
                            "ota_update.c"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES bt nvs_flash esp_adc esp_driver_gpio esp_driver_spi rc522
                                  esp_event esp_http_server esp_netif esp_wifi lwip
                                  app_update esp_app_format esp_http_client esp_timer json mbedtls)
