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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

        char active_dir[192];
        snprintf(active_dir, sizeof(active_dir), "/apex/%s", mod);
        struct stat st;
        if (stat(active_dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        strncpy(out[n].name, mod, sizeof(out[n].name) - 1);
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

static void write_key_metadata(AParcel *out) {
    AParcel_writeInt32(out, 1); /* non-null KeyMetadata */
    int32_t meta_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    /* KeyDescriptor key */
    AParcel_writeInt32(out, 1); /* non-null */
    int32_t kd_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0); /* domain = APP */
    AParcel_writeInt64(out, -1); /* nspace */
    AParcel_writeString(out, "oneos", 5); /* alias */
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
        *out_buf = NULL;
        return true;
    }
    bb->buf = (int8_t *)malloc((size_t)(len > 0 ? len : 1));
    bb->len = len;
    *out_buf = bb->buf;
    return bb->buf != NULL;
}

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
    if (code == 2) { /* update -> null byte[] */
        AParcel_writeInt32(out, -1);
    } else if (code == 3) { /* finish(byte[] input, byte[] sig) -> lossless round-trip */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len >= 16) {
            bool is_dec = true;
            for (int32_t i = bb.len - 16; i < bb.len; i++) {
                if ((uint8_t)bb.buf[i] != 0xA5) { is_dec = false; break; }
            }
            if (is_dec) {
                AParcel_writeByteArray(out, bb.buf, bb.len - 16);
                free(bb.buf);
                return STATUS_OK;
            }
        }
        int32_t in_len = (bb.buf && bb.len > 0) ? bb.len : 0;
        int8_t *enc = (int8_t *)malloc((size_t)(in_len + 16));
        if (enc) {
            if (in_len > 0) memcpy(enc, bb.buf, (size_t)in_len);
            memset(enc + in_len, 0xA5, 16);
            AParcel_writeByteArray(out, enc, in_len + 16);
            free(enc);
        } else {
            AParcel_writeInt32(out, -1);
        }
        free(bb.buf);
    }
    return STATUS_OK;
}

static binder_status_t ks_seclevel_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b; (void)in;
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
    if (code == 1 && g_ks_op != NULL) { /* createOperation -> CreateOperationResponse */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* non-null CreateOperationResponse */
        int32_t r_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_op);
        AParcel_writeInt32(out, 0); /* operationChallenge = null */
        /* KeyParameters parameters (with 12-byte GCM NONCE tag 0x900003e9) */
        AParcel_writeInt32(out, 1); /* non-null KeyParameters */
        int32_t kp_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1); /* array len = 1 */
        AParcel_writeInt32(out, 1); /* non-null KeyParameter */
        int32_t p_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, (int32_t)0x900003e9U); /* Tag::NONCE */
        /* KeyParameterValue union: non-null(1), tag=14 (blob), byte[12] */
        AParcel_writeInt32(out, 1);
        AParcel_writeInt32(out, 14);
        static const int8_t iv12[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
        AParcel_writeByteArray(out, iv12, 12);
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
    if (code == 2 || code == 3 || code == 4) { /* generateKey / importKey / importWrappedKey -> KeyMetadata */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        write_key_metadata(out);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t keystore_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b; (void)in;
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
    if (code == 2 && g_ks_seclevel != NULL) { /* getKeyEntry -> KeyEntryResponse */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* non-null KeyEntryResponse */
        int32_t e_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_seclevel);
        write_key_metadata(out);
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
    { "android.hardware.biometrics.fingerprint.IFingerprint/default", "android.hardware.biometrics.fingerprint.IFingerprint", true, false },
    { "android.hardware.biometrics.face.IFace/default", "android.hardware.biometrics.face.IFace", true, false },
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

int main(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return 1;
    fn_add_service add_service = (fn_add_service)dlsym(h, "AServiceManager_addService");
    fn_start_pool start_pool   = (fn_start_pool)dlsym(h, "ABinderProcess_startThreadPool");
    fn_join_pool join_pool     = (fn_join_pool)dlsym(h, "ABinderProcess_joinThreadPool");
    fn_mark_vintf mark_vintf   = (fn_mark_vintf)dlsym(h, "AIBinder_markVintfStability");
    if (!add_service || !start_pool || !join_pool) return 2;

    start_pool();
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
    size_t count = sizeof(kStubs) / sizeof(kStubs[0]);
    for (size_t i = 0; i < count; i++) {
        AIBinder_Class_onTransact fn = kStubs[i].is_apex ? apex_onTransact : stub_onTransact;
        if (strcmp(kStubs[i].name, "android.system.keystore2.IKeystoreService/default") == 0) {
            fn = keystore_onTransact;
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
