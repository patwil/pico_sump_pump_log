cmake_minimum_required(VERSION 3.13...3.27)

set(PICO_SDK_PATH "$ENV{PICO_SDK_PATH}")

message(STATUS "PICO_SDK_PATH='${PICO_SDK_PATH}'")

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(PICO_DEOPTIMIZED_DEBUG 1)
else()
  set(PICO_DEOPTIMIZED_DEBUG 0)
endif()

# Windows Pico builds need this file before project defined.
if(CMAKE_HOST_WIN32)
  include(${PICO_SDK_PATH}/pico_sdk_init.cmake)
endif()

set(CMAKE_SUPPRESS_DEVELOPER_WARNINGS 1 CACHE BOOL "" FORCE)

# Let caller override: -DPICO_BOARD=...
set(PICO_BOARD pico_w CACHE STRING "Pico board")
set(FREERTOS_KERNEL_PATH $ENV{FREERTOS_SRC_PATH})

include_directories(${CMAKE_CURRENT_LIST_DIR})
include(pico_sdk_import.cmake)

project(pico_sump_log C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

message(STATUS "CMAKE_PROJECT_NAME = ${CMAKE_PROJECT_NAME}")

pico_sdk_init()

include(FetchContent)

# --- FreeRTOSConfig.h provider (MUST exist before importing FreeRTOS) ---
add_library(freertos_config INTERFACE)
target_include_directories(freertos_config SYSTEM INTERFACE
  ${CMAKE_CURRENT_LIST_DIR}/include    # FreeRTOSConfig.h is here
)

target_compile_definitions(freertos_config INTERFACE
  projCOVERAGE_TEST=0
)

set(FREERTOS_HEAP "4" CACHE STRING "" FORCE)

if(NOT DEFINED PICO_BOARD OR PICO_BOARD STREQUAL "")
  message(FATAL_ERROR "PICO_BOARD is not set. Configure with -DPICO_BOARD=pico_w (etc).")
endif()
message("PICO_BOARD = ${PICO_BOARD}")

if(PICO_BOARD MATCHES "^pico(_w)?$")
  # Import the RP2040 port (creates FreeRTOS-Kernel and FreeRTOS-Kernel-Heap4)
  include(${FREERTOS_KERNEL_PATH}/portable/ThirdParty/GCC/RP2040/FreeRTOS_Kernel_import.cmake)
elseif(PICO_BOARD MATCHES "^pico2(_w)?$")
  # Import the RP2350 ARM port (creates FreeRTOS-Kernel and FreeRTOS-Kernel-Heap4)
  include(${FREERTOS_KERNEL_PATH}/portable/ThirdParty/GCC/RP2350_ARM_NTZ/FreeRTOS_Kernel_import.cmake)
else()
  message(FATAL_ERROR "Unsupported PICO_BOARD='${PICO_BOARD}'.")
endif()

# Set User Agent for WiFi boards
if(PICO_BOARD STREQUAL "pico_w")
  set(USER_AGENT_VALUE "pico")
elseif(PICO_BOARD STREQUAL "pico2_w")
  set(USER_AGENT_VALUE "pico2")
endif()

# Only define USER_AGENT if USER_AGENT_VALUE was set above
if(DEFINED USER_AGENT_VALUE AND NOT USER_AGENT_VALUE STREQUAL "")
  add_compile_definitions(USER_AGENT="${USER_AGENT_VALUE}")
endif()

add_executable(pico_sump_log
  src/pico_sump_log.c
  src/sump_log_net.c
  src/pump_state_mon.c
  src/led_controller.c
  src/pico_tls.c
  src/rx_circular_buffer.c
  src/freertos_hooks.c
  src/freertos_assert.c
  src/ping.c
)

# Some things are better not shared, so we can put them
# in a private header file, which is ignored by git.
set(PRIVATE_HEADER ${CMAKE_SOURCE_DIR}/include/private/private_defs.h)
if(EXISTS "${PRIVATE_HEADER}")
  message("USE_PRIVATE_INCLUDE")
  add_compile_definitions(USE_PRIVATE_INCLUDE)
endif()

# Wireless network SSID and password (from environment vars) are cached in header file.
#
# Create header file doesn't exist.
#
set(WIFI_HEADER "${CMAKE_BINARY_DIR}/generated/wifi_config.h")
if(NOT EXISTS "${WIFI_HEADER}")
  if(NOT DEFINED ENV{PICO_WIFI_SSID} OR "$ENV{PICO_WIFI_SSID}" STREQUAL "")
    message(FATAL_ERROR "PICO_WIFI_SSID env var be be set to a non-empty string.")
  endif()
  if(NOT DEFINED ENV{PICO_WIFI_PASSWORD} OR "$ENV{PICO_WIFI_PASSWORD}" STREQUAL "")
    message(FATAL_ERROR "PICO_WIFI_PASSWORD env var must be set to a non-empty string.")
  endif()
endif()

if(CMAKE_HOST_WIN32)
  set(MKWIFIHEADER_COMMAND
      powershell.exe
      -NoProfile
      -ExecutionPolicy Bypass
      -File "${CMAKE_SOURCE_DIR}/scripts/mkssidheader.ps1"
  )
else()
  set(MKWIFIHEADER_COMMAND
    bash "${CMAKE_SOURCE_DIR}/scripts/mkssidheader.sh"
  )
endif()

add_custom_command(
  OUTPUT "${WIFI_HEADER}"
  COMMAND ${MKWIFIHEADER_COMMAND}
          "$ENV{PICO_WIFI_SSID}"
          "$ENV{PICO_WIFI_PASSWORD}"
          "${WIFI_HEADER}"
  DEPENDS
    "${CMAKE_SOURCE_DIR}/scripts/mkssidheader.sh"
    "${CMAKE_SOURCE_DIR}/scripts/mkssidheader.ps1"
  COMMENT "Generating Wi-Fi credentials header"
  VERBATIM
)

add_custom_target(generate_wifi_header
  DEPENDS "${WIFI_HEADER}"
)

add_dependencies(pico_sump_log generate_wifi_header)

#
# HTTPS server CA certificate.
#
# HTTPS_HOST is supplied by the user as an environment variable.
#
# Unlike the Wi-Fi credentials and database API-key headers,
# https_ca_cert.h is generated during CMake configuration rather
# than as a build target.
#
# mkcaheader follows the HTTPS server's certificate chain to its
# self-signed root CA. Therefore routine renewal of the server's
# leaf certificate does not require the Pico firmware to be rebuilt.
#
# The generated header is regenerated when:
#
#   - https_ca_cert.h does not exist
#   - HTTPS_HOST has changed
#   - the selected mkcaheader script has changed
#
# The hostname and generator hash are cached separately in this
# build directory, so separate build directories can use different
# HTTPS hosts without interfering with one another.
#

if(NOT DEFINED ENV{HTTPS_HOST}
   OR "$ENV{HTTPS_HOST}" STREQUAL "")
  message(FATAL_ERROR
    "HTTPS_HOST env var must be set to a non-empty string.")
endif()

set(HTTPS_HOST "$ENV{HTTPS_HOST}")

set(HTTPS_GENERATED_DIR
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

set(HTTPS_CA_HEADER
  "${HTTPS_GENERATED_DIR}/https_ca_cert.h"
)

set(HTTPS_CA_HOST_FILE
  "${HTTPS_GENERATED_DIR}/https_ca_host.txt"
)

set(HTTPS_CA_GENERATOR_HASH_FILE
  "${HTTPS_GENERATED_DIR}/https_ca_generator.sha256"
)

file(MAKE_DIRECTORY "${HTTPS_GENERATED_DIR}")


#
# Select the mkcaheader implementation appropriate for the build
# host.
#
if(CMAKE_HOST_WIN32)

  set(MKCAHEADER_SCRIPT
    "${CMAKE_SOURCE_DIR}/scripts/mkcaheader.ps1"
  )

  set(MKCAHEADER_COMMAND
    powershell.exe
    -NoProfile
    -ExecutionPolicy Bypass
    -File "${MKCAHEADER_SCRIPT}"
  )

else()

  set(MKCAHEADER_SCRIPT
    "${CMAKE_SOURCE_DIR}/scripts/mkcaheader.sh"
  )

  set(MKCAHEADER_COMMAND
    bash "${MKCAHEADER_SCRIPT}"
  )

endif()


if(NOT EXISTS "${MKCAHEADER_SCRIPT}")
  message(FATAL_ERROR
    "HTTPS CA generator does not exist: ${MKCAHEADER_SCRIPT}")
endif()


#
# If the selected generator script changes, make CMake reconfigure.
# The SHA256 comparison below will then regenerate the header.
#
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${MKCAHEADER_SCRIPT}"
)


#
# Hash the selected generator script.
#
file(
  SHA256
  "${MKCAHEADER_SCRIPT}"
  MKCAHEADER_SCRIPT_SHA256
)


#
# Determine whether the HTTPS CA header needs to be regenerated.
#
set(REGENERATE_HTTPS_CA FALSE)
set(HTTPS_CA_REGEN_REASON "")


if(NOT EXISTS "${HTTPS_CA_HEADER}")

  set(REGENERATE_HTTPS_CA TRUE)
  set(HTTPS_CA_REGEN_REASON
    "HTTPS CA header does not exist")

endif()


#
# Check which host was used to generate the existing header.
#
if(NOT REGENERATE_HTTPS_CA)

  if(NOT EXISTS "${HTTPS_CA_HOST_FILE}")

    set(REGENERATE_HTTPS_CA TRUE)
    set(HTTPS_CA_REGEN_REASON
      "HTTPS host cache does not exist")

  else()

    file(
      READ
      "${HTTPS_CA_HOST_FILE}"
      CACHED_HTTPS_HOST
    )

    string(
      STRIP
      "${CACHED_HTTPS_HOST}"
      CACHED_HTTPS_HOST
    )

    if(NOT CACHED_HTTPS_HOST STREQUAL HTTPS_HOST)

      set(REGENERATE_HTTPS_CA TRUE)
      set(HTTPS_CA_REGEN_REASON
        "HTTPS_HOST changed from '${CACHED_HTTPS_HOST}' to '${HTTPS_HOST}'")

    endif()

  endif()

endif()


#
# Check whether the generator script changed since the existing
# certificate header was produced.
#
if(NOT REGENERATE_HTTPS_CA)

  if(NOT EXISTS "${HTTPS_CA_GENERATOR_HASH_FILE}")

    set(REGENERATE_HTTPS_CA TRUE)
    set(HTTPS_CA_REGEN_REASON
      "HTTPS CA generator hash does not exist")

  else()

    file(
      READ
      "${HTTPS_CA_GENERATOR_HASH_FILE}"
      CACHED_MKCAHEADER_SCRIPT_SHA256
    )

    string(
      STRIP
      "${CACHED_MKCAHEADER_SCRIPT_SHA256}"
      CACHED_MKCAHEADER_SCRIPT_SHA256
    )

    if(NOT CACHED_MKCAHEADER_SCRIPT_SHA256
       STREQUAL MKCAHEADER_SCRIPT_SHA256)

      set(REGENERATE_HTTPS_CA TRUE)
      set(HTTPS_CA_REGEN_REASON
        "HTTPS CA generator script changed")

    endif()

  endif()

endif()


#
# Generate the certificate header at configure time.
#
# mkcaheader writes the completed header atomically, so a failure
# does not leave a partially generated https_ca_cert.h.
#
if(REGENERATE_HTTPS_CA)

  message(STATUS
    "Generating HTTPS CA certificate header for ${HTTPS_HOST}")
  message(STATUS
    "Reason: ${HTTPS_CA_REGEN_REASON}")

  execute_process(
    COMMAND
      ${MKCAHEADER_COMMAND}
      "${HTTPS_HOST}"
      "${HTTPS_CA_HEADER}"

    RESULT_VARIABLE
      MKCAHEADER_RESULT

    OUTPUT_VARIABLE
      MKCAHEADER_STDOUT

    ERROR_VARIABLE
      MKCAHEADER_STDERR
  )


  if(NOT MKCAHEADER_RESULT EQUAL 0)

    if(NOT "${MKCAHEADER_STDOUT}" STREQUAL "")
      message(STATUS
        "mkcaheader stdout:\n${MKCAHEADER_STDOUT}")
    endif()

    if(NOT "${MKCAHEADER_STDERR}" STREQUAL "")
      message(STATUS
        "mkcaheader stderr:\n${MKCAHEADER_STDERR}")
    endif()

    message(FATAL_ERROR
      "Failed to generate HTTPS CA certificate "
      "for '${HTTPS_HOST}'")

  endif()


  #
  # Cache the configuration only after mkcaheader completes
  # successfully.
  #
  file(
    WRITE
    "${HTTPS_CA_HOST_FILE}"
    "${HTTPS_HOST}\n"
  )

  file(
    WRITE
    "${HTTPS_CA_GENERATOR_HASH_FILE}"
    "${MKCAHEADER_SCRIPT_SHA256}\n"
  )

else()

  message(STATUS
    "Using cached HTTPS CA certificate for ${HTTPS_HOST}")

endif()

# Database API key (from environment vars) is cached in header file.
#
# Create header file doesn't exist.
#
set(DB_API_KEY_HEADER "${CMAKE_BINARY_DIR}/generated/db_api_key.h")
if(NOT EXISTS "${DB_API_KEY_HEADER}")
  if(NOT DEFINED ENV{DB_API_KEY} OR "$ENV{DB_API_KEY}" STREQUAL "")
    message(FATAL_ERROR "DB_API_KEY env var must be set to a non-empty string.")
  endif()
endif()

if(CMAKE_HOST_WIN32)
  set(MKDBAPIKEYHEADER_COMMAND
      powershell.exe
      -NoProfile
      -ExecutionPolicy Bypass
      -File "${CMAKE_SOURCE_DIR}/scripts/mkdbapikeyheader.ps1"
  )
else()
  set(MKDBAPIKEYHEADER_COMMAND
    bash "${CMAKE_SOURCE_DIR}/scripts/mkdbapikeyheader.sh"
  )
endif()


add_custom_command(
  OUTPUT "${DB_API_KEY_HEADER}"
  COMMAND ${MKDBAPIKEYHEADER_COMMAND}
          "$ENV{DB_API_KEY}"
          "${DB_API_KEY_HEADER}"
  DEPENDS
    "${CMAKE_SOURCE_DIR}/scripts/mkdbapikeyheader.sh"
    "${CMAKE_SOURCE_DIR}/scripts/mkdbapikeyheader.ps1"
  COMMENT "Generating Database API key header"
  VERBATIM
)

add_custom_target(generate_db_api_key_header
  DEPENDS "${DB_API_KEY_HEADER}"
)

add_dependencies(pico_sump_log generate_db_api_key_header)

target_include_directories(pico_sump_log PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}
  ${CMAKE_CURRENT_LIST_DIR}/include
  ${CMAKE_CURRENT_LIST_DIR}/generated
  # Mbed TLS port includes
  #
  #   Internal headers for the Mbed TLS port provided with lwIP. They are not
  #   typically in the pre-processor search path, but are required when using
  #   underlying Mbed TLS interfaces not exposed by the Mbed TLS port (more
  #   specifically, casting for an `mbedtls_ssl_set_hostname` call for Server
  #   Name Indication TLS extension configuration).
  #
  ${PICO_LWIP_PATH}/src/apps/altcp_tls/
  ${PICO_SDK_PATH}/src/rp2_common/hardware_adc/include
)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
  CYW43_TASK_STACK_SIZE=2048
  FREERTOS_CONFIG
)

