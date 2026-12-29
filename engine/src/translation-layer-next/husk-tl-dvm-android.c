/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Java apps on Husk's Dalvik runtime: the natives of Husk's Java framework (husk.Native, android.opengl.GLES20), the GL thread a
 * GLSurfaceView's renderer runs on, the touch queue, and the driver that starts an app (husk.AppRunner).
 *
 * The framework itself is Java (src/java-framework): Activity, View, Handler and the rest are classes run by the interpreter. What
 * they cannot do in Java is here.
 */
#define _DARWIN_C_SOURCE
#include "husk-tl-dvm-javaapp.h"
#include "husk-tl-dvm-gl.h"
#include "husk-tl-aosp.h"
#include "husk-tl-dvm.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "husk-tl-bionic.h"
#include "husk-tl-egl.h"
#include "husk-tl-internal.h"
#include "husk-tl-ld.h"


/* Display refresh rate: the host passes the screen's maximumFramesPerSecond as TL_REFRESH_HZ
 * (120 on ProMotion); default 60 keeps upstream behaviour when unset. */
static int tl_refresh_hz(void)
{
    static int hz;
    if (!hz) { const char *e = getenv("TL_REFRESH_HZ"); hz = e ? atoi(e) : 60; if (hz < 30) hz = 30; if (hz > 240) hz = 240; }
    return hz;
}
static int64_t tl_vsync_ns(void) { return 1000000000ll / tl_refresh_hz(); }

void tl_nwindow_configure(int w, int h, void *layer);
void *tl_nwindow_get(void);

static struct {
    tl_javaapp_config cfg;
    char apk[1024], data[512], ext[512], pkg[200], activity[260], application[260], frame_dir[512], angle_egl[600], angle_gles[600];
    pthread_mutex_t q_lock;
    int32_t q[4096]; int qn;                    /* packed input events: phase, id, x bits, y bits */
    atomic_ulong frames;
    atomic_bool ended, paused, render_requested;
    jobj *gl_view, *gl_renderer;
    int gl_version;
    pthread_t gl_thread, app_thread;
    bool gl_started, app_started, gl_thread_started;   /* gl_started: the app's GLSurfaceView renderer was handed over (N_startGL) */
    jobj *content;
    char fwres[1024];
    tl_zip fwres_zip; bool fwres_tried, fwres_ok;
    pthread_mutex_t t_lock;
    char **text; int ntext, ctext;              /* typed text waiting for Native.pollText: "t<text>", "d", "e", "h" */
    int insets[5];                              /* left, top, right, bottom, keyboard */
} A = { .q_lock = PTHREAD_MUTEX_INITIALIZER, .t_lock = PTHREAD_MUTEX_INITIALIZER };

static jvalue L(void *p) { jvalue v; v.j = 0; v.l = p; return v; }
static jvalue I(int32_t i) { jvalue v; v.j = (uint32_t)i; return v; }
static jvalue J(int64_t j) { jvalue v; v.j = j; return v; }
static jvalue F(float f) { jvalue v; v.j = 0; v.f = f; return v; }

/* ================================================================== GL helpers for the generated natives */

void *gl_fn(const char *name) { return tl_egl_resolve(name); }

const char *gl_str(jobj *s) { return s ? tl_jni_string(s) : NULL; }

void *gl_array(jobj *arr, int32_t offset)
{
    if (!arr) return NULL;
    if (arr->kind == TL_K_PRIM_ARRAY) return (uint8_t *)arr->arr.data + (size_t)offset * arr->arr.esz;
    return NULL;
}

/* A java.nio buffer's address: a direct one's memory, or a heap one's backing array, from its position. */
void *gl_buffer(jobj *b)
{
    if (!b) return NULL;
    static dvm_field *f_addr, *f_pos, *f_shift;
    dvm_class *bc = dvm_class_of(dvm_class_named("java/nio/Buffer"));
    if (!f_addr && bc) { f_addr = dvm_find_field(bc, "address", false); f_pos = dvm_find_field(bc, "position", false); f_shift = dvm_find_field(bc, "_elementSizeShift", false); }
    if (!f_addr) return NULL;
    jvalue *s = dvm_slots(b);
    int64_t addr = s[f_addr->slot].j;
    int32_t pos = f_pos ? s[f_pos->slot].i : 0, shift = f_shift ? s[f_shift->slot].i : 0;
    if (addr) return (void *)(uintptr_t)(addr + ((int64_t)pos << shift));
    /* a heap buffer: hb (its array) and offset, on the concrete class */
    dvm_class *c = dvm_class_of(dvm_object_class(b));
    dvm_field *hb = c ? dvm_find_field(c, "hb", false) : NULL, *off = c ? dvm_find_field(c, "offset", false) : NULL;
    if (!hb) return NULL;
    jobj *arr = s[hb->slot].l;
    if (!arr || arr->kind != TL_K_PRIM_ARRAY) return NULL;
    int32_t o = off ? s[off->slot].i : 0;
    return (uint8_t *)arr->arr.data + ((int64_t)(o + pos) << shift);
}

/* ---- the GLES20 calls that hand back strings, written by hand */

static jobj *jstr(const char *s) { return dvm_new_string_utf8(s ? s : ""); }
#define NAT(fn) static bool fn(jobj *self, const jvalue *a, jvalue *ret)

NAT(G_glGetString)
{
    (void)self;
    const unsigned char *(*f)(uint32_t) = gl_fn("glGetString");
    const unsigned char *s = f ? f((uint32_t)a[0].i) : NULL;
    *ret = L(s ? jstr((const char *)s) : NULL);
    return true;
}
static jobj *info_log(const char *getiv, const char *getlog, int32_t obj)
{
    void (*iv)(uint32_t, uint32_t, int32_t *) = gl_fn(getiv);
    void (*lg)(uint32_t, int32_t, int32_t *, char *) = gl_fn(getlog);
    int32_t len = 0;
    if (iv) iv((uint32_t)obj, 0x8B84 /* GL_INFO_LOG_LENGTH */, &len);
    if (len <= 0 || !lg) return jstr("");
    char *buf = calloc(1, (size_t)len + 1);
    lg((uint32_t)obj, len, NULL, buf);
    jobj *r = jstr(buf);
    free(buf);
    return r;
}
NAT(G_glGetProgramInfoLog) { (void)self; *ret = L(info_log("glGetProgramiv", "glGetProgramInfoLog", a[0].i)); return true; }
NAT(G_glGetShaderInfoLog) { (void)self; *ret = L(info_log("glGetShaderiv", "glGetShaderInfoLog", a[0].i)); return true; }
NAT(G_glGetShaderSource)
{
    (void)self;
    void (*f)(uint32_t, int32_t, int32_t *, char *) = gl_fn("glGetShaderSource");
    char buf[65536] = "";
    if (f) f((uint32_t)a[0].i, sizeof(buf), NULL, buf);
    *ret = L(jstr(buf));
    return true;
}
static jobj *active(const char *fn, int32_t program, int32_t index, int32_t *size, int32_t *type)
{
    void (*f)(uint32_t, uint32_t, int32_t, int32_t *, int32_t *, uint32_t *, char *) = gl_fn(fn);
    char name[512] = ""; int32_t len = 0, sz = 0; uint32_t ty = 0;
    if (f) f((uint32_t)program, (uint32_t)index, sizeof(name), &len, &sz, &ty, name);
    if (size) *size = sz;
    if (type) *type = (int32_t)ty;
    return jstr(name);
}
NAT(G_glGetActiveAttrib6)
{
    (void)self;
    *ret = L(active("glGetActiveAttrib", a[0].i, a[1].i, gl_array(a[2].l, a[3].i), gl_array(a[4].l, a[5].i)));
    return true;
}
NAT(G_glGetActiveAttrib4) { (void)self; *ret = L(active("glGetActiveAttrib", a[0].i, a[1].i, gl_buffer(a[2].l), gl_buffer(a[3].l))); return true; }
NAT(G_glGetActiveUniform6)
{
    (void)self;
    *ret = L(active("glGetActiveUniform", a[0].i, a[1].i, gl_array(a[2].l, a[3].i), gl_array(a[4].l, a[5].i)));
    return true;
}
NAT(G_glGetActiveUniform4) { (void)self; *ret = L(active("glGetActiveUniform", a[0].i, a[1].i, gl_buffer(a[2].l), gl_buffer(a[3].l))); return true; }
static void active11(const char *fn, const jvalue *a)
{
    void (*f)(uint32_t, uint32_t, int32_t, int32_t *, int32_t *, uint32_t *, char *) = gl_fn(fn);
    if (f) f((uint32_t)a[0].i, (uint32_t)a[1].i, a[2].i, gl_array(a[3].l, a[4].i), gl_array(a[5].l, a[6].i), gl_array(a[7].l, a[8].i), gl_array(a[9].l, a[10].i));
}
NAT(G_glGetActiveAttrib11) { (void)self; (void)ret; active11("glGetActiveAttrib", a); return true; }
NAT(G_glGetActiveUniform11) { (void)self; (void)ret; active11("glGetActiveUniform", a); return true; }

NAT(G_glShaderSource)
{
    (void)self; (void)ret;
    void (*f)(uint32_t, int32_t, const char *const *, const int32_t *) = gl_fn("glShaderSource");
    const char *src = gl_str(a[1].l);
    if (f && src) f((uint32_t)a[0].i, 1, &src, NULL);
    return true;
}

