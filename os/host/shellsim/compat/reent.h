// The browser simulator's stand-in for newlib's <reent.h>, for heap_rp2.cpp: the
// allocator's entry points take newlib's reentrancy structure, and only its errno
// is ever touched. shellsim.cpp's malloc passes none.
#pragma once
struct _reent { int _errno; };
