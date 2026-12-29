package husk;

/** android.graphics' natives: CoreGraphics and CoreText on the Husk side (husk-tl-dvm-graphics.c). Handles are native pointers. */
public final class Gfx {
    private Gfx() {}
    public static native long bmNew(int w, int h);
    public static native void bmFree(long bm);
    public static native void bmErase(long bm, int argb);
    public static native int bmGetPixel(long bm, int x, int y);
    public static native void bmSetPixel(long bm, int x, int y, int argb);
    public static native void bmPixels(long bm, int[] px, int offset, int stride, int x, int y, int w, int h, boolean set);
    public static native void bmRaw(long bm, long address, boolean set);
    public static native long bmAddress(long bm);
    public static native long bmDecode(byte[] data, int offset, int length, int sample, int[] outWH, boolean boundsOnly);
    public static native byte[] bmCompress(long bm, int format, int quality);
    public static native long bmCopy(long bm, int x, int y, int w, int h, float[] matrix, boolean filter);

    public static native long cvNew(long bm);
    public static native void cvFree(long cv);
    public static native int cvSave(long cv);
    public static native int cvSaveLayer(long cv, float l, float t, float r, float b, int alpha);
    public static native int cvSaveLayerMode(long cv, float l, float t, float r, float b, int alpha, int mode);
    public static native void cvRestore(long cv);
    public static native void cvRestoreTo(long cv, int count);
    public static native int cvSaveCount(long cv);
    public static native void cvMatrix(long cv, float[] affine, boolean set);
    public static native void cvGetMatrix(long cv, float[] affine);
    public static native boolean cvClipRect(long cv, float l, float t, float r, float b, int op);
    public static native boolean cvClipPath(long cv, float[] path, int n, int fill, int op);
    public static native boolean cvClipBounds(long cv, int[] out);
    public static native void cvDrawColor(long cv, int color, int mode);
    public static native void cvDrawRect(long cv, float l, float t, float r, float b, int[] paint, long shader);
    public static native void cvDrawRRect(long cv, float l, float t, float r, float b, float rx, float ry, int[] paint, long shader);
    public static native void cvDrawOval(long cv, float l, float t, float r, float b, int[] paint, long shader);
    public static native void cvDrawArc(long cv, float l, float t, float r, float b, float start, float sweep, boolean center, int[] paint, long shader);
    public static native void cvDrawPath(long cv, float[] path, int n, int fill, int[] paint, long shader);
    public static native void cvDrawLines(long cv, float[] pts, int offset, int count, int[] paint, long shader, boolean points);
    public static native void cvDrawBitmap(long cv, long bm, float sl, float st, float sr, float sb, float dl, float dt, float dr, float db, int[] paint);
    public static native void cvDrawBitmapM(long cv, long bm, float[] affine, int[] paint);
    public static native void cvDrawText(long cv, String s, int start, int end, float x, float y, int[] paint, long typeface, long shader);

    public static native float txMeasure(String s, int start, int end, int[] paint, long typeface);
    public static native float txMetrics(int[] paint, long typeface, float[] out);
    public static native void txBounds(String s, int start, int end, int[] paint, long typeface, int[] out);
    public static native int txBreak(String s, int start, int end, float maxWidth, int[] paint, long typeface, boolean words);
    public static native void txWidths(String s, int start, int end, int[] paint, long typeface, float[] out);

    public static native long tfCreate(String family, int style);
    public static native long tfDefault();
    public static native long tfDerive(long tf, int style, int weight);
    public static native long tfFromData(byte[] data);
    public static native int tfWeight(long tf);

    public static native long shLinear(float x0, float y0, float x1, float y1, int[] colors, float[] pos, int tile);
    public static native long shRadial(float cx, float cy, float r, int[] colors, float[] pos, int tile);
    public static native long shSweep(float cx, float cy, int[] colors, float[] pos);
    public static native long shBitmap(long bm, int tile);
    public static native void shMatrix(long sh, float[] affine);
    public static native void shFree(long sh);

    public static native void pathBounds(float[] path, int n, float[] out);
    public static native boolean pathContains(float[] path, int n, int fill, float x, float y);
    public static native float pathLength(float[] path, int n, float[] out);

    /** The window's views, drawn: Husk's render thread puts them on screen over the app's GL. 0: nothing to show.
     *  The pixels are borrowed, not copied: do not redraw into bm until awaitReusable(bm) returns. */
    public static native void present(long bm);
    /** Wait until a previously presented bitmap is no longer being uploaded by the render thread. */
    public static native void awaitReusable(long bm);
    /** GPU compositor layers (RenderNode): begin a frame's layer list, queue layers, commit. */
    public static native void layerBegin();
    public static native void layerQueue(long id, long bm, int generation, int x, int y, int dw, int dh, int alpha);
    public static native void layerCommit();

