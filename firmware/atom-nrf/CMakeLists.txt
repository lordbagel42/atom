cmake_minimum_required(VERSION 3.20.0)

# particle: under the Particle bootloader at 0x30000. mcuboot: on a board
# whose Particle bootloader was replaced with MCUboot (mcuboot_layout.dtsi).
# mcuboot-test: under MCUboot running as the Particle application
# (mcuboot_test_layout.dtsi). install-mcuboot: under the Particle bootloader,
# replacing it with MCUboot (ATOM_MCUBOOT_BIN) when Atom installs an MCUboot
# image (src/ota/install_mcuboot.cpp).
set(ATOM_BOOTLOADER particle CACHE STRING
  "Bootloader the image runs under: particle, mcuboot, mcuboot-test or install-mcuboot")
set(D ${CMAKE_CURRENT_LIST_DIR})
if(ATOM_BOOTLOADER STREQUAL "mcuboot")
  set(DTC_OVERLAY_FILE "${D}/mcuboot_layout.dtsi;${D}/mcuboot.overlay")
  list(APPEND EXTRA_CONF_FILE ${D}/mcuboot.conf)
elseif(ATOM_BOOTLOADER STREQUAL "mcuboot-test")
  set(DTC_OVERLAY_FILE "${D}/mcuboot_test_layout.dtsi;${D}/mcuboot.overlay")
  list(APPEND EXTRA_CONF_FILE ${D}/mcuboot.conf ${D}/mcuboot_test.conf)
elseif(ATOM_BOOTLOADER STREQUAL "install-mcuboot")
  set(DTC_OVERLAY_FILE "${D}/app.overlay;${D}/mcuboot_install.overlay")
  list(APPEND EXTRA_CONF_FILE ${D}/mcuboot_install.conf)
elseif(ATOM_BOOTLOADER STREQUAL "particle")
  set(DTC_OVERLAY_FILE ${D}/app.overlay)
else()
  message(FATAL_ERROR "unknown ATOM_BOOTLOADER ${ATOM_BOOTLOADER}")
endif()
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}.overlay)
  list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}.overlay)
endif()
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}.conf)
  list(APPEND EXTRA_CONF_FILE ${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}.conf)
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(atom_nrf)

include(FetchContent)
FetchContent_Declare(ArduinoJson
  GIT_REPOSITORY https://github.com/bblanchon/ArduinoJson.git
  GIT_TAG v7.4.3
  GIT_SHALLOW TRUE
)
FetchContent_GetProperties(ArduinoJson)
if(NOT arduinojson_POPULATED)
  FetchContent_Populate(ArduinoJson)
endif()

# String, Print and Stream for the Arduino API (src/arduino supplies the rest).
FetchContent_Declare(ArduinoCoreAPI
  GIT_REPOSITORY https://github.com/arduino/ArduinoCore-API.git
  GIT_TAG 0f4e57ea193a00163ae59f0f0ff478feae7eb5db
)
FetchContent_GetProperties(ArduinoCoreAPI)
if(NOT arduinocoreapi_POPULATED)
  FetchContent_Populate(ArduinoCoreAPI)
endif()

# The Atom SDK, the same library the ESP32 and ESP8266 build, and the sketch
# that uses it.
set(ATOM_SDK ${CMAKE_CURRENT_LIST_DIR}/../sdk/src)
if(CONFIG_CHIP)
  set(ATOM_DEFAULT_SKETCH matter_light.cpp)
else()
  set(ATOM_DEFAULT_SKETCH sketch.cpp)
