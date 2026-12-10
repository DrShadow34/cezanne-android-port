package org.cezanne.parts;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.os.SystemProperties;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.animation.LinearInterpolator;

/**
 * The screen effect at the top edge under the camera as it comes out: a glow that swells
 * and fades, or ripples running out, both from the camera's whole width. A system overlay
 * window that takes no input, there only while the effect plays.
 */
final class PopupEffect {
    private static final String TAG = "CezanneParts";
    // the camera's centre along the top edge and its width, fractions of the screen's
    // width (measured on a photo of the phone with the camera out)
    private static final String PROP_X = "persist.vendor.cezanne.popup.screen_x";
    private static final String PROP_W = "persist.vendor.cezanne.popup.screen_w";
    private static final float DEFAULT_X = 0.28f, DEFAULT_W = 0.20f;
    private static final long UP_MS = 1400, DOWN_MS = 800;

    private final Context mContext;
    private final WindowManager mWm;
    private EffectView mView;
    private ValueAnimator mAnimator;

    PopupEffect(Context context) {
        mContext = context;
        mWm = context.getSystemService(WindowManager.class);
    }

    void play(String kind, int color, boolean up) {
        stop();
        if (!"glow".equals(kind) && !"ripples".equals(kind)) return;
        float x = DEFAULT_X, w = DEFAULT_W;
        try {
            x = Float.parseFloat(SystemProperties.get(PROP_X, Float.toString(DEFAULT_X)));
            w = Float.parseFloat(SystemProperties.get(PROP_W, Float.toString(DEFAULT_W)));
        } catch (NumberFormatException e) {
            // the defaults
        }
        final EffectView view =
                new EffectView(mContext, "ripples".equals(kind), color, x, w, up);
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                Math.round(360 * mContext.getResources().getDisplayMetrics().density),
                WindowManager.LayoutParams.TYPE_SYSTEM_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                        | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP;
        lp.setTitle("PopupCameraEffect");
        lp.setFitInsetsTypes(0);
        lp.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        lp.privateFlags |= WindowManager.LayoutParams.PRIVATE_FLAG_TRUSTED_OVERLAY;
        try {
            mWm.addView(view, lp);
        } catch (RuntimeException e) {
            Log.w(TAG, "overlay window", e);
            return;
        }
        mView = view;
        mAnimator = ValueAnimator.ofFloat(0f, 1f);
        mAnimator.setDuration(up ? UP_MS : DOWN_MS);
        mAnimator.setInterpolator(new LinearInterpolator());
        mAnimator.addUpdateListener(a -> {
            view.progress = (float) a.getAnimatedValue();
            view.invalidate();
        });
        mAnimator.addListener(new AnimatorListenerAdapter() {
            @Override
            public void onAnimationEnd(Animator animation) {
                if (mView == view) stop();
            }
        });
        mAnimator.start();
    }

    private void stop() {
        ValueAnimator animator = mAnimator;
        EffectView view = mView;
        mAnimator = null;
        mView = null;
        if (animator != null) animator.cancel();
        if (view != null) {
            try {
                mWm.removeViewImmediate(view);
            } catch (RuntimeException e) {
                Log.w(TAG, "overlay window", e);
            }
        }
    }

    private static final class EffectView extends View {
        float progress;  // 0..1 over the effect
        private final boolean mRipples;
        private final int mColor;
        private final float mX, mW;
        private final boolean mUp;
        private final Paint mPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

        EffectView(Context context, boolean ripples, int color, float x, float w, boolean up) {
            super(context);
            mRipples = ripples;
            mColor = color & 0xffffff;
            mX = x;
            mW = w;
            mUp = up;
        }

        @Override
        public WindowInsets onApplyWindowInsets(WindowInsets insets) {
            return insets;
        }

        private static float ease(float t) {  // out: fast first
            return 1f - (1f - t) * (1f - t);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            // the camera's edge on the screen: from x0 to x1 along the top
            // (whole pixels: the glow is put together from three pieces there)
            final float x0 = Math.round(getWidth() * (mX - mW / 2));
            final float x1 = Math.round(getWidth() * (mX + mW / 2));
            final float size = getHeight();
            // going down the effect runs backwards: it closes on the camera
            final float t = mUp ? progress : 1f - progress;
            if (mRipples) {
                mPaint.setShader(null);
                mPaint.setAntiAlias(true);
                mPaint.setStyle(Paint.Style.STROKE);
                for (int i = 0; i < 3; i++) {
                    float p = t * 1.5f - i * 0.25f;  // each ring a little later
                    if (p <= 0f || p >= 1f) continue;
                    float alpha = (1f - p) * Math.min(1f, p * 6f);
                    float r = size * 0.9f * ease(p);
                    mPaint.setStrokeWidth(size * 0.035f * (1f - 0.5f * p));
                    mPaint.setColor(((int) (200 * alpha) << 24) | mColor);
                    canvas.drawRoundRect(x0 - r, -r, x1 + r, r, r, r, mPaint);
                }
                // and a small glow along the edge under them
                float glow = (float) Math.sin(Math.PI * Math.min(1f, t * 1.3f));
                drawGlow(canvas, x0, x1, size * 0.3f, glow * 0.8f);
            } else {
                // swells out, then fades
                float radius = size * (0.2f + 0.8f * ease(t));
                float alpha = (float) Math.sin(Math.PI * Math.pow(t, 0.7));
                drawGlow(canvas, x0, x1, radius, alpha);
            }
        }

        // light falling off from the segment x0..x1 of the top edge: straight down under
        // it, round at its ends
        private void drawGlow(Canvas canvas, float x0, float x1, float radius, float alpha) {
            if (alpha <= 0f || radius <= 1f) return;
            int a = (int) (230 * Math.min(1f, alpha));
            final int[] colors = {(a << 24) | 0xffffff, ((int) (a * 0.75f) << 24) | mColor,
                    ((int) (a * 0.25f) << 24) | mColor, mColor};
            final float[] stops = {0f, 0.18f, 0.55f, 1f};
            // the pieces meet on pixel columns: smoothed edges there showed as two lines
            mPaint.setAntiAlias(false);
            mPaint.setStyle(Paint.Style.FILL);
            mPaint.setColor(0xffffffff);
            mPaint.setShader(new LinearGradient(0, 0, 0, radius, colors, stops,
                    Shader.TileMode.CLAMP));
            canvas.drawRect(x0, 0, x1, radius, mPaint);
            for (int end = 0; end < 2; end++) {
                float cx = end == 0 ? x0 : x1;
                mPaint.setShader(new RadialGradient(cx, 0, radius, colors, stops,
                        Shader.TileMode.CLAMP));
                canvas.save();
                if (end == 0) {
                    canvas.clipRect(cx - radius, 0, cx, radius);
                } else {
                    canvas.clipRect(cx, 0, cx + radius, radius);
                }
                canvas.drawCircle(cx, 0, radius, mPaint);
                canvas.restore();
            }
        }
    }
}
