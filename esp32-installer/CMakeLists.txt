# er6-installer — ESP32-S3 USB injection + Wi-Fi STA installer for the ER6 head unit.
# Build with ESP-IDF (tested with v5.5.x):  idf.py set-target esp32s3 && idf.py build
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(er6-installer)
