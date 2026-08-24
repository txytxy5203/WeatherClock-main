# 顶层 CMakeLists.txt —— 声明这是 ESP-IDF 工程
cmake_minimum_required(VERSION 3.16)

# 引入 ESP-IDF 的构建系统
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 声明工程名
project(esp32_weather_agent)