// The streaming JSON reader (tn_json.h). RFC 8259, minus what a reader that keeps
// nothing cannot check (duplicate keys) and with numbers passed on as text.
#include "tn_json.h"

#include <stdarg.h>
#include <string.h>

enum {
    S_VALUE,       // a value is due (after '[', ',' in an array, ':' or at the top)
    S_ARRAY0,      // just after '[': a value or ']'
    S_OBJ0,        // just after '{': a key or '}'
    S_KEY,         // after ',' in an object: a key
    S_COLON,
    S_AFTER,       // a value ended: ',' or the closing bracket
    S_STRING,
    S_ESC,
    S_UHEX,
    S_LITERAL,
    S_DONE,
};

void tnj_init(TnJson *j) {
    TnjValueFn v = j->on_value;
    TnjContainerFn c = j->on_container;
    void *ctx = j->ctx;
    memset(j, 0, sizeof *j);
    j->on_value = v;
    j->on_container = c;
    j->ctx = ctx;
    j->state = S_VALUE;
}

bool tnj_done(const TnJson *j) { return j->state == S_DONE && !j->error; }

bool tnj_at(const TnJson *j, int n, ...) {
    if (j->depth != n + 1) return false;
    va_list ap;
    va_start(ap, n);
    bool ok = true;
    for (int i = 1; i <= n && ok; i++) {
        const char *k = va_arg(ap, const char *);
        if (k[0] == '[' && k[1] == ']') ok = j->path[i - 1].is_array;
        else ok = !j->path[i - 1].is_array && strcmp(j->path[i].key, k) == 0;
    }
    va_end(ap);
    return ok;
}

static bool in_array(const TnJson *j) {
    return j->depth > 0 && j->path[j->depth - 1].is_array;
}

static bool fail(TnJson *j) {
    j->error = true;
    return false;
}

// A value is starting at the current position: count it as an array element.
static void value_starts(TnJson *j) {
    if (in_array(j)) j->path[j->depth - 1].index++;
}

static const char *cur_key(TnJson *j) {
    return in_array(j) ? nullptr : j->kbuf;
}

// Nesting deeper than TNJ_DEPTH is refused as malformed: nothing a control
// server sends goes past 8, and a reader that guessed past its stack would
// misread the brackets.
static bool push(TnJson *j, bool is_array) {
    value_starts(j);
    if (j->depth == TNJ_DEPTH) return fail(j);
    TnjFrame *f = &j->path[j->depth];
    if (j->depth == 0 || in_array(j)) f->key[0] = 0;
    else memcpy(f->key, j->kbuf, TNJ_KEY_MAX);
    f->index = -1;
    f->is_array = is_array;
    j->depth++;
    if (j->on_container) j->on_container(j, is_array ? TNJ_ARRAY : TNJ_OBJECT, true);
    return true;
}

// The closing bracket `c` arrived.
static bool pop(TnJson *j, char c) {
    if (j->depth == 0) return fail(j);
    bool arr = j->path[j->depth - 1].is_array;
    if ((c == ']') != arr) return fail(j);
    if (j->on_container) j->on_container(j, arr ? TNJ_ARRAY : TNJ_OBJECT, false);
    j->depth--;
    j->state = j->depth ? S_AFTER : S_DONE;
    if (j->depth && !in_array(j)) j->kbuf[0] = 0;
    return true;
}

static void emit(TnJson *j, TnjType t) {
    j->buf[j->blen] = 0;
    if (j->on_value) j->on_value(j, cur_key(j), t, j->buf, j->blen);
    j->state = j->depth ? S_AFTER : S_DONE;
}

static void put(TnJson *j, char c) {
    if (j->in_key) {
        if (j->klen < TNJ_KEY_MAX - 1) j->kbuf[j->klen++] = c;
    } else if (j->blen < TNJ_VAL_MAX - 1) {
        j->buf[j->blen++] = c;
    } else {
        j->truncated = true;
    }
}

static void put_utf8(TnJson *j, unsigned cp) {
    if (cp < 0x80) { put(j, (char)cp); return; }
    if (cp < 0x800) { put(j, (char)(0xC0 | (cp >> 6))); put(j, (char)(0x80 | (cp & 0x3F))); return; }
    put(j, (char)(0xE0 | (cp >> 12)));
    put(j, (char)(0x80 | ((cp >> 6) & 0x3F)));
    put(j, (char)(0x80 | (cp & 0x3F)));
}

