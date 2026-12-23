# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.13)
include(${PICO_SDK_PATH}/pico_sdk_init.cmake)
project(rp2350_sdk_probe C CXX ASM)
pico_sdk_init()
add_executable(flash-sdk main.c)
target_link_libraries(flash-sdk pico_stdlib)
pico_enable_stdio_usb(flash-sdk 0)
pico_enable_stdio_uart(flash-sdk 0)
