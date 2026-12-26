/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_CLOCK_H
#define VT_STUB_CLOCK_H
#include <IOKit/IOLib.h>
static inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
#endif
