// ESP-IDF's entry point. Everything the OS does at boot is main.cpp's, the same
// file the Picos run; this only puts the platform in the state main expects.
#include "rpc_pico_compat.h"

extern "C" void rpc_platform_early_init(void);
int rpc_main(void);      // main.cpp's main(), renamed by the build

extern "C" void app_main(void) {
    // The boot-strike registers are cleared on a power-on reset, before kernel.cpp
    // reads them; the random number generator gets its entropy source.
    rpc_platform_early_init();
    // Before main's first line prints: until the UART driver is installed,
    // printf goes out through the ROM, and keys cannot be read at all.
    stdio_init_all();
    rpc_main();
}
