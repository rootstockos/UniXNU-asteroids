// Host test of lab_driver.inc (run.sh): the kernel's code with stand-ins for its services; RSA from this Mac's Security framework.
#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int kern_return_t;
typedef uint64_t user_addr_t;
#undef USER_ADDR_NULL
#define USER_ADDR_NULL 0
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#undef __unused
#define __unused __attribute__((unused))
#define MH_BUNDLE 8
#define CS_HASHTYPE_SHA256 2
#define SHA256_DIGEST_LENGTH 32
#define SHA256_CTX CC_SHA256_CTX
#define SHA256_Init CC_SHA256_Init
#define SHA256_Update(c, d, n) CC_SHA256_Update(c, d, (CC_LONG)(n))
#define SHA256_Final(d, c) CC_SHA256_Final(d, c)
#define CC_DIGEST_OID_SHA256 NULL
enum { Z_WAITOK = 1, Z_ZERO = 2, Z_NOFAIL = 4 };
static int live;   // allocations not freed
#define kalloc_type(type, flags) ((type *)(++live, calloc(1, sizeof(type) + ((flags) & 0))))
#define kfree_type(type, p) (--live, free(p))
#define kalloc_data(size, flags) (++live, calloc(1, (size) + ((flags) & 0)))
#define kfree_data(p, size) (--live, (void)(size), free(p))
static unsigned boot;   // another boot has other random numbers
static void read_random(void *p, unsigned n) { for (unsigned i = 0; i < n; ++i) ((uint8_t *)p)[i] = (uint8_t)(i * 7 + boot * 31 + 1); }
static int boot_arg = -1;
static bool PE_parse_boot_argn(const char *name, void *value, int size) {
    if (boot_arg < 0 || strcmp(name, "lab-driver")) return false;
    memcpy(value, &boot_arg, size); return true;
}
static int depth;
typedef struct { int unused; } lock_t;
#define LCK_GRP_DECLARE(name, text) __attribute__((unused)) lock_t name
#define LCK_MTX_DECLARE(name, group) lock_t name
#define lck_mtx_lock(l) ((void)(l), assert(depth == 0), ++depth)
#define lck_mtx_unlock(l) ((void)(l), assert(depth == 1), --depth)
#define lck_rw_lock_exclusive(l) (void)(l)
#define lck_rw_unlock_exclusive(l) (void)(l)
static int trust_cache_rt_lock, *trust_cache_rt;
typedef struct { int unused; } TrustCache_t;
typedef struct { uint8_t CDHash[20], hashType, flags, constraintCategory, reserved0; } __attribute__((packed)) TrustCacheEntry2_t;
typedef struct { uint32_t version; uint8_t uuid[16]; uint32_t numEntries; TrustCacheEntry2_t entries[]; } __attribute__((packed)) TrustCacheModule2_t;
typedef struct { int error; } TCReturn_t;
enum { kTCTypeEngineering = 1, kTCReturnSuccess = 0, kTCReturnDuplicate = 9 };
static int loads, load_result; static uint8_t loaded[20];
static TCReturn_t load_module(int *rt, int type, TrustCache_t *cache, uintptr_t data, size_t size) {
    (void)rt; (void)cache; const TrustCacheModule2_t *m = (const void *)data;
    assert(type == kTCTypeEngineering && size == 24 + 24 && m->version == 2 && m->numEntries == 1 && m->entries[0].hashType == 2);
    ++loads; memcpy(loaded, m->entries[0].CDHash, 20);
    return (TCReturn_t){load_result};
}
static struct { struct { TCReturn_t (*loadModule)(int *, int, TrustCache_t *, uintptr_t, size_t); } TrustCache; } amfi_store = {{load_module}}, *amfi = &amfi_store;
static bool super = true;
#define kauth_cred_get() 0
#define kauth_cred_issuser(c) ((void)(c), super)
struct sysctl_oid; struct sysctl_req { user_addr_t newptr; size_t newlen; const void *in; void *out; size_t outlen; };
static int SYSCTL_IN(struct sysctl_req *r, void *p, size_t n) { if (n > r->newlen) return EINVAL; memcpy(p, r->in, n); return 0; }
static int SYSCTL_OUT(struct sysctl_req *r, const void *p, size_t n) { memcpy(r->out, p, n); r->outlen = n; return 0; }
#define SYSCTL_PROC(...) struct sysctl_oid
#define printf(...) (void)fprintf(stderr, __VA_ARGS__)

