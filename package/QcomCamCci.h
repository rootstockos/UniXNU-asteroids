/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* From UniXNU/QcomCamera e84684d include/QcomCamCci.h (BSD-2-Clause-Patent); changed: QcomCamOps is defined here, with what this file uses. */
/*
 * QcomCamCci.h - Qualcomm Camera Control Interface (CCI v2.x) I2C master engine.
 *
 * Aligns 1:1 with Linux drivers/i2c/busses/i2c-qcom-cci.c.
 */
#ifndef QCOM_CAM_CCI_H
#define QCOM_CAM_CCI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomCamOps {
    void     *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t region, uint32_t off);
    void     (*wr32)(void *ctx, uint32_t region, uint32_t off, uint32_t val);
    void     (*udelay)(void *ctx, uint32_t us);
} QcomCamOps;

/* ---- Register offsets (i2c-qcom-cci.c v2) ---- */
#define CCI2_HW_VERSION              0x0000U
#define CCI2_RESET_CMD               0x0004U
#define CCI2_RESET_CMD_MASK          0x0F73F3F7U
#define CCI2_RESET_CMD_M0_MASK       0x000003F1U
#define CCI2_RESET_CMD_M1_MASK       0x0003F001U
#define CCI2_QUEUE_START             0x0008U
#define CCI2_HALT_REQ                0x0034U

#define CCI2_SCL_CTL(m)              (0x0100U + 0x100U * (m))
#define CCI2_SDA_CTL_0(m)            (0x0104U + 0x100U * (m))
#define CCI2_SDA_CTL_1(m)            (0x0108U + 0x100U * (m))
#define CCI2_SDA_CTL_2(m)            (0x010CU + 0x100U * (m))
#define CCI2_MISC_CTL(m)             (0x0110U + 0x100U * (m))
#define CCI2_READ_DATA(m)            (0x0118U + 0x100U * (m))
#define CCI2_READ_BUF_LEVEL(m)       (0x011CU + 0x100U * (m))

#define CCI2_Q_EXEC_WORD_CNT(m, n)   (0x0300U + 0x200U * (m) + 0x100U * (n))
#define CCI2_Q_CUR_WORD_CNT(m, n)    (0x0304U + 0x200U * (m) + 0x100U * (n))
#define CCI2_Q_LOAD_DATA(m, n)       (0x0310U + 0x200U * (m) + 0x100U * (n))

#define CCI2_IRQ_GLOBAL_CLEAR        0x0C00U
#define CCI2_IRQ_MASK_0              0x0C04U
#define CCI2_IRQ_CLEAR_0             0x0C08U
#define CCI2_IRQ_STATUS_0            0x0C0CU

/* ---- IRQ status bits (i2c-qcom-cci.c) ---- */
#define CCI2_IRQ_M0_RD_DONE          (1U << 0)
#define CCI2_IRQ_M0_Q0_REPORT        (1U << 4)
#define CCI2_IRQ_M0_Q1_REPORT        (1U << 8)
#define CCI2_IRQ_M1_RD_DONE          (1U << 12)
#define CCI2_IRQ_M1_Q0_REPORT        (1U << 16)
#define CCI2_IRQ_M1_Q1_REPORT        (1U << 20)
#define CCI2_IRQ_RST_DONE_ACK        (1U << 24)
#define CCI2_IRQ_M0_HALT_ACK         (1U << 25)
#define CCI2_IRQ_M1_HALT_ACK         (1U << 26)
#define CCI2_IRQ_M0_Q0_NACK_ERR      (1U << 27)
#define CCI2_IRQ_M0_Q1_NACK_ERR      (1U << 28)
#define CCI2_IRQ_M1_Q0_NACK_ERR      (1U << 29)
#define CCI2_IRQ_M1_Q1_NACK_ERR      (1U << 30)
#define CCI2_IRQ_M0_ERROR            0x18000EE6U
#define CCI2_IRQ_M1_ERROR            0x60EE6000U

/* ---- Command opcodes (i2c-qcom-cci.c) ---- */
#define CCI2_OP_SET_PARAM            1U
#define CCI2_OP_REPORT               8U
#define CCI2_OP_WRITE                9U
#define CCI2_OP_READ                 10U
#define CCI2_REPORT_IRQ_EN           (1U << 8)

/* ---- Error codes ---- */
#define CCI2_ERR_TIMEOUT             0xDEAD0001U
#define CCI2_ERR_BAD_LEN             0xDEAD0002U
#define CCI2_ERR_BAD_ARG             0xDEAD0003U
#define CCI2_ERR_SHORT_READ          0xDEAD0004U

typedef enum QcomCamCciMode {
    QCOM_CAM_CCI_STANDARD  = 0, /* 100 kHz */
    QCOM_CAM_CCI_FAST      = 1, /* 400 kHz */
    QCOM_CAM_CCI_FAST_PLUS = 2, /* 1 MHz */
} QcomCamCciMode;

typedef struct QcomCamCciTiming {
    uint16_t thigh;
    uint16_t tlow;
    uint16_t tsu_sto;
    uint16_t tsu_sta;
    uint16_t thd_dat;
    uint16_t thd_sta;
    uint16_t tbuf;
    uint8_t  trdhld;
    uint8_t  tsp;
} QcomCamCciTiming;

/* Lookup exact Linux i2c-qcom-cci.c timing table entry */
const QcomCamCciTiming *qcom_cam_cci_timing(int is_37m5, QcomCamCciMode mode);

/* Reset and initialize both CCI masters */
int qcom_cam_cci_reset_init(const QcomCamOps *ops, uint32_t region, int is_37m5, QcomCamCciMode mode);

/* Pack a write queue sequence into out_words (returns word count, or 0 on error) */
uint32_t qcom_cam_cci_encode_write(uint8_t addr7, const uint8_t *buf, uint32_t len, uint32_t out_words[5]);

/* Pack a read queue sequence into out_words (returns word count, or 0 on error) */
uint32_t qcom_cam_cci_encode_read(uint8_t addr7, uint32_t len, uint32_t out_words[2]);

/* Execute low-level write/read on master m (0 or 1); returns 0 on success or IRQ/error code */
uint32_t qcom_cam_cci_write(const QcomCamOps *ops, uint32_t region, uint32_t master,
                            uint8_t addr7, const uint8_t *buf, uint32_t len);
uint32_t qcom_cam_cci_read(const QcomCamOps *ops, uint32_t region, uint32_t master,
                           uint8_t addr7, uint8_t *out, uint32_t len);

/* Convenience 8/16-bit register access helpers */
uint32_t qcom_cam_cci_read_reg(const QcomCamOps *ops, uint32_t region, uint32_t master,
                               uint8_t addr7, uint16_t reg, uint8_t reg_bytes,
                               uint8_t *out, uint32_t nbytes);
uint32_t qcom_cam_cci_write_reg(const QcomCamOps *ops, uint32_t region, uint32_t master,
                                uint8_t addr7, uint16_t reg, uint16_t val, uint8_t nbytes);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAM_CCI_H */
