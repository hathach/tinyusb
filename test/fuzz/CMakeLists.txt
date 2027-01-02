cmake_minimum_required(VERSION 3.20)

project(tinyusb_fuzz C CXX)

cmake_path(SET TOP NORMALIZE ${CMAKE_CURRENT_LIST_DIR}/../..)
set(TINYUSB_FUZZ_TARGET "" CACHE STRING "Harness to configure: cdc, msc, msc_bot, net, net_ncm, net_dhcp_dns, usbh_enum, msch_open or hid_parse; empty for all")

if (NOT CMAKE_C_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "fuzz harnesses need clang: configure with CC=clang CXX=clang++")
endif ()

# OSS-Fuzz (LIB_FUZZING_ENGINE defined) owns the engine, sanitizer, coverage and optimisation flags through
# CFLAGS/CXXFLAGS; its trunk clang also gains warnings over time, so -Werror is local only.
if (DEFINED ENV{LIB_FUZZING_ENGINE})
  separate_arguments(FUZZ_ENGINE UNIX_COMMAND "$ENV{LIB_FUZZING_ENGINE}")
  set(FUZZ_OPTIONS "")
else ()
  set(FUZZ_ENGINE -fsanitize=fuzzer,address)
  set(FUZZ_OPTIONS -fsanitize=fuzzer-no-link,address -O1 -g -Werror)
endif ()

# unconditional so a reused build dir never keeps seed tests from an earlier local-mode configure
enable_testing()

set(FUZZ_WARNINGS
  -Wall
  -Wextra
  -Wfatal-errors
  -Wdouble-promotion
  -Wstrict-overflow
  -Wfloat-equal
  -Wundef
  -Wshadow
  -Wwrite-strings
  -Wsign-compare
  -Wmissing-format-attribute
  -Wunreachable-code
  -Wcast-align
  -Wcast-qual
  -Wnull-dereference
  -Wuninitialized
  -Wunused
  -Wredundant-decls
  -Wno-error=unreachable-code
  $<$<COMPILE_LANGUAGE:C>:-Wstrict-prototypes -Werror=implicit-function-declaration>
  $<$<COMPILE_LANGUAGE:CXX>:-Wno-c++11-narrowing>
  )

# target_link_libraries rather than link options: OSS-Fuzz's AFL, honggfuzz and centipede engines are archive paths
function(fuzz_target_common TARGET)
  target_link_libraries(${TARGET} PRIVATE ${FUZZ_ENGINE})
  # sections + gc drop stack paths whose controller hooks the harness lacks (e.g. dcd_edpt_iso_alloc); GNU ld keeps
  # them alive through the sanitizer-coverage tables, lld does not
  target_compile_options(${TARGET} PRIVATE -ffunction-sections -fdata-sections -fno-strict-aliasing ${FUZZ_WARNINGS} ${FUZZ_OPTIONS})
  target_link_options(${TARGET} PRIVATE -fuse-ld=lld -Wl,--gc-sections)
  set_target_properties(${TARGET} PROPERTIES C_STANDARD 99 CXX_STANDARD 17 LINKER_LANGUAGE CXX)
endfunction()

function(fuzz_require_lwip)
  if (NOT EXISTS ${TOP}/lib/lwip/src/include/lwip/init.h)
    message(FATAL_ERROR "lib/lwip is missing: run python3 tools/get_deps.py lib/lwip")
  endif ()
endfunction()

# Replay the seed archive once (local libFuzzer builds only; OSS-Fuzz exercises its own engines)
function(fuzz_add_seed_test NAME)
  cmake_parse_arguments(ARG "" "SEED" "" ${ARGN})
  if (DEFINED ENV{LIB_FUZZING_ENGINE})
    return()
  endif ()
  set(CORPUS ${CMAKE_CURRENT_BINARY_DIR}/corpus/${NAME})
  file(REMOVE_RECURSE ${CORPUS})
  file(MAKE_DIRECTORY ${CORPUS})
  if (ARG_SEED)
    file(ARCHIVE_EXTRACT INPUT ${ARG_SEED} DESTINATION ${CORPUS})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${ARG_SEED})
  endif ()
  add_test(NAME ${NAME}_seed_replay COMMAND ${NAME} -runs=0 ${CORPUS})
  set_tests_properties(${NAME}_seed_replay PROPERTIES TIMEOUT 300)
endfunction()

# Device stack harness driven through the synthetic controller in dcd_fuzz.cc
function(fuzz_add_device_harness NAME)
  cmake_parse_arguments(ARG "" "" "SOURCES;INCLUDES" ${ARGN})
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/device/${NAME})
  add_executable(${NAME}
    ${TOP}/src/tusb.c
    ${TOP}/src/common/tusb_fifo.c
    ${TOP}/src/device/usbd.c
    ${CMAKE_CURRENT_LIST_DIR}/dcd_fuzz.cc
    ${CMAKE_CURRENT_LIST_DIR}/fuzz.cc
    ${CMAKE_CURRENT_LIST_DIR}/usbd_fuzz.cc
    ${DIR}/src/fuzz.cc
    ${DIR}/src/usb_descriptors.cc
    ${ARG_SOURCES}
    )
  target_include_directories(${NAME} PRIVATE ${DIR}/src ${TOP}/src ${TOP}/test ${ARG_INCLUDES})
  target_compile_definitions(${NAME} PRIVATE OPT_MCU_FUZZ=1 CFG_TUSB_MCU=OPT_MCU_FUZZ _FUZZ)
  fuzz_target_common(${NAME})
