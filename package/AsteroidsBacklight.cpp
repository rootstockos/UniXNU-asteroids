// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids (T37): the iOS brightness service for the 3a's AMOLED panel (asteroids-panel=3, started by PanelProbe.cpp). The service side
// is sheng's AppleARMBacklight.cpp (UniXNU-sheng 08cde20): CoreBrightness (backboardd) finds a service with backlight-control = true that
// conforms to AppleARMBacklight, reads min and max from IODisplayParameters brightness, and sets {brightness, FadePeriod (16.16 s)} through
// setProperties; a fade is stepped every 16 ms by a timer on the service's own work loop. iOS 27 instead reads a range in nits with a table
// for its slider and sets brightness-nits (signed 16.16), one value per step of its own fade (PanelNits.h). The hardware write differs:
// sheng drives two KTZ8866 backlight chips over I2C, the 3a sends DCS 0x51 to the panel (PanelProbe.cpp's asteroids_panel_level). The 3a has no backlight
// to turn off, so level 0 turns the panel off (display off, sleep in) and the next level above 0 turns it on before writing the level.
// The panel's sleep out already goes out when iOS asks its display for power (PanelSwitch.h; panel-early=0 or kern.panel_early=0: not).
// Kept from sheng, with its reasons: the class answers user space's conformance query for AppleARMBacklight (impersonate) instead of
// being called that, and NativeSandboxGrantProcess lets backboardd set its properties (UniXNU patches zzw/zzwb sandbox grants). Without
// the conformance, CoreBrightness's libEDR server never starts and QuartzCore's synchronous send to it blocks the display server (sheng int-236).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "PanelNits.h"
#include "PanelSwitch.h"

extern "C" {extern volatile int32_t native_panel_stats[16];}
extern "C" int asteroids_panel_level(uint32_t level);
extern "C" int asteroids_panel_power(bool on);
extern "C" int asteroids_panel_step(uint8_t command);
extern "C" {volatile uint32_t native_panel_early = 1;}   // BenchProbe.c: kern.panel_early

namespace {
constexpr uint32_t kMaxLevel = kPanelMaxLevel, kStepMs = 16, kRetries = 5, kRetryMs = 50;
// The newest brightness asked for: goal << 16 | fade milliseconds, with bit 63 set while the work loop has not taken it.
volatile uint64_t gRequest;
// iOS's newest power request for the display that the work loop has not taken (PanelSwitch::Request), and how many came, and how many for on.
volatile uint32_t gPower, gPowerRequests, gPowerOn;

struct PanelCommands {
    static int power(bool on) {return asteroids_panel_power(on);}
    static int wake() {return asteroids_panel_step(0x11);}
    static int show() {return asteroids_panel_step(0x29);}
    static int sleep() {return asteroids_panel_step(0x10);}
    static int write(uint32_t level) {return asteroids_panel_level(level);}
    static void pause(uint32_t milliseconds) {IOSleep(milliseconds);}
    static uint64_t clock() {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / NSEC_PER_MSEC;}
};
}  // namespace

class AsteroidsBacklight : public IOService {
    OSDeclareDefaultStructors(AsteroidsBacklight)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *fade = nullptr, *request = nullptr, *power = nullptr;
    uint32_t from = 0, to = 0, failures = 0;
    uint64_t start = 0, period = 0;
    PanelSwitch panel;
    static inline AsteroidsBacklight *gService = nullptr;

    static uint64_t now() {return mach_absolute_time();}

