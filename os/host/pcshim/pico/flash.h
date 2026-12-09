// Host stand-in (os/host/pcshim/README).
#pragma once
#include <stdint.h>
int flash_safe_execute(void (*fn)(void *), void *param, uint32_t enter_exit_timeout_ms);
