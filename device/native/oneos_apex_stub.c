/*
 * oneos-apex-stub (multi-service isolated HAL/native stub daemon) for Phase 1
 * isolated AOSP 16 container.
 *
 * - For `apexservice` getActivePackages (7) and getAllPackages (8), scans
 *   /system/apex (.apex and .capex) whose /apex/<name> directory exists and
 *   returns valid Android 16 ApexInfo[] parcelables so PackageManagerService
 *   discovers APEX APKs (PermissionController, MediaProvider, ExtServices, etc.).
 * - Never touches host apexd, vold, power, suspend, or hardware.
 */

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef binder_status_t (*fn_add_service)(AIBinder *binder, const char *instance);
typedef void (*fn_start_pool)(void);
typedef void (*fn_join_pool)(void);
typedef void (*fn_mark_vintf)(AIBinder *binder);

static void *dummy_onCreate(void *args) { return args; }
static void dummy_onDestroy(void *userData) { (void)userData; }

typedef struct {
    char name[128];
    char path[256];
} ApexEntry;

static size_t scan_active_apexes(ApexEntry *out, size_t max_entries) {
    DIR *d = opendir("/system/apex");
    if (!d) return 0;
    size_t n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max_entries) {
        const char *fn = de->d_name;
        size_t len = strlen(fn);
        size_t base_len = 0;
        if (len > 6 && strcmp(fn + len - 6, ".capex") == 0) {
            base_len = len - 6;
        } else if (len > 5 && strcmp(fn + len - 5, ".apex") == 0) {
            base_len = len - 5;
        } else {
            continue;
        }
        if (base_len == 0 || base_len >= sizeof(out[n].name)) continue;

        char mod[128];
        memcpy(mod, fn, base_len);
        mod[base_len] = '\0';

        /* Strip OEM/Mainline compression suffixes (_tplus_compressed, _compressed, _tplus) */
        size_t mlen = strlen(mod);
        if (mlen > 17 && strcmp(mod + mlen - 17, "_tplus_compressed") == 0) {
            mod[mlen - 17] = '\0';
        } else if (mlen > 11 && strcmp(mod + mlen - 11, "_compressed") == 0) {
            mod[mlen - 11] = '\0';
        } else if (mlen > 6 && strcmp(mod + mlen - 6, "_tplus") == 0) {
            mod[mlen - 6] = '\0';
        }

        /* Normalize Google-signed Mainline APEX filenames (com.google.android.<x>.apex)
         * to their canonical apexd mount name (com.android.<x>) when /apex/com.android.<x> exists! */
        char mount_name[128];
        strncpy(mount_name, mod, sizeof(mount_name) - 1);
        mount_name[sizeof(mount_name) - 1] = '\0';
        char active_dir[192];
        snprintf(active_dir, sizeof(active_dir), "/apex/%s", mount_name);
        struct stat st;
        if (stat(active_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            if (strncmp(mod, "com.google.android.", 19) == 0) {
                snprintf(mount_name, sizeof(mount_name), "com.android.%s", mod + 19);
                snprintf(active_dir, sizeof(active_dir), "/apex/%s", mount_name);
                if (stat(active_dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            } else {
                continue;
            }
        }

        strncpy(out[n].name, mount_name, sizeof(out[n].name) - 1);
        out[n].name[sizeof(out[n].name) - 1] = '\0';
        snprintf(out[n].path, sizeof(out[n].path), "/system/apex/%s", fn);
        n++;
    }
    closedir(d);
    return n;
}

static void write_apex_info(AParcel *out, const ApexEntry *e) {
    AParcel_writeInt32(out, 1); /* non-null parcelable */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    AParcel_writeString(out, e->name, (int32_t)strlen(e->name)); /* moduleName */
    AParcel_writeString(out, e->path, (int32_t)strlen(e->path)); /* modulePath */
    AParcel_writeString(out, e->path, (int32_t)strlen(e->path)); /* preinstalledModulePath */
    AParcel_writeInt64(out, 360000000LL);                        /* versionCode */
    AParcel_writeString(out, "16", 2);                           /* versionName */
    AParcel_writeBool(out, true);                                /* isFactory */
    AParcel_writeBool(out, true);                                /* isActive */
    AParcel_writeBool(out, false);                               /* hasClassPathJars */
    AParcel_writeBool(out, false);                               /* activeApexChanged */
    AParcel_writeInt32(out, 0);                                  /* Partition::SYSTEM */
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static binder_status_t apex_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 7 || method == 8) { /* getActivePackages / getAllPackages */
        ApexEntry entries[64];
        size_t n = scan_active_apexes(entries, 64);
        fprintf(stderr, "[oneos-stub] IApexService method=%d -> returning %zu ApexInfo entries\n", method, n);
        fflush(stderr);
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, (int32_t)n);
        for (size_t i = 0; i < n; i++) {
            write_apex_info(out, &entries[i]);
        }
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t stub_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static AIBinder *g_vold_listener = NULL;
static AIBinder_Class *g_vold_listener_cls = NULL;

static void vold_notify_str_int_str_str_int(AIBinder *cb, uint32_t tx,
                                            const char *a, int32_t b,
                                            const char *c, const char *d, int32_t e) {
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
        AParcel_writeString(in, a, (int32_t)strlen(a));
        AParcel_writeInt32(in, b);
        AParcel_writeString(in, c, (int32_t)strlen(c));
        AParcel_writeString(in, d, (int32_t)strlen(d));
        AParcel_writeInt32(in, e);
        (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + tx - 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void vold_notify_str_str(AIBinder *cb, uint32_t tx, const char *a, const char *b) {
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
        AParcel_writeString(in, a, (int32_t)strlen(a));
        AParcel_writeString(in, b, (int32_t)strlen(b));
        (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + tx - 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void vold_notify_str_int_int(AIBinder *cb, uint32_t tx, const char *a, int32_t b, int32_t c) {
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
        AParcel_writeString(in, a, (int32_t)strlen(a));
        AParcel_writeInt32(in, b);
        AParcel_writeInt32(in, c);
        (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + tx - 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void vold_emit_emulated_storage(bool mounted) {
    if (!g_vold_listener) return;
    /* Expose strictly isolated guest /data/media -> /storage/emulated/0 (ZERO host storage access!)
     * Emit STATE_UNMOUNTED first on init/user-start so StorageManagerService sets
     * MOUNT_FLAG_PRIMARY | MOUNT_FLAG_VISIBLE_FOR_WRITE and calls IVold::mount (tx 15),
     * then emit paths + STATE_MOUNTED so Camera2 & apps see Environment.MEDIA_MOUNTED! */
    if (!mounted) {
        vold_notify_str_int_str_str_int(g_vold_listener, 5 /* onVolumeCreated */,
                                        "emulated;0", 2 /* TYPE_EMULATED */, "", "", 0);
        vold_notify_str_str(g_vold_listener, 8 /* onVolumePathChanged */,
                            "emulated;0", "/storage/emulated");
        vold_notify_str_str(g_vold_listener, 9 /* onVolumeInternalPathChanged */,
                            "emulated;0", "/data/media");
        vold_notify_str_int_int(g_vold_listener, 6 /* onVolumeStateChanged */,
                                "emulated;0", 0 /* STATE_UNMOUNTED */, 0);
        fprintf(stderr, "[oneos-vold] emitted isolated emulated;0 (STATE_UNMOUNTED -> awaiting mount)\n");
    } else {
        vold_notify_str_str(g_vold_listener, 8 /* onVolumePathChanged */,
                            "emulated;0", "/storage/emulated");
        vold_notify_str_str(g_vold_listener, 9 /* onVolumeInternalPathChanged */,
                            "emulated;0", "/data/media");
        vold_notify_str_int_int(g_vold_listener, 6 /* onVolumeStateChanged */,
                                "emulated;0", 2 /* STATE_MOUNTED */, 0);
        fprintf(stderr, "[oneos-vold] mounted isolated emulated;0 (STATE_MOUNTED -> /storage/emulated)\n");
    }
    fflush(stderr);
}

static binder_status_t vold_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    fprintf(stderr, "[oneos-vold] method=%d\n", method);
    fflush(stderr);
    if (method == 1) { /* IVold::setListener(IVoldListener) */
        AIBinder *cb = NULL;
        if (AParcel_readStrongBinder(in, &cb) == STATUS_OK && cb) {
            if (g_vold_listener_cls) AIBinder_associateClass(cb, g_vold_listener_cls);
            if (g_vold_listener) AIBinder_decStrong(g_vold_listener);
            g_vold_listener = cb;
            vold_emit_emulated_storage(false);
        }
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    if (method == 4 || method == 6 || method == 8) {
        /* reset / onUserAdded / onUserStarted -> advertise unmounted emulated;0 so SMS mounts it with PRIMARY+VISIBLE */
        vold_emit_emulated_storage(false);
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    if (method == 15 || method == 54) {
        /* IVold::mount / unlockCeStorage -> transition emulated;0 to STATE_MOUNTED with valid path & internalPath */
        vold_emit_emulated_storage(true);
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    return stub_onTransact(binder, code, in, out);
}

static AIBinder *g_dns_unstable = NULL;

static binder_status_t dnsresolver_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 17 && g_dns_unstable) { /* IDnsResolver::getUnstableInterface() -> IBinder */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeStrongBinder(out, g_dns_unstable);
        return STATUS_OK;
    }
    return stub_onTransact(binder, code, in, out);
}

static binder_status_t netd_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 96) { /* INetd::getFwmarkForNetwork(int netId) -> MarkMaskParcel */
        int32_t net_id = 100;
        (void)AParcel_readInt32(in, &net_id);
        AParcel_writeInt32(out, 0);          /* EX_NONE */
        AParcel_writeInt32(out, 1);          /* non-null MarkMaskParcel */
        AParcel_writeInt32(out, 12);         /* parcelable size (4 + 4 + 4) */
        AParcel_writeInt32(out, net_id);     /* mark */
        AParcel_writeInt32(out, 0x0000ffff); /* mask */
        return STATUS_OK;
    }
    return stub_onTransact(binder, code, in, out);
}

static AIBinder *g_ks_seclevel = NULL;
static AIBinder *g_ks_op = NULL;

static void write_auth_i32(AParcel *out, int32_t tag, int32_t union_tag, int32_t val) {
    AParcel_writeInt32(out, 1); /* non-null Authorization */
    int32_t a_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    /* SecurityLevel securityLevel = TRUSTED_ENVIRONMENT (1) -- FIRST field in Authorization.aidl! */
    AParcel_writeInt32(out, 1);
    /* KeyParameter keyParameter -- SECOND field in Authorization.aidl! */
    AParcel_writeInt32(out, 1); /* non-null */
    int32_t p_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, tag);
    AParcel_writeInt32(out, 1); /* non-null KeyParameterValue */
    AParcel_writeInt32(out, union_tag);
    AParcel_writeInt32(out, val);
    int32_t p_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, p_start);
    AParcel_writeInt32(out, p_end - p_start);
    AParcel_setDataPosition(out, p_end);
    int32_t a_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, a_start);
    AParcel_writeInt32(out, a_end - a_start);
    AParcel_setDataPosition(out, a_end);
}

/* Dynamic BoringSSL libcrypto.so symbols for real isolated AES-GCM KeyStore2 */
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_cipher_st EVP_CIPHER;
typedef EVP_CIPHER_CTX *(*fn_evp_ctx_new)(void);
typedef void (*fn_evp_ctx_free)(EVP_CIPHER_CTX *);
typedef const EVP_CIPHER *(*fn_evp_aes_gcm)(void);
typedef int (*fn_evp_init)(EVP_CIPHER_CTX *, const EVP_CIPHER *, void *, const unsigned char *, const unsigned char *);
typedef int (*fn_evp_update)(EVP_CIPHER_CTX *, unsigned char *, int *, const unsigned char *, int);
typedef int (*fn_evp_final)(EVP_CIPHER_CTX *, unsigned char *, int *);
typedef int (*fn_evp_ctrl)(EVP_CIPHER_CTX *, int, int, void *);

static fn_evp_ctx_new  p_evp_ctx_new  = NULL;
static fn_evp_ctx_free p_evp_ctx_free = NULL;
static fn_evp_aes_gcm  p_evp_aes_256  = NULL;
static fn_evp_aes_gcm  p_evp_aes_128  = NULL;
static fn_evp_init     p_evp_enc_init = NULL;
static fn_evp_update   p_evp_enc_upd  = NULL;
static fn_evp_final    p_evp_enc_fin  = NULL;
static fn_evp_init     p_evp_dec_init = NULL;
static fn_evp_update   p_evp_dec_upd  = NULL;
static fn_evp_final    p_evp_dec_fin  = NULL;
static fn_evp_ctrl     p_evp_ctrl     = NULL;

static void init_libcrypto(void) {
    void *c = dlopen("libcrypto.so", RTLD_NOW);
    if (!c) return;
    p_evp_ctx_new  = (fn_evp_ctx_new)dlsym(c, "EVP_CIPHER_CTX_new");
    p_evp_ctx_free = (fn_evp_ctx_free)dlsym(c, "EVP_CIPHER_CTX_free");
    p_evp_aes_256  = (fn_evp_aes_gcm)dlsym(c, "EVP_aes_256_gcm");
    p_evp_aes_128  = (fn_evp_aes_gcm)dlsym(c, "EVP_aes_128_gcm");
    p_evp_enc_init = (fn_evp_init)dlsym(c, "EVP_EncryptInit_ex");
    p_evp_enc_upd  = (fn_evp_update)dlsym(c, "EVP_EncryptUpdate");
    p_evp_enc_fin  = (fn_evp_final)dlsym(c, "EVP_EncryptFinal_ex");
    p_evp_dec_init = (fn_evp_init)dlsym(c, "EVP_DecryptInit_ex");
    p_evp_dec_upd  = (fn_evp_update)dlsym(c, "EVP_DecryptUpdate");
    p_evp_dec_fin  = (fn_evp_final)dlsym(c, "EVP_DecryptFinal_ex");
    p_evp_ctrl     = (fn_evp_ctrl)dlsym(c, "EVP_CIPHER_CTX_ctrl");
    fprintf(stderr, "[oneos-ks] libcrypto=%s\n", (p_evp_ctx_new && p_evp_aes_256 && p_evp_dec_fin) ? "OK" : "MISSING");
    fflush(stderr);
}

typedef struct {
    int32_t domain;
    int64_t nspace;
    char alias[160];
} KeyDesc;

typedef struct {
    char *buf;
    int32_t len;
} StrBuf;

static int64_t alias_key_id(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; s && s[i]; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    h &= 0x7fffffffffffffffULL;
    return (h == 0) ? 1LL : (int64_t)h;
}

static bool str_alloc(void *data, int32_t len, char **out_buf) {
    StrBuf *sb = (StrBuf *)data;
    if (len < 0) {
        sb->buf = NULL;
        sb->len = -1;
        if (out_buf) *out_buf = NULL;
        return true;
    }
    sb->buf = (char *)malloc((size_t)(len > 0 ? len : 1));
    sb->len = len;
    if (out_buf) *out_buf = sb->buf;
    return sb->buf != NULL;
}

static bool read_key_desc(const AParcel *in, KeyDesc *kd) {
    memset(kd, 0, sizeof(*kd));
    kd->nspace = -1;
    int32_t present = 0;
    if (AParcel_readInt32(in, &present) != STATUS_OK) return false;
    if (present == 0) return true;
    int32_t start = AParcel_getDataPosition(in);
    int32_t size = 0;
    if (AParcel_readInt32(in, &size) != STATUS_OK || size < 4) return false;
    (void)AParcel_readInt32(in, &kd->domain);
    (void)AParcel_readInt64(in, &kd->nspace);
    StrBuf sb = { NULL, -1 };
    if (AParcel_readString(in, &sb, str_alloc) == STATUS_OK && sb.buf && sb.len > 0) {
        strncpy(kd->alias, sb.buf, sizeof(kd->alias) - 1);
        kd->alias[sizeof(kd->alias) - 1] = '\0';
    }
    free(sb.buf);
    AParcel_setDataPosition(in, start + size);
    return true;
}

static void ks_key_path(const KeyDesc *kd, char *out, size_t out_sz) {
    mkdir("/data/system/oneos_ks", 0700);
    char safe[160];
    size_t j = 0;
    const char *src = kd->alias[0] ? kd->alias : NULL;
    if (src) {
        for (size_t i = 0; src[i] && j + 1 < sizeof(safe); i++) {
            char c = src[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
                safe[j++] = c;
            } else {
                safe[j++] = '_';
            }
        }
        safe[j] = '\0';
    } else {
        snprintf(safe, sizeof(safe), "id_%lld", (long long)kd->nspace);
    }
    snprintf(out, out_sz, "/data/system/oneos_ks/%s.key", safe);
}

static void write_key_file(const char *path, const uint8_t *key, int32_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        (void)write(fd, key, (size_t)len);
        close(fd);
    }
}

static void save_ks_key(const KeyDesc *kd, const uint8_t *key, int32_t len) {
    if (!key || len <= 0 || len > 64) return;
    char path[256];
    ks_key_path(kd, path, sizeof(path));
    write_key_file(path, key, len);
    if (kd->alias[0]) {
        int64_t kid = alias_key_id(kd->alias);
        char id_path[256];
        snprintf(id_path, sizeof(id_path), "/data/system/oneos_ks/id_%lld.key", (long long)kid);
        write_key_file(id_path, key, len);
    }
    fprintf(stderr, "[oneos-ks] saved key alias=\"%s\" domain=%d nspace=%lld len=%d\n",
            kd->alias, kd->domain, (long long)kd->nspace, len);
    fflush(stderr);
}

static int32_t load_ks_key(const KeyDesc *kd, uint8_t *out, int32_t max_len) {
    char path[256];
    ks_key_path(kd, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0 && kd->nspace > 0) {
        snprintf(path, sizeof(path), "/data/system/oneos_ks/id_%lld.key", (long long)kd->nspace);
        fd = open(path, O_RDONLY);
    }
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, (size_t)max_len);
    close(fd);
    return (n > 0) ? (int32_t)n : -1;
}

static void write_key_metadata(AParcel *out, const KeyDesc *kd) {
    AParcel_writeInt32(out, 1); /* non-null KeyMetadata */
    int32_t meta_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    /* KeyDescriptor key: use Domain::KEY_ID (4) + deterministic alias hash so createOperation finds exact key */
    AParcel_writeInt32(out, 1); /* non-null */
    int32_t kd_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    int64_t kid = (kd && kd->alias[0]) ? alias_key_id(kd->alias) : (kd ? kd->nspace : 1LL);
    AParcel_writeInt32(out, 4); /* Domain::KEY_ID */
    AParcel_writeInt64(out, kid);
    AParcel_writeString(out, NULL, -1); /* alias = null for KEY_ID */
    AParcel_writeInt32(out, -1); /* blob = null */
    int32_t kd_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, kd_start);
    AParcel_writeInt32(out, kd_end - kd_start);
    AParcel_setDataPosition(out, kd_end);
    /* keySecurityLevel = TRUSTED_ENVIRONMENT (1) */
    AParcel_writeInt32(out, 1);
    /* Authorization[] authorizations: ALGORITHM=AES(32), KEY_SIZE=256 */
    AParcel_writeInt32(out, 2);
    write_auth_i32(out, 0x10000002, 1, 32);  /* Tag::ALGORITHM, algorithm=AES */
    write_auth_i32(out, 0x30000003, 11, 256); /* Tag::KEY_SIZE, integer=256 */
    /* byte[] certificate = null */
    AParcel_writeInt32(out, -1);
    /* byte[] certificateChain = null */
    AParcel_writeInt32(out, -1);
    /* long modificationTimeMs */
    AParcel_writeInt64(out, 1);
    int32_t meta_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, meta_start);
    AParcel_writeInt32(out, meta_end - meta_start);
    AParcel_setDataPosition(out, meta_end);
}

