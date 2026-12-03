package com.dsrnative.app;

import android.app.Activity;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.TextView;

import java.util.Locale;

/**
 * The FPS counter (settings menu, fps_counter): a small label at the top centre of the screen, in its own
 * transparent window that Android's compositor puts over the game. It counts the frames the game presents (native
 * code) and updates twice a second, so the game's rendering does no extra work for it.
 */
public final class FpsCounter {
    private FpsCounter() {}

    /** settings.txt fps_counter: 0 off, 1 simple (the label), 2 detailed (the label and a frame-time graph). */
    static int mode(String v) {
        if ("2".equals(v)) return 2;
        return "1".equals(v) ? 1 : 0;
    }

    private static final Handler sHandler = new Handler(Looper.getMainLooper());
    private static View sRoot;
    private static TextView sView;
    private static Graph sGraph;
    private static long sLastFrames, sLastNs;
    private static int sWanted;

    private static final Runnable sTick = new Runnable() {
        @Override
        public void run() {
            if (sView == null) return;
            long frames = 0;
            try {
                frames = SettingsMenu.nativeFrames();
            } catch (Throwable ignored) {
            }
            long now = SystemClock.elapsedRealtimeNanos();
            if (sLastNs != 0 && now > sLastNs) {
                double fps = (frames - sLastFrames) * 1e9 / (now - sLastNs);
                sView.setText(sGraph != null ? sGraph.label(fps) : String.format(Locale.ROOT, "%.0f FPS", fps));
            }
            sLastFrames = frames;
            sLastNs = now;
            sHandler.postDelayed(this, 500);
        }
    };

    private static final Runnable sGraphTick = new Runnable() {
        @Override
        public void run() {
            if (sGraph == null) return;
            sGraph.refresh();
            sHandler.postDelayed(this, 100);
        }
    };

    /** Shows the counter in `mode` (0 removes it). */
    public static void apply(final Activity activity, final int mode) {
        activity.runOnUiThread(() -> {
            if (mode != sWanted || mode == 0) remove(activity);
            sWanted = mode;
            if (mode > 0) add(activity, 0);
        });
    }

