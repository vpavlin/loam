// Host test of Loam's storage JNI glue (jni/logos_storage_ffi.c) against a host libstorage v0.6:
// a minimal fake JNIEnv (strings + string arrays only) and the StorageEngine call order.
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define P Java_xyz_vpavlin_loam_storage_StorageNative_
#define F_(p, n) p##n
#define F__(p, n) F_(p, n)
#define F(n) F__(P, n)
jlong F(storageNew)(JNIEnv *, jobject, jstring);
jstring F(storageStart)(JNIEnv *, jobject, jlong);
jstring F(storageStop)(JNIEnv *, jobject, jlong);
jstring F(storageSpr)(JNIEnv *, jobject, jlong);
jstring F(storageDebug)(JNIEnv *, jobject, jlong);
jstring F(storageDestroy)(JNIEnv *, jobject, jlong);
jstring F(storageVersion)(JNIEnv *, jobject, jlong);
jstring F(storageDownloadManifest)(JNIEnv *, jobject, jlong, jstring);
jstring F(storageDownloadInit)(JNIEnv *, jobject, jlong, jstring, jlong, jboolean);
jstring F(storageDownloadStream)(JNIEnv *, jobject, jlong, jstring, jlong, jboolean, jstring);
jstring F(storageDownloadCancel)(JNIEnv *, jobject, jlong, jstring);
jstring F(storageConnect)(JNIEnv *, jobject, jlong, jstring, jobjectArray);
jstring F(storageDisconnectAll)(JNIEnv *, jobject, jlong);
jstring F(storageExists)(JNIEnv *, jobject, jlong, jstring);

// strings are plain char*; an "array" is {n, char*[]}
typedef struct { int n; const char *v[8]; } Arr;
static jstring NewStringUTF(JNIEnv *e, const char *s) { (void)e; return (jstring)strdup(s); }
static const char *GetStringUTFChars(JNIEnv *e, jstring s, jboolean *c) { (void)e; (void)c; return (const char *)s; }
static void ReleaseStringUTFChars(JNIEnv *e, jstring s, const char *c) { (void)e; (void)s; (void)c; }
static jsize GetArrayLength(JNIEnv *e, jarray a) { (void)e; return ((Arr *)a)->n; }
static jobject GetObjectArrayElement(JNIEnv *e, jobjectArray a, jsize i) { (void)e; return (jobject)((Arr *)a)->v[i]; }
static void DeleteLocalRef(JNIEnv *e, jobject o) { (void)e; (void)o; }

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
#define S(x) ((jstring)(x))
static void show(const char *what, jstring r, double t0) { printf("%-18s %5.1fs %.300s\n", what, now() - t0, (const char *)r); fflush(stdout); }

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: harness <cfg.json> <cid> <vpsPeer> <vpsAddr> [dl-path]\n"); return 2; }
    struct JNINativeInterface_ fn; memset(&fn, 0, sizeof fn);
    fn.NewStringUTF = NewStringUTF; fn.GetStringUTFChars = GetStringUTFChars; fn.ReleaseStringUTFChars = ReleaseStringUTFChars;
    fn.GetArrayLength = GetArrayLength; fn.GetObjectArrayElement = GetObjectArrayElement; fn.DeleteLocalRef = DeleteLocalRef;
    const struct JNINativeInterface_ *pfn = &fn; JNIEnv *env = (JNIEnv *)&pfn;
    FILE *f = fopen(argv[1], "r"); char cfg[16384]; size_t n = fread(cfg, 1, sizeof cfg - 1, f); cfg[n] = 0; fclose(f);
    double t0 = now();
    jlong ctx = F(storageNew)(env, NULL, S(cfg));
    printf("storageNew         %5.1fs ctx=%s\n", now() - t0, ctx ? "ok" : "FAILED"); if (!ctx) return 1;
    show("version", F(storageVersion)(env, NULL, ctx), t0);
    show("start", F(storageStart)(env, NULL, ctx), t0);
    show("spr", F(storageSpr)(env, NULL, ctx), t0);
    show("manifest (DHT)", F(storageDownloadManifest)(env, NULL, ctx, S(argv[2])), t0);
    Arr a = { 1, { argv[4] } };
    show("connect vps", F(storageConnect)(env, NULL, ctx, S(argv[3]), (jobjectArray)&a), t0);
    if (argc > 5) {
        show("download_init", F(storageDownloadInit)(env, NULL, ctx, S(argv[2]), 65536, JNI_FALSE), t0);
        show("download_stream", F(storageDownloadStream)(env, NULL, ctx, S(argv[2]), 65536, JNI_FALSE, S(argv[5])), t0);
        struct stat st; printf("file size          %lld\n", stat(argv[5], &st) == 0 ? (long long)st.st_size : -1LL);
        show("exists", F(storageExists)(env, NULL, ctx, S(argv[2])), t0);
        show("cancel", F(storageDownloadCancel)(env, NULL, ctx, S(argv[2])), t0);
    }
    if (!getenv("NO_DISCONNECT")) show("disconnect_all", F(storageDisconnectAll)(env, NULL, ctx), t0);
    if (getenv("WAIT_AFTER")) { sleep(atoi(getenv("WAIT_AFTER"))); printf("waited %ss, still alive\n", getenv("WAIT_AFTER")); fflush(stdout); }
    show("stop", F(storageStop)(env, NULL, ctx), t0);
    show("destroy", F(storageDestroy)(env, NULL, ctx), t0);
    return 0;
}