endif()
set(ATOM_SKETCH ${CMAKE_CURRENT_LIST_DIR}/sketch/${ATOM_DEFAULT_SKETCH} CACHE FILEPATH "The sketch to build")
file(GLOB ATOM_SDK_SOURCES ${ATOM_SDK}/*.cpp)

target_sources(app PRIVATE
  ${ATOM_SKETCH}
  ${ATOM_SDK_SOURCES}
  src/arduino/wiring.cpp
  src/arduino/WebSocketsClient.cpp
  src/arduino/Adafruit_NeoPixel.cpp
  src/arduino/console.cpp
  src/arduino/WiFi.cpp
  ${arduinocoreapi_SOURCE_DIR}/api/String.cpp
  ${arduinocoreapi_SOURCE_DIR}/api/Print.cpp
  ${arduinocoreapi_SOURCE_DIR}/api/Stream.cpp
  ${arduinocoreapi_SOURCE_DIR}/api/IPAddress.cpp
  ${arduinocoreapi_SOURCE_DIR}/api/Common.cpp
  src/board.cpp
  src/shell.c
  src/atom/mesh.cpp
  src/ota/ota.cpp
  src/particle/bootloader.c
)
target_sources_ifdef(CONFIG_ATOM_ESP32_NCP app PRIVATE src/ncp/esp32_ncp.c src/ncp/gsm0710.c)
target_sources_ifdef(CONFIG_ATOM_WS_UPLINK app PRIVATE src/atom/ws_uplink.cpp)
target_sources_ifdef(CONFIG_ATOM_CONNECT_GATEWAY app PRIVATE src/atom/connect_gateway.cpp)
target_sources_ifdef(CONFIG_ATOM_CONNECT_NODE app PRIVATE src/atom/connect_node.cpp)
# A node's frames travel as lines of at most ATOM_CONNECT_MAX_LINE (2 KB);
# its telemetry batches must leave room for that.
if(CONFIG_ATOM_CONNECT_NODE)
  target_compile_definitions(app PRIVATE ATOM_TELEMETRY_FRAME_BYTES=1536)
endif()
target_include_directories(app PRIVATE src src/arduino src/particle src/atom src/ota ${ATOM_SDK}
  ${arduinojson_SOURCE_DIR}/src ${arduinocoreapi_SOURCE_DIR})
string(REPLACE "particle_" "" ATOM_PLATFORM ${BOARD})
target_compile_definitions(app PRIVATE FIRMWARE_VERSION="${CONFIG_ATOM_FIRMWARE_VERSION}"
  ATOM_PLATFORM="${ATOM_PLATFORM}" ARDUINO=10819)

# Particle's LittleFS v1, quiet and without a heap: its buffers are static.
set_source_files_properties(src/ota/littlefs1/lfs.c src/ota/littlefs1/lfs_util.c PROPERTIES
  COMPILE_DEFINITIONS "LFS_NO_DEBUG;LFS_NO_WARN;LFS_NO_ERROR;LFS_NO_MALLOC")

if(CONFIG_CHIP)
  include(${ZEPHYR_CONNECTEDHOMEIP_MODULE_DIR}/config/nrfconnect/app/enable-gnu-std.cmake)
  include(${ZEPHYR_NRF_MODULE_DIR}/samples/matter/common/cmake/data_model.cmake)
  set(MATTER_COMMON ${ZEPHYR_NRF_MODULE_DIR}/samples/matter/common/src)
  target_include_directories(app PRIVATE ${MATTER_COMMON} matter matter/zap src/matter)
  target_sources(app PRIVATE
    src/matter/matter.cpp
    ${MATTER_COMMON}/app/task_executor.cpp
    ${MATTER_COMMON}/app/matter_init.cpp
    ${MATTER_COMMON}/app/matter_event_handler.cpp
    ${MATTER_COMMON}/clusters/cluster_init.cpp
  )
  zephyr_linker_sources(SECTIONS ${MATTER_COMMON}/clusters/cluster_init.ld)
  ncs_configure_data_model()
endif()

if(ATOM_BOOTLOADER MATCHES "^mcuboot")
  return()
endif()

if(CONFIG_ATOM_INSTALL_MCUBOOT)
  set(ATOM_MCUBOOT_BIN "" CACHE FILEPATH "MCUboot (zephyr.bin) built with mcuboot/mcuboot.conf")
  set(ATOM_MCUBOOT_KEY ${ZEPHYR_MCUBOOT_MODULE_DIR}/root-ec-p256.pem CACHE FILEPATH
    "The key MCUboot checks images with")
  if(NOT EXISTS "${ATOM_MCUBOOT_BIN}")
    message(FATAL_ERROR "install-mcuboot needs -DATOM_MCUBOOT_BIN=<MCUboot zephyr.bin>")
  endif()
  set(gen ${CMAKE_BINARY_DIR}/atom_install)
  add_custom_command(
    OUTPUT ${gen}/mcuboot_blob.inc ${gen}/mcuboot_pubkey.inc
    COMMAND ${CMAKE_COMMAND} -E make_directory ${gen}
    COMMAND ${PYTHON_EXECUTABLE} ${D}/scripts/mcuboot_install_gen.py ${ATOM_MCUBOOT_BIN}
            ${ATOM_MCUBOOT_KEY} ${gen}/mcuboot_blob.inc ${gen}/mcuboot_pubkey.inc
    DEPENDS ${ATOM_MCUBOOT_BIN} ${ATOM_MCUBOOT_KEY} ${D}/scripts/mcuboot_install_gen.py
  )
  target_sources(app PRIVATE src/ota/install_mcuboot.cpp)
  target_link_libraries(app PRIVATE MCUBOOT_BOOTUTIL)
  target_include_directories(app PRIVATE ${gen})
  set_source_files_properties(src/ota/install_mcuboot.cpp PROPERTIES
    OBJECT_DEPENDS "${gen}/mcuboot_blob.inc;${gen}/mcuboot_pubkey.inc")
endif()

# The Particle bootloader's module header, and its DCT, where OTA queues updates.
target_sources(app PRIVATE
  src/ota/particle_dct.cpp
  src/ota/littlefs1/lfs.c
  src/ota/littlefs1/lfs_util.c
  src/particle/module_info.c
)

zephyr_linker_sources(ROM_START SORT_KEY 0x1particle src/particle/module_info.ld)

set(ATOM_IMAGE ${CMAKE_BINARY_DIR}/zephyr/atom-${BOARD}.bin)
add_custom_command(
  OUTPUT ${ATOM_IMAGE}
  COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/scripts/particle_module.py
          ${CMAKE_BINARY_DIR}/zephyr/zephyr.bin ${ATOM_IMAGE}
  DEPENDS ${CMAKE_BINARY_DIR}/zephyr/zephyr.bin ${CMAKE_CURRENT_LIST_DIR}/scripts/particle_module.py
)
add_custom_target(atom_image ALL DEPENDS ${ATOM_IMAGE})
