// Loam's RLN plugin for liblogosdelivery v0.41 (loam-transport ADR 0024): the phone makes its own proofs.
//
// The node asks the host four things over liblogosdelivery_rln.h; this file answers them:
//   get_membership_state / get_epoch_quota  - inline (cheap, a synchronous reply is allowed)
//   generate_proof                          - on a worker thread (a proof takes ~0.3 s on a laptop core)
//   validate_proof                          - "valid": the node is created with rlnDisableValidation, so
//                                             it is not called; answering valid keeps proof-less peers in.
// The crypto is libloamrln.so (logos-rln-module's stateless zerokit 3.0 engine, depth-10 circuit).
//
// The identity is generated on the phone and never leaves it. Until it is registered the plugin is NOT
// mounted and sends go without proofs (a proof against an empty tree is work nobody accepts). ADR 0025: a
// hub asks the network's allocator to register the commitment; the app reads the membership from the
// chain (rlnChain → libloamrln's chain.rs: leaf, Merkle path, valid roots) and hands it here, and from
// then on proofs are made against the registry's tree.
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
extern char *loamrln_chain(const char *req);
extern void loamrln_free(char *s);

#define EPOCH_SEC 600 // logos.test
#define RATE_LIMIT 100
#define TREE_DEPTH 9  // the registry's; loamrln pads to the circuit's 10
static const char *kRlnIdentifier = "5e269b6a19fce081f5808b13442dcbc3522197638dd38df5a28bc4e55236b977";

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static bool g_installed = false;   // identity loaded (rlnInstall ran)
static bool g_proving = false;     // the plugin is mounted: only with a registered membership (see rlnInstall)
static char g_dir[512];
static char g_secret[65], g_commitment[65];
static uint64_t g_allocEpoch = 0, g_allocUsed = 0;

// the registered membership (rlnChain "witness"); g_regLeaf < 0 = not registered (stage 1)
static int64_t g_regLeaf = -1;
static int g_regRate = RATE_LIMIT;
static char g_regPath[TREE_DEPTH * 67 + 8];     // JSON array body: "hex","hex",…
static char g_regIdx[TREE_DEPTH * 2 + 4];       // 0,1,…
static char g_regState[16] = "";
static char g_regRoot[65] = "";
static int64_t g_regExpiresMs = 0, g_regAtMs = 0;
static int g_regMembers = 0;
static char g_regCircuit[5 * 67 + 8];           // the registry's valid roots lifted to the circuit's depth
static uint64_t g_rootOk = 0, g_rootStale = 0;  // registered proofs whose root was / wasn't in that window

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
// body of "key":[ ... ] from libloamrln's own JSON; only hex, quotes, commas and digits pass
static bool jarr(const char *json, const char *key, char *out, size_t n) {
  char pat[64];
  snprintf(pat, sizeof pat, "\"%s\":[", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p += strlen(pat);
  size_t i = 0;
  for (; p[i] && p[i] != ']'; i++) {
    char c = p[i];
    if (i + 1 >= n) return false;
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '"' || c == ',')) return false;
    out[i] = c;
  }
  out[i] = 0;
  return p[i] == ']';
}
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
  if (g_allocUsed >= (uint64_t)g_regRate) return -1;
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
  snprintf(buf, sizeof buf, "{\"state\":\"active\",\"membership_hash\":\"%s\",\"leaf_index\":%lld,\"rate_limit\":%d}",
           g_commitment, (long long)(g_regLeaf >= 0 ? g_regLeaf : 0), g_regRate);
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
           (unsigned long long)epoch, g_regRate, (unsigned long long)(used >= (uint64_t)g_regRate ? 0 : g_regRate - used));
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
  // the registered leaf's path, or (stage 1) alone at leaf 0 of an empty depth-9 tree
  char path[sizeof g_regPath], idx[sizeof g_regIdx];
  int rate = g_regRate;
  if (g_regLeaf >= 0) { memcpy(path, g_regPath, sizeof path); memcpy(idx, g_regIdx, sizeof idx); }
  else {
    int n = 0;
    for (int i = 0; i < TREE_DEPTH; i++)
      n += snprintf(path + n, sizeof path - n, "%s\"0000000000000000000000000000000000000000000000000000000000000000\"", i ? "," : "");
    snprintf(idx, sizeof idx, "0,0,0,0,0,0,0,0,0");
  }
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
  snprintf(req, cap,
      "{\"secret\":\"%s\",\"rate_limit\":%d,\"message_id\":%lld,\"depth\":%d,\"path_elements\":[%s],"
      "\"path_indices\":[%s],\"signal_hex\":\"%s\",\"epoch\":%llu,\"rln_identifier\":\"%s\"}",
      secret, rate, (long long)slot, TREE_DEPTH, path, idx, j->signal, (unsigned long long)epoch, kRlnIdentifier);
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
  char root[65];
  jstr(r, "proof_canonical", proofHex, sizeof proofHex);
  jstr(r, "root", root, sizeof root);
  loamrln_free(r);
  pthread_mutex_lock(&g_mu);
  if (g_regLeaf >= 0 && root[0]) { if (strstr(g_regCircuit, root)) g_rootOk++; else g_rootStale++; }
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

