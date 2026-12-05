# RPCortex v2 on the ESP32-S3: the ESP-IDF project. ESP32.md says where this is
# going; ../../build.sh esp32s3 is how it is built (it runs idf.py with the build
# directory and sdkconfig outside this folder, so nothing generated lands here).
cmake_minimum_required(VERSION 3.16)

# Only what the OS uses, rather than every component ESP-IDF ships: a faster
# build, and nothing linked in by accident.
set(COMPONENTS main bootloader partition_table esptool_py)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(rpcortex_v2)
