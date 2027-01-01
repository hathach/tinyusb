include_guard()

set(CH32_FAMILY ch32v30x)
set(SDK_DIR ${TOP}/hw/mcu/wch/ch32v307)
set(SDK_SRC_DIR ${SDK_DIR}/EVT/EXAM/SRC)

# include board specific
include(${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}/board.cmake)

# toolchain set up
set(CMAKE_SYSTEM_CPU rv32imac-ilp32 CACHE INTERNAL "System Processor")
set(CMAKE_TOOLCHAIN_FILE ${TOP}/examples/build_system/cmake/toolchain/riscv_${TOOLCHAIN}.cmake)

set(FAMILY_MCUS CH32V307 CACHE INTERNAL "")
set(OPENOCD_OPTION "-f ${CMAKE_CURRENT_LIST_DIR}/wch-riscv.cfg")

if (NOT DEFINED RHPORT_HOST)
  set(RHPORT_HOST 1)
endif ()

# Drop the usbfs default an older family.cmake cached under this help string, unless a -D set it (recorded by
# sysview_record_command_line, which that family.cmake already had); usbhs there was the user's -D.
get_property(_wch_host_usbip_help CACHE WCH_HOST_USBIP PROPERTY HELPSTRING)
if (_wch_host_usbip_help STREQUAL "WCH host controller: usbfs or usbhs" AND "$CACHE{WCH_HOST_USBIP}" STREQUAL usbfs
    AND NOT "WCH_HOST_USBIP" IN_LIST SYSVIEW_COMMAND_LINE_VARS)
  unset(WCH_HOST_USBIP CACHE)
endif ()
unset(_wch_host_usbip_help)

# Host defaults to the controller SPEED leaves free (USBFS when SPEED is unset), so dual mode builds.
if (NOT DEFINED WCH_HOST_USBIP)
  if (DEFINED SPEED AND NOT SPEED STREQUAL high)
    set(WCH_HOST_USBIP usbhs)
  else ()
    set(WCH_HOST_USBIP usbfs)
  endif ()
endif ()
if (NOT WCH_HOST_USBIP MATCHES "^(usbfs|usbhs)$")
  message(FATAL_ERROR "WCH_HOST_USBIP must be usbfs or usbhs")
endif ()

# SPEED selects the device controller. Default to the other IP for dual mode.
if (NOT DEFINED SPEED)
  if (WCH_HOST_USBIP STREQUAL usbhs)
    set(SPEED full)
  else ()
    set(SPEED high)
  endif ()
endif()

#------------------------------------
# Startup & Linker script
#------------------------------------
if (NOT DEFINED LD_FILE_GNU)
set(LD_FILE_GNU ${CMAKE_CURRENT_LIST_DIR}/linker/ch32v30x.ld)
endif ()
set(LD_FILE_Clang ${LD_FILE_GNU})
if (NOT DEFINED STARTUP_FILE_GNU)
set(STARTUP_FILE_GNU ${SDK_SRC_DIR}/Startup/startup_${CH32_FAMILY}_D8C.S)
endif ()
set(STARTUP_FILE_Clang ${STARTUP_FILE_GNU})

#------------------------------------
# Board Target
#------------------------------------
function(family_add_board BOARD_TARGET)
  add_library(${BOARD_TARGET} STATIC
    ${SDK_SRC_DIR}/Core/core_riscv.c
    ${SDK_SRC_DIR}/Peripheral/src/${CH32_FAMILY}_gpio.c
    ${SDK_SRC_DIR}/Peripheral/src/${CH32_FAMILY}_misc.c
    ${SDK_SRC_DIR}/Peripheral/src/${CH32_FAMILY}_rcc.c
    ${SDK_SRC_DIR}/Peripheral/src/${CH32_FAMILY}_usart.c
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${CH32_FAMILY}_it.c
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/system_${CH32_FAMILY}.c
    )
  target_include_directories(${BOARD_TARGET} PUBLIC
    ${SDK_SRC_DIR}/Core
    ${SDK_SRC_DIR}/Peripheral/inc
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
    )
  update_board(${BOARD_TARGET})

  if (CMAKE_C_COMPILER_ID STREQUAL "GNU")
    target_compile_options(${BOARD_TARGET} PUBLIC
      -msmall-data-limit=8
      -mno-save-restore
      -fmessage-length=0
      -fsigned-char
      )
  endif ()
endfunction()

