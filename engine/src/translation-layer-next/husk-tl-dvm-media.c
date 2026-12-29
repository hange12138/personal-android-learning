/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Decoders for Java apps' android.media.MediaCodec (husk.MediaCodecNative's natives): H.264 and HEVC through VideoToolbox, AAC and
 * MP3 through AudioToolbox -- the same frameworks on iOS and macOS.
 *
 * Video: MediaCodec takes Annex-B access units (start codes, parameter sets in band or as csd-0/csd-1); VideoToolbox takes
 * length-prefixed NAL units under a format description built from the parameter sets. Each queued access unit is converted and
 * decoded synchronously; decoded frames (420v biplanar YUV pixel buffers, like ALink's zero-copy path) come out in decode order, so they wait in a small buffer sorted by
 * presentation time and leave it in display order, as MediaCodec hands them out. The Java side draws a frame into a Bitmap
 * (renderFrame) and the Bitmap into the app's Surface.
 *
 * Audio: one compressed packet per queued buffer (as MediaCodec is fed), decoded to interleaved 16-bit PCM.
 */
#define _DARWIN_C_SOURCE
#include <Accelerate/Accelerate.h>
#include <AudioToolbox/AudioToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "husk-tl-dvm-internal.h"

void tl_log_line(const char *fmt, ...);
typedef struct { uint32_t width, height, stride; int32_t format; uint32_t flags; } tl_abitmap_info;
int tl_AndroidBitmap_getInfo(void *env, void *bitmap, tl_abitmap_info *info);
int tl_AndroidBitmap_lockPixels(void *env, void *bitmap, void **addr);

#define NAT(fn) static bool fn(jobj *self, const jvalue *a, jvalue *ret)
static jvalue I(int32_t v) { jvalue r; r.j = (uint32_t)v; return r; }
static jvalue J(int64_t v) { jvalue r; r.j = v; return r; }
static jvalue Z(bool v) { jvalue r; r.j = v; return r; }
static jvalue L(void *p) { jvalue r; r.j = 0; r.l = p; return r; }

enum { K_AVC = 1, K_HEVC, K_AAC, K_MP3 };
enum { FLAG_EOS = 4 };
#define REORDER 4                                   /* frames held to put decode order into display order */

typedef struct frame { CVPixelBufferRef pb; int64_t pts; struct frame *next; } frame;
typedef struct pcm { uint8_t *data; int len; int64_t pts; struct pcm *next; } pcm;
typedef struct { uint8_t *d; size_t n; } blob;

typedef struct codec {
    int kind;
    pthread_mutex_t lock;
    bool trace;
    /* video */
    blob vps, sps, pps;
    bool params_changed;
    CMVideoFormatDescriptionRef fmt;
    VTDecompressionSessionRef vt;
    frame *sorted; int nsorted;                     /* decoded, by presentation time */
    frame *ready, **ready_tail; int nready;         /* in display order, for the Java side */
    long dropped;
    int width, height;
    long decoded, failed;
    /* metering (low-frequency log; see vt_out and M_destroy) */
    long submits, flushes, session_reuses, session_rebuilds, last_report;
    int64_t submit_ns, submit_max_ns;
    /* audio */
    AudioConverterRef conv;
    AudioStreamBasicDescription in, out;
    const uint8_t *packet; UInt32 packet_len; AudioStreamPacketDescription desc;
    pcm *pcms, **pcm_tail;
    int rate, channels;
} codec;

static bool trace_on(void) { static int t = -1; if (t < 0) t = getenv("TL_MEDIA_TRACE") != NULL; return t; }
static int64_t mono_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec; }

/* ---- video ---- */

static void blob_set(blob *b, const uint8_t *d, size_t n, bool *changed)
{
    if (b->n == n && b->d && !memcmp(b->d, d, n)) return;
    free(b->d); b->d = malloc(n); memcpy(b->d, d, n); b->n = n;
    *changed = true;
}

/* Safety net behind the Java side's output backpressure: never let decoded frames pile up without bound
   (each is a full-size BGRA buffer). The oldest ready frame goes first; a dropped frame is a glitch,
   an unbounded queue is a jetsam kill. */