    private static void add(final Activity activity, final int attempt) {
        if (sView != null || sWanted == 0) return;
        final View decor = activity.getWindow().getDecorView();
        if (decor.getWindowToken() == null) {  // the game's window is not attached yet
            if (attempt < 50) sHandler.postDelayed(() -> add(activity, attempt + 1), 100);
            return;
        }
        final float dp = activity.getResources().getDisplayMetrics().density;
        TextView t = new TextView(activity);
        t.setText("— FPS");
        t.setTextSize(12);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setTextColor(0xFFF2E3B6);
        t.setGravity(Gravity.CENTER);
        t.setPadding(Math.round(8 * dp), Math.round(2 * dp), Math.round(8 * dp), Math.round(2 * dp));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0x99000000);
        bg.setCornerRadius(6 * dp);
        View root = t;
        Graph graph = null;
        if (sWanted == 2) {
            android.widget.LinearLayout box = new android.widget.LinearLayout(activity);
            box.setOrientation(android.widget.LinearLayout.VERTICAL);
            box.setGravity(Gravity.CENTER_HORIZONTAL);
            box.setPadding(Math.round(6 * dp), Math.round(2 * dp), Math.round(6 * dp), Math.round(4 * dp));
            box.setBackground(bg);
            box.addView(t);
            graph = new Graph(activity, dp);
            box.addView(graph, new android.widget.LinearLayout.LayoutParams(Math.round(200 * dp), Math.round(56 * dp)));
            root = box;
        } else {
            t.setBackground(bg);
        }
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT, WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        lp.token = decor.getWindowToken();
        // Top centre, between the on-screen - and + buttons (and clear of the game's HUD).
        lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        lp.y = Math.round(4 * dp);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P)
            lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        try {
            activity.getWindowManager().addView(root, lp);
            sRoot = root;
            sView = t;
            sGraph = graph;
            sLastNs = 0;
            sHandler.removeCallbacks(sTick);
            sHandler.post(sTick);
            sHandler.removeCallbacks(sGraphTick);
            if (graph != null) sHandler.post(sGraphTick);
        } catch (Exception e) {
            android.util.Log.w("DSRNative", "fps counter: could not add the overlay", e);
        }
    }

    private static void remove(Activity activity) {
        sHandler.removeCallbacks(sTick);
        sHandler.removeCallbacks(sGraphTick);
        if (sRoot == null) return;
        try {
            activity.getWindowManager().removeView(sRoot);
        } catch (Exception e) {
            android.util.Log.w("DSRNative", "fps counter: could not remove the overlay", e);
        }
        sRoot = null;
        sView = null;
        sGraph = null;
    }

    /**
     * The frame-time graph (fps_counter 2): the last ~4 s of frames, newest at the right. White: the game's frames
     * (present to present). Gold: when frames reached the screen (display timing; only where the driver reports
     * it), which also shows the drops and repeats that happen after the game (the compositor). The dim lines mark
     * one and two times the steady on-screen frame time; a spike over 1.5 times it is a stutter.
     */
    private static final class Graph extends View {
        private static final int N = 240;
        private final float[] mGame = new float[N], mScreen = new float[N];
        private int mGameN, mScreenN;
        private final android.graphics.Paint mLine = new android.graphics.Paint(android.graphics.Paint.ANTI_ALIAS_FLAG);
        private final android.graphics.Paint mGrid = new android.graphics.Paint();
        private final android.graphics.Path mPath = new android.graphics.Path();
        private final float mDp;
        private float mTarget = 16.67f;  // ms: the steady frame time (median of the frames)

        Graph(Activity a, float dp) {
            super(a);
            mDp = dp;
            mLine.setStyle(android.graphics.Paint.Style.STROKE);
            mLine.setStrokeWidth(1.5f * dp);
            mLine.setStrokeJoin(android.graphics.Paint.Join.ROUND);
            mGrid.setColor(0x50FFFFFF);
            mGrid.setStrokeWidth(Math.max(1f, dp * 0.75f));
        }

        void refresh() {
            try {
                mGameN = SettingsMenu.nativeFrameGraph(0, mGame);
                mScreenN = SettingsMenu.nativeFrameGraph(1, mScreen);
            } catch (Throwable t) {
                mGameN = mScreenN = 0;
            }
            // The steady frame time: the median of the frames on screen (16.7 ms at 60 FPS, 33.3 at 30), or of the
            // game's own frames where the driver does not say when frames were shown. Not the game's frames when it
            // runs faster than the screen: unlocked at ~115 FPS on 60 Hz every on-screen gap (16.7 ms) was over
            // 1.5x the game's 8.7 ms, and all 240 frames of the graph counted as stutters.
            final float[] src = mScreenN > 10 ? mScreen : mGame;
            final int n = mScreenN > 10 ? mScreenN : mGameN;
            if (n > 10) {
                float[] c = java.util.Arrays.copyOf(src, n);
                java.util.Arrays.sort(c);
                mTarget = Math.max(4f, c[n / 2]);
            }
            invalidate();
        }

        /** The label: FPS, the steady frame time, and the stutters in the graph (frames 1.5x the steady time). */
        String label(double fps) {
            final float[] s = mScreenN > 0 ? mScreen : mGame;
            final int n = mScreenN > 0 ? mScreenN : mGameN;
            int spikes = 0;
            float worst = 0;
            for (int i = 0; i < n; i++) {
                if (s[i] > 1.5f * mTarget) spikes++;
                worst = Math.max(worst, s[i]);
            }
            return String.format(Locale.ROOT, "%.0f FPS · %.1f ms · %d stutter%s · worst %.0f ms", fps, mTarget,
                    spikes, spikes == 1 ? "" : "s", worst);
        }

        @Override
        protected void onDraw(android.graphics.Canvas c) {
            final float w = getWidth(), h = getHeight();
            final float top = Math.max(50f, mTarget * 3f);  // ms at the top edge
            for (int k = 1; k <= 2; k++) {
                float y = h - h * (mTarget * k) / top;
                c.drawLine(0, y, w, y, mGrid);
            }
            plot(c, mGame, mGameN, 0xE0FFFFFF, w, h, top);
            plot(c, mScreen, mScreenN, 0xFFE8B84A, w, h, top);
        }

        private void plot(android.graphics.Canvas c, float[] v, int n, int color, float w, float h, float top) {
            if (n < 2) return;
            mLine.setColor(color);
            mPath.reset();
            final float dx = w / (N - 1);
            final int first = Math.max(0, n - N);
            for (int i = first; i < n; i++) {
                float x = w - (n - 1 - i) * dx;
                float y = h - h * Math.min(v[i], top) / top;
                if (i == first) mPath.moveTo(x, y);
                else mPath.lineTo(x, y);
            }
            c.drawPath(mPath, mLine);
        }
    }
}
