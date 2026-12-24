/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* From UniXNU/QcomCamera e84684d src/QcomCamCci.c (BSD-2-Clause-Patent), unchanged but for this line. */
/*
 * QcomCamCci.c - Qualcomm CCI v2.x I2C master engine (1:1 Linux i2c-qcom-cci.c).
 */
#include "QcomCamCci.h"

/* Exact Linux i2c-qcom-cci.c cci_hw_params[2][3] table */
static const QcomCamCciTiming kCciTimings[2][3] = {
    /* 19.2 MHz */
    {
        { 78, 114,  28,  28, 10,  77, 118, 6, 1 }, /* Standard 100 kHz */
        { 20,  28,  21,  21, 13,  18,  32, 6, 3 }, /* Fast 400 kHz */
        { 16,  22,  17,  18, 16,  15,  24, 6, 3 }, /* Fast+ 1 MHz (scaled fallback) */
    },
    /* 37.5 MHz */
    {
        { 201, 174, 204, 231, 22, 162, 227, 6, 3 }, /* Standard 100 kHz */
        {  38,  56,  40,  40, 22,  35,  62, 6, 3 }, /* Fast 400 kHz */
        {  16,  22,  17,  18, 16,  15,  24, 6, 3 }, /* Fast+ 1 MHz */
    },
};

const QcomCamCciTiming *qcom_cam_cci_timing(int is_37m5, QcomCamCciMode mode)
{
    const int rate_idx = is_37m5 ? 1 : 0;
    const int mode_idx = ((unsigned)mode <= (unsigned)QCOM_CAM_CCI_FAST_PLUS)
                             ? (int)mode : (int)QCOM_CAM_CCI_FAST;
    return &kCciTimings[rate_idx][mode_idx];
}

int qcom_cam_cci_reset_init(const QcomCamOps *ops, uint32_t region, int is_37m5, QcomCamCciMode mode)
{
    if (!ops) return 0;

    ops->wr32(ops->ctx, region, CCI2_IRQ_MASK_0, 0xFFFFFFFFU);
    ops->wr32(ops->ctx, region, CCI2_IRQ_CLEAR_0, 0xFFFFFFFFU);
    ops->wr32(ops->ctx, region, CCI2_IRQ_GLOBAL_CLEAR, 1U);
    ops->wr32(ops->ctx, region, CCI2_RESET_CMD, CCI2_RESET_CMD_MASK);

    int rst_ok = 0;
    for (uint32_t i = 0; i < 500U; i++) {
        const uint32_t st = ops->rd32(ops->ctx, region, CCI2_IRQ_STATUS_0);
        if (st & CCI2_IRQ_RST_DONE_ACK) {
            ops->wr32(ops->ctx, region, CCI2_IRQ_CLEAR_0, st);
            ops->wr32(ops->ctx, region, CCI2_IRQ_GLOBAL_CLEAR, 1U);
            rst_ok = 1;
            break;
        }
        if (ops->udelay) ops->udelay(ops->ctx, 20U);
    }

    const QcomCamCciTiming *t = qcom_cam_cci_timing(is_37m5, mode);
    for (uint32_t m = 0; m < 2U; m++) {
        ops->wr32(ops->ctx, region, CCI2_SCL_CTL(m),   ((uint32_t)t->thigh << 16) | t->tlow);
        ops->wr32(ops->ctx, region, CCI2_SDA_CTL_0(m), ((uint32_t)t->tsu_sto << 16) | t->tsu_sta);
        ops->wr32(ops->ctx, region, CCI2_SDA_CTL_1(m), ((uint32_t)t->thd_dat << 16) | t->thd_sta);
        ops->wr32(ops->ctx, region, CCI2_SDA_CTL_2(m), ((uint32_t)t->tbuf << 16));
        ops->wr32(ops->ctx, region, CCI2_MISC_CTL(m),  ((uint32_t)t->trdhld << 4) | t->tsp);
    }
    return rst_ok;
}

