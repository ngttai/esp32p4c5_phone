idf_component_register(
    SRCS "main.cpp" "jpeg_full_range.c"
    INCLUDE_DIRS "."
    REQUIRES phone_common_net phone_app_settings phone_app_level phone_app_camera phone_app_gallery phone_app_weather phone_app_files phone_app_music phone_app_video phone_app_second_screen phone_app_usb_camera phone_app_assistant phone_app_radio phone_app_recorder phone_app_led_rgb phone_boot_splash nvs_flash esp_app_format esp_driver_dma esp_hal_dma soc)

target_compile_options(${COMPONENT_LIB} PUBLIC -Wno-missing-field-initializers)

# JPEG decoder colour in full range (JFIF), jpeg_full_range.c
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=dma2d_configure_color_space_conversion"
                      "-Wl,-u,__wrap_dma2d_configure_color_space_conversion")

# Function to get component library
function(get_component_library component_name output_var)
    # Get the exact component name
    idf_build_get_property(build_components BUILD_COMPONENTS)
    set(TARGET_COMPONENT "")
    foreach(COMPONENT ${build_components})
        if(COMPONENT MATCHES "${component_name}" OR COMPONENT MATCHES "espressif__${component_name}")
            set(TARGET_COMPONENT ${COMPONENT})
            break()
        endif()
    endforeach()

    # Get the component library
    if(TARGET_COMPONENT STREQUAL "")
        message(FATAL_ERROR "Component '${component_name}' not found.")
    else()
        idf_component_get_property(COMPONENT_LIB ${TARGET_COMPONENT} COMPONENT_LIB)
        set(${output_var} ${COMPONENT_LIB} PARENT_SCOPE)
    endif()
endfunction()

get_component_library("lvgl" LVGL_LIB)
target_compile_options(
    ${LVGL_LIB}
    PUBLIC
        "-Wno-attributes"
)
