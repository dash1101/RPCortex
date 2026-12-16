# The OS as one ESP-IDF component.
#
# The portable sources are the same files the RP2 build compiles, by path; the
# platform layer is os/esp32/*.cpp, and the Pico SDK calls the shared files
# still make are answered by os/esp32/compat (see rpc_pico_compat.h). What is
# not ported yet is left out here, and its commands come from the same stand-in
# files a Pico image without that feature uses (net_off.cpp and the rest), or
# from esp32_off.cpp, which says the ESP32 does not have it yet.
set(OS     ${CMAKE_CURRENT_LIST_DIR}/../..)
set(ESP    ${CMAKE_CURRENT_LIST_DIR}/..)
set(SPIKE  ${OS}/../loader-spike/firmware)
set(LFS    ${OS}/../littlefs)

set(RPC_CORE
    path repoindex pkgcompat fatapp tui tuikey tuilist iostat rps cmdline interrupt advice stagesink featset
    svcpolicy powerpolicy framebuf task latency lock logring crashlog idle residency pkgcache pktring sbxladder clockcfg bus
    secret protect blackbox phasetrace joblist detach perms sudo lineedit fmt civil scanint sysapps pkgindex wasmcheck
    textcore history sha256 sha512 ed25519 relsig imagecheck b64 linkreq updchan
    registry users ident persist out banner vmem arena mpu ptrcheck governor
    rheap pager autoswap
    # The HTTP client is in every image; only its transport is Wi-Fi.
    httpfetch httpparse
    # `cmd > f` streamed into the file (shell.cpp).
    redirect)
set(RPC_SHELL
    command session fs netlock apps pkg pkgrepo pkgwasm sysapps sysapps_builtin editor rpscmd text
    user help imagefeatures featurescmd swap ps logcmd devkey fsguard stock
    jobs fsinit shell tips sys diag tuiterm link iostatcmd buscmd hid usbdrive
    httpclient pkgfetch update_net
    # The stand-ins a Pico image without the feature uses: the commands exist
    # and say why they cannot run (imagefeatures.cpp, RPC_PORT_PENDING).
    bt_off blelink_off btaudio_off sd_off periph_off)

# --- the features (tools/features.py decides; build.sh passes them) -------------
#
# The same table and the same step as os/CMakeLists.txt: whatever RPC_FEATURE_*
# options were given go to tools/features.py, which writes the settings (and
# RPC_CAN_*, RPC_STD_*, the list and the variant) for this board. Each feature
# is whole files in or out, as on the Picos: without Wi-Fi the radio and
# network files go and net_off.cpp/radio_off.cpp stand in; without SSH,
# ssh_off.cpp.
set(_rpc_given "")
foreach(_opt RPC_FEATURE_WIFI RPC_FEATURE_BLUETOOTH RPC_FEATURE_BLELINK RPC_FEATURE_BT_CLASSIC RPC_FEATURE_BT_AUDIO
             RPC_SSH RPC_FEATURE_TUNNEL RPC_FEATURE_SD RPC_FEATURE_PERIPHERALS RPC_FEATURE_TABS
             RPC_FEATURE_DRIVERS RPC_DEV_PACKAGES)
    if(DEFINED ${_opt})
        list(APPEND _rpc_given "${_opt}=${${_opt}}")
    endif()
endforeach()
execute_process(
    COMMAND python3 ${OS}/../tools/features.py cmake esp32s3
            ${CMAKE_CURRENT_BINARY_DIR}/features.cmake ${_rpc_given}
    RESULT_VARIABLE _rpc_rc ERROR_VARIABLE _rpc_err)
if(NOT _rpc_rc EQUAL 0)
    message(FATAL_ERROR "Feature selection for esp32s3: ${_rpc_err}")
endif()
include(${CMAKE_CURRENT_BINARY_DIR}/features.cmake)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${OS}/../tools/features.py
    ${OS}/../tools/feature-sizes.json)

