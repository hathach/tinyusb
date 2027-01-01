# Apply board specific content here
set(IDF_TARGET "esp32p4")
list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")

# host on OTG FS (port0, GPIO26/27); device stays on the HS port
if (NOT DEFINED RHPORT_HOST)
  set(RHPORT_HOST 0)
endif ()
