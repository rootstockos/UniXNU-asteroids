/* SPDX-License-Identifier: GPL-2.0-only */
/* sources: src/IrisSession.c src/IrisHfi.c src/IrisBuffers.c deps/linux/drivers/media/platform/qcom/iris/iris_vpu_buffer.c */
/* The session state machine against a recording firmware: the decoder's open, input start, first settings change, output start,
 * buffers, drain and close; the encoder's start with client capabilities; and the mainline order of the commands. */
#include "QcomIrisSession.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct sent {uint32_t type, port, payload_info, payload0, flags, size; struct qcom_iris_hfi_buffer buffer;};
static struct sent sent[4096];
static unsigned count, allocated, released;
static struct qcom_iris_frame outputs[64], inputs[64];
static unsigned output_count, input_count;
static struct qcom_iris_stream_info info;
static bool changed;

static void deliver(struct qcom_iris_session *s, uint32_t type, uint32_t port, uint32_t flags, const void *payload, uint32_t size);
static int send(void *c, const void *m, uint32_t n)
{
    (void)c;
    assert(qcom_iris_hfi_valid(m, n));
    for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(m, NULL); p; p = qcom_iris_hfi_next(m, p)) {
        assert(count < 4096);
        struct sent *e = &sent[count++];
        e->type = p->type; e->port = p->port; e->payload_info = p->payload_info; e->flags = p->flags; e->size = p->size;
        e->payload0 = p->size > 32 ? p->payload[0] : 0;
        if (p->type == HFI_CMD_BUFFER) memcpy(&e->buffer, p->payload, sizeof e->buffer);
    }
    return 0;
}
static uint64_t next_addr = 0x30000000;
static int allocate(void *c, uint32_t bytes, uint64_t *addr, void **handle)
{
    (void)c;
    *addr = next_addr;
    next_addr += (bytes + 4095) & ~4095u;
    *handle = (void *)(uintptr_t)++allocated;
    return 0;
}
static void release(void *c, void *h) {(void)c; (void)h; ++released;}
/* the firmware answers the command being waited for */
static bool wait(void *c, struct qcom_iris_session *s, unsigned ms)
{
    (void)c; (void)ms;
    const struct sent *last = &sent[count - 1];
    deliver(s, last->type, last->port, HFI_FW_FLAGS_SUCCESS, NULL, 0);
    return s->responded;
}
static void signal(void *c, struct qcom_iris_session *s) {(void)c; (void)s;}
static void input_done(void *c, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {(void)c; (void)s; inputs[input_count++] = *f;}
static void output_done(void *c, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {(void)c; (void)s; outputs[output_count++] = *f;}
static void settings_change(void *c, struct qcom_iris_session *s, const struct qcom_iris_stream_info *i) {(void)c; (void)s; info = *i; changed = true;}
static void failed(void *c, struct qcom_iris_session *s, uint32_t e) {(void)c; (void)s; printf("failed %#x\n", e); assert(0);}
static const struct qcom_iris_session_ops ops = {NULL, send, allocate, release, wait, signal, input_done, output_done, settings_change, failed};

/* a firmware message of one or more packets */
static uint8_t message[4096];
static struct qcom_iris_hfi_writer writer;
static void begin(struct qcom_iris_session *s) {qcom_iris_hfi_begin(&writer, message, sizeof message, s->session_id, 1);}
static void add(uint32_t type, uint32_t port, uint32_t flags, uint32_t info_type, const void *payload, uint32_t size)
{
    qcom_iris_hfi_add(&writer, type, flags, info_type, port, 0, payload, size);
}
static void finish(struct qcom_iris_session *s) {assert(qcom_iris_hfi_valid(message, qcom_iris_hfi_size(&writer))); qcom_iris_session_handle(s, message);}
static void deliver(struct qcom_iris_session *s, uint32_t type, uint32_t port, uint32_t flags, const void *payload, uint32_t size)
{
    begin(s);
    add(type, port, flags, size ? HFI_PAYLOAD_U32 : HFI_PAYLOAD_NONE, payload, size);
    finish(s);
}
static void buffer_done(struct qcom_iris_session *s, uint32_t type, uint32_t port, uint32_t index, uint64_t addr, uint32_t size,
                        uint32_t flags, uint64_t timestamp, uint32_t picture)
{
    struct qcom_iris_hfi_buffer b = {0};
    b.type = type; b.index = index; b.base_address = addr; b.data_size = size; b.flags = flags; b.timestamp = timestamp;
    begin(s);
    if (picture) add(HFI_PROP_PICTURE_TYPE, port, 0, HFI_PAYLOAD_U32, &picture, 4);
    add(HFI_CMD_BUFFER, port, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, &b, sizeof b);
    finish(s);
}
static int find(unsigned from, uint32_t type, uint32_t port)
{
    for (unsigned i = from; i < count; ++i) if (sent[i].type == type && (port == ~0u || sent[i].port == port)) return (int)i;
    return -1;
}

static void decoder(void)
{
    static struct qcom_iris_session s;
    uint32_t header_id = 0, packet_id = 0;
    qcom_iris_session_init(&s, &ops, &header_id, &packet_id, 1, false, QcomIrisCodecH264, 4);
    assert(!qcom_iris_session_open(&s) && s.state == QcomIrisInit);
    assert(sent[0].type == HFI_CMD_OPEN && sent[0].payload0 == 1 && sent[1].type == HFI_PROP_CODEC &&
           sent[1].payload0 == HFI_CODEC_DECODE_AVC && sent[2].type == HFI_PROP_DEC_DEFAULT_HEADER && sent[2].payload0 == 0);
    assert(!qcom_iris_decoder_set_format(&s, 1920, 1080));
    const unsigned before = count;
    assert(!qcom_iris_decoder_start_input(&s) && s.state == QcomIrisInputStreaming);
    /* config params first (bitstream resolution aligned to 16), then the capabilities, persist, input internal buffers, START */
    const int res = find(before, HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM);
    assert(res == (int)before && sent[res].payload0 == (1920u << 16 | 1088));
    const int stage = find(before, HFI_PROP_STAGE, HFI_PORT_NONE), pipe = find(before, HFI_PROP_PIPE, HFI_PORT_NONE);
    assert(stage > res && sent[stage].payload0 == 2 && pipe > stage && sent[pipe].payload0 == 4);
    const int persist = find(before, HFI_CMD_BUFFER, ~0u);
    assert(persist > pipe && sent[persist].buffer.type == HFI_BUFFER_PERSIST && sent[persist].port == HFI_PORT_NONE);
    const int comv = find(before, HFI_PROP_COMV_BUFFER_COUNT, HFI_PORT_BITSTREAM);
    assert(comv > persist && sent[comv + 1].type == HFI_CMD_BUFFER && sent[comv + 1].buffer.type == HFI_BUFFER_COMV);
    const int subscribe = find(before, HFI_CMD_SUBSCRIBE_MODE, HFI_PORT_BITSTREAM);
    const int start = find(before, HFI_CMD_START, HFI_PORT_BITSTREAM);
    assert(subscribe > comv && start > subscribe && sent[subscribe].payload0 == HFI_MODE_PORT_SETTINGS_CHANGE);
    assert(find(before, HFI_CMD_PAUSE, ~0u) < 0);

    /* the firmware parsed the stream: 1920x1088 coded, 8 pixels cropped at the bottom, 18 output buffers */
    begin(&s);
    const uint32_t resolution = 1920u << 16 | 1088, crop[2] = {0, 8}, depth = (8u << 16) | 8, frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG, min = 18;
    add(HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &resolution, 4);
    add(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_64_PACKED, crop, 8);
    add(HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &depth, 4);
    add(HFI_PROP_CODED_FRAMES, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &frames, 4);
    add(HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &min, 4);
    add(HFI_CMD_SETTINGS_CHANGE, HFI_PORT_BITSTREAM, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, NULL, 0);
    finish(&s);
    assert(changed && info.supported && info.coded_width == 1920 && info.coded_height == 1088 && info.crop_height == 1080);
    assert(info.output_width == 1920 && info.output_height == 1088 && info.output_min_count == 18 && info.output_size > 1920 * 1088);
    assert((s.sub_state & (QcomIrisSubFirstIpsc | QcomIrisSubInputPause)) == (QcomIrisSubFirstIpsc | QcomIrisSubInputPause));

    /* output start: input internal buffers released and made anew, RESUME with SETTINGS_CHANGE, the output subscription, START raw */
    const unsigned out_before = count;
    assert(!qcom_iris_decoder_start_output(&s, 1920, 1088) && s.state == QcomIrisStreaming && !s.sub_state);
    const int stride = find(out_before, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW);
    assert(stride >= 0 && sent[stride].payload0 == (1920u << 16 | 1088));
    const int released_bin = find(out_before, HFI_CMD_BUFFER, HFI_PORT_BITSTREAM);
    assert(released_bin > stride && (sent[released_bin].buffer.flags & HFI_BUF_HOST_FLAG_RELEASE));
    const int resume = find(out_before, HFI_CMD_RESUME, HFI_PORT_BITSTREAM);
    assert(resume > released_bin && sent[resume].payload0 == HFI_CMD_SETTINGS_CHANGE);
    const int raw_start = find(out_before, HFI_CMD_START, HFI_PORT_RAW);
    assert(raw_start > resume);
    unsigned dpb = 0;
    for (unsigned i = raw_start; i < count; ++i) if (sent[i].type == HFI_CMD_BUFFER && sent[i].buffer.type == HFI_BUFFER_DPB) ++dpb;
    assert(dpb == 18);
    /* the firmware gives the old input internal buffers back: they are destroyed */
    const unsigned released_before = released;
    for (unsigned i = out_before; i < count; ++i)
        if (sent[i].type == HFI_CMD_BUFFER && (sent[i].buffer.flags & HFI_BUF_HOST_FLAG_RELEASE))
            buffer_done(&s, sent[i].buffer.type, sent[i].port, sent[i].buffer.index, sent[i].buffer.base_address, 0,
                        HFI_BUF_FW_FLAG_RELEASE_DONE, 0, 0);
    assert(released > released_before);

    /* buffers: an input aligned to 256 bytes, an output; done with a picture type */
    assert(!qcom_iris_session_queue_input(&s, 3, 0x50000000, 1000, 0, 999, 33, 0));
    assert(sent[count - 1].buffer.buffer_size == 1024 && sent[count - 1].buffer.type == HFI_BUFFER_BITSTREAM && sent[count - 1].buffer.timestamp == 33);
    assert(!qcom_iris_session_queue_output(&s, 5, 0x60000000, info.output_size));
    assert(sent[count - 1].port == HFI_PORT_RAW && (sent[count - 1].buffer.flags & HFI_BUF_HOST_FLAGS_CB_NON_SECURE));
    buffer_done(&s, HFI_BUFFER_BITSTREAM, HFI_PORT_BITSTREAM, 3, 0x50000000, 0, 0, 33, 0);
    buffer_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 5, 0x60000000, 3133440, 0, 33, HFI_GEN2_PICTURE_IDR);
    assert(input_count == 1 && inputs[0].index == 3 && output_count == 1 && outputs[0].index == 5 && outputs[0].keyframe && !outputs[0].error);

    /* drain: DRAIN on the bitstream port, the last output, then resume both sides */
    assert(!qcom_iris_decoder_drain(&s) && (s.sub_state & QcomIrisSubDrain));
    assert(sent[count - 1].type == HFI_CMD_DRAIN && sent[count - 1].port == HFI_PORT_BITSTREAM);
    deliver(&s, HFI_CMD_DRAIN, HFI_PORT_BITSTREAM, HFI_FW_FLAGS_SUCCESS, NULL, 0);
    buffer_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 6, 0x61000000, 0, HFI_BUF_FW_FLAG_LAST, 0, 0);
    assert(outputs[1].last && !outputs[1].error && (s.sub_state & QcomIrisSubDrainLast));
    const unsigned resume_before = count;
    assert(!qcom_iris_decoder_resume(&s) && !s.sub_state);
    assert(sent[resume_before].type == HFI_CMD_RESUME && sent[resume_before].payload0 == HFI_CMD_DRAIN &&
           sent[resume_before + 1].type == HFI_CMD_RESUME && sent[resume_before + 1].port == HFI_PORT_RAW);

    /* stop the output side, then close: every internal buffer released */
#ifdef QCOM_IRIS_ENABLE_ENCODER
    assert(qcom_iris_encoder_set_color_range(&s, true) == -22);   /* decoder rejects encoder color-range helper */
#endif
    assert(!qcom_iris_session_stop(&s, false) && s.state == QcomIrisInputStreaming);
    assert(!qcom_iris_session_close(&s) && s.state == QcomIrisDeinit && released == allocated);
    printf("session: decoder open, input, settings change, output, buffers, drain, stop, close: ok (%u commands)\n", count);
}

