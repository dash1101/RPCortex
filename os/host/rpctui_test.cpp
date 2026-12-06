// rpc_tui.h: the widgets a package's full-screen app draws with.
//
// The fw_tui_* calls are faked here as a grid of cells with an attribute per
// cell, and fw_tui_poll hands out a scripted list of keys and clicks. So a test
// can say what is on screen ("row 5 says 'item 3' in reverse video") and what a
// dialog answered, exactly as a package would see it. A dialog that waits for an
// event the script does not have fails the test instead of hanging it.

#include "../include/rpc_tui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

// --- the fake screen ------------------------------------------------------------------

static int  W = 60, H = 20;
static char cell[40][121];
static unsigned char attrs[40][120];
static int  presents;

static void put(int x, int y, char c, unsigned char a) {
    if (x < 0 || y < 0 || x >= W || y >= H) return;
    cell[y][x] = c; attrs[y][x] = a;
}
static void wipe(void) {
    for (int y = 0; y < 40; y++) { memset(cell[y], ' ', 120); cell[y][120] = 0; memset(attrs[y], 0, 120); }
}
extern "C" {
void fw_tui_size(int *w, int *h) { *w = W; *h = H; }
void fw_tui_clear(void) { wipe(); }
void fw_tui_text(int x, int y, const char *s, unsigned char a, unsigned char) { for (int i = 0; s[i]; i++) put(x + i, y, s[i], a); }
void fw_tui_fill(int x, int y, int w, int h, char ch, unsigned char a, unsigned char) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) put(x + i, y + j, ch, a);
}
void fw_tui_box(int x, int y, int w, int h, const char *title, unsigned char a, unsigned char) {
    for (int i = 0; i < w; i++) { put(x + i, y, '-', a); put(x + i, y + h - 1, '-', a); }
    for (int j = 0; j < h; j++) { put(x, y + j, '|', a); put(x + w - 1, y + j, '|', a); }
    if (title) fw_tui_text(x + 2, y, title, a, 0);
}
void fw_tui_present(void) { presents++; }

static FwTuiEvent script[64];
static int nscript, at;
int fw_tui_poll(FwTuiEvent *out) {
    if (at >= nscript) return 0;
    *out = script[at++];
    return 1;
}
static int g_stop;          // the task has been asked to stop
int fw_task_should_stop(void) { return g_stop; }
void fw_task_sleep_ms(uint32_t) {
    // Only reached when a dialog waits and the script has run out.
    printf("    FAIL a dialog waited for an event the test never sent\n");
    fails++;
    printf("  %d checks, %d failed\n", checks, fails);
    exit(1);
}
}

static void events_clear(void) { nscript = at = 0; }
static void key(int k) { FwTuiEvent e{}; e.kind = 1; e.key = k; script[nscript++] = e; }
static void click(int x, int y) { FwTuiEvent e{}; e.kind = 2; e.mouse = 0; e.x = (unsigned short)x; e.y = (unsigned short)y; script[nscript++] = e; }
static void wheel(int x, int y, bool down) { FwTuiEvent e{}; e.kind = 2; e.mouse = down ? 4 : 3; e.x = (unsigned short)x; e.y = (unsigned short)y; script[nscript++] = e; }
static void typed(const char *s) { for (; *s; s++) key(*s); }

static bool row_has(int y, const char *s) { return strstr(cell[y], s) != nullptr; }
static int  find_row(const char *s) { for (int y = 0; y < H; y++) if (row_has(y, s)) return y; return -1; }
static int  find_col(int y, const char *s) { const char *p = strstr(cell[y], s); return p ? (int)(p - cell[y]) : -1; }

// --- the tests -----------------------------------------------------------------------

static void label(void *, int i, char *out, unsigned cap) { snprintf(out, cap, "item %d", i); }

