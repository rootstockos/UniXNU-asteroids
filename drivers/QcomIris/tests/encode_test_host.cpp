/* SPDX-License-Identifier: GPL-2.0-only */
/* The board's encode test (package/VideoEncodeTest.cpp) through the real IrisMedia, IrisSession and IrisBuffers against the simulated
 * firmware of vthost_host.cpp, which this file takes in: the order of the calls, the settings the firmware sees and the file handed
 * over. The simulated firmware's first answer is a picture with the parameter sets, then P pictures unless a sync frame was asked for,
 * so the test's third run (sync frames) happens too. */
#define main vthost_main
#include "vthost_host.cpp"
#undef main

static std::vector<uint8_t> gExport;
static bool gExported;
extern "C" int boot_log_export_put(uint32_t generation, uint32_t total, uint32_t offset, const void *data, uint32_t size) {
    CHECK(generation == 0x80004845u && total && size && offset == gExport.size() && offset + size <= total);
    const uint8_t *p = static_cast<const uint8_t *>(data);
    gExport.insert(gExport.end(), p, p + size);
    gExported = gExport.size() == total;
    return 0;
}
static inline void *IOMallocData(size_t n) { return malloc(n); }
static inline void IOFreeData(void *p, size_t) { free(p); }
#define IOMallocType(T) static_cast<T *>(calloc(1, sizeof(T)))
#include "../../../package/VideoEncodeTest.cpp"
extern "C" void asteroids_video_fault(const char *when, bool) { printf("%s\n", when); }

int main(void) {
    char text[128];
    const bool ok = videoEncodeTest(text, sizeof text);
    printf("%s\n", text);
    CHECK(ok && gExported && gFwSessions.empty());
    VideoEncodeHeader h;
    CHECK(gExport.size() > sizeof h);
    memcpy(&h, gExport.data(), sizeof h);
    CHECK(!memcmp(h.magic, "IRE1", 4) && h.version == 1 && h.runs == 4 && h.units == 1 + 3 * VideoEncodeTiles && h.qp == 26);
    CHECK(gExport.size() == sizeof h + h.runs * sizeof(VideoEncodeRun) + h.units * sizeof(VideoEncodeUnit) + h.bytes);
    std::vector<VideoEncodeRun> runs(h.runs);
    std::vector<VideoEncodeUnit> units(h.units);
    memcpy(runs.data(), gExport.data() + sizeof h, h.runs * sizeof(VideoEncodeRun));
    memcpy(units.data(), gExport.data() + sizeof h + h.runs * sizeof(VideoEncodeRun), h.units * sizeof(VideoEncodeUnit));
    CHECK(runs[0].setup == 7 && runs[1].setup == 7 && runs[2].setup == 7 && runs[3].setup == 15 && runs[3].got == 48);
    CHECK(runs[0].got == 1 && runs[0].idr == 1 && runs[0].sets == 1);
    CHECK(runs[1].got == 48 && runs[1].idr == 1 && runs[1].sets == 1 && runs[1].firstUnit == 1);
    CHECK(runs[2].got == 48 && runs[2].idr == 48 && runs[2].sets == 1 && runs[2].forced == 1);
    for (unsigned i = 0; i < h.units; ++i) CHECK(units[i].tile == i - runs[units[i].run].firstUnit && units[i].offset + units[i].size <= h.bytes);
    printf("encode test: 1, 48 and 48 tiles, settings, drain, file: ok\n");
    return 0;
}
