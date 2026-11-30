cmake_minimum_required(VERSION 3.16)
set(LVGL_VERSION 9.5.0)
set(ENV{LVGL_VERSION} 9.5.0)
set(PROJECT_VER "0.9.11")
# Cubot build:  idf.py -B build_cubot -DCUBOT=1 -DSDKCONFIG=sdkconfig_cubot build
# Same code, the Cubot face instead of the fish-tank watch face, "Jarvis" wake word, English AI.
if(CUBOT)
    set(PROJECT_VER "1.4.1-cubot")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.cubot")
    add_compile_definitions(CUBOT_BUILD=1)
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(fishwatch)
