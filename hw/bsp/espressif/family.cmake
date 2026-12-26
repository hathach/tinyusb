include($ENV{IDF_PATH}/tools/cmake/version.cmake)
# Before 5.3.4 and 5.4.2, usb_new_phy() given a speed aborts in host role, and in device role overrides the D+/D- pulls,
# which breaks enumeration (#2943)
if ("$ENV{IDF_VERSION}" VERSION_LESS "5.3.4" OR
    ("$ENV{IDF_VERSION}" VERSION_GREATER_EQUAL "5.4" AND "$ENV{IDF_VERSION}" VERSION_LESS "5.4.2"))
  message(FATAL_ERROR "ESP-IDF >= 5.3.4 is required (>= 5.4.2 on the 5.4 branch), found $ENV{IDF_VERSION}")
endif ()

# Apply board specific content i.e IDF_TARGET must be set before project.cmake is included
include("${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}/board.cmake")
string(TOUPPER ${IDF_TARGET} FAMILY_MCUS)

# Device/host port defaults:
# - ESP32-P4 uses Port1 (highspeed)
# - ESP32-S31 uses Port0 (highspeed)
# - Other targets use Port0 and derive the default speed from RHPORT_SPEED
set(RHPORT_SPEED OPT_MODE_FULL_SPEED OPT_MODE_HIGH_SPEED)

if (NOT DEFINED RHPORT_DEVICE)
  if (IDF_TARGET STREQUAL "esp32p4")
    set(RHPORT_DEVICE 1)
  else ()
    set(RHPORT_DEVICE 0)
  endif ()
endif()

if (NOT DEFINED RHPORT_HOST)
  if (IDF_TARGET STREQUAL "esp32p4")
    set(RHPORT_HOST 1)
  else ()
    set(RHPORT_HOST 0)
  endif ()
endif()

# P4 with a native controller for each role, whichever board or override gave the ports: for only.txt
if (IDF_TARGET STREQUAL "esp32p4" AND NOT RHPORT_DEVICE EQUAL RHPORT_HOST)
  list(APPEND FAMILY_MCUS ESP32P4_DUAL)
endif ()

if (NOT DEFINED RHPORT_DEVICE_SPEED)
  if (IDF_TARGET STREQUAL "esp32s31")
    set(RHPORT_DEVICE_SPEED OPT_MODE_HIGH_SPEED)
  else ()
    list(GET RHPORT_SPEED ${RHPORT_DEVICE} RHPORT_DEVICE_SPEED)
  endif ()
endif ()
if (NOT DEFINED RHPORT_HOST_SPEED)
  if (IDF_TARGET STREQUAL "esp32s31")
    set(RHPORT_HOST_SPEED OPT_MODE_HIGH_SPEED)
  else ()
    list(GET RHPORT_SPEED ${RHPORT_HOST} RHPORT_HOST_SPEED)
  endif ()
endif ()

# Add example src and bsp directories
set(EXTRA_COMPONENT_DIRS "src" "${CMAKE_CURRENT_LIST_DIR}/boards" "${CMAKE_CURRENT_LIST_DIR}/components")
set(SDKCONFIG ${CMAKE_BINARY_DIR}/sdkconfig)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
