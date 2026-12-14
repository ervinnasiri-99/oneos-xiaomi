/*
 * oneos-apex-stub — Minimal read-only `apexservice` (android.apex.IApexService)
 * stub for Phase 1 isolated AOSP 16 container.
 *
 * - Registers `apexservice` ONLY in the container's isolated binderfs servicemanager.
 * - Never touches host apexd or /data/apex.
 * - Returns empty ApexInfo[] lists so SystemServer.startBootstrapServices() proceeds
 *   past ApexManager without blocking on host apexd.
 */

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define DESC_APEX     "android.apex.IApexService"
#define DESC_MEMTRACK "android.hardware.memtrack.IMemtrack"

typedef binder_status_t (*fn_add_service)(AIBinder *binder, const char *instance);
typedef void (*fn_start_pool)(void);
typedef void (*fn_join_pool)(void);
typedef void (*fn_mark_vintf)(AIBinder *binder);

static void *dummy_onCreate(void *args) { return args; }
static void dummy_onDestroy(void *userData) { (void)userData; }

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
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    fprintf(stderr, "[oneos-stub] method=%d -> empty OK\n", method);
    fflush(stderr);
    /* Write EX_NONE (0) followed by 0 (empty array / null / false / 0) */
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

int main(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return 1;
    fn_add_service add_service = (fn_add_service)dlsym(h, "AServiceManager_addService");
    fn_start_pool start_pool   = (fn_start_pool)dlsym(h, "ABinderProcess_startThreadPool");
    fn_join_pool join_pool     = (fn_join_pool)dlsym(h, "ABinderProcess_joinThreadPool");
    fn_mark_vintf mark_vintf   = (fn_mark_vintf)dlsym(h, "AIBinder_markVintfStability");
    if (!add_service || !start_pool || !join_pool) return 2;

    AIBinder_Class *apex_cls = AIBinder_Class_define(DESC_APEX, dummy_onCreate, dummy_onDestroy, stub_onTransact);
    AIBinder_Class *mem_cls  = AIBinder_Class_define(DESC_MEMTRACK, dummy_onCreate, dummy_onDestroy, stub_onTransact);
    if (!apex_cls || !mem_cls) return 3;

    AIBinder *apex_svc = AIBinder_new(apex_cls, NULL);
    AIBinder *mem_svc  = AIBinder_new(mem_cls, NULL);
    if (!apex_svc || !mem_svc) return 4;
    if (mark_vintf) mark_vintf(mem_svc);

    start_pool();
    binder_status_t st1 = add_service(apex_svc, "apexservice");
    binder_status_t st2 = add_service(mem_svc, "android.hardware.memtrack.IMemtrack/default");
    fprintf(stderr, "[oneos-stub] addService apex=%d memtrack=%d\n", (int)st1, (int)st2);
    fflush(stderr);
    if (st1 != STATUS_OK) return 5;
    join_pool();
    AIBinder_decStrong(apex_svc);
    AIBinder_decStrong(mem_svc);
    return 0;
}