static const gl_native k_gles_special[] = {
    { "glShaderSource", "(ILjava/lang/String;)V", G_glShaderSource },
    { "glGetString", "(I)Ljava/lang/String;", G_glGetString },
    { "glGetProgramInfoLog", "(I)Ljava/lang/String;", G_glGetProgramInfoLog },
    { "glGetShaderInfoLog", "(I)Ljava/lang/String;", G_glGetShaderInfoLog },
    { "glGetShaderSource", "(I)Ljava/lang/String;", G_glGetShaderSource },
    { "glGetActiveAttrib", "(II[II[II)Ljava/lang/String;", G_glGetActiveAttrib6 },
    { "glGetActiveAttrib", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", G_glGetActiveAttrib4 },
    { "glGetActiveUniform", "(II[II[II)Ljava/lang/String;", G_glGetActiveUniform6 },
    { "glGetActiveUniform", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", G_glGetActiveUniform4 },
    { "glGetActiveAttrib", "(III[II[II[II[BI)V", G_glGetActiveAttrib11 },
    { "glGetActiveUniform", "(III[II[II[II[BI)V", G_glGetActiveUniform11 },
    { NULL, NULL, NULL },
};

/* ================================================================== husk.Native */

NAT(N_log)
{
    (void)self; (void)ret;
    static const char lv[] = "??VDIWEF";
    int p = a[0].i;
    tl_log_line("%c/%s: %s", p >= 0 && p < 8 ? lv[p] : '?', tl_jni_string(a[1].l) ? tl_jni_string(a[1].l) : "", tl_jni_string(a[2].l) ? tl_jni_string(a[2].l) : "");
    return true;
}
/* Assets: the app's APK first, then its splits and asset packs (a Play install keeps a game's data in an install-time asset pack). */
static const tl_zip_entry *asset_find(const char *n, const tl_zip **zout)
{
    /* "/lib/x.so": a file from the APK's root (openNonAssetFd), which asset names never start with */
    char path[1024]; if (n && n[0] == '/') snprintf(path, sizeof(path), "%s", n + 1); else snprintf(path, sizeof(path), "assets/%s", n ? n : "");
    for (int i = 0; i < 16; i++) {
        const tl_zip *z = tl_ld_apk_at(i);
        if (!z) { if (i == 0) continue; break; }
        const tl_zip_entry *e = tl_zip_find(z, path);
        if (e) { if (zout) *zout = z; return e; }
    }
    return NULL;
}
NAT(N_readAsset)
{
    (void)self;
    const tl_zip *z = NULL;
    const tl_zip_entry *e = asset_find(tl_jni_string(a[0].l), &z);
    if (!e) { *ret = L(NULL); return true; }
    const uint8_t *d; size_t len; bool owned; char err[160];
    if (!tl_zip_data(z, e, (size_t)1 << 30, &d, &len, &owned, err, sizeof(err))) { *ret = L(NULL); return true; }
    jobj *arr = tl_jni_new_prim_array('B', (uint32_t)len);
    arr->refs = 1u << 30;
    memcpy(arr->arr.data, d, len);
    tl_zip_release(d, owned);
    *ret = L(arr);
    return true;
}
NAT(N_listAssets)
{
    (void)self;
    const char *dir = tl_jni_string(a[0].l);
    char prefix[1024]; snprintf(prefix, sizeof(prefix), "assets/%s%s", dir ? dir : "", dir && *dir ? "/" : "");
    size_t pl = strlen(prefix);
    char **names = NULL; int n = 0, cap = 0;
    for (int zi = 0; zi < 16; zi++) {
        const tl_zip *z = tl_ld_apk_at(zi);
        if (!z) { if (zi == 0) continue; break; }
        for (size_t i = 0; i < z->count; i++) {
            const char *en = z->entries[i].name;
            if (strncmp(en, prefix, pl)) continue;
            const char *rest = en + pl;
            if (!*rest) continue;
            size_t l = strcspn(rest, "/");
            bool dup = false;
            for (int k = 0; k < n && !dup; k++) dup = strlen(names[k]) == l && !strncmp(names[k], rest, l);
            if (dup) continue;
            if (n == cap) { cap = cap ? cap * 2 : 32; names = realloc(names, (size_t)cap * sizeof(*names)); }
            names[n++] = strndup(rest, l);
        }
    }
    jobj *arr = tl_jni_new_obj_array(tl_jni_class("java/lang/String"), (uint32_t)n);
    arr->cls = tl_jni_class("[Ljava/lang/String;");
    arr->refs = 1u << 30;
    for (int i = 0; i < n; i++) { arr->oarr.v[i] = jstr(names[i]); free(names[i]); }
    free(names);
    *ret = L(arr);
    return true;
}
/* An asset stored (not compressed) can be read straight out of its APK: a file descriptor and offset, as Android gives them. */
NAT(N_assetFd)
{
    (void)self;
    const tl_zip *z = NULL;
    const tl_zip_entry *e = asset_find(tl_jni_string(a[0].l), &z);
    uint64_t data;
    if (!e || e->method != 0 || !tl_zip_data_offset(z, e, &data)) { *ret = J(-1); return true; }
    int fd = z == tl_ld_apk_at(0) ? open(A.apk, O_RDONLY) : dup(z->fd);
    *ret = J(fd < 0 ? -1 : ((int64_t)fd << 40) | (int64_t)data);
    return true;
}
NAT(N_assetLength) { (void)self; const tl_zip_entry *e = asset_find(tl_jni_string(a[0].l), NULL); *ret = J(e ? (int64_t)e->usize : -1); return true; }
NAT(N_dataDir) { (void)self; (void)a; *ret = L(jstr(A.data)); return true; }
NAT(N_externalDir) { (void)self; (void)a; *ret = L(jstr(A.ext)); return true; }
NAT(N_packageName) { (void)self; (void)a; *ret = L(jstr(A.pkg)); return true; }
NAT(N_screenWidth) { (void)self; (void)a; *ret = I(A.cfg.width); return true; }
NAT(N_screenHeight) { (void)self; (void)a; *ret = I(A.cfg.height); return true; }
NAT(N_density) { (void)self; (void)a; *ret = F(A.cfg.density > 0 ? A.cfg.density : 3.0f); return true; }
NAT(N_requestRender) { (void)self; (void)a; (void)ret; atomic_store(&A.render_requested, true); return true; }
NAT(N_setContentView) { (void)self; (void)ret; A.content = a[0].l; return true; }
NAT(N_vibrate) { (void)self; (void)a; (void)ret; if (A.cfg.vibrate) A.cfg.vibrate((int)a[0].j); return true; }
NAT(N_openUrl) { (void)self; (void)ret; const char *u = tl_jni_string(a[0].l); tl_log_line("javaapp: open %s", u ? u : "?"); if (A.cfg.open_url && u) A.cfg.open_url(u); return true; }
/* Process.killProcess with an activity of the app's own on its way: JNI methods bind to the libraries loaded from here on */
NAT(N_processRestarted) { (void)self; (void)a; (void)ret; void tl_ld_jni_restart(void); tl_ld_jni_restart(); tl_log_line("javaapp: the app restarts its process; JNI methods bind to libraries loaded from now on"); return true; }
NAT(N_exit) { (void)self; (void)a; (void)ret; tl_log_line("javaapp: the app finished"); atomic_store(&A.ended, true); return true; }
NAT(N_uptimeNanos) { (void)self; (void)a; struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); *ret = J((int64_t)t.tv_sec * 1000000000ll + t.tv_nsec); return true; }
NAT(N_registerProcessLoader) { (void)self; *ret = I(dvm_register_process_loader(a[0].l)); return true; }
NAT(N_pollInput)
{
    (void)self; (void)a;
    pthread_mutex_lock(&A.q_lock);
    int n = A.qn / 4;
    if (!n) { pthread_mutex_unlock(&A.q_lock); *ret = L(NULL); return true; }
    jobj *arr = tl_jni_new_prim_array('I', (uint32_t)(1 + A.qn));
    arr->refs = 1u << 30;
    int32_t *v = arr->arr.data;
    v[0] = n;
    memcpy(v + 1, A.q, (size_t)A.qn * 4);
    A.qn = 0;
    pthread_mutex_unlock(&A.q_lock);
    *ret = L(arr);
    return true;
}

/* ---- files in the APKs: 0 the app's, 1 the platform's resources, 2.. the app's splits */
static const tl_zip *apk_n(int n, const char **path)
{
    if (path) *path = NULL;
    if (n == 0) { if (path) *path = A.apk; return tl_ld_apk_at(0); }
    if (n == 1) {
        if (!A.fwres_tried) {
            A.fwres_tried = true;
            char err[160];
            if (A.fwres[0]) A.fwres_ok = tl_zip_open(&A.fwres_zip, A.fwres, err, sizeof(err));
            if (!A.fwres_ok) tl_log_line("javaapp: no platform resources (%s): %s", A.fwres[0] ? A.fwres : "none given", A.fwres[0] ? err : "-");
        }
        if (path) *path = A.fwres;
        return A.fwres_ok ? &A.fwres_zip : NULL;
    }
    return tl_ld_apk_at(n - 1);
}
const char *tl_ld_queued_split(int i);
void dvm_set_app_loader(jobj *loader);
NAT(N_setAppClassLoader) { (void)self; (void)ret; dvm_set_app_loader(a[0].l); return true; }
/* The NDK's ALooper for a Java Looper's thread: native code that asks for its UI thread's looper (ALooper_forThread) and watches
 * file descriptors on it (Unity 6, GameActivity-style code) has its callbacks run between that thread's messages */
NAT(N_looperPrepare) { (void)self; (void)a; (void)ret; void *(*prep)(int) = tl_bionic_find("ALooper_prepare"); if (prep) prep(0); return true; }
NAT(N_sessionEnded) { (void)self; (void)a; *ret = I(atomic_load(&A.ended) ? 1 : 0); return true; }
NAT(N_looperPoll)
{
    (void)self; (void)a;
    ret->j = 0;
    void *(*cur)(void) = tl_bionic_find("ALooper_forThread");
    int (*poll_all)(int, int *, int *, void **) = tl_bionic_find("ALooper_pollAll");
    if (cur && poll_all && cur()) { poll_all(0, NULL, NULL, NULL); ret->z = true; }
    return true;
}
NAT(N_splitPaths)
{
    (void)self; (void)a;
    int n = 0;
    while (n < 16 && tl_ld_queued_split(n)) n++;
    jobj *arr = tl_jni_new_obj_array(tl_jni_class("java/lang/String"), (uint32_t)n);
    arr->cls = tl_jni_class("[Ljava/lang/String;");
    arr->refs = 1u << 30;
    for (int i = 0; i < n; i++) arr->oarr.v[i] = jstr(tl_ld_queued_split(i));
    *ret = L(arr);
    return true;
}
NAT(N_readApkFile)
{
    (void)self;
    const char *n = tl_jni_string(a[1].l);
    const tl_zip *z = apk_n(a[0].i, NULL);
    const tl_zip_entry *e = z && n ? tl_zip_find(z, n) : NULL;
    if (!e) { *ret = L(NULL); return true; }
    const uint8_t *d; size_t len; bool owned; char err[160];
    if (!tl_zip_data(z, e, (size_t)1 << 30, &d, &len, &owned, err, sizeof(err))) { *ret = L(NULL); return true; }
    jobj *arr = tl_jni_new_prim_array('B', (uint32_t)len);
    arr->refs = 1u << 30;
    memcpy(arr->arr.data, d, len);
    tl_zip_release(d, owned);
    *ret = L(arr);
    return true;
}
NAT(N_apkFileFd)
{
    (void)self;
    const char *n = tl_jni_string(a[1].l), *path;
    const tl_zip *z = apk_n(a[0].i, &path);
    const tl_zip_entry *e = z && n ? tl_zip_find(z, n) : NULL;
    uint64_t data;
    if (!e || e->method != 0 || !tl_zip_data_offset(z, e, &data)) { *ret = J(-1); return true; }
    int fd = path && path[0] ? open(path, O_RDONLY) : dup(z->fd);
    *ret = J(fd < 0 ? -1 : ((int64_t)fd << 40) | (int64_t)data);
    return true;
}
NAT(N_apkFileLength)
{
    (void)self;
    const char *n = tl_jni_string(a[1].l);
    const tl_zip *z = apk_n(a[0].i, NULL);
    const tl_zip_entry *e = z && n ? tl_zip_find(z, n) : NULL;
    *ret = J(e ? (int64_t)e->usize : -1);
    return true;
}
NAT(N_apkPath) { (void)self; (void)a; *ret = L(jstr(A.apk)); return true; }

/* ---- the host keyboard, clipboard, share sheet, orientation, insets */
static void text_push(const char *kind, const char *utf8)
{
    pthread_mutex_lock(&A.t_lock);
    if (A.ntext == A.ctext) { A.ctext = A.ctext ? A.ctext * 2 : 16; A.text = realloc(A.text, (size_t)A.ctext * sizeof(*A.text)); }
    size_t l = strlen(kind) + (utf8 ? strlen(utf8) : 0) + 1;
    char *e = malloc(l);
    snprintf(e, l, "%s%s", kind, utf8 ? utf8 : "");
    A.text[A.ntext++] = e;
    pthread_mutex_unlock(&A.t_lock);
    tl_javaapp_touch(7, 0, 0, 0);
}
void tl_javaapp_text(const char *utf8) { if (utf8 && *utf8) text_push("t", utf8); }
void tl_javaapp_text_delete(void) { text_push("d", NULL); }
void tl_javaapp_text_action(void) { text_push("e", NULL); }
void tl_javaapp_keyboard_closed(void) { text_push("h", NULL); }
void tl_javaapp_documents_picked(const char *const *paths, int n)
{
    for (int i = 0; i < n; i++) if (paths[i] && *paths[i]) text_push("f", paths[i]);
    text_push("F", NULL);
}
void tl_javaapp_set_insets(int l, int t, int r, int b, int ime)
{
    A.insets[0] = l; A.insets[1] = t; A.insets[2] = r; A.insets[3] = b; A.insets[4] = ime;
    tl_javaapp_touch(8, 0, 0, 0);
}
NAT(N_pollText)
{
    (void)self; (void)a;
    pthread_mutex_lock(&A.t_lock);
    int n = A.ntext;
    if (!n) { pthread_mutex_unlock(&A.t_lock); *ret = L(NULL); return true; }
    jobj *arr = tl_jni_new_obj_array(tl_jni_class("java/lang/String"), (uint32_t)n);
    arr->cls = tl_jni_class("[Ljava/lang/String;");
    arr->refs = 1u << 30;
    for (int i = 0; i < n; i++) { arr->oarr.v[i] = jstr(A.text[i]); free(A.text[i]); }
    A.ntext = 0;
    pthread_mutex_unlock(&A.t_lock);
    *ret = L(arr);
    return true;
}
NAT(N_showKeyboard) { (void)self; (void)ret; if (A.cfg.show_keyboard) A.cfg.show_keyboard(a[0].i != 0, a[1].i, a[2].i); else tl_log_line("javaapp: the app asked for the keyboard (%s)", a[0].i ? "show" : "hide"); return true; }
NAT(N_setClipboard) { (void)self; (void)ret; const char *t = tl_jni_string(a[0].l); if (A.cfg.set_clipboard) A.cfg.set_clipboard(t ? t : ""); return true; }
NAT(N_getClipboard)
{
    (void)self; (void)a;
    char *t = A.cfg.get_clipboard ? A.cfg.get_clipboard() : NULL;
    *ret = L(t ? jstr(t) : NULL);
    free(t);
    return true;
}
NAT(N_share) { (void)self; (void)ret; const char *t = tl_jni_string(a[0].l); tl_log_line("javaapp: share %.80s", t ? t : ""); if (A.cfg.share && t) A.cfg.share(t); return true; }
NAT(N_pickDocuments)
{
    (void)self; (void)ret;
    const char *t = tl_jni_string(a[0].l);
    tl_log_line("javaapp: file picker for %s%s", t ? t : "*/*", a[1].i ? " (several)" : "");
    if (A.cfg.pick_documents) A.cfg.pick_documents(t ? t : "*/*", a[1].i != 0);
    else tl_javaapp_documents_picked(NULL, 0);     /* no picker here (host tests): the user backed out */
    return true;
}
NAT(N_setOrientation) { (void)self; (void)ret; if (A.cfg.set_orientation) A.cfg.set_orientation(a[0].i); return true; }
NAT(N_nightMode) { (void)self; (void)a; jvalue v; v.j = A.cfg.night_mode ? 1 : 0; *ret = v; return true; }
/* 24-hour time as the phone's region and Settings > General > Date & Time choose it: the locale's hour pattern ("j") has no am/pm */
NAT(N_is24Hour)
{
    (void)self; (void)a;
    bool h24 = true;
    CFLocaleRef loc = CFLocaleCopyCurrent();
    CFStringRef f = loc ? CFDateFormatterCreateDateFormatFromTemplate(NULL, CFSTR("j"), 0, loc) : NULL;
    if (f) { h24 = CFStringFind(f, CFSTR("a"), 0).location == kCFNotFound; CFRelease(f); }
    if (loc) CFRelease(loc);
    jvalue v; v.j = h24; *ret = v;
    return true;
}
NAT(N_insets)
{
    (void)self; (void)a;
    jobj *arr = tl_jni_new_prim_array('I', 5);
    arr->refs = 1u << 30;
    memcpy(arr->arr.data, A.insets, sizeof(A.insets));
    *ret = L(arr);
    return true;
}

static void *gl_main(void *arg);
NAT(N_startGL)
{
    void tl_thread_altstack(void); tl_thread_altstack();
    (void)self; (void)ret;
    /* a second GLSurfaceView (an activity that replaced the first: DELTARUNE's chapters) takes the screen: the render thread sees
       the new renderer and gives it a context of its own */
    if (A.gl_started && A.gl_view == a[0].l) return true;
    if (A.gl_started) tl_log_line("javaapp: a new GL view takes the screen");
    A.gl_version = a[2].i; A.gl_view = a[0].l;
    A.gl_started = true;
    /* the render thread picks it up; released after the version and view, so it never sees the renderer without them */
    __atomic_store_n(&A.gl_renderer, a[1].l, __ATOMIC_RELEASE);
    return true;
}

static const struct { const char *name, *sig; dvm_native_fn fn; } k_native[] = {
    { "log", "(ILjava/lang/String;Ljava/lang/String;)V", N_log },
    { "readAsset", "(Ljava/lang/String;)[B", N_readAsset },
    { "listAssets", "(Ljava/lang/String;)[Ljava/lang/String;", N_listAssets },
    { "assetFd", "(Ljava/lang/String;)J", N_assetFd },
    { "assetLength", "(Ljava/lang/String;)J", N_assetLength },
    { "dataDir", "()Ljava/lang/String;", N_dataDir },
    { "externalDir", "()Ljava/lang/String;", N_externalDir },
    { "packageName", "()Ljava/lang/String;", N_packageName },
    { "screenWidth", "()I", N_screenWidth },
    { "screenHeight", "()I", N_screenHeight },
    { "density", "()F", N_density },
    { "startGL", "(Ljava/lang/Object;Ljava/lang/Object;I)V", N_startGL },
    { "requestRender", "()V", N_requestRender },
    { "setContentView", "(Ljava/lang/Object;)V", N_setContentView },
    { "pollInput", "()[I", N_pollInput },
    { "vibrate", "(J)V", N_vibrate },
    { "openUrl", "(Ljava/lang/String;)V", N_openUrl },
    { "exit", "()V", N_exit },
    { "processRestarted", "()V", N_processRestarted },
    { "uptimeNanos", "()J", N_uptimeNanos },
    { "registerProcessLoader", "(Ljava/lang/ClassLoader;)Z", N_registerProcessLoader },
    { "readApkFile", "(ILjava/lang/String;)[B", N_readApkFile },
    { "splitPaths", "()[Ljava/lang/String;", N_splitPaths },
    { "nativeLooperPrepare", "()V", N_looperPrepare },
    { "nativeLooperPoll", "()Z", N_looperPoll },
    { "sessionEnded", "()Z", N_sessionEnded },
    { "setAppClassLoader", "(Ljava/lang/ClassLoader;)V", N_setAppClassLoader },
    { "apkFileFd", "(ILjava/lang/String;)J", N_apkFileFd },
    { "apkFileLength", "(ILjava/lang/String;)J", N_apkFileLength },
    { "apkPath", "()Ljava/lang/String;", N_apkPath },
    { "pollText", "()[Ljava/lang/String;", N_pollText },
    { "showKeyboard", "(ZII)V", N_showKeyboard },
    { "setClipboard", "(Ljava/lang/String;)V", N_setClipboard },
    { "getClipboard", "()Ljava/lang/String;", N_getClipboard },
    { "share", "(Ljava/lang/String;)V", N_share },
    { "pickDocuments", "(Ljava/lang/String;Z)V", N_pickDocuments },
    { "setOrientation", "(I)V", N_setOrientation },
    { "insets", "()[I", N_insets },
    { "nightMode", "()Z", N_nightMode },
    { "is24Hour", "()Z", N_is24Hour },
    { NULL, NULL, NULL },
};

static dvm_native_fn egl_native_lookup(const char *name, const char *sig);
dvm_native_fn dvm_android_native(const char *cls, const char *name, const char *sig);
dvm_native_fn tl_gfx_native(const char *name, const char *sig);
dvm_native_fn tl_audio_native(const char *name, const char *sig);
dvm_native_fn tl_sensors_native(const char *name, const char *sig);
dvm_native_fn tl_sqlite_native(const char *name, const char *sig);
dvm_native_fn tl_media_native(const char *name, const char *sig);
dvm_native_fn tl_web_native(const char *name, const char *sig);
bool tl_web_any_visible(void);
dvm_native_fn dvm_android_native(const char *cls, const char *name, const char *sig)
{
    if (!strcmp(cls, "husk/Sqlite")) return tl_sqlite_native(name, sig);
    if (!strcmp(cls, "husk/MediaCodecNative")) return tl_media_native(name, sig);
    if (!strcmp(cls, "husk/Web")) return tl_web_native(name, sig);
    if (!strcmp(cls, "husk/Sensors")) return tl_sensors_native(name, sig);
    if (!strcmp(cls, "husk/Gfx")) return tl_gfx_native(name, sig);
    if (!strcmp(cls, "husk/Audio")) return tl_audio_native(name, sig);
    if (!strcmp(cls, "husk/EGLNative")) {
        return egl_native_lookup(name, sig);
    }
    if (!strcmp(cls, "husk/Native")) {
        for (int i = 0; k_native[i].name; i++) if (!strcmp(k_native[i].name, name) && !strcmp(k_native[i].sig, sig)) return k_native[i].fn;
    } else if (!strcmp(cls, "android/opengl/GLES20")) {
        for (int i = 0; k_gles_special[i].name; i++) if (!strcmp(k_gles_special[i].name, name) && !strcmp(k_gles_special[i].sig, sig)) return k_gles_special[i].fn;
        for (int i = 0; k_gles20[i].name; i++) if (!strcmp(k_gles20[i].name, name) && !strcmp(k_gles20[i].sig, sig)) return k_gles20[i].fn;
    } else if (!strncmp(cls, "android/opengl/GLES3", 20) || !strncmp(cls, "android/opengl/GLES1", 20)) {
        const char *v = cls + 19;
        const gl_native *t = !strcmp(v, "30") ? k_gles30 : !strcmp(v, "31") ? k_gles31 : !strcmp(v, "32") ? k_gles32 : !strcmp(v, "10") ? k_gles10
                           : !strcmp(v, "10Ext") ? k_gles10ext : !strcmp(v, "11") ? k_gles11 : !strcmp(v, "11Ext") ? k_gles11ext : NULL;
        for (int i = 0; t && t[i].name; i++) if (!strcmp(t[i].name, name) && !strcmp(t[i].sig, sig)) return t[i].fn;
    }
    return NULL;
}

/* ================================================================== the GL thread */

typedef void *EGLDisplay, *EGLSurface, *EGLContext, *EGLConfig;
typedef int32_t EGLint;
#define EGL_NONE 0x3038

static int64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec; }

