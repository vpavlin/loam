// logos_storage_ffi.c — JNI glue between the Loam app's storage service (xyz.vpavlin.loam.storage.
// StorageNative, or Backpack's RN module) and libstorage v0.6 (logos-storage-nim v0.6.0, nim-ffi).
//
// libstorage v0.6 is asynchronous: every storage_ctx_* call encodes its arguments, queues them for
// the library's worker thread and returns; the answer arrives on a reply callback. The Kotlin side
// expects blocking calls, so each wrapper waits on a pthread condition for the terminal reply, the
// same pattern as before v0.6 and as the Basecamp storage_module (syncCall).
//
// Every wrapper returns a JSON jstring: {"ok":true,"msg":"..."} or {"ok":false,"err":"..."}.
// storageNew returns the context pointer as a jlong (0 = failure). Fetch-only surface (phones fetch,
// desktops and hubs replicate: ADR 0017).
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include "libstorage.h"

// The Java class these functions belong to is set at compile time, so the same glue serves Backpack's
// RN module (default) and the Loam app's storage service (-DJNI_CLASS_PREFIX=Java_xyz_vpavlin_loam_storage_StorageNative_).
#ifndef JNI_CLASS_PREFIX
#define JNI_CLASS_PREFIX Java_xyz_vpavlin_scalastorage_LogosStorageModule_
#endif
#define JNIFN_(p, n) p##n
#define JNIFN__(p, n) JNIFN_(p, n)
#define JNIFN(n) JNIFN__(JNI_CLASS_PREFIX, n)

#ifndef NIMFFI_RET_STALE_WARN
#define NIMFFI_RET_STALE_WARN 3
#endif

#define RESP_TIMEOUT_MS 600000  // 10 min: a slow start/fetch must finish, not be retried
#define SHORT_TIMEOUT_MS 30000  // connect/cancel/delete: one bad peer must not block the caller (audit BP-12/16)
#define OOM_JSON "{\"ok\":false,\"err\":\"out of memory\"}"

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int done;
    int ret;
    char *msg;        // the reply (CID, SPR, JSON, "true"/"false") or the error text
    StorageCtx *ctx;  // storage_ctx_create's answer
    int abandoned;    // the caller timed out and returned; the late callback frees the Resp
} Resp;

static Resp *resp_alloc(void) {
    Resp *r = (Resp *)calloc(1, sizeof(Resp));
    if (!r) return NULL;
    pthread_mutex_init(&r->mutex, NULL);
    pthread_cond_init(&r->cond, NULL);
    r->ret = -1;
    return r;
}

static void resp_free(Resp *r) {
    if (!r) return;
    if (r->msg) free(r->msg);
    pthread_cond_destroy(&r->cond);
    pthread_mutex_destroy(&r->mutex);
    free(r);
}

// Record a terminal answer (copying the text: the binding's strings live only during the callback).
// Returns 0 when the caller has gone (and the Resp was freed here).
static int resp_complete(Resp *r, int ret, const char *text, StorageCtx *ctx) {
    pthread_mutex_lock(&r->mutex);
    if (r->abandoned) {               // nobody waits any more: we own it now (no use-after-free)
        pthread_mutex_unlock(&r->mutex);
        resp_free(r);
        return 0;
    }
    if (r->msg) { free(r->msg); r->msg = NULL; }
    if (text) r->msg = strdup(text);
    r->ctx = ctx;
    r->ret = ret;
    r->done = 1;
    pthread_cond_signal(&r->cond);
    pthread_mutex_unlock(&r->mutex);
    return 1;
}

// StorageStrReplyFn. RET_OK carries `reply` (may be NULL for an empty answer); RET_ERR carries
// `errMsg`. NIMFFI_RET_STALE_WARN is a 5 s "still running" ping: not terminal, ignored.
static void str_reply(int errCode, const char *const *reply, const char *errMsg, void *userData) {
    Resp *r = (Resp *)userData;
    if (!r || errCode == NIMFFI_RET_STALE_WARN) return;
    const char *text = errCode == RET_OK ? (reply && *reply ? *reply : "") : (errMsg ? errMsg : "error");
    resp_complete(r, errCode == RET_OK ? RET_OK : RET_ERR, text, NULL);
}

// StorageCreateFn.
static void create_reply(int errCode, StorageCtx *ctx, const char *errMsg, void *userData) {
    Resp *r = (Resp *)userData;
    if (!r || errCode == NIMFFI_RET_STALE_WARN) return;
    if (!resp_complete(r, errCode == RET_OK ? RET_OK : RET_ERR, errCode == RET_OK ? "" : (errMsg ? errMsg : "create failed"), ctx)) {
        // the caller gave up: a context nobody will use must not leak a node
        if (errCode == RET_OK && ctx) storage_ctx_destroy(ctx);
    }
}

