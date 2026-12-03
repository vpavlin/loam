// JNI bridge: com.receiverandroid.LogosMessagingModule <-> liblogosdelivery v0.41.0.
//
// v0.41 changed the C ABI: every call now takes a CBOR-encoded request and answers
// asynchronously (from the library's FFI thread) with a CBOR reply. We use the
// generated typed helpers (logosdelivery_ctx_*, static inline in
// generated/logosdelivery.h, encoded/decoded with the bundled TinyCBOR) and turn
// each async reply back into the SYNCHRONOUS WakuResult/WakuPtr the Kotlin side
// has always received, so LogosMessagingModule.kt and the JS above it are unchanged.
//
// Handle: the jlong "wakuPtr" handed to Kotlin is the RAW library context (the
// `ptr` field of the LogosDeliveryCtx the create helper returns), exactly like the
// old logosdelivery_create_node return value. Each call wraps it in a stack
// LogosDeliveryCtx for the typed helpers.
//
// Events: the single logosdelivery_set_event_callback is gone; v0.41 has one
// listener per event name (logosdelivery_add_event_listener). wakuSetEventCallback
// registers the same C callback for every event name, which forwards the event's
// JSON verbatim to EventCallbackManager.execEventCallback — the same single
// "logosMessage" stream as before. Event payloads are JSON (not CBOR) and arrive
// as a (msg,len) byte run that is NOT NUL-terminated, so they are copied first.

#include "liblogosdelivery.h" // includes generated/logosdelivery.h (+ TinyCBOR via the prelude)
#include <android/log.h>
#include <jni.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define APPNAME "waku-jni"
#define LOGD(TAG) __android_log_print(ANDROID_LOG_DEBUG, APPNAME, TAG);
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "logos-node", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, APPNAME, __VA_ARGS__)

// Upper bounds on how long a JNI call waits for the library's reply. The old ABI
// answered synchronously; v0.41 answers from another thread, so a lost reply would
// otherwise block the RN native-module thread forever. Calls that carry their own
// timeout get it plus REPLY_GRACE_MS.
#define DEFAULT_REPLY_TIMEOUT_MS 120000
#define LIFECYCLE_REPLY_TIMEOUT_MS 300000
#define REPLY_GRACE_MS 30000

// Wire the node's chronicles output (stdout/stderr) into logcat (tag "logos-node").
static int _logos_logpipe[2];
static void *_logos_log_pump(void *arg) {
  (void)arg;
  char buf[2048];
  ssize_t n;
  while ((n = read(_logos_logpipe[0], buf, sizeof(buf) - 1)) > 0) {
    if (n > 0 && buf[n - 1] == '\n') n--;
    buf[n] = '\0';
    __android_log_write(ANDROID_LOG_INFO, "logos-node", buf);
  }
  return NULL;
}
static void logos_redirect_stdio_to_logcat(void) {
  static bool done = false;
  if (done) return; // setup() may be called more than once; don't leak pipes/threads
  done = true;
  setvbuf(stdout, 0, _IONBF, 0);
  setvbuf(stderr, 0, _IONBF, 0);
  if (pipe(_logos_logpipe) != 0) return;
  dup2(_logos_logpipe[1], STDOUT_FILENO);
  dup2(_logos_logpipe[1], STDERR_FILENO);
  pthread_t t;
  pthread_create(&t, NULL, _logos_log_pump, NULL);
  pthread_detach(t);
}

// ============================================================================
// Sync-over-async: a refcounted waiter shared by the JNI caller and the reply
// callback. refs starts at 2; whoever finishes last frees it, so a reply that
// arrives after the caller timed out never writes to freed memory.
// ============================================================================

typedef struct {
  pthread_mutex_t mtx;
  pthread_cond_t cond;
  int refs;
  bool done;
  bool error;
  char *message; // reply text (success) or error text
  void *ctx;     // raw context, create only
} waiter;

static waiter *waiter_new(void) {
  waiter *w = (waiter *)calloc(1, sizeof(waiter));
  if (w == NULL) return NULL;
  pthread_mutex_init(&w->mtx, NULL);
  pthread_cond_init(&w->cond, NULL);
  w->refs = 2;
  return w;
}

