/* Lab images only (scripts/make-lab-driver-patch.py): one GPU driver that the holder of the lab key signed becomes trusted until the next
 * restart, so a new NativeMetal build can be tried on the running phone. Included by kern_trustcache.c.
 *
 * sysctl kern.lab_driver, root only:
 *   read   struct lab_driver_state: the record version, how many hashes are approved, and a random number that is new at every boot
 *   write  struct lab_driver_approval: the signed record. A good one notes the hash; nothing is trusted yet.
 * ubc_cs_blob_add asks lab_driver_admit about every signature it adds. A noted hash enters the engineering trust cache there, if the file is
 * the driver bundle: MH_BUNDLE, the driver's identifier, no entitlements. AMFI still decides, and every page is still checked against the
 * signed hashes. lab-driver=0 on the kernel command line turns all of it off. */
#define LAB_DRIVER_IDENTIFIER "org.blu-sharky.NativeAdrenoMetal"
#define LAB_DRIVER_MOST 32
#define LAB_DRIVER_KEY_BYTES 384

struct lab_driver_state {
	uint32_t version, enabled, approved, most;
	uint8_t nonce[32];
};
struct lab_driver_approval {
	/* The signature (RSA-3072, PKCS #1 v1.5, SHA-256) covers everything before it. */
	char magic[24];
	uint8_t nonce[32];
	uint8_t cdhash[20];
	uint8_t hash_type, zero[3];
	uint8_t signature[LAB_DRIVER_KEY_BYTES];
};
_Static_assert(sizeof(struct lab_driver_state) == 48 && sizeof(struct lab_driver_approval) == 464, "lab driver records");
_Static_assert(sizeof(lab_driver_modulus) == LAB_DRIVER_KEY_BYTES, "the lab key is RSA-3072");
static const char lab_driver_magic[24] = "UniXNU lab driver v1";

/* On the heap: the iOS 27 kernel's __DATA is full. */
struct lab_driver {
	uint8_t nonce[32];
	uint32_t count;
	struct { uint8_t cdhash[20]; bool trusted; } hash[LAB_DRIVER_MOST];
};
static struct lab_driver *lab_driver;
static LCK_GRP_DECLARE(lab_driver_group, "lab_driver");
static LCK_MTX_DECLARE(lab_driver_lock, &lab_driver_group);

static bool
lab_driver_enabled(void)
{
	uint32_t value = 1;
	(void)PE_parse_boot_argn("lab-driver", &value, sizeof(value));
	return value != 0;
}

