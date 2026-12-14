/*
 * oneos-headless-composer3 — Minimal, zero-hardware-touch AIDL IComposer3 (V1)
 * service for Phase 1 isolated VirtualDisplay / SurfaceFlinger testing.
 *
 * - Registers `android.hardware.graphics.composer3.IComposer/default` ONLY inside
 *   the container's isolated binderfs servicemanager.
 * - NEVER opens /dev/dri/card0 or touches host HyperOS 3 display hardware.
 * - Reports a virtual 1080x2392@60Hz internal display so AOSP 16 SurfaceFlinger
 *   completes initialization with full Mali-G57 SkiaGL RenderEngine.
 */

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DESC_COMPOSER  "android.hardware.graphics.composer3.IComposer"
#define DESC_CLIENT    "android.hardware.graphics.composer3.IComposerClient"
#define DESC_CALLBACK  "android.hardware.graphics.composer3.IComposerCallback"
#define SERVICE_NAME   "android.hardware.graphics.composer3.IComposer/default"

#define TX_GET_INTERFACE_VERSION 0x00ffffffU
#define TX_GET_INTERFACE_HASH    0x00fffffeU

/* Dynamic symbols from device's /system/lib64/libbinder_ndk.so */
typedef binder_status_t (*fn_add_service)(AIBinder *binder, const char *instance);
typedef void (*fn_start_pool)(void);
typedef void (*fn_join_pool)(void);
typedef void (*fn_mark_vintf)(AIBinder *binder);

static fn_add_service p_add_service = NULL;
static fn_start_pool  p_start_pool  = NULL;
static fn_join_pool   p_join_pool   = NULL;
static fn_mark_vintf  p_mark_vintf  = NULL;

static AIBinder_Class *g_composer_class = NULL;
static AIBinder_Class *g_client_class   = NULL;
static AIBinder_Class *g_callback_class = NULL;
static int64_t g_next_layer_id = 1;

static void write_no_exception(AParcel *out) {
    AParcel_writeInt32(out, 0); /* EX_NONE */
}

static void write_service_specific_error(AParcel *out, int32_t err, const char *msg) {
    AParcel_writeInt32(out, -8); /* EX_SERVICE_SPECIFIC */
    AParcel_writeString(out, msg, (int32_t)strlen(msg));
    AParcel_writeInt32(out, 0);  /* empty stack trace header */
    AParcel_writeInt32(out, err);
}

static void send_hotplug_sync(AIBinder *cb) {
    if (!cb) return;
    bool ok = AIBinder_associateClass(cb, g_callback_class);
    fprintf(stderr, "[oneos-hc3] associateClass(IComposerCallback)=%d\n", (int)ok);
    AParcel *in = NULL;
    AParcel *out = NULL;
    binder_status_t st = AIBinder_prepareTransaction(cb, &in);
    if (st == STATUS_OK && in) {
        /* IComposerCallback::onHotplug(long display, boolean connected) -> tx 1 */
        AParcel_writeInt64(in, 0);    /* display = 0 */
        AParcel_writeBool(in, true);  /* connected = true */
        st = AIBinder_transact(cb, FIRST_CALL_TRANSACTION + 0, &in, &out, 0);
        fprintf(stderr, "[oneos-hc3] onHotplug(0, true) transact status=%d\n", (int)st);
        if (out) AParcel_delete(out);
    } else {
        fprintf(stderr, "[oneos-hc3] prepareTransaction(onHotplug) failed=%d\n", (int)st);
    }
}

static void *dummy_onCreate(void *args) { return args; }
static void dummy_onDestroy(void *userData) { (void)userData; }
static binder_status_t dummy_onTransact(
    AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TRANSACTION;
}

