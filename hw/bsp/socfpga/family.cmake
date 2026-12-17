# SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
# SPDX-License-Identifier: MIT
#
# This file is part of the TinyUSB stack.

include_guard(GLOBAL)

if (NOT BOARD)
  set(BOARD agilex5)
endif ()

include(${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}/board.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/socfpga_sdk_import.cmake)

if (SOCFPGA_SDK_FETCHED)
  if (NOT DEFINED SOC)
    set(SOC AGILEX5)
  endif ()
  if (NOT DEFINED CORE)
    set(CORE A55)
  endif ()
  include(${SOCFPGA_SDK_SOURCE_DIR}/tools/target_socfpga.cmake)
  set(FREERTOS_CONFIG_HEADER_PATH
    ${SOCFPGA_SDK_SOURCE_DIR}/FreeRTOS/Demo/SOCFPGA)

  foreach(LANGUAGE C CXX ASM)
    find_program(SOCFPGA_${LANGUAGE}_COMPILER_PATH
      NAMES ${CMAKE_${LANGUAGE}_COMPILER})
    if (NOT SOCFPGA_${LANGUAGE}_COMPILER_PATH)
      message(FATAL_ERROR
        "Could not find SoCFPGA ${LANGUAGE} compiler: ${CMAKE_${LANGUAGE}_COMPILER}")
    endif ()
    set(CMAKE_${LANGUAGE}_COMPILER "${SOCFPGA_${LANGUAGE}_COMPILER_PATH}"
      CACHE FILEPATH "" FORCE)
  endforeach ()
endif ()

set(FAMILY_MCUS AGILEX5)

if (NOT DEFINED RHPORT_DEVICE)
  set(RHPORT_DEVICE 0)
endif ()

if (NOT DEFINED RHPORT_DEVICE_SPEED)
  set(RHPORT_DEVICE_SPEED OPT_MODE_HIGH_SPEED)
endif ()
if (NOT DEFINED RHPORT_HOST_SPEED)
  set(RHPORT_HOST_SPEED OPT_MODE_HIGH_SPEED)
endif ()

# the board lists the host controllers its SoC has (board.cmake: SOCFPGA_HCD_SUPPORTED, default all)
if (NOT DEFINED SOCFPGA_HCD_SUPPORTED)
  set(SOCFPGA_HCD_SUPPORTED dwc2 dwc3 both)
endif ()
list(GET SOCFPGA_HCD_SUPPORTED -1 SOCFPGA_HCD_DEFAULT)
set(SOCFPGA_HCD "${SOCFPGA_HCD_DEFAULT}" CACHE STRING "SoC FPGA host controller driver: ${SOCFPGA_HCD_SUPPORTED}")
set_property(CACHE SOCFPGA_HCD PROPERTY STRINGS ${SOCFPGA_HCD_SUPPORTED})
if (NOT SOCFPGA_HCD IN_LIST SOCFPGA_HCD_SUPPORTED)
  message(FATAL_ERROR "SOCFPGA_HCD=${SOCFPGA_HCD} is not supported on ${BOARD}: use one of ${SOCFPGA_HCD_SUPPORTED}")
endif ()
option(SOCFPGA_HCD_WERROR "Build the TinyUSB library with -Wall -Wextra -Werror" OFF)

if (SOCFPGA_HCD STREQUAL "dwc2")
  set(SOCFPGA_HCD_DWC2 1)
  set(SOCFPGA_HCD_DWC3 0)
elseif (SOCFPGA_HCD STREQUAL "dwc3")
  set(SOCFPGA_HCD_DWC2 0)
  set(SOCFPGA_HCD_DWC3 1)
elseif (SOCFPGA_HCD STREQUAL "both")
  set(SOCFPGA_HCD_DWC2 1)
  set(SOCFPGA_HCD_DWC3 1)
else ()
  message(FATAL_ERROR "SOCFPGA_HCD must be dwc2, dwc3 or both (got '${SOCFPGA_HCD}')")
endif ()
message(STATUS "SoC FPGA TinyUSB HCD: ${SOCFPGA_HCD}")

# Host rhport the example initializes: the USB3 SS port (owns the xHCI controller init) when DWC3 is used,
# the other ports are initialized in board_init_after_tusb()
if (NOT DEFINED RHPORT_HOST)
  if (SOCFPGA_HCD_DWC3)
    set(RHPORT_HOST 2)
  else ()
    set(RHPORT_HOST 0)
  endif ()