static int max_queued_frames(void) { bool tl_mm_address_space_short(void); return tl_mm_address_space_short() ? 12 : 24; }  /* 省地址档队列减半 */
static void ready_push(codec *c, frame *f)
{
    f->next = NULL; *c->ready_tail = f; c->ready_tail = &f->next; c->nready++;
    while (c->nready + c->nsorted > max_queued_frames() && c->ready) {
        frame *old = c->ready; c->ready = old->next; c->nready--;
        if (!c->ready) c->ready_tail = &c->ready;
        CVPixelBufferRelease(old->pb); free(old);
        if (++c->dropped == 1 || c->trace) tl_log_line("media: frame queue full, dropping oldest (backpressure missing upstream)");
    }
}
/* the earliest sorted frame moves to the ready queue */
static void release_sorted(codec *c, int keep)
{
    while (c->nsorted > keep) {
        frame *f = c->sorted; c->sorted = f->next; c->nsorted--;
        ready_push(c, f);
    }
}

static void vt_out(void *ref, void *src, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur)
{
    (void)src; (void)fl; (void)dur;
    codec *c = ref;
    if (st != noErr || !img) { c->failed++; if (c->trace || c->failed < 4) tl_log_line("media: frame not decoded (%d)", (int)st); return; }
    frame *f = calloc(1, sizeof(*f));
    f->pb = CVPixelBufferRetain(img);
    f->pts = CMTIME_IS_VALID(pts) ? CMTimeConvertScale(pts, 1000000, kCMTimeRoundingMethod_Default).value : 0;
    pthread_mutex_lock(&c->lock);
    frame **p = &c->sorted;
    while (*p && (*p)->pts <= f->pts) p = &(*p)->next;
    f->next = *p; *p = f; c->nsorted++;
    release_sorted(c, REORDER);
    c->decoded++;
    /* Decode metering, one line per 300 decoded frames (~10 s at 30 fps): submit time is the
       queue-thread cost of handing an access unit to VideoToolbox (decode itself is async),
       plus the counters that say whether frames are being lost or the session rebuilt. */
    if (c->decoded - c->last_report >= 300) {
        c->last_report = c->decoded;
        tl_log_line("media: %s metering: %ld decoded, %ld failed, %ld dropped, queue %d, submit avg %lld us max %lld us, flushes %ld, session reused %ld rebuilt %ld",
                    c->kind == K_AVC ? "H.264" : "HEVC", c->decoded, c->failed, c->dropped, c->nready + c->nsorted,
                    c->submits ? (long long)(c->submit_ns / c->submits / 1000) : 0,
                    (long long)(c->submit_max_ns / 1000), c->flushes, c->session_reuses, c->session_rebuilds);
    }
    pthread_mutex_unlock(&c->lock);
}

static void session_drop(codec *c)
{
    if (c->vt) { VTDecompressionSessionWaitForAsynchronousFrames(c->vt); VTDecompressionSessionInvalidate(c->vt); CFRelease(c->vt); c->vt = NULL; }
}

/* Build a format description from the current parameter sets and point the decoder at it,
   reusing the VTDecompressionSession whenever it can accept the new description (seek/flush
   never reach here at all; an episode switch or a parameter-set change with the same profile
   and dimensions reuses, only a genuinely incompatible change rebuilds). The old description
   and session stay untouched until the new description exists, so a refused parameter set
   cannot strand the codec with a live session and no format to submit under. */
static bool session_make(codec *c)
{
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st;
    if (c->kind == K_AVC) {
        if (!c->sps.n || !c->pps.n) return false;
        const uint8_t *ps[2] = { c->sps.d, c->pps.d }; size_t sz[2] = { c->sps.n, c->pps.n };
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, ps, sz, 4, &fmt);
    } else {
        if (!c->vps.n || !c->sps.n || !c->pps.n) return false;
        const uint8_t *ps[3] = { c->vps.d, c->sps.d, c->pps.d }; size_t sz[3] = { c->vps.n, c->sps.n, c->pps.n };
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, ps, sz, 4, NULL, &fmt);
    }
    if (st != noErr || !fmt) { tl_log_line("media: the stream's parameter sets were refused (%d), keeping previous session", (int)st); return false; }
    CGSize dims = CMVideoFormatDescriptionGetPresentationDimensions(fmt, true, false);
    c->width = (int)dims.width; c->height = (int)dims.height;
    if (c->vt && VTDecompressionSessionCanAcceptFormatDescription(c->vt, fmt)) {
        if (c->fmt) CFRelease(c->fmt);
        c->fmt = fmt;
        c->session_reuses++;
        tl_log_line("media: %s decoder session reused for %dx%d (reuse %ld)", c->kind == K_AVC ? "H.264" : "HEVC",
                    c->width, c->height, c->session_reuses);
        return true;
    }
    if (c->fmt) CFRelease(c->fmt);
    c->fmt = fmt;
    session_drop(c);
    int pixfmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;  /* 420v: 1.5 B/px vs BGRA 4, VT native output */
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &pixfmt);
    const void *k[] = { kCVPixelBufferPixelFormatTypeKey }, *v[] = { n };
    CFDictionaryRef dest = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    VTDecompressionOutputCallbackRecord cb = { vt_out, c };
    st = VTDecompressionSessionCreate(NULL, c->fmt, NULL, dest, &cb, &c->vt);
    CFRelease(dest); CFRelease(n);
    if (st != noErr) { tl_log_line("media: no decoder session (%d)", (int)st); c->vt = NULL; return false; }
    c->session_rebuilds++;
    tl_log_line("media: %s decoder for %dx%d (session build %ld)", c->kind == K_AVC ? "H.264" : "HEVC",
                c->width, c->height, c->session_rebuilds);
    return true;
}