static void waiter_release(waiter *w) {
  pthread_mutex_lock(&w->mtx);
  int left = --w->refs;
  pthread_mutex_unlock(&w->mtx);
  if (left > 0) return;
  pthread_mutex_destroy(&w->mtx);
  pthread_cond_destroy(&w->cond);
  free(w->message);
  free(w);
}

// Called exactly once per call by the reply side (helpers guarantee one reply).
static void waiter_complete(waiter *w, bool error, const char *text, void *ctx) {
  pthread_mutex_lock(&w->mtx);
  bool abandoned = (w->refs < 2); // the JNI caller already timed out and left
  if (!w->done) {
    w->done = true;
    w->error = error;
    w->message = strdup(text != NULL ? text : "");
    w->ctx = ctx;
    pthread_cond_signal(&w->cond);
  }
  pthread_mutex_unlock(&w->mtx);
  if (abandoned) {
    LOGW("late reply after timeout (error=%d): %.200s", (int)error, text ? text : "");
  }
  waiter_release(w);
}

// Returns true if the reply arrived within timeout_ms.
static bool waiter_wait(waiter *w, int timeout_ms) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  pthread_mutex_lock(&w->mtx);
  int rc = 0;
  while (!w->done && rc != ETIMEDOUT) {
    rc = pthread_cond_timedwait(&w->cond, &w->mtx, &ts);
  }
  bool done = w->done;
  pthread_mutex_unlock(&w->mtx);
  return done;
}

// Generic reply for every LogosDelivery*ReplyFn (they all share this shape).
// Message text mirrors the old on_response: the raw reply on success ("on_response-ok"
// for an empty one), the raw error text on failure.
static void on_reply(int errCode, const char *const *reply, const char *errMsg, void *user_data) {
  waiter *w = (waiter *)user_data;
  if (errCode != RET_OK) {
    waiter_complete(w, true, (errMsg != NULL && errMsg[0] != '\0') ? errMsg : "function execution failed", NULL);
    return;
  }
  const char *text = (reply != NULL && *reply != NULL) ? *reply : "";
  waiter_complete(w, false, text[0] != '\0' ? text : "on_response-ok", NULL);
}

// LogosDeliveryCreateFn. We keep only the raw ctx and free the helper's wrapper.
static void on_created(int errCode, LogosDeliveryCtx *ctx, const char *errMsg, void *user_data) {
  waiter *w = (waiter *)user_data;
  void *raw = NULL;
  if (ctx != NULL) {
    raw = ctx->ptr;
    free(ctx); // ownership was transferred to us; the raw ptr lives on in the jlong
  }
  if (errCode != RET_OK || raw == NULL) {
    waiter_complete(w, true, (errMsg != NULL && errMsg[0] != '\0') ? errMsg : "create failed", NULL);
    return;
  }
  waiter_complete(w, false, "ok", raw);
}

// ============================================================================
// Kotlin result objects
// ============================================================================

static jobject make_result(JNIEnv *env, bool error, const char *text) {
  jclass cls = (*env)->FindClass(env, "com/receiverandroid/WakuResult");
  jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>", "(ZLjava/lang/String;)V");
  jstring message = (*env)->NewStringUTF(env, text != NULL ? text : "");
  jobject response = (*env)->NewObject(env, cls, ctor, (jboolean)error, message);
  (*env)->DeleteLocalRef(env, message);
  (*env)->DeleteLocalRef(env, cls);
  return response;
}

static jobject make_ptr(JNIEnv *env, bool error, const char *text, jlong ptr) {
  jclass cls = (*env)->FindClass(env, "com/receiverandroid/WakuPtr");
  jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>", "(ZLjava/lang/String;J)V");
  jstring message = (*env)->NewStringUTF(env, text != NULL ? text : "");
  jobject response = (*env)->NewObject(env, cls, ctor, (jboolean)error, message, ptr);
  (*env)->DeleteLocalRef(env, message);
  (*env)->DeleteLocalRef(env, cls);
  return response;
}

// Optional post-processing of a successful reply text (returns a malloc'd string).
typedef char *(*reply_xform)(const char *text);

