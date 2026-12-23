/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef VIDEO_DECODE_TEST_H
#define VIDEO_DECODE_TEST_H
#include <stddef.h>
/* Decodes the test clip on the ready VPU platform; true when every picture was right. summary: the result in one line. */
bool videoDecodeTest(char *summary, size_t size);
#endif