static int nal_type(const codec *c, const uint8_t *n) { return c->kind == K_AVC ? (n[0] & 0x1f) : ((n[0] >> 1) & 0x3f); }

/* Annex-B (start codes) or already length-prefixed units: each NAL unit to fn */
static void each_nal(const uint8_t *d, size_t n, void (*fn)(void *, const uint8_t *, size_t), void *arg)
{
    bool annexb = n >= 3 && d[0] == 0 && d[1] == 0 && (d[2] == 1 || (n >= 4 && d[2] == 0 && d[3] == 1));
    if (!annexb) {
        size_t i = 0;
        while (i + 4 <= n) {
            uint32_t len = (uint32_t)d[i] << 24 | (uint32_t)d[i + 1] << 16 | (uint32_t)d[i + 2] << 8 | d[i + 3];
            i += 4;
            if (len == 0 || len > n - i) break;
            fn(arg, d + i, len); i += len;
        }
        return;
    }
    size_t i = 0, start = (size_t)-1;
    while (i + 3 <= n) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start != (size_t)-1) {
                size_t end = i; while (end > start && d[end - 1] == 0) end--;     /* the zero before a 4-byte start code */
                if (end > start) fn(arg, d + start, end - start);
            }
            i += 3; start = i;
        } else i++;
    }
    if (start != (size_t)-1 && start < n) fn(arg, d + start, n - start);
}

typedef struct { codec *c; uint8_t *out; size_t len, cap; } nal_walk;
static void take_nal(void *arg, const uint8_t *nal, size_t n)
{
    nal_walk *w = arg; codec *c = w->c;
    if (n == 0) return;
    int t = nal_type(c, nal);
    if (c->kind == K_AVC) {
        if (t == 7) { blob_set(&c->sps, nal, n, &c->params_changed); return; }
        if (t == 8) { blob_set(&c->pps, nal, n, &c->params_changed); return; }
        if (t == 9) return;                                         /* access unit delimiter */
    } else {
        if (t == 32) { blob_set(&c->vps, nal, n, &c->params_changed); return; }
        if (t == 33) { blob_set(&c->sps, nal, n, &c->params_changed); return; }
        if (t == 34) { blob_set(&c->pps, nal, n, &c->params_changed); return; }
        if (t == 35) return;
    }
    if (w->len + n + 4 > w->cap) { w->cap = (w->len + n + 4) * 2; w->out = realloc(w->out, w->cap); }
    w->out[w->len++] = (uint8_t)(n >> 24); w->out[w->len++] = (uint8_t)(n >> 16); w->out[w->len++] = (uint8_t)(n >> 8); w->out[w->len++] = (uint8_t)n;
    memcpy(w->out + w->len, nal, n); w->len += n;
}

static void video_drain(codec *c)
{
    if (c->vt) { VTDecompressionSessionFinishDelayedFrames(c->vt); VTDecompressionSessionWaitForAsynchronousFrames(c->vt); }
    pthread_mutex_lock(&c->lock); release_sorted(c, 0); pthread_mutex_unlock(&c->lock);
}

static OSStatus submit_au(codec *c, const uint8_t *out, size_t len, int64_t pts)
{
    CMBlockBufferRef bb = NULL; CMSampleBufferRef sb = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, len, NULL, NULL, 0, len, kCMBlockBufferAssureMemoryNowFlag, &bb);
    if (st == noErr) st = CMBlockBufferReplaceDataBytes(out, bb, 0, len);
    CMSampleTimingInfo tm = { kCMTimeInvalid, CMTimeMake(pts, 1000000), kCMTimeInvalid };
    size_t ss = len;
    if (st == noErr) st = CMSampleBufferCreateReady(NULL, bb, c->fmt, 1, 1, &tm, 1, &ss, &sb);
    if (st == noErr) {
        VTDecodeInfoFlags info = 0;
        st = VTDecompressionSessionDecodeFrame(c->vt, sb, 0, NULL, &info);
    }
    if (sb) CFRelease(sb);
    if (bb) CFRelease(bb);
    return st;
}

