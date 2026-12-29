package husk;

import android.graphics.*;
import android.os.Handler;
import android.os.Looper;
import android.view.*;
import java.util.ArrayList;

/**
 * A window's root, as ViewRootImpl: it lays out its view tree to the window's size, and with the other windows draws it into the
 * screen's one bitmap, which the render thread puts over the app's GL (husk.Gfx.present). Touches go to the topmost window that takes
 * them, keys to the topmost focusable one. Everything here runs on the main thread.
 */
public final class ViewRoot implements ViewParent {
    private static final ArrayList<ViewRoot> sRoots = new ArrayList<>();
    private static final Bitmap[] sScreens = new Bitmap[3];
    private static final Canvas[] sCanvases = new Canvas[3];
    private static int sScreenIndex;
    private static boolean sScheduled, sPresentedAny;
    private static Handler sMain;
    private static int sNextViewId = 0x00100000;
    private static int[] sInsets = { 0, 0, 0, 0 };     /* left, top, right, bottom: the notch / status bar and home indicator areas */
    private static int sImeBottom;
    private static ViewRoot sTouchTarget;

    /* ---- dirty-region redraw ----
     * invalidate rectangles arrive in screen pixels (View.invalidateHusk) and are merged
     * into sDirty. A frame is redrawn clipped to the dirty region only when everything
     * that could make the retained pixels wrong is known not to have happened; otherwise
     * it is a full redraw, exactly as before. Full when: a structural invalidation
     * (sDirtyFull: visibility/alpha/transform/position/animation, window add/remove,
     * layout, insets, hole change), an off-thread invalidation whose rectangle has not
     * arrived yet (sDirtyUnknown), the window stack's shape changed, a WebView is in the
     * tree, the screen bitmap is new/resized, the dirty union covers too much of the
     * screen to be worth clipping, or a GPU layer could not be reproduced in the dirty
     * frame (Canvas.huskDirtyAbort, decided before present, so the frame is redone full).
     * The three screen bitmaps rotate, so the bitmap being drawn into holds the frame
     * from three presents ago: the redraw region is the union of this frame's dirty
     * region and the previous two frames', which is exactly where the desired picture
     * can differ from the retained one. Outside it the retained pixels are already the
     * desired ones, GPU layers and the video hole included (both are re-queued /
     * re-latched every frame regardless). */
    private static final Rect sDirty = new Rect();
    private static boolean sDirtyFull = true;
    private static int sDirtyUnknown;
    private static final Rect sDirtyPrev1 = new Rect(), sDirtyPrev2 = new Rect();
    private static final boolean[] sBufferValid = new boolean[3];
    private static long sWindowSignature;
    private static boolean sHasWebView;
    private static String sHoleSignature = "";
    private static final boolean DIRTY_STATS = System.getenv("TL_DIRTY_STATS") != null;
    private static final boolean NO_DIRTY = System.getenv("TL_NO_DIRTY") != null;
    /* frame accounting for the meter: full, dirty, dirty-aborted-to-full, and why full */
    public static final int FSTAT_FULL = 0, FSTAT_DIRTY = 1, FSTAT_ABORT = 2, FSTAT_WHY_STRUCT = 3,
        FSTAT_WHY_COVER = 4, FSTAT_WHY_WINDOW = 5, FSTAT_WHY_HOLE = 6, FSTAT_WHY_WEB = 7, FSTAT_COUNT = 8;
    private static final long[] sFrameStats = new long[FSTAT_COUNT];
    public static long[] huskFrameStats() { return sFrameStats.clone(); }
    private static void markFull() { sDirtyFull = true; }

    final View mView;
    WindowManager.LayoutParams mLp;
    private int mX, mY, mW, mH;
    private boolean mDumpTimer;
    private boolean mLayoutRequested = true, mFirst = true, mRemoved, mHasFocus = true, mInLayout, mInsetsDirty = true;
    private View mFocused;
    private final ViewTreeObserver mObserver = new ViewTreeObserver();
    private final android.os.IBinder mToken = new android.os.Binder();
    private WindowInsets mWindowInsets;
    private int mSystemUi;
    private final KeyEvent.DispatcherState mKeyState = new KeyEvent.DispatcherState();
    private WindowInsetsController mInsetsController;

    private ViewRoot(View v, WindowManager.LayoutParams lp) { mView = v; mLp = new WindowManager.LayoutParams(); mLp.copyFrom(lp); }

    public static Handler mainHandler() { if (sMain == null) sMain = new Handler(Looper.getMainLooper()); return sMain; }
    public static synchronized int nextViewId() { return sNextViewId++; }
    public static ViewRoot of(View v) { for (ViewRoot r : sRoots) if (r.mView == v) return r; return null; }
    public static ArrayList<ViewRoot> roots() { return sRoots; }
    public View getView() { return mView; }