    // On the work loop: level 0 turns the panel off; any other level turns it on first when it is off. False: a command did not go out.
    bool setLevel(uint32_t value) {
        const uint32_t used = panel.count.used;
        const bool done = panel.set(value, PanelCommands());
        if (panel.count.used != used) IOLog("AsteroidsBacklight: panel on, sleep out %u ms before, waited %u ms\n", panel.lead, panel.waited);
        return done;
    }
    // On the work loop: a power request of iOS, or the time PanelSwitch asked for is over.
    static void powerFired(OSObject *owner, IOTimerEventSource *sender) {
        AsteroidsBacklight *self = static_cast<AsteroidsBacklight *>(owner);
        if (!self) return;
        uint32_t taken = __atomic_exchange_n(&gPower, 0u, __ATOMIC_SEQ_CST);
        if (taken == PanelSwitch::PowerOn && !native_panel_early) taken = PanelSwitch::None;
        const bool early = self->panel.early;
        const uint32_t again = self->panel.powered((PanelSwitch::Request)taken, PanelCommands());
        if (again) sender->setTimeoutMS(again);
        else if (early) IOLog("AsteroidsBacklight: sleep out not used, panel back to sleep (%s)\n", self->panel.state == PanelSwitch::Off ? "ok" : "failed");
        if (__atomic_load_n(&gPower, __ATOMIC_SEQ_CST)) sender->setTimeoutUS(1);     // came meanwhile: its own timer may just have been replaced
    }
    static void fadeStep(OSObject *owner, IOTimerEventSource *sender) {
        AsteroidsBacklight *self = static_cast<AsteroidsBacklight *>(owner);   // see impersonate()
        if (!self) return;
        const uint64_t elapsed = now() - self->start;
        uint32_t next = self->to;
        if (elapsed < self->period)
            next = (uint32_t)((int64_t)self->from + ((int64_t)self->to - (int64_t)self->from) * (int64_t)elapsed / (int64_t)self->period);
        // A fade up from 0 starts at the panel's minimum (1 becomes 10) instead of leaving it off for its first step.
        if (!next && self->to) next = 1;
        // A command that failed is sent again, a few times: iOS asks for a level once and would leave the panel dark.
        if (!self->panel.has(next)) {
            if (self->setLevel(next)) self->failures = 0;
            else if (++self->failures <= kRetries) {sender->setTimeoutMS(kRetryMs); return;}
            else IOLog("AsteroidsBacklight: the panel did not take level %u\n", next);
        }
        if (next != self->to) sender->setTimeoutMS(kStepMs);
    }
    void beginFade(uint32_t goal, uint32_t milliseconds) {
        fade->cancelTimeout();
        from = panel.level;
        to = goal;
        failures = 0;
        start = now();
        nanoseconds_to_absolutetime((uint64_t)milliseconds * NSEC_PER_MSEC, &period);
        fadeStep(this, fade);
    }
    // A brightness request on the work loop (setProperties arms this timer at once): the newest one asked for, if not yet taken.
    static void requestFired(OSObject *owner, IOTimerEventSource *) {
        AsteroidsBacklight *self = static_cast<AsteroidsBacklight *>(owner);
        if (!self) return;
        const uint64_t taken = __atomic_exchange_n(&gRequest, 0ull, __ATOMIC_ACQUIRE);
        if (taken >> 63) self->beginFade((uint32_t)(taken >> 16) & 0xffff, (uint32_t)taken & 0xffff);
    }
    static void setNumber(OSDictionary *dictionary, const char *key, uint32_t value) {
        if (OSNumber *number = OSNumber::withNumber(value, 32)) {dictionary->setObject(key, number); number->release();}
    }
    static void setRange(OSDictionary *parameters, const char *key, uint32_t min, uint32_t max, uint32_t value) {
        OSDictionary *range = OSDictionary::withCapacity(3);
        if (!range) return;
        setNumber(range, "min", min); setNumber(range, "max", max); setNumber(range, "value", value);
        parameters->setObject(key, range);
        range->release();
    }
    void publish(uint32_t value) {
        OSDictionary *parameters = OSDictionary::withCapacity(2);
        if (!parameters) return;
        setRange(parameters, "brightness", 0, kMaxLevel, value);
        setRange(parameters, "BrightnessMilliNits", kPanelMinNits * 1000, kPanelMaxNits * 1000, panel_millinits_for_level(value));
        setProperty("IODisplayParameters", parameters);
        parameters->release();
    }
    // What iOS 27's CoreBrightness reads once, as sheng's service publishes it: without the table it has no display to control, and with
    // no LmaxProduct every slider position means the maximum. All three are 4 bytes of 16.16.
    void publishNits() {
        if (OSData *table = OSData::withBytes(kPanelSlider, sizeof kPanelSlider)) {setProperty("backlight-marketing-table", table); table->release();}
        for (const PanelProduct &product : kPanelProduct)
            if (OSData *nits = OSData::withBytes(&product.nits, sizeof product.nits)) {setProperty(product.name, nits); nits->release();}
        OSDictionary *calibration = OSDictionary::withCapacity(6);
        if (!calibration) return;
        const struct {const char *product, *panel; uint32_t nits;} fields[] = {
            {"lMinProduct", "lMinPanel", kPanelMinNits}, {"lMidProduct", "lMidPanel", kPanelMidNits}, {"lMaxProduct", "lMaxPanel", kPanelMaxNits}};
        for (const auto &field : fields) {
            setNumber(calibration, field.product, field.nits << 16);
            setNumber(calibration, field.panel, field.nits << 16);
        }
        setProperty("backlight-calibration-parameters", calibration);
        calibration->release();
    }
    // As sheng's: the vtable is copied and getMetaClass (slot 7) answers AppleARMBacklight's metaclass, so IOObjectConformsTo and the
    // sandbox's class check see AppleARMBacklight, while OSDynamicCast to IOService still works; the actions therefore cast statically.
    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;
    static const OSMetaClass *appleMetaClass(const OSMetaClassBase *) {return gAppleClass;}
    bool impersonate() {
        enum {kSlots = 320, kGetMetaClass = 7};
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
#if __has_feature(ptrauth_calls)
        // arm64e (iOS 27, sheng's change): the vtable pointer and its entries are signed, so a copied vtable would not authenticate
        // (reading the signed pointer raw faulted in memcpy). getMetaClass itself answers the AppleARMBacklight metaclass once this flag
        // is set (its definition below the class).
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
#endif
        uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (!copy) return false;
        memcpy(copy, *reinterpret_cast<uintptr_t **>(this), kSlots * sizeof(uintptr_t));
        copy[kGetMetaClass] = reinterpret_cast<uintptr_t>(&appleMetaClass);
        __asm__ volatile("dmb ish" ::: "memory");
        *reinterpret_cast<uintptr_t **>(this) = copy;
        return true;
    }
public:
    bool startBacklight() {
        loop = IOWorkLoop::workLoop();
        fade = IOTimerEventSource::timerEventSource(this, &AsteroidsBacklight::fadeStep);
        request = IOTimerEventSource::timerEventSource(this, &AsteroidsBacklight::requestFired);
        power = IOTimerEventSource::timerEventSource(this, &AsteroidsBacklight::powerFired);
        if (!loop || !fade || !request || !power) return false;
        if (loop->addEventSource(fade) || loop->addEventSource(request) || loop->addEventSource(power)) return false;
        // The level the boot loader left is not read back: the service starts at the middle, and CoreBrightness sets its own at once.
        panel.level = to = kMaxLevel / 2;
        // sheng's switch: asteroids-backlight-control=0 publishes without backlight-control and the conformance.
        uint32_t control = 1;
        PE_parse_boot_argn("asteroids-backlight-control", &control, sizeof control);
        if (control == 1 && impersonate()) {setProperty("NativeSandboxGrantProcess", "backboardd"); setProperty("backlight-control", true);}
        publishNits();
        publish(panel.level);
        registerService();
        uint32_t early = 1;
        PE_parse_boot_argn("panel-early", &early, sizeof early);
        native_panel_early = early != 0;
        __atomic_store_n(&gService, this, __ATOMIC_RELEASE);
        native_panel_stats[0] = control == 1 && gAppleClass ? 4 : 3;
        return true;
    }
    // From the display driver, on the compositor's thread: only noted here, as setProperties does. Each power request first comes without its
    // direction (on false); one for on is followed by a second call (on true) within about 1 ms. Without that in 20 ms it was for off.
    static void displayPowered(bool on) {
        __atomic_fetch_add(on ? &gPowerOn : &gPowerRequests, 1u, __ATOMIC_RELAXED);
        AsteroidsBacklight *self = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
        if (!self) return;
        __atomic_store_n(&gPower, (uint32_t)(on ? PanelSwitch::PowerOn : PanelSwitch::PowerOff), __ATOMIC_SEQ_CST);
        if (on) self->power->setTimeoutUS(1);
        else self->power->setTimeoutMS(20);
    }
    static int counts(char *text, size_t size) {
        const AsteroidsBacklight *self = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
        const PanelSwitch none, &panel = self ? self->panel : none;
        return snprintf(text, size, "service %d, power requests %u, for on %u; sleep out sent %u: used %u, taken back %u, forgotten %u, failed %u; last used %u ms before display on, waited %u ms",
                        self != nullptr, gPowerRequests, gPowerOn, panel.count.sent, panel.count.used, panel.count.back, panel.count.forgotten,
                        panel.count.failed, panel.lead, panel.waited);
    }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary) return kIOReturnBadArgument;
        uint32_t goal;
        uint64_t milliseconds = 0;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dictionary->getObject("brightness-nits"))) {   // iOS 27
            goal = panel_level_for_nits((int32_t)nits->unsigned32BitValue());
        } else if (OSNumber *brightness = OSDynamicCast(OSNumber, dictionary->getObject("brightness"))) {
            OSNumber *fadePeriod = OSDynamicCast(OSNumber, dictionary->getObject("FadePeriod"));
            const int32_t requested = (int32_t)brightness->unsigned32BitValue();
            goal = requested < 0 ? 0 : (uint32_t)requested > kMaxLevel ? kMaxLevel : (uint32_t)requested;
            milliseconds = fadePeriod ? ((uint64_t)fadePeriod->unsigned32BitValue() * 1000) >> 16 : 0;
            if (milliseconds > 5000) milliseconds = 5000;
        } else {
            return kIOReturnSuccess;
        }
        native_panel_stats[13] = native_panel_stats[13] + 1;
        // Handed to the work loop without waiting for it (sheng int-277: a runAction here blocked backboardd's brightness thread).
        __atomic_store_n(&gRequest, 1ull << 63 | (uint64_t)goal << 16 | milliseconds, __ATOMIC_RELEASE);
        request->setTimeoutUS(1);
        publish(goal);
        return kIOReturnSuccess;
    }
};
#if __has_feature(ptrauth_calls)
// OSDefineMetaClassAndStructors(AsteroidsBacklight, IOService) with getMetaClass answering the AppleARMBacklight metaclass after
// impersonate() (sheng's AppleARMBacklight.cpp).
AsteroidsBacklight::MetaClass AsteroidsBacklight::gMetaClass;
const OSMetaClass * const AsteroidsBacklight::metaClass = &AsteroidsBacklight::gMetaClass;
const OSMetaClass * const AsteroidsBacklight::superClass = &IOService::gMetaClass;
AsteroidsBacklight::AsteroidsBacklight(const OSMetaClass *meta) : IOService(meta) {}
AsteroidsBacklight::~AsteroidsBacklight() {}
const OSMetaClass *AsteroidsBacklight::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(AsteroidsBacklight, IOService, )
OSDefineDefaultStructors(AsteroidsBacklight, IOService)
#else
OSDefineMetaClassAndStructors(AsteroidsBacklight, IOService)
#endif

// Called by NativeLegacyDisplay.cpp (GopFramebuffer): 0 when iOS asks for a power state of the display, 1 when that was for on.
extern "C" void native_display_powered(uint32_t on) {AsteroidsBacklight::displayPowered(on != 0);}
extern "C" int asteroids_panel_early_counts(char *text, size_t size) {return AsteroidsBacklight::counts(text, size);}

// Called by PanelProbe.cpp once this file's classes are registered.
extern "C" bool asteroids_backlight_start(void) {
    AsteroidsBacklight *backlight = OSTypeAlloc(AsteroidsBacklight);
    if (!backlight || !backlight->init() || !backlight->attach(IOService::getPlatform()) || !backlight->startBacklight()) {
        if (backlight) backlight->release();
        return false;
    }
    backlight->release();
    return true;
}