// Block until the terminal callback fires or the timeout elapses.
static void resp_wait_ms(Resp *r, long ms) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += ms / 1000;
    deadline.tv_nsec += (ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec += 1; deadline.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&r->mutex);
    while (!r->done) {
        if (pthread_cond_timedwait(&r->cond, &r->mutex, &deadline) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&r->mutex);
}

// {"ok":bool,...} JSON with the payload escaped (messages can hold quotes and newlines).
static jstring resp_to_json(JNIEnv *env, Resp *r) {
    const char *payload = r && r->msg ? r->msg : "";
    int ok = r && r->ret == RET_OK;
    size_t plen = strlen(payload);
    if (plen > (SIZE_MAX - 32) / 2) return (*env)->NewStringUTF(env, OOM_JSON);   // overflow guard (BP-16)
    char *buf = (char *)malloc(plen * 2 + 32);
    if (!buf) return (*env)->NewStringUTF(env, OOM_JSON);
    size_t o = 0;
    const char *key = ok ? "\"ok\":true,\"msg\":\"" : "\"ok\":false,\"err\":\"";
    buf[o++] = '{';
    memcpy(buf + o, key, strlen(key)); o += strlen(key);
    for (size_t i = 0; i < plen; i++) {
        unsigned char c = (unsigned char)payload[i];
        if (c == '"' || c == '\\') { buf[o++] = '\\'; buf[o++] = c; }
        else if (c == '\n') { buf[o++] = '\\'; buf[o++] = 'n'; }
        else if (c == '\r') { buf[o++] = '\\'; buf[o++] = 'r'; }
        else if (c == '\t') { buf[o++] = '\\'; buf[o++] = 't'; }
        else if (c < 0x20) { /* drop other control chars */ }
        else buf[o++] = c;
    }
    buf[o++] = '"'; buf[o++] = '}'; buf[o] = '\0';
    jstring js = (*env)->NewStringUTF(env, buf);
    free(buf);
    return js;
}

// Wait (if the call was accepted) and turn the Resp into JSON. A timed-out Resp stays alive for the
// late callback, which frees it (resp_complete).
static jstring call_finish(JNIEnv *env, Resp *r, int accepted, long timeoutMs) {
    if (accepted == RET_OK) resp_wait_ms(r, timeoutMs);
    pthread_mutex_lock(&r->mutex);
    if (accepted != RET_OK && !r->done) {
        // Not accepted: the binding has already called back with the error (README "Call model"),
        // or it never will; either way nothing is pending.
        r->ret = RET_ERR; r->done = 1;
        if (!r->msg) r->msg = strdup("call not accepted");
    }
    if (!r->done) {
        r->abandoned = 1;
        pthread_mutex_unlock(&r->mutex);
        return (*env)->NewStringUTF(env, "{\"ok\":false,\"err\":\"timeout\"}");
    }
    pthread_mutex_unlock(&r->mutex);
    jstring js = resp_to_json(env, r);
    resp_free(r);
    return js;
}

#define CTX(c) ((const StorageCtx *)(intptr_t)(c))

// ── JNI exports ──

// v0.6 (nim-ffi) initialises the Nim runtime itself on the first storage_ctx_create.
JNIEXPORT void JNICALL
JNIFN(storageSetup)(JNIEnv *env, jobject thiz) { (void)env; (void)thiz; }

JNIEXPORT jlong JNICALL
JNIFN(storageNew)(JNIEnv *env, jobject thiz, jstring cfgJson) {
    (void)thiz;
    const char *cfg = (*env)->GetStringUTFChars(env, cfgJson, NULL);
    if (!cfg) return 0L;
    Resp *r = resp_alloc();
    if (!r) { (*env)->ReleaseStringUTFChars(env, cfgJson, cfg); return 0L; }
    int accepted = storage_ctx_create(cfg, create_reply, r);
    (*env)->ReleaseStringUTFChars(env, cfgJson, cfg);
    if (accepted == RET_OK) resp_wait_ms(r, RESP_TIMEOUT_MS);
    pthread_mutex_lock(&r->mutex);
    StorageCtx *ctx = (r->done && r->ret == RET_OK) ? r->ctx : NULL;
    int pending = accepted == RET_OK && !r->done;
    if (pending) r->abandoned = 1;   // the callback will still come: it frees r and the context
    pthread_mutex_unlock(&r->mutex);
    if (!pending) resp_free(r);
    return (jlong)(intptr_t)ctx;
}

JNIEXPORT jstring JNICALL
JNIFN(storageVersion)(JNIEnv *env, jobject thiz, jlong ctx) {
    (void)thiz; (void)ctx;
    const char *v = storage_version();   // thread-local buffer: copy it now
    return (*env)->NewStringUTF(env, v ? v : "");
}