typedef struct { SecKeyRef key; } rsa_pub_ctx;
static int rsa_make_pub(rsa_pub_ctx *c, size_t en, const uint8_t *e, size_t mn, const uint8_t *m) {
    uint8_t der[600]; size_t at = 0, body = 4 + 1 + mn + 2 + en;   // SEQUENCE { INTEGER m, INTEGER e }
    der[at++] = 0x30; der[at++] = 0x82; der[at++] = (uint8_t)(body >> 8); der[at++] = (uint8_t)body;
    der[at++] = 2; der[at++] = 0x82; der[at++] = (uint8_t)((mn + 1) >> 8); der[at++] = (uint8_t)(mn + 1); der[at++] = 0; memcpy(der + at, m, mn); at += mn;
    der[at++] = 2; der[at++] = (uint8_t)en; memcpy(der + at, e, en); at += en;
    CFDataRef d = CFDataCreate(NULL, der, (CFIndex)at);
    const void *k[] = {kSecAttrKeyType, kSecAttrKeyClass}, *v[] = {kSecAttrKeyTypeRSA, kSecAttrKeyClassPublic};
    CFDictionaryRef a = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    c->key = SecKeyCreateWithData(d, a, NULL); CFRelease(d); CFRelease(a);
    return c->key ? 0 : -1;
}
static int rsa_verify_pkcs1v15(rsa_pub_ctx *c, const uint8_t *oid, size_t dn, const uint8_t *d, size_t sn, const uint8_t *s, bool *valid) {
    (void)oid; CFDataRef dd = CFDataCreate(NULL, d, (CFIndex)dn), ss = CFDataCreate(NULL, s, (CFIndex)sn);
    *valid = SecKeyVerifySignature(c->key, kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256, dd, ss, NULL);
    CFRelease(dd); CFRelease(ss); CFRelease(c->key); return 0;
}
#include "lab_driver_key.inc"
#include "lab_driver.inc"
#undef printf

static int put(const void *p, size_t n) { struct sysctl_req r = {.newptr = 1, .newlen = n, .in = p}; return lab_driver_sysctl(NULL, NULL, 0, &r); }
static struct lab_driver_state get(void) { struct lab_driver_state s; struct sysctl_req r = {.out = &s}; assert(!lab_driver_sysctl(NULL, NULL, 0, &r) && r.outlen == 48); return s; }
static struct lab_driver_approval sign(int tag) {   // through the PC's own signing script
    struct lab_driver_approval a; struct lab_driver_state s = get(); char command[600], hash[41];
    for (int i = 0; i < 20; ++i) snprintf(hash + 2 * i, 3, "%02x", (tag * 13 + i) & 255);
    FILE *f = fopen("state.bin", "wb"); fwrite(&s, 1, sizeof s, f); fclose(f);
    snprintf(command, sizeof command, "python3 '%s' record --key '%s' --cdhash %s state.bin record.bin", getenv("SIGNER"), getenv("KEY"), hash);
    assert(!system(command)); f = fopen("record.bin", "rb"); assert(fread(&a, 1, sizeof a, f) == sizeof a && fgetc(f) == EOF); fclose(f);
    return a;
}
static void admit(const struct lab_driver_approval *a, const char *id, bool ent, unsigned type) { if (lab_driver_noted(a->cdhash)) lab_driver_admit(a->cdhash, 2, id, ent, type); }
static const char *good = LAB_DRIVER_IDENTIFIER;

int main(void) {
    struct lab_driver_approval a = sign(1), bad; struct lab_driver_state s = get();
    assert(s.version == 1 && s.enabled && s.approved == 0 && s.most == 32);
    // wrong length: every length but the right one
    uint8_t big[1024] = {0}; memcpy(big, &a, sizeof a);
    for (size_t n = 0; n <= sizeof big; ++n) if (n != sizeof a) assert(put(big, n) == EINVAL);
    // one changed bit anywhere is refused
    for (size_t i = 0; i < sizeof a; ++i) { bad = a; ((uint8_t *)&bad)[i] ^= 1 << (i % 8); assert(put(&bad, sizeof bad) != 0); }
    memset(&bad, 0, sizeof bad); assert(put(&bad, sizeof bad)); memset(&bad, 255, sizeof bad); assert(put(&bad, sizeof bad));
    super = false; assert(put(&a, sizeof a) == EPERM); super = true;
    boot_arg = 0; assert(put(&a, sizeof a) == ENOTSUP && !get().enabled); boot_arg = -1;
    assert(get().approved == 0 && !lab_driver_noted(a.cdhash) && loads == 0);
    // a good one, twice; not trusted before the right file comes
    assert(!put(&a, sizeof a) && !put(&a, sizeof a) && get().approved == 1 && loads == 0);
    admit(&a, "com.example.tool", false, MH_BUNDLE); admit(&a, NULL, false, MH_BUNDLE); admit(&a, good, true, MH_BUNDLE);
    admit(&a, good, false, 2); admit(&a, good, false, 0); lab_driver_admit(a.cdhash, 1, good, false, MH_BUNDLE);
    boot_arg = 0; admit(&a, good, false, MH_BUNDLE); boot_arg = -1; assert(loads == 0);
    uint8_t other[20] = {9}; assert(!lab_driver_noted(other)); lab_driver_admit(other, 2, good, false, MH_BUNDLE); assert(loads == 0);
    load_result = 3; int before = live; admit(&a, good, false, MH_BUNDLE); assert(loads == 1 && live == before && lab_driver_noted(a.cdhash)); load_result = 0;
    admit(&a, good, false, MH_BUNDLE); assert(loads == 2 && !memcmp(loaded, a.cdhash, 20) && !lab_driver_noted(a.cdhash));
    admit(&a, good, false, MH_BUNDLE); assert(loads == 2);
    // 32 in one boot, the 33rd is refused, an old one still answers
    for (int i = 2; i <= 32; ++i) { bad = sign(i); assert(!put(&bad, sizeof bad)); }
    bad = sign(33); assert(put(&bad, sizeof bad) == ENOSPC && !put(&a, sizeof a) && get().approved == 32);
    // the next boot: the old record is refused
    boot = 1; lab_driver = NULL; assert(put(&a, sizeof a) == ESTALE && get().approved == 0 && depth == 0);
    puts("PASS lab_driver"); return 0;
}
