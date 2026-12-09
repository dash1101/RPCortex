// Host stand-in (os/host/pcshim/README).
#pragma once
#include <stdint.h>
#ifndef _u
#define _u(x) x##u
#endif
#define XIP_BASE 0x10000000u
#define PICO_OK 0
