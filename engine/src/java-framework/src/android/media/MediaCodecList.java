package android.media;

import android.util.Log;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Locale;

/** The decoders Husk has (see MediaCodecInfo): H.264 and HEVC video, AAC and MP3 audio. No encoders.
 *
 * Encoding-gear interception (learned from ALink, reimplemented here): private/software gears are
 * never advertised, so an app picking a rendition from this list lands on a VideoToolbox hardware
 * decoder instead of its own bundled software decoder (ByteVC2 and friends burn multiples of the
 * power). The advertised table below is the whole truth -- it contains no ByteVC2, no software
 * codec and no AV1 entry to strip -- so the interception lives at every entry an app could use to
 * bypass the list (findDecoderForFormat, getInfoFor, and in MediaCodec: createByCodecName,
 * createDecoderByType, configure; in MediaCodecInfo: isFormatSupported). A blocked request is
 * refused and logged once per distinct name/mime, so the app re-gears to AVC/HEVC and we can see
 * in the log which private gear it wanted.
 *
 * AV1: not advertised on any chip yet. There is no AV1 decode path in husk-tl-dvm-media.c (no
 * OBU handling, no AV1 format description), so advertising it -- even on A17 Pro+ silicon whose
 * VideoToolbox reports AV1 hardware decode -- would hand apps a decoder that cannot decode.
 * infos() probes the native gate once so the log records whether this chip could do AV1 hardware
 * decode when the path is built; until then AV1 requests are refused like other blocked gears. */
public final class MediaCodecList {
    public static final int REGULAR_CODECS = 0, ALL_CODECS = 1;
    private static MediaCodecInfo[] sInfos;
    private static final HashSet<String> sLoggedBlocked = new HashSet<>();

    /** Why a codec name or mime must not be handed out, or null if it is not blocked. Matching is
     * on the request string only; it does not imply such a codec was ever in the advertised list. */
    static String blockedReason(String nameOrMime) {
        if (nameOrMime == null) return null;
        String s = nameOrMime.toLowerCase(Locale.ROOT);
        if (s.contains("bytevc")) return "private ByteVC software gear";
        if (s.contains("h266") || s.contains("vvc") || hasToken(s, "266")) return "VVC/H.266 gear with no hardware path";
        if (s.equals(MediaFormat.MIMETYPE_VIDEO_AV1) || s.contains("av01") || hasToken(s, "av1"))
            return "AV1 not advertised (no AV1 decode path yet; hardware gate is chip-dependent)";
        if (s.startsWith("c2.android.") || s.startsWith("omx.google.") || s.contains(".sw.") || s.contains("software")
                || s.contains("ffmpeg") || s.contains("dav1d") || s.contains("gav1") || s.contains("libvpx")
                || s.contains("openh264"))
            return "software decoder (hardware AVC/HEVC/AAC/MP3 only)";
        return null;
    }
    private static boolean hasToken(String s, String token) {
        int i = s.indexOf(token);
        while (i >= 0) {
            boolean leftOk = i == 0 || !Character.isLetterOrDigit(s.charAt(i - 1));
            int j = i + token.length();
            boolean rightOk = j == s.length() || !Character.isLetterOrDigit(s.charAt(j));
            if (leftOk && rightOk) return true;
            i = s.indexOf(token, i + 1);
        }
        return false;
    }
    /** Log a refused gear once per distinct entry+request, so a player retrying in a loop cannot flood the log. */
    static void logBlocked(String entry, String what, String reason) {
        synchronized (sLoggedBlocked) {
            if (sLoggedBlocked.size() >= 64 || !sLoggedBlocked.add(entry + " " + what)) return;
        }
        Log.i("MediaCodec", "blocked " + what + " via " + entry + ": " + reason
                + " -- not advertised, app should pick a hardware gear (AVC/HEVC/AAC/MP3)");
    }
    /** True (and logged) if this name/mime is a blocked gear; every creation/lookup entry checks this. */
    static boolean isBlocked(String entry, String what) {
        String reason = blockedReason(what);
        if (reason == null) return false;
        logBlocked(entry, what, reason);
        return true;
    }

