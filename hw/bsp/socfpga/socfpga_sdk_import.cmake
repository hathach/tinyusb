include_guard(GLOBAL)

if (DEFINED FREERTOS_TOP_DIR AND
    EXISTS "${FREERTOS_TOP_DIR}/tools/target_socfpga.cmake")
  set(SOCFPGA_SDK_SOURCE_DIR "${FREERTOS_TOP_DIR}")
else ()
  include(FetchContent)

  FetchContent_Declare(
    socfpga_sdk
    GIT_REPOSITORY https://github.com/Ignitarium-Software/freertos-socfpga.git
    GIT_TAG dd7e281ef2f2500222f00c2edf6daed71eb543f4
  )

  FetchContent_GetProperties(socfpga_sdk)
  if (NOT socfpga_sdk_POPULATED)
    FetchContent_Populate(socfpga_sdk)
  endif ()

  set(SOCFPGA_SDK_SOURCE_DIR "${socfpga_sdk_SOURCE_DIR}")
  set(SOCFPGA_SDK_FETCHED TRUE)
endif ()

if (NOT DEFINED FREERTOS_TOP_DIR)
  set(FREERTOS_TOP_DIR "${SOCFPGA_SDK_SOURCE_DIR}")
endif ()

if (NOT DEFINED LD_FILE_GNU)
  set(LD_FILE_GNU "${SOCFPGA_SDK_SOURCE_DIR}/lscript.ld")
endif ()
