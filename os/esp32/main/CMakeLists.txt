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
    path repoindex tui tuikey tuilist rps cmdline interrupt advice stagesink
    svcpolicy powerpolicy framebuf task lock logring crashlog idle clockcfg
    secret protect blackbox joblist detach perms sudo lineedit fmt pkgindex
    textcore history sha256 sha512 ed25519 relsig imagecheck b64 linkreq
    registry users ident persist out banner vmem arena mpu ptrcheck governor)
set(RPC_SHELL
    command session fs netlock apps pkg pkgrepo settings editor rpscmd text
    user help imagefeatures featurescmd swap ps logcmd devkey fsguard stock
    jobs fsinit shell tips sys diag tuiterm link fetch hid usbdrive
    # The stand-ins a Pico image without the feature uses: the commands exist
    # and say why they cannot run (imagefeatures.cpp, RPC_PORT_PENDING).
    net_off bt_off btaudio_off ssh_off sd_off periph_off radio_off)

set(srcs
    ${OS}/main.cpp
    ${OS}/kernel/kernel.cpp
    ${SPIKE}/loader.cpp
    ${SPIKE}/pkgslot.cpp
    ${SPIKE}/storage.cpp
    ${LFS}/lfs.c
    ${LFS}/lfs_util.c
    ${ESP}/app_main.cpp
    ${ESP}/platform_esp32.cpp
    ${ESP}/task_esp32.cpp
    ${ESP}/esp32_off.cpp)
foreach(f ${RPC_CORE})
    list(APPEND srcs ${OS}/core/${f}.cpp)
endforeach()
foreach(f ${RPC_SHELL})
    list(APPEND srcs ${OS}/shell/${f}.cpp)
endforeach()

idf_component_register(
    SRCS ${srcs}
    # compat first: it is what pico/stdlib.h and the rest resolve to here.
    INCLUDE_DIRS ${ESP}/compat ${OS} ${OS}/core ${OS}/shell ${OS}/kernel
                 ${OS}/include ${SPIKE} ${LFS}
    REQUIRES esp_partition spi_flash esp_driver_uart esp_timer esp_system
             esp_hw_support esp_psram app_update bootloader_support efuse esp_rom
             freertos heap log vfs)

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
    RPC_HAS_WIFI=0 RPC_HAS_BLUETOOTH=0 RPC_HAS_BT_CLASSIC=0 RPC_HAS_BT_AUDIO=0
    RPC_HAS_SSH=0 RPC_HAS_SD=0 RPC_HAS_PERIPHERALS=0
    RPC_CAN_WIFI=1 RPC_CAN_BLUETOOTH=1 RPC_CAN_BT_CLASSIC=0 RPC_CAN_BT_AUDIO=0
    RPC_CAN_SSH=1 RPC_CAN_SD=1 RPC_CAN_PERIPHERALS=1 RPC_STD_SSH=1
    RPC_HAS_CYW43=0
    RPC_FEATURES=""
    RPC_IMAGE_VARIANT="standard"
    RPC_STOCK_INDEX=0
    "RPC_PORT_PENDING=\"Not on the ESP32 yet: this port has the shell, files and accounts so far (ESP32.md).\"")

# sys.cpp's memory report reads the RP2 linker's names for where static data
# starts and ends; these are the same places in ESP-IDF's.
target_link_options(${COMPONENT_LIB} INTERFACE
    -Wl,--defsym=__data_start__=_data_start -Wl,--defsym=__bss_start__=_bss_start
    -Wl,--defsym=__bss_end__=_bss_end -Wl,--defsym=__end__=_bss_end)

# main.cpp's main() is the OS's boot; ESP-IDF's entry point is app_main
# (app_main.cpp), which calls it under this name.
set_source_files_properties(${OS}/main.cpp PROPERTIES COMPILE_DEFINITIONS main=rpc_main)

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
