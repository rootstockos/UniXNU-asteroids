/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A raw picture through the camera's other picture processor, IPE: raw in, colour (NV12) out, in any size up to four times as large. Like IcpPicture.h, and with
 * its memory. Only what turns raw into colour is on: the interpolation of the missing colours, a matrix with offsets from red, green and blue to
 * brightness and colour, and the scaler. This phone's IPE has no white balance of its own; its gains go into the matrix. */
#ifndef ICP_COLOUR_H
#define ICP_COLOUR_H
#include "IcpPicture.h"
#ifdef __cplusplus
extern "C" {
#endif
enum {IcpColourConfig = 5, IcpColourFrame = 6, IcpColourDestroy = 8, IcpColourStream = 3 /* not in real time */};
/* The orders are larger than those of BPS, so they lie elsewhere. */
enum {IcpColourAtFrame = 0x3000, IcpColourAtSettings = 0xf000, IcpColourAtStrips = 0x11000, IcpColourAtPrograms = 0x26000, IcpColourAtList = 0x100 /* from there */,
      IcpColourAtProgram = 0x26200, IcpColourAtCommands = 0x30000};
enum {IcpColourConfigSize = 0x2ef8, IcpColourFrameSize = 0xb628, IcpColourSettingsSize = 0x1924, IcpColourStripsHead = 0x3280, IcpColourStripSize = 0x8fc,
      IcpColourOverlap = 4 /* pixels on each side of a strip */, IcpColourWide = 292 /* what a strip gives, when it makes the picture larger */, IcpColourLargest = 4,
      IcpColourMost = 1020 /* of 1023: 1022 and 1023 are rounded to 256 behind it */};
/* Raw: 10 bits, packed. Order: its first two colours, 0 red and green, 1 green and red, 2 blue and green, 3 green and blue. Out: rows of stride bytes; all even. */
struct icp_colour {uint32_t width, height, out_width, out_height, stride; uint32_t in_stride /* of the raw rows; 0: without a gap */, order /* of the colours */;
                   uint32_t format /* 0: these 10 bits; else the firmware's number of another one */; struct icp_window {uint32_t x, y, width, height;} window; /* what of it, in
                   1/256 of a pixel; 0 wide: all */;
                   uint32_t out_at, room; /* where the picture comes out and how much memory there is, when it is not that of the tests (0); what is left behind the picture is its scratch memory */};
enum {IcpRaw10 = 2, IcpRaw12 = 3, IcpRaw14 = 4 /* packed as cameras send them */, IcpBayer12 = 7 /* 12 bits in 16 */};
/* In 1/1024: rows brightness, blue, red difference; columns red, green, blue. add: in steps of 10 bits, after it. */
struct icp_matrix {int16_t by[3][3]; int16_t add[3];};
extern const struct icp_matrix icp_full_range;                   /* BT.601, 0 to 255 */
uint32_t icp_colour_at(const struct icp_colour *c);              /* where the colour part begins in the pixels' memory (brightness: icp_colour_from()) */
uint32_t icp_colour_from(const struct icp_colour *c);
uint32_t icp_colour_end(const struct icp_colour *c);
/* Many pictures in one session: as long as the sizes, rows, format and places are the same. After an error: close it. recipe: what differs from what is
 * said above; its registers come after the matrix and may replace it. NULL: nothing. */
int icp_colour_open(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, const struct icp_colour *c, struct icp_picture *p);
int icp_colour_next(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, const struct icp_colour *c, const struct icp_matrix *matrix,
                    const struct icp_recipe *recipe, struct icp_picture *p);
int icp_colour_close(const struct icp_io *io, struct icp_state *s, const struct icp_colour *c, struct icp_picture *p);
bool icp_colour_same(const struct icp_colour *a, const struct icp_colour *b);
#ifdef __cplusplus
}
#endif
#endif