static void encoder(void)
{
    static struct qcom_iris_session s;
    uint32_t header_id = 0, packet_id = 0;
    count = 0;
    qcom_iris_session_init(&s, &ops, &header_id, &packet_id, 2, true, QcomIrisCodecHevc, 4);
    assert(!qcom_iris_session_open(&s));
    assert(sent[1].payload0 == HFI_CODEC_ENCODE_HEVC && count == 2);   /* no default header for an encoder */
    assert(qcom_iris_encoder_set_format(&s, 1920, 1080, 1984, 1088, 30) == -22);   /* the stride is not a multiple of 128 */
    assert(!qcom_iris_encoder_set_format(&s, 1920, 1080, 2048, 1088, 60));
    assert(!qcom_iris_session_set_cap(&s, QcomIrisCapBitrate, 8000000));
    assert(!qcom_iris_session_set_cap(&s, QcomIrisCapBitrateMode, QcomIrisBitrateModeCbr));
    assert(qcom_iris_session_set_cap(&s, QcomIrisCapBitrate, 300000000) == -22);   /* above the table's maximum */
#ifdef QCOM_IRIS_ENABLE_ENCODER
    /* Full-range ('420f') color signaling: video_signal_type_present=1 (bit 29), video_format=5 (28:26), full_range=1 (bit 25), matrix=3 (7:0). */
    assert(!qcom_iris_encoder_set_color_range(&s, true));
#endif
    const unsigned before = count;
    assert(!qcom_iris_encoder_start_input(&s) && s.state == QcomIrisInputStreaming);
    const int stride = find(before, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_PORT_RAW), raw = find(before, HFI_PROP_RAW_RESOLUTION, HFI_PORT_RAW);
    assert(stride > raw && sent[stride].payload0 == (2048u << 16 | 1088) && sent[raw].payload0 == (1920u << 16 | 1080));
#ifdef QCOM_IRIS_ENABLE_ENCODER
    const int color_full = find(before, HFI_PROP_SIGNAL_COLOR_INFO, HFI_PORT_RAW);
    assert(color_full >= 0 && sent[color_full].payload_info == HFI_PAYLOAD_32_PACKED && sent[color_full].payload0 == 0x36000003u);
    assert(qcom_iris_encoder_set_color_range(&s, false) == -22);   /* rejected while input port is streaming */
#endif
    const int bitrate = find(before, HFI_PROP_TOTAL_BITRATE, ~0u), rc = find(before, HFI_PROP_RATE_CONTROL, ~0u);
    const int peak = find(before, HFI_PROP_TOTAL_PEAK_BITRATE, ~0u);
    assert(sent[bitrate].payload0 == 8000000 && sent[rc].payload0 == HFI_RC_CBR_CFR && sent[peak].payload0 == 8000000);
    const int arp = find(before, HFI_CMD_BUFFER, ~0u);
    assert(arp > rc && sent[arp].buffer.type == HFI_BUFFER_ARP);
    const unsigned out_before = count;
    assert(!qcom_iris_encoder_start_output(&s) && s.state == QcomIrisStreaming);
    const int frame_rate = find(out_before, HFI_PROP_FRAME_RATE, HFI_PORT_BITSTREAM);
    assert(frame_rate >= 0 && sent[frame_rate].payload0 == 60u << 16);
    const int res = find(out_before, HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM);
    assert(sent[res].payload0 == (1920u << 16 | 1088));   /* aligned to 32 for HEVC */
    assert(find(out_before, HFI_CMD_START, HFI_PORT_BITSTREAM) > res);
    /* a dynamic capability while streaming goes out at once */
    const unsigned dyn = count;
    assert(!qcom_iris_session_set_cap(&s, QcomIrisCapBitrate, 6000000) && count == dyn + 1 && sent[dyn].payload0 == 6000000);
    assert(!qcom_iris_encoder_request_sync_frame(&s) && sent[count - 1].type == HFI_PROP_REQUEST_SYNC_FRAME);
#ifdef QCOM_IRIS_ENABLE_ENCODER
    /* Encoder STOP on HFI_PORT_RAW pauses INPUT, not OUTPUT; ARP release-done on HFI_PORT_NONE destroys ARP buffer. */
    assert(!qcom_iris_session_stop(&s, true) && (s.sub_state & QcomIrisSubInputPause) && !(s.sub_state & QcomIrisSubOutputPause));
    /* Limited-range ('420v') reconfiguration while input is stopped -> full_range=0, video_signal_type_present=1 (0x34000003). */
    assert(!qcom_iris_encoder_set_color_range(&s, false));
    const unsigned lim_before = count;
    assert(!qcom_iris_encoder_start_input(&s) && s.state == QcomIrisStreaming && !(s.sub_state & QcomIrisSubInputPause));
    const int color_lim = find(lim_before, HFI_PROP_SIGNAL_COLOR_INFO, HFI_PORT_RAW);
    assert(color_lim >= 0 && sent[color_lim].payload_info == HFI_PAYLOAD_32_PACKED && sent[color_lim].payload0 == 0x34000003u);
    const unsigned rel_before_arp = released;
    buffer_done(&s, HFI_BUFFER_ARP, HFI_PORT_NONE, 0, sent[arp].buffer.base_address, 0, HFI_BUF_FW_FLAG_RELEASE_DONE, 0, 0);
    assert(released == rel_before_arp + 1);
#endif
    assert(!qcom_iris_session_close(&s) && released == allocated);
#ifdef QCOM_IRIS_ENABLE_ENCODER
    {   /* the two-pipe VPU's limits, and a session of intra pictures with one fixed QP */
        static struct qcom_iris_session two;
        qcom_iris_session_init(&two, &ops, &header_id, &packet_id, 7, true, QcomIrisCodecHevc, 2);
        assert(!qcom_iris_session_open(&two) && !qcom_iris_encoder_set_format(&two, 512, 512, 512, 512, 30));
        assert(qcom_iris_session_set_cap(&two, QcomIrisCapLevelHevc, 8) == -22 && qcom_iris_session_set_cap(&two, QcomIrisCapBitrate, 100000001) == -22);
        assert(!qcom_iris_session_set_cap(&two, QcomIrisCapFrameRcEnable, 0) && !qcom_iris_session_set_cap(&two, QcomIrisCapGopSize, 0));
        assert(!qcom_iris_session_set_cap(&two, QcomIrisCapIFrameQpHevc, 26));
        const unsigned from = count;
        assert(!qcom_iris_encoder_start_input(&two) && !qcom_iris_encoder_start_output(&two));
        const int off = find(from, HFI_PROP_RATE_CONTROL, HFI_PORT_BITSTREAM), qp = find(from, HFI_PROP_QP_PACKED, HFI_PORT_RAW);
        const int gop = find(from, HFI_PROP_MAX_GOP_FRAMES, HFI_PORT_RAW);
        assert(off >= 0 && sent[off].payload0 == HFI_RC_OFF && qp > off && sent[qp].payload0 == (7u << 24 | 20u << 16 | 20u << 8 | 26));
        assert(gop >= 0 && sent[gop].payload0 == 0);
        /* what the vendor's driver sets beyond the pinned one: the pipes, the quality mode before the buffers, a buffer per picture kept */
        const int pipes = find(from, HFI_PROP_PIPE, ~0u), quality = find(from, HFI_PROP_QUALITY_MODE, HFI_PORT_BITSTREAM);
        assert(pipes >= 0 && sent[pipes].payload0 == 2 && sent[pipes].port == HFI_PORT_NONE);
        assert(quality >= 0 && sent[quality].payload0 == 1 && sent[quality].payload_info == HFI_PAYLOAD_U32_ENUM);
        unsigned kept = 0;
        uint64_t at[2] = {0, 0};
        for (unsigned i = from; i < count; ++i) {
            if (sent[i].type != HFI_CMD_BUFFER || sent[i].buffer.type != HFI_BUFFER_DPB) continue;
            assert(kept < 2 && (int)i > quality && sent[i].buffer.index == kept && sent[i].buffer.buffer_size == 0x62000);
            at[kept++] = sent[i].buffer.base_address;
        }
        assert(kept == 2 && at[0] != at[1]);
        /* an answer to the drain without the success flag, as this VPU's firmware may send it, does not end the session (failed asserts) */
        assert(!qcom_iris_encoder_drain(&two));
        deliver(&two, HFI_CMD_DRAIN, HFI_PORT_RAW, 0, NULL, 0);
        assert(two.state == QcomIrisStreaming && (two.sub_state & QcomIrisSubInputPause) && qcom_iris_encoder_drained == 0x80000000u);
        assert(!qcom_iris_session_close(&two) && released == allocated);
        qcom_iris_encoder_setup = QcomIrisEncodeSetupAll | QcomIrisEncodeOneStage | QcomIrisEncodeOnePipe;
        qcom_iris_session_init(&two, &ops, &header_id, &packet_id, 7, true, QcomIrisCodecHevc, 2);
        assert(!qcom_iris_session_open(&two) && !qcom_iris_encoder_set_format(&two, 512, 512, 512, 512, 30));
        const unsigned single = count;
        assert(!qcom_iris_encoder_start_input(&two) && !qcom_iris_encoder_start_output(&two));
        assert(sent[find(single, HFI_PROP_PIPE, ~0u)].payload0 == 1 && sent[find(single, HFI_PROP_STAGE, ~0u)].payload0 == 1);
        assert(!qcom_iris_session_close(&two) && released == allocated);
        qcom_iris_encoder_setup = 0;   /* as the pinned driver */
        qcom_iris_session_init(&two, &ops, &header_id, &packet_id, 7, true, QcomIrisCodecHevc, 2);
        assert(!qcom_iris_session_open(&two) && !qcom_iris_encoder_set_format(&two, 512, 512, 512, 512, 30));
        const unsigned pinned = count;
        assert(!qcom_iris_encoder_start_input(&two) && !qcom_iris_encoder_start_output(&two));
        assert(find(pinned, HFI_PROP_PIPE, ~0u) < 0 && find(pinned, HFI_PROP_QUALITY_MODE, ~0u) < 0);
        kept = 0;
        for (unsigned i = pinned; i < count; ++i)
            if (sent[i].type == HFI_CMD_BUFFER && sent[i].buffer.type == HFI_BUFFER_DPB) {++kept; assert(sent[i].buffer.buffer_size == 0x189000);}
        assert(kept == 1);
        assert(!qcom_iris_session_close(&two) && released == allocated);
        qcom_iris_encoder_setup = QcomIrisEncodeSetupAll;
    }
#endif
    printf("session: encoder open, format, capabilities, input and output start, dynamic bitrate, close: ok\n");
}