// Take a libloamrln "witness" answer as this phone's membership. Caller holds g_mu. True = registered and
// usable (not expired, path well-formed).
static bool applyWitness(const char *r) {
  g_regAtMs = nowMs();
  if (!strstr(r, "\"registered\":true")) {
    g_regLeaf = -1; g_regRate = RATE_LIMIT;
    snprintf(g_regState, sizeof g_regState, "none");
    return false;
  }
  char state[16], path[sizeof g_regPath], idx[sizeof g_regIdx], root[65];
  jstr(r, "state", state, sizeof state);
  jstr(r, "root", root, sizeof root);
  int64_t leaf = (int64_t)jnum(r, "leaf_index");
  int rate = (int)jnum(r, "rate_limit");
  int64_t expires = (int64_t)jnum(r, "expires_ms");
  snprintf(g_regState, sizeof g_regState, "%s", state);
  if (strcmp(state, "expired") == 0 || (expires > 0 && nowMs() >= expires) || !jarr(r, "path_elements", path, sizeof path)
      || !jarr(r, "path_indices", idx, sizeof idx) || rate <= 0 || rate > 600 || leaf < 0) {
    g_regLeaf = -1; g_regRate = RATE_LIMIT;
    return false;
  }
  if (g_regLeaf != leaf) LOGI("RLN membership: leaf %lld, rate %d, %s", (long long)leaf, rate, state);
  g_regLeaf = leaf; g_regRate = rate;
  memcpy(g_regPath, path, sizeof path); memcpy(g_regIdx, idx, sizeof idx);
  if (!jarr(r, "circuit_roots", g_regCircuit, sizeof g_regCircuit)) g_regCircuit[0] = 0;
  snprintf(g_regRoot, sizeof g_regRoot, "%s", root);
  g_regExpiresMs = expires;
  g_regMembers = (int)jnum(r, "members");
  return true;
}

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
  g_installed = true;
  g_installedAt = nowMs();
  // Proofs only with a REGISTERED membership: a proof against an empty tree is work nobody accepts. Once
  // mounted the node asks for a proof on every send and a refusal fails the send, and the plugin can only
  // be mounted before the node is made: so mount it now if the last chain read (saved) says registered,
  // else not at all — sends then go without proofs, and a membership found later applies at the next start.
  static char wbuf[4096];
  bool registered = readFile("rln_witness.json", wbuf, sizeof wbuf) && applyWitness(wbuf);
  memset(wbuf, 0, sizeof wbuf);
  int rc = 1;
  if (registered) {
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) != 0) { pthread_mutex_unlock(&g_mu); return (*env)->NewStringUTF(env, "{\"ok\":false,\"error\":\"thread\"}"); }
    pthread_detach(t);
    rc = logosdelivery_rln_set_plugin(&kPlugin, NULL);
    g_proving = rc == 0;
  }
  pthread_mutex_unlock(&g_mu);
  LOGI("RLN: identity %.12s…, %s", g_commitment,
       !registered ? "not registered: no proofs" : rc == 0 ? "registered: plugin mounted" : "registered, but set_plugin REFUSED");
  snprintf(buf, sizeof buf, "{\"ok\":true,\"registered\":%s,\"proving\":%s,\"rc\":%d}", registered ? "true" : "false", g_proving ? "true" : "false", rc);
  return (*env)->NewStringUTF(env, buf);
}