endif ()

get_filename_component(TINYUSB_TOP "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

# SoCFPGA USB application files shared by the SDK's USB apps (usb_main, msc_app, tusb_config.h)
set(SOCFPGA_USB_APP_DIR "${SOCFPGA_SDK_SOURCE_DIR}/drivers/usb")

# CFG_TUH_HCD_MULTI: add the sources of one host controller driver instance to TARGET, compiled with
# TUH_HCD_NAME=<NAME> and hcd_rename.h force-included (renames its hcd_* API to hcd_<NAME>_*).
# Pass every source of the driver, including helper sources. See hcd_rename.h.
function(socfpga_hcd_multi_add TARGET NAME)
  set(_srcs ${ARGN})
  target_sources(${TARGET} PRIVATE ${_srcs})
  set_property(SOURCE ${_srcs} APPEND PROPERTY COMPILE_DEFINITIONS TUH_HCD_NAME=${NAME})
  set_property(SOURCE ${_srcs} APPEND PROPERTY COMPILE_OPTIONS
    -include ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/hcd_rename.h)
endfunction()

function(socfpga_add_hcd_sources TARGET)
  target_compile_definitions(${TARGET} PUBLIC
    BOARD_TUD_MAX_SPEED=${RHPORT_DEVICE_SPEED}
    BOARD_TUH_MAX_SPEED=${RHPORT_HOST_SPEED}
    SOCFPGA_HCD_DWC2=${SOCFPGA_HCD_DWC2}
    SOCFPGA_HCD_DWC3=${SOCFPGA_HCD_DWC3}
  )

  set(SOCFPGA_DWC2_SRCS
    ${TINYUSB_TOP}/src/portable/synopsys/dwc2/hcd_dwc2.c
    ${TINYUSB_TOP}/src/portable/synopsys/dwc2/dwc2_common.c
  )

  set(SOCFPGA_DWC3_SRCS
    ${TINYUSB_TOP}/src/portable/synopsys/dwc3/hcd_dwc3.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_common.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_cap.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_commands.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_context.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_doorbell.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_endpoints.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_events.c
    ${TINYUSB_TOP}/src/portable/xhci/xhci_rings.c
  )

  if (SOCFPGA_HCD STREQUAL "both")
    target_compile_definitions(${TARGET} PUBLIC
      CFG_TUH_HCD_MULTI=1
      CFG_TUH_HCD_MULTI_COUNT=3
    )
    socfpga_hcd_multi_add(${TARGET} dwc2 ${SOCFPGA_DWC2_SRCS})
    socfpga_hcd_multi_add(${TARGET} dwc3 ${SOCFPGA_DWC3_SRCS})
    target_sources(${TARGET} PRIVATE ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/hcd_multi.c)
  elseif (SOCFPGA_HCD STREQUAL "dwc2")
    target_sources(${TARGET} PRIVATE ${SOCFPGA_DWC2_SRCS})
  else ()
    target_sources(${TARGET} PRIVATE ${SOCFPGA_DWC3_SRCS})
  endif ()

  if (SOCFPGA_HCD_WERROR)
    target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Werror)
  endif ()
endfunction()

