package android.graphics;

/**
 * A display list with its own position and transform, as Compose's graphics layers and View's hardware layers use it. Here a
 * node's content is drawn into a bitmap of its size when it is recorded, and Canvas.drawRenderNode draws that bitmap where the
 * node is, transformed (translation, scale, rotation about the pivot, the animation matrix) and with its alpha.
 */
public final class RenderNode {
    public static final int USAGE_BACKGROUND = 1;
    public static final int USAGE_UNKNOWN = 0;
    private static long sNextId = 1;
    private final String mName;
    private final long mId;
    private int mLeft, mTop, mRight, mBottom;
    private float mAlpha = 1f, mTx, mTy, mTz, mSx = 1f, mSy = 1f, mRx, mRy, mRz, mPx, mPy, mCamera = 8f, mElevation;
    private boolean mPivotSet, mClipToBounds = true, mClipToOutline, mOverlapping = true, mCompositing, mForceDark = true, mProjBackwards, mProjReceiver;
    private int mAmbient = 0xff000000, mSpot = 0xff000000, mUsage;
    private Matrix mAnimation, mStatic;
    private Rect mClipRect;
    private Outline mOutline;
    private Paint mLayerPaint;
    private RenderEffect mEffect;
    private Bitmap mBitmap;
    private RecordingCanvas mCanvas;
    private boolean mHasDisplayList;
    public long mNativeRenderNode;

    public RenderNode(String name) { mName = name; synchronized (RenderNode.class) { mId = sNextId++; } mNativeRenderNode = mId; }
    public static RenderNode create(String name, Object animationHost) { return new RenderNode(name); }
    public static RenderNode adopt(long nativePtr) { return new RenderNode("adopted"); }

