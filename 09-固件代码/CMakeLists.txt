# 回声小怪兽 · ESP-IDF 工程根 CMakeLists
# 目标芯片 ESP32-S3（ESP32-S3-WROOM-1-N8R8），SDK 固定 ESP-IDF v5.3.x。
# 用法见 README.md：idf.py set-target esp32s3 && idf.py build flash monitor
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(echo_monster)