function(socfpga_add_sdk)
  if (TARGET socfpga_drivers)
    return()
  endif ()

  if (NOT SOCFPGA_SDK_FETCHED)
    message(FATAL_ERROR
      "The SoC FPGA TinyUSB target requires the SoCFPGA SDK build "
      "(socfpga_drivers target).")
  endif ()

  if (NOT SOF_PATH)
    set(SOF_PATH "${SOCFPGA_SDK_SOURCE_DIR}/agilex5.sof")
  endif ()
  set(FREERTOS_FATFS OFF)

  # the SoC the SDK is built for (AGILEX5 or AGILEX3), as the SDK top-level CMakeLists.txt defines it
  add_compile_definitions(${SOC})

  add_library(freertos_socfpga STATIC
    ${SOCFPGA_SDK_SOURCE_DIR}/FreeRTOS/portable/GCC/ARM_AARCH64/portStandardLib.c)
  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(freertos_socfpga PRIVATE ${DEFAULT_C_FLAGS_DEBUG})
  else ()
    target_compile_options(freertos_socfpga PRIVATE ${DEFAULT_C_FLAGS_RELEASE})
  endif ()

  add_subdirectory(${SOCFPGA_SDK_SOURCE_DIR}/FreeRTOS
    ${CMAKE_BINARY_DIR}/socfpga-sdk/FreeRTOS)
  add_subdirectory(${SOCFPGA_SDK_SOURCE_DIR}/drivers
    ${CMAKE_BINARY_DIR}/socfpga-sdk/drivers)

  get_property(SOCFPGA_DRIVER_INCLUDE_DIRS
    TARGET socfpga_drivers PROPERTY INCLUDE_DIRECTORIES)
  target_include_directories(freertos_socfpga PUBLIC
    ${SOCFPGA_DRIVER_INCLUDE_DIRS})
  target_sources(freertos_socfpga PRIVATE
    $<TARGET_OBJECTS:socfpga_drivers>)
  target_link_libraries(freertos_socfpga PUBLIC freertos_kernel)

  if (SOCFPGA_HCD_DWC3)
    # FreeRTOS+FAT, integrated as in the SDK top-level CMakeLists.txt. Used by
    # family.c to load the FPGA bitstream from the SD card as in samples/usb3.
    # The SDK port links agilex5-tinyusb; the example already builds the
    # TinyUSB stack, so here it only provides the include paths.
    add_library(agilex5-tinyusb INTERFACE)
    target_compile_definitions(agilex5-tinyusb INTERFACE
      CFG_TUSB_MCU=OPT_MCU_SOCFPGA
      CFG_TUSB_OS=OPT_OS_FREERTOS
    )
    if (NOT EXISTS "${SOCFPGA_USB_APP_DIR}/msc_app.c")
      message(FATAL_ERROR "SoCFPGA USB app files not found in ${SOCFPGA_USB_APP_DIR}: "
        "use an SDK that has drivers/usb, e.g. -DFETCHCONTENT_SOURCE_DIR_SOCFPGA_SDK=<SoCFPGA SDK>")
    endif ()
    target_include_directories(agilex5-tinyusb INTERFACE
      ${SOCFPGA_USB_APP_DIR}
      ${TINYUSB_TOP}/src
      ${TINYUSB_TOP}/src/class/msc
    )

    set(FREERTOS_PLUS_FAT_FETCH_FREERTOS "OFF" CACHE STRING "" FORCE)
    set(FREERTOS_PLUS_FAT_TEST_CONFIGURATION "CUSTOM" CACHE STRING "" FORCE)
    set(FREERTOS_PLUS_FAT_PORT "A_CUSTOM_PORT" CACHE STRING "" FORCE)

    add_subdirectory(${SOCFPGA_SDK_SOURCE_DIR}/FreeRTOS/Fat-Fs/portable/SOCFPGA
      ${CMAKE_BINARY_DIR}/socfpga-sdk/Fat-Fs-port)
    add_subdirectory(${SOCFPGA_SDK_SOURCE_DIR}/FreeRTOS/Fat-Fs
      ${CMAKE_BINARY_DIR}/socfpga-sdk/Fat-Fs EXCLUDE_FROM_ALL)
    target_link_libraries(freertos_socfpga PUBLIC freertos_plus_fat freertos_plus_fat_port)

    # The SDK port builds the fetched SDK's msc_app.c, which an older SDK keeps in its own tinyusb/apps for its
    # TinyUSB version. Use the msc_app.c of SOCFPGA_USB_APP_DIR, written for this TinyUSB, instead.
    get_target_property(SOCFPGA_FAT_PORT_SRCS freertos_plus_fat_port SOURCES)
    list(TRANSFORM SOCFPGA_FAT_PORT_SRCS REPLACE "^.*/msc_app\\.c$" "${SOCFPGA_USB_APP_DIR}/msc_app.c")
    set_property(TARGET freertos_plus_fat_port PROPERTY SOURCES ${SOCFPGA_FAT_PORT_SRCS})

    # msc_app.c (in freertos_plus_fat_port) also defines the MSC
    # mount callbacks; rename them so they don't clash with the example's own.
    target_compile_definitions(freertos_plus_fat_port PRIVATE
      tuh_msc_mount_cb=apps_tuh_msc_mount_cb
      tuh_msc_umount_cb=apps_tuh_msc_umount_cb
    )
    target_sources(freertos_socfpga PRIVATE
      ${SOCFPGA_SDK_SOURCE_DIR}/samples/common/socfpga_mmc.c)
    target_include_directories(freertos_socfpga PUBLIC
      ${SOCFPGA_SDK_SOURCE_DIR}/samples/common)
  endif ()