static void video_decode(codec *c, const uint8_t *d, size_t n, int64_t pts, int flags)
{
    nal_walk w = { c, NULL, 0, 0 };
    each_nal(d, n, take_nal, &w);
    if (c->params_changed) {
        c->params_changed = false;
        /* Drain before a possible rebuild so no frame decoded under the old parameter sets is
           delivered after frames from the new ones; session_make then reuses the session if it
           can accept the new description. Identical repeated parameter sets never set
           params_changed (blob_set compares bytes), so steady playback pays nothing here. */
        if (c->vt) video_drain(c);
        session_make(c);
    }
    if (w.len && c->vt && c->fmt) {
        int64_t t0 = mono_ns();
        OSStatus st = submit_au(c, w.out, w.len, pts);
        if (st == kVTInvalidSessionErr) {
            /* The session died under us (e.g. media services reset): rebuild once and resubmit
               this access unit instead of silently losing it -- a lost reference frame corrupts
               every following frame until the next keyframe. */
            tl_log_line("media: decoder session invalidated, rebuilding and resubmitting frame");
            session_drop(c);
            if (session_make(c) && c->vt) st = submit_au(c, w.out, w.len, pts);
        }
        int64_t dt = mono_ns() - t0;
        pthread_mutex_lock(&c->lock);
        c->submits++; c->submit_ns += dt; if (dt > c->submit_max_ns) c->submit_max_ns = dt;
        pthread_mutex_unlock(&c->lock);
        if (st != noErr) { c->failed++; if (c->failed < 4 || c->trace) tl_log_line("media: decode refused (%d)", (int)st); }
    }
    free(w.out);
    if (flags & FLAG_EOS) video_drain(c);
}

/* ---- audio ---- */

/* AudioToolbox wants AAC's AudioSpecificConfig inside an ES descriptor (the 'esds' magic cookie) */
static size_t esds_from_asc(const uint8_t *asc, size_t n, uint8_t *out)
{
    size_t i = 0;
    out[i++] = 0x03; out[i++] = (uint8_t)(23 + n); out[i++] = 0; out[i++] = 0; out[i++] = 0;     /* ES_Descriptor, ES_ID, flags */
    out[i++] = 0x04; out[i++] = (uint8_t)(15 + n); out[i++] = 0x40; out[i++] = 0x15;             /* DecoderConfigDescriptor: AAC, audio stream */
    out[i++] = 0; out[i++] = 0; out[i++] = 0;                                                     /* buffer size */
    for (int k = 0; k < 8; k++) out[i++] = 0;                                                     /* max and average bitrate */
    out[i++] = 0x05; out[i++] = (uint8_t)n; memcpy(out + i, asc, n); i += n;                      /* DecoderSpecificInfo */
    out[i++] = 0x06; out[i++] = 1; out[i++] = 2;                                                  /* SLConfigDescriptor */
    return i;
}

static bool audio_open(codec *c, const uint8_t *asc, size_t asc_n, int rate, int channels)
{
    memset(&c->in, 0, sizeof(c->in));
    uint8_t esds[128]; size_t esds_n = 0;
    if (c->kind == K_AAC) {
        if (asc && asc_n && asc_n < 64) {
            esds_n = esds_from_asc(asc, asc_n, esds);
            UInt32 sz = sizeof(c->in);
            if (AudioFormatGetProperty(kAudioFormatProperty_ASBDFromESDS, (UInt32)esds_n, esds, &sz, &c->in) != noErr) memset(&c->in, 0, sizeof(c->in));
        }
        if (!c->in.mFormatID) {
            c->in.mFormatID = kAudioFormatMPEG4AAC; c->in.mSampleRate = rate > 0 ? rate : 44100;
            c->in.mChannelsPerFrame = channels > 0 ? (UInt32)channels : 2; c->in.mFramesPerPacket = 1024;
        }
    } else {
        c->in.mFormatID = kAudioFormatMPEGLayer3; c->in.mSampleRate = rate > 0 ? rate : 44100;
        c->in.mChannelsPerFrame = channels > 0 ? (UInt32)channels : 2; c->in.mFramesPerPacket = 1152;
    }
    c->rate = (int)c->in.mSampleRate; c->channels = (int)c->in.mChannelsPerFrame;
    c->out = (AudioStreamBasicDescription){ .mSampleRate = c->in.mSampleRate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked, .mBytesPerPacket = 2 * c->in.mChannelsPerFrame,
        .mFramesPerPacket = 1, .mBytesPerFrame = 2 * c->in.mChannelsPerFrame, .mChannelsPerFrame = c->in.mChannelsPerFrame, .mBitsPerChannel = 16 };
    if (c->conv) { AudioConverterDispose(c->conv); c->conv = NULL; }
    OSStatus st = AudioConverterNew(&c->in, &c->out, &c->conv);
    if (st != noErr) { tl_log_line("media: no %s decoder (%d)", c->kind == K_AAC ? "AAC" : "MP3", (int)st); c->conv = NULL; return false; }
    if (esds_n) AudioConverterSetProperty(c->conv, kAudioConverterDecompressionMagicCookie, (UInt32)esds_n, esds);
    tl_log_line("media: %s decoder, %d Hz, %d channels", c->kind == K_AAC ? "AAC" : "MP3", c->rate, c->channels);
    return true;
}

