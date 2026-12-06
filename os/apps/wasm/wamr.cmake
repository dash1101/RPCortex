# The WebAssembly runtime's build (os/apps/wasm): WAMR's classic interpreter,
# vendored in os/wamr, with the "rpc" import module. Included by os/CMakeLists.txt,
# which builds it as the wasm package, and by os/esp32/main/CMakeLists.txt, which
# builds the same files into the ESP32-S3's firmware (no package can load there),
# so the two cannot drift apart. Needs OS_ROOT (the os/ directory).
#
# RPC_WAMR_ROOT     os/wamr/core
# RPC_WAMR_SOURCES  every C file vendored there (os/wamr holds only what is built)
# RPC_WAMR_FLAGS    what WAMR and the runtime's own files are compiled with: one
#                   header forced into every file (platform/rpc_wamr_config.h)
#                   and WAMR's include directories
set(RPC_WAMR_ROOT ${OS_ROOT}/wamr/core)
if(CMAKE_SCRIPT_MODE_FILE)
    # ESP-IDF reads a component's CMakeLists.txt once as a script, to learn its
    # requirements, and a script cannot have CONFIGURE_DEPENDS.
    file(GLOB_RECURSE RPC_WAMR_SOURCES ${RPC_WAMR_ROOT}/*.c)
else()
    file(GLOB_RECURSE RPC_WAMR_SOURCES CONFIGURE_DEPENDS ${RPC_WAMR_ROOT}/*.c)
endif()
list(SORT RPC_WAMR_SOURCES)
set(RPC_WAMR_FLAGS
    -include ${OS_ROOT}/apps/wasm/platform/rpc_wamr_config.h
    -I${OS_ROOT}/apps/wasm/platform -I${RPC_WAMR_ROOT}/shared/platform/include
    -I${RPC_WAMR_ROOT}/shared/utils -I${RPC_WAMR_ROOT}/shared/mem-alloc
    -I${RPC_WAMR_ROOT}/iwasm/include -I${RPC_WAMR_ROOT}/iwasm/common
    -I${RPC_WAMR_ROOT}/iwasm/interpreter -I${RPC_WAMR_ROOT})