# The Pico SDK checkout beside this tree (./sdk, as build.sh finds it) supplies
# the two pieces ESP-IDF has no match for: Mbed TLS 3.6, which the TLS and SSH
# code is written against (ESP-IDF 6 ships Mbed TLS 4, whose legacy
# interfaces those files use are gone), and lwIP's altcp TLS layer.
set(SDK ${OS}/../sdk)

set(srcs_feat "")
set(incs_feat "")
if(RPC_FEATURE_WIFI)
    list(APPEND RPC_CORE scanlist joinguard httpdetail)
    list(APPEND RPC_SHELL net netapps nettcp httptransport radio)
    file(GLOB RPC_MBEDTLS_SRCS ${SDK}/lib/mbedtls/library/*.c)
    list(APPEND srcs_feat ${RPC_MBEDTLS_SRCS}
        ${SDK}/lib/lwip/src/core/altcp.c
        ${SDK}/lib/lwip/src/core/altcp_alloc.c
        ${SDK}/lib/lwip/src/core/altcp_tcp.c
        ${SDK}/lib/lwip/src/apps/altcp_tls/altcp_tls_mbedtls_mem.c
        # The SDK's copy, patched for Mbed TLS 3.
        ${SDK}/src/rp2_common/pico_lwip/altcp_tls_mbedtls.c
        ${ESP}/altcp_memp_esp32.c
        ${ESP}/cyw43_esp32.cpp
        ${ESP}/tls_esp32.cpp)
    # ESP-IDF's lwipopts.h ahead of os/ (on the path for sandbox.h and the
    # rest), which holds the Pico's: the lwIP compiled here has to see exactly
    # the options ESP-IDF's lwIP was built with.
    idf_build_get_property(idf_path IDF_PATH)
    list(APPEND incs_feat ${idf_path}/components/lwip/port/include
         ${SDK}/lib/mbedtls/include ${SDK}/lib/lwip/src/apps/altcp_tls)
else()
    list(APPEND RPC_SHELL net_off radio_off)
endif()
if(RPC_FEATURE_TUNNEL)
    list(APPEND RPC_SHELL netpkg)
    list(APPEND RPC_CORE localdns)
else()
    list(APPEND RPC_SHELL netpkg_off)
endif()
if(RPC_FEATURE_TABS)
    list(APPEND RPC_CORE vterm tabbar scrollback pagelz)
    list(APPEND RPC_SHELL tabs swappage)
else()
    list(APPEND RPC_SHELL tabs_off swappage_off)
endif()
if(RPC_SSH)
    list(APPEND RPC_CORE sshwire sshcrypto sshtrans sshserver sshclient sshsess sshkeys)
    list(APPEND RPC_SHELL sshd sshc)
else()
    list(APPEND RPC_SHELL ssh_off)
endif()

# The WebAssembly runtime (os/apps/wasm), built in: the same WAMR and the same
# runtime files as the Picos' wasm package (apps/wasm/wamr.cmake), so the same
# .wasm apps run here, through the same package ABI calls (api.cpp, with GPIO
# from api_gpio_esp32.cpp). Not libc_shim.cpp, which stands in for the C
# library a package has no access to (and would replace this firmware's
# vsnprintf and abort), nor wasmcheck_pkg.cpp (core/wasmcheck.cpp is in RPC_CORE).
set(OS_ROOT ${OS})
include(${OS}/apps/wasm/wamr.cmake)
set(RPC_WASM_SRCS ${OS}/apps/wasm/wasm.cpp ${OS}/apps/wasm/wasmrt.cpp
    ${OS}/apps/wasm/imports.cpp ${OS}/apps/wasm/wamr_platform.cpp)

set(srcs
    ${OS}/main.cpp
    ${OS}/api.cpp
    ${ESP}/api_gpio_esp32.cpp
    ${ESP}/wasm_builtin.cpp
    ${RPC_WASM_SRCS}
    ${RPC_WAMR_SOURCES}
    ${OS}/kernel/kernel.cpp
    ${SPIKE}/loader.cpp
    ${SPIKE}/pkgslot.cpp
    ${SPIKE}/storage.cpp
    ${LFS}/lfs.c
    ${LFS}/lfs_util.c
    ${ESP}/app_main.cpp
    ${ESP}/platform_esp32.cpp
    ${ESP}/task_esp32.cpp
    ${ESP}/esp32_off.cpp
    ${ESP}/update_esp32.cpp
    ${srcs_feat})
foreach(f ${RPC_CORE})
    list(APPEND srcs ${OS}/core/${f}.cpp)
endforeach()
foreach(f ${RPC_SHELL})
    list(APPEND srcs ${OS}/shell/${f}.cpp)
endforeach()

idf_component_register(
    SRCS ${srcs}
    # compat first: it is what pico/stdlib.h and the rest resolve to here.
    INCLUDE_DIRS ${ESP}/compat ${incs_feat} ${OS} ${OS}/core ${OS}/shell ${OS}/kernel
                 ${CMAKE_CURRENT_BINARY_DIR}
                 ${OS}/include ${SPIKE} ${LFS}
    REQUIRES esp_partition spi_flash esp_driver_uart esp_timer esp_system
             esp_hw_support esp_psram app_update bootloader_support efuse esp_rom
             esp_driver_usb_serial_jtag
             freertos heap log vfs esp_wifi esp_netif esp_event nvs_flash lwip
             esp_driver_gpio)

# The build's identity, as os/CMakeLists.txt bakes it into a Pico image.
execute_process(COMMAND git -C ${OS}/.. rev-parse --short=8 HEAD
                OUTPUT_VARIABLE RPC_GIT_SHA OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET RESULT_VARIABLE RPC_GIT_RC)
if(NOT RPC_GIT_RC EQUAL 0)
    set(RPC_GIT_SHA "nogit")
else()
    execute_process(COMMAND git -C ${OS}/.. status --porcelain --untracked-files=no
                    OUTPUT_VARIABLE RPC_GIT_DIRTY OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT RPC_GIT_DIRTY STREQUAL "")
        set(RPC_GIT_SHA "${RPC_GIT_SHA}+")
    endif()
endif()
execute_process(COMMAND git -C ${OS}/.. rev-list --count HEAD
                OUTPUT_VARIABLE RPC_GIT_COUNT OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET RESULT_VARIABLE RPC_COUNT_RC)
if(NOT RPC_COUNT_RC EQUAL 0 OR RPC_GIT_COUNT STREQUAL "")
    set(RPC_GIT_COUNT "0")
endif()

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    PICO_BOARD="esp32s3"
    RPC_ARCH="ESP32-S3"
    RPC_CPU="2x Xtensa LX7"
    RPC_BUILD_ID="${RPC_GIT_SHA}"
    RPC_OS_BUILD="${RPC_GIT_COUNT}"
    LFS_NO_DEBUG=1 LFS_NO_WARN=1 LFS_NO_ERROR=1 LFS_NO_ASSERT=1

    # The flash layout (partitions.csv): the filesystem starts 8 MB in, after the
    # two app partitions, and there are no package slots (packages are not
    # ported). storage.cpp works out the rest from these, as on a Pico.
    RPC_FW_RESERVE=0x800000
    RPC_PKG_SLOT_COUNT=0

    # Nothing with a radio, a card or an add-on driver yet. The stand-ins say so
    # in these words rather than "built without" (imagefeatures.cpp).
    RPC_HAS_BLUETOOTH=0 RPC_HAS_BLELINK=0 RPC_HAS_BT_CLASSIC=0 RPC_HAS_BT_AUDIO=0
    RPC_HAS_SD=0 RPC_HAS_PERIPHERALS=0
    RPC_CAN_WIFI=${RPC_CAN_WIFI} RPC_CAN_BLUETOOTH=${RPC_CAN_BLUETOOTH} RPC_CAN_BLELINK=${RPC_CAN_BLELINK}
    RPC_CAN_BT_CLASSIC=${RPC_CAN_BT_CLASSIC} RPC_CAN_BT_AUDIO=${RPC_CAN_BT_AUDIO}
    RPC_CAN_SSH=${RPC_CAN_SSH} RPC_CAN_SD=${RPC_CAN_SD} RPC_CAN_PERIPHERALS=${RPC_CAN_PERIPHERALS}
    RPC_STD_SSH=${RPC_STD_SSH}
    RPC_HAS_CYW43=0
    "RPC_PORT_PENDING=\"Not on the ESP32 yet (ESP32.md has what is ported).\"")

# sys.cpp's memory report reads the RP2 linker's names for where static data
# starts and ends; these are the same places in ESP-IDF's.
target_link_options(${COMPONENT_LIB} INTERFACE
    -Wl,--defsym=__data_start__=_data_start -Wl,--defsym=__bss_start__=_bss_start
    -Wl,--defsym=__bss_end__=_bss_end -Wl,--defsym=__end__=_bss_end)

# ESP-IDF's panic handler, wrapped so a crash's exception, address and backtrace
# outlive the restart (platform_esp32.cpp, "what a panic leaves behind").
target_link_options(${COMPONENT_LIB} INTERFACE -Wl,--wrap=esp_panic_handler)
# lwIP's TLS configuration, made under the core lock (tls_esp32.cpp says why).
if(RPC_FEATURE_WIFI)
    target_link_options(${COMPONENT_LIB} INTERFACE -Wl,--wrap=altcp_tls_create_config_client)
endif()

# main.cpp's main() is the OS's boot; ESP-IDF's entry point is app_main
# (app_main.cpp), which calls it under this name.
set_source_files_properties(${OS}/main.cpp PROPERTIES COMPILE_DEFINITIONS main=rpc_main)

# The WebAssembly runtime: WAMR's configuration and include directories on its
# files only (WAMR has a config.h of its own), the package's app_main renamed
# (wasm_builtin.cpp calls it), and WAMR, third-party C, built as it is.
set_source_files_properties(${RPC_WAMR_SOURCES} ${RPC_WASM_SRCS} PROPERTIES
    COMPILE_OPTIONS "${RPC_WAMR_FLAGS}")
set_source_files_properties(${OS}/apps/wasm/wasm.cpp PROPERTIES
    COMPILE_DEFINITIONS app_main=wasm_pkg_main)
set_property(SOURCE ${RPC_WAMR_SOURCES} APPEND PROPERTY COMPILE_OPTIONS -w)
target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_WASM_BUILTIN=1 RPC_SYSAPPS_BUILTIN=1)
# Updates go into the other app partition (update_esp32.cpp); `features add|remove`
# does not switch images here, since one standard image is published for the board.
target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_OTA_IMAGES=1 RPC_FEATURE_SWITCH=0)

# The shared code is warning-clean with the Pico SDK's flags (-Wall -Wextra);
# ESP-IDF turns some of those into errors. Kept as warnings here, so a
# difference in what the two toolchains warn about is seen, not a failed build.
#
# -fno-builtin-malloc/free: GCC 15 (this toolchain) deletes a malloc whose
# result is only freed, and assumes it succeeded. sys.cpp's largest-block probe
# is exactly that, and `meminfo` reported the whole of free memory as one block.
# The Pico's GCC does not do this yet; it is the probe that is fragile.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-unused-parameter -Wno-error -fno-builtin-malloc -fno-builtin-free
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)

# What the features came to, as the source sees them (always 0 or 1).
# The package catalogue, as every RP2350 image ships it (os/CMakeLists.txt says
# where it comes from): the PUBLISHED index, keeping the builds this board runs
# (WebAssembly), so `pkg install` works before the first `pkg update`.
set(STOCK_REPO ${OS}/../../RPCortex-repo)
set(STOCK_DEPS ${OS}/stock_index.json ${OS}/tools_stock_index.py ${OS}/../tools/fatapp.py)
foreach(f .git/FETCH_HEAD .git/refs/remotes/origin/main .git/packed-refs)
    if(EXISTS ${STOCK_REPO}/${f})
        list(APPEND STOCK_DEPS ${STOCK_REPO}/${f})
    endif()
endforeach()
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/stock_index.json
    COMMAND python3 ${OS}/tools_stock_index.py ${STOCK_REPO} ${OS}/stock_index.json
            ${CMAKE_CURRENT_BINARY_DIR}/stock_index.json xtensa
    DEPENDS ${STOCK_DEPS})
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/stock_index.cpp
    COMMAND python3 ${OS}/tools_bin2c.py ${CMAKE_CURRENT_BINARY_DIR}/stock_index.json
            ${CMAKE_CURRENT_BINARY_DIR}/stock_index.cpp stock_index
    DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/stock_index.json ${OS}/tools_bin2c.py)
target_sources(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/stock_index.cpp)
target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_STOCK_INDEX=1)

if(RPC_FEATURE_WIFI)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_HAS_WIFI=1 RPC_HAS_TLS=1
        MBEDTLS_CONFIG_FILE="${OS}/mbedtls_config.h"
        # lwIP's altcp layer, which ESP-IDF's lwIP leaves out; the TLS transport
        # (httptransport.cpp) is written on it. As os/lwipopts.h sets it.
        LWIP_ALTCP=1 LWIP_ALTCP_TLS=1 LWIP_ALTCP_TLS_MBEDTLS=1
        ALTCP_MBEDTLS_AUTHMODE=MBEDTLS_SSL_VERIFY_REQUIRED)
    # The trusted roots, a table in flash searched by subject (tools_cacerts.py),
    # all of them as on the RP2350 boards.
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/stock_cacerts.cpp
        COMMAND python3 ${OS}/tools_cacerts.py ${OS}/ca_certs.pem
                ${CMAKE_CURRENT_BINARY_DIR}/stock_cacerts.cpp
        DEPENDS ${OS}/ca_certs.pem ${OS}/tools_cacerts.py)
    target_sources(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/stock_cacerts.cpp)
    # ESP-IDF links its own Mbed TLS 4 into every image, and the two define many
    # of the same names. Everything here is compiled with this header first, so
    # the 3.6 copy and its callers use rpc3_ names (tools_mbedtls_rename.py).
    target_compile_options(${COMPONENT_LIB} PRIVATE -include ${ESP}/mbedtls_rename.h)
    set_source_files_properties(${SDK}/lib/lwip/src/core/altcp.c PROPERTIES
        COMPILE_OPTIONS "-include;${ESP}/altcp_memp_esp32.h")
    # Third-party C, built as it is.
    set_source_files_properties(${RPC_MBEDTLS_SRCS} PROPERTIES COMPILE_OPTIONS -w)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_HAS_WIFI=0)
endif()
if(RPC_SSH)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_HAS_SSH=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_HAS_SSH=0)
endif()
# What `ver` and `features` print, and the marker build.sh checks.
string(REPLACE ";" " " _rpc_list "${RPC_FEATURE_LIST}")
set(_rpc_variant "${RPC_FEATURE_VARIANT}")
# Test images, as on the Picos (os/CMakeLists.txt), each its own variant so
# release.py never publishes one: a release list read from elsewhere
# (RPC_TEST_MANIFEST_URL, for update tests against a local server), and
# firmware that restarts before it finishes booting (RPC_TEST_BOOTLOOP in the
# environment, for the rollback test).
if(RPC_TEST_MANIFEST_URL)
    if(_rpc_variant)
        set(_rpc_variant "${_rpc_variant}-testlist")
    else()
        set(_rpc_variant "testlist")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_MANIFEST_URL="${RPC_TEST_MANIFEST_URL}")
endif()
if(DEFINED ENV{RPC_TEST_BOOTLOOP})
    if(_rpc_variant)
        set(_rpc_variant "${_rpc_variant}-bootloop")
    else()
        set(_rpc_variant "bootloop")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RPC_TEST_BOOTLOOP=1)
    message(WARNING "RPC_TEST_BOOTLOOP: this image never finishes booting (a test build)")
endif()
if(NOT _rpc_variant)
    set(_rpc_variant "standard")
endif()
message(STATUS "Features: ${_rpc_list} (image: ${_rpc_variant})")
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    RPC_FEATURES="${_rpc_list}" RPC_IMAGE_VARIANT="${_rpc_variant}")
