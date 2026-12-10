// Whether a board's cached package list should be replaced by the one its
// firmware ships (shell/stock.cpp, stock_install_index). Pure, so the host can
// test it (host/stockindex_test.cpp).
//
//   cached  the board has a list in /os/pkg/repo.json
//   had     Stock.index_sum: the shipped list the firmware last wrote there, ""
//           when `pkg update` has written it since (or nothing ever recorded it)
//   want    the sum of the list this firmware ships
//
// No list: write it. A list `pkg update` fetched: keep it, since nothing says
// which of the two is newer (pkg install fetches again for a name it lacks). A
// list an earlier firmware wrote: replace it when this firmware's differs.
#pragma once
#include <string.h>

static inline bool stock_index_should_write(bool cached, const char *had, const char *want) {
    if (!cached) return true;
    if (!had || !had[0]) return false;
    return strcmp(had, want) != 0;
}