uint32_t qcom_cam_cci_encode_write(uint8_t addr7, const uint8_t *buf, uint32_t len, uint32_t out_words[5])
{
    if (!buf || !out_words || len == 0U || len > 11U || addr7 > 0x7FU) return 0U;

    uint32_t n = 0U;
    out_words[n++] = CCI2_OP_SET_PARAM | ((uint32_t)(addr7 & 0x7FU) << 4);

    uint8_t load[16] = {0};
    load[0] = (uint8_t)(CCI2_OP_WRITE | (len << 4));
    for (uint32_t j = 0; j < len; j++) load[1U + j] = buf[j];

    for (uint32_t j = 0; j < 1U + len; j += 4U) {
        out_words[n++] = (uint32_t)load[j] |
                         ((uint32_t)load[j + 1U] << 8) |
                         ((uint32_t)load[j + 2U] << 16) |
                         ((uint32_t)load[j + 3U] << 24);
    }
    out_words[n++] = CCI2_OP_REPORT | CCI2_REPORT_IRQ_EN;
    return n;
}

uint32_t qcom_cam_cci_encode_read(uint8_t addr7, uint32_t len, uint32_t out_words[2])
{
    if (!out_words || len == 0U || len > 12U || addr7 > 0x7FU) return 0U;
    out_words[0] = CCI2_OP_SET_PARAM | ((uint32_t)(addr7 & 0x7FU) << 4);
    out_words[1] = CCI2_OP_READ | (len << 4);
    return 2U;
}

static uint32_t cci_run_queue(const QcomCamOps *ops, uint32_t region, uint32_t m, uint32_t q)
{
    const uint32_t cnt = ops->rd32(ops->ctx, region, CCI2_Q_CUR_WORD_CNT(m, q));
    ops->wr32(ops->ctx, region, CCI2_Q_EXEC_WORD_CNT(m, q), cnt);
    ops->wr32(ops->ctx, region, CCI2_IRQ_CLEAR_0, 0xFFFFFFFFU);
    ops->wr32(ops->ctx, region, CCI2_IRQ_GLOBAL_CLEAR, 1U);
    ops->wr32(ops->ctx, region, CCI2_QUEUE_START, 1U << (m * 2U + q));

    const uint32_t done_mask = (m == 0U)
        ? (CCI2_IRQ_M0_RD_DONE | CCI2_IRQ_M0_Q0_REPORT | CCI2_IRQ_M0_Q1_REPORT)
        : (CCI2_IRQ_M1_RD_DONE | CCI2_IRQ_M1_Q0_REPORT | CCI2_IRQ_M1_Q1_REPORT);
    const uint32_t err_mask = (m == 0U) ? CCI2_IRQ_M0_ERROR : CCI2_IRQ_M1_ERROR;

    for (uint32_t i = 0; i < 1000U; i++) {
        const uint32_t st = ops->rd32(ops->ctx, region, CCI2_IRQ_STATUS_0);
        if (st & (done_mask | err_mask)) {
            ops->wr32(ops->ctx, region, CCI2_IRQ_CLEAR_0, st);
            ops->wr32(ops->ctx, region, CCI2_IRQ_GLOBAL_CLEAR, 1U);
            if (st & err_mask) {
                /* Halt & reset master on NACK/bus error */
                ops->wr32(ops->ctx, region, CCI2_HALT_REQ, 1U << m);
                if (ops->udelay) ops->udelay(ops->ctx, 100U);
                ops->wr32(ops->ctx, region, CCI2_RESET_CMD,
                          (m == 0U) ? CCI2_RESET_CMD_M0_MASK : CCI2_RESET_CMD_M1_MASK);
                if (ops->udelay) ops->udelay(ops->ctx, 100U);
                ops->wr32(ops->ctx, region, CCI2_IRQ_CLEAR_0, 0xFFFFFFFFU);
                ops->wr32(ops->ctx, region, CCI2_IRQ_GLOBAL_CLEAR, 1U);
                return st;
            }
            return 0U;
        }
        if (ops->udelay) ops->udelay(ops->ctx, 20U);
    }
    return CCI2_ERR_TIMEOUT;
}

