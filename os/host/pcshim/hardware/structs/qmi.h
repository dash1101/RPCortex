// Host stand-in (os/host/pcshim/README): the one QMI register storage.cpp reads
// and writes, the address translation, in a plain struct the test sets.
#pragma once
#include <stdint.h>
struct PcQmi { uint32_t atrans[4]; };
extern PcQmi g_pc_qmi;
#define qmi_hw (&g_pc_qmi)