/* With the lock held. */
static void
lab_driver_prepare(void)
{
	if (lab_driver == NULL) {
		struct lab_driver *lab = kalloc_type(struct lab_driver, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		read_random(lab->nonce, sizeof(lab->nonce));
		lab_driver = lab;
	}
}

static int
lab_driver_verify(const struct lab_driver_approval *record)
{
	static const uint8_t exponent[] = {0x01, 0x00, 0x01};
	uint8_t digest[SHA256_DIGEST_LENGTH];
	SHA256_CTX hash;
	bool valid = false;

	SHA256_Init(&hash);
	SHA256_Update(&hash, record, offsetof(struct lab_driver_approval, signature));
	SHA256_Final(digest, &hash);
	rsa_pub_ctx *key = kalloc_type(rsa_pub_ctx, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	int error = rsa_make_pub(key, sizeof(exponent), exponent, sizeof(lab_driver_modulus), lab_driver_modulus);
	if (!error) {
		error = rsa_verify_pkcs1v15(key, CC_DIGEST_OID_SHA256, sizeof(digest), digest, sizeof(record->signature),
		    record->signature, &valid);
	}
	kfree_type(rsa_pub_ctx, key);
	return !error && valid ? 0 : EAUTH;
}

static int
lab_driver_approve(const struct lab_driver_approval *record)
{
	int error = 0;
	if (memcmp(record->magic, lab_driver_magic, sizeof(record->magic)) || record->hash_type != CS_HASHTYPE_SHA256 ||
	    record->zero[0] || record->zero[1] || record->zero[2]) {
		return EINVAL;
	}
	lck_mtx_lock(&lab_driver_lock);
	lab_driver_prepare();
	if (memcmp(record->nonce, lab_driver->nonce, sizeof(record->nonce))) {
		error = ESTALE;          /* signed for another boot */
	} else if (!(error = lab_driver_verify(record))) {
		uint32_t i = 0;
		while (i < lab_driver->count && memcmp(lab_driver->hash[i].cdhash, record->cdhash, sizeof(record->cdhash))) {
			++i;
		}
		if (i == LAB_DRIVER_MOST) {
			error = ENOSPC;
		} else if (i == lab_driver->count) {
			memcpy(lab_driver->hash[i].cdhash, record->cdhash, sizeof(record->cdhash));
			lab_driver->count++;
		}
	}
	lck_mtx_unlock(&lab_driver_lock);
	printf("[lab-driver] approval of %02x%02x%02x%02x...: %d\n", record->cdhash[0], record->cdhash[1], record->cdhash[2],
	    record->cdhash[3], error);
	return error;
}

static int
lab_driver_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int error = 0;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr != USER_ADDR_NULL) {
		if (!lab_driver_enabled()) {
			return ENOTSUP;
		}
		if (req->newlen != sizeof(struct lab_driver_approval)) {
			return EINVAL;
		}
		struct lab_driver_approval *record = kalloc_type(struct lab_driver_approval, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		error = SYSCTL_IN(req, record, sizeof(*record));
		if (!error) {
			error = lab_driver_approve(record);
		}
		kfree_type(struct lab_driver_approval, record);
		return error;
	}
	struct lab_driver_state state = {.version = 1, .enabled = lab_driver_enabled(), .most = LAB_DRIVER_MOST};
	lck_mtx_lock(&lab_driver_lock);
	lab_driver_prepare();
	state.approved = lab_driver->count;
	memcpy(state.nonce, lab_driver->nonce, sizeof(state.nonce));
	lck_mtx_unlock(&lab_driver_lock);
	return SYSCTL_OUT(req, &state, sizeof(state));
}
SYSCTL_PROC(_kern, OID_AUTO, lab_driver, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, lab_driver_sysctl, "S,lab_driver", "");

static kern_return_t
lab_driver_load(const uint8_t cdhash[20])
{
	const size_t size = sizeof(TrustCacheModule2_t) + sizeof(TrustCacheEntry2_t);
	TrustCache_t *cache = kalloc_type(TrustCache_t, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	uint8_t *bytes = kalloc_data(size, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	TrustCacheModule2_t *module = (TrustCacheModule2_t *)bytes;
	module->version = 2;
	memcpy(module->uuid, cdhash, sizeof(module->uuid));
	module->uuid[0] ^= 0x5a;
	module->numEntries = 1;
	memcpy(module->entries[0].CDHash, cdhash, sizeof(module->entries[0].CDHash));
	module->entries[0].hashType = CS_HASHTYPE_SHA256;

	lck_rw_lock_exclusive(&trust_cache_rt_lock);
	TCReturn_t status = amfi->TrustCache.loadModule(trust_cache_rt, kTCTypeEngineering, cache, (uintptr_t)bytes, size);
	lck_rw_unlock_exclusive(&trust_cache_rt_lock);
	if (status.error == kTCReturnSuccess) {
		return KERN_SUCCESS;     /* the runtime keeps both allocations until the restart */
	}
	kfree_data(bytes, size);
	kfree_type(TrustCache_t, cache);
	return status.error == kTCReturnDuplicate ? KERN_SUCCESS : KERN_FAILURE;
}

/* Called for every signature before AMFI looks at it. It only ever adds trust for a noted hash; it never refuses a file. */
void lab_driver_admit(const uint8_t cdhash[20], uint8_t hash_type, const char *identifier, bool entitlements, uint32_t file_type);
bool lab_driver_noted(const uint8_t cdhash[20]);
void
lab_driver_admit(const uint8_t cdhash[20], uint8_t hash_type, const char *identifier, bool entitlements, uint32_t file_type)
{
	if (lab_driver == NULL || hash_type != CS_HASHTYPE_SHA256 || !lab_driver_enabled()) {
		return;
	}
	lck_mtx_lock(&lab_driver_lock);
	for (uint32_t i = 0; i < lab_driver->count; ++i) {
		if (lab_driver->hash[i].trusted || memcmp(lab_driver->hash[i].cdhash, cdhash, sizeof(lab_driver->hash[i].cdhash))) {
			continue;
		}
		if (file_type != MH_BUNDLE || entitlements || identifier == NULL || strcmp(identifier, LAB_DRIVER_IDENTIFIER)) {
			printf("[lab-driver] refused: file type %u, entitlements %d, identifier %s\n", file_type, entitlements,
			    identifier ? identifier : "none");
			break;
		}
		kern_return_t result = lab_driver_load(cdhash);
		lab_driver->hash[i].trusted = result == KERN_SUCCESS;
		printf("[lab-driver] %02x%02x%02x%02x... trusted until the restart: %d\n", cdhash[0], cdhash[1], cdhash[2], cdhash[3], result);
		break;
	}
	lck_mtx_unlock(&lab_driver_lock);
}

/* Whether this hash is noted and not trusted yet; the caller reads the file's header only then. */
bool
lab_driver_noted(const uint8_t cdhash[20])
{
	bool noted = false;
	if (lab_driver == NULL) {
		return false;
	}
	lck_mtx_lock(&lab_driver_lock);
	for (uint32_t i = 0; !noted && i < lab_driver->count; ++i) {
		noted = !lab_driver->hash[i].trusted && !memcmp(lab_driver->hash[i].cdhash, cdhash, sizeof(lab_driver->hash[i].cdhash));
	}
	lck_mtx_unlock(&lab_driver_lock);
	return noted;
}