static void test_list(void) {
    printf("  list\n");
    wipe();
    RtList l; rt_list_init(&l, 100);
    RtRect r = {0, 2, 30, 10};
    rt_list_draw(&l, r, label, nullptr);
    ok(row_has(2, "item 0") && attrs[2][1] == FW_ATTR_REVERSE, "the first item, selected, at the top");
    ok(row_has(11, "item 9") && attrs[11][1] == FW_ATTR_NORMAL, "ten rows shown");
    ok(cell[2][29] == '#' || cell[2][29] == '|', "a scrollbar in the last column when it does not fit");

    FwTuiEvent e{}; e.kind = 1;
    e.key = FW_KEY_DOWN;
    for (int i = 0; i < 12; i++) ok(rt_list_event(&l, r, &e) == RT_USED, "down is used");
    ok(l.sel == 12 && l.top == 3, "moving past the bottom scrolls, keeping the selection on screen");
    e.key = FW_KEY_PGDN; rt_list_event(&l, r, &e);
    ok(l.sel == 21, "page down moves a page less one");
    e.key = FW_KEY_END; rt_list_event(&l, r, &e);
    ok(l.sel == 99 && l.top == 90, "End goes to the last, shown at the bottom");
    e.key = FW_KEY_DOWN; rt_list_event(&l, r, &e);
    ok(l.sel == 99, "and no further");
    e.key = FW_KEY_HOME; rt_list_event(&l, r, &e);
    ok(l.sel == 0 && l.top == 0, "Home goes back to the top");
    e.key = '\r';
    ok(rt_list_event(&l, r, &e) == RT_CHOSEN, "Enter chooses");
    e.key = FW_KEY_ESC;
    ok(rt_list_event(&l, r, &e) == RT_CANCEL, "Escape cancels");
    e.key = 'x';
    ok(rt_list_event(&l, r, &e) == RT_NONE, "other keys are left for the app");

    FwTuiEvent m{}; m.kind = 2; m.mouse = 0; m.x = 5; m.y = 6;
    ok(rt_list_event(&l, r, &m) == RT_USED && l.sel == 4, "a click selects the row clicked");
    ok(rt_list_event(&l, r, &m) == RT_CHOSEN, "a second click on it opens it");
    m.y = 1;
    ok(rt_list_event(&l, r, &m) == RT_NONE, "a click outside is not the list's");
    m.y = 5; m.mouse = 4;
    ok(rt_list_event(&l, r, &m) == RT_USED && l.sel == 7, "the wheel moves the selection");

    // The window shrinks: the selection stays on screen.
    l.sel = 9; l.top = 0;
    RtRect small = {0, 2, 30, 4};
    wipe();
    rt_list_draw(&l, small, label, nullptr);
    ok(l.top == 6 && row_has(5, "item 9") && attrs[5][1] == FW_ATTR_REVERSE, "after a resize the selection is still shown");

    RtList empty; rt_list_init(&empty, 0);
    wipe();
    rt_list_draw(&empty, r, label, nullptr);
    FwTuiEvent d{}; d.kind = 1; d.key = FW_KEY_DOWN;
    ok(rt_list_event(&empty, r, &d) == RT_NONE && empty.sel == 0, "an empty list takes nothing and breaks nothing");

    RtList few; rt_list_init(&few, 3);
    wipe();
    rt_list_draw(&few, r, label, nullptr);
    ok(cell[2][29] == ' ', "no scrollbar when everything fits");
}