target_link_libraries(${CMAKE_PROJECT_NAME}
  pico_stdlib
  hardware_adc
  pico_cyw43_arch_lwip_sys_freertos  # Wi-Fi + lwIP + FreeRTOS glue
  pico_lwip_mbedtls                  # lwIP <-> mbedTLS TLS glue (altcp_tls_*)
  pico_mbedtls                       # mbedTLS itself (mbedtls_ssl_set_hostname, etc.)
  pico_lwip_iperf
  FreeRTOS-Kernel
  FreeRTOS-Kernel-Heap4
)


# --- Doxygen documentation target ---
#
# Build with:
#
#   cmake --build <build-dir> --target docs
#
#   e.g. for debug build: cmake --build/Debug --target docs
#
# Generated HTML will be written to:
#
#   <build-dir>/docs/html/index.html
#
#   e.g. for debug build: build/Debug/docs/html/index.html
#
# The docs target is always created. If Doxygen is not installed, building the
# target prints a useful error instead of Ninja reporting "unknown target".
#

find_package(Doxygen QUIET)

if(DOXYGEN_FOUND)
  set(DOXYGEN_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/docs)
  set(DOXYGEN_PROJECT_NAME ${CMAKE_PROJECT_NAME})
  set(DOXYGEN_RECURSIVE YES)
  set(DOXYGEN_EXTRACT_ALL YES)
  set(DOXYGEN_EXTRACT_STATIC YES)
  set(DOXYGEN_GENERATE_HTML YES)
  set(DOXYGEN_GENERATE_LATEX NO)
  set(DOXYGEN_GENERATE_XML NO)
  set(DOXYGEN_QUIET YES)

  doxygen_add_docs(docs
    ${CMAKE_CURRENT_LIST_DIR}/include
    ${CMAKE_CURRENT_LIST_DIR}/src
    COMMENT "Generate Doxygen HTML documentation"
  )
else()
  add_custom_target(docs
    COMMAND ${CMAKE_COMMAND} -E echo "Doxygen was not found when this build directory was configured."
    COMMAND ${CMAKE_COMMAND} -E echo "Install Doxygen, then re-run CMake before building the docs target."
    COMMAND ${CMAKE_COMMAND} -E false
    COMMENT "Doxygen is required to generate documentation"
  )
endif()

# UART stdio (Debug Probe), disable USB stdio
pico_enable_stdio_uart(${CMAKE_PROJECT_NAME} 1)
pico_enable_stdio_usb(${CMAKE_PROJECT_NAME} 0)

# Define a macro only for Debug builds
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
  $<$<CONFIG:Debug>:PICO_DEBUG=1>
  $<$<CONFIG:Debug>:PICO_DEBUG_KEEP_TIMER_RUNNING=1>
  $<$<CONFIG:Debug>:PICO_DEBUG_MEMMON=1>
)

pico_add_extra_outputs(${CMAKE_PROJECT_NAME})
