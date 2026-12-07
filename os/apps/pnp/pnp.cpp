// pnp: what is attached to an I2C bus, and which driver goes with it.
//
//   pnp scan <sda> <scl> [--id] [--shared]
//
// `driver scan` runs it (shell/driver.cpp), after checking the pins name one I2C
// block and saying with --shared when a driver or a program already has that
// block, in which case it is scanned as it stands and left as it was. The rules
// for what may be written are core/pnp.h's: a one-byte read at each free address,
// and an ID register's number written only where every chip known there takes it
// as a register pointer (--id adds the ones where one chip might not).
//
// A bus that is not shared is checked first: both lines must idle high with only
// their pull-ups on, so nothing is holding them, and afterwards the pins go back
// to inputs with no pulls.
//
// DEVICE-UNCONFIRMED: an empty bus has been scanned on a board; no module has.
#include "rpc_app.h"
#include "../../core/pnp.h"

#include <string.h>

RPC_APP_VER_FLAGS("pnp", "1.0", RPC_APP_F_ON_DEMAND);

struct Bus { unsigned n; };

static int rd(void *ctx, uint8_t a, uint8_t *b, unsigned n) {
    return fw_i2c_read(((Bus *)ctx)->n, a, b, n, 0);
}
static int wr(void *ctx, uint8_t a, const uint8_t *b, unsigned n) {
    // A repeated start, not a stop, between the register number and the read.
    return fw_i2c_write(((Bus *)ctx)->n, a, b, n, 1);
}

static int num(const char *s) {
    if (!s || !*s) return -1;
    int v = 0;
    for (; *s; s++) { if (*s < '0' || *s > '9' || v > 47) return -1; v = v * 10 + (*s - '0'); }
    return v;
}

// The pin an input with its pull-up, read a few times. Nothing is driven.
static bool idles_high(unsigned pin) {
    if (fw_gpio_init(pin, FW_PIN_IN) < 0 || fw_gpio_pull(pin, FW_PULL_UP) < 0) return false;
    fw_task_sleep_ms(1);
    for (int i = 0; i < 4; i++) if (fw_gpio_get(pin) != 1) return false;
    return true;
}

static void release(unsigned pin) {
    fw_gpio_init(pin, FW_PIN_IN);
    fw_gpio_pull(pin, FW_PULL_NONE);
}

static int scan(int argc, char **argv) {
    bool ids = false, shared = false;
    int sda = -1, scl = -1;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--id")) ids = true;
        else if (!strcmp(argv[i], "--shared")) shared = true;
        else if (sda < 0) sda = num(argv[i]);
        else scl = num(argv[i]);
    }
    if (sda < 0 || scl < 0) { fw_printf("Usage: pnp scan <sda> <scl> [--id] [--shared]\n"); return 1; }
    Bus bus{(unsigned)((sda / 2) % 2)};
    if (!shared) {
        bool a = idles_high((unsigned)sda), b = idles_high((unsigned)scl);
        if (!a || !b) {
            release((unsigned)sda); release((unsigned)scl);
            fw_printf("[!] %s%s%s reads low with its pull-up on: something holds it there. Not scanning;\n"
                      "    an I2C bus idles high. Check the wiring and what else is on GP%d/GP%d.\n",
                      !a ? "SDA" : "", !a && !b ? " and " : "", !b ? "SCL" : "", sda, scl);
            return 1;
        }
        if (fw_i2c_init(bus.n, (unsigned)sda, (unsigned)scl, 100000) != 0) {
            release((unsigned)sda); release((unsigned)scl);
            fw_printf("[!] GP%d/GP%d cannot be I2C%u here.\n", sda, scl, bus.n);
            return 1;
        }
    }
    fw_printf("Scanning I2C%u on GP%d (SDA) / GP%d (SCL), 0x%02x-0x%02x, one byte read at each.\n",
              bus.n, sda, scl, PNP_FIRST, PNP_LAST);
    PnpFound f[16];
    PnpBus pb{&bus, rd, wr};
    int n = pnp_scan_i2c(&pb, f, 16, ids);
    if (!shared) {
        fw_i2c_deinit(bus.n);
        release((unsigned)sda);
        release((unsigned)scl);
    }
    if (!n) {
        fw_printf("Nothing answered: an empty bus, or one with no pull-ups (most modules carry them).\n");
        return 0;
    }
    for (int i = 0; i < n && i < 16; i++) {
        const PnpFound &x = f[i];
        fw_printf("  0x%02x  %s\n", x.addr, x.device ? x.device : "(an address the table does not know)");
        if (x.id_read)
            fw_printf("        ID register 0x%02x = 0x%02x (wrote 0x%02x, the register's number)\n",
                      x.id_reg, x.id, x.id_reg);
        else if (!ids && pnp_probe_caution(x.addr))
            fw_printf("        '--id' reads its ID register; %s.\n", pnp_probe_caution(x.addr));
        if (x.driver) fw_printf("        driver: %s (%s)\n", x.driver, x.cls ? x.cls : "?");
        if (x.note) fw_printf("        %s\n", x.note);
    }
    if (n > 16) fw_printf("  ... and %d more.\n", n - 16);
    return 0;
}

static int pnp_cmd(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "scan")) return scan(argc, argv);
    fw_printf("Usage: pnp scan <sda> <scl> [--id] [--shared]   ('driver scan' runs it)\n");
    return 1;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("pnp", "what is on an I2C bus, and its driver ('driver scan' runs it)", pnp_cmd);
    return 0;
}