typedef struct {
    int8_t *buf;
    int32_t len;
} ByteBuf;

static bool byte_alloc(void *data, int32_t len, int8_t **out_buf) {
    ByteBuf *bb = (ByteBuf *)data;
    if (len < 0) {
        bb->buf = NULL;
        bb->len = -1;
        if (out_buf) *out_buf = NULL;
        return true;
    }
    bb->buf = (int8_t *)malloc((size_t)(len > 0 ? len : 1));
    bb->len = len;
    if (out_buf) *out_buf = bb->buf;
    return bb->buf != NULL;
}

static uint8_t g_ks_buf[8192];
static int32_t g_ks_len = 0;
static uint8_t g_ks_aad[1024];
static int32_t g_ks_aad_len = 0;
static uint8_t g_ks_key[64];
static int32_t g_ks_key_len = 0;
static uint8_t g_ks_iv[32];
static int32_t g_ks_iv_len = 12;
static int32_t g_ks_purpose = 0; /* 0 = ENCRYPT, 1 = DECRYPT */

static binder_status_t ks_op_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    if (code == 0x00ffffffU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0); /* EX_NONE */
    if (code == 1) { /* updateAad(byte[] aad) */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len > 0 && g_ks_aad_len + bb.len <= (int32_t)sizeof(g_ks_aad)) {
            memcpy(g_ks_aad + g_ks_aad_len, bb.buf, (size_t)bb.len);
            g_ks_aad_len += bb.len;
        }
        free(bb.buf);
    } else if (code == 2) { /* update(byte[] input) -> accumulate & return null byte[] */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len > 0 && g_ks_len + bb.len <= (int32_t)sizeof(g_ks_buf) - 32) {
            memcpy(g_ks_buf + g_ks_len, bb.buf, (size_t)bb.len);
            g_ks_len += bb.len;
        }
        free(bb.buf);
        AParcel_writeInt32(out, -1);
    } else if (code == 3) { /* finish(byte[] input, byte[] sig) -> real AES-GCM via BoringSSL */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len > 0 && g_ks_len + bb.len <= (int32_t)sizeof(g_ks_buf) - 32) {
            memcpy(g_ks_buf + g_ks_len, bb.buf, (size_t)bb.len);
            g_ks_len += bb.len;
        }
        free(bb.buf);

        const EVP_CIPHER *cipher = (g_ks_key_len == 16 && p_evp_aes_128) ? p_evp_aes_128() :
                                   (g_ks_key_len == 32 && p_evp_aes_256) ? p_evp_aes_256() : NULL;
        if (cipher && p_evp_ctx_new && p_evp_ctrl && p_evp_enc_init && p_evp_dec_init) {
            EVP_CIPHER_CTX *ctx = p_evp_ctx_new();
            uint8_t out_buf[8192];
            int out_len1 = 0, out_len2 = 0;
            if (g_ks_purpose == 1 && g_ks_len >= 16) { /* DECRYPT */
                int ct_len = g_ks_len - 16;
                uint8_t tag[16];
                memcpy(tag, g_ks_buf + ct_len, 16);
                p_evp_dec_init(ctx, cipher, NULL, NULL, NULL);
                p_evp_ctrl(ctx, 0x9 /* EVP_CTRL_GCM_SET_IVLEN */, g_ks_iv_len, NULL);
                p_evp_dec_init(ctx, NULL, NULL, g_ks_key, g_ks_iv);
                if (g_ks_aad_len > 0) {
                    int dummy = 0;
                    p_evp_dec_upd(ctx, NULL, &dummy, g_ks_aad, g_ks_aad_len);
                }
                p_evp_dec_upd(ctx, out_buf, &out_len1, g_ks_buf, ct_len);
                p_evp_ctrl(ctx, 0x11 /* EVP_CTRL_GCM_SET_TAG */, 16, tag);
                int ok = p_evp_dec_fin(ctx, out_buf + out_len1, &out_len2);
                p_evp_ctx_free(ctx);
                fprintf(stderr, "[oneos-ks] AES-GCM DECRYPT key_len=%d in=%d out=%d ok=%d\n",
                        g_ks_key_len, g_ks_len, out_len1 + out_len2, ok);
                fflush(stderr);
                AParcel_writeByteArray(out, (const int8_t *)out_buf, out_len1 + out_len2);
                g_ks_len = 0; g_ks_aad_len = 0;
                return STATUS_OK;
            } else if (g_ks_purpose == 0) { /* ENCRYPT */
                p_evp_enc_init(ctx, cipher, NULL, NULL, NULL);
                p_evp_ctrl(ctx, 0x9 /* EVP_CTRL_GCM_SET_IVLEN */, g_ks_iv_len, NULL);
                p_evp_enc_init(ctx, NULL, NULL, g_ks_key, g_ks_iv);
                if (g_ks_aad_len > 0) {
                    int dummy = 0;
                    p_evp_enc_upd(ctx, NULL, &dummy, g_ks_aad, g_ks_aad_len);
                }
                p_evp_enc_upd(ctx, out_buf, &out_len1, g_ks_buf, g_ks_len);
                p_evp_enc_fin(ctx, out_buf + out_len1, &out_len2);
                int total = out_len1 + out_len2;
                p_evp_ctrl(ctx, 0x10 /* EVP_CTRL_GCM_GET_TAG */, 16, out_buf + total);
                p_evp_ctx_free(ctx);
                fprintf(stderr, "[oneos-ks] AES-GCM ENCRYPT key_len=%d in=%d out=%d\n",
                        g_ks_key_len, g_ks_len, total + 16);
                fflush(stderr);
                AParcel_writeByteArray(out, (const int8_t *)out_buf, total + 16);
                g_ks_len = 0; g_ks_aad_len = 0;
                return STATUS_OK;
            }
            p_evp_ctx_free(ctx);
        }
        /* Fallback passthrough if key was not loaded */
        if (g_ks_purpose == 1 && g_ks_len >= 16) {
            AParcel_writeByteArray(out, (const int8_t *)g_ks_buf, g_ks_len - 16);
        } else {
            memset(g_ks_buf + g_ks_len, 0xA5, 16);
            AParcel_writeByteArray(out, (const int8_t *)g_ks_buf, g_ks_len + 16);
        }
        g_ks_len = 0; g_ks_aad_len = 0;
    } else if (code == 4) { /* abort() */
        g_ks_len = 0; g_ks_aad_len = 0;
    }
    return STATUS_OK;
}