/* ---- frame metering (ALink-style buckets): swap-to-swap intervals bucketed, per-stage costs
 * (UI upload, video upload, layer composite, swap) summed overall and for slow frames, layer
 * hit/miss counters. One summary line every ~5 s of presented frames. There is no perf
 * interface for the Java-app path (husk_unity_perf covers the Unity/Cocos/GM/Godot engines),
 * so this logs, and tl_compositor_perf_snapshot below exposes the last window for a future
 * host fps readout. All PF fields are render-thread only; the counters other threads bump
 * are atomic. */
static atomic_ulong g_layer_hit, g_layer_upload, g_layer_miss, g_layer_stale, g_layer_drop;
static atomic_ullong g_video_upload_ns;
static atomic_ulong g_perf_fps_x10, g_perf_mean_us, g_perf_max_us;
static struct {
    int64_t last_swap, report_at;
    unsigned frames, bucket[5];                 /* <8, 8-16, 16-33, 33-50, >50 ms */
    int64_t sum_ui, sum_vid, sum_lay, sum_swap, sum_comp, max_comp;
    unsigned slow;                              /* composite over one 60 Hz frame */
    int64_t slow_ui, slow_vid, slow_lay, slow_swap;
    unsigned holds, hold_timeouts;
    unsigned long dropped_ticks;
    int pace_div, good_windows;                 /* thermal governor: 1, 2 or 4 (120->60->30) */
} PF = { .pace_div = 1 };
void tl_compositor_perf_snapshot(double *fps, double *mean_ms, double *max_ms)
{
    if (fps) *fps = atomic_load(&g_perf_fps_x10) / 10.0;
    if (mean_ms) *mean_ms = atomic_load(&g_perf_mean_us) / 1000.0;
    if (max_ms) *max_ms = atomic_load(&g_perf_max_us) / 1000.0;
}
static void pf_frame(int64_t ui_ns, int64_t vid_ns, int64_t lay_ns, int64_t swap_ns, int64_t comp_ns)
{
    int64_t now = now_ns();
    if (PF.last_swap) {
        int64_t iv = now - PF.last_swap;
        PF.bucket[iv < 8000000ll ? 0 : iv < 16000000ll ? 1 : iv < 33000000ll ? 2 : iv < 50000000ll ? 3 : 4]++;
    }
    PF.last_swap = now;
    PF.frames++;
    PF.sum_ui += ui_ns; PF.sum_vid += vid_ns; PF.sum_lay += lay_ns; PF.sum_swap += swap_ns; PF.sum_comp += comp_ns;
    if (comp_ns > PF.max_comp) PF.max_comp = comp_ns;
    if (comp_ns > 16666666ll) { PF.slow++; PF.slow_ui += ui_ns; PF.slow_vid += vid_ns; PF.slow_lay += lay_ns; PF.slow_swap += swap_ns; }
    if (!PF.report_at) { PF.report_at = now; return; }
    if (now - PF.report_at < 5000000000ll || PF.frames < 30) return;
    double secs = (now - PF.report_at) / 1e9, n = PF.frames;
    atomic_store(&g_perf_fps_x10, (unsigned long)(n / secs * 10));
    atomic_store(&g_perf_mean_us, (unsigned long)(PF.sum_comp / n / 1000));
    atomic_store(&g_perf_max_us, (unsigned long)(PF.max_comp / 1000));
    unsigned long hit = atomic_exchange(&g_layer_hit, 0), up = atomic_exchange(&g_layer_upload, 0);
    unsigned long miss = atomic_exchange(&g_layer_miss, 0), stale = atomic_exchange(&g_layer_stale, 0);
    unsigned long drop = atomic_exchange(&g_layer_drop, 0);
    double sn = PF.slow ? PF.slow : 1;
    tl_log_line("perf: %.1f fps pace/%d iv<8:%u 8-16:%u 16-33:%u 33-50:%u >50:%u | avg ms ui %.2f vid %.2f lay %.2f swap %.2f comp %.2f max %.2f | slow %u (ui %.2f vid %.2f lay %.2f swap %.2f) | layers hit %lu up %lu miss %lu stale %lu drop %lu | hold %u timeout %u dropped-ticks %lu",
        n / secs, PF.pace_div, PF.bucket[0], PF.bucket[1], PF.bucket[2], PF.bucket[3], PF.bucket[4],
        PF.sum_ui / n / 1e6, PF.sum_vid / n / 1e6, PF.sum_lay / n / 1e6, PF.sum_swap / n / 1e6,
        PF.sum_comp / n / 1e6, PF.max_comp / 1e6, PF.slow,
        PF.slow_ui / sn / 1e6, PF.slow_vid / sn / 1e6, PF.slow_lay / sn / 1e6, PF.slow_swap / sn / 1e6,
        hit, up, miss, stale, drop, PF.holds, PF.hold_timeouts, PF.dropped_ticks);
    /* Thermal governor on our own composite cost (not content fps: a 30 fps video is not
     * heat). Sustained slow composites step the pacing down 120->60->30; two clean windows
     * step it back up. No ObjC thermalState from this C file: frame time is the proxy. */
    if (PF.slow * 10 > PF.frames * 3 && PF.pace_div < 4) {
        PF.pace_div *= 2; PF.good_windows = 0;
        tl_log_line("perf: composite slow in %u/%u frames, pacing down to /%d", PF.slow, PF.frames, PF.pace_div);
    } else if (PF.slow * 20 < PF.frames && PF.pace_div > 1) {
        if (++PF.good_windows >= 2) { PF.pace_div /= 2; PF.good_windows = 0; tl_log_line("perf: pacing back up to /%d", PF.pace_div); }
    } else PF.good_windows = 0;
    PF.report_at = now; PF.frames = 0; PF.slow = 0;
    memset(PF.bucket, 0, sizeof(PF.bucket));
    PF.sum_ui = PF.sum_vid = PF.sum_lay = PF.sum_swap = PF.sum_comp = PF.max_comp = 0;
    PF.slow_ui = PF.slow_vid = PF.slow_lay = PF.slow_swap = 0;
    PF.holds = PF.hold_timeouts = 0; PF.dropped_ticks = 0;
}

static void log_pending(const char *where)
{
    char buf[600];
    if (tl_dvm_describe_pending(buf, sizeof(buf))) tl_log_line("javaapp: %s threw %s", where, buf);
    tl_jni_clear();
}

/* ---- the view system's frame, drawn over whatever the app's GL drew (its own context, so the app's GL state is never touched) */

bool tl_ui_frame_take(const uint8_t **px, int *w, int *h, bool *any, int dirty[4], bool *has_dirty);
void tl_ui_frame_done(void);
bool tl_ui_has_frame(void);
void tl_ui_frame_reset(void);

typedef struct {
    uint32_t prog, tex, vbo;
    int tw, th;
    uint8_t *shadow;                /* CPU copy of what the texture holds, for dirty-band uploads */
    bool shadow_valid;              /* false after a full-frame upload that skipped the shadow copy */
} overlay;

static uint32_t ov_shader(uint32_t kind, const char *src)
{
    uint32_t (*create)(uint32_t) = gl_fn("glCreateShader");
    void (*source)(uint32_t, int32_t, const char *const *, const int32_t *) = gl_fn("glShaderSource");
    void (*compile)(uint32_t) = gl_fn("glCompileShader");
    uint32_t sh = create(kind);
    source(sh, 1, &src, NULL);
    compile(sh);
    return sh;
}

static void ov_init_flip(overlay *o, bool bottom_up)
{
    static const char *vs_top = "attribute vec2 p; varying vec2 t; void main() { t = vec2((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5); gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *vs_bottom = "attribute vec2 p; varying vec2 t; void main() { t = vec2((p.x + 1.0) * 0.5, (1.0 + p.y) * 0.5); gl_Position = vec4(p, 0.0, 1.0); }";
    const char *vs = bottom_up ? vs_bottom : vs_top;
    static const char *fs = "precision mediump float; uniform sampler2D s; varying vec2 t; void main() { gl_FragColor = texture2D(s, t); }";
    uint32_t (*createProgram)(void) = gl_fn("glCreateProgram");
    void (*attach)(uint32_t, uint32_t) = gl_fn("glAttachShader");
    void (*bindAttrib)(uint32_t, uint32_t, const char *) = gl_fn("glBindAttribLocation");
    void (*link)(uint32_t) = gl_fn("glLinkProgram");
    void (*genTex)(int32_t, uint32_t *) = gl_fn("glGenTextures");
    void (*genBuf)(int32_t, uint32_t *) = gl_fn("glGenBuffers");
    void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
    void (*bufData)(uint32_t, intptr_t, const void *, uint32_t) = gl_fn("glBufferData");
    o->prog = createProgram();
    attach(o->prog, ov_shader(0x8B31, vs));
    attach(o->prog, ov_shader(0x8B30, fs));
    bindAttrib(o->prog, 0, "p");
    link(o->prog);
    genTex(1, &o->tex);
    static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    genBuf(1, &o->vbo);
    bindBuf(0x8892, o->vbo);
    bufData(0x8892, sizeof(quad), quad, 0x88E4);
}
static void ov_init(overlay *o) { ov_init_flip(o, false); }

static void ov_upload(overlay *o, const uint8_t *px, int w, int h)
{
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*texParam)(uint32_t, uint32_t, int32_t) = gl_fn("glTexParameteri");
    void (*texImage)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = gl_fn("glTexImage2D");
    void (*texSub)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = gl_fn("glTexSubImage2D");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    void (*pixelStore)(uint32_t, int32_t) = gl_fn("glPixelStorei");
    activeTex(0x84C0);
    bindTex(0x0DE1, o->tex);
    pixelStore(0x0CF5, 4);
    if (o->tw != w || o->th != h || !o->shadow) {
        texParam(0x0DE1, 0x2801, 0x2601); texParam(0x0DE1, 0x2800, 0x2601);
        texParam(0x0DE1, 0x2802, 0x812F); texParam(0x0DE1, 0x2803, 0x812F);
        texImage(0x0DE1, 0, 0x1908, w, h, 0, 0x1908, 0x1401, px);
        free(o->shadow);
        o->shadow = malloc((size_t)w * h * 4);
        if (o->shadow) memcpy(o->shadow, px, (size_t)w * h * 4);
        o->shadow_valid = o->shadow != NULL;
        o->tw = w; o->th = h;
        return;
    }
    /* Dirty-band upload: only the row range that changed since the last frame goes to the GPU.
     * Scrolling usually dirties most rows (little saved, one memcmp pass spent); static screens,
     * dialogs, keyboards and partial animations upload a fraction of the frame. */
    size_t row = (size_t)w * 4;
    if (!o->shadow_valid) {
        /* Previous frame was a full upload without a shadow copy (video): upload whole, rebuild
         * the shadow this time so identical-frame detection resumes when the picture settles. */
        texSub(0x0DE1, 0, 0, 0, w, h, 0x1908, 0x1401, px);
        memcpy(o->shadow, px, row * (size_t)h);
        o->shadow_valid = true;
        return;
    }
    int y0 = 0, y1 = h - 1;
    while (y0 < h && !memcmp(o->shadow + (size_t)y0 * row, px + (size_t)y0 * row, row)) y0++;
    if (y0 == h) return;            /* identical frame: nothing to upload */
    while (y1 > y0 && !memcmp(o->shadow + (size_t)y1 * row, px + (size_t)y1 * row, row)) y1--;
    if (y1 - y0 + 1 > h / 2) {
        /* Most of the frame changed (video/scrolling): upload whole and skip the shadow copy this
         * frame. Halves the CPU copies on the render thread, which also holds the frame lock the
         * UI thread's present() waits on -- less tearing/flicker and higher fps during playback. */
        texSub(0x0DE1, 0, 0, 0, w, h, 0x1908, 0x1401, px);
        o->shadow_valid = false;
        return;
    }
    texSub(0x0DE1, 0, 0, y0, w, y1 - y0 + 1, 0x1908, 0x1401, px + (size_t)y0 * row);
    memcpy(o->shadow + (size_t)y0 * row, px + (size_t)y0 * row, (size_t)(y1 - y0 + 1) * row);
}

/* Dirty-band present (husk.Gfx.presentDirty): Java already knows the only rows that
 * changed (triple-buffer union), so upload that band directly and skip the whole-frame
 * memcmp. Falls back to the full path when the texture/shadow is not established. */
static void ov_upload_dirty(overlay *o, const uint8_t *px, int w, int h, int l, int t, int r, int b)
{
    (void)l; (void)r;               /* band upload is full-width rows; rect is a superset */
    if (o->tw != w || o->th != h || !o->shadow) { ov_upload(o, px, w, h); return; }
    if (t < 0) t = 0;
    if (b > h) b = h;
    if (b <= t) return;
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*texSub)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = gl_fn("glTexSubImage2D");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    void (*pixelStore)(uint32_t, int32_t) = gl_fn("glPixelStorei");
    activeTex(0x84C0);
    bindTex(0x0DE1, o->tex);
    pixelStore(0x0CF5, 4);
    size_t row = (size_t)w * 4;
    texSub(0x0DE1, 0, 0, t, w, b - t, 0x1908, 0x1401, px + (size_t)t * row);
    memcpy(o->shadow + (size_t)t * row, px + (size_t)t * row, (size_t)(b - t) * row);
    /* shadow_valid unchanged: if it was stale outside the band it stays stale. */
}
static void ov_draw(overlay *o, int vw, int vh)
{
    void (*viewport)(int32_t, int32_t, int32_t, int32_t) = gl_fn("glViewport");
    void (*useProgram)(uint32_t) = gl_fn("glUseProgram");
    void (*enable)(uint32_t) = gl_fn("glEnable");
    void (*disable)(uint32_t) = gl_fn("glDisable");
    void (*blendFunc)(uint32_t, uint32_t) = gl_fn("glBlendFunc");
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
    void (*attrPtr)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *) = gl_fn("glVertexAttribPointer");
    void (*enableAttr)(uint32_t) = gl_fn("glEnableVertexAttribArray");
    void (*draw)(uint32_t, int32_t, int32_t) = gl_fn("glDrawArrays");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    if (!o->tw) return;
    viewport(0, 0, vw, vh);
    disable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90);    /* depth, cull, scissor, stencil */
    enable(0x0BE2);
    blendFunc(1, 0x0303);                                                  /* premultiplied: ONE, ONE_MINUS_SRC_ALPHA */
    useProgram(o->prog);
    activeTex(0x84C0);
    bindTex(0x0DE1, o->tex);
    bindBuf(0x8892, o->vbo);
    attrPtr(0, 2, 0x1406, 0, 0, NULL);
    enableAttr(0);
    draw(0x0005, 0, 4);
}