#define DEFINE_CTX_CALL(NAME, FFI, TIMEOUT)                                                      \
JNIEXPORT jstring JNICALL                                                                        \
JNIFN(NAME)(JNIEnv *env, jobject thiz, jlong ctx) {                                              \
    (void)thiz;                                                                                  \
    Resp *r = resp_alloc();                                                                      \
    if (!r) return (*env)->NewStringUTF(env, OOM_JSON);                                          \
    int accepted = FFI(CTX(ctx), str_reply, r);                                                  \
    return call_finish(env, r, accepted, TIMEOUT);                                               \
}
DEFINE_CTX_CALL(storageStart, storage_ctx_start, RESP_TIMEOUT_MS)
DEFINE_CTX_CALL(storageStop,  storage_ctx_stop,  RESP_TIMEOUT_MS)
DEFINE_CTX_CALL(storageSpr,   storage_ctx_spr,   SHORT_TIMEOUT_MS)
DEFINE_CTX_CALL(storageDebug, storage_ctx_debug, SHORT_TIMEOUT_MS)
// Close every peer connection (after a network change the old ones look open until TCP gives up).
DEFINE_CTX_CALL(storageDisconnectAll, storage_ctx_disconnect_all, SHORT_TIMEOUT_MS)

// v0.6 has no separate close: storage_ctx_destroy closes the node. Kept so callers need no change.
JNIEXPORT jstring JNICALL
JNIFN(storageClose)(JNIEnv *env, jobject thiz, jlong ctx) {
    (void)thiz; (void)ctx;
    return (*env)->NewStringUTF(env, "{\"ok\":true,\"msg\":\"\"}");
}

// Synchronous: when it returns RET_OK no callback fires again. Call after storageStop's reply.
JNIEXPORT jstring JNICALL
JNIFN(storageDestroy)(JNIEnv *env, jobject thiz, jlong ctx) {
    (void)thiz;
    int ret = storage_ctx_destroy((StorageCtx *)(intptr_t)ctx);
    return (*env)->NewStringUTF(env, ret == RET_OK ? "{\"ok\":true,\"msg\":\"\"}"
                                                   : "{\"ok\":false,\"err\":\"destroy failed\"}");
}

#define DEFINE_CID_CALL(NAME, FFI, TIMEOUT)                                                      \
JNIEXPORT jstring JNICALL                                                                        \
JNIFN(NAME)(JNIEnv *env, jobject thiz, jlong ctx, jstring cidStr) {                              \
    (void)thiz;                                                                                  \
    const char *cid = (*env)->GetStringUTFChars(env, cidStr, NULL);                              \
    if (!cid) return (*env)->NewStringUTF(env, OOM_JSON);                                        \
    Resp *r = resp_alloc();                                                                      \
    if (!r) { (*env)->ReleaseStringUTFChars(env, cidStr, cid); return (*env)->NewStringUTF(env, OOM_JSON); } \
    int accepted = FFI(CTX(ctx), cid, str_reply, r);                                             \
    (*env)->ReleaseStringUTFChars(env, cidStr, cid);                                             \
    return call_finish(env, r, accepted, TIMEOUT);                                               \
}
DEFINE_CID_CALL(storageExists, storage_ctx_exists, SHORT_TIMEOUT_MS)
// Cancel a running download of `cid` (its stream then returns with an error, and the network
// download stops), and drop a CID's blocks from the local store.
DEFINE_CID_CALL(storageDownloadCancel, storage_ctx_download_cancel, SHORT_TIMEOUT_MS)
DEFINE_CID_CALL(storageDelete, storage_ctx_delete, SHORT_TIMEOUT_MS)

// fetch: isPrivate=false, advertise=false — a fetch-only client neither hides behind Mix nor
// advertises to the DHT.
#define DEFINE_FETCH_CALL(NAME, FFI, TIMEOUT)                                                    \
JNIEXPORT jstring JNICALL                                                                        \
JNIFN(NAME)(JNIEnv *env, jobject thiz, jlong ctx, jstring cidStr) {                              \
    (void)thiz;                                                                                  \
    const char *cid = (*env)->GetStringUTFChars(env, cidStr, NULL);                              \
    if (!cid) return (*env)->NewStringUTF(env, OOM_JSON);                                        \
    Resp *r = resp_alloc();                                                                      \
    if (!r) { (*env)->ReleaseStringUTFChars(env, cidStr, cid); return (*env)->NewStringUTF(env, OOM_JSON); } \
    int accepted = FFI(CTX(ctx), cid, false, false, str_reply, r);                               \
    (*env)->ReleaseStringUTFChars(env, cidStr, cid);                                             \
    return call_finish(env, r, accepted, TIMEOUT);                                               \
}
DEFINE_FETCH_CALL(storageFetch, storage_ctx_fetch, RESP_TIMEOUT_MS)
// Just the manifest (treeCid, datasetSize, …) without any data block: the caller checks the size
// before it lets a download start (audit R-5).
DEFINE_FETCH_CALL(storageDownloadManifest, storage_ctx_download_manifest, 120000)

