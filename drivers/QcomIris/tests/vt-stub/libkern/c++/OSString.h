/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_OSSTRING_H
#define VT_STUB_OSSTRING_H
#include <IOKit/IOService.h>

class OSString : public OSObject {
public:
    const char *str = "";
    const char *getCStringNoCopy() const { return str; }
};
#endif
