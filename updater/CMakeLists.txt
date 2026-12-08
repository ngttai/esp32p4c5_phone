cmake_minimum_required(VERSION 3.16)

# Small SD-card updater, flashed into the 1 MB `factory` partition (../partitions.csv, shared with the phone).
# It must NOT use the board BSP component (esp_hosted, esp_video, LVGL): the display is driven directly.
set(EXTRA_COMPONENT_DIRS
    ${CMAKE_CURRENT_LIST_DIR}/../components/update_core
    ${CMAKE_CURRENT_LIST_DIR}/../components/esp_driver_sdmmc)

set(PROJECT_VER "1")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(updater)