endfunction()

if (TARGET socfpga_drivers)
  add_subdirectory(${TINYUSB_TOP}/src ${CMAKE_CURRENT_BINARY_DIR}/tinyusb)
  add_library(agilex5-tinyusb STATIC)
  target_compile_definitions(agilex5-tinyusb PUBLIC
    CFG_TUSB_MCU=OPT_MCU_SOCFPGA
    CFG_TUSB_OS=OPT_OS_FREERTOS
  )
  target_include_directories(agilex5-tinyusb PUBLIC
    ${FREERTOS_TOP_DIR}/drivers/usb_otg
    ${TINYUSB_TOP}/src
    ${TINYUSB_TOP}/src/class/msc
    ${TINYUSB_TOP}/src/common
    ${SOCFPGA_USB_APP_DIR}
    ${TINYUSB_TOP}/src/portable/synopsys/dwc3
    ${TINYUSB_TOP}/src/portable/synopsys/dwc2
    ${TINYUSB_TOP}/src/portable/xhci
  )
  tinyusb_target_add(agilex5-tinyusb)
  socfpga_add_hcd_sources(agilex5-tinyusb)
  target_link_libraries(agilex5-tinyusb PRIVATE socfpga_drivers m)
endif ()

set(TINYUSB_WARNS -Wno-unused-function -Wno-missing-prototypes -Wno-strict-prototypes -Wno-old-style-declaration -Wno-undef -Wno-unused-variable -Wno-redundant-decls)

function(family_configure_host_example TARGET RTOS)
  socfpga_add_sdk()
  #family_configure_common(${TARGET} ${RTOS})

  target_sources(${TARGET} PRIVATE
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/family.c
  )
  target_include_directories(${TARGET} PUBLIC
    ${TINYUSB_TOP}/hw
    ${TINYUSB_TOP}/src/common
    ${TINYUSB_TOP}/src/class/msc
    ${TINYUSB_TOP}/src/portable/xhci
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/boards/${BOARD}
  )
  target_compile_definitions(${TARGET} PUBLIC
    CFG_TUSB_MCU=OPT_MCU_SOCFPGA
    CFG_TUSB_OS=OPT_OS_FREERTOS
    BOARD_TUH_RHPORT=${RHPORT_HOST}
    SOCFPGA_USB3_HS_PORT=1
    SOCFPGA_USB3_SS_PORT=2
  )

  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(freertos_socfpga PRIVATE ${DEFAULT_C_FLAGS_DEBUG})
    target_compile_options(${TARGET} PRIVATE ${DEFAULT_C_FLAGS_DEBUG} ${TINYUSB_WARNS})
  else ()
    target_compile_options(freertos_socfpga PRIVATE ${DEFAULT_C_FLAGS_RELEASE})
    target_compile_options(${TARGET} PRIVATE ${DEFAULT_C_FLAGS_RELEASE} ${TINYUSB_WARNS})
  endif ()

  # compile flags from the command line (tools/build.py --cflag), as family_configure_common() applies them
  if (DEFINED CFLAGS_CLI)
    separate_arguments(CFLAGS_CLI)
    target_compile_options(${TARGET} PUBLIC ${CFLAGS_CLI})
  endif ()

  family_add_tinyusb(${TARGET} OPT_MCU_SOCFPGA)
  socfpga_add_hcd_sources(${TARGET})
  target_link_libraries(${TARGET} PUBLIC
    freertos_socfpga
    freertos_kernel
    socfpga_drivers
    m
  )
  target_link_options(${TARGET} PRIVATE
    "-T${LD_FILE_GNU}"
    "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.map"
    # Examples call setbuf(stdout, NULL). With full newlib, printf on an
    # unbuffered stream goes through __sbprintf(), which hands an
    # uninitialised stack FILE lock to the FreeRTOS __retarget_lock wrappers
    # and crashes. __wrap_setbuf (family.c) keeps stdout effectively
    # unbuffered without taking that path.
    "LINKER:--wrap=setbuf"
  )

  family_add_bin_hex(${TARGET})
endfunction()