// Waits for `w` (whose call has been issued) and converts it into a WakuResult.
static jobject finish_call(JNIEnv *env, waiter *w, int timeout_ms, const char *what, reply_xform xf) {
  jobject res;
  if (!waiter_wait(w, timeout_ms)) {
    char text[160];
    snprintf(text, sizeof(text), "%s: no reply from the node within %d ms", what, timeout_ms);
    LOGW("%s", text);
    res = make_result(env, true, text);
  } else if (!w->error && xf != NULL) {
    char *t = xf(w->message);
    res = make_result(env, false, t != NULL ? t : w->message);
    free(t);
  } else {
    res = make_result(env, w->error, w->message);
  }
  waiter_release(w);
  return res;
}

static jobject oom_result(JNIEnv *env) { return make_result(env, true, "out of memory"); }

// The typed helpers only read ctx->ptr; a compound literal is enough.
#define CTX(p) (&(LogosDeliveryCtx){.ptr = (void *)(intptr_t)(p)})

static int with_grace(jint timeoutMs) {
  long t = (timeoutMs > 0 ? (long)timeoutMs : 0) + REPLY_GRACE_MS;
  return t > 0x7fffffff ? 0x7fffffff : (int)t;
}

// v0.41 waku_listen_addresses replies with a comma-separated list; the Kotlin side
// parses a JSON array (convertStringToArray). Pass a JSON array through unchanged.
static char *csv_to_json_array(const char *text) {
  if (text == NULL) return NULL;
  const char *p = text;
  while (*p == ' ') p++;
  if (*p == '[') return NULL; // already JSON
  if (strcmp(text, "on_response-ok") == 0) return strdup("[]");
  size_t n = strlen(text);
  char *out = (char *)malloc(n * 4 + 8); // worst case: every char escaped + 3 per item
  if (out == NULL) return NULL;
  size_t o = 0;
  out[o++] = '[';
  bool open = false;
  for (const char *s = text;; s++) {
    if (*s == ',' || *s == '\0') {
      if (open) { out[o++] = '"'; open = false; }
      if (*s == '\0') break;
      continue;
    }
    if (*s == ' ' && !open) continue;
    if (!open) {
      if (o > 1) out[o++] = ',';
      out[o++] = '"';
      open = true;
    }
    if (*s == '"' || *s == '\\') out[o++] = '\\';
    out[o++] = *s;
  }
  out[o++] = ']';
  out[o] = '\0';
  return out;
}

// ============================================================================
// JVM plumbing
// ============================================================================

JavaVM *jvm;
static jobject jClassLoader;
static jmethodID jLoadClass;

// The node invokes event listeners from its own event thread. Cache a GLOBAL ref to
// the callback class + method id, attach each native thread once, detach on exit.
static jclass gEventCbClass;
static jmethodID gExecEventCb;
static pthread_key_t gDetachKey;
static void detach_current_thread(void *unused) {
  (void)unused;
  (*jvm)->DetachCurrentThread(jvm);
}

JNIEnv *getEnv() {
  JNIEnv *env = NULL;
  int status = (*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6);
  if (status < 0) {
    // Attach unconditionally — never inside assert() (NDEBUG strips it).
    if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK) return NULL;
  }
  return env;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *pjvm, void *reserved) {
  (void)reserved;
  jvm = pjvm;
  JNIEnv *env = getEnv();
  if (env == NULL) return JNI_ERR;

  jclass jLibraryClass = (*env)->FindClass(env, "com/receiverandroid/EventCallbackManager");
  jclass jClassRef = (*env)->GetObjectClass(env, jLibraryClass);
  jclass jClassLoaderClass = (*env)->FindClass(env, "java/lang/ClassLoader");
  jmethodID getClassLoader =
      (*env)->GetMethodID(env, jClassRef, "getClassLoader", "()Ljava/lang/ClassLoader;");
  jobject jClassLoaderLocal = (*env)->CallObjectMethod(env, jLibraryClass, getClassLoader);
  jLoadClass = (*env)->GetMethodID(env, jClassLoaderClass, "loadClass",
                                   "(Ljava/lang/String;)Ljava/lang/Class;");
  jClassLoader = (*env)->NewGlobalRef(env, jClassLoaderLocal);
  (*env)->DeleteLocalRef(env, jClassLoaderLocal);
  (*env)->DeleteLocalRef(env, jClassLoaderClass);
  (*env)->DeleteLocalRef(env, jClassRef);

  gEventCbClass = (*env)->NewGlobalRef(env, jLibraryClass);
  gExecEventCb = (*env)->GetStaticMethodID(env, gEventCbClass, "execEventCallback",
                                           "(JLjava/lang/String;)V");
  (*env)->DeleteLocalRef(env, jLibraryClass);
  pthread_key_create(&gDetachKey, detach_current_thread);
  return JNI_VERSION_1_6;
}

