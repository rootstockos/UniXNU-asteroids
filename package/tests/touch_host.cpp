// The panel's frames through the board's code and the HID driver's, up to the finger-down and finger-up events iOS gets (touch.sh).
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>

// ---- the board ----
extern "C" {
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
void native_touch_published(void);
}
namespace {
constexpr int kPanelW = 1080, kPanelH = 2392, kStateW = 30480, kStateH = 20320;
constexpr unsigned kSlots = 12, kFingers = 10;
struct Session {unsigned orient; uint32_t published;} gSession;
#include "board.inc"
}

// ---- the HID driver ----
#include "fingers.inc"
#define kIODirectionNone 0
#define kIOReturnNoMemory 1
#define OSSafeReleaseNULL(x) do {delete (x); (x) = nullptr;} while (0)
typedef int IOReturn;
struct IOBufferMemoryDescriptor {
    std::vector<uint8_t> bytes;
    static IOBufferMemoryDescriptor *withBytes(const void *p, size_t n, int) {
        auto *b = new IOBufferMemoryDescriptor;
        b->bytes.assign(static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n);
        return b;
    }
};
namespace edge {volatile uint32_t native_touch_hid_multi[4];}
static void native_hid_input_observed(int, int) {}
static void event_driver(const uint8_t *report);
struct NativeHidInput {
    bool hasEventDriverCached() {return true;}
    IOReturn submitReport(IOBufferMemoryDescriptor *b) {event_driver(b->bytes.data()); return 0;}
#include "hid.inc"
};
static NativeHidInput *gHid;
void native_touch_published(void) {gHid->touchSend();}

// ---- IOHIDEventDriver, as far as it matters here ----
// Modelled after the behaviour of Apple's IOHIDFamily (rules only): a finger collection is looked at when one of its values differs from the
// report before or its tip is down; what it says goes to the state kept for its contact id, whichever collection it stands in; a finger that
// is up and was up is no event. Nothing marks a collection as unused, and the contact count is not looked at.
struct Finger {int x, y;};
static std::map<int, Finger> gTouching;      // contact id as iOS sees it
static uint8_t gBefore[TOUCH_FINGERS][6];
static bool gFirst;
static unsigned gDowns, gUps;
static int gFailed;
static std::map<int, Finger> gWant;          // what the panel says after this frame
static std::map<int, Finger> gHad;
static void event_driver(const uint8_t *report) {
    for (unsigned slot = 0; slot < TOUCH_FINGERS; ++slot) {
        const uint8_t *f = report + 1 + 6 * slot;
        const bool tip = f[0] & 1, changed = gFirst || memcmp(f, gBefore[slot], 6);
        memcpy(gBefore[slot], f, 6);
        if (!tip && !changed) continue;
        const int id = f[1], x = f[2] | f[3] << 8, y = f[4] | f[5] << 8;
        const bool was = gTouching.count(id);
        if (!tip && !was) continue;
        if (tip) {
            gDowns += !was;
            gTouching[id] = {x, y};
        } else {
            ++gUps;
            const int panel = id - kFirstContact;
            if (gWant.count(panel)) {
                if (gFailed++ < 1) printf("finger %d lifted at %d,%d while it was down\n", panel, x, y);
            } else if (x != gTouching[id].x || y != gTouching[id].y) {
                if (gFailed++ < 1) printf("finger %d lifted at %d,%d, last seen at %d,%d\n", panel, x, y, gTouching[id].x, gTouching[id].y);
            }
            gTouching.erase(id);
        }
    }
    gFirst = false;
}

