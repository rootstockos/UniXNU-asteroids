/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Secure channel manager calls of the peripheral authentication service (PAS) in the SMCCC convention: the function id (standard call,
 * SMC64, SiP owner, service 2) and the argument-type word in x1. The SMC itself lives in the kernel glue; these encoders are what the
 * host tests check. */
#ifndef QCOM_SCM_H
#define QCOM_SCM_H
#include <stdint.h>

#define QCOM_SCM_SVC_PIL 0x02u
#define QCOM_SCM_PAS_INIT_IMAGE 0x01u
#define QCOM_SCM_PAS_MEM_SETUP 0x02u
#define QCOM_SCM_PAS_AUTH_AND_RESET 0x05u
#define QCOM_SCM_PAS_SHUTDOWN 0x06u
#define QCOM_SCM_PAS_IS_SUPPORTED 0x07u
#define QCOM_SCM_VAL 0u
#define QCOM_SCM_RO 1u
#define QCOM_SCM_RW 2u
#define QCOM_SCM_INTERRUPTED 1    /* x0 of a call the secure world wants resumed (x6 carries its session) */
#define QCOM_SCM_V2_EBUSY (-12)   /* busy: retry after a pause */

static inline uint32_t qcom_scm_fn(uint32_t svc, uint32_t cmd)
{
    return (1u << 30) /* SMC64 */ | (2u << 24) /* SiP */ | ((svc & 0xff) << 8) | (cmd & 0xff);
}
/* Argument count in bits 3:0, the type of argument i in bits 5+2i:4+2i. */
static inline uint32_t qcom_scm_args(unsigned count, unsigned t0, unsigned t1, unsigned t2)
{
    return (count & 0xf) | (t0 & 3) << 4 | (t1 & 3) << 6 | (t2 & 3) << 8;
}

/* Memory given to more owners (service 12): from Linux alone to Linux and the modem, both to read and write, as Linux shares the modem's
 * storage buffer. The three lists the call reads, and its arguments past the third, go into table (QCOM_SCM_SHARE_BYTES, 64-byte aligned,
 * at table_pa); x gets the call. */
#define QCOM_SCM_SVC_MP 0x0cu
#define QCOM_SCM_MP_ASSIGN 0x16u
#define QCOM_SCM_VMID_HLOS 3u
#define QCOM_SCM_VMID_MODEM 15u
#define QCOM_SCM_SHARE_BYTES 320u
static inline void qcom_scm_share(uint64_t x[6], uint32_t table[QCOM_SCM_SHARE_BYTES / 4], uint64_t table_pa, uint64_t pa, uint64_t bytes)
{
    const uint64_t map = table_pa + 64, owners = table_pa + 128, more = table_pa + 256;
    for (unsigned i = 0; i < QCOM_SCM_SHARE_BYTES / 4; ++i) table[i] = 0;
    table[0] = QCOM_SCM_VMID_HLOS;
    table[16] = (uint32_t)pa; table[17] = (uint32_t)(pa >> 32); table[18] = (uint32_t)bytes; table[19] = (uint32_t)(bytes >> 32);
    table[32] = QCOM_SCM_VMID_HLOS; table[33] = 6;    /* read and write; then a context, its size and a spare word: none */
    table[38] = QCOM_SCM_VMID_MODEM; table[39] = 6;
    table[64] = 4;                                    /* arguments four to seven: the size of the first list, ... */
    table[66] = (uint32_t)owners; table[67] = (uint32_t)(owners >> 32);
    table[68] = 48;
    x[0] = qcom_scm_fn(QCOM_SCM_SVC_MP, QCOM_SCM_MP_ASSIGN);
    x[1] = qcom_scm_args(7, QCOM_SCM_RO, QCOM_SCM_VAL, QCOM_SCM_RO) | QCOM_SCM_RO << 12;   /* the rest are values */
    x[2] = map; x[3] = 16; x[4] = table_pa; x[5] = more;
}

/* IPCC (the inter-processor doorbells): a doorbell id is client << 16 | signal. */
#define QCOM_IPCC_SEND 0x0cu
#define QCOM_IPCC_RECV_ID 0x10u
#define QCOM_IPCC_RECV_ENABLE 0x14u
#define QCOM_IPCC_RECV_DISABLE 0x18u
#define QCOM_IPCC_RECV_CLEAR 0x1cu
#define QCOM_IPCC_NONE 0xffffffffu
#define QCOM_IPCC_CLIENT_AOP 0u
#define QCOM_IPCC_CLIENT_LPASS 3u
#define QCOM_IPCC_SIGNAL_GLINK_QMP 0u
#define QCOM_IPCC_SIGNAL_SMP2P 2u
static inline uint32_t qcom_ipcc_id(uint32_t client, uint32_t signal) {return client << 16 | (signal & 0xffff);}

#endif
