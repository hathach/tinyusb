cmake_minimum_required(VERSION 3.20)

include(${CMAKE_CURRENT_SOURCE_DIR}/../../../hw/bsp/family_support.cmake)
project(audio_host_for_cm108 C CXX ASM)
family_initialize_project(${PROJECT_NAME} ${CMAKE_CURRENT_LIST_DIR})

option(PICO_PIO_USB_AUDIO "Enable isochronous capture and playback over Pico-PIO-USB" OFF)
if (NOT PICO_PIO_USB_AUDIO)
  return()
endif()

add_executable(${PROJECT_NAME})
set(audio_host_src ${CMAKE_CURRENT_SOURCE_DIR}/../../host/audio_host/src)
target_sources(${PROJECT_NAME} PRIVATE src/main.c ${audio_host_src}/audio_app.c)
target_include_directories(${PROJECT_NAME} PRIVATE src ${audio_host_src})
family_configure_dual_usb_example(${PROJECT_NAME} noos)
target_compile_definitions(${PROJECT_NAME} PRIVATE
  PIO_USB_HOST_ISOCHRONOUS=1
  PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS=1
  PICO_STDIO_USB_STDOUT_TIMEOUT_US=0
  PICO_ENABLE_USB_RESET_VIA_BAUD_RATE=0
  )
pico_enable_stdio_usb(${PROJECT_NAME} 1)