/* ---- GPU compositor layers (ALink/SurfaceFlinger direction): video frames and RenderNode layers
 * are composited by the render thread from GPU textures instead of being drawn into the CPU
 * screen bitmap. Video: 420v Y/UV planes uploaded as two textures, YUV->RGB in the shader --
 * no Bitmap, no Surface software buffer, no CPU colour conversion. Layers: a RenderNode's
 * bitmap is uploaded once per generation into a cached texture; scrolling/translation then
 * only moves the quad, the content is not redrawn or re-uploaded. */
typedef struct {
    pthread_mutex_t lk;
    CVPixelBufferRef pb;            /* latest decoded frame, retained; replaced by present */
    int x, y, w, h;                 /* destination rect in screen pixels */
    bool on, bt709;
    uint64_t seq, shown;
    /* The SurfaceView hole as latched by Java for the UI frame being presented
     * (husk.Gfx.videoHoleRect). The hole rectangle is layout truth; the rect a
     * decoded frame carries is a release-time snapshot. Pending latches apply
     * atomically with the next fresh UI frame in the render loop. */
    int hx, hy, hw, hh;
    bool hole_valid, hole_visible, hole_pending;
} video_layer;
static video_layer V = { PTHREAD_MUTEX_INITIALIZER };

/* Called from MediaCodec's release path (any thread): hand the decoded 420v frame to the
 * compositor. Takes ownership of one retain of pb. Returns false when the frame is not 420v
 * (caller falls back to the Bitmap path). */
bool tl_video_present(void *pbv, int x, int y, int w, int h)
{
    CVPixelBufferRef pb = (CVPixelBufferRef)pbv;
    if (!pb || w <= 0 || h <= 0) return false;
    if (CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        || CVPixelBufferGetPlaneCount(pb) < 2) return false;
    CFStringRef mtx = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, NULL);
    CGRect clean = CVImageBufferGetCleanRect(pb);
    bool bt709 = mtx ? CFEqual(mtx, kCVImageBufferYCbCrMatrix_ITU_R_709_2)
                     : (clean.size.width >= 1280 || clean.size.height >= 720);
    if (mtx) CFRelease(mtx);
    pthread_mutex_lock(&V.lk);
    if (V.pb) CVPixelBufferRelease(V.pb);
    V.pb = pb; V.bt709 = bt709; V.on = true; V.seq++;
    if (V.hole_valid && V.hole_visible && V.hw > 0 && V.hh > 0) { V.x = V.hx; V.y = V.hy; V.w = V.hw; V.h = V.hh; }
    else { V.x = x; V.y = y; V.w = w; V.h = h; }
    pthread_mutex_unlock(&V.lk);
    return true;
}
/* Java latches the video hole for the UI frame it is about to present. */
void tl_video_hole(int x, int y, int w, int h, bool visible)
{
    pthread_mutex_lock(&V.lk);
    V.hx = x; V.hy = y; V.hw = w; V.hh = h;
    V.hole_visible = visible; V.hole_valid = true; V.hole_pending = true;
    pthread_mutex_unlock(&V.lk);
}
/* Render thread, when a fresh UI frame is taken: the latched hole takes effect in
 * the same composite as that frame, so hole and video layer never disagree. */
static void video_hole_apply(void)
{
    pthread_mutex_lock(&V.lk);
    if (V.hole_pending) {
        V.hole_pending = false;
        if (!V.hole_visible) {
            if (V.pb) { CVPixelBufferRelease(V.pb); V.pb = NULL; }
            if (V.on) { V.on = false; V.seq++; }
        } else if (V.on && V.hw > 0 && V.hh > 0
                   && (V.x != V.hx || V.y != V.hy || V.w != V.hw || V.h != V.hh)) {
            V.x = V.hx; V.y = V.hy; V.w = V.hw; V.h = V.hh; V.seq++;
        }
    }
    pthread_mutex_unlock(&V.lk);
}
void tl_video_hide(void)
{
    pthread_mutex_lock(&V.lk);
    if (V.pb) { CVPixelBufferRelease(V.pb); V.pb = NULL; }
    if (V.on) { V.on = false; V.seq++; }
    pthread_mutex_unlock(&V.lk);
}
static uint64_t video_seq(void) { pthread_mutex_lock(&V.lk); uint64_t q = V.seq; pthread_mutex_unlock(&V.lk); return q; }
static void video_state(bool *on, int *x, int *y, int *w, int *h)
{
    pthread_mutex_lock(&V.lk);
    *on = V.on; *x = V.x; *y = V.y; *w = V.w; *h = V.h;
    pthread_mutex_unlock(&V.lk);
}

typedef struct {
    uint32_t prog, vbo, ytex, uvtex;
    int yw, yh, uvw, uvh;
    uint64_t uploaded;
} video_gl;
static void video_gl_init(video_gl *g)
{
    static const char *vs = "attribute vec2 p; varying vec2 t; void main() { t = vec2((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5); gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *fs =
        "precision mediump float; uniform sampler2D ytex; uniform sampler2D uvtex; uniform mat3 conv; varying vec2 t;"
        "void main() { float y = texture2D(ytex, t).r; vec2 uv = texture2D(uvtex, t).ra;"
        " vec3 yuv = vec3(y - 0.0625, uv.x - 0.5, uv.y - 0.5); gl_FragColor = vec4(conv * yuv, 1.0); }";
    uint32_t (*createProgram)(void) = gl_fn("glCreateProgram");
    void (*attach)(uint32_t, uint32_t) = gl_fn("glAttachShader");
    void (*bindAttrib)(uint32_t, uint32_t, const char *) = gl_fn("glBindAttribLocation");
    void (*link)(uint32_t) = gl_fn("glLinkProgram");
    void (*genTex)(int32_t, uint32_t *) = gl_fn("glGenTextures");
    void (*genBuf)(int32_t, uint32_t *) = gl_fn("glGenBuffers");
    void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
    void (*bufData)(uint32_t, intptr_t, const void *, uint32_t) = gl_fn("glBufferData");
    g->prog = createProgram();
    attach(g->prog, ov_shader(0x8B31, vs));
    attach(g->prog, ov_shader(0x8B30, fs));
    bindAttrib(g->prog, 0, "p");
    link(g->prog);
    genTex(1, &g->ytex); genTex(1, &g->uvtex);
    static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    genBuf(1, &g->vbo);
    bindBuf(0x8892, g->vbo);
    bufData(0x8892, sizeof(quad), quad, 0x88E4);
}
/* Upload one plane honouring its row stride. CVOpenGLESTextureCache cannot bind these planes:
 * it needs an EAGLContext, and this context is ANGLE's EGL context on the host layer, so the
 * planes still upload -- but in one texSubImage when GL_UNPACK_ROW_LENGTH (0x0CF2, core in
 * ES3, GL_EXT_unpack_subimage in ES2) is accepted. Support is probed from the extension /
 * version strings once and verified with glGetError on first use; any error disables it and
 * the upload is redone row by row, so a driver that silently ignores the enum cannot corrupt
 * the picture unnoticed beyond that one checked frame. */
static void plane_upload(uint32_t tex, const uint8_t *base, int w, int h, size_t stride, uint32_t format, int *tw, int *th)
{
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*texParam)(uint32_t, uint32_t, int32_t) = gl_fn("glTexParameteri");
    void (*texImage)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = gl_fn("glTexImage2D");
    void (*texSub)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = gl_fn("glTexSubImage2D");
    void (*pixelStore)(uint32_t, int32_t) = gl_fn("glPixelStorei");
    bindTex(0x0DE1, tex);
    pixelStore(0x0CF5, 1);
    int bpp = format == 0x190A ? 2 : 1;                 /* LUMINANCE_ALPHA / LUMINANCE */
    if (*tw != w || *th != h) {
        texParam(0x0DE1, 0x2801, 0x2601); texParam(0x0DE1, 0x2800, 0x2601);
        texParam(0x0DE1, 0x2802, 0x812F); texParam(0x0DE1, 0x2803, 0x812F);
        texImage(0x0DE1, 0, (int32_t)format, w, h, 0, format, 0x1401, NULL);
        *tw = w; *th = h;
    }
    if ((int)stride == w * bpp) texSub(0x0DE1, 0, 0, 0, w, h, format, 0x1401, base);
    else {
        static int row_length_ok = -1;          /* render thread only */
        if (row_length_ok < 0) {
            const unsigned char *(*getString)(uint32_t) = gl_fn("glGetString");
            const char *ext = getString ? (const char *)getString(0x1F03) : NULL;   /* GL_EXTENSIONS */
            const char *ver = getString ? (const char *)getString(0x1F02) : NULL;   /* GL_VERSION */
            row_length_ok = (ext && strstr(ext, "GL_EXT_unpack_subimage"))
                         || (ver && strstr(ver, "OpenGL ES 3")) ? 1 : 0;
            tl_log_line("video: GL_UNPACK_ROW_LENGTH %s (%s)", row_length_ok ? "available" : "not offered",
                        ver ? ver : "no version string");
        }
        bool done = false;
        if (row_length_ok && stride % (size_t)bpp == 0) {
            int32_t (*getError)(void) = gl_fn("glGetError");
            if (getError) getError();           /* drain, so the check below is this upload's */
            pixelStore(0x0CF2, (int32_t)(stride / (size_t)bpp));    /* GL_UNPACK_ROW_LENGTH, in pixels */
            texSub(0x0DE1, 0, 0, 0, w, h, format, 0x1401, base);
            pixelStore(0x0CF2, 0);
            if (getError && getError()) { row_length_ok = 0; tl_log_line("video: row-length upload rejected, row by row from now on"); }
            else done = true;
        }
        if (!done) for (int y = 0; y < h; y++) texSub(0x0DE1, 0, 0, y, w, 1, format, 0x1401, base + (size_t)y * stride);
    }
    pixelStore(0x0CF5, 4);
}
static void video_draw(video_gl *g, int vw, int vh)
{
    pthread_mutex_lock(&V.lk);
    CVPixelBufferRef pb = V.pb ? CVPixelBufferRetain(V.pb) : NULL;
    int x = V.x, y = V.y, w = V.w, h = V.h; bool on = V.on, bt709 = V.bt709;
    uint64_t seq = V.seq;
    pthread_mutex_unlock(&V.lk);
    if (!on || !pb) { if (pb) CVPixelBufferRelease(pb); return; }
    if (seq != g->uploaded) {
        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CGRect r = CVImageBufferGetCleanRect(pb);
        int cx = (int)r.origin.x, cy = (int)r.origin.y;
        int cw = (int)r.size.width, ch = (int)r.size.height;
        if (cw <= 0 || ch <= 0) { cx = cy = 0; cw = (int)CVPixelBufferGetWidth(pb); ch = (int)CVPixelBufferGetHeight(pb); }
        int64_t up_t0 = now_ns();
        const uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        const uint8_t *uvp = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
        if (yp && uvp) {
            activeTex(0x84C0);
            plane_upload(g->ytex, yp + (size_t)cy * CVPixelBufferGetBytesPerRowOfPlane(pb, 0) + cx,
                         cw, ch, CVPixelBufferGetBytesPerRowOfPlane(pb, 0), 0x1909, &g->yw, &g->yh);
            activeTex(0x84C1);
            plane_upload(g->uvtex, uvp + (size_t)(cy / 2) * CVPixelBufferGetBytesPerRowOfPlane(pb, 1) + (cx & ~1),
                         cw / 2, ch / 2, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), 0x190A, &g->uvw, &g->uvh);
            g->uploaded = seq;
            atomic_fetch_add(&g_video_upload_ns, (unsigned long long)(now_ns() - up_t0));
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }
    CVPixelBufferRelease(pb);
    if (!g->yw) return;
    void (*viewport)(int32_t, int32_t, int32_t, int32_t) = gl_fn("glViewport");
    void (*useProgram)(uint32_t) = gl_fn("glUseProgram");
    void (*disable)(uint32_t) = gl_fn("glDisable");
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
    void (*attrPtr)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *) = gl_fn("glVertexAttribPointer");
    void (*enableAttr)(uint32_t) = gl_fn("glEnableVertexAttribArray");
    void (*draw)(uint32_t, int32_t, int32_t) = gl_fn("glDrawArrays");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    int32_t (*getLoc)(uint32_t, const char *) = gl_fn("glGetUniformLocation");
    void (*uniform1i)(int32_t, int32_t) = gl_fn("glUniform1i");
    void (*uniformMat3)(int32_t, int32_t, uint8_t, const float *) = gl_fn("glUniformMatrix3fv");
    /* BT.709 / BT.601 limited-range YUV->RGB, column-major for glUniformMatrix3fv */
    static const float m709[9] = { 1.164f, 1.164f, 1.164f, 0.0f, -0.213f, 2.115f, 1.793f, -0.533f, 0.0f };
    static const float m601[9] = { 1.164f, 1.164f, 1.164f, 0.0f, -0.392f, 2.017f, 1.596f, -0.813f, 0.0f };
    viewport(x, vh - y - h, w, h);
    disable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90); disable(0x0BE2);
    useProgram(g->prog);
    activeTex(0x84C0); bindTex(0x0DE1, g->ytex);
    activeTex(0x84C1); bindTex(0x0DE1, g->uvtex);
    uniform1i(getLoc(g->prog, "ytex"), 0);
    uniform1i(getLoc(g->prog, "uvtex"), 1);
    uniformMat3(getLoc(g->prog, "conv"), 1, 0, bt709 ? m709 : m601);
    bindBuf(0x8892, g->vbo);
    attrPtr(0, 2, 0x1406, 0, 0, NULL);
    enableAttr(0);
    draw(0x0005, 0, 4);
    activeTex(0x84C0);
    viewport(0, 0, vw, vh);
}

/* RenderNode GPU layers: queued by Java during drawAll, committed with the UI frame.
 * The arrays grow to a cap instead of dropping past a fixed 64 (a dropped layer is a hole
 * in the picture, Java has already returned); past the cap the overflow is counted and
 * reported in the perf line rather than vanishing silently. */
#define MAX_LAYERS 256
typedef struct {
    int64_t id;
    uint8_t *px;                    /* copied pixels, only when generation changed (pending upload) */
    int w, h, gen;
    int x, y, dw, dh;               /* destination rect (translation/scale applied in Java) */
    int alpha;
    int clipL, clipT, clipR, clipB; /* scissor in screen pixels, when has_clip */
    float radius;                   /* rounded-corner clip radius in screen pixels, 0 = square */
    int z;                          /* draw order: (windowIndex << 24) | sequenceInWindow */
    bool has_clip, flipx, flipy;    /* flip: negative dw/dh from Java (mirrored node) */
    bool used;
} layer_item;
static struct {
    pthread_mutex_t lk;
    layer_item *items; int n, cap;                  /* committed frame */
    layer_item *pending; int npending, capp;        /* being queued by the UI thread */
    uint64_t seq;
} LY = { PTHREAD_MUTEX_INITIALIZER };
/* Which (id, generation, size) the render thread actually holds as a texture. This is the
 * single source of truth both sides consult: tl_layer_queue copies pixels unless the texture
 * is resident, and layers_draw updates residency under the same lock when it uploads or
 * evicts. Before, queue consulted the committed frame while eviction consulted texture age,
 * so an evicted layer whose generation never changed was never re-sent and silently vanished. */