// ============================================================================
// Events
// ============================================================================

// Every event the old single callback delivered (the full v0.41 list, see
// library/README.md "Event names"). Payload JSON shapes are unchanged in the
// fields the JS reads (eventType, message.payload/contentTopic, channelId, payload).
static const char *kEventNames[] = {
    "onMessageSent",            "onMessageError",        "onMessagePropagated",
    "onMessageReceived",        "onConnectionStatusChange", "onTopicHealthChange",
    "onConnectionChange",       "onReceivedMessage",     "onChannelMessageReceived",
    "onChannelMessageSent",     "onChannelMessageError", "onChannelMessageLost"};
#define N_EVENTS (sizeof(kEventNames) / sizeof(kEventNames[0]))

typedef struct ev_reg {
  void *ctx;   // raw library context
  jlong wakuPtr;
  uint64_t ids[N_EVENTS];
  struct ev_reg *next;
} ev_reg;

static pthread_mutex_t gRegMtx = PTHREAD_MUTEX_INITIALIZER;
static ev_reg *gRegs = NULL;

static void wk_callback(int callerRet, const char *msg, size_t len, void *userData) {
  ev_reg *c = (ev_reg *)userData;
  if (c == NULL || callerRet == NIMFFI_RET_STALE_WARN || msg == NULL || len == 0) return;

  JNIEnv *env = NULL;
  jint st = (*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6);
  if (st == JNI_EDETACHED) {
    if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK || env == NULL) return;
    pthread_setspecific(gDetachKey, (void *)1); // detach on thread exit
  } else if (st != JNI_OK || env == NULL) {
    return;
  }

  // msg is a byte run, not NUL-terminated, valid only during this call.
  char *copy = (char *)malloc(len + 1);
  if (copy == NULL) return;
  memcpy(copy, msg, len);
  copy[len] = '\0';

  jstring message = (*env)->NewStringUTF(env, copy);
  free(copy);
  if (message == NULL) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return;
  }
  (*env)->CallStaticVoidMethod(env, gEventCbClass, gExecEventCb, c->wakuPtr, message);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  (*env)->DeleteLocalRef(env, message);
}

// Unlinks and returns the registration for ctx (caller frees), or NULL.
static ev_reg *reg_take(void *ctx) {
  pthread_mutex_lock(&gRegMtx);
  ev_reg **pp = &gRegs;
  ev_reg *found = NULL;
  while (*pp != NULL) {
    if ((*pp)->ctx == ctx) {
      found = *pp;
      *pp = found->next;
      break;
    }
    pp = &(*pp)->next;
  }
  pthread_mutex_unlock(&gRegMtx);
  return found;
}

void Java_com_receiverandroid_LogosMessagingModule_wakuSetEventCallback(JNIEnv *env, jobject thiz,
                                                                        jlong wakuPtr) {
  (void)env;
  (void)thiz;
  void *ctx = (void *)(intptr_t)wakuPtr;
  if (ctx == NULL) return;

  pthread_mutex_lock(&gRegMtx);
  for (ev_reg *r = gRegs; r != NULL; r = r->next) {
    if (r->ctx == ctx) { // already registered: don't double-deliver every event
      pthread_mutex_unlock(&gRegMtx);
      return;
    }
  }
  ev_reg *c = (ev_reg *)calloc(1, sizeof(ev_reg));
  if (c == NULL) {
    pthread_mutex_unlock(&gRegMtx);
    return;
  }
  c->ctx = ctx;
  c->wakuPtr = wakuPtr;
  c->next = gRegs;
  gRegs = c;
  pthread_mutex_unlock(&gRegMtx);

  int ok = 0;
  for (size_t i = 0; i < N_EVENTS; i++) {
    c->ids[i] = logosdelivery_add_event_listener(ctx, kEventNames[i], wk_callback, (void *)c);
    if (c->ids[i] != 0) ok++;
    else LOGW("add_event_listener(%s) failed", kEventNames[i]);
  }
  LOGI("registered %d/%d event listeners", ok, (int)N_EVENTS);
}

