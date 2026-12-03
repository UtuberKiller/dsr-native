package com.dsrnative.app;

import android.app.Activity;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.RectF;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;

import java.util.Locale;
import java.util.Map;

/**
 * Editor for the game's own HUD (life bars, equipped items, souls...), opened from the settings menu ("Edit HUD"),
 * with the same gestures as the touch controls' layout editor: drag a zone to move it, pinch (or - / +) to resize it.
 *
 * The game lays its HUD out for a 1280x720 screen and the renderer moves and scales each draw by the zone it falls in
 * (src/hle/nvn/hud_layout.h: zones tl, tr, bl, br, bc). The game is held while this is up, so the HUD itself does not
 * move on screen: each zone is shown as a labelled guide rectangle over the frozen frame, and the new layout shows
 * once the game goes on. Saved as settings.txt `hud_pos_<zone> = dx,dy,size` (dx / dy in 1280x720 layout units, size
 * 1 = as the game draws it; a zone left alone has an empty value) and applied at once.
 */
final class HudEditor extends View {
    // Must match src/hle/nvn/hud_layout.h (kDefs): zone keys and the pivots they grow and shrink around.
    private static final String[] KEYS = {"tl", "tr", "bl", "br", "bc"};
    private static final float[][] PIVOT = {{0f, 0f}, {1280f, 0f}, {0f, 720f}, {1280f, 720f}, {640f, 720f}};
    // Where each zone's HUD usually is: guide rectangles (left, top, right, bottom) in 1280x720 layout units.
    private static final float[][] GUIDE = {
        {16f, 16f, 456f, 124f}, {824f, 16f, 1264f, 124f}, {16f, 520f, 300f, 704f}, {960f, 600f, 1264f, 704f},
        {340f, 616f, 940f, 704f},
    };
    private static final float SIZE_MIN = 0.5f, SIZE_MAX = 2.0f, SIZE_STEP = 0.1f;

    private final Activity mActivity;
    private final Runnable mDone;
    private final float[][] mXf = new float[KEYS.length][3];  // per zone: dx, dy, size
    private int mSel = -1;  // the zone last touched: what - / + resize
    private int mDrag = -1, mDragPointer = -1, mPinchPointer = -1;
    private float mDragX, mDragY, mPinchDist, mPinchSize;
    private float mU = 1f, mK = 1f, mBx, mBy;  // layout unit (a tenth of the short side), pixels per HUD unit, HUD box origin
    // Where zones may go, in 1280x720 layout units: the game's whole frame, which is wider (or taller) than the
    // 16:9 HUD box with another aspect ratio. Unlimited until the view knows its size.
    private float mLx0 = -1e6f, mLy0 = -1e6f, mLx1 = 1e6f, mLy1 = 1e6f;
    private final RectF mFrame = new RectF();  // the game's frame on screen
    private int mW, mH;
    private final RectF[] mTool = {new RectF(), new RectF(), new RectF()};  // Save, Reset, Cancel
    private final RectF[] mSizeBtn = {new RectF(), new RectF()};  // smaller, bigger (the selected zone)
    private final RectF mRect = new RectF(), mZone = new RectF();
    private final Paint mFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mText = new Paint(Paint.ANTI_ALIAS_FLAG);
    private boolean mFinished;

    private HudEditor(Activity activity, Runnable done) {
        super(activity);
        mActivity = activity;
        mDone = done;
        Map<String, String> saved = SettingsMenu.readSettings();
        for (int i = 0; i < KEYS.length; i++) {
            mXf[i][2] = 1f;
            String v = saved.get("hud_pos_" + KEYS[i]);
            if (v == null || v.isEmpty()) continue;
            String[] p = v.split(",");
            try {
                if (p.length >= 2) {
                    mXf[i][0] = Float.parseFloat(p[0].trim());
                    mXf[i][1] = Float.parseFloat(p[1].trim());
                }
                if (p.length >= 3) mXf[i][2] = clampSize(Float.parseFloat(p[2].trim()));
            } catch (NumberFormatException e) {
                mXf[i][0] = 0f;
                mXf[i][1] = 0f;
                mXf[i][2] = 1f;
            }
            clampZone(i);
        }
        mFill.setStyle(Paint.Style.FILL);
        mStroke.setStyle(Paint.Style.STROKE);
        mText.setTextAlign(Paint.Align.CENTER);
        mText.setFakeBoldText(true);
        mText.setColor(0xFFFFFFFF);
    }