static void regressions(void)
{
    /* 1. VP9 codec_align is 32 (1280x720 -> 1280x736). */
    {
        static struct qcom_iris_session s;
        uint32_t header_id = 0, packet_id = 0;
        count = 0;
        qcom_iris_session_init(&s, &ops, &header_id, &packet_id, 3, false, QcomIrisCodecVp9, 4);
        assert(!qcom_iris_session_open(&s));
        assert(!qcom_iris_decoder_set_format(&s, 1280, 720));
        assert(s.src_width == 1280 && s.src_height == 736);
        assert(!qcom_iris_session_close(&s));
    }
    /* 2. HEVC HFI_PROP_TIER is preserved and AV1-only caps are not sent on HEVC sessions. */
    {
        static struct qcom_iris_session s;
        uint32_t header_id = 0, packet_id = 0;
        count = 0; changed = false;
        qcom_iris_session_init(&s, &ops, &header_id, &packet_id, 4, false, QcomIrisCodecHevc, 4);
        assert(!qcom_iris_session_open(&s));
        assert(!qcom_iris_decoder_set_format(&s, 1920, 1080));
        const unsigned before = count;
        assert(!qcom_iris_decoder_start_input(&s));
        unsigned tier_pkts = 0;
        for (unsigned i = before; i < count; ++i) {
            assert(sent[i].type != HFI_PROP_AV1_FILM_GRAIN_PRESENT &&
                   sent[i].type != HFI_PROP_AV1_SUPER_BLOCK_ENABLED &&
                   sent[i].type != HFI_PROP_AV1_DRAP_CONFIG &&
                   sent[i].type != HFI_PROP_AV1_OP_POINT &&
                   sent[i].type != HFI_PROP_UBWC_STRIDE_SCANLINE);
            if (sent[i].type == HFI_PROP_TIER) {
                assert(sent[i].payload0 == 1);   /* HEVC default tier, not clobbered to AV1's 0 */
                ++tier_pkts;
            }
        }
        assert(tier_pkts >= 1);
        begin(&s);
        const uint32_t resolution = 1920u << 16 | 1088, crop[2] = {0, 8}, depth = (10u << 16) | 10,
                       frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG, min = 12, tier = 1;
        add(HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &resolution, 4);
        add(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_64_PACKED, crop, 8);
        add(HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &depth, 4);
        add(HFI_PROP_CODED_FRAMES, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &frames, 4);
        add(HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &min, 4);
        add(HFI_PROP_TIER, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32_ENUM, &tier, 4);
        add(HFI_CMD_SETTINGS_CHANGE, HFI_PORT_BITSTREAM, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, NULL, 0);
        finish(&s);
        assert(changed && s.caps[QcomIrisCapTier].value == tier && s.caps[QcomIrisCapBitDepth].value == depth);
        assert(!qcom_iris_session_close(&s));
    }
    /* 3. AV1 decoder: codec enum, PARTIAL buffer (no NON_COMV), UBWC_STRIDE_SCANLINE, DRC DPB release, PSC_LAST. */
    {
        static struct qcom_iris_session s;
        uint32_t header_id = 0, packet_id = 0;
        count = 0; output_count = 0; allocated = 0; released = 0; changed = false;
        qcom_iris_session_init(&s, &ops, &header_id, &packet_id, 5, false, QcomIrisCodecAv1, 4);
        assert(!qcom_iris_session_open(&s));
        assert(sent[1].type == HFI_PROP_CODEC && sent[1].payload0 == HFI_CODEC_DECODE_AV1);
        assert(!qcom_iris_decoder_set_format(&s, 1920, 1080));
        assert(s.src_width == 1920 && s.src_height == 1088);
        const unsigned before = count;
        assert(!qcom_iris_decoder_start_input(&s));
        bool saw_partial = false, saw_non_comv = false;
        for (unsigned i = before; i < count; ++i) {
            if (sent[i].type == HFI_CMD_BUFFER && sent[i].buffer.type == HFI_BUFFER_PARTIAL_DATA) saw_partial = true;
            if (sent[i].type == HFI_CMD_BUFFER && sent[i].buffer.type == HFI_BUFFER_NON_COMV) saw_non_comv = true;
        }
        assert(saw_partial && !saw_non_comv);
        assert(find(before, HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_PORT_BITSTREAM) >= 0);
        assert(find(before, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_PORT_BITSTREAM) >= 0);
        begin(&s);
        const uint32_t resolution = 1920u << 16 | 1088, crop[2] = {0, 8}, depth = (10u << 16) | 10,
                       frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG, min = 10, fg = 1, sb = 1;
        add(HFI_PROP_BITSTREAM_RESOLUTION, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &resolution, 4);
        add(HFI_PROP_CROP_OFFSETS, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_64_PACKED, crop, 8);
        add(HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &depth, 4);
        add(HFI_PROP_CODED_FRAMES, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &frames, 4);
        add(HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &min, 4);
        add(HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &fg, 4);
        add(HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_PORT_BITSTREAM, 0, HFI_PAYLOAD_U32, &sb, 4);
        add(HFI_CMD_SETTINGS_CHANGE, HFI_PORT_BITSTREAM, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, NULL, 0);
        finish(&s);
        assert(changed && s.caps[QcomIrisCapFilmGrain].value == 1 && s.caps[QcomIrisCapSuperBlock].value == 1);
        const unsigned out_before = count;
        assert(!qcom_iris_decoder_start_output(&s, 1920, 1088));
        assert(find(out_before, HFI_PROP_UBWC_STRIDE_SCANLINE, HFI_PORT_RAW) >= 0);
        const int fg_idx = find(out_before, HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_PORT_RAW);
        const int sb_idx = find(out_before, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_PORT_RAW);
        assert(fg_idx >= 0 && sent[fg_idx].payload0 == 1);
        assert(sb_idx >= 0 && sent[sb_idx].payload0 == 1);
        /* Unsupported encoder codec rejected before issuing HFI_CMD_OPEN. */
        {
            static struct qcom_iris_session es;
            uint32_t eh = 0, ep = 0;
            const unsigned enc_before = count;
            qcom_iris_session_init(&es, &ops, &eh, &ep, 6, true, QcomIrisCodecAv1, 4);
            assert(qcom_iris_session_open(&es) < 0 && count == enc_before);
        }
        /* PSC_LAST with zero data_size while streaming must not set f.error. */
        buffer_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 0, 0x62000000, 0, HFI_BUF_FW_FLAG_PSC_LAST, 0, 0);
        assert(output_count == 1 && !outputs[0].error);
        /* HFI_GEN2_PICTURE_NOSHOW (hidden reference frame) must set f.noshow, not f.error or f.keyframe,
         * whether data_size is zero or non-zero; real corruption still sets f.error. */
        output_count = 0;
        buffer_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 1, 0x62001000, 4096, 0, 100, HFI_GEN2_PICTURE_NOSHOW | HFI_GEN2_PICTURE_I);
        assert(output_count == 1 && outputs[0].noshow && !outputs[0].error && !outputs[0].keyframe);
        buffer_done(&s, HFI_BUFFER_RAW, HFI_PORT_RAW, 2, 0x62002000, 0, 0, 100, HFI_GEN2_PICTURE_NOSHOW);
        assert(output_count == 2 && outputs[1].noshow && !outputs[1].error && !outputs[1].keyframe);
        begin(&s);
        const uint32_t ns_pic = HFI_GEN2_PICTURE_NOSHOW;
        add(HFI_INFO_DATA_CORRUPT, HFI_PORT_RAW, 0, HFI_PAYLOAD_NONE, NULL, 0);
        add(HFI_PROP_PICTURE_TYPE, HFI_PORT_RAW, 0, HFI_PAYLOAD_U32, &ns_pic, 4);
        struct qcom_iris_hfi_buffer cb = {.type = HFI_BUFFER_RAW, .index = 3, .base_address = 0x62003000, .data_size = 4096, .timestamp = 100};
        add(HFI_CMD_BUFFER, HFI_PORT_RAW, 0, HFI_PAYLOAD_STRUCTURE, &cb, sizeof cb);
        finish(&s);
        assert(output_count == 3 && outputs[2].noshow && outputs[2].error);
        /* DRC DPB release on start_output. */
        s.state = QcomIrisInputStreaming;
        s.sub_state = QcomIrisSubDrc | QcomIrisSubDrcLast | QcomIrisSubInputPause | QcomIrisSubOutputPause;
        const unsigned drc_before = count;
        assert(!qcom_iris_decoder_start_output(&s, 1920, 1088));
        bool released_dpb = false;
        for (unsigned i = drc_before; i < count; ++i)
            if (sent[i].type == HFI_CMD_BUFFER && sent[i].buffer.type == HFI_BUFFER_DPB &&
                (sent[i].buffer.flags & HFI_BUF_HOST_FLAG_RELEASE)) released_dpb = true;
        assert(released_dpb);
        assert(!qcom_iris_session_close(&s) && released == allocated);
    }
    printf("session: regressions (VP9 align, HEVC tier, AV1 partial/UBWC, PSC_LAST, DRC DPB): ok\n");
}

int main(void)
{
    decoder();
    encoder();
    regressions();
    return 0;
}
