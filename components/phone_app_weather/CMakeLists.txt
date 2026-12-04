idf_component_register(
    SRCS phone_app_weather.cpp phone_weather_icon.c phone_weather_bg.cpp phone_weather_cities.cpp
         meteocons_120.c meteocons_56.c
    INCLUDE_DIRS .
    REQUIRES brookesia_core esp32p4c5_bsp phone_app_settings phone_app_video esp_driver_jpeg esp_http_client esp_app_format mbedtls espressif__cjson esp_wifi esp_event nvs_flash
    WHOLE_ARCHIVE
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE -DLV_LVGL_H_INCLUDE_SIMPLE)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)
