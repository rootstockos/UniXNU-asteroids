/* SPDX-License-Identifier: GPL-2.0-only */
/* The SM7635 ("volcano", Linux's Milos) video clock controller (videocc at 0xaaf0000) and the GCC video branches the VPU needs.
 * UniXNU-sm8550-common's kits/Sm8550Platform/Sm8550VideoCc with this SoC's differences, from the mainline videocc-milos and gcc-milos
 * drivers and the vendor's msm_vidc_iris2.c: one PLL, the GCC XO branch at 0x32024, a reset of the MVS0C clock beside the bus reset
 * (video_mvs0c_reset), its own MVS0 rates, and a domain that goes off before its clock. The sequences follow clk-alpha-pll (Lucid
 * EVO/OLE), clk-rcg2, clk-branch and gdsc. Register access goes through callbacks, so host tests run the same code against a model. */
#ifndef SM7635_VIDEO_CC_H
#define SM7635_VIDEO_CC_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define SM7635_GCC_BASE 0x00100000ULL
#define SM7635_GCC_SIZE 0x001f0000ULL
#define SM7635_VIDEO_CC_BASE 0x0aaf0000ULL
#define SM7635_VIDEO_CC_SIZE 0x00010000ULL

/* Offsets of one window each: GCC from SM7635_GCC_BASE, videocc from SM7635_VIDEO_CC_BASE. */
enum sm7635_video_cc_window {Sm7635VideoGcc = 0, Sm7635VideoCc = 1};
struct sm7635_video_cc_io {
    void *context;
    uint32_t (*read)(void *context, enum sm7635_video_cc_window window, uint32_t offset);
    void (*write)(void *context, enum sm7635_video_cc_window window, uint32_t offset, uint32_t value);  /* completes the store */
    void (*delay_us)(void *context, unsigned us);
};

/* The step that failed, for the caller's diagnostics. */
enum sm7635_video_cc_step {
    Sm7635VideoStepNone = 0,
    Sm7635VideoStepPll0Lock, Sm7635VideoStepRcg, Sm7635VideoStepMvs0cGdsc,
    Sm7635VideoStepMvs0Gdsc, Sm7635VideoStepAxiClock, Sm7635VideoStepCtrlClock, Sm7635VideoStepHwClock,
    Sm7635VideoStepRate, Sm7635VideoStepHwMode,
};
struct sm7635_video_cc_state {
    bool configured;        /* the PLLs were configured and the always-on branches turned on */
    bool controller_on;     /* MVS0C domain, bus reset pulsed, AXI and controller clocks */
    bool hardware_on;       /* MVS0 domain and core clock */
    uint32_t mvs0_hz;       /* the MVS0 root rate programmed */
    uint32_t mvs0_div;      /* the fixed MVS0 core divider read back (divide-by value) */
    uint32_t mvs0c_div;     /* the fixed MVS0C controller divider read back (divide-by value) */
    uint32_t failed_step;   /* enum sm7635_video_cc_step */
    uint32_t failed_value;  /* the register value at the failure */
};

/* The rates of the MVS0 root from PLL0 (videocc-milos ftbl_video_cc_mvs0_clk_src). The VPU core clock is this rate divided by the
 * read-only MVS0 divider. Returns false for a rate outside the table. */
bool sm7635_video_cc_mvs0_rate_supported(uint32_t hz);

/* videocc probe: the always-on branches (GCC video AHB and XO, videocc AHB, XO and sleep) and both PLLs configured (left in standby,
 * as clk_lucid_ole_pll_configure leaves them). PLL0 is configured for mvs0_hz so the root needs no later rate change. */
bool sm7635_video_cc_configure(const struct sm7635_video_cc_io *, struct sm7635_video_cc_state *, uint32_t mvs0_hz);
/* iris_vpu_power_on_controller: MVS0C domain on, GCC_VIDEO_AXI0 reset pulsed, AXI clock, controller clock (PLL0 and the MVS0 root
 * enabled under it). */
bool sm7635_video_cc_controller_on(const struct sm7635_video_cc_io *, struct sm7635_video_cc_state *);
/* iris_vpu_power_on_hw: MVS0 domain on and the VPU core clock. */
bool sm7635_video_cc_hardware_on(const struct sm7635_video_cc_io *, struct sm7635_video_cc_state *);
/* iris_vpu_switch_to_hwmode / power off: the MVS0 domain under hardware control (true) or software control (false). */
bool sm7635_video_cc_hardware_mode(const struct sm7635_video_cc_io *, struct sm7635_video_cc_state *, bool hardware);
/* iris_vpu_power_off_hw and iris_vpu_power_off_controller: the clocks off, then the domains. */
void sm7635_video_cc_hardware_off(const struct sm7635_video_cc_io *, struct sm7635_video_cc_state *);
void sm7635_video_cc_controller_off(const struct sm7635_video_cc_io *, struct sm7635_video_cc_state *);
#ifdef __cplusplus
}
#endif
#endif
