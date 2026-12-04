// Loam's RLN plugin for liblogosdelivery v0.41 (loam-transport ADR 0024): the phone makes its own proofs.
//
// The node asks the host four things over liblogosdelivery_rln.h; this file answers them:
//   get_membership_state / get_epoch_quota  - inline (cheap, a synchronous reply is allowed)
//   generate_proof                          - on a worker thread (a proof takes ~0.3 s on a laptop core)
//   validate_proof                          - "valid": the node is created with rlnDisableValidation, so
//                                             it is not called; answering valid keeps proof-less peers in.
// The crypto is libloamrln.so (logos-rln-module's stateless zerokit 3.0 engine, depth-10 circuit).
//
// STAGE 1 (this file): a LOCAL TEST IDENTITY, generated on the phone and not registered in the
// registry. Its proofs are well-formed (289 B, verify against their own root) but not against the
// registry's roots; the network doesn't validate yet, so messages still travel. Stage 1 exists to
// MEASURE proving on real phones (rlnStats in the copyable Loam stats). Stage 2 swaps in a registered
// membership: its secret, leaf, Merkle path and the valid roots, served by a helper Loam node.
//
// Message ids: a proof spends slot message_id < rate_limit in its epoch. Reusing a slot in the same
// epoch with a different message reveals the identity secret (that is how RLN catches spam), so the
// counter is written to disk (fsync) BEFORE the proof is handed out, and survives restarts.

#include "liblogosdelivery_rln.h"
const char *logosdelivery_version(void); // liblogosdelivery.h
#include <android/log.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#define TAG "loam-rln"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

// libloamrln.so
extern char *loamrln_init(void);
extern char *loamrln_identity(void);
extern char *loamrln_prove(const char *req);
extern void loamrln_free(char *s);

#define EPOCH_SEC 600 // logos.test
#define RATE_LIMIT 100
#define TREE_DEPTH 9  // the registry's; loamrln pads to the circuit's 10
static const char *kRlnIdentifier = "5e269b6a19fce081f5808b13442dcbc3522197638dd38df5a28bc4e55236b977";

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static bool g_installed = false;
static char g_dir[512];
static char g_secret[65], g_commitment[65];
static uint64_t g_allocEpoch = 0, g_allocUsed = 0;

// stats
#define RING 256
static double g_ms[RING];
static uint64_t g_proofs = 0, g_errors = 0, g_validates = 0, g_exhausted = 0;
static double g_initMs = -1, g_lastMs = 0, g_maxMs = 0, g_sumMs = 0;
static char g_lastError[256];
static int64_t g_installedAt = 0;

// worker queue (generate_proof)
typedef struct Job { uint64_t reqId; uint64_t ts; char *signal; struct Job *next; } Job;
static Job *g_head = NULL, *g_tail = NULL;
static int g_queued = 0, g_maxQueued = 0;

// ---- small helpers ------------------------------------------------------------------------------

