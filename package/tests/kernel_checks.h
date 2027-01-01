/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The kernel's string.h stops the phone when more is written than the member that is named has room for ("string operation caused an
 * overflow"); macOS only looks at the whole object. */
#include <string.h>
#undef memset
#undef memcpy
#define memset(to, value, n) __builtin___memset_chk((to), (value), (n), __builtin_object_size((to), 1))
#define memcpy(to, from, n) __builtin___memcpy_chk((to), (from), (n), __builtin_object_size((to), 1))