static OSStatus audio_feed(AudioConverterRef conv, UInt32 *npk, AudioBufferList *bl, AudioStreamPacketDescription **desc, void *arg)
{
    (void)conv;
    codec *c = arg;
    if (!c->packet) { *npk = 0; return 1; }                         /* no more input for this call: AudioConverter returns what it has */
    bl->mNumberBuffers = 1;
    bl->mBuffers[0].mData = (void *)c->packet; bl->mBuffers[0].mDataByteSize = c->packet_len; bl->mBuffers[0].mNumberChannels = c->in.mChannelsPerFrame;
    c->desc = (AudioStreamPacketDescription){ 0, 0, c->packet_len };
    if (desc) *desc = &c->desc;
    *npk = 1; c->packet = NULL;
    return noErr;
}

static void audio_decode(codec *c, const uint8_t *d, size_t n, int64_t pts)
{
    if (!c->conv && !audio_open(c, NULL, 0, 0, 0)) return;
    if (!n) return;
    c->packet = d; c->packet_len = (UInt32)n;
    UInt32 frames = 4096, bytes = frames * c->out.mBytesPerFrame;
    uint8_t *buf = malloc(bytes);
    AudioBufferList bl = { 1, { { c->out.mChannelsPerFrame, bytes, buf } } };
    OSStatus st = AudioConverterFillComplexBuffer(c->conv, audio_feed, c, &frames, &bl, NULL);
    c->packet = NULL;
    if ((st != noErr && st != 1) || frames == 0) { free(buf); if (st != noErr && st != 1) { c->failed++; if (c->failed < 4) tl_log_line("media: audio packet not decoded (%d)", (int)st); } return; }
    pcm *p = calloc(1, sizeof(*p));
    p->data = buf; p->len = (int)(frames * c->out.mBytesPerFrame); p->pts = pts;
    pthread_mutex_lock(&c->lock); *c->pcm_tail = p; c->pcm_tail = &p->next; c->decoded++; pthread_mutex_unlock(&c->lock);
}

/* ---- natives ---- */

static int kind_of(const char *mime)
{
    if (!mime) return 0;
    if (!strcasecmp(mime, "video/avc")) return K_AVC;
    if (!strcasecmp(mime, "video/hevc")) return K_HEVC;
    if (!strcasecmp(mime, "audio/mp4a-latm")) return K_AAC;
    if (!strcasecmp(mime, "audio/mpeg")) return K_MP3;
    return 0;
}
#define C ((codec *)(uintptr_t)a[0].j)