    /** A new window on top of the others. */
    public static ViewRoot add(View v, WindowManager.LayoutParams lp) {
        ViewRoot r = new ViewRoot(v, lp);
        // An activity's own window goes under the windows it already opened (a dialog shown from onCreate is added before the
        // activity's window, which comes after onResume): on Android a dialog stays above the activity it belongs to.
        int at = sRoots.size();
        android.app.Activity owner = lp != null && lp.type == WindowManager.LayoutParams.TYPE_BASE_APPLICATION ? activityOf(v.getContext()) : null;
        if (owner != null) for (int i = 0; i < sRoots.size(); i++) if (activityOf(sRoots.get(i).mView.getContext()) == owner) { at = i; break; }
        boolean under = at < sRoots.size();
        sRoots.add(at, r);
        if (under) for (int i = at + 1; i < sRoots.size(); i++) if (sRoots.get(i).focusable()) { r.mHasFocus = false; break; }
        if (v.getLayoutParams() == null) v.setLayoutParams(r.mLp);
        r.attach();
        android.webkit.WebView.huskWindowsChanged();
        if (r.mHasFocus) for (ViewRoot o : sRoots) if (o != r && o.mHasFocus && r.focusable()) { o.mHasFocus = false; o.mView.dispatchWindowFocusChanged(false); o.mObserver.huskWindowFocus(false); }
        markFull();
        scheduleFrame();
        return r;
    }
    /* the app draws with GL: Husk's EGL surface is the whole screen and the renderer's viewport starts at its corner, so the app's
       window has the whole screen too -- inset, its views (and touches) sat off the picture by the notch and the home indicator */
    private static boolean sGLScreen;
    public static void huskGLReset() { sGLScreen = false; }
    /** Session end: old windows, handler and frame flags must not leak into the next app. */
    public static void huskResetSession() {
        for (ViewRoot r : sRoots) r.mRemoved = true;
        sRoots.clear();
        sMain = null;
        sScheduled = false;
        sPresentedAny = false;
        sTouchTarget = null;
        sGLScreen = false;
        sImeBottom = 0;
        /* no retained pixels, layers or holes may leak into the next app */
        sDirty.setEmpty(); sDirtyPrev1.setEmpty(); sDirtyPrev2.setEmpty();
        sDirtyFull = true; sDirtyUnknown = 0;
        java.util.Arrays.fill(sBufferValid, false);
        sWindowSignature = 0; sHasWebView = false; sHoleSignature = "";
        Gfx.layerReset();
        for (android.view.SurfaceView sv : android.view.SurfaceView.huskHoleViews()) sv.huskConsumePendingHide();
    }
    public static void huskGLTakesScreen() {
        if (sGLScreen) return;
        sGLScreen = true;
        for (ViewRoot v : sRoots) v.requestApplyInsets();
    }
    private WindowInsets computeInsets() {
        boolean full = mLp.type == WindowManager.LayoutParams.TYPE_BASE_APPLICATION || mLp.type == WindowManager.LayoutParams.TYPE_APPLICATION;
        if (!full) return WindowInsets.huskOf(0, 0, 0, 0, Math.max(0, sImeBottom - (screenH() - mY - mH)), null);
        if (sGLScreen) return WindowInsets.huskOf(0, 0, 0, 0, sImeBottom, cutout());
        if (!barsHidden()) {
            // bars showing: the top is the status bar, the bottom the home indicator, the sides only the notch and the screen's
            // corners -- a cutout, which a window that lays out into it (short edges, always) covers. A fullscreen window (no status
            // bar) is a game's: on iOS it draws under the home indicator too, so it gets the whole screen from the first layout
            // (games that size themselves once, as PvZ does, otherwise keep the smaller size after hiding the bars)
            WindowManager.LayoutParams wa = windowAttrs();
            int mode = wa.layoutInDisplayCutoutMode;
            boolean into = mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES || mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            boolean fs = (wa.flags & WindowManager.LayoutParams.FLAG_FULLSCREEN) != 0;
            if (!into && !fs) return screenInsets();
            return WindowInsets.huskOf(into ? 0 : sInsets[0], sInsets[1], into ? 0 : sInsets[2], fs ? 0 : sInsets[3], sImeBottom, cutout());
        }
        // bars hidden (immersive): no bar insets; what is left is the cutout, unless the window lays out into it (short edges, always),
        // in which case the app gets the whole screen and keeps its UI clear of the notch itself (getDisplayCutout)
        DisplayCutout c = cutout();
        int mode = windowAttrs().layoutInDisplayCutoutMode;
        boolean into = mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES || mode == WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        if (into || c == null) return WindowInsets.huskOf(0, 0, 0, 0, sImeBottom, c);
        return WindowInsets.huskOf(c.getSafeInsetLeft(), c.getSafeInsetTop(), c.getSafeInsetRight(), 0, sImeBottom, c);
    }
    /** The window's attributes as the app last set them (an activity may change getWindow().getAttributes() in place). */
    private WindowManager.LayoutParams windowAttrs() {
        if (mView instanceof DecorView) return ((DecorView) mView).getWindowHusk().getAttributes();
        return mLp;
    }
    /** The app hid the status and navigation bars (WindowInsetsController.hide, or the old immersive flags). */
    private boolean barsHidden() {
        int ui = mSystemUi | mView.getSystemUiVisibility() | windowAttrs().systemUiVisibility;
        return mBarsHidden || (ui & (View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION)) == (View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION);
    }
    private boolean mBarsHidden;
    private int mSysUiTold = -1;
    /** As ViewRootImpl: the window's views hear the bars' visibility when it is first laid out and whenever it changes
     *  (OnSystemUiVisibilityChangeListener; games re-hide the bars from it). */
    private void tellSystemUi() {
        int v = barsHidden() ? View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION : 0;
        if (v == mSysUiTold || mRemoved) return;
        mSysUiTold = v;
        mainHandler().post(() -> { if (!mRemoved) mView.dispatchSystemUiVisibilityChanged(v); });
    }
    private void attach() {
        // as ViewRootImpl: the window's insets are known by the time its views hear they are attached (getRootWindowInsets)
        if (mWindowInsets == null) mWindowInsets = computeInsets();
        mView.huskAttach(this);
        mObserver.huskAttached(true);
    }
    public void remove() {
        if (mRemoved) return;
        mRemoved = true;
        boolean hadFocus = mHasFocus;
        sRoots.remove(this);
        if (sTouchTarget == this) sTouchTarget = null;
        mView.huskDetach();
        android.webkit.WebView.huskWindowsChanged();
        mObserver.huskAttached(false);
        if (hadFocus) {
            for (int i = sRoots.size() - 1; i >= 0; i--) {
                ViewRoot o = sRoots.get(i);
                if (o.focusable()) { if (!o.mHasFocus) { o.mHasFocus = true; o.mView.dispatchWindowFocusChanged(true); o.mObserver.huskWindowFocus(true); } break; }
            }
        }
        markFull();
        scheduleFrame();
    }
    public void setLayoutParams(WindowManager.LayoutParams lp) { mLp.copyFrom(lp); mView.setLayoutParams(mLp); mLayoutRequested = true; markFull(); scheduleFrame(); }
    public WindowManager.LayoutParams layoutParams() { return mLp; }
    private boolean focusable() { return (mLp.flags & WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE) == 0; }