static struct { int64_t id; int gen, w, h; bool valid; } g_resident[MAX_LAYERS];
static bool resident_has(int64_t id, int gen, int w, int h)   /* LY.lk held */
{
    for (int k = 0; k < MAX_LAYERS; k++)
        if (g_resident[k].valid && g_resident[k].id == id)
            return g_resident[k].gen == gen && g_resident[k].w == w && g_resident[k].h == h;
    return false;
}
static void resident_set(int64_t id, int gen, int w, int h)   /* LY.lk held */
{
    int slot = -1;
    for (int k = 0; k < MAX_LAYERS; k++) {
        if (g_resident[k].valid && g_resident[k].id == id) { slot = k; break; }
        if (!g_resident[k].valid && slot < 0) slot = k;
    }
    if (slot < 0) return;
    g_resident[slot].id = id; g_resident[slot].gen = gen;
    g_resident[slot].w = w; g_resident[slot].h = h; g_resident[slot].valid = true;
}
static void resident_clear(int64_t id)                        /* LY.lk held */
{
    for (int k = 0; k < MAX_LAYERS; k++)
        if (g_resident[k].valid && g_resident[k].id == id) g_resident[k].valid = false;
}
void tl_layer_begin(void)
{
    pthread_mutex_lock(&LY.lk);
    for (int i = 0; i < LY.npending; i++) free(LY.pending[i].px);
    LY.npending = 0;
    pthread_mutex_unlock(&LY.lk);
}
/* px is borrowed; copied only when (id, generation, size) is new to the committed frame. */
static void layer_queue_common(int64_t id, const uint8_t *px, int w, int h, int gen, int x, int y, int dw, int dh, int alpha,
                               bool has_clip, int clipL, int clipT, int clipR, int clipB, float radius, int z)
{
    if (!px || w <= 0 || h <= 0 || dw == 0 || dh == 0) return;
    pthread_mutex_lock(&LY.lk);
    if (LY.npending >= MAX_LAYERS) atomic_fetch_add(&g_layer_drop, 1);
    else {
        if (LY.npending == LY.capp) {
            int cap = LY.capp ? LY.capp * 2 : 64;
            layer_item *grown = realloc(LY.pending, sizeof(layer_item) * (size_t)cap);
            if (grown) { LY.pending = grown; LY.capp = cap; }
        }
        if (LY.npending == LY.capp) { atomic_fetch_add(&g_layer_drop, 1); pthread_mutex_unlock(&LY.lk); return; }
        layer_item *it = &LY.pending[LY.npending++];
        memset(it, 0, sizeof(*it));
        it->id = id; it->w = w; it->h = h; it->gen = gen;
        it->x = x; it->y = y; it->alpha = alpha; it->used = true;
        it->flipx = dw < 0; it->flipy = dh < 0;
        it->dw = dw < 0 ? -dw : dw; it->dh = dh < 0 ? -dh : dh;
        it->has_clip = has_clip; it->clipL = clipL; it->clipT = clipT; it->clipR = clipR; it->clipB = clipB;
        it->radius = radius; it->z = z;
        /* Pixels are needed unless the texture is resident at this generation, or an
         * earlier item in this same pending frame already carries them. */
        bool cached = resident_has(id, gen, w, h);
        for (int i = 0; !cached && i + 1 < LY.npending; i++)
            if (LY.pending[i].id == id && LY.pending[i].gen == gen && LY.pending[i].w == w && LY.pending[i].h == h && LY.pending[i].px) cached = true;
        if (!cached) {
            it->px = malloc((size_t)w * h * 4);
            if (it->px) memcpy(it->px, px, (size_t)w * h * 4);
        }
    }
    pthread_mutex_unlock(&LY.lk);
}
void tl_layer_queue(int64_t id, const uint8_t *px, int w, int h, int gen, int x, int y, int dw, int dh, int alpha)
{
    layer_queue_common(id, px, w, h, gen, x, y, dw, dh, alpha, false, 0, 0, 0, 0, 0, 0);
}
/* Extended queue (husk.Gfx.layerQueueEx): scissor clip, rounded-corner radius, z order,
 * negative dw/dh for mirrored nodes. */
void tl_layer_queue_ex(int64_t id, const uint8_t *px, int w, int h, int gen, int x, int y, int dw, int dh, int alpha,
                       int clipL, int clipT, int clipR, int clipB, float radius, int z)
{
    layer_queue_common(id, px, w, h, gen, x, y, dw, dh, alpha, true, clipL, clipT, clipR, clipB, radius, z);
}
void tl_layer_commit(void)
{
    pthread_mutex_lock(&LY.lk);
    for (int i = 0; i < LY.n; i++) free(LY.items[i].px);
    if (LY.cap < LY.npending) {
        layer_item *grown = realloc(LY.items, sizeof(layer_item) * (size_t)LY.npending);
        if (grown) { LY.items = grown; LY.cap = LY.npending; }
    }
    int n = LY.npending < LY.cap ? LY.npending : LY.cap;
    if (n < LY.npending) atomic_fetch_add(&g_layer_drop, (unsigned long)(LY.npending - n));
    if (n > 0) memcpy(LY.items, LY.pending, sizeof(layer_item) * (size_t)n);
    for (int i = n; i < LY.npending; i++) free(LY.pending[i].px);
    LY.n = n; LY.npending = 0;
    LY.seq++;
    pthread_mutex_unlock(&LY.lk);
}
static uint64_t layer_seq(void) { pthread_mutex_lock(&LY.lk); uint64_t q = LY.seq; pthread_mutex_unlock(&LY.lk); return q; }
void tl_compositor_reset(void)
{
    tl_video_hide();
    pthread_mutex_lock(&V.lk);
    V.hole_valid = V.hole_visible = V.hole_pending = false;
    pthread_mutex_unlock(&V.lk);
    pthread_mutex_lock(&LY.lk);
    for (int i = 0; i < LY.n; i++) free(LY.items[i].px);
    for (int i = 0; i < LY.npending; i++) free(LY.pending[i].px);
    LY.n = LY.npending = 0; LY.seq++;
    memset(g_resident, 0, sizeof(g_resident));  /* textures may outlive the session; residency must not */
    pthread_mutex_unlock(&LY.lk);
}
typedef struct { int64_t id; uint32_t tex; int w, h, gen; uint64_t last; } layer_tex;
/* Mirrored quads: same strip, positions flipped on the mirrored axis so the texture
 * coordinates the vertex shader derives from position run the other way. */
static uint32_t g_flip_vbo[4];      /* index: flipx | flipy<<1; [0] unused (overlay's own vbo) */
static uint32_t flip_vbo(bool flipx, bool flipy)
{
    int idx = (flipx ? 1 : 0) | (flipy ? 2 : 0);
    if (!idx) return 0;
    if (!g_flip_vbo[idx]) {
        static const float quads[4][8] = {
            { -1,-1, 1,-1, -1,1, 1,1 },
            {  1,-1,-1,-1,  1,1,-1,1 },
            { -1, 1, 1, 1, -1,-1, 1,-1 },
            {  1, 1,-1, 1,  1,-1,-1,-1 },
        };
        void (*genBuf)(int32_t, uint32_t *) = gl_fn("glGenBuffers");
        void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
        void (*bufData)(uint32_t, intptr_t, const void *, uint32_t) = gl_fn("glBufferData");
        genBuf(1, &g_flip_vbo[idx]);
        bindBuf(0x8892, g_flip_vbo[idx]);
        bufData(0x8892, sizeof(quads[idx]), quads[idx], 0x88E4);
    }
    return g_flip_vbo[idx];
}
/* Rounded-corner layer program: same textured quad, fragment discards outside the
 * rounded rect (SDF in destination pixels). Created lazily; link failure falls back
 * to the plain program (square corners) rather than losing the layer. */
static uint32_t g_radius_prog; static bool g_radius_tried;
static uint32_t radius_prog(void)
{
    if (g_radius_tried) return g_radius_prog;
    g_radius_tried = true;
    static const char *vs = "attribute vec2 p; varying vec2 t; void main() { t = vec2((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5); gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *fs =
        "precision mediump float; uniform sampler2D s; uniform vec2 size; uniform float radius; varying vec2 t;"
        "void main() { vec2 p = (t - 0.5) * size; vec2 q = abs(p) - (size * 0.5 - radius);"
        " float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;"
        " if (d > 0.0) discard; gl_FragColor = texture2D(s, t); }";
    uint32_t (*createProgram)(void) = gl_fn("glCreateProgram");
    void (*attach)(uint32_t, uint32_t) = gl_fn("glAttachShader");
    void (*bindAttrib)(uint32_t, uint32_t, const char *) = gl_fn("glBindAttribLocation");
    void (*link)(uint32_t) = gl_fn("glLinkProgram");
    void (*getiv)(uint32_t, uint32_t, int32_t *) = gl_fn("glGetProgramiv");
    uint32_t prog = createProgram();
    attach(prog, ov_shader(0x8B31, vs));
    attach(prog, ov_shader(0x8B30, fs));
    bindAttrib(prog, 0, "p");
    link(prog);
    int32_t linked = 0;
    if (getiv) getiv(prog, 0x8B82, &linked);        /* GL_LINK_STATUS */
    g_radius_prog = linked ? prog : 0;
    tl_log_line("layers: rounded-corner program %s", linked ? "ready" : "failed to link, square corners");
    return g_radius_prog;
}
static layer_tex g_layer_tex[MAX_LAYERS];
static void layers_draw(overlay *o, int vw, int vh, uint64_t frame_no)
{
    /* snapshot under lock; uploads happen with pixels still owned by LY.items */
    pthread_mutex_lock(&LY.lk);
    int n = LY.n;
    static layer_item items[MAX_LAYERS];        /* render thread only */
    if (n > 0) memcpy(items, LY.items, sizeof(layer_item) * (size_t)n);
    /* Stable insertion sort by z (queue order is already near-sorted; equal z keeps it). */
    for (int i = 1; i < n; i++) {
        layer_item tmp = items[i]; int j = i - 1;
        while (j >= 0 && items[j].z > tmp.z) { items[j + 1] = items[j]; j--; }
        items[j + 1] = tmp;
    }
    void (*viewport)(int32_t, int32_t, int32_t, int32_t) = gl_fn("glViewport");
    void (*useProgram)(uint32_t) = gl_fn("glUseProgram");
    void (*enable)(uint32_t) = gl_fn("glEnable");
    void (*disable)(uint32_t) = gl_fn("glDisable");
    void (*blendFunc)(uint32_t, uint32_t) = gl_fn("glBlendFunc");
    void (*blendFuncSep)(uint32_t, uint32_t, uint32_t, uint32_t) = gl_fn("glBlendFuncSeparate");
    void (*blendColor)(float, float, float, float) = gl_fn("glBlendColor");
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
    void (*attrPtr)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *) = gl_fn("glVertexAttribPointer");
    void (*enableAttr)(uint32_t) = gl_fn("glEnableVertexAttribArray");
    void (*draw)(uint32_t, int32_t, int32_t) = gl_fn("glDrawArrays");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    void (*genTex)(int32_t, uint32_t *) = gl_fn("glGenTextures");
    void (*texParam)(uint32_t, uint32_t, int32_t) = gl_fn("glTexParameteri");
    void (*texImage)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, const void *) = gl_fn("glTexImage2D");
    void (*pixelStore)(uint32_t, int32_t) = gl_fn("glPixelStorei");
    if (n > 0) {
        disable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90);
        enable(0x0BE2);
        blendFunc(1, 0x0303);                       /* premultiplied */
        useProgram(o->prog);
        activeTex(0x84C0);
        bindBuf(0x8892, o->vbo);
        attrPtr(0, 2, 0x1406, 0, 0, NULL);
        enableAttr(0);
        pixelStore(0x0CF5, 4);
    }
    for (int i = 0; i < n; i++) {
        layer_item *it = &items[i];
        layer_tex *lt = NULL;
        for (int k = 0; k < MAX_LAYERS; k++) if (g_layer_tex[k].tex && g_layer_tex[k].id == it->id) lt = &g_layer_tex[k];
        if (!lt) for (int k = 0; k < MAX_LAYERS; k++) if (!g_layer_tex[k].tex) { lt = &g_layer_tex[k]; lt->id = it->id; genTex(1, &lt->tex); lt->gen = -1; break; }
        if (!lt) { atomic_fetch_add(&g_layer_miss, 1); continue; }
        lt->last = frame_no;
        bindTex(0x0DE1, lt->tex);
        if (lt->gen != it->gen || lt->w != it->w || lt->h != it->h) {
            if (!it->px) {
                /* No pixels for this generation (residency said cached, then the texture
                 * went away): draw the stale texture rather than a hole, and clear
                 * residency so the next queue re-sends pixels. */
                resident_clear(it->id);
                if (lt->w <= 0 || lt->h <= 0) { atomic_fetch_add(&g_layer_miss, 1); continue; }
                atomic_fetch_add(&g_layer_stale, 1);
            } else {
                texParam(0x0DE1, 0x2801, 0x2601); texParam(0x0DE1, 0x2800, 0x2601);
                texParam(0x0DE1, 0x2802, 0x812F); texParam(0x0DE1, 0x2803, 0x812F);
                texImage(0x0DE1, 0, 0x1908, it->w, it->h, 0, 0x1908, 0x1401, it->px);
                lt->w = it->w; lt->h = it->h; lt->gen = it->gen;
                resident_set(it->id, it->gen, it->w, it->h);
                atomic_fetch_add(&g_layer_upload, 1);
            }
        } else {
            resident_set(it->id, it->gen, it->w, it->h);
            atomic_fetch_add(&g_layer_hit, 1);
        }
        /* node alpha through the constant blend colour (premultiplied content) */
        if (blendFuncSep && blendColor) {
            blendColor(0, 0, 0, it->alpha / 255.0f);
            blendFuncSep(0x8003, 0x0303, 0x8003, 0x0303);   /* CONSTANT_ALPHA, ONE_MINUS_SRC_ALPHA */
        }
        uint32_t fvbo = flip_vbo(it->flipx, it->flipy);
        bindBuf(0x8892, fvbo ? fvbo : o->vbo);
        attrPtr(0, 2, 0x1406, 0, 0, NULL);
        if (it->has_clip) {
            void (*scissor)(int32_t, int32_t, int32_t, int32_t) = gl_fn("glScissor");
            int cl = it->clipL < 0 ? 0 : it->clipL, ct = it->clipT < 0 ? 0 : it->clipT;
            int cr = it->clipR > vw ? vw : it->clipR, cb = it->clipB > vh ? vh : it->clipB;
            if (cr > cl && cb > ct && scissor) { enable(0x0C11); scissor(cl, vh - cb, cr - cl, cb - ct); }
            else if (scissor) { enable(0x0C11); scissor(0, 0, 0, 0); }   /* fully clipped away */
        }
        uint32_t rp = it->radius > 0 ? radius_prog() : 0;
        if (rp) {
            int32_t (*getLoc)(uint32_t, const char *) = gl_fn("glGetUniformLocation");
            void (*uniform2f)(int32_t, float, float) = gl_fn("glUniform2f");
            void (*uniform1f)(int32_t, float) = gl_fn("glUniform1f");
            useProgram(rp);
            if (uniform2f) uniform2f(getLoc(rp, "size"), (float)it->dw, (float)it->dh);
            if (uniform1f) uniform1f(getLoc(rp, "radius"), it->radius);
        }
        viewport(it->x, vh - it->y - it->dh, it->dw, it->dh);
        draw(0x0005, 0, 4);
        if (rp) useProgram(o->prog);
        if (it->has_clip) disable(0x0C11);
    }
    if (n > 0) viewport(0, 0, vw, vh);
    /* Evict textures unused for a while -- never one in the frame just drawn, and residency
     * is cleared under the lock so the next queue for that id re-sends pixels instead of
     * trusting a texture that is gone. Deletion itself stays on the render thread. */
    uint32_t evict[MAX_LAYERS]; int nevict = 0;
    for (int k = 0; k < MAX_LAYERS; k++) {
        if (!g_layer_tex[k].tex || frame_no <= g_layer_tex[k].last + 600) continue;
        bool in_frame = false;
        for (int i = 0; i < n; i++) if (items[i].id == g_layer_tex[k].id) in_frame = true;
        if (in_frame) continue;
        resident_clear(g_layer_tex[k].id);
        evict[nevict++] = g_layer_tex[k].tex;
        memset(&g_layer_tex[k], 0, sizeof(g_layer_tex[k]));
    }
    pthread_mutex_unlock(&LY.lk);
    if (nevict > 0) {
        void (*delTex)(int32_t, const uint32_t *) = gl_fn("glDeleteTextures");
        if (delTex) delTex(nevict, evict);
    }
}