uint32_t qcom_cam_cci_write(const QcomCamOps *ops, uint32_t region, uint32_t master,
                            uint8_t addr7, const uint8_t *buf, uint32_t len)
{
    if (!ops || master > 1U) return CCI2_ERR_BAD_ARG;
    uint32_t words[5];
    const uint32_t n = qcom_cam_cci_encode_write(addr7, buf, len, words);
    if (n == 0U) return CCI2_ERR_BAD_LEN;
    for (uint32_t i = 0; i < n; i++) {
        ops->wr32(ops->ctx, region, CCI2_Q_LOAD_DATA(master, 0U), words[i]);
    }
    return cci_run_queue(ops, region, master, 0U);
}

uint32_t qcom_cam_cci_read(const QcomCamOps *ops, uint32_t region, uint32_t master,
                           uint8_t addr7, uint8_t *out, uint32_t len)
{
    if (!ops || !out || master > 1U) return CCI2_ERR_BAD_ARG;
    uint32_t words[2];
    if (qcom_cam_cci_encode_read(addr7, len, words) == 0U) return CCI2_ERR_BAD_LEN;
    ops->wr32(ops->ctx, region, CCI2_Q_LOAD_DATA(master, 1U), words[0]);
    ops->wr32(ops->ctx, region, CCI2_Q_LOAD_DATA(master, 1U), words[1]);

    const uint32_t err = cci_run_queue(ops, region, master, 1U);
    if (err != 0U) return err;

    uint32_t level = ops->rd32(ops->ctx, region, CCI2_READ_BUF_LEVEL(master));
    uint32_t idx = 0U;
    int first = 1;
    while (level > 0U) {
        const uint32_t w = ops->rd32(ops->ctx, region, CCI2_READ_DATA(master));
        for (uint32_t i = 0; i < 4U && idx < len; i++) {
            /* Byte 0 is dummy slave status per Linux i2c-qcom-cci.c */
            if (first) { first = 0; continue; }
            out[idx++] = (uint8_t)((w >> (i * 8U)) & 0xFFU);
        }
        level--;
    }
    return (idx == len) ? 0U : CCI2_ERR_SHORT_READ;
}

uint32_t qcom_cam_cci_read_reg(const QcomCamOps *ops, uint32_t region, uint32_t master,
                               uint8_t addr7, uint16_t reg, uint8_t reg_bytes,
                               uint8_t *out, uint32_t nbytes)
{
    if (reg_bytes != 1U && reg_bytes != 2U) return CCI2_ERR_BAD_ARG;
    uint8_t rb[2];
    if (reg_bytes == 2U) {
        rb[0] = (uint8_t)(reg >> 8);
        rb[1] = (uint8_t)(reg & 0xFFU);
    } else {
        rb[0] = (uint8_t)(reg & 0xFFU);
    }
    const uint32_t err = qcom_cam_cci_write(ops, region, master, addr7, rb, reg_bytes);
    if (err != 0U) return err;
    return qcom_cam_cci_read(ops, region, master, addr7, out, nbytes);
}

uint32_t qcom_cam_cci_write_reg(const QcomCamOps *ops, uint32_t region, uint32_t master,
                                uint8_t addr7, uint16_t reg, uint16_t val, uint8_t nbytes)
{
    if (nbytes != 1U && nbytes != 2U) return CCI2_ERR_BAD_ARG;
    uint8_t b[4];
    b[0] = (uint8_t)(reg >> 8);
    b[1] = (uint8_t)(reg & 0xFFU);
    if (nbytes == 1U) {
        b[2] = (uint8_t)(val & 0xFFU);
        return qcom_cam_cci_write(ops, region, master, addr7, b, 3U);
    }
    b[2] = (uint8_t)(val >> 8);
    b[3] = (uint8_t)(val & 0xFFU);
    return qcom_cam_cci_write(ops, region, master, addr7, b, 4U);
}