static binder_status_t ks_seclevel_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    if (code == 0x00ffffffU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (code == 1 && g_ks_op != NULL) { /* createOperation(KeyDescriptor, KeyParameter[], forced) */
        g_ks_len = 0;
        g_ks_aad_len = 0;
        g_ks_purpose = 0;
        static const uint8_t default_iv12[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
        memcpy(g_ks_iv, default_iv12, 12);
        g_ks_iv_len = 12;

        KeyDesc kd;
        if (read_key_desc(in, &kd)) {
            int32_t kl = load_ks_key(&kd, g_ks_key, (int32_t)sizeof(g_ks_key));
            g_ks_key_len = (kl > 0) ? kl : 0;
            int32_t param_count = 0;
            if (AParcel_readInt32(in, &param_count) == STATUS_OK && param_count > 0 && param_count < 64) {
                for (int32_t i = 0; i < param_count; i++) {
                    int32_t p_present = 0;
                    if (AParcel_readInt32(in, &p_present) != STATUS_OK) break;
                    if (p_present == 0) continue;
                    int32_t p_start = AParcel_getDataPosition(in);
                    int32_t p_size = 0;
                    if (AParcel_readInt32(in, &p_size) != STATUS_OK || p_size < 4) break;
                    int32_t tag = 0;
                    if (AParcel_readInt32(in, &tag) == STATUS_OK) {
                        if ((uint32_t)tag == 0x900003e9U) { /* Tag::NONCE */
                            int32_t v_present = 0, union_tag = 0;
                            if (AParcel_readInt32(in, &v_present) == STATUS_OK && v_present != 0 &&
                                AParcel_readInt32(in, &union_tag) == STATUS_OK) {
                                ByteBuf ivb = { NULL, -1 };
                                if (AParcel_readByteArray(in, &ivb, byte_alloc) == STATUS_OK &&
                                    ivb.buf && ivb.len > 0 && ivb.len <= (int32_t)sizeof(g_ks_iv)) {
                                    memcpy(g_ks_iv, ivb.buf, (size_t)ivb.len);
                                    g_ks_iv_len = ivb.len;
                                }
                                free(ivb.buf);
                            }
                        } else if ((uint32_t)tag == 0x20000001U) { /* Tag::PURPOSE */
                            int32_t v_present = 0, union_tag = 0, pval = 0;
                            if (AParcel_readInt32(in, &v_present) == STATUS_OK && v_present != 0 &&
                                AParcel_readInt32(in, &union_tag) == STATUS_OK &&
                                AParcel_readInt32(in, &pval) == STATUS_OK) {
                                g_ks_purpose = pval;
                            }
                        }
                    }
                    AParcel_setDataPosition(in, p_start + p_size);
                }
            }
            fprintf(stderr, "[oneos-ks] createOperation alias=\"%s\" key_len=%d purpose=%d iv_len=%d\n",
                    kd.alias, g_ks_key_len, g_ks_purpose, g_ks_iv_len);
            fflush(stderr);
        }

        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* non-null CreateOperationResponse */
        int32_t r_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_op);
        AParcel_writeInt32(out, 0); /* operationChallenge = null */
        AParcel_writeInt32(out, 1); /* non-null KeyParameters */
        int32_t kp_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1); /* array len = 1 */
        AParcel_writeInt32(out, 1); /* non-null KeyParameter */
        int32_t p_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, (int32_t)0x900003e9U); /* Tag::NONCE */
        AParcel_writeInt32(out, 1);
        AParcel_writeInt32(out, 14);
        AParcel_writeByteArray(out, (const int8_t *)g_ks_iv, g_ks_iv_len);
        int32_t p_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, p_start);
        AParcel_writeInt32(out, p_end - p_start);
        AParcel_setDataPosition(out, p_end);
        int32_t kp_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, kp_start);
        AParcel_writeInt32(out, kp_end - kp_start);
        AParcel_setDataPosition(out, kp_end);
        AParcel_writeInt32(out, -1); /* upgradedBlob = null */
        int32_t r_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, r_start);
        AParcel_writeInt32(out, r_end - r_start);
        AParcel_setDataPosition(out, r_end);
        return STATUS_OK;
    }
    if (code == 2 || code == 3 || code == 4) { /* generateKey(2) / importKey(3) / importWrappedKey(4) */
        KeyDesc kd;
        if (read_key_desc(in, &kd)) {
            if (code == 3) { /* importKey(key, attestationKey, params, flags, keyData) */
                KeyDesc att;
                (void)read_key_desc(in, &att);
                int32_t param_count = 0;
                if (AParcel_readInt32(in, &param_count) == STATUS_OK && param_count > 0 && param_count < 128) {
                    for (int32_t i = 0; i < param_count; i++) {
                        int32_t p_present = 0;
                        if (AParcel_readInt32(in, &p_present) != STATUS_OK) break;
                        if (p_present == 0) continue;
                        int32_t p_start = AParcel_getDataPosition(in);
                        int32_t p_size = 0;
                        if (AParcel_readInt32(in, &p_size) != STATUS_OK || p_size < 4) break;
                        AParcel_setDataPosition(in, p_start + p_size);
                    }
                }
                int32_t flags = 0;
                (void)AParcel_readInt32(in, &flags);
                ByteBuf kdata = { NULL, -1 };
                if (AParcel_readByteArray(in, &kdata, byte_alloc) == STATUS_OK && kdata.buf && kdata.len > 0) {
                    save_ks_key(&kd, (const uint8_t *)kdata.buf, kdata.len);
                }
                free(kdata.buf);
            } else if (code == 2) { /* generateKey -> 32 random bytes */
                uint8_t rnd[32];
                int ufd = open("/dev/urandom", O_RDONLY);
                if (ufd >= 0) {
                    (void)read(ufd, rnd, sizeof(rnd));
                    close(ufd);
                } else {
                    memset(rnd, 0x42, sizeof(rnd));
                }
                save_ks_key(&kd, rnd, 32);
            }
        }
        AParcel_writeInt32(out, 0); /* EX_NONE */
        write_key_metadata(out, &kd);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t keystore_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    if (code == 0x00ffffffU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (code == 1 && g_ks_seclevel != NULL) { /* getSecurityLevel(int) */
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_seclevel);
        return STATUS_OK;
    }
    if (code == 2 && g_ks_seclevel != NULL) { /* getKeyEntry(KeyDescriptor) -> KeyEntryResponse */
        KeyDesc kd;
        (void)read_key_desc(in, &kd);
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* non-null KeyEntryResponse */
        int32_t e_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_seclevel);
        write_key_metadata(out, &kd);
        int32_t e_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, e_start);
        AParcel_writeInt32(out, e_end - e_start);
        AParcel_setDataPosition(out, e_end);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

