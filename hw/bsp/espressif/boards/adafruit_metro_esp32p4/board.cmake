# Apply board specific content here
set(IDF_TARGET "esp32p4")
list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")

# Chip v3.x and older chips cannot share an image. The default is for early boards (v0.1 to v1.99)
if (ESP32P4_REV3)
  if ("$ENV{IDF_VERSION}" VERSION_LESS "5.5.3")
    message(FATAL_ERROR "ESP32P4_REV3 requires ESP-IDF >= 5.5.3, found $ENV{IDF_VERSION}")
  endif ()
  list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.rev3")
endif ()