    /* ---- optional compositor extensions (native side may not have them yet) ----
     * Every entry point below is reached only through its Java wrapper, which catches
     * UnsatisfiedLinkError once, remembers, and reports "not available" so the caller can
     * fall back to the plain path above. That keeps this file safe to merge before, or
     * independently of, the native implementation.
     *
     * layerQueueEx: like layerQueue, plus
     *   clipL/T/R/B  scissor rectangle in screen pixels (the layer quad is clipped to it;
     *                an empty rectangle means "no scissor" only if clipR<=clipL is never
     *                passed that way by Java: Java always passes a real rectangle)
     *   radius       rounded-corner clip radius in screen pixels, 0 = square corners;
     *                the quad's corners outside the rounded rect are discarded (SDF)
     *   z            draw order: (windowIndex << 24) | sequenceInWindow, ascending.
     *                Native should draw layers in z order and, once it can split the UI
     *                bitmap per window, interleave window i's layers under window i+1's
     *                UI. Until then Java suppresses GPU layers that a higher window (or
     *                its dim) overlaps, so drawing all layers over the UI bitmap stays
     *                correct for the popups/dialogs case.
     *   dw/dh        may be negative: the destination is still (x, y, |dw|, |dh|) but the
     *                texture is mirrored on that axis (negative view scale).
     * presentDirty: present(), with the only rectangle of bm that changed since the frame
     *   before last-but-two was drawn into it (the triple-buffer union ViewRoot computed);
     *   native may upload just that band and skip its whole-frame memcmp. The rectangle is
     *   a superset of the change, never a subset.
     * videoHoleRect: the SurfaceView video hole for the UI frame about to be presented:
     *   screen rectangle + visible. Native must apply it atomically with that present()
     *   (same composite), i.e. latch it and swap it in together with the UI bitmap, so a
     *   frame never shows the hole without the video layer under it (or vice versa) and
     *   the video rectangle follows layout/scroll in the same frame as the hole moves.
     *   visible=false (w/h ignored) hides the video layer with that frame.
     */
    private static native void layerQueueEx(long id, long bm, int generation, int x, int y, int dw, int dh, int alpha,
                                            int clipL, int clipT, int clipR, int clipB, float radius, int z);
    private static native void presentDirty(long bm, int l, int t, int r, int b);
    private static native void videoHoleRect(int x, int y, int w, int h, boolean visible);

    private static boolean sNoLayerEx, sNoPresentDirty, sNoVideoHole;

    /** True when the layer was queued through the extended entry point. */
    public static boolean layerQueue2(long id, long bm, int generation, int x, int y, int dw, int dh, int alpha,
                                      int clipL, int clipT, int clipR, int clipB, float radius, int z) {
        if (sNoLayerEx) return false;
        try {
            layerQueueEx(id, bm, generation, x, y, dw, dh, alpha, clipL, clipT, clipR, clipB, radius, z);
            return true;
        } catch (UnsatisfiedLinkError e) { sNoLayerEx = true; return false; }
    }
    public static boolean layerExAvailable() { return !sNoLayerEx; }

    /** True when presentDirty took the frame; false means the caller must present() it. */
    public static boolean present2(long bm, int l, int t, int r, int b) {
        if (sNoPresentDirty) return false;
        try { presentDirty(bm, l, t, r, b); return true; }
        catch (UnsatisfiedLinkError e) { sNoPresentDirty = true; return false; }
    }

    /** Best effort: latch the video hole for the next present(). No-op without native support. */
    public static void videoHole(int x, int y, int w, int h, boolean visible) {
        if (sNoVideoHole) return;
        try { videoHoleRect(x, y, w, h, visible); }
        catch (UnsatisfiedLinkError e) { sNoVideoHole = true; }
    }

    /* ---- last committed frame's GPU layers, remembered on the Java side ----
     * A dirty-region frame still has to queue every GPU layer (the compositor's list is
     * per frame), including layers the dirty clip does not touch and whose parent clip
     * can therefore no longer be read back from the clipped canvas. For those, the
     * exact parameters of the last committed frame are replayed; RenderNode only does
     * that when the layer's rectangle and generation are unchanged, and aborts the
     * dirty frame to a full redraw otherwise. layerBegin() must reset the native list
     * (it is called again on abort), and the Java lists below mirror that.
     */
    public static final class Layer {
        public long id, bm;
        public int generation, x, y, dw, dh, alpha, clipL, clipT, clipR, clipB, z;
        public float radius;
        public boolean ex;
        /* clipL..clipB is the real parent clip (read in a full frame), not a dirty-cut
           approximation; only then may a later dirty frame reuse it as the scissor. */
        public boolean clipKnown;
    }
    private static final java.util.HashMap<Long, Layer> sLayerPrev = new java.util.HashMap<>();
    private static final java.util.HashMap<Long, Layer> sLayerCur = new java.util.HashMap<>();

    /** The layer as queued in the last committed frame, or null. */
    public static Layer layerPrevious(long id) { return sLayerPrev.get(id); }
    public static int layerPreviousCount() { return sLayerPrev.size(); }

    /** Record a layer queued this frame (called by RenderNode after a successful queue). */
    public static void layerRecord(Layer l) { sLayerCur.put(l.id, l); }

    /** Begin (or, on dirty-abort, restart) the Java mirror of the frame's layer list. */
    public static void layerFrameBegin() { sLayerCur.clear(); }
    /** The frame was committed: its layers become the replayable previous set. */
    public static void layerFrameCommit() {
        sLayerPrev.clear();
        sLayerPrev.putAll(sLayerCur);
        sLayerCur.clear();
    }
    /** Session end: no layer may be replayed into the next app. */
    public static void layerReset() { sLayerPrev.clear(); sLayerCur.clear(); }
}
