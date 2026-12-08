idf_component_register(
    SRCS "updater_main.c" "upd_flow.c" "upd_flash.c" "upd_screen.c" "upd_hw.c" "upd_menu.c" "cache_fix.c"
    INCLUDE_DIRS "."
    REQUIRES esp_lcd esp_driver_gpio esp_driver_ledc esp_hw_support esp_mm esp_app_format esp_system
             kevincoooool__esp_lcd_st7102 update_core
             fatfs sdmmc esp_driver_sdmmc esp_driver_i2c esp_timer freertos
             kevincoooool__pmic_axp2101
             app_update bootloader_support esp_partition spi_flash mbedtls vfs
    PRIV_REQUIRES hal)

# Keep the ESP32-P4 L1 D-cache arbitration constructor (esp-idf#19369) even though nothing references cache_fix.c
# (same mechanism as the BSP, managed_components/esp32p4c5_bsp/CMakeLists.txt).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u upd_l1_dcache_round_robin")