// The membership from the chain (ADR 0025): pass the request through to libloamrln's chain.rs. A
// "witness" answer for THIS phone's commitment that says registered (not expired) becomes the path
// every following proof uses; anything else leaves the current one. Returns libloamrln's answer.
JNIEXPORT jstring JNICALL Java_com_receiverandroid_LogosMessagingModule_nativeRlnChain(JNIEnv *env, jobject thiz, jstring jreq) {
  (void)thiz;
  const char *req = (*env)->GetStringUTFChars(env, jreq, 0);
  bool isWitness = strstr(req, "\"op\":\"witness\"") != NULL;
  pthread_mutex_lock(&g_mu);
  bool mine = g_commitment[0] && strstr(req, g_commitment) != NULL;
  pthread_mutex_unlock(&g_mu);
  char *r = loamrln_chain(req);
  (*env)->ReleaseStringUTFChars(env, jreq, req);
  if (!r) return (*env)->NewStringUTF(env, "{\"ok\":false,\"error\":\"loamrln_chain returned nothing\"}");
  if (isWitness && mine && jok(r)) {
    pthread_mutex_lock(&g_mu);
    // saved for the next start, which mounts the plugin only for a registered membership
    if (applyWitness(r)) { if (!writeFileSync("rln_witness.json", r)) LOGW("could not save the RLN membership"); }
    else { char path[600]; snprintf(path, sizeof path, "%s/rln_witness.json", g_dir); unlink(path); }
    pthread_mutex_unlock(&g_mu);
  }
  jstring out = (*env)->NewStringUTF(env, r);
  loamrln_free(r);
  return out;
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

// Stats for the copyable Loam stats / the RLN card.
JNIEXPORT jstring JNICALL Java_com_receiverandroid_LogosMessagingModule_nativeRlnStats(JNIEnv *env, jobject thiz) {
  (void)thiz;
  static double s[RING];
  char buf[1600];
  pthread_mutex_lock(&g_mu);
  if (!g_installed) { pthread_mutex_unlock(&g_mu); return (*env)->NewStringUTF(env, g_dir[0] ? "{\"installed\":false,\"why\":\"rlnInstall ran but the identity could not be loaded\"}" : "{\"installed\":false,\"why\":\"rlnInstall never ran in this process\"}"); }
  int n = g_proofs < RING ? (int)g_proofs : RING;
  memcpy(s, g_ms, sizeof(double) * n);
  uint64_t epochNow = (uint64_t)(nowMs() / 1000) / EPOCH_SEC;
  uint64_t used = epochNow == g_allocEpoch ? g_allocUsed : 0;
  int64_t endsIn = (int64_t)((epochNow + 1) * EPOCH_SEC) - nowMs() / 1000;
  snprintf(buf, sizeof buf,
      "{\"installed\":true,\"proving\":%s,\"identity\":\"%s\",\"commitment\":\"%.16s\",\"commitmentFull\":\"%s\",\"rateLimit\":%d,"
      "\"membership\":{\"registered\":%s,\"leaf\":%lld,\"state\":\"%s\",\"expiresMs\":%lld,\"checkedMs\":%lld,\"members\":%d,\"root\":\"%.16s\",\"rootOk\":%llu,\"rootStale\":%llu},"
      "\"epoch\":{\"index\":%llu,\"used\":%llu,\"remaining\":%llu,\"endsInSec\":%lld},"
      "\"proofs\":%llu,\"errors\":%llu,\"exhausted\":%llu,\"validates\":%llu,\"initMs\":%.0f,\"lastMs\":%.0f,"
      "\"meanMs\":%.0f,\"maxMs\":%.0f,\"queueMax\":%d,\"lastError\":\"%s\"",
      g_proving ? "true" : "false", g_regLeaf >= 0 ? "registered" : "unregistered", g_commitment, g_commitment, g_regRate,
      g_regLeaf >= 0 ? "true" : "false", (long long)g_regLeaf, g_regState, (long long)g_regExpiresMs, (long long)g_regAtMs,
      g_regMembers, g_regRoot, (unsigned long long)g_rootOk, (unsigned long long)g_rootStale,
      (unsigned long long)epochNow, (unsigned long long)used,
      (unsigned long long)(used >= (uint64_t)g_regRate ? 0 : g_regRate - used), (long long)endsIn,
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