    /** Opens the editor over the game (any thread); `done` runs on the UI thread when it closes, saved or not. */
    static void edit(final Activity activity, final Runnable done) {
        activity.runOnUiThread(() -> {
            TouchControls.sEditing = true;  // no settings menu from - and + meanwhile
            TouchControls.coverForEditor(true);
            HudEditor v = new HudEditor(activity, done);
            v.addTo(activity, 0);
        });
    }

    private void addTo(final Activity activity, final int attempt) {
        final View decor = activity.getWindow().getDecorView();
        if (decor.getWindowToken() == null) {  // the game's window is not attached yet
            if (attempt < 50) new Handler(Looper.getMainLooper()).postDelayed(() -> addTo(activity, attempt + 1), 100);
            else finish(false);
            return;
        }
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT, WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        lp.token = decor.getWindowToken();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P)
            lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        try {
            activity.getWindowManager().addView(this, lp);
        } catch (Exception e) {
            android.util.Log.w("DSRNative", "HUD editor: could not add the overlay", e);
            finish(false);
        }
    }

    private static float clampSize(float s) {
        return Math.max(SIZE_MIN, Math.min(SIZE_MAX, Math.round(s * 100f) / 100f));
    }

    private static float distance(MotionEvent e, int a, int b) {
        float dx = e.getX(a) - e.getX(b), dy = e.getY(a) - e.getY(b);
        return (float) Math.sqrt(dx * dx + dy * dy);
    }

    /** A zone's guide rectangle with its offset and size applied, in 1280x720 layout units: left, top, right, bottom. */
    private float[] unitRect(int i) {
        float[] g = GUIDE[i], x = mXf[i], p = PIVOT[i];
        float s = x[2];
        return new float[] {
            p[0] + (g[0] - p[0]) * s + x[0], p[1] + (g[1] - p[1]) * s + x[1],
            p[0] + (g[2] - p[0]) * s + x[0], p[1] + (g[3] - p[1]) * s + x[1],
        };
    }

    /** Keeps a zone's guide rectangle inside the game's frame (the 1280x720 HUD box and, on wider or taller
     *  frames, the space beside it). */
    private void clampZone(int i) {
        float[] r = unitRect(i);
        if (r[0] < mLx0) mXf[i][0] -= r[0] - mLx0;
        else if (r[2] > mLx1) mXf[i][0] -= r[2] - mLx1;
        if (r[1] < mLy0) mXf[i][1] -= r[1] - mLy0;
        else if (r[3] > mLy1) mXf[i][1] -= r[3] - mLy1;
    }

    /** The game frame's width / height: the running game's, else the aspect_ratio setting's (16:9 by default). */
    private float frameAspect(int w, int h) {
        float a = 0f;
        try {
            a = SettingsMenu.nativeFrameAspect();
        } catch (Throwable t) {
            a = 0f;
        }
        if (a > 0.1f) return a;
        String v = SettingsMenu.readSettings().get("aspect_ratio");
        if (v == null || v.isEmpty() || v.equals("16:9")) return 16f / 9f;
        if (v.equals("auto")) return Math.max(w, h) / (float) Math.max(1, Math.min(w, h));
        String[] p = v.split(":");
        try {
            if (p.length == 2 && Float.parseFloat(p[1]) > 0f) return Float.parseFloat(p[0]) / Float.parseFloat(p[1]);
        } catch (NumberFormatException e) {
            // 16:9 below
        }
        return 16f / 9f;
    }

    private void putSize(int i, float size) {
        mXf[i][2] = clampSize(size);
        clampZone(i);
        invalidate();
    }

    private void screenRect(int i, RectF out) {
        float[] r = unitRect(i);
        out.set(mBx + r[0] * mK, mBy + r[1] * mK, mBx + r[2] * mK, mBy + r[3] * mK);
    }

    /** The zone under a touch (the one drawn last wins), or -1. */
    private int zoneAt(float x, float y) {
        for (int i = KEYS.length - 1; i >= 0; i--) {
            screenRect(i, mZone);
            // A little slack: small guides are hard to hit with a finger.
            mZone.inset(-0.3f * mU, -0.3f * mU);
            if (mZone.contains(x, y)) return i;
        }
        return -1;
    }

    private boolean isDefault(int i) {
        return Math.abs(mXf[i][0]) < 0.05f && Math.abs(mXf[i][1]) < 0.05f && Math.abs(mXf[i][2] - 1f) < 0.005f;
    }

    private String format(int i) {
        if (isDefault(i)) return "";  // the game's own layout
        return String.format(Locale.ROOT, "%.1f,%.1f,%.2f", mXf[i][0], mXf[i][1], mXf[i][2]);
    }

    private void finish(boolean save) {
        if (mFinished) return;
        mFinished = true;
        if (save) {
            boolean ok = true;
            for (int i = 0; i < KEYS.length; i++) {
                final String key = "hud_pos_" + KEYS[i], value = format(i);
                ok &= SettingsMenu.writeSetting(key, value);
                try {
                    SettingsMenu.nativeApply(key, value);
                } catch (UnsatisfiedLinkError e) {
                    android.util.Log.w("DSRNative", "HUD editor: native code not ready", e);
                }
            }
            if (!ok) android.util.Log.w("DSRNative", "HUD editor: could not save the layout");
        }
        TouchControls.sEditing = false;
        TouchControls.coverForEditor(false);
        try {
            if (getParent() != null) mActivity.getWindowManager().removeView(this);
        } catch (Exception e) {
            android.util.Log.w("DSRNative", "HUD editor: could not remove the editor", e);
        }
        if (mDone != null) mDone.run();
    }

    // ---- layout ---------------------------------------------------------------------------------------------

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        super.onSizeChanged(w, h, ow, oh);
        mW = w;
        mH = h;
        mU = Math.min(w, h) / 10f;
        // The game's frame: as large as fits the screen at its aspect ratio, centred (as the renderer shows it). The
        // HUD box: the largest 16:9 rectangle in the frame, centred (what the renderer lays the HUD out in).
        final float fa = frameAspect(w, h);
        final float fw = Math.min((float) w, h * fa), fh = fw / fa;
        mFrame.set((w - fw) / 2f, (h - fh) / 2f, (w + fw) / 2f, (h + fh) / 2f);
        final float bw = Math.min(fw, fh * 16f / 9f), bh = bw * 9f / 16f;
        mBx = (w - bw) / 2f;
        mBy = (h - bh) / 2f;
        mK = bw / 1280f;
        mLx0 = (mFrame.left - mBx) / mK;
        mLx1 = (mFrame.right - mBx) / mK;
        mLy0 = (mFrame.top - mBy) / mK;
        mLy1 = (mFrame.bottom - mBy) / mK;
        for (int i = 0; i < KEYS.length; i++) clampZone(i);
        // Save / Reset / Cancel in the middle of the screen, the size row (- size +) below them.
        final float tw = 3.0f * mU, th = 1.0f * mU, gap = 0.4f * mU, ty = h * 0.5f;
        for (int i = 0; i < 3; i++) {
            float cx = w / 2f + (i - 1) * (tw + gap);
            mTool[i].set(cx - tw / 2, ty - th / 2, cx + tw / 2, ty + th / 2);
        }
        final float sb = 1.0f * mU, sy = ty + th / 2 + 0.35f * mU + sb / 2, sx = 2.6f * mU;
        mSizeBtn[0].set(w / 2f - sx - sb / 2, sy - sb / 2, w / 2f - sx + sb / 2, sy + sb / 2);
        mSizeBtn[1].set(w / 2f + sx - sb / 2, sy - sb / 2, w / 2f + sx + sb / 2, sy + sb / 2);
        mStroke.setStrokeWidth(Math.max(2f, 0.05f * mU));
    }

    // ---- touch ----------------------------------------------------------------------------------------------

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int i = e.getActionIndex();
                float x = e.getX(i), y = e.getY(i);
                if (mDragPointer >= 0) {  // a second finger while a zone is held: pinch resizes that zone
                    int d = e.findPointerIndex(mDragPointer);
                    if (mPinchPointer < 0 && d >= 0 && mDrag >= 0) {
                        mPinchPointer = e.getPointerId(i);
                        mPinchDist = Math.max(1f, distance(e, d, i));
                        mPinchSize = mXf[mDrag][2];
                    }
                    break;
                }
                if (mSel >= 0 && mSizeBtn[0].contains(x, y)) {
                    putSize(mSel, mXf[mSel][2] - SIZE_STEP);
                    break;
                }
                if (mSel >= 0 && mSizeBtn[1].contains(x, y)) {
                    putSize(mSel, mXf[mSel][2] + SIZE_STEP);
                    break;
                }
                if (mTool[0].contains(x, y)) {
                    finish(true);
                    return true;
                }
                if (mTool[1].contains(x, y)) {
                    for (float[] xf : mXf) {
                        xf[0] = 0f;
                        xf[1] = 0f;
                        xf[2] = 1f;
                    }
                    mSel = -1;
                    break;
                }
                if (mTool[2].contains(x, y)) {
                    finish(false);
                    return true;
                }
                int z = zoneAt(x, y);
                if (z >= 0) {
                    mSel = z;
                    mDrag = z;
                    mDragPointer = e.getPointerId(i);
                    mDragX = x;
                    mDragY = y;
                }
                break;
            }
            case MotionEvent.ACTION_MOVE: {
                if (mDragPointer < 0 || mDrag < 0) break;
                int i = e.findPointerIndex(mDragPointer);
                if (i < 0) break;
                float x = e.getX(i), y = e.getY(i);
                if (mPinchPointer >= 0) {  // pinching: resize, no move
                    int j = e.findPointerIndex(mPinchPointer);
                    if (j >= 0) putSize(mDrag, mPinchSize * distance(e, i, j) / mPinchDist);
                    mDragX = x;
                    mDragY = y;
                    break;
                }
                if (mK <= 0f) break;
                mXf[mDrag][0] += (x - mDragX) / mK;
                mXf[mDrag][1] += (y - mDragY) / mK;
                clampZone(mDrag);
                mDragX = x;
                mDragY = y;
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int id = e.getPointerId(e.getActionIndex());
                if (id == mPinchPointer) {
                    mPinchPointer = -1;
                    int i = e.findPointerIndex(mDragPointer);  // moving again from where the held finger is
                    if (i >= 0) {
                        mDragX = e.getX(i);
                        mDragY = e.getY(i);
                    }
                }
                if (id == mDragPointer) {
                    mDragPointer = -1;
                    mDrag = -1;
                    mPinchPointer = -1;
                }
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                mDragPointer = -1;
                mDrag = -1;
                mPinchPointer = -1;
                break;
            default:
                break;
        }
        invalidate();
        return true;
    }

    // ---- drawing --------------------------------------------------------------------------------------------

    private void label(Canvas c, String s, float cx, float cy, float maxW, float textSize) {
        final float u = mU;
        mText.setTextSize(textSize);
        float tw = mText.measureText(s);
        if (tw > maxW && maxW > 0f) {
            mText.setTextSize(textSize * maxW / tw);
            tw = maxW;
        }
        mRect.set(cx - tw / 2 - 0.25f * u, cy - 0.45f * u, cx + tw / 2 + 0.25f * u, cy + 0.45f * u);
        mFill.setColor(0xD0000000);
        c.drawRoundRect(mRect, 0.2f * u, 0.2f * u, mFill);
        mText.setColor(0xFFFFFFFF);
        c.drawText(s, cx, cy - (mText.descent() + mText.ascent()) / 2, mText);
    }

    @Override
    protected void onDraw(Canvas c) {
        final float u = mU;
        // The 16:9 box the game's HUD is laid out in, and the game's frame when it is larger (zones may go there too).
        mStroke.setColor(0x70FFFFFF);
        c.drawRect(mBx, mBy, mBx + 1280f * mK, mBy + 720f * mK, mStroke);
        if (mFrame.width() > 1280f * mK + 2f || mFrame.height() > 720f * mK + 2f) {
            mStroke.setColor(0x40FFFFFF);
            c.drawRect(mFrame, mStroke);
        }
        // The zones.
        for (int i = 0; i < KEYS.length; i++) {
            screenRect(i, mZone);
            final boolean sel = i == mSel;
            mFill.setColor(sel ? 0x55C9A55C : 0x40FFFFFF);
            c.drawRoundRect(mZone, 0.2f * u, 0.2f * u, mFill);
            mStroke.setColor(sel ? 0xFFC9A55C : 0xB0FFFFFF);
            c.drawRoundRect(mZone, 0.2f * u, 0.2f * u, mStroke);
            label(c, Strings.t("hud_zone_" + KEYS[i]), mZone.centerX(), mZone.centerY(), Math.max(mZone.width(), 4f * u),
                    0.36f * u);
        }
        // Save / Reset / Cancel.
        final String[] labels = {Strings.t("save"), Strings.t("reset"), Strings.t("cancel")};
        mStroke.setColor(0xB0FFFFFF);
        for (int i = 0; i < 3; i++) {
            RectF r = mTool[i];
            mFill.setColor(i == 0 ? 0xFFC9A55C : 0xF0242424);
            c.drawRoundRect(r, 0.25f * u, 0.25f * u, mFill);
            c.drawRoundRect(r, 0.25f * u, 0.25f * u, mStroke);
            mText.setTextSize(0.4f * u);
            mText.setColor(i == 0 ? 0xFF151515 : 0xFFFFFFFF);
            c.drawText(labels[i], r.centerX(), r.centerY() - (mText.descent() + mText.ascent()) / 2, mText);
        }
        // Size row: - / + for the selected zone, its size between them.
        for (int i = 0; i < 2; i++) {
            RectF r = mSizeBtn[i];
            mFill.setColor(mSel >= 0 ? 0xF0242424 : 0x90242424);
            c.drawRoundRect(r, 0.25f * u, 0.25f * u, mFill);
            c.drawRoundRect(r, 0.25f * u, 0.25f * u, mStroke);
            mText.setColor(mSel >= 0 ? 0xFFFFFFFF : 0x80FFFFFF);
            mText.setTextSize(0.6f * u);
            c.drawText(i == 0 ? "\u2212" : "+", r.centerX(), r.centerY() - (mText.descent() + mText.ascent()) / 2, mText);
        }
        final String sizeText = mSel < 0 ? Strings.t("hud_size_pick") : Strings.t("size_of", Math.round(mXf[mSel][2] * 100f));
        label(c, sizeText, mW / 2f, mSizeBtn[0].centerY(), 0f, 0.38f * u);
        label(c, Strings.t("hud_help"), mW / 2f, mTool[0].top - 0.9f * u, 0f, 0.38f * u);
    }
}