// ---- the panel ----
struct Touch {int id, x, y, event;};     // event: 0 down, 1 up, 2 contact
static unsigned gLast, gSenseless;
enum Harm {kNone, kChecksum, kType, kNoCount, kBigCount, kNumber, kHarms};
static void frame(const std::vector<Touch> &touches, Harm harm = kNone) {
    if (touches.empty()) harm = kNoCount;      // the panel never sends it
    uint8_t b[84] = {0, static_cast<uint8_t>(0x20 | touches.size())};
    gHad = gWant;
    if (!harm || gSenseless + 1 == kSenseless) gWant.clear();
    uint8_t *r = b + 4;
    for (const Touch &t : touches) {
        const int x = t.x * 16 + t.id, y = t.y * 16 + 15 - t.id;       // sixteenths too
        r[0] = t.event << 6 | x >> 12; r[1] = x >> 4; r[2] = t.id << 4 | y >> 12; r[3] = y >> 4; r[4] = (x & 15) << 4 | (y & 15);
        r[5] = 0x0b; r[6] = 0x16; r += 8;
        if (!harm && t.event != 1) gWant[t.id] = {t.x, t.y};
    }
    if (harm == kType) b[1] = 0x90 | (b[1] & 15);
    if (harm == kNoCount) b[1] = 0x20;
    if (harm == kBigCount) b[1] = 0x2b;
    if (harm == kNumber) b[6] |= 0xf0;
    unsigned downs = 0, ups = 0;
    for (auto &w : gWant) downs += !gHad.count(w.first);
    for (auto &h : gHad) ups += !gWant.count(h.first);
    gDowns = gUps = 0;
    Contact c[kSlots];
    unsigned type = 0;
    const int n = accept(decode(b, type, c), harm != kChecksum, gSenseless);
    if (n > 0 || (!n && gLast)) {publish(gSession, c, n); gLast = n;}       // as reportLoop does
    if ((gDowns != downs || gUps != ups || gTouching.size() != gWant.size()) && gFailed++ < 1)
        printf("%u fingers down and %u up instead of %u and %u\n", gDowns, gUps, downs, ups);
    for (auto &w : gWant) {
        const auto seen = gTouching.find(w.first + kFirstContact);
        if (seen == gTouching.end()) {if (gFailed++ < 1) printf("finger %d is missing\n", w.first); continue;}
        // A pixel is 30 steps wide and 14 high, a sixteenth 2 and 1; TouchState has 28 and 8.5 to a pixel.
        const int dx = seen->second.x - (w.second.x * 16 + w.first) * 32767 / (kPanelW * 16), dy = seen->second.y - (w.second.y * 16 + 15 - w.first) * 32767 / (kPanelH * 16);
        if ((dx < -3 || dx > 3 || dy < -3 || dy > 3) && gFailed++ < 1) printf("finger %d is off by %d,%d\n", w.first, dx, dy);
    }
}
static void fresh() {
    delete gHid; gHid = new NativeHidInput;
    gTouching.clear(); gWant.clear(); gHad.clear(); gFirst = true; gLast = gSenseless = 0; gSession = {};
    memset(gBefore, 0, sizeof gBefore);
}
static unsigned rnd(unsigned n) {
    static uint32_t seed = 1;
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}
int main() {
    // Two fingers, the second leaves, the first stays and moves on, then it leaves.
    fresh();
    for (int i = 0; i < 5; ++i) frame({{0, 500, 1000 - 20 * i, 2}, {1, 500, 1400 + 20 * i, 2}});
    frame({{0, 500, 900, 2}, {1, 500, 1490, 1}});
    for (int i = 0; i < 5; ++i) frame({{0, 500, 900 - i, 2}});
    frame({{0, 500, 896, 1}});
    // The next touch after two that left together.
    frame({{0, 100, 100, 0}, {1, 200, 200, 0}});
    frame({{0, 100, 100, 1}, {1, 200, 200, 1}});
    for (int i = 0; i < 4; ++i) frame({{0, 300, 300 + i, i ? 2 : 0}});
    frame({{0, 300, 303, 1}});
    // The first leaves and the second stays; another order in the list; a finger missing from one frame.
    frame({{0, 100, 100, 0}, {1, 200, 200, 0}});
    frame({{1, 200, 210, 2}, {0, 100, 110, 2}});
    frame({{0, 100, 120, 2}});
    frame({{0, 100, 130, 2}, {1, 200, 230, 0}});
    frame({{0, 100, 130, 1}, {1, 200, 240, 2}});
    for (int i = 0; i < 4; ++i) frame({{1, 200, 250 + i, 2}});
    // A senseless frame changes nothing, ten in a row lift the finger.
    for (int harm = kChecksum; harm < kHarms; ++harm) {
        frame({{1, 200, 253, 2}}, static_cast<Harm>(harm));
        if (gWant.size() != 1) {puts("lost"); return 1;}
        frame({{1, 200, 254, 2}});
    }
    for (int i = 0; i < 10; ++i) frame({{1, 200, 253, 2}}, kType);
    if (!gWant.empty() || !gTouching.empty()) {puts("ten senseless frames left a finger down"); return 1;}
    // Anything ten fingers can do.
    for (unsigned run = 0; run < 300; ++run) {
        fresh();
        std::map<int, Finger> down;
        for (unsigned i = 0; i < 200; ++i) {
            std::vector<Touch> list;
            for (int id = 0; id < 10; ++id) {
                const bool was = down.count(id), stays = was ? rnd(8) != 0 : rnd(12) == 0;
                if (!was && !stays) continue;
                if (stays && (!was || rnd(3))) down[id] = {static_cast<int>(rnd(kPanelW)), static_cast<int>(rnd(kPanelH))};
                const Finger f = down[id];
                if (!stays) down.erase(id);
                if (!stays && rnd(2)) continue;                          // a finger can leave without a word, too
                list.insert(rnd(2) ? list.begin() : list.end(), Touch{id, f.x, f.y, !was ? 0 : stays ? 2 : 1});
            }
            if (!rnd(9)) frame(list.empty() ? std::vector<Touch>{{3, 1, 1, 2}} : list, static_cast<Harm>(1 + rnd(kHarms - 1)));
            if (!list.empty()) frame(list);
        }
    }
    if (gFailed) printf("touch: %d wrong\n", gFailed);
    return gFailed != 0;
}
