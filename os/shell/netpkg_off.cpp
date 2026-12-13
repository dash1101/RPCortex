// The package networking calls (API 1.33, shell/netpkg.cpp) in an image without
// the `tunnel` feature: an image without Wi-Fi, or the Pico W's standard image,
// whose slot cannot spare the 5 KB (tools/features.py). The calls stay in the
// table and fail the way they fail with no network; netpkg_radio_down and
// netpkg_task_ended have nothing to take apart.
#include <stdint.h>

bool net_pkg_is_tls(int) { return false; }
int net_pkg_tls_connect(const char *, unsigned, uint32_t) { return -1; }
int net_pkg_tls_recv(int, void *, unsigned, uint32_t) { return -1; }
int net_pkg_tls_send(int, const void *, unsigned) { return -1; }
int net_pkg_tls_close(int) { return -1; }
int net_pkg_udp_open(unsigned) { return -1; }
int net_pkg_udp_send(int, uint32_t, unsigned, const void *, unsigned) { return -1; }
int net_pkg_udp_recv(int, void *, unsigned, uint32_t *, uint16_t *, uint32_t) { return -1; }
int net_pkg_udp_close(int) { return -1; }
int net_pkg_tun_open(uint32_t, unsigned, unsigned) { return -1; }
int net_pkg_tun_read(void *, unsigned, uint32_t) { return -1; }
int net_pkg_tun_write(const void *, unsigned) { return -1; }
int net_pkg_tun_close(void) { return -1; }
void netpkg_radio_down(void) {}
void netpkg_show(void) {}
extern "C" void netpkg_task_ended(int) {}

// The names a package answers for: none in this image.
struct LdnsEntry;
int net_pkg_names_set(const void *, const LdnsEntry *, unsigned) { return -1; }
bool net_local_name(const char *, uint32_t *) { return false; }
void net_pkg_names_drop(const void *) {}