// ============================================================================
// Lifecycle
// ============================================================================

void Java_com_receiverandroid_LogosMessagingModule_wakuSetup(JNIEnv *env, jobject thiz) {
  (void)env;
  (void)thiz;
  logos_redirect_stdio_to_logcat();
  LOGI("liblogosdelivery %s", logosdelivery_version());
  LOGD("stdio redirected to logcat (tag: logos-node)")
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuNew(JNIEnv *env, jobject thiz,
                                                              jstring configJson) {
  (void)thiz;
  const char *config = (*env)->GetStringUTFChars(env, configJson, 0);
  LOGI("waku_new config: %s", config);
  waiter *w = waiter_new();
  if (w == NULL) {
    (*env)->ReleaseStringUTFChars(env, configJson, config);
    return make_ptr(env, true, "out of memory", -1);
  }
  logosdelivery_ctx_create(config, on_created, w);
  (*env)->ReleaseStringUTFChars(env, configJson, config);

  jobject response;
  if (!waiter_wait(w, LIFECYCLE_REPLY_TIMEOUT_MS)) {
    LOGW("waku_new: no reply within %d ms", LIFECYCLE_REPLY_TIMEOUT_MS);
    response = make_ptr(env, true, "create_node: no reply from the node", -1);
  } else if (w->error) {
    LOGI("waku_new failed: %s", w->message);
    response = make_ptr(env, true, w->message, -1);
  } else {
    LOGI("waku_new returned ctx=%p", w->ctx);
    response = make_ptr(env, false, "ok", (jlong)(intptr_t)w->ctx);
  }
  waiter_release(w);
  return response;
}

#define BEGIN_CALL()                                                                               \
  waiter *w = waiter_new();                                                                        \
  if (w == NULL) return oom_result(env);

jobject Java_com_receiverandroid_LogosMessagingModule_wakuStart(JNIEnv *env, jobject thiz,
                                                                jlong wakuPtr) {
  (void)thiz;
  BEGIN_CALL();
  logosdelivery_ctx_start_node(CTX(wakuPtr), on_reply, w);
  return finish_call(env, w, LIFECYCLE_REPLY_TIMEOUT_MS, "start_node", NULL);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuVersion(JNIEnv *env, jobject thiz,
                                                                  jlong wakuPtr) {
  (void)thiz;
  BEGIN_CALL();
  logosdelivery_ctx_waku_version(CTX(wakuPtr), on_reply, w);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "waku_version", NULL);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuStop(JNIEnv *env, jobject thiz,
                                                               jlong wakuPtr) {
  (void)thiz;
  BEGIN_CALL();
  logosdelivery_ctx_stop_node(CTX(wakuPtr), on_reply, w);
  return finish_call(env, w, LIFECYCLE_REPLY_TIMEOUT_MS, "stop_node", NULL);
}

// v0.41 logosdelivery_destroy is synchronous (no callback). Remove our listeners
// first (a removal from a non-listener thread returns after the last delivery), then
// destroy, then free the listener user data.
jobject Java_com_receiverandroid_LogosMessagingModule_wakuDestroy(JNIEnv *env, jobject thiz,
                                                                  jlong wakuPtr) {
  (void)thiz;
  void *ctx = (void *)(intptr_t)wakuPtr;
  ev_reg *r = reg_take(ctx);
  if (r != NULL) {
    for (size_t i = 0; i < N_EVENTS; i++)
      if (r->ids[i] != 0) logosdelivery_remove_event_listener(ctx, r->ids[i]);
  }
  int rc = logosdelivery_destroy(ctx);
  free(r);
  if (rc != RET_OK) {
    char text[64];
    snprintf(text, sizeof(text), "destroy failed (code %d)", rc);
    return make_result(env, true, text);
  }
  return make_result(env, false, "ok");
}

// ============================================================================
// Kernel calls
// ============================================================================

jobject Java_com_receiverandroid_LogosMessagingModule_wakuConnect(JNIEnv *env, jobject thiz,
                                                                  jlong wakuPtr,
                                                                  jstring peerMultiAddr,
                                                                  jint timeoutMs) {
  (void)thiz;
  BEGIN_CALL();
  const char *peer = (*env)->GetStringUTFChars(env, peerMultiAddr, 0);
  logosdelivery_ctx_waku_connect(CTX(wakuPtr), peer, (uint32_t)(timeoutMs > 0 ? timeoutMs : 0),
                                 on_reply, w);
  (*env)->ReleaseStringUTFChars(env, peerMultiAddr, peer);
  return finish_call(env, w, with_grace(timeoutMs), "waku_connect", NULL);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuListenAddresses(JNIEnv *env,
                                                                          jobject thiz,
                                                                          jlong wakuPtr) {
  (void)thiz;
  BEGIN_CALL();
  logosdelivery_ctx_waku_listen_addresses(CTX(wakuPtr), on_reply, w);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "waku_listen_addresses",
                     csv_to_json_array);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuRelayPublish(JNIEnv *env, jobject thiz,
                                                                       jlong wakuPtr,
                                                                       jstring pubsubTopic,
                                                                       jstring jsonWakuMessage,
                                                                       jint timeoutMs) {
  (void)thiz;
  BEGIN_CALL();
  const char *topic = (*env)->GetStringUTFChars(env, pubsubTopic, 0);
  const char *msg = (*env)->GetStringUTFChars(env, jsonWakuMessage, 0);
  logosdelivery_ctx_waku_relay_publish(CTX(wakuPtr), topic, msg,
                                       (uint32_t)(timeoutMs > 0 ? timeoutMs : 0), on_reply, w);
  (*env)->ReleaseStringUTFChars(env, pubsubTopic, topic);
  (*env)->ReleaseStringUTFChars(env, jsonWakuMessage, msg);
  return finish_call(env, w, with_grace(timeoutMs), "waku_relay_publish", NULL);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuRelayUnsubscribe(JNIEnv *env,
                                                                           jobject thiz,
                                                                           jlong wakuPtr,
                                                                           jstring pubsubTopic) {
  (void)thiz;
  BEGIN_CALL();
  const char *topic = (*env)->GetStringUTFChars(env, pubsubTopic, 0);
  logosdelivery_ctx_waku_relay_unsubscribe(CTX(wakuPtr), topic, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, pubsubTopic, topic);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "waku_relay_unsubscribe", NULL);
}

// Store (history) query — jsonQuery is an nwaku StoreQueryRequest (requestId is still
// read by v0.41's store_api.nim, keep sending it); the reply JSON is returned verbatim.
jobject Java_com_receiverandroid_LogosMessagingModule_wakuStoreQuery(JNIEnv *env, jobject thiz,
                                                                     jlong wakuPtr,
                                                                     jstring jsonQuery,
                                                                     jstring peerAddr,
                                                                     jint timeoutMs) {
  (void)thiz;
  BEGIN_CALL();
  const char *q = (*env)->GetStringUTFChars(env, jsonQuery, 0);
  const char *peer = (*env)->GetStringUTFChars(env, peerAddr, 0);
  logosdelivery_ctx_waku_store_query(CTX(wakuPtr), q, peer, (int32_t)timeoutMs, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, jsonQuery, q);
  (*env)->ReleaseStringUTFChars(env, peerAddr, peer);
  return finish_call(env, w, with_grace(timeoutMs), "waku_store_query", NULL);
}

// ============================================================================
// Messaging API
// ============================================================================

// Subscribe by CONTENT topic (auto-sharded) — a raw pubsub subscribe on a content
// topic lands on a non-existent shard and receives nothing.
jobject Java_com_receiverandroid_LogosMessagingModule_wakuSubscribeContentTopic(JNIEnv *env,
                                                                                jobject thiz,
                                                                                jlong wakuPtr,
                                                                                jstring contentTopic) {
  (void)thiz;
  BEGIN_CALL();
  const char *ct = (*env)->GetStringUTFChars(env, contentTopic, 0);
  logosdelivery_ctx_subscribe(CTX(wakuPtr), ct, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, contentTopic, ct);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "subscribe", NULL);
}

// Kept identical to the old bridge: relaySubscribe has always gone through the
// content-topic subscribe (logosdelivery_subscribe), not waku_relay_subscribe.
jobject Java_com_receiverandroid_LogosMessagingModule_wakuRelaySubscribe(JNIEnv *env, jobject thiz,
                                                                         jlong wakuPtr,
                                                                         jstring pubsubTopic) {
  (void)thiz;
  BEGIN_CALL();
  const char *topic = (*env)->GetStringUTFChars(env, pubsubTopic, 0);
  logosdelivery_ctx_subscribe(CTX(wakuPtr), topic, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, pubsubTopic, topic);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "subscribe", NULL);
}

// Node introspection: "Metrics" -> Prometheus text (libp2p_peers etc.).
jobject Java_com_receiverandroid_LogosMessagingModule_wakuGetNodeInfo(JNIEnv *env, jobject thiz,
                                                                      jlong wakuPtr,
                                                                      jstring nodeInfoId) {
  (void)thiz;
  BEGIN_CALL();
  const char *id = (*env)->GetStringUTFChars(env, nodeInfoId, 0);
  logosdelivery_ctx_get_node_info(CTX(wakuPtr), id, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, nodeInfoId, id);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "get_node_info", NULL);
}

