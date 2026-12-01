// The display hub (PACKAGES.md, "The display"): one display for every program,
// whatever the panel. Programs hand it frames, a driver package takes them off and
// puts them on its panel, and with no program holding it the console's last lines
// can be shown instead.
//
// Pure: no tasks, no locks, no bus. Who is alive is asked through a callback, so the
// host test can kill a task by saying so. shell/display.cpp holds the one instance
// under a lock and makes the package calls from it.
#ifndef RPC_DISPHUB_H
#define RPC_DISPHUB_H

#include <stdint.h>
#include <stddef.h>

#define DH_FRAME_MAX   1024          // 128x64 mono; bigger panels are v2.1's
#define DH_NAME_MAX    24
#define DH_CTL_MAX     8
#define DH_COLS        21            // the 6-pixel font across 128 pixels
#define DH_ROWS        8             // 8-pixel rows down 64

#define DH_MONO_VLSB   1             // = FW_DISPLAY_MONO_VLSB

#define DH_EV_FRAME    1             // = FW_DISPLAY_EV_FRAME
#define DH_EV_CONTROL  2             // = FW_DISPLAY_EV_CONTROL

typedef bool (*DhAlive)(int pid);

struct DispHub {
    // The driver.
    int      driver;                 // its pid, or 0
    int      w, h, format;
    char     name[DH_NAME_MAX];
    // Who is showing: a program's pid, or 0 (nobody: the console mirror may).
    int      holder;
    // The frame waiting for the driver, newest wins.
    uint8_t  frame[DH_FRAME_MAX];
    bool     frame_new;
    // Controls waiting for the driver, in order.
    int      ctl_what[DH_CTL_MAX], ctl_value[DH_CTL_MAX];
    int      ctl_n;
    // The console mirror.
    bool     mirror;
    char     lines[DH_ROWS][DH_COLS + 1];
    int      row, col;               // where the next character goes
    bool     dirty;
    uint8_t  esc;                    // inside an ANSI escape: 1 after ESC, 2 after ESC [
};

void dh_init(DispHub *d);

// A driver. attach: 1, 0 when another live one is attached, -1 for a size or format
// this version does not take. detach only by the driver itself.
int  dh_attach(DispHub *d, int pid, int w, int h, int format, const char *name, DhAlive alive);
void dh_detach(DispHub *d, int pid);
// Is a live driver attached? Clears one whose task has ended.
bool dh_has_driver(DispHub *d, DhAlive alive);

// A program. show: 1, 0 no display, -1 wrong size, -2 another live program has it.
int  dh_show(DispHub *d, int pid, const uint8_t *buf, int w, int h, DhAlive alive);
void dh_release(DispHub *d, int pid);
int  dh_control(DispHub *d, int what, int value, DhAlive alive);

// The driver's side: 1 a frame copied into `out` (which holds w*h/8 bytes),
// 2 a control in *what and *value, 0 nothing waiting, -1 not the attached driver.
int  dh_take(DispHub *d, int pid, uint8_t *out, int *what, int *value);

// The console mirror. put: what the console printed (escapes and colours dropped).
// tick: with the mirror on, nobody holding the display and something new, render the
// lines into a frame for the driver and return true.
void dh_console_put(DispHub *d, const char *s, uint32_t n);
bool dh_mirror_tick(DispHub *d, DhAlive alive);

#endif