/* ---- EGL for the app's own threads (a GLSurfaceView copied into the app, an engine's GL thread, EGL14 users)
 *
 * The app's contexts are real ANGLE contexts made on its threads, sharing the render thread's objects. A window surface is a pbuffer
 * the size of the SurfaceView; eglSwapBuffers copies it into a texture (two, in turn) and hands that to the render thread, which
 * draws it where the SurfaceView is, under the window's views. A context that cannot share (ANGLE refuses some pairs) reads its
 * frame back into memory instead. */
typedef struct { EGLContext c; int version; bool readback; } app_ctx;
typedef struct { EGLSurface pb; int w, h; uint32_t tex[2]; int tw[2], th[2]; int cur; uint8_t *px; } app_surf;
static struct {
    pthread_mutex_t lk;
    pthread_cond_t cv;
    EGLDisplay dpy; EGLConfig cfg; EGLContext ui; bool es3, ready;
    /* the frame to show: a shared texture, or pixels (bottom row first) */
    uint32_t tex; uint8_t *px; int pw, ph; int x, y, w, h; uint64_t seq; bool on;
    uint64_t shown;                 /* the last seq the render thread has put on the screen */
} E2 = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };

static bool e2_wait_ready(void)
{
    pthread_mutex_lock(&E2.lk);
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 5;
    while (!E2.ready) if (pthread_cond_timedwait(&E2.cv, &E2.lk, &ts)) break;
    bool r = E2.ready;
    pthread_mutex_unlock(&E2.lk);
    return r;
}

NAT(EN_createContext)
{
    (void)self;
    ret->j = 0;
    if (!e2_wait_ready()) return true;
    EGLContext (*createContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = tl_egl_resolve("eglCreateContext");
    int v = a[0].i <= 1 ? 1 : a[0].i >= 3 && E2.es3 ? 3 : 2;
    app_ctx *share = (app_ctx *)(uintptr_t)a[1].j;
    app_ctx *c = calloc(1, sizeof(*c));
    for (int tries = 0; tries < 2 && !c->c; tries++) {
        const EGLint attr[] = { 0x3098, v, EGL_NONE };
        c->c = createContext(E2.dpy, E2.cfg, share && share->c ? share->c : E2.ui, attr);
        if (!c->c) { c->c = createContext(E2.dpy, E2.cfg, share && share->c ? share->c : NULL, attr); c->readback = c->c != NULL; }
        if (!c->c && v == 1) v = 2;
    }
    if (!c->c) { tl_log_line("egl: no ES %d context for the app's thread", v); free(c); return true; }
    c->version = v;
    tl_log_line("egl: the app made an ES %d context on its own thread%s", v, c->readback ? " (frames read back)" : "");
    ret->j = (int64_t)(uintptr_t)c;
    return true;
}
NAT(EN_destroyContext)
{
    (void)self; (void)ret;
    app_ctx *c = (app_ctx *)(uintptr_t)a[0].j;
    if (!c) return true;
    unsigned (*destroy)(EGLDisplay, EGLContext) = tl_egl_resolve("eglDestroyContext");
    if (destroy) destroy(E2.dpy, c->c);
    free(c);
    return true;
}
NAT(EN_createSurface)
{
    (void)self;
    ret->j = 0;
    if (!e2_wait_ready()) return true;
    EGLSurface (*createPbuffer)(EGLDisplay, EGLConfig, const EGLint *) = tl_egl_resolve("eglCreatePbufferSurface");
    int w = a[0].i > 0 ? a[0].i : 1, h = a[1].i > 0 ? a[1].i : 1;
    const EGLint attr[] = { 0x3057, w, 0x3056, h, EGL_NONE };
    EGLSurface pb = createPbuffer ? createPbuffer(E2.dpy, E2.cfg, attr) : NULL;
    if (!pb) { tl_log_line("egl: no %dx%d surface for the app", w, h); return true; }
    app_surf *s = calloc(1, sizeof(*s));
    s->pb = pb; s->w = w; s->h = h;
    ret->j = (int64_t)(uintptr_t)s;
    return true;
}
NAT(EN_destroySurface)
{
    (void)self; (void)ret;
    app_surf *s = (app_surf *)(uintptr_t)a[0].j;
    if (!s) return true;
    unsigned (*destroy)(EGLDisplay, EGLSurface) = tl_egl_resolve("eglDestroySurface");
    pthread_mutex_lock(&E2.lk);
    if (E2.on && (E2.tex == s->tex[0] || E2.tex == s->tex[1])) { E2.on = false; E2.seq++; }
    pthread_mutex_unlock(&E2.lk);
    if (destroy) destroy(E2.dpy, s->pb);
    free(s->px);
    free(s);
    return true;
}
/* makeCurrent(surface, context): no context releases the thread's */
NAT(EN_makeCurrent)
{
    (void)self;
    unsigned (*makeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = tl_egl_resolve("eglMakeCurrent");
    app_surf *s = (app_surf *)(uintptr_t)a[0].j;
    app_ctx *c = (app_ctx *)(uintptr_t)a[1].j;
    ret->j = 0;
    if (!E2.ready) { ret->z = !c; return true; }
    if (!c) { ret->z = makeCurrent(E2.dpy, NULL, NULL, NULL) != 0; return true; }
    EGLSurface surf = s ? s->pb : NULL;
    if (!surf) {
        /* a context with no surface: a small pbuffer per thread when the display cannot go surfaceless */
        static __thread EGLSurface tiny;
        if (makeCurrent(E2.dpy, NULL, NULL, c->c)) { ret->z = true; return true; }
        if (!tiny) { EGLSurface (*createPbuffer)(EGLDisplay, EGLConfig, const EGLint *) = tl_egl_resolve("eglCreatePbufferSurface"); const EGLint at[] = { 0x3057, 1, 0x3056, 1, EGL_NONE }; tiny = createPbuffer(E2.dpy, E2.cfg, at); }
        surf = tiny;
    }
    ret->z = makeCurrent(E2.dpy, surf, surf, c->c) != 0;
    if (!ret->z) tl_log_line("egl: makeCurrent failed for the app's thread");
    return true;
}
/* swap(surface, context, x, y, w, h): the frame the app drew goes on screen at the view's place */
NAT(EN_swap)
{
    (void)self;
    app_surf *s = (app_surf *)(uintptr_t)a[0].j;
    app_ctx *c = (app_ctx *)(uintptr_t)a[1].j;
    ret->j = 0;
    if (!s || !c) return true;
    void (*getIntegerv)(uint32_t, int32_t *) = gl_fn("glGetIntegerv");
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    void (*genTex)(int32_t, uint32_t *) = gl_fn("glGenTextures");
    void (*texParam)(uint32_t, uint32_t, int32_t) = gl_fn("glTexParameteri");
    void (*copyTex)(uint32_t, int32_t, uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t) = gl_fn("glCopyTexImage2D");
    void (*copyTexSub)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) = gl_fn("glCopyTexSubImage2D");
    void (*bindFb)(uint32_t, uint32_t) = gl_fn("glBindFramebuffer");
    void (*readPixels)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void *) = gl_fn("glReadPixels");
    void (*pixelStore)(uint32_t, int32_t) = gl_fn("glPixelStorei");
    void (*finish)(void) = gl_fn("glFinish");
    int32_t fb = 0, active = 0x84C0, tex = 0, pack = 4;
    if (c->version >= 2) getIntegerv(0x8CA6, &fb);                /* the app's framebuffer: the frame is the surface's own */
    getIntegerv(0x84E0, &active);
    if (fb && bindFb) bindFb(0x8D40, 0);
    if (c->readback) {
        getIntegerv(0x0D05, &pack);
        s->px = realloc(s->px, (size_t)s->w * s->h * 4);
        pixelStore(0x0D05, 4);
        readPixels(0, 0, s->w, s->h, 0x1908, 0x1401, s->px);
        pixelStore(0x0D05, pack);
        pthread_mutex_lock(&E2.lk);
        E2.px = realloc(E2.px, (size_t)s->w * s->h * 4);
        memcpy(E2.px, s->px, (size_t)s->w * s->h * 4);
        E2.pw = s->w; E2.ph = s->h; E2.tex = 0;
    } else {
        activeTex(0x84C0);
        getIntegerv(0x8069, &tex);
        int k = s->cur;
        if (!s->tex[k]) genTex(1, &s->tex[k]);
        bindTex(0x0DE1, s->tex[k]);
        if (s->tw[k] != s->w || s->th[k] != s->h) {
            texParam(0x0DE1, 0x2801, 0x2601); texParam(0x0DE1, 0x2800, 0x2601);
            texParam(0x0DE1, 0x2802, 0x812F); texParam(0x0DE1, 0x2803, 0x812F);
            copyTex(0x0DE1, 0, 0x1908, 0, 0, s->w, s->h, 0);
            s->tw[k] = s->w; s->th[k] = s->h;
        } else copyTexSub(0x0DE1, 0, 0, 0, 0, 0, s->w, s->h);
        bindTex(0x0DE1, (uint32_t)tex);
        activeTex((uint32_t)active);
        finish();
        s->cur ^= 1;
        pthread_mutex_lock(&E2.lk);
        E2.tex = s->tex[k]; E2.pw = s->w; E2.ph = s->h;
    }
    E2.x = a[2].i; E2.y = a[3].i; E2.w = a[4].i > 0 ? a[4].i : s->w; E2.h = a[5].i > 0 ? a[5].i : s->h;
    E2.on = true; E2.seq++;
    pthread_mutex_unlock(&E2.lk);
    if (fb && bindFb) bindFb(0x8D40, (uint32_t)fb);
    ret->z = true;
    return true;
}
/* the GL thread Husk drives GLSurfaceView from: there EGL10 answers for the context it made */
static pthread_t g_render_thread;
NAT(EN_isRenderThread) { (void)self; (void)a; ret->j = 0; ret->z = pthread_equal(pthread_self(), g_render_thread) != 0; return true; }
NAT(EN_hide) { (void)self; (void)a; (void)ret; pthread_mutex_lock(&E2.lk); E2.on = false; E2.seq++; pthread_mutex_unlock(&E2.lk); return true; }
static const struct { const char *name, *sig; dvm_native_fn fn; } k_eglnative[] = {
    { "createContext", "(IJ)J", EN_createContext }, { "destroyContext", "(J)V", EN_destroyContext },
    { "createSurface", "(II)J", EN_createSurface }, { "destroySurface", "(J)V", EN_destroySurface },
    { "makeCurrent", "(JJ)Z", EN_makeCurrent }, { "swap", "(JJIIII)Z", EN_swap },
    { "isRenderThread", "()Z", EN_isRenderThread }, { "hide", "()V", EN_hide },
    { NULL, NULL, NULL },
};
static dvm_native_fn egl_native_lookup(const char *name, const char *sig)
{
    for (int i = 0; k_eglnative[i].name; i++) if (!strcmp(k_eglnative[i].name, name) && !strcmp(k_eglnative[i].sig, sig)) return k_eglnative[i].fn;
    return NULL;
}

/* drawing the app's frame on the render thread: a quad at the view's place, the frame's bottom row first */
static void app_frame_draw(overlay *o, overlay *up, int vw, int vh)
{
    pthread_mutex_lock(&E2.lk);
    bool on = E2.on; uint32_t tex = E2.tex; int x = E2.x, y = E2.y, w = E2.w, h = E2.h;
    if (on && !tex && E2.px) { ov_upload(up, E2.px, E2.pw, E2.ph); }
    pthread_mutex_unlock(&E2.lk);
    if (!on) return;
    void (*viewport)(int32_t, int32_t, int32_t, int32_t) = gl_fn("glViewport");
    void (*useProgram)(uint32_t) = gl_fn("glUseProgram");
    void (*disable)(uint32_t) = gl_fn("glDisable");
    void (*bindTex)(uint32_t, uint32_t) = gl_fn("glBindTexture");
    void (*bindBuf)(uint32_t, uint32_t) = gl_fn("glBindBuffer");
    void (*attrPtr)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void *) = gl_fn("glVertexAttribPointer");
    void (*enableAttr)(uint32_t) = gl_fn("glEnableVertexAttribArray");
    void (*draw)(uint32_t, int32_t, int32_t) = gl_fn("glDrawArrays");
    void (*activeTex)(uint32_t) = gl_fn("glActiveTexture");
    viewport(x, vh - y - h, w, h);
    disable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90); disable(0x0BE2);
    useProgram(o->prog);
    activeTex(0x84C0);
    bindTex(0x0DE1, tex ? tex : up->tex);
    bindBuf(0x8892, o->vbo);
    attrPtr(0, 2, 0x1406, 0, 0, NULL);
    enableAttr(0);
    draw(0x0005, 0, 4);
    viewport(0, 0, vw, vh);
}
/* For EGL: whether this runtime's compositor holds the screen, and an app's own EGL window's frame for it (NULL: no longer shown) */
bool tl_javaapp_compositing(void) { pthread_mutex_lock(&E2.lk); bool r = E2.ready; pthread_mutex_unlock(&E2.lk); return r; }
static atomic_bool g_frame_sync;
void tl_javaapp_set_frame_sync(bool on)
{
    if (atomic_exchange(&g_frame_sync, on) != on) tl_log_line("javaapp: the app %s for its frame to be shown", on ? "waits" : "does not wait");
}
/* With frame sync on, the app thread waits here, inside its swap, until the render thread has drawn the frame. ANGLE numbers a command
 * buffer when it is made but takes every lower number for finished when one finishes: had the render thread made its buffer after the
 * app made its next one, and finished before that was even submitted, ANGLE would reuse the memory the draws of the app still read
 * (triangles in the wrong place) and read a frame back before it was drawn (black). In the swap the app has nothing unsubmitted. */
void tl_javaapp_app_pixels(const void *px, int w, int h)
{
    pthread_mutex_lock(&E2.lk);
    if (!px) { E2.on = false; E2.seq++; pthread_mutex_unlock(&E2.lk); return; }
    size_t n = (size_t)w * h * 4;
    if (E2.pw != w || E2.ph != h || !E2.px) E2.px = realloc(E2.px, n);
    if (E2.px) memcpy(E2.px, px, n);
    E2.pw = w; E2.ph = h; E2.tex = 0;
    E2.x = 0; E2.y = 0; E2.w = A.cfg.width; E2.h = A.cfg.height;
    E2.on = true;
    uint64_t mine = ++E2.seq;
    pthread_cond_broadcast(&E2.cv);
    int64_t until = now_ns() + 250000000ll;     /* no longer: the render thread may be held up by the screen */
    while (atomic_load(&g_frame_sync) && E2.shown < mine && !atomic_load(&A.paused) && !atomic_load(&A.ended)) {
        int64_t left = until - now_ns();
        if (left <= 0) break;
        struct timespec ts = { 0, (long)left };
        pthread_cond_timedwait_relative_np(&E2.cv, &E2.lk, &ts);
    }
    pthread_mutex_unlock(&E2.lk);
}
static uint64_t app_frame_seq(void) { pthread_mutex_lock(&E2.lk); uint64_t q = E2.seq; pthread_mutex_unlock(&E2.lk); return q; }
static void app_frame_shown(uint64_t q) { pthread_mutex_lock(&E2.lk); E2.shown = q; pthread_cond_broadcast(&E2.cv); pthread_mutex_unlock(&E2.lk); }
/* Sleep ns, or until the app has a frame after seq. */
static void app_frame_wait(uint64_t seq, long ns)
{
    struct timespec ts = { 0, ns };
    pthread_mutex_lock(&E2.lk);
    if (E2.seq == seq) pthread_cond_timedwait_relative_np(&E2.cv, &E2.lk, &ts);
    pthread_mutex_unlock(&E2.lk);
}
static bool app_frame_on(void) { pthread_mutex_lock(&E2.lk); bool q = E2.on; pthread_mutex_unlock(&E2.lk); return q; }

