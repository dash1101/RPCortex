// tuidemo: a worked example of a full-screen package, built on rpc_tui.h.
//
// What a package author would copy: a list of things down the middle, a title
// along the top, key hints along the bottom, and the usual dialogs on top of
// it (a menu of actions, a yes/no question, a line of text, a message, a
// progress bar). Everything is drawn again every frame from the screen's size,
// so a window that changes size (FW_EV_RESIZE over SSH, Ctrl+L on a serial
// line) simply comes out right on the next frame.

#include "rpc_app.h"
#include "rpc_tui.h"

RPC_APP_VER_FLAGS("tuidemo", "1.4", RPC_APP_F_ON_DEMAND);

#define MAXITEMS 40

static char g_names[MAXITEMS][24];
static int  g_count;

static void label(void *, int i, char *out, unsigned cap) {
    snprintf(out, cap, "%-22s %5d bytes", g_names[i], (i * 977 + 123) % 40000);
}

static void draw(RtList *list, RtRect *body, const char *status) {
    int w = 0, h = 0;
    fw_tui_size(&w, &h);
    fw_tui_clear();
    fw_tui_fill(0, 0, w, 1, ' ', FW_ATTR_REVERSE, 0);
    rt_text(1, 0, w - 2, "tuidemo - widgets from rpc_tui.h", FW_ATTR_REVERSE | FW_ATTR_BOLD, 0);
    *body = RtRect{0, 1, w, h - 3};
    rt_list_draw(list, *body, label, nullptr);
    rt_text(1, h - 2, w - 2, status, FW_ATTR_DIM, 0);
    rt_hints(h - 1, w, "Enter actions  n new  p progress  ? about  ^L redraw  q quit");
    fw_tui_present();
}

// A pretend copy, to show the bar. The app's own frame stays behind it.
static void progress(void) {
    unsigned long total = 64 * 1024;
    for (unsigned long done = 0; done <= total; done += 2048) {
        RtRect r = rt_center(50, 5);
        fw_tui_fill(r.x, r.y, r.w, r.h, ' ', FW_ATTR_NORMAL, 0);
        fw_tui_box(r.x, r.y, r.w, r.h, "Copying", FW_ATTR_BOLD, 6);
        rt_progress(r.x + 2, r.y + 2, r.w - 4, done, total, "demo.bin");
        fw_tui_present();
        FwTuiEvent e;
        if (fw_tui_poll(&e) && e.kind == RT_EV_KEY && e.key == FW_KEY_ESC) return;
        fw_task_sleep_ms(40);
    }
}

static void actions(RtList *list, char *status, unsigned cap) {
    static const char *const items[] = {"Rename", "Delete", "Details"};
    int i = list->sel;
    if (i < 0 || i >= g_count) return;
    switch (rt_menu(g_names[i], items, 3, 0)) {
    case 0: {
        char name[24];
        snprintf(name, sizeof(name), "%s", g_names[i]);
        if (rt_prompt("Rename", "New name:", name, sizeof(name), 0) && name[0]) {
            snprintf(status, cap, "Renamed %s to %s.", g_names[i], name);
            snprintf(g_names[i], sizeof(g_names[i]), "%s", name);
        }
        break;
    }
    case 1: {
        char q[64];
        snprintf(q, sizeof(q), "Delete %s? It is only pretend.", g_names[i]);
        if (rt_confirm("Delete", q)) {
            snprintf(status, cap, "Deleted %s.", g_names[i]);
            for (int k = i; k < g_count - 1; k++) memcpy(g_names[k], g_names[k + 1], sizeof(g_names[k]));
            g_count--;
            list->count = g_count;
        }
        break;
    }
    case 2: {
        char m[96];
        snprintf(m, sizeof(m), "%s\nItem %d of %d.\nNothing here is real; it shows the widgets.", g_names[i], i + 1, g_count);
        rt_message("Details", m);
        break;
    }
    default: break;
    }
}

static int cmd_tuidemo(int, char **) {
    fw_tui_begin();
    int w = 0, h = 0;
    fw_tui_size(&w, &h);
    if (w <= 0) { fw_tui_end(); return 1; }   // refused; the reason is printed

    g_count = 24;
    for (int i = 0; i < g_count; i++) snprintf(g_names[i], sizeof(g_names[i]), "file-%02d.txt", i + 1);
    RtList list; rt_list_init(&list, g_count);
    RtRect body;
    char status[80] = "Arrows or the mouse move; a second click opens.";

    for (;;) {
        draw(&list, &body, status);
        FwTuiEvent e;
        if (!fw_tui_poll(&e)) {
            // Every loop that waits checks this: Ctrl+C, `kill`, and the SSH
            // connection dropping all arrive here, and nothing else would end it.
            if (fw_task_should_stop()) break;
            fw_task_sleep_ms(10);
            continue;
        }
        if (e.kind == FW_EV_RESIZE) continue;                         // drawn again at its new size
        int r = rt_list_event(&list, body, &e);
        if (r == RT_CHOSEN) { actions(&list, status, sizeof(status)); continue; }
        if (r != RT_NONE) continue;
        if (e.kind != RT_EV_KEY) continue;
        if (e.key == 'q' || e.key == FW_KEY_ESC) {
            if (rt_confirm("Quit", "Leave tuidemo?")) break;
        } else if (e.key == 'n' && g_count < MAXITEMS) {
            char name[24] = "";
            if (rt_prompt("New", "Name:", name, sizeof(name), 0) && name[0]) {
                snprintf(g_names[g_count++], sizeof(g_names[0]), "%s", name);
                list.count = g_count;
                list.sel = g_count - 1;
                snprintf(status, sizeof(status), "Added %s.", name);
            }
        } else if (e.key == 'p') {
            progress();
            snprintf(status, sizeof(status), "Copied (not really).");
        } else if (e.key == '?') {
            rt_message("About", "tuidemo shows the widgets in rpc_tui.h: a list, a menu, a yes/no box, a line of text, a message and a progress bar. Its source is the place to start a full-screen package.");
        } else if (e.key == 12) {                                     // Ctrl+L: a serial line has no resize event
            fw_tui_refresh();
        }
    }

    // ALWAYS. A terminal left in mouse-reporting mode sends escape sequences to
    // the shell for every click afterwards, which looks like the device typing.
    fw_tui_end();
    fw_printf("tuidemo: finished.\n");
    return 0;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("tuidemo", "a worked example of a full-screen package", cmd_tuidemo);
    return 0;
}