static bool literal_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '-' || c == '+' || c == '.' || c == 'E';
}

static bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static bool end_literal(TnJson *j) {
    j->buf[j->blen] = 0;
    TnjType t;
    if (!strcmp(j->buf, "true")) t = TNJ_TRUE;
    else if (!strcmp(j->buf, "false")) t = TNJ_FALSE;
    else if (!strcmp(j->buf, "null")) t = TNJ_NULL;
    else if ((j->buf[0] >= '0' && j->buf[0] <= '9') || j->buf[0] == '-') t = TNJ_NUMBER;
    else return fail(j);
    emit(j, t);
    return true;
}

static bool start_value(TnJson *j, char c) {
    if (c == '{') { if (!push(j, false)) return false; j->state = S_OBJ0; return true; }
    if (c == '[') { if (!push(j, true)) return false; j->state = S_ARRAY0; return true; }
    if (c == '"') {
        value_starts(j);
        j->in_key = 0; j->blen = 0; j->truncated = false;
        j->state = S_STRING;
        return true;
    }
    if (literal_char(c)) {
        value_starts(j);
        j->blen = 0; j->truncated = false;
        j->buf[j->blen++] = c;
        j->state = S_LITERAL;
        return true;
    }
    return fail(j);
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool tnj_feed(TnJson *j, const char *p, int n) {
    for (int i = 0; i < n && !j->error; i++) {
        char c = p[i];
        switch (j->state) {
        case S_VALUE:
            if (is_ws(c)) break;
            start_value(j, c);
            break;
        case S_ARRAY0:
            if (is_ws(c)) break;
            if (c == ']') { pop(j, c); break; }
            start_value(j, c);
            break;
        case S_OBJ0:
        case S_KEY:
            if (is_ws(c)) break;
            if (c == '}' && j->state == S_OBJ0) { pop(j, c); break; }
            if (c != '"') { fail(j); break; }
            j->in_key = 1; j->klen = 0;
            j->state = S_STRING;
            break;
        case S_COLON:
            if (is_ws(c)) break;
            if (c != ':') { fail(j); break; }
            j->state = S_VALUE;
            break;
        case S_AFTER:
            if (is_ws(c)) break;
            if (c == ',') { j->state = in_array(j) ? S_VALUE : S_KEY; break; }
            if (c == '}' || c == ']') { pop(j, c); break; }
            fail(j);
            break;
        case S_STRING:
            if (c == '\\') { j->state = S_ESC; break; }
            if (c == '"') {
                if (j->in_key) {
                    j->kbuf[j->klen] = 0;
                    j->in_key = 0;
                    j->state = S_COLON;
                } else {
                    emit(j, TNJ_STRING);
                }
                break;
            }
            if ((unsigned char)c < 0x20) { fail(j); break; }
            put(j, c);
            break;
        case S_ESC:
            j->state = S_STRING;
            switch (c) {
            case '"': case '\\': case '/': put(j, c); break;
            case 'b': put(j, '\b'); break;
            case 'f': put(j, '\f'); break;
            case 'n': put(j, '\n'); break;
            case 'r': put(j, '\r'); break;
            case 't': put(j, '\t'); break;
            case 'u': j->state = S_UHEX; j->esc_left = 4; j->uacc = 0; break;
            default: fail(j);
            }
            break;
        case S_UHEX: {
            int v = hexval(c);
            if (v < 0) { fail(j); break; }
            j->uacc = (uint16_t)((j->uacc << 4) | v);
            if (--j->esc_left == 0) {
                // A surrogate half is passed on as '?': nothing kept here is
                // outside the Basic Multilingual Plane.
                if (j->uacc >= 0xD800 && j->uacc <= 0xDFFF) put(j, '?');
                else put_utf8(j, j->uacc);
                j->state = S_STRING;
            }
            break;
        }
        case S_LITERAL:
            if (literal_char(c)) {
                if (j->blen < 31) j->buf[j->blen++] = c;
                else { fail(j); }
                break;
            }
            if (!end_literal(j)) break;
            // The character that ended it belongs to what comes next.
            i--;
            break;
        case S_DONE:
            if (!is_ws(c)) fail(j);
            break;
        }
    }
    return !j->error;
}