/*
 * The render thread: one EGL surface on the app's screen, and on it, each frame, what the app's GLSurfaceView renderer draws (in
 * the app's own context) with the window's views over it (in Husk's). An app without GL still gets this thread for its views.
 */
static void *gl_main(void *arg)
{
    (void)arg;
    pthread_setname_np("GLThread");
    EGLDisplay (*getDisplay)(void *) = tl_egl_resolve("eglGetDisplay");
    unsigned (*initialize)(EGLDisplay, EGLint *, EGLint *) = tl_egl_resolve("eglInitialize");
    unsigned (*bindAPI)(unsigned) = tl_egl_resolve("eglBindAPI");
    unsigned (*chooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = tl_egl_resolve("eglChooseConfig");
    EGLContext (*createContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = tl_egl_resolve("eglCreateContext");
    EGLSurface (*createWindowSurface)(EGLDisplay, EGLConfig, void *, const EGLint *) = tl_egl_resolve("eglCreateWindowSurface");
    unsigned (*makeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = tl_egl_resolve("eglMakeCurrent");
    unsigned (*swapBuffers)(EGLDisplay, EGLSurface) = tl_egl_resolve("eglSwapBuffers");
    unsigned (*swapInterval)(EGLDisplay, EGLint) = tl_egl_resolve("eglSwapInterval");
    if (!getDisplay || !createWindowSurface || !swapBuffers) { tl_log_line("javaapp: EGL is not available"); return NULL; }
    EGLDisplay dpy = getDisplay(NULL);
    EGLint major = 0, minor = 0;
    initialize(dpy, &major, &minor);
    bindAPI(0x30A0);
    EGLConfig cfg = NULL; EGLint ncfg = 0;
    const EGLint want3[] = { 0x3040, 0x40, 0x3033, 0x5, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 24, 0x3026, 8, EGL_NONE };
    const EGLint want2[] = { 0x3040, 0x4, 0x3033, 0x5, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 24, 0x3026, 8, EGL_NONE };
    bool es3 = chooseConfig(dpy, want3, &cfg, 1, &ncfg) && ncfg >= 1;
    if (!es3 && (!chooseConfig(dpy, want2, &cfg, 1, &ncfg) || ncfg < 1)) { tl_log_line("javaapp: no EGL config"); return NULL; }
    const EGLint ui_attr[] = { 0x3098, 2, EGL_NONE };
    EGLContext ui = createContext(dpy, cfg, NULL, ui_attr), app = NULL;
    EGLSurface surf = createWindowSurface(dpy, cfg, tl_nwindow_get(), NULL);
    if (!ui || !surf || !makeCurrent(dpy, surf, surf, ui)) { tl_log_line("javaapp: no GL context"); return NULL; }
    if (swapInterval) swapInterval(dpy, 1);
    overlay ov = { 0 }, appov = { 0 }, appup = { 0 };
    video_gl vgl = { 0 };
    ov_init(&ov);
    video_gl_init(&vgl);
    ov_init_flip(&appov, true);
    ov_init_flip(&appup, true);
    g_render_thread = pthread_self();
    pthread_mutex_lock(&E2.lk);
    E2.dpy = dpy; E2.cfg = cfg; E2.ui = ui; E2.es3 = es3; E2.ready = true;
    pthread_cond_broadcast(&E2.cv);
    pthread_mutex_unlock(&E2.lk);
    uint64_t app_seq = 0, vid_seq = 0, lay_seq = 0;
    int held = 0;
    /* Layer Z order: layers are queued in View-tree draw order, but the UI bitmap holds
     * everything else -- ancestors painted before a layer and dialogs painted after it are
     * indistinguishable in one bitmap, so no order is fully correct without Java splitting
     * the UI frame. Above the UI (default) layers are always visible but can paint over a
     * dialog; TL_LAYERS_BELOW_UI=1 flips it (dialogs win, layers under opaque ancestors
     * disappear). Default keeps current behaviour; the real fix is a Java-side split. */
    bool layers_below_ui = getenv("TL_LAYERS_BELOW_UI") != NULL;
    /* Last presented video geometry, for the atomic-present hold below. */
    bool pres_vid_on = false, have_pres = false;
    int pres_vx = 0, pres_vy = 0, pres_vw = 0, pres_vh = 0;
    int vid_hold = 0, lay_hold = 0, idle_ticks = 0;
    void (*clearColor)(float, float, float, float) = gl_fn("glClearColor");
    void (*clear)(uint32_t) = gl_fn("glClear");
    tl_log_line("javaapp: render thread ready (ES %d available), %dx%d", es3 ? 3 : 2, A.cfg.width, A.cfg.height);

    jobj *gl10 = NULL, *app_renderer = NULL, *app_view = NULL;
    jvalue p1[1];
    unsigned (*destroyContext)(EGLDisplay, EGLContext) = tl_egl_resolve("eglDestroyContext");
    int64_t next = now_ns();
    while (!atomic_load(&A.ended)) {
        if (atomic_load(&A.paused)) { usleep(20000); next = now_ns(); continue; }
        bool drew = false;
        /* the app's renderer, once its GLSurfaceView is on screen */
        jobj *want = __atomic_load_n(&A.gl_renderer, __ATOMIC_ACQUIRE);
        if (want && app && want != app_renderer) {
            /* another view's renderer: the old context goes with the old view, as with GLThread's EGL teardown */
            makeCurrent(dpy, surf, surf, ui);
            if (destroyContext) destroyContext(dpy, app);
            app = NULL;
            tl_log_line("javaapp: the previous GL context is released for the new view");
        }
        if (want && !app) {
            app_renderer = want; app_view = A.gl_view;   /* the view and renderer startGL gave together */
            /* GLSurfaceView's default is OpenGL ES 1 (fixed function, through ANGLE's ES1 front end); 2 and 3 as asked */
            int es = A.gl_version >= 3 && es3 ? 3 : A.gl_version <= 1 ? 1 : 2;
            const EGLint attr[] = { 0x3098, es, EGL_NONE };
            app = createContext(dpy, cfg, NULL, attr);
            if (!app && es == 1) {
                tl_log_line("javaapp: no GL ES 1 context; the app gets ES 2");
                es = 2;
                const EGLint attr2[] = { 0x3098, 2, EGL_NONE };
                app = createContext(dpy, cfg, NULL, attr2);
            }
            if (!app || !makeCurrent(dpy, surf, surf, app)) { tl_log_line("javaapp: no GL ES %d context for the app", es); A.gl_renderer = NULL; app = NULL; }
            else {
                tl_log_line("javaapp: the app's GL ES %d context is ready", es);
                gl10 = dvm_new_object(dvm_class_named("android/opengl/HuskGL10"));
                dvm_slots(gl10);
                tl_jclass *cfgc = dvm_class_named("javax/microedition/khronos/egl/HuskEGL$Config");
                jobj *eglcfg = cfgc ? dvm_new_object(cfgc) : NULL;
                if (eglcfg) dvm_slots(eglcfg);
                jvalue p2[2] = { L(gl10), L(eglcfg) };
                tl_jni_call(app_renderer, "onSurfaceCreated", "(Ljavax/microedition/khronos/opengles/GL10;Ljavax/microedition/khronos/egl/EGLConfig;)V", p2);
                if (tl_jni_pending()) log_pending("onSurfaceCreated");
                jvalue p3[3] = { L(gl10), I(A.cfg.width), I(A.cfg.height) };
                tl_jni_call(app_renderer, "onSurfaceChanged", "(Ljavax/microedition/khronos/opengles/GL10;II)V", p3);
                if (tl_jni_pending()) log_pending("onSurfaceChanged");
                p1[0] = L(gl10);
            }
        }
        const uint8_t *px; int fw, fh; bool any;
        /* the views' new frame waits for the app's own next one, when it has a window (tl_javaapp_app_pixels), but not for long */
        bool sync = atomic_load(&g_frame_sync);
        bool hold = sync && !app && app_frame_on() && app_frame_seq() == app_seq && held < 6;
        int dirty[4] = { 0, 0, 0, 0 }; bool has_dirty = false;
        bool fresh = !hold && tl_ui_frame_take(&px, &fw, &fh, &any, dirty, &has_dirty);
        held = hold ? held + 1 : 0;
        int64_t ui_ns = 0;
        if (fresh) {
            makeCurrent(dpy, surf, surf, ui);
            int64_t t0 = now_ns();
            if (any) {
                if (has_dirty) ov_upload_dirty(&ov, px, fw, fh, dirty[0], dirty[1], dirty[2], dirty[3]);
                else ov_upload(&ov, px, fw, fh);
                video_hole_apply();     /* hole + this UI frame take effect in one composite */
            } else ov.tw = ov.th = 0;
            ui_ns = now_ns() - t0;
            tl_ui_frame_done();
        }
        if (app) {
            makeCurrent(dpy, surf, surf, app);
            jvalue draw = tl_jni_call(app_view, "huskBeginFrame", "()Z", NULL);
            if (tl_jni_pending()) log_pending("a queued GL event");
            /* the view's surface changed size (laid out again: the app hid the bars, or turned): onSurfaceChanged again, as GLThread does */
            jvalue rs = tl_jni_call(app_view, "huskTakeResize", "()J", NULL);
            if (tl_jni_pending()) log_pending("huskTakeResize");
            if (rs.j) {
                jvalue p3[3] = { L(gl10), I((int)(rs.j >> 32)), I((int)(rs.j & 0xffffffff)) };
                tl_log_line("javaapp: the GL view is now %dx%d", (int)(rs.j >> 32), (int)(rs.j & 0xffffffff));
                tl_jni_call(app_renderer, "onSurfaceChanged", "(Ljavax/microedition/khronos/opengles/GL10;II)V", p3);
                if (tl_jni_pending()) log_pending("onSurfaceChanged");
                draw.z = true;
            }
            /* a new frame of views needs the scene under it again: what was swapped is gone */
            if (draw.z || fresh || atomic_exchange(&A.render_requested, false)) {
                /* through the view, which skips the frame while it is paused; and not for a view another has replaced */
                if (__atomic_load_n(&A.gl_renderer, __ATOMIC_ACQUIRE) == app_renderer) {
                    tl_jni_call(app_view, "huskDrawFrame", "(Ljavax/microedition/khronos/opengles/GL10;)V", p1);
                    if (tl_jni_pending()) log_pending("onDrawFrame");
                }
                drew = true;
            }
        }
        uint64_t q = app_frame_seq();
        bool app_fresh = q != app_seq;
        app_seq = q;
        uint64_t vq = video_seq(), lq = layer_seq();
        bool vid_fresh = vq != vid_seq, lay_fresh = lq != lay_seq;
        /* Atomic present (Andarium's drop-to-keep-cadence, applied to coherence): a swapped
         * frame must be self-consistent. The video rect is a snapshot from release time and
         * the transparent hole it shows through is in the UI bitmap, so presenting a video
         * geometry change (appear / move / resize / hide) against the previous UI frame --
         * or new layers against the previous UI frame -- shows one incoherent frame: video
         * peeking past the hole edge, covered by stale opaque UI, or a black hole. That
         * alternating mismatch is the up/down flicker. So when only the video geometry or
         * the layers changed and no UI frame came with them, hold the previous complete
         * frame for up to two ticks waiting for the UI frame to pair with; on timeout
         * present anyway (never stall, never read back). Steady-state video (same rect)
         * presents immediately, and the GLSurfaceView / app-frame / web paths never hold. */
        bool vid_on; int vx, vy, vw2, vh2;
        video_state(&vid_on, &vx, &vy, &vw2, &vh2);
        bool vid_geo = vid_fresh && (!have_pres || vid_on != pres_vid_on
                       || (vid_on && (vx != pres_vx || vy != pres_vy || vw2 != pres_vw || vh2 != pres_vh)));
        bool want_present = drew || fresh || app_fresh || vid_fresh || lay_fresh;
        bool hold_present = want_present && !app && !drew && !fresh && !app_fresh
            && ((vid_geo && vid_hold < 2) || (lay_fresh && lay_hold < 2));
        if (hold_present) {
            if (vid_geo) vid_hold++;
            if (lay_fresh) lay_hold++;
            PF.holds++;
            /* vid_seq/lay_seq stay stale, so the change is still fresh next tick */
        } else if (want_present) {
            if ((vid_geo && vid_hold >= 2 && !fresh) || (lay_fresh && lay_hold >= 2 && !fresh)) PF.hold_timeouts++;
            vid_seq = vq; lay_seq = lq;
            vid_hold = lay_hold = 0;
            int64_t comp_t0 = now_ns();
            unsigned long long vid_up0 = atomic_load(&g_video_upload_ns);
            makeCurrent(dpy, surf, surf, ui);
            if (!app) { clearColor(0, 0, 0, tl_web_any_visible() && !app_frame_on() ? 0 : 1); clear(0x4000); }     /* web views show through from under the screen */
            if (!app) app_frame_draw(&appov, &appup, A.cfg.width, A.cfg.height);
            if (!app) video_draw(&vgl, A.cfg.width, A.cfg.height);   /* under the window's views, like a SurfaceView */
            int64_t lay_t0 = now_ns();
            if (!app && layers_below_ui) layers_draw(&ov, A.cfg.width, A.cfg.height, atomic_load(&A.frames));
            if (tl_ui_has_frame()) ov_draw(&ov, A.cfg.width, A.cfg.height);
            if (!app && !layers_below_ui) layers_draw(&ov, A.cfg.width, A.cfg.height, atomic_load(&A.frames));
            int64_t lay_ns = now_ns() - lay_t0;
            int64_t swap_t0 = now_ns();
            swapBuffers(dpy, surf);
            int64_t swap_ns = now_ns() - swap_t0;
            atomic_fetch_add(&A.frames, 1);
            if (!app) { pres_vid_on = vid_on; pres_vx = vx; pres_vy = vy; pres_vw = vw2; pres_vh = vh2; have_pres = true; }
            pf_frame(ui_ns, (int64_t)(atomic_load(&g_video_upload_ns) - vid_up0), lay_ns, swap_ns, now_ns() - comp_t0);
        }
        if (app_fresh) app_frame_shown(q);
        /* Pacing: drop missed ticks instead of bursting to catch up (a slow frame must not
         * drag the cadence or queue extra swaps inside one vsync). Idle: with nothing fresh
         * for a while, wake less often -- capped near 60 Hz checks so a tap's first frame
         * is never delayed more than ~16 ms. pace_div is the thermal governor's step. */
        idle_ticks = want_present ? 0 : idle_ticks + 1;
        int64_t period = tl_vsync_ns() * PF.pace_div;
        if (idle_ticks > 60 && period < 16666666ll) period = period * 2 < 16666666ll ? period * 2 : 16666666ll;
        next += period;
        int64_t late = now_ns() - next;
        if (late > period) { PF.dropped_ticks += (unsigned long)(late / period); next = now_ns() + period; }
        else if (late < 0 && !sync) { struct timespec ts = { 0, (long)(-late) }; nanosleep(&ts, NULL); }
        else if (late < 0) {
            app_frame_wait(app_seq, (long)(-late));
            if (now_ns() < next) next = now_ns();       /* woken by the app's frame: the next tick counts from it */
        }
    }
    /* Session end: release the EGL surface bound to the old host layer and both
       contexts, so the next launch binds its new layer cleanly. */
    makeCurrent(dpy, NULL, NULL, NULL);
    unsigned (*destroySurface)(EGLDisplay, EGLSurface) = tl_egl_resolve("eglDestroySurface");
    if (destroySurface) destroySurface(dpy, surf);
    if (destroyContext) { if (app) destroyContext(dpy, app); destroyContext(dpy, ui); }
    tl_log_line("javaapp: render thread ended, EGL surface released");
    return NULL;
}

/* ================================================================== the driver */

static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static bool pool_str(const uint8_t *pool, size_t sz, uint32_t idx, char *out, size_t n)
{
    uint32_t count = rd32le(pool + 8), flags = rd32le(pool + 16), strings = rd32le(pool + 20);
    if (idx >= count) return false;
    uint32_t off = rd32le(pool + 28 + 4 * idx);
    const uint8_t *p = pool + strings + off;
    if (p >= pool + sz) return false;
    if (flags & 0x100) {                                       /* UTF-8 */
        if (*p & 0x80) p += 2; else p++;
        size_t len = *p; if (*p & 0x80) { len = ((size_t)(p[0] & 0x7f) << 8) | p[1]; p += 2; } else p++;
        snprintf(out, n, "%.*s", (int)len, (const char *)p);
    } else {
        size_t len = rd16le(p); p += 2;
        size_t k = 0;
        for (size_t i = 0; i < len && k + 1 < n; i++) { uint16_t c = rd16le(p + 2 * i); out[k++] = c < 0x80 ? (char)c : '?'; }
        out[k] = 0;
    }
    return true;
}

/* The launcher activity and package, from the binary manifest. */
bool tl_javaapp_manifest(const char *apk, char *pkg, size_t pn, char *activity, size_t an, char *application, size_t apn)
{
    tl_zip z; char err[160];
    if (!tl_zip_open(&z, apk, err, sizeof(err))) return false;
    bool ok = false;
    const tl_zip_entry *e = tl_zip_find(&z, "AndroidManifest.xml");
    const uint8_t *d; size_t len; bool owned = false;
    char act[260] = "", found[260] = "", app[260] = "";
    if (application && apn) application[0] = 0;
    if (e && tl_zip_data(&z, e, 8u << 20, &d, &len, &owned, err, sizeof(err)) && len > 8 && rd16le(d) == 0x0003) {
        const uint8_t *pool = NULL; size_t psz = 0;
        const uint8_t *resmap = NULL; uint32_t nres = 0;              /* string index -> attribute resource id */
        for (size_t off = rd16le(d + 2); off + 8 <= len; ) {
            uint16_t type = rd16le(d + off); uint32_t size = rd32le(d + off + 4);
            if (size < 8 || off + size > len) break;
            if (type == 0x0001) { pool = d + off; psz = size; }
            else if (type == 0x0180) { resmap = d + off + rd16le(d + off + 2); nres = (size - rd16le(d + off + 2)) / 4; }
            else if (type == 0x0102 && pool && size >= 36) {
                const uint8_t *el = d + off;
                char name[64] = "";
                pool_str(pool, psz, rd32le(el + 20), name, sizeof(name));
                uint16_t astart = rd16le(el + 24), asize = rd16le(el + 26), acount = rd16le(el + 28);
                for (unsigned i = 0; i < acount; i++) {
                    const uint8_t *at = el + 16 + astart + (size_t)i * asize;
                    char an2[64] = "", av[260] = "";
                    uint32_t ni = rd32le(at + 4);
                    if (!pool_str(pool, psz, ni, an2, sizeof(an2))) continue;
                    /* a shrunk manifest keeps only the attribute's resource id (PayPal's): name and targetActivity by id */
                    if (!an2[0] && resmap && ni < nres) {
                        uint32_t id = rd32le(resmap + 4 * ni);
                        if (id == 0x01010003) snprintf(an2, sizeof(an2), "name"); else if (id == 0x01010202) snprintf(an2, sizeof(an2), "targetActivity");
                    }
                    if (rd32le(at + 8) != 0xFFFFFFFFu) pool_str(pool, psz, rd32le(at + 8), av, sizeof(av));
                    if (!strcmp(name, "manifest") && !strcmp(an2, "package")) snprintf(pkg, pn, "%s", av);
                    if (!strcmp(name, "application") && !strcmp(an2, "name")) snprintf(app, sizeof(app), "%s", av);
                    if ((!strcmp(name, "activity") || !strcmp(name, "activity-alias")) && !strcmp(an2, "name")) snprintf(act, sizeof(act), "%s", av);
                    if (!strcmp(name, "activity-alias") && !strcmp(an2, "targetActivity")) snprintf(act, sizeof(act), "%s", av);
                    if (!strcmp(name, "category") && !strcmp(an2, "name") && !strcmp(av, "android.intent.category.LAUNCHER") && act[0] && !found[0]) snprintf(found, sizeof(found), "%s", act);
                }
            }
            off += size;
        }
    }
    if (found[0]) {
        if (found[0] == '.') snprintf(activity, an, "%s%s", pkg, found);
        else if (!strchr(found, '.')) snprintf(activity, an, "%s.%s", pkg, found);
        else snprintf(activity, an, "%s", found);
        ok = true;
    }
    /* the app's Application subclass, created and its onCreate run before any activity */
    if (app[0] && application && apn) {
        if (app[0] == '.') snprintf(application, apn, "%s%s", pkg, app);
        else if (!strchr(app, '.')) snprintf(application, apn, "%s.%s", pkg, app);
        else snprintf(application, apn, "%s", app);
    }
    if (owned) free((void *)d);
    tl_zip_close(&z);
    return ok;
}

/* The pending exception's stack trace, through android.util.Log, line by line; the exception is cleared. */
static void log_pending_stack(void)
{
    jobj *e = tl_jni_pending_object();
    if (!e) return;
    tl_jni_clear();
    jvalue a[1] = { L(e) }, r;
    if (!tl_dvm_call_static("android/util/Log", "getStackTraceString", "(Ljava/lang/Throwable;)Ljava/lang/String;", a, &r)) { tl_jni_clear(); return; }
    const char *t = tl_jni_string(r.l);
    while (t && *t) {
        const char *nl = strchr(t, '\n');
        int len = nl ? (int)(nl - t) : (int)strlen(t);
        tl_log_line("javaapp:   %.*s", len, t);
        t = nl ? nl + 1 : NULL;
    }
}

static void *app_main(void *arg)
{
    void tl_thread_altstack(void); tl_thread_altstack();
    (void)arg;
    pthread_setname_np("main");
    jvalue r;
    bool ok = false;
    if (tl_dvm_defines_class("husk/AppRunner")) {
        jvalue a[2] = { L(dvm_new_string_utf8(A.activity)), L(A.application[0] ? dvm_new_string_utf8(A.application) : NULL) };
        ok = tl_dvm_call_static("husk/AppRunner", "run", "(Ljava/lang/String;Ljava/lang/String;)V", a, &r);
    } else if (tl_dvm_defines_class("android/app/ActivityThread")) {
        tl_log_line("javaapp: AOSP ActivityThread on the boot path");
        jobj *args = tl_jni_new_obj_array(tl_jni_class("java/lang/String"), 0);
        jvalue a[1] = { L(args) };
        ok = tl_dvm_call_static("android/app/ActivityThread", "main", "([Ljava/lang/String;)V", a, &r);
    } else {
        tl_log_line("javaapp: no AppRunner and no ActivityThread on the boot path");
    }
    if (!ok) {
        char buf[800];
        tl_log_line("javaapp: the app's main thread ended with %s", tl_dvm_describe_pending(buf, sizeof(buf)) ? buf : "?");
        log_pending_stack();
        atomic_store(&A.ended, true);
    }
    return NULL;
}

/* An empty file in the native library directory for each library the APKs carry: ClassLoader.findLibrary() and File.exists() checks
 * find it (Unity asks the class loader where libil2cpp is), while loading still takes the library from the APK by its name. */
static void stub_lib(const char *name, uint64_t size, void *dir)
{
    (void)size;
    char p[1400]; snprintf(p, sizeof(p), "%s/%s", (const char *)dir, name);
    struct stat st;
    if (stat(p, &st) != 0) { int fd = open(p, O_CREAT | O_WRONLY, 0755); if (fd >= 0) close(fd); }
}

bool tl_javaapp_start(const tl_javaapp_config *cfg)
{
    atomic_store(&A.ended, false);
    atomic_store(&A.paused, false);
    atomic_store(&A.frames, 0);
    pthread_mutex_lock(&A.q_lock); A.qn = 0; pthread_mutex_unlock(&A.q_lock);
    A.gl_view = NULL; A.gl_renderer = NULL; A.content = NULL; A.gl_started = false;
    /* stores into a library's executable view (data sharing a page with its code, as Unity's does) go through the writable one */
    { void tl_codewrite_enable(void); tl_codewrite_enable(); }
    A.cfg = *cfg;
    snprintf(A.apk, sizeof(A.apk), "%s", cfg->apk_path);
    /* JIT-less mode: LuaJIT (LÖVE games) runs its interpreter, as the SDL driver already has it do */
    if (getenv("TL_NO_XMEM")) { void tl_luajit_interpreter_only(void); tl_luajit_interpreter_only(); }
    /* an app whose manifest needs OpenGL ES 3.1 or 3.2 is told the driver has it (ANGLE over Metal stops at 3.0; the shim writes
       its 310/320 es shaders down), as it would otherwise refuse to start */
    { int tl_manifest_gles(const char *); void tl_egl_es3_claim(int); int gv = tl_manifest_gles(cfg->apk_path);
      if (gv >= 0x30001) { tl_egl_es3_claim(gv & 0xffff); tl_log_line("egl: the manifest asks for OpenGL ES 3.%d: the driver is described so", gv & 0xffff); } }
    /* the data folder as its canonical path: apps check where a file lands with getCanonicalPath() against getFilesDir() or
       getExternalFilesDir() (Sims FreePlay's zip-slip guard refused all its game data), and on iOS the container is /var/...,
       which is /private/var/... once resolved */
    mkdir(cfg->data_dir, 0755);
    /* ...unless that path has a space, which an Android data path never has: Qt splits its library list on them (a Mac volume
       name has one) */
    { char canon[PATH_MAX]; snprintf(A.data, sizeof(A.data), "%s", realpath(cfg->data_dir, canon) && !strchr(canon, ' ') ? canon : cfg->data_dir); }
    snprintf(A.ext, sizeof(A.ext), "%s/sdcard", A.data);
    snprintf(A.fwres, sizeof(A.fwres), "%s", cfg->framework_res ? cfg->framework_res : "");
    for (int i = 0; i < 4; i++) A.insets[i] = cfg->insets[i];
    mkdir(A.data, 0755); mkdir(A.ext, 0755);
    if (!tl_javaapp_manifest(cfg->apk_path, A.pkg, sizeof(A.pkg), A.activity, sizeof(A.activity), A.application, sizeof(A.application))) {
        /* a feature split can declare the launcher (Chromium's: the "chrome" split has the Main alias) */
        const char *tl_ld_queued_split(int i);
        bool got = false;
        for (int i = 0; !got && tl_ld_queued_split(i); i++) {
            char spkg[260] = "";
            got = tl_javaapp_manifest(tl_ld_queued_split(i), spkg, sizeof(spkg), A.activity, sizeof(A.activity), NULL, 0);
            if (got && !A.pkg[0]) snprintf(A.pkg, sizeof(A.pkg), "%s", spkg);
        }
        if (!got) { tl_log_line("javaapp: the manifest names no launcher activity"); return false; }
    }
    if (cfg->package_name && cfg->package_name[0]) snprintf(A.pkg, sizeof(A.pkg), "%s", cfg->package_name);
    husk_aosp_set_session(A.pkg, cfg->width, cfg->height);
    if (cfg->activity_class) snprintf(A.activity, sizeof(A.activity), "%s", cfg->activity_class);
    if (cfg->application_class) snprintf(A.application, sizeof(A.application), "%s", cfg->application_class);
    tl_log_line("javaapp: %s, launcher %s, application %s", A.pkg, A.activity, A.application[0] ? A.application : "(none)");
    tl_nwindow_configure(cfg->width, cfg->height, cfg->metal_layer);
    if (cfg->angle_egl && !tl_egl_init(cfg->angle_egl, cfg->angle_gles, cfg->frame_dir, cfg->frame_every)) return false;
    { void tl_set_data_dir(const char *dir); tl_set_data_dir(A.data); }
    /* the environment every Android process starts with (TrustedCertificateStore builds paths from ANDROID_DATA) */
    setenv("ANDROID_DATA", "/data", 0); setenv("ANDROID_ROOT", "/system", 0); setenv("ANDROID_STORAGE", "/storage", 0);
    setenv("EXTERNAL_STORAGE", "/sdcard", 0); setenv("ANDROID_ASSETS", "/system/app", 0); setenv("BOOTCLASSPATH", "", 0);
    if (!tl_ld_add_apk(cfg->apk_path)) return false;
    if (!tl_dvm_add_apk(cfg->apk_path)) return false;
    if (cfg->extra_dex && !tl_dvm_add_apk(cfg->extra_dex)) { tl_log_line("javaapp: extra test DEX did not open"); return false; }
    { char lib[1100]; snprintf(lib, sizeof(lib), "%s/lib", A.data); mkdir(lib, 0755); tl_ld_apk_libs(stub_lib, lib); }
    { pthread_attr_t rt; pthread_attr_init(&rt); pthread_attr_setstacksize(&rt, 64u << 20); A.gl_thread_started = pthread_create(&A.gl_thread, &rt, gl_main, NULL) == 0; }
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 256u << 20);
    A.app_started = pthread_create(&A.app_thread, &at, app_main, NULL) == 0;
    return A.app_started;
}

void tl_javaapp_stop(void)
{
    atomic_store(&A.ended, true);
    if (A.app_started) { pthread_join(A.app_thread, NULL); A.app_started = false; }
    if (A.gl_thread_started) { pthread_join(A.gl_thread, NULL); A.gl_thread_started = false; }
    A.gl_started = false;
    A.gl_view = NULL; A.gl_renderer = NULL; A.content = NULL;
    pthread_mutex_lock(&E2.lk);
    E2.on = false; E2.ready = false; E2.tex = 0; E2.seq++;
    pthread_cond_broadcast(&E2.cv);
    pthread_mutex_unlock(&E2.lk);
    tl_ui_frame_reset();
    tl_compositor_reset();
    pthread_mutex_lock(&A.q_lock); A.qn = 0; pthread_mutex_unlock(&A.q_lock);
    jvalue r;
    if (tl_dvm_defines_class("husk/AppRunner")) tl_dvm_call_static("husk/AppRunner", "resetSession", "()V", NULL, &r);
    atomic_store(&A.ended, false);
    atomic_store(&A.paused, false);
    atomic_store(&A.frames, 0);
}

void tl_javaapp_touch(int phase, int id, float x, float y)
{
    union { float f; int32_t i; } fx, fy; fx.f = x; fy.f = y;
    pthread_mutex_lock(&A.q_lock);
    if (A.qn + 4 <= 4096) { A.q[A.qn++] = phase; A.q[A.qn++] = id; A.q[A.qn++] = fx.i; A.q[A.qn++] = fy.i; }
    pthread_mutex_unlock(&A.q_lock);
}
void tl_javaapp_key(int code, bool down) { tl_javaapp_touch(4, code, down ? 1e-45f : 0.0f, 0); }
void tl_javaapp_back(void) { tl_javaapp_touch(5, 0, 0, 0); }
void tl_javaapp_set_paused(bool p)
{
    if (atomic_exchange(&A.paused, p) != p) tl_javaapp_touch(6, p ? 1 : 0, 0, 0);     /* the activity pauses and resumes with the host */
}
unsigned long tl_javaapp_frames(void) { return atomic_load(&A.frames); }
bool tl_javaapp_ended(void) { return atomic_load(&A.ended); }
