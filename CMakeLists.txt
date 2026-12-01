cmake_minimum_required(VERSION 3.22.1)

# 默认构建目标为 esp32c3；可通过 -D IDF_TARGET=esp32s3 或环境变量 IDF_TARGET 切换
if(NOT DEFINED ENV{IDF_TARGET} AND NOT DEFINED IDF_TARGET)
    set(IDF_TARGET "esp32c3")
endif()

# 固件版本号统一以 components/idf_config/include/idf_config.h 中的 IDF_FW_VERSION 为准
file(READ "${CMAKE_CURRENT_LIST_DIR}/components/idf_config/include/idf_config.h" _idf_cfg_hdr)
string(REGEX MATCH "IDF_FW_VERSION = \"([0-9A-Za-z.\\-]+)\"" _ver_match "${_idf_cfg_hdr}")
if(CMAKE_MATCH_1)
    set(PROJECT_VER "${CMAKE_MATCH_1}")
else()
    set(PROJECT_VER "1.1.8")
endif()

# 原生 ESP-IDF 固件工程入口；Arduino fallback 已移除。
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sms_forwarding_idf)
