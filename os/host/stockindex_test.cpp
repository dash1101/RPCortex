// The decision behind a firmware update replacing the shipped package list
// (core/stockindex.h).
#include "stockindex.h"
#include <stdio.h>
#include <stdlib.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main() {
    // A first boot: nothing cached, so the shipped list goes in.
    CHECK(stock_index_should_write(false, "", "0000beef"));
    CHECK(stock_index_should_write(false, nullptr, "0000beef"));
    // The same firmware booting again: already there.
    CHECK(!stock_index_should_write(true, "0000beef", "0000beef"));
    // A firmware update with a newer list, over the one the old firmware wrote.
    CHECK(stock_index_should_write(true, "0000beef", "1234abcd"));
    // `pkg update` wrote the cache since (it clears the record): kept.
    CHECK(!stock_index_should_write(true, "", "1234abcd"));
    CHECK(!stock_index_should_write(true, nullptr, "1234abcd"));
    if (fails) { printf("stockindex_test: %d failed\n", fails); return 1; }
    printf("stockindex_test: ok\n");
    return 0;
}
