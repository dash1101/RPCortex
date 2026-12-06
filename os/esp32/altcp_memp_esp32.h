// Force-included into lwIP's altcp.c only (main/CMakeLists.txt).
//
// lwIP numbers its memory pools from a list that includes ALTCP_PCB only when
// LWIP_ALTCP is set. ESP-IDF builds its lwIP without it and this build turns it
// on for the altcp layer, so MEMP_ALTCP_PCB here is an index that ESP-IDF's pool
// table gives to a different, smaller pool: every altcp allocation was too
// small, and the first HTTP connection corrupted the heap (a TLSF assert in the
// Wi-Fi receive path). altcp's one pool comes from the heap instead.
#ifndef RPC_ALTCP_MEMP_ESP32_H
#define RPC_ALTCP_MEMP_ESP32_H
#define memp_malloc(t)    rpc_altcp_memp_malloc(t)
#define memp_free(t, m)   rpc_altcp_memp_free(t, m)
#endif