static const char *jstr(const char *json, const char *key, char *out, size_t n) {
  // value of "key":"..." in a flat JSON object (our own replies only)
  char pat[64];
  snprintf(pat, sizeof pat, "\"%s\":\"", key);
  const char *p = strstr(json, pat);
  if (!p) { out[0] = 0; return out; }
  p += strlen(pat);
  size_t i = 0;
  while (p[i] && p[i] != '"' && i + 1 < n) { out[i] = p[i]; i++; }
  out[i] = 0;
  return out;
}
static double jnum(const char *json, const char *key) {
  char pat[64];
  snprintf(pat, sizeof pat, "\"%s\":", key);
  const char *p = strstr(json, pat);
  return p ? atof(p + strlen(pat)) : 0;
}
static bool jok(const char *json) { return strstr(json, "\"ok\":true") != NULL; }
static int64_t nowMs(void) {
  struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool writeFileSync(const char *name, const char *data) {
  char path[600], tmp[610];
  snprintf(path, sizeof path, "%s/%s", g_dir, name);
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return false;
  size_t n = strlen(data);
  bool ok = write(fd, data, n) == (ssize_t)n && fsync(fd) == 0;
  close(fd);
  return ok && rename(tmp, path) == 0;
}
static bool readFile(const char *name, char *buf, size_t n) {
  char path[600];
  snprintf(path, sizeof path, "%s/%s", g_dir, name);
  FILE *f = fopen(path, "r");
  if (!f) return false;
  size_t r = fread(buf, 1, n - 1, f);
  fclose(f);
  buf[r] = 0;
  return r > 0;
}

// Reserve the next message id in `epoch`, durably. -1 = this epoch's limit is spent. Caller holds g_mu.
static int64_t reserveSlot(uint64_t epoch) {
  if (epoch != g_allocEpoch) { g_allocEpoch = epoch; g_allocUsed = 0; }
  if (g_allocUsed >= RATE_LIMIT) return -1;
  uint64_t id = g_allocUsed;
  char line[64];
  snprintf(line, sizeof line, "%llu %llu\n", (unsigned long long)epoch, (unsigned long long)(id + 1));
  if (!writeFileSync("rln_alloc", line)) return -2;
  g_allocUsed = id + 1;
  return (int64_t)id;
}

static void reply(uint64_t reqId, const char *json) {
  if (logosdelivery_rln_response(reqId, json) != 0) LOGW("late reply for req %llu", (unsigned long long)reqId);
}
static void replyErr(uint64_t reqId, const char *cls, const char *msg) {
  // result envelope: "error" is a JSON-encoded string holding {"class","message"}
  char buf[512];
  snprintf(buf, sizeof buf, "{\"success\":false,\"error\":\"{\\\"class\\\":\\\"%s\\\",\\\"message\\\":\\\"%s\\\"}\"}", cls, msg);
  reply(reqId, buf);
}

// ---- the four callbacks -------------------------------------------------------------------------

static void cbMembershipState(uint64_t reqId, void *ud) {
  (void)ud;
  char buf[256];
  pthread_mutex_lock(&g_mu);
  snprintf(buf, sizeof buf, "{\"state\":\"active\",\"membership_hash\":\"%s\",\"leaf_index\":0,\"rate_limit\":%d}",
           g_commitment, RATE_LIMIT);
  pthread_mutex_unlock(&g_mu);
  reply(reqId, buf);
}

static void cbEpochQuota(uint64_t reqId, uint64_t ts, void *ud) {
  (void)ud;
  uint64_t epoch = ts / EPOCH_SEC;
  pthread_mutex_lock(&g_mu);
  uint64_t used = epoch == g_allocEpoch ? g_allocUsed : 0;
  pthread_mutex_unlock(&g_mu);
  char buf[160];
  snprintf(buf, sizeof buf, "{\"success\":true,\"value\":{\"epoch_index\":%llu,\"rate_limit\":%d,\"remaining\":%llu}}",
           (unsigned long long)epoch, RATE_LIMIT, (unsigned long long)(used >= RATE_LIMIT ? 0 : RATE_LIMIT - used));
  reply(reqId, buf);
}

static void cbGenerate(uint64_t reqId, const char *signalHex, uint64_t ts, void *ud) {
  (void)ud;
  Job *j = calloc(1, sizeof *j);
  if (!j || !(j->signal = strdup(signalHex ? signalHex : ""))) { free(j); replyErr(reqId, "transient", "out of memory"); return; }
  j->reqId = reqId;
  j->ts = ts;
  pthread_mutex_lock(&g_mu);
  if (g_tail) g_tail->next = j; else g_head = j;
  g_tail = j;
  if (++g_queued > g_maxQueued) g_maxQueued = g_queued;
  pthread_cond_signal(&g_cv);
  pthread_mutex_unlock(&g_mu);
}

static void cbValidate(uint64_t reqId, const char *signalHex, uint64_t ts, const char *proofJson, void *ud) {
  (void)signalHex; (void)ts; (void)proofJson; (void)ud;
  pthread_mutex_lock(&g_mu);
  g_validates++;
  pthread_mutex_unlock(&g_mu);
  reply(reqId, "{\"success\":true,\"value\":{\"verdict\":\"valid\"}}");
}

static void prove(Job *j) {
  uint64_t epoch = j->ts / EPOCH_SEC;
  pthread_mutex_lock(&g_mu);
  int64_t slot = reserveSlot(epoch);
  char secret[65];
  memcpy(secret, g_secret, sizeof secret);
  pthread_mutex_unlock(&g_mu);
  if (slot == -1) {
    pthread_mutex_lock(&g_mu); g_exhausted++; pthread_mutex_unlock(&g_mu);
    replyErr(j->reqId, "budget_exhausted", "this epoch's messages are used up");
    return;
  }
  if (slot < 0) { replyErr(j->reqId, "transient", "could not record the message id"); return; }

  // path: the stage-1 identity sits alone at leaf 0 of an empty depth-9 tree
  size_t sigLen = strlen(j->signal);
  size_t cap = sigLen + 2048;
  char *req = malloc(cap);
  if (!req) { replyErr(j->reqId, "transient", "out of memory"); return; }
  int n = snprintf(req, cap,
      "{\"secret\":\"%s\",\"rate_limit\":%d,\"message_id\":%lld,\"depth\":%d,\"path_elements\":[",
      secret, RATE_LIMIT, (long long)slot, TREE_DEPTH);
  for (int i = 0; i < TREE_DEPTH; i++)
    n += snprintf(req + n, cap - n, "%s\"0000000000000000000000000000000000000000000000000000000000000000\"", i ? "," : "");
  n += snprintf(req + n, cap - n, "],\"path_indices\":[0,0,0,0,0,0,0,0,0],\"signal_hex\":\"%s\",\"epoch\":%llu,\"rln_identifier\":\"%s\"}",
                j->signal, (unsigned long long)epoch, kRlnIdentifier);
  memset(secret, 0, sizeof secret);

  char *r = loamrln_prove(req);
  memset(req, 0, cap);
  free(req);
  if (!r) { replyErr(j->reqId, "transient", "loamrln returned nothing"); return; }
  if (!jok(r)) {
    char e[200];
    jstr(r, "error", e, sizeof e);
    pthread_mutex_lock(&g_mu);
    g_errors++;
    // JSON-safe: rlnStats prints it inside "…" (a backslash or quote from the engine's own JSON broke
    // the stats, and the app then showed "plugin not installed")
    size_t k = 0;
    for (size_t i = 0; e[i] && k + 1 < sizeof g_lastError; i++)
      g_lastError[k++] = (e[i] == '"' || e[i] == '\\' || (unsigned char)e[i] < 0x20) ? '\'' : e[i];
    g_lastError[k] = 0;
    pthread_mutex_unlock(&g_mu);
    LOGW("prove failed: %s", e);
    replyErr(j->reqId, "transient", "proof failed");
    loamrln_free(r);
    return;
  }
  double ms = jnum(r, "ms");
  static char proofHex[700];
  jstr(r, "proof_canonical", proofHex, sizeof proofHex);
  loamrln_free(r);
  pthread_mutex_lock(&g_mu);
  g_ms[g_proofs % RING] = ms;
  g_proofs++;
  g_lastMs = ms;
  g_sumMs += ms;
  if (ms > g_maxMs) g_maxMs = ms;
  pthread_mutex_unlock(&g_mu);
  char out[800];
  snprintf(out, sizeof out, "{\"success\":true,\"value\":{\"proof_canonical\":\"%s\",\"message_id\":%lld,\"epoch_index\":%llu}}",
           proofHex, (long long)slot, (unsigned long long)epoch);
  reply(j->reqId, out);
}

static void *worker(void *arg) {
  (void)arg;
  // This thread calls logosdelivery_rln_response, and that allocates on Nim's per-thread heap. A thread
  // the library has never seen has none: rawAlloc SIGSEGVs on the first reply (Loam 0.0.73 died ~10 s
  // after start, at the first send; reproduced on desktop v0.41). Any plain API call sets this thread
  // up first, so make one before the first reply.
  LOGI("worker on %s", logosdelivery_version());
  // load the circuit off the send path and time it
  char *r = loamrln_init();
  if (r) {
    pthread_mutex_lock(&g_mu);
    g_initMs = jok(r) ? jnum(r, "ms") : -2;   // -2 = the circuit didn't load
    if (!jok(r)) LOGW("loamrln_init failed: %.200s", r);
    pthread_mutex_unlock(&g_mu);
    loamrln_free(r);
  }
  for (;;) {
    pthread_mutex_lock(&g_mu);
    while (!g_head) pthread_cond_wait(&g_cv, &g_mu);
    Job *j = g_head;
    g_head = j->next;
    if (!g_head) g_tail = NULL;
    g_queued--;
    pthread_mutex_unlock(&g_mu);
    prove(j);
    free(j->signal);
    free(j);
  }
  return NULL;
}

// ---- JNI ----------------------------------------------------------------------------------------

static const LogosDeliveryRlnPlugin kPlugin = { cbMembershipState, cbEpochQuota, cbGenerate, cbValidate };

// Install the plugin. MUST run before wakuNew (the library picks RLN at node creation). `dir` = the
// app's private files dir. Returns a status JSON.
JNIEXPORT jstring JNICALL Java_com_receiverandroid_LogosMessagingModule_nativeRlnInstall(JNIEnv *env, jobject thiz, jstring jdir) {
  (void)thiz;
  pthread_mutex_lock(&g_mu);
  if (g_installed) { pthread_mutex_unlock(&g_mu); return (*env)->NewStringUTF(env, "{\"ok\":true,\"already\":true}"); }
  const char *dir = (*env)->GetStringUTFChars(env, jdir, 0);
  snprintf(g_dir, sizeof g_dir, "%s", dir);
  (*env)->ReleaseStringUTFChars(env, jdir, dir);

  char buf[512];
  if (!readFile("rln_identity.json", buf, sizeof buf) || !strstr(buf, "\"secret\"")) {
    char *id = loamrln_identity();
    if (!id || !jok(id)) { if (id) loamrln_free(id); pthread_mutex_unlock(&g_mu); return (*env)->NewStringUTF(env, "{\"ok\":false,\"error\":\"identity\"}"); }
    snprintf(buf, sizeof buf, "%s", id);
    loamrln_free(id);
    if (!writeFileSync("rln_identity.json", buf)) LOGW("could not save the RLN identity");
  }
  jstr(buf, "secret", g_secret, sizeof g_secret);
  jstr(buf, "commitment", g_commitment, sizeof g_commitment);
  memset(buf, 0, sizeof buf);
  if (readFile("rln_alloc", buf, sizeof buf)) {
    unsigned long long e = 0, u = 0;
    if (sscanf(buf, "%llu %llu", &e, &u) == 2) { g_allocEpoch = e; g_allocUsed = u; }
  }
  pthread_t t;
  if (pthread_create(&t, NULL, worker, NULL) != 0) { pthread_mutex_unlock(&g_mu); return (*env)->NewStringUTF(env, "{\"ok\":false,\"error\":\"thread\"}"); }
  pthread_detach(t);
  int rc = logosdelivery_rln_set_plugin(&kPlugin, NULL);
  g_installed = rc == 0;
  g_installedAt = nowMs();
  pthread_mutex_unlock(&g_mu);
  LOGI("RLN plugin %s (identity %.12s…)", rc == 0 ? "installed" : "REFUSED", g_commitment);
  snprintf(buf, sizeof buf, "{\"ok\":%s,\"rc\":%d}", rc == 0 ? "true" : "false", rc);
  return (*env)->NewStringUTF(env, buf);
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

// Stats for the copyable Loam stats / the RLN card.
JNIEXPORT jstring JNICALL Java_com_receiverandroid_LogosMessagingModule_nativeRlnStats(JNIEnv *env, jobject thiz) {
  (void)thiz;
  static double s[RING];
  char buf[1024];
  pthread_mutex_lock(&g_mu);
  if (!g_installed) { pthread_mutex_unlock(&g_mu); return (*env)->NewStringUTF(env, g_dir[0] ? "{\"installed\":false,\"why\":\"rlnInstall ran but set_plugin refused\"}" : "{\"installed\":false,\"why\":\"rlnInstall never ran in this process\"}"); }
  int n = g_proofs < RING ? (int)g_proofs : RING;
  memcpy(s, g_ms, sizeof(double) * n);
  uint64_t epochNow = (uint64_t)(nowMs() / 1000) / EPOCH_SEC;
  uint64_t used = epochNow == g_allocEpoch ? g_allocUsed : 0;
  int64_t endsIn = (int64_t)((epochNow + 1) * EPOCH_SEC) - nowMs() / 1000;
  snprintf(buf, sizeof buf,
      "{\"installed\":true,\"identity\":\"test (unregistered)\",\"commitment\":\"%.16s\",\"rateLimit\":%d,"
      "\"epoch\":{\"index\":%llu,\"used\":%llu,\"remaining\":%llu,\"endsInSec\":%lld},"
      "\"proofs\":%llu,\"errors\":%llu,\"exhausted\":%llu,\"validates\":%llu,\"initMs\":%.0f,\"lastMs\":%.0f,"
      "\"meanMs\":%.0f,\"maxMs\":%.0f,\"queueMax\":%d,\"lastError\":\"%s\"",
      g_commitment, RATE_LIMIT, (unsigned long long)epochNow, (unsigned long long)used,
      (unsigned long long)(used >= RATE_LIMIT ? 0 : RATE_LIMIT - used), (long long)endsIn,
      (unsigned long long)g_proofs, (unsigned long long)g_errors, (unsigned long long)g_exhausted,
      (unsigned long long)g_validates, g_initMs, g_lastMs, g_proofs ? g_sumMs / g_proofs : 0, g_maxMs, g_maxQueued,
      g_lastError);
  pthread_mutex_unlock(&g_mu);
  size_t len = strlen(buf);
  if (n > 0) {
    qsort(s, n, sizeof(double), cmpd);
    snprintf(buf + len, sizeof buf - len, ",\"medianMs\":%.0f,\"p95Ms\":%.0f,\"minMs\":%.0f,\"window\":%d}",
             s[n / 2], s[(n * 95 / 100) < n ? (n * 95 / 100) : n - 1], s[0], n);
  } else {
    snprintf(buf + len, sizeof buf - len, "}");
  }
  return (*env)->NewStringUTF(env, buf);
}