NAT(M_supported)
{
    (void)self;
    const char *mime = tl_jni_string(a[0].l);
    int k = kind_of(mime);
    bool ok = k == K_AVC || k == K_AAC || k == K_MP3;
    if (k == K_HEVC) {
        if (__builtin_available(macOS 10.13, iOS 11.0, *)) ok = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC);
    }
    if (mime && !strcasecmp(mime, "video/av01")) {
        /* AV1 chip gate, probed for the log only: A17 Pro+ silicon reports AV1 hardware decode
           here, older chips do not -- but there is no AV1 decode path in this file yet (no OBU
           parsing, no AV1 format description), so AV1 is not advertised on any chip. Advertising
           it before the path exists would strand apps on a decoder that cannot decode; refusing
           makes them pick the HEVC/AVC gear. When the path lands, gate the advertisement on
           exactly this query. */
        static bool logged;
        if (!logged) {
            logged = true;
            bool hw = false;
            if (__builtin_available(macOS 10.13, iOS 11.0, *)) hw = VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1);
            tl_log_line("media: AV1 hardware decode on this chip: %s; AV1 not advertised (no AV1 decode path yet)",
                        hw ? "yes" : "no");
        }
        ok = false;
    }
    *ret = Z(ok);
    return true;
}
NAT(M_create)
{
    (void)self;
    int k = kind_of(tl_jni_string(a[0].l));
    if (!k) { *ret = J(0); return true; }
    codec *c = calloc(1, sizeof(*c));
    c->kind = k; c->trace = trace_on();
    pthread_mutex_init(&c->lock, NULL);
    c->ready_tail = &c->ready; c->pcm_tail = &c->pcms;
    *ret = J((int64_t)(uintptr_t)c);
    return true;
}
/* configure(h, width, height, rate, channels, csd0, csd1, csd2): codec-specific data as the format carries it */
NAT(M_configure)
{
    (void)self;
    codec *c = C;
    jobj *csd[3] = { a[5].l, a[6].l, a[7].l };
    if (c->kind == K_AVC || c->kind == K_HEVC) {
        c->width = a[1].i; c->height = a[2].i;
        for (int i = 0; i < 3; i++) if (csd[i]) { nal_walk w = { c, NULL, 0, 0 }; each_nal(csd[i]->arr.data, csd[i]->arr.len, take_nal, &w); free(w.out); }
        if (c->params_changed) { c->params_changed = false; session_make(c); }
        *ret = Z(true);
    } else {
        *ret = Z(audio_open(c, csd[0] ? csd[0]->arr.data : NULL, csd[0] ? csd[0]->arr.len : 0, a[3].i, a[4].i));
    }
    return true;
}
/* decode(h, data, len, ptsUs, flags): one access unit or packet; csd (BUFFER_FLAG_CODEC_CONFIG) goes through here too */
NAT(M_decode)
{
    (void)self;
    codec *c = C;
    jobj *b = a[1].l;
    size_t n = b ? (size_t)a[2].i : 0;
    if (b && n > b->arr.len) n = b->arr.len;
    const uint8_t *d = b ? b->arr.data : NULL;
    if (c->kind == K_AVC || c->kind == K_HEVC) video_decode(c, d, n, a[3].j, a[4].i);
    else if (a[4].i & 2) audio_open(c, d, n, c->rate, c->channels);           /* codec config: an AudioSpecificConfig */
    else audio_decode(c, d, n, a[3].j);
    *ret = I(0);
    return true;
}
/* nextFrame(h, info) -> a frame handle (0: none yet); info = { ptsUs, width, height } */
NAT(M_nextFrame)
{
    (void)self;
    codec *c = C;
    pthread_mutex_lock(&c->lock);
    frame *f = c->ready;
    if (f) { c->ready = f->next; c->nready--; if (!c->ready) c->ready_tail = &c->ready; }
    pthread_mutex_unlock(&c->lock);
    if (!f) { *ret = J(0); return true; }
    int64_t *info = a[1].l ? (int64_t *)((jobj *)a[1].l)->arr.data : NULL;
    if (info) {
        CGRect r = CVImageBufferGetCleanRect(f->pb);
        int w = (int)r.size.width, h = (int)r.size.height;
        if (w <= 0 || h <= 0) { w = (int)CVPixelBufferGetWidth(f->pb); h = (int)CVPixelBufferGetHeight(f->pb); }
        info[0] = f->pts; info[1] = w; info[2] = h;
    }
    *ret = J((int64_t)(uintptr_t)f);
    return true;
}
/* nextPcm(h, info) -> 16-bit PCM bytes (null: none yet); info = { ptsUs, rate, channels } */
NAT(M_nextPcm)
{
    (void)self;
    codec *c = C;
    pthread_mutex_lock(&c->lock);
    pcm *p = c->pcms;
    if (p) { c->pcms = p->next; if (!c->pcms) c->pcm_tail = &c->pcms; }
    pthread_mutex_unlock(&c->lock);
    if (!p) { *ret = L(NULL); return true; }
    int64_t *info = a[1].l ? (int64_t *)((jobj *)a[1].l)->arr.data : NULL;
    if (info) { info[0] = p->pts; info[1] = c->rate; info[2] = c->channels; }
    jobj *arr = tl_jni_new_prim_array('B', (uint32_t)p->len);
    arr->refs = 1u << 30;
    memcpy(arr->arr.data, p->data, (size_t)p->len);
    free(p->data); free(p);
    *ret = L(arr);
    return true;
}
/* renderFrame(frame, bitmap): the frame's picture into a Bitmap of its size (RGBA) */
NAT(M_renderFrame)
{
    (void)self;
    frame *f = (frame *)(uintptr_t)a[0].j;
    tl_abitmap_info bi; void *px = NULL;
    if (!f || !a[1].l || tl_AndroidBitmap_getInfo(NULL, a[1].l, &bi) || tl_AndroidBitmap_lockPixels(NULL, a[1].l, &px) || !px) { *ret = Z(false); return true; }
    CVPixelBufferLockBaseAddress(f->pb, kCVPixelBufferLock_ReadOnly);
    CGRect r = CVImageBufferGetCleanRect(f->pb);
    size_t x0 = (size_t)r.origin.x, y0 = (size_t)r.origin.y;
    size_t w = bi.width, h = bi.height;
    if (w > CVPixelBufferGetWidth(f->pb) - x0) w = CVPixelBufferGetWidth(f->pb) - x0;
    if (h > CVPixelBufferGetHeight(f->pb) - y0) h = CVPixelBufferGetHeight(f->pb) - y0;
    bool ok = false;
    if (CVPixelBufferGetPixelFormatType(f->pb) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        && CVPixelBufferGetPlaneCount(f->pb) >= 2) {
        /* 420v -> RGBA with Accelerate (NEON): no BGRA full frame anywhere in the chain.
           Matrix from the buffer's attachments, BT.709 for HD as fallback. */
        CFStringRef mtx = CVBufferCopyAttachment(f->pb, kCVImageBufferYCbCrMatrixKey, NULL);
        bool bt709 = mtx ? CFEqual(mtx, kCVImageBufferYCbCrMatrix_ITU_R_709_2) : (w >= 1280 || h >= 720);
        if (mtx) CFRelease(mtx);
        vImage_YpCbCrToARGB info;
        const vImage_YpCbCrPixelRange range = { 16, 128, 235, 240, 255, 0, 255, 0 };
        if (vImageConvert_YpCbCrToARGB_GenerateConversion(bt709 ? kvImage_YpCbCrToARGBMatrix_ITU_R_709_2
                                                                : kvImage_YpCbCrToARGBMatrix_ITU_R_601_4,
                                                         &range, &info, kvImage420Yp8_CbCr8, kvImageARGB8888, kvImageNoFlags) == kvImageNoError) {
            uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(f->pb, 0);
            uint8_t *uvp = CVPixelBufferGetBaseAddressOfPlane(f->pb, 1);
            if (yp && uvp) {
                vImage_Buffer ys = { yp + y0 * CVPixelBufferGetBytesPerRowOfPlane(f->pb, 0) + x0, h, w,
                                     CVPixelBufferGetBytesPerRowOfPlane(f->pb, 0) };
                vImage_Buffer uvs = { uvp + (y0 / 2) * CVPixelBufferGetBytesPerRowOfPlane(f->pb, 1) + (x0 & ~1u), h / 2, w / 2,
                                      CVPixelBufferGetBytesPerRowOfPlane(f->pb, 1) };
                vImage_Buffer d = { px, h, w, bi.stride };
                const uint8_t map[4] = { 1, 2, 3, 0 };             /* ARGB -> RGBA byte order */
                ok = vImageConvert_420Yp8_CbCr8ToARGB8888(&ys, &uvs, &d, &info, map, 255, kvImageNoFlags) == kvImageNoError;
            }
        }
    } else {
        uint8_t *base = CVPixelBufferGetBaseAddress(f->pb);
        size_t stride = CVPixelBufferGetBytesPerRow(f->pb);
        if (base) {
            vImage_Buffer s2 = { base + y0 * stride + x0 * 4, h, w, stride }, d = { px, h, w, bi.stride };
            const uint8_t map[4] = { 2, 1, 0, 3 };
            ok = vImagePermuteChannels_ARGB8888(&s2, &d, map, kvImageNoFlags) == kvImageNoError;
        }
    }
    CVPixelBufferUnlockBaseAddress(f->pb, kCVPixelBufferLock_ReadOnly);
    *ret = Z(ok);
    return true;
}
bool tl_video_present(void *pb, int x, int y, int w, int h);
void tl_video_hide(void);
/* presentFrame(frame, x, y, w, h): hand the 420v frame to the GPU compositor (Y/UV textures +
 * shader) at the SurfaceView's rect. On success the compositor owns the frame; Java must not
 * freeFrame it. False: not 420v, use renderFrame. */
