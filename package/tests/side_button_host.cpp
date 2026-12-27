// SPDX-License-Identifier: BSD-2-Clause-Patent
// See side_button.sh.
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
static int alive;                    // objects that nobody released
struct OSObject {
    int count = 1;
    OSObject() {++alive;}
    virtual ~OSObject() {--alive;}
    void retain() {++count;}
    void release() {if (!--count) delete this;}
};
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSSafeReleaseNULL(object) do {if (object) (object)->release(); (object) = nullptr;} while (0)
struct OSNumber : OSObject {
    unsigned long long value;
    static OSNumber *withNumber(unsigned long long v, unsigned) {OSNumber *n = new OSNumber; n->value = v; return n;}
};
struct OSDictionary : OSObject {
    std::map<std::string, OSObject *> all;
    ~OSDictionary() override {for (auto &p : all) p.second->release();}
    static OSDictionary *withCapacity(unsigned) {return new OSDictionary;}
    static OSDictionary *withDictionary(OSDictionary *from, unsigned) {
        OSDictionary *d = new OSDictionary; for (auto &p : from->all) d->setObject(p.first.c_str(), p.second); return d;
    }
    unsigned getCount() {return (unsigned)all.size();}
    OSObject *getObject(const char *key) {auto p = all.find(key); return p == all.end() ? nullptr : p->second;}
    bool setObject(const char *key, OSObject *o) {o->retain(); if (OSObject *was = getObject(key)) was->release(); all[key] = o; return true;}
};
enum {kIOServiceRegisteredState = 2};
struct IORegistryEntry : OSObject {
    OSDictionary properties; int sets = 0;
    OSObject *copyProperty(const char *key) {OSObject *o = properties.getObject(key); if (o) o->retain(); return o;}
    bool setProperty(const char *key, OSObject *o) {++sets; return properties.setObject(key, o);}
};
struct IOService : IORegistryEntry {unsigned state = 0; unsigned getState() {return state;}};
#define IOLog(...) ((void)snprintf(nullptr, 0, __VA_ARGS__))
#include "side_button.inc"

static const char *const kProperties = "HIDEventServiceProperties", *const kDelay = "LockKeyDelay";
static int failed;
static void check(bool ok, const char *what) {if (!ok) {printf("side button: %s\n", what); ++failed;}}
static void put(OSDictionary *d, const char *key, unsigned v) {OSNumber *n = OSNumber::withNumber(v, 32); d->setObject(key, n); n->release();}
static long long get(IOService &s, const char *key) {
    OSDictionary *d = OSDynamicCast(OSDictionary, s.properties.getObject(kProperties));
    OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject(key)) : nullptr;
    return n ? (long long)n->value : -1;
}
static void give(IOService &s, const char *key, unsigned v) {OSDictionary *d = new OSDictionary; put(d, key, v); s.properties.setObject(kProperties, d); d->release();}

int main() {
    {
        IOService empty, others, set, off, late;
        check(get(empty, kDelay) == -1, "the model is wrong");
        publishLockKeyDelay(&empty); check(!empty.sets, "published before the service was registered");
        empty.state = others.state = set.state = off.state = late.state = kIOServiceRegisteredState;
        publishLockKeyDelay(&empty); check(get(empty, kDelay) == 0, "no delay of 0 on a service without properties");
        publishLockKeyDelay(&empty); check(empty.sets == 1, "published again for the same service");
        give(others, "HIDKeyRepeat", 83); OSDictionary *before = OSDynamicCast(OSDictionary, others.properties.getObject(kProperties)); before->retain();
        publishLockKeyDelay(&others); check(get(others, kDelay) == 0 && get(others, "HIDKeyRepeat") == 83, "the driver's other values are gone");
        check(!before->getObject(kDelay), "the dictionary in use was changed"); before->release();
        give(set, kDelay, 40); publishLockKeyDelay(&set); check(get(set, kDelay) == 40 && !set.sets, "a value set by iOS was replaced");
        lockKeyDelay = 150; publishLockKeyDelay(&off); check(!off.sets, "published although switched off");
        lockKeyDelay = 60; publishLockKeyDelay(&late); check(get(late, kDelay) == 60, "the boot argument's delay is not used");
        IORegistryEntry entry; publishLockKeyDelay(&entry); check(!entry.sets, "published on something that is no service");
    }
    check(!alive, "an object was not released");
    return failed != 0;
}