#------------------------------------
# Functions
#------------------------------------
# The controller of each role, per example (the board target is shared by every example of a configure):
# HOST_USBIP usbfs|usbhs, DEVICE_SPEED high (USBHS) or full (USBFS), on host rhport TUH_RHPORT
function(family_set_usb_roles TARGET HOST_USBIP DEVICE_SPEED TUH_RHPORT)
  if (HOST_USBIP STREQUAL usbhs)
    target_compile_definitions(${TARGET} PUBLIC CFG_TUH_WCH_USBIP_USBHS=1)
    if (NOT DEFINED BOARD_TUH_MAX_SPEED)
      set(BOARD_TUH_MAX_SPEED OPT_MODE_HIGH_SPEED)
    endif ()
  else ()
    if (NOT DEFINED BOARD_TUH_MAX_SPEED)
      set(BOARD_TUH_MAX_SPEED OPT_MODE_FULL_SPEED)
    endif ()
  endif ()
  target_compile_definitions(${TARGET} PUBLIC
    BOARD_TUH_RHPORT=${TUH_RHPORT}
    BOARD_TUH_MAX_SPEED=${BOARD_TUH_MAX_SPEED}
    )
  if (DEVICE_SPEED STREQUAL high)
    target_compile_definitions(${TARGET} PUBLIC
      CFG_TUD_WCH_USBIP_USBHS=1
      BOARD_TUD_MAX_SPEED=OPT_MODE_HIGH_SPEED
      )
  else ()
    target_compile_definitions(${TARGET} PUBLIC
      CFG_TUD_WCH_USBIP_USBFS=1
      BOARD_TUD_MAX_SPEED=OPT_MODE_FULL_SPEED
      )
  endif ()
endfunction()

function(family_configure_example TARGET RTOS)
  family_configure_wch_example(${TARGET} ${RTOS} ${WCH_HOST_USBIP} ${SPEED} ${RHPORT_HOST})
endfunction()

# Device and host both on USBHS, port 0, switched at run time: the USBHS vector dispatches on the controller's
# mode (family.c), the DCD and HCD each deinit the controller for the other
function(family_configure_dual_role_example TARGET RTOS)
  target_compile_definitions(${TARGET} PUBLIC BOARD_DUAL_ROLE_SINGLE_PORT)
  family_configure_wch_example(${TARGET} ${RTOS} usbhs high 0)
endfunction()

function(family_configure_wch_example TARGET RTOS HOST_USBIP DEVICE_SPEED TUH_RHPORT)
  family_set_usb_roles(${TARGET} ${HOST_USBIP} ${DEVICE_SPEED} ${TUH_RHPORT})
  family_configure_common(${TARGET} ${RTOS})
  family_add_tinyusb(${TARGET} OPT_MCU_CH32V307)

  if (SYSVIEW)
    # Work around lib/SEGGER_RTT's generic RISC-V lock trapping on WCH's QingKe core, see the header.
    target_compile_options(${TARGET} PUBLIC -include ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sysview_rtt_conf.h)
  endif ()

  target_sources(${TARGET} PUBLIC
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/family.c
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/debug_uart.c
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../board.c
    ${TOP}/src/portable/wch/usbhs_v1/dcd_wch_usbhs_v1.c
    ${TOP}/src/portable/wch/usbhs_v1/hcd_wch_usbhs_v1.c
    ${TOP}/src/portable/wch/usbfs/dcd_wch_usbfs.c
    ${TOP}/src/portable/wch/usbfs/hcd_wch_usbfs.c
    ${STARTUP_FILE_${CMAKE_C_COMPILER_ID}}
    )
  target_include_directories(${TARGET} PUBLIC
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../
    ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/boards/${BOARD}
    )

  if (CMAKE_C_COMPILER_ID STREQUAL "GNU")
    target_link_options(${TARGET} PUBLIC
      -nostartfiles
      --specs=nosys.specs --specs=nano.specs
      -Wl,--defsym=__FLASH_SIZE=${LD_FLASH_SIZE}
      -Wl,--defsym=__RAM_SIZE=${LD_RAM_SIZE}
      "LINKER:--script=${LD_FILE_GNU}"
      )
  elseif (CMAKE_C_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "Clang is not supported")
  elseif (CMAKE_C_COMPILER_ID STREQUAL "IAR")
    target_link_options(${TARGET} PUBLIC
      "LINKER:--config=${LD_FILE_IAR}"
      )
  endif ()

  set_source_files_properties(${STARTUP_FILE_${CMAKE_C_COMPILER_ID}} PROPERTIES
    SKIP_LINTING ON
    COMPILE_OPTIONS -w)

  # Flashing
  family_add_bin_hex(${TARGET})
  family_flash_openocd(${TARGET})
  family_flash_wlink_rs(${TARGET})
endfunction()