// Publish on a CONTENT topic. messageJson = {"contentTopic","payload":"<base64>","ephemeral"}.
// v0.41: the reply is the 0x message hash (it keys onMessageSent/Propagated/Error);
// send no longer subscribes the topic.
jobject Java_com_receiverandroid_LogosMessagingModule_wakuSend(JNIEnv *env, jobject thiz,
                                                               jlong wakuPtr,
                                                               jstring messageJson) {
  (void)thiz;
  BEGIN_CALL();
  const char *msg = (*env)->GetStringUTFChars(env, messageJson, 0);
  logosdelivery_ctx_send(CTX(wakuPtr), msg, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, messageJson, msg);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "send", NULL);
}

// --- Reliable Channels -------------------------------------------------------
// Unencrypted channels (encryptFn/decryptFn/userData all 0): the app seals its own
// payloads, exactly as before.
jobject Java_com_receiverandroid_LogosMessagingModule_wakuChannelCreate(JNIEnv *env, jobject thiz,
                                                                        jlong wakuPtr,
                                                                        jstring channelId,
                                                                        jstring contentTopic,
                                                                        jstring senderId) {
  (void)thiz;
  BEGIN_CALL();
  const char *cid = (*env)->GetStringUTFChars(env, channelId, 0);
  const char *ct = (*env)->GetStringUTFChars(env, contentTopic, 0);
  const char *sid = (*env)->GetStringUTFChars(env, senderId, 0);
  logosdelivery_ctx_channel_create(CTX(wakuPtr), cid, ct, sid, 0, 0, 0, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, channelId, cid);
  (*env)->ReleaseStringUTFChars(env, contentTopic, ct);
  (*env)->ReleaseStringUTFChars(env, senderId, sid);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "channel_create", NULL);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuChannelSend(JNIEnv *env, jobject thiz,
                                                                      jlong wakuPtr,
                                                                      jstring channelId,
                                                                      jstring messageJson) {
  (void)thiz;
  BEGIN_CALL();
  const char *cid = (*env)->GetStringUTFChars(env, channelId, 0);
  const char *msg = (*env)->GetStringUTFChars(env, messageJson, 0);
  logosdelivery_ctx_channel_send(CTX(wakuPtr), cid, msg, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, channelId, cid);
  (*env)->ReleaseStringUTFChars(env, messageJson, msg);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "channel_send", NULL);
}

jobject Java_com_receiverandroid_LogosMessagingModule_wakuChannelClose(JNIEnv *env, jobject thiz,
                                                                       jlong wakuPtr,
                                                                       jstring channelId) {
  (void)thiz;
  BEGIN_CALL();
  const char *cid = (*env)->GetStringUTFChars(env, channelId, 0);
  logosdelivery_ctx_channel_close(CTX(wakuPtr), cid, on_reply, w);
  (*env)->ReleaseStringUTFChars(env, channelId, cid);
  return finish_call(env, w, DEFAULT_REPLY_TIMEOUT_MS, "channel_close", NULL);
}