typedef struct {
    const char *name;
    const char *desc;
    bool vintf;
    bool is_apex;
} StubSpec;

static const StubSpec kStubs[] = {
    { "apexservice", "android.apex.IApexService", false, true },
    { "vold", "android.os.IVold", false, false },
    { "storaged", "android.os.IStoraged", false, false },
    { "netd", "android.net.INetd", false, false },
    { "dnsresolver", "android.net.IDnsResolver", false, false },
    { "media.audio_flinger", "android.media.IAudioFlingerService", false, false },
    { "media.audio_policy", "android.media.IAudioPolicyService", false, false },
    { "suspend_control", "android.system.suspend.ISuspendControlService", false, false },
    { "suspend_control_internal", "android.system.suspend.internal.ISuspendControlServiceInternal", false, false },
    { "android.hardware.memtrack.IMemtrack/default", "android.hardware.memtrack.IMemtrack", true, false },
    { "android.system.suspend.ISystemSuspend/default", "android.system.suspend.ISystemSuspend", true, false },
    { "android.hardware.power.IPower/default", "android.hardware.power.IPower", true, false },
    { "android.hardware.vibrator.IVibrator/default", "android.hardware.vibrator.IVibrator", true, false },
    { "android.hardware.light.ILights/default", "android.hardware.light.ILights", true, false },
    { "android.hardware.ir.IConsumerIr/default", "android.hardware.ir.IConsumerIr", true, false },
    { "android.hardware.sensors.ISensors/default", "android.hardware.sensors.ISensors", true, false },
    { "android.hardware.thermal.IThermal/default", "android.hardware.thermal.IThermal", true, false },
    { "android.hardware.gnss.IGnss/default", "android.hardware.gnss.IGnss", true, false },
    { "android.hardware.usb.IUsb/default", "android.hardware.usb.IUsb", true, false },
    { "android.system.keystore2.IKeystoreService/default", "android.system.keystore2.IKeystoreService", true, false },
    { "android.hardware.soundtrigger3.ISoundTriggerHw/default", "android.hardware.soundtrigger3.ISoundTriggerHw", true, false },
    { "android.hardware.gatekeeper.IGatekeeper/default", "android.hardware.gatekeeper.IGatekeeper", true, false },
    { "android.hardware.weaver.IWeaver/default", "android.hardware.weaver.IWeaver", true, false },
    { "android.hardware.authsecret.IAuthSecret/default", "android.hardware.authsecret.IAuthSecret", true, false },
    { "android.hardware.oemlock.IOemLock/default", "android.hardware.oemlock.IOemLock", true, false },
    { "android.hardware.rebootescrow.IRebootEscrow/default", "android.hardware.rebootescrow.IRebootEscrow", true, false },
    { "android.hardware.boot.IBootControl/default", "android.hardware.boot.IBootControl", true, false },
    { "android.hardware.dumpstate.IDumpstateDevice/default", "android.hardware.dumpstate.IDumpstateDevice", true, false },
    { "android.hardware.nfc.INfc/default", "android.hardware.nfc.INfc", true, false },
    { "android.hardware.uwb.IUwb/default", "android.hardware.uwb.IUwb", true, false },
    { "android.hardware.wifi.IWifi/default", "android.hardware.wifi.IWifi", true, false },
    { "android.hardware.bluetooth.IBluetoothHci/default", "android.hardware.bluetooth.IBluetoothHci", true, false },
    { "android.hardware.secure_element.ISecureElement/SIM1", "android.hardware.secure_element.ISecureElement", true, false },
    { "android.hardware.usb.gadget.IUsbGadget/default", "android.hardware.usb.gadget.IUsbGadget", true, false },
    { "media.camera", "android.hardware.ICameraService", false, false },
    { "media.extractor", "android.media.IMediaExtractorService", false, false },
    { "media.metrics", "android.media.IMediaMetricsService", false, false },
    { "media.player", "android.media.IMediaPlayerService", false, false },
    { "media.resource_manager", "android.media.IResourceManagerService", false, false },
    { "stats", "android.os.IStatsd", false, false },
    { "android.service.gatekeeper.IGateKeeperService", "android.service.gatekeeper.IGateKeeperService", false, false },
    { "android.security.authorization", "android.security.authorization.IKeystoreAuthorization", false, false },
    { "android.security.maintenance", "android.security.maintenance.IKeystoreMaintenance", false, false },
    { "android.security.legacykeystore", "android.security.legacykeystore.ILegacyKeystore", false, false },
};