static binder_status_t client_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    if (code == TX_GET_INTERFACE_VERSION) {
        write_no_exception(out);
        AParcel_writeInt32(out, 1); /* Composer3 V1 */
        return STATUS_OK;
    }
    if (code == TX_GET_INTERFACE_HASH) {
        const char *hash = "6e0e98f955d0bf3e7502a30fac0465e56cc98e75";
        write_no_exception(out);
        AParcel_writeString(out, hash, (int32_t)strlen(hash));
        return STATUS_OK;
    }

    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    switch (method) {
        case 1: { /* createLayer(long display, int bufferSlotCount) -> long */
            int64_t id = __sync_fetch_and_add(&g_next_layer_id, 1);
            write_no_exception(out);
            AParcel_writeInt64(out, id);
            return STATUS_OK;
        }
        case 3:  /* destroyLayer */
        case 4:  /* destroyVirtualDisplay */
        case 28: /* setActiveConfig */
        case 30: /* setBootDisplayConfig */
        case 31: /* clearBootDisplayConfig */
        case 33: /* setAutoLowLatencyMode */
        case 34: /* setClientTargetSlotCount */
        case 35: /* setColorMode */
        case 36: /* setContentType */
        case 37: /* setDisplayedContentSamplingEnabled */
        case 38: /* setPowerMode */
        case 39: /* setReadbackBuffer */
        case 40: /* setVsyncEnabled */
        case 41: /* setIdleTimerEnabled */
        case 45: /* setRefreshRateChangedCallbackDebugEnabled */
            write_no_exception(out);
            return STATUS_OK;

        case 5: { /* executeCommands(DisplayCommand[]) -> CommandResultPayload[] */
            write_no_exception(out);
            /* Return 1 CommandResultPayload: presentOrValidateResult { display=0, result=Presented(1) } */
            AParcel_writeInt32(out, 1); /* array len = 1 */
            AParcel_writeInt32(out, 1); /* non-null CommandResultPayload */
            AParcel_writeInt32(out, 5); /* union tag = presentOrValidateResult (5) */
            AParcel_writeInt32(out, 1); /* non-null PresentOrValidate parcelable */
            int32_t pv_start = AParcel_getDataPosition(out);
            AParcel_writeInt32(out, 0);
            AParcel_writeInt64(out, 0); /* display = 0 */
            AParcel_writeInt32(out, 1); /* Result::Presented = 1 */
            int32_t pv_end = AParcel_getDataPosition(out);
            AParcel_setDataPosition(out, pv_start);
            AParcel_writeInt32(out, pv_end - pv_start);
            AParcel_setDataPosition(out, pv_end);
            return STATUS_OK;
        }
        case 6:  /* getActiveConfig -> int */
        case 32: /* getPreferredBootDisplayConfig -> int */
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;

        case 7: { /* getColorModes -> ColorMode[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            AParcel_writeInt32(out, 0); /* ColorMode::NATIVE */
            return STATUS_OK;
        }
        case 9: { /* getDisplayAttribute(long display, int config, DisplayAttribute attr) -> int */
            int64_t disp = 0;
            int32_t cfg = 0, attr = 0;
            AParcel_readInt64(in, &disp);
            AParcel_readInt32(in, &cfg);
            AParcel_readInt32(in, &attr);
            int32_t val = 0;
            switch (attr) {
                case 1: val = 1080; break;      /* WIDTH */
                case 2: val = 2392; break;      /* HEIGHT */
                case 3: val = 16666666; break;  /* VSYNC_PERIOD (60 Hz) */
                case 4: val = 450000; break;    /* DPI_X (450 * 1000) */
                case 5: val = 450000; break;    /* DPI_Y (450 * 1000) */
                case 6: val = 0; break;         /* CONFIG_GROUP */
                default:
                    write_service_specific_error(out, 4 /* EX_BAD_PARAMETER */, "bad attr");
                    return STATUS_OK;
            }
            write_no_exception(out);
            AParcel_writeInt32(out, val);
            return STATUS_OK;
        }
        case 10: /* getDisplayCapabilities -> DisplayCapability[] */
        case 21: /* getPerFrameMetadataKeys -> PerFrameMetadataKey[] */
        case 25: /* getSupportedContentTypes -> ContentType[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 0); /* empty array */
            return STATUS_OK;

        case 11: { /* getDisplayConfigs -> int[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            AParcel_writeInt32(out, 0); /* config 0 */
            return STATUS_OK;
        }
        case 12: /* getDisplayConnectionType -> DisplayConnectionType::INTERNAL (0) */
        case 18: /* getDisplayPhysicalOrientation -> Transform::NONE (0) */
            write_no_exception(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;

        case 13: /* getDisplayIdentificationData -> EX_UNSUPPORTED (8) */
            write_service_specific_error(out, 8, "unsupported");
            return STATUS_OK;

        case 14: { /* getDisplayName -> String */
            const char *name = "OneOS-Virtual";
            write_no_exception(out);
            AParcel_writeString(out, name, (int32_t)strlen(name));
            return STATUS_OK;
        }
        case 15: /* getDisplayVsyncPeriod -> int */
            write_no_exception(out);
            AParcel_writeInt32(out, 16666666);
            return STATUS_OK;

        case 19: { /* getHdrCapabilities -> HdrCapabilities parcelable */
            write_no_exception(out);
            AParcel_writeInt32(out, 1); /* non-null parcelable */
            int32_t start_pos = AParcel_getDataPosition(out);
            AParcel_writeInt32(out, 0); /* placeholder size */
            AParcel_writeInt32(out, 0); /* types[] len = 0 */
            AParcel_writeFloat(out, 0.0f); /* maxLuminance */
            AParcel_writeFloat(out, 0.0f); /* maxAverageLuminance */
            AParcel_writeFloat(out, 0.0f); /* minLuminance */
            int32_t end_pos = AParcel_getDataPosition(out);
            AParcel_setDataPosition(out, start_pos);
            AParcel_writeInt32(out, end_pos - start_pos);
            AParcel_setDataPosition(out, end_pos);
            return STATUS_OK;
        }
        case 20: /* getMaxVirtualDisplayCount -> int */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            return STATUS_OK;

        case 24: { /* getRenderIntents -> RenderIntent[] */
            write_no_exception(out);
            AParcel_writeInt32(out, 1);
            AParcel_writeInt32(out, 0); /* RenderIntent::COLORIMETRIC */
            return STATUS_OK;
        }
        case 26: /* getDisplayDecorationSupport -> @nullable (null) */
            write_no_exception(out);
            AParcel_writeInt32(out, 0); /* null parcelable */
            return STATUS_OK;

        case 27: { /* registerCallback(IComposerCallback) */
            AIBinder *cb = NULL;
            AParcel_readStrongBinder(in, &cb);
            fprintf(stderr, "[oneos-hc3] registerCallback(cb=%p)\n", (void *)cb);
            if (cb) {
                /* AOSP HWC3 spec requires synchronous initial onHotplug before returning */
                send_hotplug_sync(cb);
                AIBinder_decStrong(cb);
            }
            write_no_exception(out);
            return STATUS_OK;
        }
        default:
            fprintf(stderr, "[oneos-hc3] IComposerClient unhandled method=%d -> EX_UNSUPPORTED\n", method);
            write_service_specific_error(out, 8 /* EX_UNSUPPORTED */, "unsupported");
            return STATUS_OK;
    }
}