    static synchronized MediaCodecInfo[] infos() {
        if (sInfos == null) {
            int[][] avc = {
                { MediaCodecInfo.CodecProfileLevel.AVCProfileConstrainedBaseline, MediaCodecInfo.CodecProfileLevel.AVCLevel52 },
                { MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline, MediaCodecInfo.CodecProfileLevel.AVCLevel52 },
                { MediaCodecInfo.CodecProfileLevel.AVCProfileMain, MediaCodecInfo.CodecProfileLevel.AVCLevel52 },
                { MediaCodecInfo.CodecProfileLevel.AVCProfileConstrainedHigh, MediaCodecInfo.CodecProfileLevel.AVCLevel52 },
                { MediaCodecInfo.CodecProfileLevel.AVCProfileHigh, MediaCodecInfo.CodecProfileLevel.AVCLevel52 },
            };
            int[][] hevc = {
                { MediaCodecInfo.CodecProfileLevel.HEVCProfileMain, MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel51 },
                { MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10, MediaCodecInfo.CodecProfileLevel.HEVCMainTierLevel51 },
            };
            ArrayList<MediaCodecInfo> l = new ArrayList<>();
            l.add(new MediaCodecInfo("c2.husk.avc.decoder", false, MediaCodecInfo.CodecCapabilities.video(MediaFormat.MIMETYPE_VIDEO_AVC, avc)));
            if (husk.MediaCodecNative.supported(MediaFormat.MIMETYPE_VIDEO_HEVC))
                l.add(new MediaCodecInfo("c2.husk.hevc.decoder", false, MediaCodecInfo.CodecCapabilities.video(MediaFormat.MIMETYPE_VIDEO_HEVC, hevc)));
            /* AV1 gate probe: native logs whether this chip reports AV1 hardware decode; the answer
               is deliberately not used to advertise AV1 until a decode path exists (see class doc). */
            husk.MediaCodecNative.supported(MediaFormat.MIMETYPE_VIDEO_AV1);
            l.add(new MediaCodecInfo("c2.husk.aac.decoder", false, MediaCodecInfo.CodecCapabilities.audio(MediaFormat.MIMETYPE_AUDIO_AAC, 8,
                new int[] { MediaCodecInfo.CodecProfileLevel.AACObjectLC, MediaCodecInfo.CodecProfileLevel.AACObjectHE, MediaCodecInfo.CodecProfileLevel.AACObjectHE_PS })));
            l.add(new MediaCodecInfo("c2.husk.mp3.decoder", false, MediaCodecInfo.CodecCapabilities.audio(MediaFormat.MIMETYPE_AUDIO_MPEG, 2, new int[0])));
            sInfos = l.toArray(new MediaCodecInfo[0]);
            StringBuilder names = new StringBuilder();
            for (MediaCodecInfo i : sInfos) { if (names.length() > 0) names.append(' '); names.append(i.getName()); }
            Log.i("MediaCodec", "advertised decoders: " + names + " (no ByteVC/software/AV1 gear)");
        }
        return sInfos;
    }
    public MediaCodecList(int kind) {}
    public static int getCodecCount() { return infos().length; }
    public static MediaCodecInfo getCodecInfoAt(int i) { MediaCodecInfo[] a = infos(); if (i < 0 || i >= a.length) throw new IllegalArgumentException(); return a[i]; }
    public static MediaCodecInfo getInfoFor(String name) {
        if (isBlocked("getInfoFor", name)) return null;
        for (MediaCodecInfo i : infos()) if (i.getName().equals(name)) return i;
        return null;
    }
    public MediaCodecInfo[] getCodecInfos() { return infos().clone(); }
    public String findDecoderForFormat(MediaFormat f) {
        String mime = f.getString(MediaFormat.KEY_MIME);
        if (mime == null) return null;
        if (isBlocked("findDecoderForFormat", mime)) return null;
        for (MediaCodecInfo i : infos()) {
            for (String t : i.getSupportedTypes()) if (t.equalsIgnoreCase(mime) && i.getCapabilitiesForType(t).isFormatSupported(f)) return i.getName();
        }
        return null;
    }
    public String findEncoderForFormat(MediaFormat f) {
        if (f != null) isBlocked("findEncoderForFormat", f.getString(MediaFormat.KEY_MIME));
        return null;
    }
}