    // ---- what views ask of their root
    public ViewTreeObserver observer() { return mObserver; }
    public Handler handler() { return mainHandler(); }
    public android.os.IBinder token() { return mToken; }
    public View focused() { return mFocused; }
    public void setFocused(View v) {
        View old = mFocused;
        mFocused = v;
        if (old != v) InputMethods.focusChanged(old, v);
    }
    public boolean hasWindowFocus() { return mHasFocus; }
    public boolean isInLayout() { return mInLayout; }
    public int width() { return mW; }
    public int height() { return mH; }
    public int windowX() { return mX; }
    public int windowY() { return mY; }
    public KeyEvent.DispatcherState keyDispatcherState() { return mKeyState; }
    public void keepScreenOn(boolean on) {}
    /** A structural change: the next frame is a full redraw. */
    public void invalidate() { markFull(); scheduleFrame(); }
    public void invalidateFromAnyThread() { invalidateFullFromAnyThread(); }
    public void invalidateFullFromAnyThread() {
        if (Looper.myLooper() == Looper.getMainLooper()) invalidate();
        else mainHandler().post(() -> invalidate());
    }
    /** A content change inside a screen rectangle: merge it into the dirty region. */
    public void invalidateRect(Rect screen) {
        if (screen == null || screen.isEmpty()) { invalidate(); return; }
        sDirty.union(screen);
        scheduleFrame();
    }
    public void invalidateRectFromAnyThread(Rect screen) {
        if (Looper.myLooper() == Looper.getMainLooper()) invalidateRect(screen);
        else { Rect copy = new Rect(screen); mainHandler().post(() -> invalidateRect(copy)); }
    }
    /** An off-thread invalidation whose rectangle is on its way (View.postInvalidate):
     *  frames drawn before it lands are full, never dirty-but-missing-this. */
    public void invalidateUnknown() {
        if (Looper.myLooper() == Looper.getMainLooper()) { sDirtyUnknown++; scheduleFrame(); }
        else mainHandler().post(() -> { sDirtyUnknown++; scheduleFrame(); });
    }
    public void invalidateUnknownDone() { if (sDirtyUnknown > 0) sDirtyUnknown--; }
    public void requestLayout() { mLayoutRequested = true; markFull(); scheduleFrame(); }
    public void requestApplyInsets() { mInsetsDirty = true; mLayoutRequested = true; markFull(); scheduleFrame(); }
    public WindowInsets insets() { return mWindowInsets; }
    public int systemUi() { return mSystemUi; }
    public void systemUiChanged(int v) { mSystemUi = v; requestApplyInsets(); if (mSysUiTold >= 0) tellSystemUi(); }
    public void visibleDisplayFrame(Rect r) { r.set(sInsets[0], sInsets[1], screenW() - sInsets[2], screenH() - Math.max(sInsets[3], sImeBottom)); }
    public WindowInsetsController insetsController() {
        if (mInsetsController == null) mInsetsController = new WindowInsetsController() {
            int appearance, behavior;
            public void show(int types) {
                if ((types & WindowInsets.Type.ime()) != 0 && mFocused != null) InputMethods.show(mFocused);
                if ((types & WindowInsets.Type.systemBars()) != 0 && mBarsHidden) { mBarsHidden = false; requestApplyInsets(); }
            }
            public void hide(int types) {
                if ((types & WindowInsets.Type.ime()) != 0) InputMethods.hide();
                if ((types & WindowInsets.Type.systemBars()) != 0 && !mBarsHidden) { mBarsHidden = true; requestApplyInsets(); }
            }
            public void setSystemBarsAppearance(int a, int mask) { appearance = (appearance & ~mask) | (a & mask); }
            public int getSystemBarsAppearance() { return appearance; }
            public void setSystemBarsBehavior(int b) { behavior = b; }
            public int getSystemBarsBehavior() { return behavior; }
        };
        return mInsetsController;
    }

    // ---- insets from the host
    /** The screen's insets in pixels (Husk's host tells them), and the keyboard's height. */
    public static void setInsets(int l, int t, int r, int b) { sInsets = new int[] { l, t, r, b }; for (ViewRoot v : sRoots) v.requestApplyInsets(); }
    public static void setImeHeight(int h) { if (h != sImeBottom) { sImeBottom = h; for (ViewRoot v : sRoots) v.requestApplyInsets(); } }
    public static int imeHeight() { return sImeBottom; }
    public static int[] screenInsetsHusk() { return sInsets; }
    public static WindowInsets screenInsets() { return WindowInsets.huskOf(sInsets[0], sInsets[1], sInsets[2], sInsets[3], sImeBottom, cutout()); }
    /** The notch and the screen's rounded corners: the host's safe area on the sides and top (the bottom is the home indicator, a bar). */
    public static DisplayCutout cutout() {
        return sInsets[0] > 0 || sInsets[1] > 0 || sInsets[2] > 0 ? new DisplayCutout(new Rect(sInsets[0], sInsets[1], sInsets[2], 0), null) : null;
    }
    static int screenW() { return Native.screenWidth(); }
    static int screenH() { return Native.screenHeight(); }