NAT(M_presentFrame)
{
    (void)self;
    frame *f = (frame *)(uintptr_t)a[0].j;
    if (!f) { *ret = Z(false); return true; }
    if (!tl_video_present(f->pb, a[1].i, a[2].i, a[3].i, a[4].i)) {
        /* Frame stays Java-owned on failure (it falls back to renderFrame and frees it); log
           once so a silent permanent fallback to the Bitmap path is visible. */
        static bool logged;
        if (!logged) { logged = true; tl_log_line("media: presentFrame refused (not 420v or bad rect), falling back to Bitmap path"); }
        *ret = Z(false); return true;
    }
    free(f);            /* pixel buffer ownership moved to the compositor */
    *ret = Z(true);
    return true;
}
NAT(M_hideVideo) { (void)self; (void)a; (void)ret; tl_video_hide(); return true; }
NAT(M_freeFrame) { (void)self; (void)ret; frame *f = (frame *)(uintptr_t)a[0].j; if (f) { CVPixelBufferRelease(f->pb); free(f); } return true; }
static void drop_outputs(codec *c)
{
    pthread_mutex_lock(&c->lock);
    for (frame *f = c->sorted, *n; f; f = n) { n = f->next; CVPixelBufferRelease(f->pb); free(f); }
    for (frame *f = c->ready, *n; f; f = n) { n = f->next; CVPixelBufferRelease(f->pb); free(f); }
    c->sorted = NULL; c->nsorted = 0; c->ready = NULL; c->nready = 0; c->ready_tail = &c->ready;
    for (pcm *p = c->pcms, *n; p; p = n) { n = p->next; free(p->data); free(p); }
    c->pcms = NULL; c->pcm_tail = &c->pcms;
    pthread_mutex_unlock(&c->lock);
}
NAT(M_flush)
{
    (void)self; (void)ret;
    codec *c = C;
    c->flushes++;
    /* Seek/flush reuses the session: it is never dropped here. Delayed frames are forced out
       and waited for, then discarded by drop_outputs, so no pre-seek frame can surface after
       the seek point; the next access unit (a keyframe, as players seek to sync samples)
       resets the reference pictures inside the same session. */
    if (c->vt) { VTDecompressionSessionFinishDelayedFrames(c->vt); VTDecompressionSessionWaitForAsynchronousFrames(c->vt); }
    if (c->conv) AudioConverterReset(c->conv);
    drop_outputs(c);
    return true;
}
NAT(M_destroy)
{
    (void)self; (void)ret;
    codec *c = C;
    if (!c) return true;
    session_drop(c);
    tl_video_hide();
    drop_outputs(c);
    if (c->fmt) CFRelease(c->fmt);
    if (c->conv) AudioConverterDispose(c->conv);
    free(c->vps.d); free(c->sps.d); free(c->pps.d);
    tl_log_line("media: codec closed: %ld outputs, %ld failures, %ld dropped, %ld flushes, session reused %ld rebuilt %ld, submit avg %lld us",
                c->decoded, c->failed, c->dropped, c->flushes, c->session_reuses, c->session_rebuilds,
                c->submits ? (long long)(c->submit_ns / c->submits / 1000) : 0);
    pthread_mutex_destroy(&c->lock);
    free(c);
    return true;
}
NAT(M_addressMode) { (void)self; bool tl_mm_address_space_short(void); *ret = I(tl_mm_address_space_short() ? 1 : 0); return true; }
NAT(M_size) { (void)self; codec *c = C; *ret = I(c->width << 16 | (c->height & 0xffff)); return true; }