int main(int argc, char **argv) {
    bool skip_camera_stub = false;
    bool skip_audio_stub = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-camera-stub") == 0) skip_camera_stub = true;
        else if (strcmp(argv[i], "--no-audio-stub") == 0) skip_audio_stub = true;
    }

    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return 1;
    fn_add_service add_service = (fn_add_service)dlsym(h, "AServiceManager_addService");
    fn_start_pool start_pool   = (fn_start_pool)dlsym(h, "ABinderProcess_startThreadPool");
    fn_join_pool join_pool     = (fn_join_pool)dlsym(h, "ABinderProcess_joinThreadPool");
    fn_mark_vintf mark_vintf   = (fn_mark_vintf)dlsym(h, "AIBinder_markVintfStability");
    if (!add_service || !start_pool || !join_pool) return 2;

    start_pool();
    init_libcrypto();
    AIBinder_Class *ks_sl_cls = AIBinder_Class_define(
        "android.system.keystore2.IKeystoreSecurityLevel",
        dummy_onCreate, dummy_onDestroy, ks_seclevel_onTransact);
    if (ks_sl_cls) {
        g_ks_seclevel = AIBinder_new(ks_sl_cls, NULL);
        if (g_ks_seclevel && mark_vintf) mark_vintf(g_ks_seclevel);
    }
    AIBinder_Class *ks_op_cls = AIBinder_Class_define(
        "android.system.keystore2.IKeystoreOperation",
        dummy_onCreate, dummy_onDestroy, ks_op_onTransact);
    if (ks_op_cls) {
        g_ks_op = AIBinder_new(ks_op_cls, NULL);
        if (g_ks_op && mark_vintf) mark_vintf(g_ks_op);
    }
    g_vold_listener_cls = AIBinder_Class_define(
        "android.os.IVoldListener",
        dummy_onCreate, dummy_onDestroy, stub_onTransact);
    AIBinder_Class *dns_u_cls = AIBinder_Class_define(
        "android.net.resolv.unstable.descriptor.IDnsResolverUnstable",
        dummy_onCreate, dummy_onDestroy, stub_onTransact);
    if (dns_u_cls) {
        g_dns_unstable = AIBinder_new(dns_u_cls, NULL);
    }
    size_t count = sizeof(kStubs) / sizeof(kStubs[0]);
    for (size_t i = 0; i < count; i++) {
        if (skip_camera_stub && strcmp(kStubs[i].name, "media.camera") == 0) {
            fprintf(stderr, "[oneos-stub] skipping media.camera (--no-camera-stub)\n");
            continue;
        }
        if (skip_audio_stub &&
            (strcmp(kStubs[i].name, "media.audio_flinger") == 0 ||
             strcmp(kStubs[i].name, "media.audio_policy") == 0)) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-audio-stub)\n", kStubs[i].name);
            continue;
        }
        AIBinder_Class_onTransact fn = kStubs[i].is_apex ? apex_onTransact : stub_onTransact;
        if (strcmp(kStubs[i].name, "android.system.keystore2.IKeystoreService/default") == 0) {
            fn = keystore_onTransact;
        } else if (strcmp(kStubs[i].name, "vold") == 0) {
            fn = vold_onTransact;
        } else if (strcmp(kStubs[i].name, "netd") == 0) {
            fn = netd_onTransact;
        } else if (strcmp(kStubs[i].name, "dnsresolver") == 0) {
            fn = dnsresolver_onTransact;
        }
        AIBinder_Class *cls = AIBinder_Class_define(kStubs[i].desc, dummy_onCreate, dummy_onDestroy, fn);
        if (!cls) continue;
        AIBinder *svc = AIBinder_new(cls, NULL);
        if (!svc) continue;
        if (kStubs[i].vintf && mark_vintf) mark_vintf(svc);
        binder_status_t st = add_service(svc, kStubs[i].name);
        fprintf(stderr, "[oneos-stub] %s -> status=%d\n", kStubs[i].name, (int)st);
    }
    fflush(stderr);
    join_pool();
    return 0;
}