static binder_status_t composer_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    if (code == TX_GET_INTERFACE_VERSION) {
        write_no_exception(out);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == TX_GET_INTERFACE_HASH) {
        const char *hash = "6e0e98f955d0bf3e7502a30fac0465e56cc98e75";
        write_no_exception(out);
        AParcel_writeString(out, hash, (int32_t)strlen(hash));
        return STATUS_OK;
    }

    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 1) { /* createClient() -> IComposerClient */
        AIBinder *client = AIBinder_new(g_client_class, NULL);
        if (p_mark_vintf && client) p_mark_vintf(client);
        fprintf(stderr, "[oneos-hc3] createClient() -> %p\n", (void *)client);
        write_no_exception(out);
        AParcel_writeStrongBinder(out, client);
        if (client) AIBinder_decStrong(client);
        return STATUS_OK;
    }
    if (method == 2) { /* getCapabilities() -> Capability[] */
        fprintf(stderr, "[oneos-hc3] getCapabilities()\n");
        write_no_exception(out);
        AParcel_writeInt32(out, 0); /* empty */
        return STATUS_OK;
    }
    fprintf(stderr, "[oneos-hc3] IComposer unhandled method=%d\n", method);
    return STATUS_UNKNOWN_TRANSACTION;
}

int main(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) {
        fprintf(stderr, "[oneos-hc3] FATAL: dlopen(libbinder_ndk.so): %s\n", dlerror());
        return 1;
    }
    p_add_service = (fn_add_service)dlsym(h, "AServiceManager_addService");
    p_start_pool  = (fn_start_pool)dlsym(h, "ABinderProcess_startThreadPool");
    p_join_pool   = (fn_join_pool)dlsym(h, "ABinderProcess_joinThreadPool");
    p_mark_vintf  = (fn_mark_vintf)dlsym(h, "AIBinder_markVintfStability");
    if (!p_add_service || !p_start_pool || !p_join_pool) {
        fprintf(stderr, "[oneos-hc3] FATAL: missing libbinder_ndk symbols\n");
        return 2;
    }

    g_composer_class = AIBinder_Class_define(DESC_COMPOSER, dummy_onCreate, dummy_onDestroy, composer_onTransact);
    g_client_class   = AIBinder_Class_define(DESC_CLIENT,   dummy_onCreate, dummy_onDestroy, client_onTransact);
    g_callback_class = AIBinder_Class_define(DESC_CALLBACK, dummy_onCreate, dummy_onDestroy, dummy_onTransact);
    if (!g_composer_class || !g_client_class || !g_callback_class) {
        fprintf(stderr, "[oneos-hc3] FATAL: AIBinder_Class_define failed\n");
        return 3;
    }

    AIBinder *svc = AIBinder_new(g_composer_class, NULL);
    if (!svc) {
        fprintf(stderr, "[oneos-hc3] FATAL: AIBinder_new failed\n");
        return 4;
    }
    if (p_mark_vintf) p_mark_vintf(svc);

    p_start_pool();
    binder_status_t st = p_add_service(svc, SERVICE_NAME);
    fprintf(stderr, "[oneos-hc3] addService(%s) status=%d\n", SERVICE_NAME, (int)st);
    if (st != STATUS_OK) {
        AIBinder_decStrong(svc);
        return 5;
    }
    p_join_pool();
    AIBinder_decStrong(svc);
    return 0;
}