    // ---- recording
    public RecordingCanvas beginRecording(int width, int height) {
        if (mCanvas != null) throw new IllegalStateException("Recording currently in progress - missing #endRecording() call?");
        int w = Math.max(1, width), h = Math.max(1, height);
        // The old picture's pixels go back now: nothing collects them later, and Compose resizes its layers on every frame of an animation
        if (mBitmap == null || mBitmap.getWidth() != w || mBitmap.getHeight() != h) { if (mBitmap != null) mBitmap.recycle(); mBitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888); }
        else mBitmap.eraseColor(0);
        mCanvas = new RecordingCanvas(this, mBitmap);
        return mCanvas;
    }
    public RecordingCanvas beginRecording() { return beginRecording(getWidth(), getHeight()); }
    public RecordingCanvas start(int width, int height) { return beginRecording(width, height); }
    public void endRecording() {
        if (mCanvas == null) throw new IllegalStateException("No recording in progress, forgot to call #beginRecording()?");
        mCanvas.huskRelease();
        mCanvas = null;
        mHasDisplayList = true;
    }
    public void end(RecordingCanvas canvas) { endRecording(); }
    public boolean hasDisplayList() { return mHasDisplayList; }
    public void discardDisplayList() { mHasDisplayList = false; if (mBitmap != null) mBitmap.recycle(); mBitmap = null; }
    public boolean isAttached() { return false; }
    public long getUniqueId() { return mId; }
    public long computeApproximateMemoryUsage() { return mBitmap == null ? 0 : (long) mBitmap.getByteCount(); }
    public long computeApproximateMemoryAllocated() { return computeApproximateMemoryUsage(); }
    public void output() {}
    public void endAllAnimators() {}
    public void forceEndAnimators() {}
    public void setUsageHint(int usage) { mUsage = usage; }
    public void setIsTextureView() {}
    public void registerVectorDrawableAnimator(android.view.NativeVectorDrawableAnimator a) {}

    private static final boolean GPU_LAYERS = System.getenv("TL_NO_GPU_LAYERS") == null;
    private static final boolean LAYER_STATS = System.getenv("TL_LAYER_STATS") != null;

    /* GPU-layer hit/miss accounting, for the frame meter: index 0 is hits, the rest are the
     * first reason a node stayed on the CPU path. Read with huskLayerStats(); logged every
     * 600 screen draws when TL_LAYER_STATS is set. */
    public static final int STAT_HIT = 0, STAT_OFFSCREEN = 1, STAT_EFFECT = 2, STAT_ROTATION = 3,
        STAT_MATRIX = 4, STAT_CANVAS_MATRIX = 5, STAT_CLIP = 6, STAT_OUTLINE = 7, STAT_PAINT = 8,
        STAT_ABOVE_WINDOW = 9, STAT_EMPTY = 10, STAT_REPLAY = 11, STAT_COUNT = 12;
    private static final long[] sStats = new long[STAT_COUNT];
    private static long sStatDraws;
    public static long[] huskLayerStats() { synchronized (sStats) { return sStats.clone(); } }
    private static void stat(int i) {
        synchronized (sStats) {
            sStats[i]++;
            if (LAYER_STATS && ++sStatDraws % 600 == 0)
                android.util.Log.d("LayerStats", "hit=" + sStats[STAT_HIT] + " replay=" + sStats[STAT_REPLAY]
                    + " offscreen=" + sStats[STAT_OFFSCREEN] + " effect=" + sStats[STAT_EFFECT]
                    + " rotation=" + sStats[STAT_ROTATION] + " matrix=" + sStats[STAT_MATRIX]
                    + " canvasMatrix=" + sStats[STAT_CANVAS_MATRIX] + " clip=" + sStats[STAT_CLIP]
                    + " outline=" + sStats[STAT_OUTLINE] + " paint=" + sStats[STAT_PAINT]
                    + " aboveWindow=" + sStats[STAT_ABOVE_WINDOW] + " empty=" + sStats[STAT_EMPTY]
                    + " layerEx=" + husk.Gfx.layerExAvailable());
        }
    }

    /** A pure-translation animation/static matrix folds into the layer rectangle; anything
     *  else (scale about an unknown pivot, rotation, skew) does not. Returns {tx, ty} or null. */
    private static float[] translationOf(Matrix m) {
        if (m == null || m.isIdentity()) return new float[] { 0, 0 };
        float[] v = new float[9];
        m.getValues(v);
        if (v[0] == 1 && v[4] == 1 && v[1] == 0 && v[3] == 0 && v[6] == 0 && v[7] == 0 && v[8] == 1)
            return new float[] { v[2], v[5] };
        return null;
    }

    /** Husk: the node drawn on a canvas, as drawRenderNode does it. On the screen canvas a
     *  translation/scale-only node goes to the GPU compositor as a cached texture (scrolling
     *  moves the quad; content re-uploads only when its generation changes). Partially
     *  clipped nodes (the edge items of a scrolling list), clipRect nodes and rounded-corner
     *  (clipToOutline) cards go too, through Gfx.layerQueue2's scissor/radius; without that
     *  native entry point they keep the CPU path, as do rotation, effects, a layer paint
     *  with more than alpha in it, and layers a higher window overlaps (the compositor
     *  draws layers over the whole UI bitmap, so those would paint over a popup/dialog).
     *  In a dirty-region frame a layer outside the dirty rectangle is replayed with last
     *  frame's exact parameters; one that cannot be reproduced sets huskDirtyAbort and
     *  ViewRoot redoes the frame in full before presenting. */
    void huskDraw(Canvas c) {
        if (!mHasDisplayList || mBitmap == null || mAlpha <= 0f) { if (c.huskScreen) stat(STAT_EMPTY); return; }
        if (GPU_LAYERS && c.huskScreen) {
            int miss = huskDrawGpu(c);
            if (miss < 0) return;
            stat(miss);
            /* A layer that was on the GPU last frame but cannot be queued now would vanish
               from a dirty frame (its pixels are not in the UI bitmap outside the dirty
               rectangle): abort to a full redraw, where the CPU path below paints it. */
            if (c.huskDirty != null && husk.Gfx.layerPrevious(mId) != null) c.huskDirtyAbort = true;
        }
        int save = c.save();
        c.translate(mLeft, mTop);
        if (!hasIdentityMatrix()) { Matrix m = new Matrix(); getMatrix(m); c.concat(m); }
        if (mClipRect != null) c.clipRect(mClipRect);
        if (mClipToOutline && mOutline != null) {
            Rect or = new Rect();
            if (mOutline.getRect(or)) {
                if (mOutline.getRadius() > 0) {
                    Path p = new Path();
                    p.addRoundRect(new RectF(or), mOutline.getRadius(), mOutline.getRadius(), Path.Direction.CW);
                    c.clipPath(p);
                } else c.clipRect(or);
            }
        }
        Paint p = null;
        if (mAlpha < 1f || mLayerPaint != null) {
            p = mLayerPaint != null ? new Paint(mLayerPaint) : new Paint();
            p.setAlpha(Math.round(mAlpha * (mLayerPaint != null ? mLayerPaint.getAlpha() : 255)));
        }
        c.drawBitmap(mBitmap, 0, 0, p);
        c.restoreToCount(save);
    }

    /** Queue this node as a GPU layer; -1 when queued, else the STAT_* miss reason. */
    private int huskDrawGpu(Canvas c) {
        if (mEffect != null) return STAT_EFFECT;
        if (mRx != 0 || mRy != 0 || mRz != 0) return STAT_ROTATION;
        if (mLayerPaint != null && (mLayerPaint.getColorFilter() != null || mLayerPaint.getXfermode() != null
                || mLayerPaint.getShader() != null)) return STAT_PAINT;
        float[] anim = translationOf(mAnimation), statik = translationOf(mStatic);
        if (anim == null || statik == null) return STAT_MATRIX;
        Matrix cm = c.getMatrix();
        float[] v = new float[9];
        cm.getValues(v);
        // canvas matrix must be translation + axis-aligned scale (no rotation/skew);
        // a negative scale is a mirror, which layerQueue2 expresses as a negative size
        if (v[1] != 0 || v[3] != 0 || v[0] == 0 || v[4] == 0) return STAT_CANVAS_MATRIX;
        float sx = v[0] * mSx, sy = v[4] * mSy;
        if (sx == 0 || sy == 0) return STAT_EMPTY;
        float px = mPivotSet ? mPx : mBitmap.getWidth() / 2f;
        float py = mPivotSet ? mPy : mBitmap.getHeight() / 2f;
        float ox = mLeft + mTx + anim[0] + statik[0] + px * (1 - mSx);
        float oy = mTop + mTy + anim[1] + statik[1] + py * (1 - mSy);
        int x = Math.round(v[2] + ox * v[0]), y = Math.round(v[5] + oy * v[4]);
        int dw = Math.round(mBitmap.getWidth() * sx), dh = Math.round(mBitmap.getHeight() * sy);
        if (dw == 0 || dh == 0) return STAT_EMPTY;
        int rx = Math.min(x, x + dw), ry = Math.min(y, y + dh);
        int rw = Math.abs(dw), rh = Math.abs(dh);
        int alpha = Math.round(mAlpha * (mLayerPaint != null ? mLayerPaint.getAlpha() : 255));
        int z = (c.huskWindowZ << 24) | (c.huskLayerSeq++ & 0xffffff);

        /* A higher window (popup, dialog, toast) or its dim is already composited into the
           UI bitmap above this layer's window; a GPU layer would be drawn over it. */
        if (c.huskDimAbove) return STAT_ABOVE_WINDOW;
        if (c.huskAbove != null) for (int i = 0; i + 3 < c.huskAbove.length; i += 4) {
            int al = c.huskAbove[i], at = c.huskAbove[i + 1], ar = c.huskAbove[i + 2], ab = c.huskAbove[i + 3];
            if (rx < ar && al < rx + rw && ry < ab && at < ry + rh) return STAT_ABOVE_WINDOW;
        }

        /* Dirty-region frame: the canvas clip is parent-clip ∩ dirty, so the parent clip
           cannot be read back for a layer reaching outside the dirty rectangle. Replay
           last frame's parameters when nothing about the layer changed; abort otherwise. */
        if (c.huskDirty != null && !Rect.intersects(rx, ry, rx + rw, ry + rh,
                c.huskDirty.left, c.huskDirty.top, c.huskDirty.right, c.huskDirty.bottom)) {
            husk.Gfx.Layer prev = husk.Gfx.layerPrevious(mId);
            if (prev != null && prev.x == x && prev.y == y && prev.dw == dw && prev.dh == dh
                    && prev.alpha == alpha && prev.generation == mBitmap.getGenerationId()) {
                if (prev.ex) {
                    if (!husk.Gfx.layerQueue2(prev.id, prev.bm, prev.generation, prev.x, prev.y, prev.dw, prev.dh,
                            prev.alpha, prev.clipL, prev.clipT, prev.clipR, prev.clipB, prev.radius, prev.z))
                        return STAT_CLIP;
                } else husk.Gfx.layerQueue(prev.id, prev.bm, prev.generation, prev.x, prev.y, prev.dw, prev.dh, prev.alpha);
                husk.Gfx.layerRecord(prev);
                stat(STAT_REPLAY);
                return -1;
            }
            /* Not replayable and not in the dirty area: its pixels are nowhere in this
               frame's bitmap. Abort; the full redraw queues or paints it properly. */
            c.huskDirtyAbort = true;
            return STAT_CLIP;
        }

        // parent clip (e.g. a scrolling viewport), in screen pixels; in a dirty frame it
        // is cut by the dirty rectangle, so it only counts as known when replaced below
        boolean clipKnown = c.huskDirty == null;
        Rect clip = new Rect();
        boolean clipped = c.getClipBounds(clip);
        int cl, ct, cr, cb;
        if (clipped) {
            cl = Math.round(v[2] + Math.min(clip.left, clip.right) * v[0]);
            cr = Math.round(v[2] + Math.max(clip.left, clip.right) * v[0]);
            ct = Math.round(v[5] + Math.min(clip.top, clip.bottom) * v[4]);
            cb = Math.round(v[5] + Math.max(clip.top, clip.bottom) * v[4]);
            if (cl > cr) { int t = cl; cl = cr; cr = t; }
            if (ct > cb) { int t = ct; ct = cb; cb = t; }
        } else { cl = rx; ct = ry; cr = rx + rw; cb = ry + rh; }
        /* In a dirty frame the clip above is also cut by the dirty rectangle. A layer that
           reaches outside it needs last frame's scissor, not this narrower one. */
        if (c.huskDirty != null && !(rx >= c.huskDirty.left && ry >= c.huskDirty.top
                && rx + rw <= c.huskDirty.right && ry + rh <= c.huskDirty.bottom)) {
            /* The parent clip itself (a viewport) does not move in a dirty frame -- layout
               and structural changes force a full one -- so last frame's scissor for this
               layer is still the parent clip, even when the layer scrolled within it. */
            husk.Gfx.Layer prev = husk.Gfx.layerPrevious(mId);
            if (prev != null && prev.clipKnown) {
                cl = prev.clipL; ct = prev.clipT; cr = prev.clipR; cb = prev.clipB;
                clipKnown = true;
            } else { c.huskDirtyAbort = true; return STAT_CLIP; }
        }
        // the node's own clipRect, in node coordinates, folded into the scissor
        if (mClipRect != null) {
            int nl = Math.round(v[2] + (ox + mClipRect.left * mSx) * v[0]);
            int nr = Math.round(v[2] + (ox + mClipRect.right * mSx) * v[0]);
            int nt = Math.round(v[5] + (oy + mClipRect.top * mSy) * v[4]);
            int nb = Math.round(v[5] + (oy + mClipRect.bottom * mSy) * v[4]);
            cl = Math.max(cl, Math.min(nl, nr)); cr = Math.min(cr, Math.max(nl, nr));
            ct = Math.max(ct, Math.min(nt, nb)); cb = Math.min(cb, Math.max(nt, nb));
        }
        // rounded-corner clip: only a round-rect outline over (about) the whole node
        float radius = 0;
        if (mClipToOutline) {
            Rect or = new Rect();
            if (mOutline == null || !mOutline.getRect(or)) return STAT_OUTLINE;
            if (or.left > 1 || or.top > 1 || or.right < mBitmap.getWidth() - 1 || or.bottom < mBitmap.getHeight() - 1)
                return STAT_OUTLINE;
            radius = mOutline.getRadius() * Math.min(Math.abs(sx), Math.abs(sy));
            /* the outline rectangle itself is also a clip when it is smaller than the node */
            int nl = Math.round(v[2] + (ox + or.left * mSx) * v[0]);
            int nr = Math.round(v[2] + (ox + or.right * mSx) * v[0]);
            int nt = Math.round(v[5] + (oy + or.top * mSy) * v[4]);
            int nb = Math.round(v[5] + (oy + or.bottom * mSy) * v[4]);
            cl = Math.max(cl, Math.min(nl, nr)); cr = Math.min(cr, Math.max(nl, nr));
            ct = Math.max(ct, Math.min(nt, nb)); cb = Math.min(cb, Math.max(nt, nb));
        }
        if (cr <= cl || cb <= ct) return STAT_EMPTY;
        boolean contained = rx >= cl && ry >= ct && rx + rw <= cr && ry + rh <= cb;
        husk.Gfx.Layer rec = new husk.Gfx.Layer();
        rec.id = mId; rec.bm = mBitmap.huskNative(); rec.generation = mBitmap.getGenerationId();
        rec.x = x; rec.y = y; rec.dw = dw; rec.dh = dh; rec.alpha = alpha;
        rec.clipL = cl; rec.clipT = ct; rec.clipR = cr; rec.clipB = cb; rec.radius = radius; rec.z = z;
        rec.clipKnown = clipKnown;
        if (contained && radius == 0 && dw > 0 && dh > 0) {
            /* the plain path native already has; still record clip/z for replay and stats */
            husk.Gfx.layerQueue(mId, rec.bm, rec.generation, x, y, dw, dh, alpha);
            rec.ex = false;
        } else if (husk.Gfx.layerQueue2(mId, rec.bm, rec.generation, x, y, dw, dh, alpha, cl, ct, cr, cb, radius, z)) {
            rec.ex = true;
        } else {
            return mClipToOutline ? STAT_OUTLINE : STAT_CLIP;
        }
        husk.Gfx.layerRecord(rec);
        stat(STAT_HIT);
        return -1;
    }

    // ---- position
    public boolean setPosition(int left, int top, int right, int bottom) {
        boolean changed = left != mLeft || top != mTop || right != mRight || bottom != mBottom;
        mLeft = left; mTop = top; mRight = right; mBottom = bottom;
        return changed;
    }
    public boolean setPosition(Rect r) { return setPosition(r.left, r.top, r.right, r.bottom); }
    public boolean setLeftTopRightBottom(int l, int t, int r, int b) { return setPosition(l, t, r, b); }
    public boolean setLeft(int v) { boolean c = v != mLeft; mLeft = v; return c; }
    public boolean setTop(int v) { boolean c = v != mTop; mTop = v; return c; }
    public boolean setRight(int v) { boolean c = v != mRight; mRight = v; return c; }
    public boolean setBottom(int v) { boolean c = v != mBottom; mBottom = v; return c; }
    public int getLeft() { return mLeft; }
    public int getTop() { return mTop; }
    public int getRight() { return mRight; }
    public int getBottom() { return mBottom; }
    public int getWidth() { return mRight - mLeft; }
    public int getHeight() { return mBottom - mTop; }
    public boolean offsetLeftAndRight(int d) { if (d == 0) return false; mLeft += d; mRight += d; return true; }
    public boolean offsetTopAndBottom(int d) { if (d == 0) return false; mTop += d; mBottom += d; return true; }

    // ---- transform
    public boolean hasIdentityMatrix() {
        return mTx == 0 && mTy == 0 && mSx == 1 && mSy == 1 && mRx == 0 && mRy == 0 && mRz == 0 && (mAnimation == null || mAnimation.isIdentity()) && (mStatic == null || mStatic.isIdentity());
    }
    public void getMatrix(Matrix out) {
        out.reset();
        float px = mPivotSet ? mPx : getWidth() / 2f, py = mPivotSet ? mPy : getHeight() / 2f;
        if (mStatic != null) out.set(mStatic);
        out.preTranslate(mTx, mTy);
        if (mRx != 0 || mRy != 0) {
            Camera cam = new Camera();
            cam.setLocation(0, 0, -Math.abs(mCamera) / 72f);
            cam.rotateX(mRx); cam.rotateY(mRy);
            Matrix m3 = new Matrix();
            cam.getMatrix(m3);
            m3.preTranslate(-px, -py); m3.postTranslate(px, py);
            out.preConcat(m3);
        }
        out.preRotate(mRz, px, py);
        out.preScale(mSx, mSy, px, py);
        if (mAnimation != null) out.postConcat(mAnimation);
    }
    public void getInverseMatrix(Matrix out) { getMatrix(out); out.invert(out); }
    public boolean setAnimationMatrix(Matrix m) { mAnimation = m == null ? null : new Matrix(m); return true; }
    public Matrix getAnimationMatrix() { return mAnimation; }
    public boolean setStaticMatrix(Matrix m) { mStatic = m == null ? null : new Matrix(m); return true; }
    public boolean setTranslationX(float v) { boolean c = v != mTx; mTx = v; return c; }
    public boolean setTranslationY(float v) { boolean c = v != mTy; mTy = v; return c; }
    public boolean setTranslationZ(float v) { boolean c = v != mTz; mTz = v; return c; }
    public float getTranslationX() { return mTx; }
    public float getTranslationY() { return mTy; }
    public float getTranslationZ() { return mTz; }
    public boolean setScaleX(float v) { boolean c = v != mSx; mSx = v; return c; }
    public boolean setScaleY(float v) { boolean c = v != mSy; mSy = v; return c; }
    public float getScaleX() { return mSx; }
    public float getScaleY() { return mSy; }
    public boolean setRotationX(float v) { boolean c = v != mRx; mRx = v; return c; }
    public boolean setRotationY(float v) { boolean c = v != mRy; mRy = v; return c; }
    public boolean setRotationZ(float v) { boolean c = v != mRz; mRz = v; return c; }
    public float getRotationX() { return mRx; }
    public float getRotationY() { return mRy; }
    public float getRotationZ() { return mRz; }
    public boolean setPivotX(float v) { mPx = v; mPivotSet = true; return true; }
    public boolean setPivotY(float v) { mPy = v; mPivotSet = true; return true; }
    public float getPivotX() { return mPivotSet ? mPx : getWidth() / 2f; }
    public float getPivotY() { return mPivotSet ? mPy : getHeight() / 2f; }
    public boolean isPivotExplicitlySet() { return mPivotSet; }
    public boolean resetPivot() { boolean c = mPivotSet; mPivotSet = false; return c; }
    public boolean setCameraDistance(float d) { mCamera = d; return true; }
    public float getCameraDistance() { return mCamera; }

    // ---- appearance
    public boolean setAlpha(float a) { boolean c = a != mAlpha; mAlpha = Math.max(0f, Math.min(1f, a)); return c; }
    public float getAlpha() { return mAlpha; }
    public boolean setHasOverlappingRendering(boolean b) { mOverlapping = b; return true; }
    public boolean hasOverlappingRendering() { return mOverlapping; }
    public boolean setElevation(float e) { mElevation = e; return true; }
    public float getElevation() { return mElevation; }
    public boolean setAmbientShadowColor(int c) { mAmbient = c; return true; }
    public int getAmbientShadowColor() { return mAmbient; }
    public boolean setSpotShadowColor(int c) { mSpot = c; return true; }
    public int getSpotShadowColor() { return mSpot; }
    public boolean hasShadow() { return false; }
    public boolean setClipToBounds(boolean b) { mClipToBounds = b; return true; }
    public boolean getClipToBounds() { return mClipToBounds; }
    public boolean setClipToOutline(boolean b) { mClipToOutline = b; return true; }
    public boolean getClipToOutline() { return mClipToOutline; }
    public boolean setOutline(Outline o) { mOutline = o; return true; }
    public boolean setClipRect(Rect r) { mClipRect = r == null ? null : new Rect(r); return true; }
    public boolean setRevealClip(boolean shouldClip, float x, float y, float radius) { return true; }
    public boolean setUseCompositingLayer(boolean forceToLayer, Paint paint) { mCompositing = forceToLayer; mLayerPaint = paint; return true; }
    public boolean getUseCompositingLayer() { return mCompositing; }
    public boolean setLayerType(int type) { return true; }
    public boolean setLayerPaint(Paint paint) { mLayerPaint = paint; return true; }
    public boolean setRenderEffect(RenderEffect e) { mEffect = e; return true; }
    public boolean setBackdropRenderEffect(RenderEffect e) { return true; }
    public boolean setForceDarkAllowed(boolean b) { mForceDark = b; return true; }
    public boolean isForceDarkAllowed() { return mForceDark; }
    public boolean setProjectBackwards(boolean b) { mProjBackwards = b; return true; }
    public boolean setProjectionReceiver(boolean b) { mProjReceiver = b; return true; }
    public boolean stretch(float vecX, float vecY, float maxStretchX, float maxStretchY) { return true; }
    public boolean clearStretch() { return true; }
    @Override public String toString() { return "RenderNode(" + mName + " " + mLeft + "," + mTop + " " + getWidth() + "x" + getHeight() + ")"; }
    // ---- generated by tools/compat/fillmembers.py: the platform's members this class does not write (signatures only)
    public static final int USAGE_NAVIGATION_BAR_BACKGROUND = 4;
    public static android.graphics.RenderNode create(java.lang.String p0, android.graphics.RenderNode.AnimationHost p1) { return null; }
    public void addPositionUpdateListener(android.graphics.RenderNode.PositionUpdateListener p0) {}
    public void removePositionUpdateListener(android.graphics.RenderNode.PositionUpdateListener p0) {}
    // ---- end of generated members
    // ---- generated by tools/compat/genstubs.py: the platform's nested classes this class does not write
    public interface AnimationHost {
        boolean isAttached();
        void registerAnimatingRenderNode(android.graphics.RenderNode p0, android.animation.Animator p1);
        void registerVectorDrawableAnimator(android.view.NativeVectorDrawableAnimator p0);
    }
    public interface PositionUpdateListener {
        static boolean callApplyStretch(java.lang.ref.WeakReference p0, long p1, float p2, float p3, float p4, float p5, float p6, float p7, float p8, float p9, float p10, float p11) { return false; }
        static boolean callPositionChanged(java.lang.ref.WeakReference p0, long p1, int p2, int p3, int p4, int p5) { return false; }
        static boolean callPositionChanged2(java.lang.ref.WeakReference p0, long p1, int p2, int p3, int p4, int p5, int p6, int p7, int p8, int p9, int p10, int p11) { return false; }
        static boolean callPositionLost(java.lang.ref.WeakReference p0, long p1) { return false; }
        default void applyStretch(long p0, float p1, float p2, float p3, float p4, float p5, float p6, float p7, float p8, float p9, float p10) {}
        void positionChanged(long p0, int p1, int p2, int p3, int p4);
        default void positionChanged(long p0, int p1, int p2, int p3, int p4, int p5, int p6, int p7, int p8, int p9, int p10) {}
        void positionLost(long p0);
    }
    // ---- end of generated nested classes
}
