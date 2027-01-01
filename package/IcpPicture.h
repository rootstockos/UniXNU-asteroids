/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* One raw picture through the camera's picture processor BPS, by way of the image control processor's firmware (IcpWire.h has to have said
 * hello). In this phone BPS takes raw and gives raw: with all its corrections off the picture has to come out as it went in. The picture is made
 * here. The hardware works in strips of at most 336 pixels: a small picture is one, a camera's (4096x3072) thirteen. Where which number goes is a
 * fact of the interface of the firmware CICP.FW.7.0-00021, and of no other; no code is from there. */
#ifndef ICP_PICTURE_H
#define ICP_PICTURE_H
#include "IcpWire.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Two more pieces of memory. The orders lie in the region the firmware shares with us, the picture where only the hardware looks. */
#define ICP_ORDERS ICP_SHARED
#define ICP_PIXELS 0x14c00000u
enum {IcpOrders = 0x200000, IcpPixels = 0x2000000};
enum {IcpAtConfig = 0, IcpAtFrame = 0x1000, IcpAtSettings = 0x3000, IcpAtStrips = 0x4000, IcpAtPrograms = 0xa000, IcpAtCommands = 0x10000,
      IcpCommandsSize = IcpOrders - IcpAtCommands /* it wants 1 MB, whatever the picture */};
/* The largest picture is 0xf00000 bytes. Behind the one that comes out are 64 KB that have to stay as they are. */
enum {IcpPictureMost = 0xf00000, IcpAtInput = 0, IcpAtOutput = 0xf10000, IcpBehind = 0x10000, IcpAtScratch = 0x1e20000,
      IcpScratchSize = IcpPixels - IcpAtScratch, IcpUntouched = 0xa5a5a5a5u};
enum {IcpConfigSize = 0x4e0, IcpFrameSize = 0x1650, IcpSettingsSize = 0x4fc, IcpStripsHead = 0x1280, IcpStripSize = 0x350,
      IcpStripWidth = 336, IcpStripsMost = 17};
struct icp_shape {uint32_t width, height;};           /* whole 64s of pixels wide */
extern const struct icp_shape icp_small, icp_full;
/* What differs from the usual: the firmware's settings (from the start of them), and what goes into which registers of a picture processor. table: not 0
 * for a run that fills the module's memory with this number instead, through the register at `at`. */
struct icp_setting {uint32_t at, value;};
struct icp_run {uint32_t at, count; const uint32_t *words; uint32_t table;};
struct icp_recipe {const struct icp_setting *settings; uint32_t setting_count; const struct icp_run *runs; uint32_t run_count;};
enum {IcpProgramGeneric = 72, IcpProgramCurve = 41, IcpWriteRun = 3 << 24, IcpWriteTable = 1 << 24,
      IcpTablePorts = 0x21 << 16 /* from the register it names, the place's number goes 4 bytes further, the values 8 */};

enum {IcpCmdCreate = 0x1010008, IcpCmdDirect = 0x101000a, IcpCmdIndirect = 0x101000e, IcpMsgCreated = 0x1020008, IcpMsgDirect = 0x102000a,
      IcpMsgIndirect = 0x102000e};
enum {IcpBpsConfig = 1, IcpBpsFrame = 2, IcpBpsDestroy = 4, IcpBpsStream = 1 /* not in real time */};

enum icp_picture_step {IcpPictureNone, IcpPictureSession, IcpPictureConfig, IcpPictureFrame, IcpPictureCompare, IcpPictureClose, IcpPictureDone};
struct icp_picture {
    int32_t step, error, closed;                      /* the step reached or failed; how the session ended, 0 good, 1 there was none */
    uint32_t handle, answer, result;                  /* the last answer's error and result, both the firmware's own numbers */
    uint32_t commands, scratch;                       /* bytes it wants for its command lists and as scratch memory */
    uint32_t waited;                                  /* ms for the picture */
    uint32_t written;                                 /* words that are not as we left them */
    uint32_t equal, apart, first, got, want;          /* pixels: as they should be, the largest distance; the first wrong one */
    uint32_t outside;                                 /* words changed behind the picture */
};
/* orders and pixels: IcpOrders and IcpPixels bytes, uncached, seen by the hardware at ICP_ORDERS and ICP_PIXELS. */
int icp_picture(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, volatile uint32_t *pixels, const struct icp_shape *shape,
                struct icp_picture *p);
/* What it shares with IcpColour.c: numbers into the orders, registers' values as commands (the end of them comes back), and a session: open, then as
 * many pictures of one size as one likes, then finish, also after an error. One found in a picture goes into p->error before that. */
struct icp_job {uint32_t stream, config, frame, destroy /* the firmware's numbers of these */, frame_at /* the picture's order; in it: */,
                size_at, scratch_at, commands /* bytes there are for them */, scratch, scratch_size /* its place in the pixels' memory */; bool scratch_first /* in the answer */;};
static inline void icp_word(volatile uint32_t *memory, uint32_t at, uint32_t value) {memory[at / 4] = value;}
static inline void icp_half(volatile uint32_t *memory, uint32_t at, uint32_t value)
{
    const unsigned shift = 8 * (at & 2);
    memory[at / 4] = (memory[at / 4] & ~(0xffffu << shift)) | value << shift;
}
/* icp_commands(): the runs that are tables if there is a place for those (it moves down), else the others. icp_program() adds what lies between two
 * places to a list of programs: registers are of one kind, and every module's tables are of their own. */
uint32_t icp_commands(volatile uint32_t *orders, uint32_t at, uint32_t *tables, const struct icp_run *runs, uint32_t count);
void icp_program(volatile uint32_t *orders, uint32_t list, uint32_t from, uint32_t to, uint32_t kind);
int icp_open(const struct icp_io *io, struct icp_state *s, const struct icp_job *job, struct icp_picture *p);
int icp_frame(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, const struct icp_job *job, struct icp_picture *p);
int icp_finish(const struct icp_io *io, struct icp_state *s, const struct icp_job *job, struct icp_picture *p);
/* For the tests: what the above writes, and a pixel of the picture. */
void icp_picture_prepare(volatile uint32_t *orders, volatile uint32_t *pixels, const struct icp_shape *shape);
uint32_t icp_picture_pixel(uint32_t x, uint32_t y);
#ifdef __cplusplus
}
#endif
#endif
