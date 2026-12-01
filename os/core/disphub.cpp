// The display hub. See disphub.h, and PACKAGES.md "The display" for the calls built
// on it.
#include "disphub.h"
#include "framebuf.h"

#include <string.h>

void dh_init(DispHub *d) {
    memset(d, 0, sizeof(*d));
}

static bool live(int pid, DhAlive alive) { return pid > 0 && alive(pid); }

bool dh_has_driver(DispHub *d, DhAlive alive) {
    if (d->driver && !live(d->driver, alive)) {
        // Its task ended (watchdog, kill, pkg remove) without detaching.
        d->driver = 0;
        d->frame_new = false;
        d->ctl_n = 0;
    }
    return d->driver != 0;
}

int dh_attach(DispHub *d, int pid, int w, int h, int format, const char *name, DhAlive alive) {
    if (pid <= 0 || w <= 0 || h <= 0 || format != DH_MONO_VLSB || w > 128 || h > 64 ||
        w * ((h + 7) / 8) > DH_FRAME_MAX)
        return -1;
    if (dh_has_driver(d, alive) && d->driver != pid) return 0;
    d->driver = pid;
    d->w = w; d->h = h; d->format = format;
    size_t n = 0;
    if (name) for (; name[n] && n + 1 < sizeof(d->name); n++) d->name[n] = name[n];
    d->name[n] = 0;
    d->frame_new = false;
    d->ctl_n = 0;
    d->dirty = true;                 // the mirror draws itself on the new panel
    return 1;
}

void dh_detach(DispHub *d, int pid) {
    if (pid > 0 && d->driver == pid) {
        d->driver = 0;
        d->frame_new = false;
        d->ctl_n = 0;
    }
}

int dh_show(DispHub *d, int pid, const uint8_t *buf, int w, int h, DhAlive alive) {
    if (!dh_has_driver(d, alive)) return 0;
    if (!buf || w != d->w || h != d->h) return -1;
    if (d->holder && d->holder != pid && live(d->holder, alive)) return -2;
    d->holder = pid;
    memcpy(d->frame, buf, (size_t)(w * ((h + 7) / 8)));
    d->frame_new = true;
    return 1;
}

void dh_release(DispHub *d, int pid) {
    if (pid > 0 && d->holder == pid) {
        d->holder = 0;
        d->dirty = true;             // the console's lines come back
    }
}

int dh_control(DispHub *d, int what, int value, DhAlive alive) {
    if (!dh_has_driver(d, alive)) return 0;
    if (d->ctl_n == DH_CTL_MAX) {
        // Full: the oldest goes. Controls are settings, and the newest is what counts.
        memmove(d->ctl_what, d->ctl_what + 1, sizeof(int) * (DH_CTL_MAX - 1));
        memmove(d->ctl_value, d->ctl_value + 1, sizeof(int) * (DH_CTL_MAX - 1));
        d->ctl_n--;
    }
    d->ctl_what[d->ctl_n] = what;
    d->ctl_value[d->ctl_n] = value;
    d->ctl_n++;
    return 1;
}

int dh_take(DispHub *d, int pid, uint8_t *out, int *what, int *value) {
    if (pid <= 0 || d->driver != pid) return -1;
    // Controls first: a "power off" queued behind a frame should not wait for it.
    if (d->ctl_n) {
        *what = d->ctl_what[0];
        *value = d->ctl_value[0];
        memmove(d->ctl_what, d->ctl_what + 1, sizeof(int) * (DH_CTL_MAX - 1));
        memmove(d->ctl_value, d->ctl_value + 1, sizeof(int) * (DH_CTL_MAX - 1));
        d->ctl_n--;
        return 2;
    }
    if (d->frame_new) {
        memcpy(out, d->frame, (size_t)(d->w * ((d->h + 7) / 8)));
        d->frame_new = false;
        return 1;
    }
    return 0;
}

// --- the console mirror --------------------------------------------------------

static void newline(DispHub *d) {
    d->col = 0;
    if (d->row + 1 < DH_ROWS) { d->row++; }
    else {
        memmove(d->lines[0], d->lines[1], sizeof(d->lines[0]) * (DH_ROWS - 1));
        d->lines[DH_ROWS - 1][0] = 0;
    }
    d->lines[d->row][0] = 0;
}

void dh_console_put(DispHub *d, const char *s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        // ANSI escapes (colours, cursor moves) are the terminal's business.
        if (d->esc == 1) { d->esc = (c == '[') ? 2 : 0; continue; }
        if (d->esc == 2) { if (c >= 0x40 && c <= 0x7e) d->esc = 0; continue; }
        if (c == 0x1b) { d->esc = 1; continue; }
        if (c == 0x1e) continue;                       // link mode's frame marker
        char *line = d->lines[d->row];
        if (c == '\n') { newline(d); d->dirty = true; continue; }
        if (c == '\r') { d->col = 0; continue; }        // the next characters overwrite
        if (c == '\b') { if (d->col) d->col--; line[d->col] = 0; d->dirty = true; continue; }
        if (c == '\t') c = ' ';
        if (c < 0x20) continue;
        if (c >= 0x80) c = '?';                         // the font is ASCII
        if (d->col == DH_COLS) newline(d), line = d->lines[d->row];
        line[d->col++] = (char)c;
        line[d->col] = 0;
        d->dirty = true;
    }
}

bool dh_mirror_tick(DispHub *d, DhAlive alive) {
    if (!d->mirror || !d->dirty || !dh_has_driver(d, alive)) return false;
    if (d->holder && live(d->holder, alive)) return false;
    d->holder = 0;
    FrameBuf fb = { d->frame, d->w, d->h };
    fb_fill(&fb, 0);
    int rows = d->h / 8 < DH_ROWS ? d->h / 8 : DH_ROWS;
    // The last `rows` lines, the one being written included, newest at the bottom.
    int last = d->row;
    for (int r = 0; r < rows; r++) {
        int src = last - (rows - 1) + r;
        if (src < 0) continue;
        fb_text(&fb, d->lines[src], 0, r * 8, 1);
    }
    d->frame_new = true;
    d->dirty = false;
    return true;
}
