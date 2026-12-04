// network off|on|status (netlock.h).
#include "netlock.h"
#include "command.h"
#include "out.h"
#include "registry.h"
#include "persist.h"
#include "logring.h"
#include "task.h"
#include "radio.h"
#include "httproute.h"
#include "perms.h"
#include "imagefeatures.h"

#include <string.h>

#define NETLOCK_KEY "System.NetworkLock"

static volatile bool g_locked;

bool network_locked(void) { return g_locked; }

void network_lock_boot(void) {
    g_locked = strcmp(reg_get(NETLOCK_KEY, "false"), "true") == 0;
    if (g_locked) log_add(LOG_K_WARN, "network: switched off ('network on' at the USB console)");
}

// The board's own USB console, as opposed to a remote login (SSH) or the
// Bluetooth link, which both have a terminal of their own. A console reached
// through a computer (rpc gateway) looks the same as one typed at: stopping that
// is the computer's job (fleet-design.md).
static bool at_the_console(void) {
    const TaskShell *ts = task_shell();
    return ts && !ts->term;
}

void netport_withdraw(void);

static int cmd_network(int argc, char **argv) {
    const char *a = argc > 1 ? argv[1] : "status";
    if (!strcmp(a, "off")) {
        reg_set(NETLOCK_KEY, "true");
        persist_save_dirty();
        g_locked = true;
        radio_down();              // Wi-Fi, Bluetooth, SSH sessions and the link go now
        bridge_set_offer(false);   // the console's bridge
        netport_withdraw();        // and the network port's
        log_add(LOG_K_WARN, "network: switched off");
        out_ok("The network is off: Wi-Fi, Bluetooth, SSH and the computer's connection over USB.");
        out_multi("  It stays off across restarts. 'sudo network on', at this board's USB console,");
        out_multi("  is the only way back.");
        return 0;
    }
    if (!strcmp(a, "on")) {
        if (!g_locked) { out_okp("network", "Already on."); return 0; }
        if (!at_the_console()) {
            out_err("The network can only be switched back on at the board's own USB console.");
            return 1;
        }
        reg_set(NETLOCK_KEY, "false");
        persist_save_dirty();
        g_locked = false;
        log_add(LOG_K_INFO, "network: switched back on");
        out_ok("The network is allowed again. Wi-Fi joins with 'wifi connect' as usual%s.",
               radio_locked() ? " (the radios have a lock of their own: 'radio on')" : "");
        return 0;
    }
    if (!strcmp(a, "status")) {
        if (g_locked) {
            out_warnp("network", "Off: no Wi-Fi, Bluetooth, SSH or USB bridge. 'sudo network on' at the USB console.");
        } else {
            out_okp("network", "On%s.", radio_locked() ? " (radios locked off: 'radio status')" : "");
        }
        return 0;
    }
    out_multi("Usage: network off      stop every network: Wi-Fi, Bluetooth, SSH, the USB bridge");
    out_multi("       network on       allow them again (only at the board's USB console)");
    out_multi("       network status   which it is");
    out_multi("  Both need sudo. It stays as set across restarts.");
    return a[0] ? 1 : 0;
}

void network_register(void) {
    static const Command c{"network", "switch every network off, or back on (status)", cmd_network,
                           nullptr, LEVEL_ADMIN, FORMS_NETWORK};
    cmd_register(&c);
}