endfunction()

if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "cdc")
  fuzz_add_device_harness(cdc SOURCES ${TOP}/src/class/cdc/cdc_device.c)
  fuzz_add_seed_test(cdc SEED ${CMAKE_CURRENT_LIST_DIR}/device/cdc/cdc_seed_corpus.zip)
endif ()

if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "msc")
  fuzz_add_device_harness(msc SOURCES
    ${TOP}/src/class/msc/msc_device.c
    ${CMAKE_CURRENT_LIST_DIR}/msc_fuzz.cc
    )
  fuzz_add_seed_test(msc SEED ${CMAKE_CURRENT_LIST_DIR}/device/msc/msc_seed_corpus.zip)
endif ()

if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "msc_bot")
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/device/msc_bot)
  add_executable(msc_bot ${DIR}/fuzz.c ${TOP}/src/tusb.c)
  target_include_directories(msc_bot PRIVATE ${DIR} ${TOP}/src)
  fuzz_target_common(msc_bot)
  fuzz_add_seed_test(msc_bot)
endif ()

if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "net")
  # lwIP headers only (rndis_reports.c needs netif/ethernet.h); fetched by tools/get_deps.py
  fuzz_require_lwip()
  fuzz_add_device_harness(net
    SOURCES
      ${TOP}/src/class/cdc/cdc_device.c
      ${TOP}/src/class/net/ecm_rndis_device.c
      ${TOP}/lib/networking/rndis_reports.c
      ${CMAKE_CURRENT_LIST_DIR}/net_fuzz.cc
    INCLUDES
      ${TOP}/lib/lwip/src/include
      ${TOP}/lib/networking
    )
  fuzz_add_seed_test(net)
endif ()

# NCM receive validator alone: fuzz.c #includes ncm_device.c
if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "net_ncm")
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/device/net_ncm)
  add_executable(net_ncm ${DIR}/fuzz.c ${TOP}/src/tusb.c)
  target_include_directories(net_ncm PRIVATE ${DIR} ${TOP}/src)
  fuzz_target_common(net_ncm)
  fuzz_add_seed_test(net_ncm SEED ${DIR}/net_ncm_seed_corpus.zip)
endif ()

# DHCP and DNS servers of lib/networking over lwIP's pbuf code; fuzz.c stubs the UDP API.
if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "net_dhcp_dns")
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/device/net_dhcp_dns)
  set(LWIP ${TOP}/lib/lwip/src)
  fuzz_require_lwip()
  set(LWIP_SOURCES ${LWIP}/core/def.c ${LWIP}/core/mem.c ${LWIP}/core/memp.c ${LWIP}/core/pbuf.c
    ${LWIP}/core/ipv4/ip4_addr.c)
  set_source_files_properties(${LWIP_SOURCES} PROPERTIES COMPILE_OPTIONS -w)
  add_executable(net_dhcp_dns ${DIR}/fuzz.c ${TOP}/lib/networking/dhserver.c ${TOP}/lib/networking/dnserver.c
    ${LWIP_SOURCES})
  target_include_directories(net_dhcp_dns PRIVATE ${DIR} ${TOP}/lib/networking ${LWIP}/include)
  fuzz_target_common(net_dhcp_dns)
  fuzz_add_seed_test(net_dhcp_dns SEED ${DIR}/net_dhcp_dns_seed_corpus.zip)
endif ()

# Host configuration enumeration and control-transfer stages with a synthetic HCD.
if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "usbh_enum")
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/host/usbh_enum)
  add_executable(usbh_enum ${DIR}/fuzz.c ${DIR}/callbacks.c
    ${TOP}/src/tusb.c ${TOP}/src/common/tusb_fifo.c)
  target_include_directories(usbh_enum PRIVATE ${DIR} ${TOP}/src)
  fuzz_target_common(usbh_enum)
  fuzz_add_seed_test(usbh_enum SEED ${DIR}/usbh_enum_seed_corpus.zip)
endif ()

# Host MSC msch_open() descriptor walk over the usbh core: fuzz.c #includes usbh.c and msc_host.c. msch_open_none
# rebuilds it at TUSB_VALIDATION_NONE, where its bounds checks must still hold.
if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "msch_open")
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/host/msch_open)
  foreach (NAME msch_open msch_open_none)
    add_executable(${NAME} ${DIR}/fuzz.c ${TOP}/src/tusb.c ${TOP}/src/common/tusb_fifo.c)
    target_include_directories(${NAME} PRIVATE ${DIR} ${TOP}/src)
    fuzz_target_common(${NAME})
    fuzz_add_seed_test(${NAME} SEED ${DIR}/msch_open_seed_corpus.zip)
  endforeach ()
  target_compile_definitions(msch_open_none PRIVATE CFG_TUSB_VALIDATION_LEVEL=TUSB_VALIDATION_NONE)
endif ()

# Host HID report descriptor parser alone: fuzz.c #includes hid_host.c and checks the carried Usage Page against a
# reference walk of the descriptor.
if (TINYUSB_FUZZ_TARGET STREQUAL "" OR TINYUSB_FUZZ_TARGET STREQUAL "hid_parse")
  set(DIR ${CMAKE_CURRENT_LIST_DIR}/host/hid_parse)
  add_executable(hid_parse ${DIR}/fuzz.c)
  target_include_directories(hid_parse PRIVATE ${DIR} ${TOP}/src)
  fuzz_target_common(hid_parse)
  fuzz_add_seed_test(hid_parse SEED ${DIR}/hid_parse_seed_corpus.zip)
endif ()
