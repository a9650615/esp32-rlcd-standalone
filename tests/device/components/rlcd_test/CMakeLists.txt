set(srcs inject.c)
set(wraps gpio_get_level gpio_isr_handler_add gpio_intr_enable gpio_intr_disable
          esp_wifi_connect lwip_getaddrinfo)
if(CONFIG_RLCD_TEST_QEMU)
    list(APPEND srcs qemu_peripherals.c)
    list(APPEND wraps
        spi_bus_initialize spi_bus_free esp_lcd_new_panel_io_spi
        esp_lcd_panel_io_del esp_lcd_panel_io_tx_param esp_lcd_panel_io_tx_color
        i2c_new_master_bus i2c_master_bus_add_device i2c_master_probe
        i2c_master_transmit i2c_master_receive i2c_master_transmit_receive
        adc_oneshot_new_unit adc_oneshot_config_channel adc_oneshot_read
        adc_cali_create_scheme_curve_fitting adc_cali_raw_to_voltage
        esp_pm_configure
        esp_netif_create_default_wifi_sta esp_netif_create_default_wifi_ap
        esp_wifi_init esp_wifi_start esp_wifi_stop esp_wifi_disconnect
        esp_wifi_set_mode esp_wifi_get_mode esp_wifi_set_config esp_wifi_set_ps
        esp_wifi_get_mac)
else()
    list(APPEND wraps lwip_connect)
endif()
idf_component_register(SRCS ${srcs}
    PRIV_REQUIRES driver esp_lcd esp_adc esp_wifi esp_eth esp_netif esp_event
                  esp_timer esp_partition esp_pm lwip mbedtls)
foreach(symbol ${wraps})
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${symbol}")
endforeach()
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u rlcd_test_inject")