static const struct { const char *name, *sig; dvm_native_fn fn; } k_media[] = {
    { "supported", "(Ljava/lang/String;)Z", M_supported },
    { "create", "(Ljava/lang/String;)J", M_create },
    { "configure", "(JIIII[B[B[B)Z", M_configure },
    { "decode", "(J[BIJI)I", M_decode },
    { "nextFrame", "(J[J)J", M_nextFrame },
    { "nextPcm", "(J[J)[B", M_nextPcm },
    { "renderFrame", "(JLandroid/graphics/Bitmap;)Z", M_renderFrame },
    { "freeFrame", "(J)V", M_freeFrame },
    { "presentFrame", "(JIIII)Z", M_presentFrame },
    { "hideVideo", "()V", M_hideVideo },
    { "flush", "(J)V", M_flush },
    { "destroy", "(J)V", M_destroy },
    { "size", "(J)I", M_size },
    { "addressMode", "()I", M_addressMode },
    { NULL, NULL, NULL },
};
dvm_native_fn tl_media_native(const char *name, const char *sig);
dvm_native_fn tl_media_native(const char *name, const char *sig)
{
    for (int i = 0; k_media[i].name; i++) if (!strcmp(k_media[i].name, name) && !strcmp(k_media[i].sig, sig)) return k_media[i].fn;
    return NULL;
}
