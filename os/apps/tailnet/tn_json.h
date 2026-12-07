// A streaming JSON reader: bytes in, in any pieces, events out.
//
// The control server's first map message is tens of kilobytes and the package
// has a few kilobytes to spare, so the map is never held: it is read as it
// arrives and only the values a node uses are kept. The reader tracks where it
// is (the path of keys and array indexes from the top) and calls back for every
// scalar and at the start and end of every object and array.
//
// Keys longer than TNJ_KEY_MAX-1 are cut short; every key the package looks for
// is shorter. String values are cut at TNJ_VAL_MAX-1 bytes and say so.
#ifndef TN_JSON_H
#define TN_JSON_H

#include <stdint.h>

#define TNJ_DEPTH   14
#define TNJ_KEY_MAX 24
#define TNJ_VAL_MAX 128

enum TnjType { TNJ_STRING, TNJ_NUMBER, TNJ_TRUE, TNJ_FALSE, TNJ_NULL, TNJ_OBJECT, TNJ_ARRAY };

// One open container. `key` is the key it sits under in its parent object ("" in
// an array, and for the top level); `index`, for an array, is the element being
// read (-1 before the first).
struct TnjFrame {
    char     key[TNJ_KEY_MAX];
    int32_t  index;
    uint8_t  is_array;
};

struct TnJson;
// A scalar. path[0..depth-1] are the containers around it; `key` is its key when
// the innermost is an object, null in an array (then path[depth-1].index says
// which element).
typedef void (*TnjValueFn)(TnJson *j, const char *key, TnjType type, const char *val, int len);
// A container opening (begin) or about to close. path[depth-1] is the container
// itself, so its key is path[depth-1].key.
typedef void (*TnjContainerFn)(TnJson *j, TnjType type, bool begin);

struct TnJson {
    // --- the caller's
    TnjValueFn     on_value;
    TnjContainerFn on_container;
    void          *ctx;
    // --- read-only to callbacks
    TnjFrame path[TNJ_DEPTH];
    int      depth;              // open containers
    bool     truncated;          // the current string value was cut
    bool     error;              // malformed input; everything after is ignored
    // --- internal
    uint8_t  state;
    uint8_t  in_key;
    uint8_t  esc_left;
    uint16_t uacc;
    char     buf[TNJ_VAL_MAX];
    int      blen;
    char     kbuf[TNJ_KEY_MAX];
    int      klen;
};

void tnj_init(TnJson *j);
// Feed bytes. Returns false once the input is known to be malformed.
bool tnj_feed(TnJson *j, const char *p, int n);
// True when one complete top-level value has been read (the reader is then
// ready for the next one after tnj_init).
bool tnj_done(const TnJson *j);

// For callbacks: is the path exactly these keys from the top? Each argument names
// one open container below the top level; "[]" matches any array element.
//   tnj_at(j, 2, "Peers", "[]")  inside an element of the top-level "Peers" array
bool tnj_at(const TnJson *j, int n, ...);

#endif