    // ---- the frame
    public static void scheduleFrame() {
        if (sScheduled) return;
        sScheduled = true;
        Choreographer.getMainThreadInstance().postCallback(Choreographer.CALLBACK_TRAVERSAL, ViewRoot::doFrame, null);
    }
    private static void doFrame() {
        sScheduled = false;
        ArrayList<ViewRoot> roots = new ArrayList<>(sRoots);
        for (ViewRoot r : roots) if (!r.mRemoved) try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) { r.performLayout(); }
        for (ViewRoot r : roots) if (!r.mRemoved) try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) { if (r.mObserver.dispatchOnPreDraw()) scheduleFrame(); }
        drawAll(roots);
        for (ViewRoot r : roots) if (!r.mRemoved) try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) { r.mObserver.dispatchOnDraw(); }
    }
    private static Boolean sDump;
    private long mLastDump;
    /** TL_VIEW_DUMP: the window's views, with their frames, to the log (every 3 s while it lays out). */
    private static void dump(View v, int depth) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < depth; i++) b.append("  ");
        b.append(v.getClass().getName()).append(' ').append(v.getLeft()).append(',').append(v.getTop()).append(' ').append(v.getWidth()).append('x').append(v.getHeight());
        if (v.getVisibility() != View.VISIBLE) b.append(v.getVisibility() == View.GONE ? " GONE" : " INVISIBLE");
        if (v.getAlpha() != 1f) b.append(" a=").append(v.getAlpha());
        if (v.getLayerType() != View.LAYER_TYPE_NONE) b.append(" layer=").append(v.getLayerType());
        if (v.getId() != View.NO_ID) b.append(" #").append(Integer.toHexString(v.getId()));
        if (v instanceof android.widget.TextView) {
            CharSequence tx = ((android.widget.TextView) v).getText();
            StringBuilder e = new StringBuilder();
            for (int i = 0; tx != null && i < tx.length(); i++) { char ch = tx.charAt(i); if (ch < 32 || ch > 126) e.append(String.format("\\u%04x", (int) ch)); else e.append(ch); }
            b.append(" \"").append(e).append('"');
            if (tx instanceof android.text.Spanned) for (Object sp : ((android.text.Spanned) tx).getSpans(0, tx.length(), Object.class)) {
                b.append(" span=").append(sp.getClass().getName());
                if (sp instanceof android.text.style.DynamicDrawableSpan) { android.graphics.drawable.Drawable dd = ((android.text.style.DynamicDrawableSpan) sp).getDrawable(); b.append('(').append(dd == null ? "null" : dd.getClass().getName() + " " + dd.getBounds() + " cf=" + dd.getColorFilter()).append(')'); }
            }
            android.text.TextPaint tp = ((android.widget.TextView) v).getPaint();
            b.append(" color=").append(Integer.toHexString(tp.getColor())).append(tp.getShader() != null ? " shader=" + tp.getShader().getClass().getSimpleName() : "")
             .append(tp.getXfermode() != null ? " xfer" : "").append(tp.getColorFilter() != null ? " cf" : "").append(tp.getMaskFilter() != null ? " mask" : "");
        }
        android.graphics.drawable.Drawable bg = v.getBackground();
        if (bg instanceof android.graphics.drawable.InsetDrawable && ((android.graphics.drawable.InsetDrawable) bg).getDrawable() != null) {
            b.append(" bg=Inset(");
            bg = ((android.graphics.drawable.InsetDrawable) bg).getDrawable();
        }
        if (bg != null) {
            b.append(" bg=").append(bg.getClass().getSimpleName());
            if (bg instanceof android.graphics.drawable.ColorDrawable) b.append('#').append(Integer.toHexString(((android.graphics.drawable.ColorDrawable) bg).getColor()));
            if (bg instanceof android.graphics.drawable.GradientDrawable && ((android.graphics.drawable.GradientDrawable) bg).getColor() != null) b.append(((android.graphics.drawable.GradientDrawable) bg).getColor());
            b.append(" alpha=").append(bg.getAlpha());
            if (v.getBackgroundTintList() != null) b.append(" tint=").append(v.getBackgroundTintList());
        }
        android.view.ViewGroup.LayoutParams lp = v.getLayoutParams();
        if (lp != null) {
            b.append(" lp=").append(lp.getClass().getSimpleName()).append('(').append(lp.width).append(',').append(lp.height).append(')');
            for (String f : new String[] { "topToTop", "topToBottom", "bottomToBottom", "leftToLeft", "startToStart", "endToEnd", "rightToRight", "horizontalBias", "dimensionRatio" }) {
                try { java.lang.reflect.Field fl = lp.getClass().getField(f); Object o = fl.get(lp); if (o != null && !"-1".equals(String.valueOf(o)) && !"0.5".equals(String.valueOf(o))) b.append(' ').append(f).append('=').append(o); } catch (Exception e) {}
            }
        }
        android.util.Log.d("ViewDump", b.toString());
        if (v instanceof android.view.ViewGroup) { android.view.ViewGroup g = (android.view.ViewGroup) v; for (int i = 0; i < g.getChildCount(); i++) dump(g.getChildAt(i), depth + 1); }
    }
    private void performLayout() {
        int sw = screenW(), sh = screenH();
        if (mInsetsDirty || mFirst) {
            mInsetsDirty = false;
            mWindowInsets = computeInsets();
            mView.dispatchApplyWindowInsets(mWindowInsets);
            mLayoutRequested = true;
            if (mSysUiTold >= 0) tellSystemUi();
        }
        if (!mLayoutRequested && !mView.isLayoutRequested()) return;
        mLayoutRequested = false;
        markFull(); /* anything may have moved */
        mInLayout = true;
        try {
            int ws, hs;
            int lw = mLp.width, lh = mLp.height;
            int maxW = sw, maxH = sh;
            if (lw == ViewGroup.LayoutParams.MATCH_PARENT) ws = View.MeasureSpec.makeMeasureSpec(maxW, View.MeasureSpec.EXACTLY);
            else if (lw == ViewGroup.LayoutParams.WRAP_CONTENT) ws = View.MeasureSpec.makeMeasureSpec(maxW, View.MeasureSpec.AT_MOST);
            else ws = View.MeasureSpec.makeMeasureSpec(lw, View.MeasureSpec.EXACTLY);
            if (lh == ViewGroup.LayoutParams.MATCH_PARENT) hs = View.MeasureSpec.makeMeasureSpec(maxH, View.MeasureSpec.EXACTLY);
            else if (lh == ViewGroup.LayoutParams.WRAP_CONTENT) hs = View.MeasureSpec.makeMeasureSpec(maxH, View.MeasureSpec.AT_MOST);
            else hs = View.MeasureSpec.makeMeasureSpec(lh, View.MeasureSpec.EXACTLY);
            mView.measure(ws, hs);
            int w = mView.getMeasuredWidth(), h = mView.getMeasuredHeight();
            // where the window goes: gravity and offsets for windows that do not fill the screen (dialogs, popups, toasts)
            int g = mLp.gravity;
            Rect out = new Rect();
            if (g == 0 && (lw != ViewGroup.LayoutParams.MATCH_PARENT || lh != ViewGroup.LayoutParams.MATCH_PARENT)) g = Gravity.TOP | Gravity.LEFT;
            if (g == 0) out.set(0, 0, w, h);
            else {
                Rect area = new Rect(0, 0, sw, sh);
                if (mLp.type >= 1000 || (mLp.flags & WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS) == 0 && mLp.type != WindowManager.LayoutParams.TYPE_BASE_APPLICATION)
                    area.set(sInsets[0], sInsets[1], sw - sInsets[2], sh - Math.max(sInsets[3], sImeBottom));
                Gravity.apply(g, w, h, area, mLp.x, mLp.y, out);
            }
            mX = out.left; mY = out.top; mW = w; mH = h;
            mView.layout(0, 0, w, h);
        } finally { mInLayout = false; }
        mObserver.dispatchOnGlobalLayout();
        if (sDump == null) sDump = System.getenv("TL_VIEW_DUMP") != null;
        if (sDump) {
            long now = android.os.SystemClock.uptimeMillis();
            if (now - mLastDump > 3000) { mLastDump = now; dump(mView, 0); }
            if (!mDumpTimer) {                  /* and again every 4 s, laid out again or not: a window that never relayouts shows why */
                mDumpTimer = true;
                final Runnable[] again = new Runnable[1];
                again[0] = () -> { if (mRemoved) return; android.util.Log.d("ViewDump", "---- " + mView.getClass().getName() + " (timer; layout requested " + mView.isLayoutRequested() + ")"); dump(mView, 0); mainHandler().postDelayed(again[0], 4000); };
                mainHandler().postDelayed(again[0], 4000);
            }
        }
        if (mFirst) {
            mFirst = false;
            tellSystemUi();
            if (mHasFocus) { mView.dispatchWindowFocusChanged(true); mObserver.huskWindowFocus(true); }
            if (mView.findFocus() == null && mView instanceof ViewGroup) { /* the first focusable view takes focus when it asks; nothing forced */ }
        }
    }
    private static long windowSignature(ArrayList<ViewRoot> roots) {
        long h = roots.size();
        for (ViewRoot r : roots) {
            h = h * 31 + r.mX; h = h * 31 + r.mY; h = h * 31 + r.mW; h = h * 31 + r.mH;
            h = h * 31 + r.mView.getVisibility(); h = h * 31 + r.mLp.type; h = h * 31 + r.mLp.flags;
            h = h * 31 + Float.floatToIntBits(r.mLp.alpha); h = h * 31 + Float.floatToIntBits(r.mLp.dimAmount);
            if (r.mRemoved) h = h * 31 + 1;
        }
        return h;
    }
    private static boolean treeHasWebView(View v) {
        if (v instanceof android.webkit.WebView) return true;
        if (v instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) v;
            for (int i = 0; i < g.getChildCount(); i++) if (treeHasWebView(g.getChildAt(i))) return true;
        }
        return false;
    }

    private static void drawAll(ArrayList<ViewRoot> roots) {
        int sw = screenW(), sh = screenH();
        // Triple-buffered: present() borrows the bitmap's pixels (no whole-frame copy), so rotate
        // three screen bitmaps and never redraw into the one the render thread may still be uploading.
        sScreenIndex = (sScreenIndex + 1) % sScreens.length;
        boolean freshBuffer = false;
        if (sScreens[sScreenIndex] == null || sScreens[sScreenIndex].getWidth() != sw || sScreens[sScreenIndex].getHeight() != sh) {
            if (sCanvases[sScreenIndex] != null) sCanvases[sScreenIndex].huskRelease();
            sScreens[sScreenIndex] = Bitmap.createBitmap(sw, sh, Bitmap.Config.ARGB_8888);
            sCanvases[sScreenIndex] = new Canvas(sScreens[sScreenIndex]);
            sBufferValid[sScreenIndex] = false;
            freshBuffer = true;
        }
        Bitmap sScreen = sScreens[sScreenIndex];
        Canvas sCanvas = sCanvases[sScreenIndex];
        sCanvas.huskScreen = true;
        /* Take this frame's dirty state now: invalidations raised while drawing (animations,
           Compose) belong to the next frame and must not be cleared with this one. */
        Rect frameDirty = new Rect(sDirty);
        boolean frameFull = sDirtyFull;
        sDirty.setEmpty();
        sDirtyFull = false;

        /* Snapshot the video/GL holes before anything draws: their state and rectangles are
           part of this frame, decided once, and latched to native with its present below. */
        ArrayList<android.view.SurfaceView> holes = android.view.SurfaceView.huskHoleViews();
        StringBuilder holeSig = new StringBuilder();
        Rect holeRect = new Rect();
        Rect videoHoleRect = null;
        for (android.view.SurfaceView sv : holes) {
            boolean hole = sv.huskBeginFrame();
            if (hole && sv.huskHoleRect(holeRect)) {
                if (sv.huskIsVideo() && videoHoleRect == null) videoHoleRect = new Rect(holeRect);
                holeSig.append(System.identityHashCode(sv)).append(sv.huskIsVideo() ? 'v' : 'g').append(':')
                    .append(holeRect.left).append(',').append(holeRect.top).append(',')
                    .append(holeRect.right).append(',').append(holeRect.bottom).append(';');
            } else if (hole) holeSig.append(System.identityHashCode(sv)).append(":nosize;");
        }
        boolean holeChanged = !holeSig.toString().equals(sHoleSignature);
        long winSig = windowSignature(roots);
        boolean windowChanged = winSig != sWindowSignature;
        if (frameFull || windowChanged || freshBuffer) {
            sHasWebView = false;
            for (ViewRoot r : roots) if (!r.mRemoved && treeHasWebView(r.mView)) { sHasWebView = true; break; }
        }

        Rect redraw = new Rect(frameDirty);
        redraw.union(sDirtyPrev1);
        redraw.union(sDirtyPrev2);
        if (!redraw.intersect(0, 0, sw, sh)) redraw.setEmpty();
        long cover = (long) redraw.width() * redraw.height();
        int why = 0;
        if (NO_DIRTY || frameFull || sDirtyUnknown > 0 || freshBuffer || !sBufferValid[sScreenIndex] || frameDirty.isEmpty())
            why = FSTAT_WHY_STRUCT;
        else if (windowChanged) why = FSTAT_WHY_WINDOW;
        else if (holeChanged) why = FSTAT_WHY_HOLE;
        else if (sHasWebView) why = FSTAT_WHY_WEB;
        else if (cover * 20 > (long) sw * sh * 9) why = FSTAT_WHY_COVER; /* over 45% of the screen */
        boolean full = why != 0;
        if (full) redraw.set(0, 0, sw, sh);

        boolean drew = drawWindows(roots, sScreen, sCanvas, sw, sh, full ? null : redraw);
        if (!full && sCanvas.huskDirtyAbort) {
            /* A GPU layer could not be reproduced exactly in the dirty frame. Nothing has
               been presented yet, so redo the whole frame; the retained pixels outside the
               dirty region are simply overwritten with the same picture. */
            sFrameStats[FSTAT_ABORT]++;
            full = true;
            redraw.set(0, 0, sw, sh);
            drew = drawWindows(roots, sScreen, sCanvas, sw, sh, null);
        }
        sFrameStats[full ? FSTAT_FULL : FSTAT_DIRTY]++;
        if (why != 0) sFrameStats[why]++;
        if (DIRTY_STATS && (sFrameStats[FSTAT_FULL] + sFrameStats[FSTAT_DIRTY]) % 300 == 0)
            android.util.Log.d("DirtyStats", "full=" + sFrameStats[FSTAT_FULL] + " dirty=" + sFrameStats[FSTAT_DIRTY]
                + " abort=" + sFrameStats[FSTAT_ABORT] + " struct=" + sFrameStats[FSTAT_WHY_STRUCT]
                + " cover=" + sFrameStats[FSTAT_WHY_COVER] + " window=" + sFrameStats[FSTAT_WHY_WINDOW]
                + " hole=" + sFrameStats[FSTAT_WHY_HOLE] + " web=" + sFrameStats[FSTAT_WHY_WEB]);

        /* The hole rectangle goes to native with this frame, before the present it belongs
           to, so the compositor can swap hole and UI bitmap in the same composite. With no
           hole, say so: a stale native video layer must not outlive its covering frame. */
        /* native has one video layer today, so the first video hole is latched; GL holes
           are not video and must not be latched as one */
        if (videoHoleRect != null)
            Gfx.videoHole(videoHoleRect.left, videoHoleRect.top, videoHoleRect.width(), videoHoleRect.height(), true);
        else if (holeChanged || !sHoleSignature.isEmpty()) Gfx.videoHole(0, 0, 0, 0, false);

        Gfx.layerCommit();
        Gfx.layerFrameCommit();
        boolean any = drew;
        if (any || sPresentedAny) {
            if (!(any && !full && Gfx.present2(sScreen.huskNative(), redraw.left, redraw.top, redraw.right, redraw.bottom)))
                Gfx.present(any ? sScreen.huskNative() : 0);
        }
        sPresentedAny = any;
        /* Only now may a hidden video/GL layer actually go away: the frame covering its
           hole has been presented. */
        for (android.view.SurfaceView sv : holes) { sv.huskEndFrame(); if (sv.huskPendingHide()) sv.huskConsumePendingHide(); }

        sBufferValid[sScreenIndex] = any;
        sWindowSignature = winSig;
        sHoleSignature = holeSig.toString();
        sDirtyPrev2.set(sDirtyPrev1);
        if (full || !any) sDirtyPrev1.set(0, 0, sw, sh); else sDirtyPrev1.set(frameDirty);
        if (!any) sDirtyFull = true;
    }

    /** Draw every window into the screen bitmap, full (dirty == null) or clipped to the
     *  dirty rectangle with only that region erased first. Returns whether any window drew. */
    private static boolean drawWindows(ArrayList<ViewRoot> roots, Bitmap sScreen, Canvas sCanvas, int sw, int sh, Rect dirty) {
        Gfx.layerBegin();
        Gfx.layerFrameBegin();
        Gfx.awaitReusable(sScreen.huskNative());
        sCanvas.huskDirty = dirty;
        sCanvas.huskDirtyAbort = false;
        if (dirty == null) sScreen.eraseColor(0);
        else {
            int save = sCanvas.save();
            sCanvas.clipRect(dirty);
            sCanvas.drawColor(0, PorterDuff.Mode.CLEAR);
            sCanvas.restoreToCount(save);
        }
        Paint dim = null;
        boolean drew = false;
        for (int i = 0; i < roots.size(); i++) {
            ViewRoot r = roots.get(i);
            if (r.mRemoved || r.mView.getVisibility() != View.VISIBLE) continue;
            /* What is above this window, for RenderNode's layer suppression: the visible
               windows over it and whether one of them dims everything behind it. */
            int aboveCount = 0;
            boolean dimAbove = false;
            for (int j = i + 1; j < roots.size(); j++) {
                ViewRoot a = roots.get(j);
                if (a.mRemoved || a.mView.getVisibility() != View.VISIBLE) continue;
                aboveCount++;
                if ((a.mLp.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0 && a.mLp.dimAmount > 0) dimAbove = true;
            }
            int[] above = aboveCount == 0 ? null : new int[aboveCount * 4];
            int k = 0;
            for (int j = i + 1; j < roots.size(); j++) {
                ViewRoot a = roots.get(j);
                if (a.mRemoved || a.mView.getVisibility() != View.VISIBLE) continue;
                above[k++] = a.mX; above[k++] = a.mY; above[k++] = a.mX + a.mW; above[k++] = a.mY + a.mH;
            }
            sCanvas.huskWindowZ = i;
            sCanvas.huskAbove = above;
            sCanvas.huskDimAbove = dimAbove;
            sCanvas.huskLayerSeq = 0;
            if ((r.mLp.flags & WindowManager.LayoutParams.FLAG_DIM_BEHIND) != 0 && r.mLp.dimAmount > 0) {
                if (dim == null) dim = new Paint();
                dim.setColor(Color.argb(Math.round(Math.min(1, r.mLp.dimAmount) * 0.6f * 255), 0, 0, 0));
                int save = sCanvas.save();
                if (dirty != null) sCanvas.clipRect(dirty);
                sCanvas.drawRect(0, 0, sw, sh, dim);
                sCanvas.restoreToCount(save);
            }
            int save = sCanvas.save();
            sCanvas.translate(r.mX, r.mY);
            sCanvas.clipRect(0, 0, r.mW, r.mH);
            if (dirty != null) sCanvas.clipRect(dirty.left - r.mX, dirty.top - r.mY, dirty.right - r.mX, dirty.bottom - r.mY);
            if (r.mLp.alpha < 1f) sCanvas.saveLayerAlpha(0, 0, r.mW, r.mH, Math.round(r.mLp.alpha * 255));
            drew = true;
            try (Processes.Scope ignored = Processes.enter(Processes.owner(r.mView.getContext()))) {
                r.mView.draw(sCanvas);
            } catch (RuntimeException e) {
                android.util.Log.e("ViewRoot", "drawing the window threw", e);
                sCanvas.huskDirtyAbort = true; /* a half-drawn dirty frame is never presented */
            }
            sCanvas.restoreToCount(save);
        }
        sCanvas.huskAbove = null;
        sCanvas.huskDimAbove = false;
        return drew;
    }

    // ---- input
    /** A touch in screen coordinates, to the window it is for. */
    public static boolean dispatchTouch(MotionEvent e) {
        int am = e.getActionMasked();
        if (am == MotionEvent.ACTION_DOWN || sTouchTarget == null || sTouchTarget.mRemoved) {
            sTouchTarget = null;
            float x = e.getRawX(), y = e.getRawY();
            for (int i = sRoots.size() - 1; i >= 0; i--) {
                ViewRoot r = sRoots.get(i);
                if (r.mView.getVisibility() != View.VISIBLE || (r.mLp.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) != 0) continue;
                boolean inside = x >= r.mX && y >= r.mY && x < r.mX + r.mW && y < r.mY + r.mH;
                boolean modal = (r.mLp.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL) == 0;
                if (inside || modal) {
                    if (!inside && (r.mLp.flags & WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH) != 0) {
                        MotionEvent o = MotionEvent.obtain(e); o.setAction(MotionEvent.ACTION_OUTSIDE); o.offsetLocation(-r.mX, -r.mY);
                        r.mView.dispatchTouchEvent(o);
                    }
                    sTouchTarget = r;
                    break;
                }
                if ((r.mLp.flags & WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH) != 0 && am == MotionEvent.ACTION_DOWN) {
                    MotionEvent o = MotionEvent.obtain(e); o.setAction(MotionEvent.ACTION_OUTSIDE); o.offsetLocation(-r.mX, -r.mY);
                    r.mView.dispatchTouchEvent(o);
                }
            }
            if (am != MotionEvent.ACTION_DOWN && sTouchTarget == null) return false;
        }
        ViewRoot r = sTouchTarget;
        if (r == null) return false;
        MotionEvent l = MotionEvent.obtain(e);
        l.offsetLocation(-r.mX, -r.mY);
        boolean h = r.mView.dispatchTouchEvent(l);
        if (TOUCH_LOG && am != MotionEvent.ACTION_MOVE)
            android.util.Log.d("Touch", MotionEvent.actionToString(am) + " " + l.getX() + "," + l.getY() + " -> window " + r.mView.getClass().getName() + " at " + r.mX + "," + r.mY + " " + r.mW + "x" + r.mH + ": " + (h ? "handled" : "not handled") + ", under it " + deepest(r.mView, l.getX(), l.getY()));
        if (am == MotionEvent.ACTION_UP || am == MotionEvent.ACTION_CANCEL) sTouchTarget = null;
        return h;
    }
    public static boolean dispatchKey(KeyEvent e) {
        ViewRoot r = keyTarget();
        if (r == null) return false;
        if (r.mView.dispatchKeyEventPreIme(e)) return true;
        return r.mView.dispatchKeyEvent(e);
    }
    /** The window keys go to: the top focusable, visible one (its decor hands them to its activity or dialog). */
    public static ViewRoot keyTarget() {
        for (int i = sRoots.size() - 1; i >= 0; i--) {
            ViewRoot r = sRoots.get(i);
            if (r.focusable() && r.mView.getVisibility() == View.VISIBLE) return r;
        }
        return null;
    }
    public static boolean dispatchGeneric(MotionEvent e) {
        for (int i = sRoots.size() - 1; i >= 0; i--) {
            ViewRoot r = sRoots.get(i);
            if (r.mView.getVisibility() != View.VISIBLE) continue;
            MotionEvent l = MotionEvent.obtain(e);
            l.offsetLocation(-r.mX, -r.mY);
            return r.mView.dispatchGenericMotionEvent(l);
        }
        return false;
    }
    private static android.app.Activity activityOf(android.content.Context c) {
        while (c instanceof android.content.ContextWrapper) {
            if (c instanceof android.app.Activity) return (android.app.Activity) c;
            c = ((android.content.ContextWrapper) c).getBaseContext();
        }
        return null;
    }
    private static final boolean TOUCH_LOG = System.getenv("TL_TOUCH_LOG") != null;
    private static String deepest(View v, float x, float y) {
        String path = v.getClass().getSimpleName();
        while (v instanceof android.view.ViewGroup) {
            android.view.ViewGroup g = (android.view.ViewGroup) v;
            View hit = null;
            for (int i = g.getChildCount() - 1; i >= 0; i--) {
                View c = g.getChildAt(i);
                if (c.getVisibility() != View.VISIBLE) continue;
                float cx = x + g.getScrollX() - c.getLeft(), cy = y + g.getScrollY() - c.getTop();
                if (cx >= 0 && cy >= 0 && cx < c.getWidth() && cy < c.getHeight()) { hit = c; x = cx; y = cy; break; }
            }
            if (hit == null) break;
            v = hit;
            path += " > " + v.getClass().getSimpleName() + (v.isClickable() ? "*" : "");
        }
        return path;
    }

    /** The window touches go to: the top one that takes them (a toast does not). */
    public static ViewRoot topTouchable() {
        for (int i = sRoots.size() - 1; i >= 0; i--) if ((sRoots.get(i).mLp.flags & WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE) == 0) return sRoots.get(i);
        return null;
    }
    public static ViewRoot top() { return sRoots.isEmpty() ? null : sRoots.get(sRoots.size() - 1); }

    // ---- ViewParent (the root of a window has no parent view)
    public boolean isLayoutRequested() { return mLayoutRequested; }
    public void requestTransparentRegion(View child) {}
    /* View.invalidateHusk reports the rectangle itself; these parent-chain forms carry no
       trustworthy screen rectangle (ViewGroup drops it), so they are structural. */
    public void invalidateChild(View child, Rect r) { invalidate(); }
    public ViewParent invalidateChildInParent(int[] loc, Rect r) { invalidate(); return null; }
    public ViewParent getParent() { return null; }
    public void requestChildFocus(View child, View focused) { setFocused(focused); }
    public void recomputeViewAttributes(View child) {}
    public void clearChildFocus(View child) { setFocused(null); }
    public boolean getChildVisibleRect(View child, Rect r, Point offset) { return r.intersect(0, 0, mW, mH); }
    public View focusSearch(View v, int dir) {
        ArrayList<View> all = new ArrayList<>();
        mView.addFocusables(all, dir);
        if (all.isEmpty()) return null;
        int i = all.indexOf(v);
        if (dir == View.FOCUS_FORWARD || dir == View.FOCUS_DOWN || dir == View.FOCUS_RIGHT) return i + 1 < all.size() ? all.get(i + 1) : null;
        return i > 0 ? all.get(i - 1) : null;
    }
    public void bringChildToFront(View child) {}
    public void focusableViewAvailable(View v) {}
    public boolean showContextMenuForChild(View original) { return false; }
    public void createContextMenu(ContextMenu menu) {}
    public ActionMode startActionModeForChild(View original, ActionMode.Callback cb) { return null; }
    public void childDrawableStateChanged(View child) {}
    public void requestDisallowInterceptTouchEvent(boolean d) {}
    public boolean requestChildRectangleOnScreen(View child, Rect r, boolean immediate) { return false; }
    public boolean requestSendAccessibilityEvent(View child, android.view.accessibility.AccessibilityEvent e) { return false; }
    public void childHasTransientStateChanged(View child, boolean has) {}
    public void requestFitSystemWindows() { requestApplyInsets(); }
    public ViewParent getParentForAccessibility() { return null; }
    public void notifySubtreeAccessibilityStateChanged(View child, View source, int type) {}
    public boolean canResolveLayoutDirection() { return true; }
    public boolean isLayoutDirectionResolved() { return true; }
    public int getLayoutDirection() { return View.LAYOUT_DIRECTION_LTR; }
    public boolean canResolveTextDirection() { return true; }
    public boolean isTextDirectionResolved() { return true; }
    public int getTextDirection() { return View.TEXT_DIRECTION_FIRST_STRONG; }
    public boolean canResolveTextAlignment() { return true; }
    public boolean isTextAlignmentResolved() { return true; }
    public int getTextAlignment() { return View.TEXT_ALIGNMENT_GRAVITY; }
    public boolean onStartNestedScroll(View child, View target, int axes) { return false; }
    public void onNestedScrollAccepted(View child, View target, int axes) {}
    public void onStopNestedScroll(View target) {}
    public void onNestedScroll(View target, int dxc, int dyc, int dxu, int dyu) {}
    public void onNestedPreScroll(View target, int dx, int dy, int[] consumed) {}
    public boolean onNestedFling(View target, float vx, float vy, boolean consumed) { return false; }
    public boolean onNestedPreFling(View target, float vx, float vy) { return false; }
    public boolean onNestedPrePerformAccessibilityAction(View target, int action, android.os.Bundle args) { return false; }
}
