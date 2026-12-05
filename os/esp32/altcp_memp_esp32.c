// See altcp_memp_esp32.h. Compiled without that header, with LWIP_ALTCP set, so
// MEMP_ALTCP_PCB and struct altcp_pcb mean what altcp.c means by them.
#include "lwip/opt.h"
#include "lwip/memp.h"
#include "lwip/altcp.h"
#include <stdlib.h>

void *rpc_altcp_memp_malloc(memp_t type) {
    if (type != MEMP_ALTCP_PCB) return NULL;
    return calloc(1, sizeof(struct altcp_pcb));
}

void rpc_altcp_memp_free(memp_t type, void *mem) {
    if (type == MEMP_ALTCP_PCB) free(mem);
}