static void test_input(void) {
    printf("  input\n");
    char buf[8] = "ab";
    RtInput in; rt_input_init(&in, buf, sizeof(buf));
    FwTuiEvent e{}; e.kind = 1;
    e.key = 'c'; rt_input_event(&in, &e);
    ok(!strcmp(buf, "abc") && in.cur == 3, "typing appends at the cursor");
    e.key = FW_KEY_LEFT; rt_input_event(&in, &e); rt_input_event(&in, &e);
    e.key = 'X'; rt_input_event(&in, &e);
    ok(!strcmp(buf, "aXbc") && in.cur == 2, "and inserts in the middle");
    e.key = 8; rt_input_event(&in, &e);
    ok(!strcmp(buf, "abc") && in.cur == 1, "backspace takes the one before");
    e.key = FW_KEY_DELETE; rt_input_event(&in, &e);
    ok(!strcmp(buf, "ac"), "delete takes the one under the cursor");
    e.key = FW_KEY_END; rt_input_event(&in, &e);
    for (int i = 0; i < 10; i++) { e.key = 'z'; rt_input_event(&in, &e); }
    ok(strlen(buf) == 7 && buf[7] == 0, "never past its buffer");
    e.key = 21; rt_input_event(&in, &e);
    ok(buf[0] == 0 && in.len == 0, "Ctrl+U clears");
    e.key = 8;
    ok(rt_input_event(&in, &e) == RT_USED && buf[0] == 0, "backspace at the start does nothing");
    e.key = '\r';
    ok(rt_input_event(&in, &e) == RT_CHOSEN, "Enter accepts");

    // Longer than the field: the end with the cursor stays visible.
    char longer[64] = "the quick brown fox jumps";
    RtInput li; rt_input_init(&li, longer, sizeof(longer));
    wipe();
    rt_input_draw(&li, 0, 0, 10, 1, 0);
    ok(row_has(0, "x jumps") && attrs[0][9] == FW_ATTR_REVERSE, "a long line scrolls to keep the cursor in view");
    wipe();
    rt_input_draw(&li, 0, 0, 30, 0, 1);
    ok(!row_has(0, "quick") && row_has(0, "*****"), "a secret field shows stars");
}

static void test_progress_hints(void) {
    printf("  progress and hints\n");
    wipe();
    rt_progress(0, 0, 40, 30, 120, "file.bin");
    ok(row_has(0, " 25%") && row_has(0, "file.bin") && cell[0][0] == '[', "percentage and label");
    int hashes = 0; for (int x = 0; x < 40; x++) hashes += cell[0][x] == '#';
    ok(hashes > 0 && hashes < 10, "a quarter of the bar filled");
    wipe();
    rt_progress(0, 0, 40, 500, 100, nullptr);
    ok(row_has(0, "100%"), "more than the total reads as done");
    wipe();
    rt_progress(0, 0, 40, 0, 0, nullptr);
    ok(row_has(0, "  0%"), "a total of 0 is not a division by zero");
    wipe();
    rt_hints(H - 1, W, "Enter open  q quit");
    ok(row_has(H - 1, "Enter open") && attrs[H - 1][W - 1] == FW_ATTR_REVERSE, "hints across the bottom");
}