JNIEXPORT jstring JNICALL
JNIFN(storageDownloadInit)(JNIEnv *env, jobject thiz,
        jlong ctx, jstring cidStr, jlong chunkSize, jboolean local) {
    (void)thiz;
    const char *cid = (*env)->GetStringUTFChars(env, cidStr, NULL);
    if (!cid) return (*env)->NewStringUTF(env, OOM_JSON);
    Resp *r = resp_alloc();
    if (!r) { (*env)->ReleaseStringUTFChars(env, cidStr, cid); return (*env)->NewStringUTF(env, OOM_JSON); }
    int accepted = storage_ctx_download_init(CTX(ctx), cid, (uint64_t)chunkSize, local ? true : false,
                                             false /* isPrivate */, false /* advertise */, str_reply, r);
    (*env)->ReleaseStringUTFChars(env, cidStr, cid);
    return call_finish(env, r, accepted, RESP_TIMEOUT_MS);
}

// Download a CID straight to a file on disk (the session made by download_init carries local/private).
JNIEXPORT jstring JNICALL
JNIFN(storageDownloadStream)(JNIEnv *env, jobject thiz,
        jlong ctx, jstring cidStr, jlong chunkSize, jboolean local, jstring filePathStr) {
    (void)thiz; (void)local;
    const char *cid = (*env)->GetStringUTFChars(env, cidStr, NULL);
    if (!cid) return (*env)->NewStringUTF(env, OOM_JSON);
    const char *path = (*env)->GetStringUTFChars(env, filePathStr, NULL);
    if (!path) { (*env)->ReleaseStringUTFChars(env, cidStr, cid); return (*env)->NewStringUTF(env, OOM_JSON); }
    Resp *r = resp_alloc();
    if (!r) {
        (*env)->ReleaseStringUTFChars(env, cidStr, cid); (*env)->ReleaseStringUTFChars(env, filePathStr, path);
        return (*env)->NewStringUTF(env, OOM_JSON);
    }
    int accepted = storage_ctx_download_stream(CTX(ctx), cid, (uint64_t)chunkSize, path, str_reply, r);
    (*env)->ReleaseStringUTFChars(env, cidStr, cid);
    (*env)->ReleaseStringUTFChars(env, filePathStr, path);
    return call_finish(env, r, accepted, RESP_TIMEOUT_MS);
}

// Connect to a peer by peerId + multiaddrs. At most 8 addresses; a 30 s wait (audit BP-12/16).
#define MAX_ADDRS 8
JNIEXPORT jstring JNICALL
JNIFN(storageConnect)(JNIEnv *env, jobject thiz,
        jlong ctx, jstring peerIdStr, jobjectArray addrs) {
    (void)thiz;
    const char *peerId = (*env)->GetStringUTFChars(env, peerIdStr, NULL);
    if (!peerId) return (*env)->NewStringUTF(env, OOM_JSON);
    jsize n = addrs ? (*env)->GetArrayLength(env, addrs) : 0;
    if (n > MAX_ADDRS) n = MAX_ADDRS;
    const char *caddrs[MAX_ADDRS] = { 0 };
    jstring jstrs[MAX_ADDRS] = { 0 };
    jsize got = 0;
    for (jsize i = 0; i < n; i++) {
        jstring js = (jstring)(*env)->GetObjectArrayElement(env, addrs, i);
        if (!js) continue;
        const char *c = (*env)->GetStringUTFChars(env, js, NULL);
        if (!c) { (*env)->DeleteLocalRef(env, js); continue; }
        jstrs[got] = js; caddrs[got] = c; got++;
    }
    jstring result;
    Resp *r = resp_alloc();
    if (!r) result = (*env)->NewStringUTF(env, OOM_JSON);
    else {
        StorageSeq_Str list = { caddrs, (size_t)got };
        int accepted = storage_ctx_connect(CTX(ctx), peerId, &list, str_reply, r);
        result = call_finish(env, r, accepted, SHORT_TIMEOUT_MS);
    }
    for (jsize i = 0; i < got; i++) {
        (*env)->ReleaseStringUTFChars(env, jstrs[i], caddrs[i]);
        (*env)->DeleteLocalRef(env, jstrs[i]);
    }
    (*env)->ReleaseStringUTFChars(env, peerIdStr, peerId);
    return result;
}
