/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ../QcomQrtr.c against a sender that keeps count as Linux's router does (net/qrtr/af_qrtr.c, qrtr_tx_wait and qrtr_tx_resume): for each
 * destination it asks for a confirmation with the fifth message and stops after the tenth, until a confirmation names that destination. */
#include <stdio.h>
#include <string.h>
#include "../QcomQrtr.h"

enum {kOurNode = 1, kOurPort = 0x4000, kOtherPort = 0x4001, kNear = 5, kFar = 9, kPort = 22, kLow = 5, kHigh = 10};
static int failed;
#define CHECK(x) do {if (!(x)) {++failed; printf("router: FAILED line %d: %s\n", __LINE__, #x);}} while (0)

static void put(uint8_t *p, uint32_t v) {for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> 8 * i);}
static uint32_t get(const uint8_t *p) {return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}

static QcomQrtr q;
static unsigned refuse, confirmations, received;
static uint32_t senderNode, pending[2];   /* what the sender has outstanding for each of our two ports */

static int sent(void *context, const uint8_t *p, uint32_t length)
{
    (void)context;
    if (refuse) return -1;
    if (get(p + 4) != QCOM_QRTR_RESUME_TX) return 0;
    ++confirmations;
    const uint32_t node = get(p + 36), port = get(p + 40);
    /* the header: from the port that got the message, to the one that sent it */
    CHECK(length == 52 && get(p) == 1 && !get(p + 16) && get(p + 20) == 20);
    CHECK(get(p + 8) == kOurNode && get(p + 12) == port && get(p + 24) == senderNode && get(p + 28) == kPort);
    CHECK(get(p + 32) == QCOM_QRTR_RESUME_TX && !get(p + 44) && !get(p + 48));
    /* the body: whose count starts again. Any other name helps nobody. */
    if (node == kOurNode && (port == kOurPort || port == kOtherPort)) pending[port - kOurPort] = 0;
    return 0;
}
static void message(void *context, QcomQrtr *r, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length)
{
    (void)context; (void)r;
    CHECK(node == senderNode && from == kPort && length == 6 && get(data) == received && (port == kOurPort || port == kOtherPort));
    ++received;
}
static int deliver(uint32_t type, uint32_t from, uint32_t confirm, uint32_t to, const uint8_t *data, uint32_t length)
{
    uint8_t p[64] = {0};
    put(p, 1); put(p + 4, type); put(p + 8, senderNode); put(p + 12, from); put(p + 16, confirm); put(p + 20, length); put(p + 24, kOurNode); put(p + 28, to);
    memcpy(p + 32, data, length);
    return qcom_qrtr_receive(&q, p, 32 + ((length + 3) & ~3u));
}
static int next(uint32_t port)   /* 0 sent, -1 the sender waits */
{
    uint8_t data[6] = {0};
    uint32_t *count = &pending[port - kOurPort];
    if (*count >= kHigh) return -1;
    ++*count;
    put(data, received);
    return deliver(QCOM_QRTR_DATA, kPort, *count == kLow, port, data, sizeof data);
}
static void begin(void)
{
    uint8_t hello[20] = {0};
    put(hello, QCOM_QRTR_HELLO);
    refuse = confirmations = received = pending[0] = pending[1] = 0;
    qcom_qrtr_init(&q, kOurNode, sent, 0);
    CHECK(!qcom_qrtr_add_service(&q, 0x42, 1, kOurPort, message, 0) && !qcom_qrtr_add_service(&q, 0x43, 1, kOtherPort, message, 0));
    senderNode = kNear;
    CHECK(!deliver(QCOM_QRTR_HELLO, QCOM_QRTR_PORT_CTRL, 0, QCOM_QRTR_PORT_CTRL, hello, sizeof hello) && q.remote_node == kNear);
}

int main(void)
{
    begin();                              /* a long transfer, two ports in turn */
    for (unsigned i = 0; i < 1000; ++i) if (next(i & 1 ? kOtherPort : kOurPort)) break;
    CHECK(received == 1000 && confirmations == 200 && q.resumes_sent == 200 && !q.rx_unrouted);

    begin();                              /* a sender behind the node that said hello */
    senderNode = kFar;
    for (unsigned i = 0; i < 100; ++i) if (next(kOurPort)) break;
    CHECK(received == 100 && confirmations == 20);

    begin();                              /* nobody asked: nothing is confirmed; the sender's own confirmation is no message */
    uint8_t data[6] = {0}, resume[20] = {0};
    put(resume, QCOM_QRTR_RESUME_TX);
    CHECK(!deliver(QCOM_QRTR_DATA, kPort, 0, kOurPort, data, sizeof data) && !deliver(QCOM_QRTR_RESUME_TX, kPort, 0, kOurPort, resume, sizeof resume));
    CHECK(received == 1 && !confirmations);

    begin();                              /* a confirmation that could not be sent is not counted as sent */
    refuse = 1;
    unsigned got = 0;
    while (got < 100 && !next(kOurPort)) ++got;
    CHECK(got == kHigh && !q.resumes_sent && q.tx_refused == 1);
    if (!failed) puts("router: ok");
    return failed != 0;
}