static void test_dialogs(void) {
    printf("  dialogs\n");
    wipe(); events_clear(); key('y');
    ok(rt_confirm("Delete", "Delete notes.txt?") == 1, "y says yes");
    ok(find_row("Delete notes.txt?") > 0 && find_row("[ Yes ]") > 0, "the question and the buttons were drawn");
    int by = find_row("[ No ]");
    ok(by >= 0 && attrs[by][find_col(by, "[ No ]")] == FW_ATTR_REVERSE, "No has the focus to begin with");

    wipe(); events_clear(); key('\r');
    ok(rt_confirm("Delete", "Sure?") == 0, "Enter at once means No");
    wipe(); events_clear(); key('\t'); key('\r');
    ok(rt_confirm("Delete", "Sure?") == 1, "Tab to Yes, then Enter");
    wipe(); events_clear(); key(FW_KEY_ESC);
    ok(rt_confirm("Delete", "Sure?") == 0, "Escape is No");

    // Asked to stop with a dialog open and no key coming (the SSH connection the
    // app was drawn on has gone): every dialog gives up as if Escape was pressed,
    // instead of waiting for ever. With no stop, these would reach the
    // fw_task_sleep_ms above and fail.
    {
        g_stop = 1;
        wipe(); events_clear();
        ok(rt_confirm("Quit", "Leave?") == 0, "a stopped task's confirm is No");
        wipe(); events_clear();
        rt_message("About", "text");
        ok(true, "a stopped task's message returns");
        static const char *const items[] = {"one", "two"};
        wipe(); events_clear();
        ok(rt_menu("Pick", items, 2, 0) == -1, "a stopped task's menu is cancelled");
        char buf[16] = "";
        wipe(); events_clear();
        ok(rt_prompt("Name", "Name:", buf, sizeof(buf), 0) == 0, "a stopped task's prompt is cancelled");
        g_stop = 0;
    }

    // A click on Yes: draw once to find it, then send the click.
    {
        // Draw it once to find where Yes is, then click there.
        wipe(); events_clear(); key('n'); rt_confirm("Delete", "Sure?");
        int y = find_row("[ Yes ]"), x = find_col(y, "[ Yes ]");
        events_clear(); click(x + 2, y);
        ok(rt_confirm("Delete", "Sure?") == 1, "a click on Yes is yes");
    }

    // Long text wraps at spaces inside the box.
    wipe(); events_clear(); key('\r');
    W = 40;
    rt_message("Note", "This is a long sentence that has to be wrapped onto more than one line inside the box.");
    ok(find_row("This is a long") >= 0 && find_row("inside the box.") > find_row("This is a long"), "wrapped onto more lines");
    int ty = find_row("This is a long");
    ok(ty > 0 && cell[ty][0] != 'T' && strchr(cell[ty], '|') != nullptr, "and kept inside its box");
    W = 60;

    // A menu: down twice, Enter.
    static const char *const items[] = {"Open", "Rename", "Delete", "Properties"};
    wipe(); events_clear(); key(FW_KEY_DOWN); key(FW_KEY_DOWN); key('\r');
    ok(rt_menu("File", items, 4, 0) == 2, "menu: the third");
    wipe(); events_clear(); key(FW_KEY_ESC);
    ok(rt_menu("File", items, 4, 1) == -1, "menu: Escape is -1");
    wipe(); events_clear(); key('n'); rt_confirm("x", "x");      // draw nothing useful; just clear the script
    { RtRect mr = rt_center(14, 4); wipe(); events_clear(); wheel(mr.x + 3, mr.y + 2, true); key('\r');
      ok(rt_menu("File", items, 4, 0) == 3, "menu: the wheel moves down"); }
    wipe(); events_clear(); click(0, 0);
    ok(rt_menu("File", items, 4, 0) == -1, "menu: a click outside closes it");

    // A prompt: the offered answer is edited; cancel leaves the buffer alone.
    char name[32] = "notes";
    wipe(); events_clear(); typed(".txt"); key('\r');
    ok(rt_prompt("Rename", "New name:", name, sizeof(name), 0) == 1 && !strcmp(name, "notes.txt"), "prompt: edited and accepted");
    wipe(); events_clear(); typed("zzz"); key(FW_KEY_ESC);
    ok(rt_prompt("Rename", "New name:", name, sizeof(name), 0) == 0 && !strcmp(name, "notes.txt"), "prompt: Escape changes nothing");
    char tiny[4] = "";
    wipe(); events_clear(); typed("abcdef"); key('\r');
    ok(rt_prompt("Code", "Code:", tiny, sizeof(tiny), 1) == 1 && !strcmp(tiny, "abc"), "prompt: never past the caller's buffer");

    // A resize while a dialog is open: it comes back centred in the new size.
    wipe(); events_clear();
    FwTuiEvent rs{}; rs.kind = 3; script[nscript++] = rs; key('n');
    W = 30; H = 10;
    rt_confirm("Quit", "Quit?");
    int qy = find_row("Quit?");
    ok(qy > 0 && qy < H, "after a resize it is drawn inside the new size");
    W = 60; H = 20;
}

int main(void) {
    printf("rpctui_test\n");
    test_list();
    test_input();
    test_progress_hints();
    test_dialogs();
    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
