package throttler;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.TextView;

public class FpsOverlay {
    private static final String VIEW_TAG = "zygisk_throttler_fps_overlay";
    private static final Handler sHandler = new Handler(Looper.getMainLooper());
    private static TextView sTextView = null;

    private static int sAlignment = 0;
    private static int sFontSizeSp = 13;
    private static int sTextColor = 0xFF00E676;
    private static int sBgColor = 0x99000000;
    private static int sBorderColor = 0xFF00E676;
    private static int sBorderWidthPx = 3;
    private static int sShadowColor = 0x80000000;
    private static int sOffsetX = 0;
    private static int sOffsetY = 0;

    private static int resolveColor(int colorIndex, int opacityPercent) {
        int clampedOpacity = Math.max(0, Math.min(100, opacityPercent));
        int alpha = (clampedOpacity * 255) / 100;
        int rgb;
        switch (colorIndex) {
            case 0: // black
                rgb = 0x000000;
                break;
            case 1: // white
                rgb = 0xFFFFFF;
                break;
            case 2: // green
                rgb = 0x00E676;
                break;
            case 3: // yellow
                rgb = 0xFFEA00;
                break;
            default:
                rgb = 0xFFFFFF;
                break;
        }
        return (alpha << 24) | (rgb & 0xFFFFFF);
    }

    private static FrameLayout.LayoutParams createLayoutParams(Activity activity) {
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT,
            ViewGroup.LayoutParams.WRAP_CONTENT
        );

        float density = activity.getResources().getDisplayMetrics().density;
        int horizontalMargin = (int) (40 * density);
        int verticalMargin = (int) (60 * density);

        switch (sAlignment) {
            case 1: // top-right
                lp.gravity = Gravity.TOP | Gravity.END;
                lp.setMargins(0, verticalMargin + sOffsetY, horizontalMargin + sOffsetX, 0);
                break;
            case 2: // bottom-left
                lp.gravity = Gravity.BOTTOM | Gravity.START;
                lp.setMargins(horizontalMargin + sOffsetX, 0, 0, verticalMargin + sOffsetY);
                break;
            case 3: // bottom-right
                lp.gravity = Gravity.BOTTOM | Gravity.END;
                lp.setMargins(0, 0, horizontalMargin + sOffsetX, verticalMargin + sOffsetY);
                break;
            case 0: // top-left
            default:
                lp.gravity = Gravity.TOP | Gravity.START;
                lp.setMargins(horizontalMargin + sOffsetX, verticalMargin + sOffsetY, 0, 0);
                break;
        }
        return lp;
    }

    private static void applyStyle(TextView tv, Activity activity) {
        tv.setTextColor(sTextColor);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sFontSizeSp);

        float density = activity.getResources().getDisplayMetrics().density;
        int padH = (int) (14 * density);
        int padV = (int) (6 * density);
        tv.setPadding(padH, padV, padH, padV);

        GradientDrawable bg = new GradientDrawable();
        bg.setColor(sBgColor);
        bg.setCornerRadius(14 * density);
        if (sBorderWidthPx > 0 && Color.alpha(sBorderColor) > 0) {
            bg.setStroke(sBorderWidthPx, sBorderColor);
        }
        tv.setBackground(bg);

        if (Color.alpha(sShadowColor) > 0) {
            tv.setShadowLayer(6.0f, 2.0f, 2.0f, sShadowColor);
        } else {
            tv.setShadowLayer(0, 0, 0, 0);
        }

        // passthrough touch events to underlying game surface
        tv.setClickable(false);
        tv.setFocusable(false);
        tv.setFocusableInTouchMode(false);
    }

    public static void configure(final Activity activity, final int alignment, final int fontSizeIndex,
                                 final int textColorIdx, final int bgColorIdx,
                                 final int borderColorIdx, final int shadowColorIdx,
                                 final int bgOpacity, final int borderOpacity, final int shadowOpacity,
                                 final int offsetX, final int offsetY) {
        sAlignment = alignment;
        sOffsetX = offsetX;
        sOffsetY = offsetY;
        switch (fontSizeIndex) {
            case 0:
                sFontSizeSp = 10;
                break;
            case 2:
                sFontSizeSp = 16;
                break;
            case 1:
            default:
                sFontSizeSp = 13;
                break;
        }

        sTextColor = resolveColor(textColorIdx, 100);
        sBgColor = resolveColor(bgColorIdx, bgOpacity);
        sBorderColor = resolveColor(borderColorIdx, borderOpacity);
        sBorderWidthPx = (borderOpacity > 0) ? 3 : 0;
        sShadowColor = resolveColor(shadowColorIdx, shadowOpacity);

        if (activity == null) return;

        sHandler.post(() -> {
            try {
                if (sTextView != null) {
                    applyStyle(sTextView, activity);
                    sTextView.setLayoutParams(createLayoutParams(activity));
                }
            } catch (Throwable ignored) {}
        });
    }

    public static void updateText(final Activity activity, final String text) {
        if (activity == null || text == null) return;

        sHandler.post(() -> {
            try {
                ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
                if (sTextView == null || sTextView.getParent() != decor) {
                    TextView existing = decor.findViewWithTag(VIEW_TAG);
                    if (existing != null) {
                        sTextView = existing;
                    } else {
                        sTextView = new TextView(activity);
                        sTextView.setTag(VIEW_TAG);
                        decor.addView(sTextView, createLayoutParams(activity));
                    }
                    applyStyle(sTextView, activity);
                }

                sTextView.setText(text);
                sTextView.setVisibility(View.VISIBLE);
            } catch (Throwable ignored) {}
        });
    }

    public static void hide(final Activity activity) {
        if (activity == null) return;

        sHandler.post(() -> {
            try {
                if (sTextView != null) {
                    sTextView.setVisibility(View.GONE);
                }
            } catch (Throwable ignored) {}
        });
    }

    private static int sScaleRetryCount = 0;

    public static void applyResolutionScale(final Activity activity, final boolean enabled, final float scale, final int fixedWidth, final int fixedHeight) {
        if (activity == null) return;
        sScaleRetryCount = 0;
        applyResolutionScaleInternal(activity, enabled, scale, fixedWidth, fixedHeight);
    }

    private static void applyResolutionScaleInternal(final Activity activity, final boolean enabled, final float scale, final int fixedWidth, final int fixedHeight) {
        if (activity == null) return;
        sHandler.post(() -> {
            try {
                ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
                int count = applyScaleToSurfaceViews(decor, enabled, scale, fixedWidth, fixedHeight);
                android.util.Log.i("ZygiskThrottlerOverlay", "applyResolutionScale: found " + count + " target views (enabled=" + enabled + ", scale=" + scale + ", retry=" + sScaleRetryCount + ")");
                if (count == 0 && enabled && sScaleRetryCount < 10) {
                    sScaleRetryCount++;
                    sHandler.postDelayed(() -> applyResolutionScaleInternal(activity, enabled, scale, fixedWidth, fixedHeight), 500);
                }
            } catch (Throwable t) {
                android.util.Log.w("ZygiskThrottlerOverlay", "failed to apply resolution scale", t);
            }
        });
    }

    private static int applyScaleToSurfaceViews(ViewGroup group, boolean enabled, float scale, int fixedWidth, int fixedHeight) {
        if (group == null) return 0;
        int count = 0;
        for (int i = 0; i < group.getChildCount(); i++) {
            View child = group.getChildAt(i);
            if (child instanceof android.view.SurfaceView) {
                android.view.SurfaceView sv = (android.view.SurfaceView) child;
                try {
                    int w = sv.getWidth();
                    int h = sv.getHeight();
                    if (w <= 0 || h <= 0) {
                        android.util.DisplayMetrics dm = sv.getResources().getDisplayMetrics();
                        w = dm.widthPixels;
                        h = dm.heightPixels;
                    }

                    int targetW = (fixedWidth > 0) ? fixedWidth : (Math.max(2, (int)(w * scale)) & ~1);
                    int targetH = (fixedHeight > 0) ? fixedHeight : (Math.max(2, (int)(h * scale)) & ~1);
                    if (!enabled || scale >= 0.99f || scale <= 0.05f) {
                        targetW = w;
                        targetH = h;
                    }

                    java.lang.reflect.Field f = null;
                    try {
                        f = android.view.SurfaceView.class.getDeclaredField("mBbqSurfaceControl");
                    } catch (Throwable t1) {
                        try {
                            f = android.view.SurfaceView.class.getDeclaredField("mBlastSurfaceControl");
                        } catch (Throwable ignored) {}
                    }
                    if (f != null) {
                        f.setAccessible(true);
                        android.view.SurfaceControl sc = (android.view.SurfaceControl) f.get(sv);
                        if (sc != null) {
                            android.view.SurfaceControl.Transaction tx = new android.view.SurfaceControl.Transaction();
                            try {
                                java.lang.reflect.Method m = tx.getClass().getMethod("setDestinationFrame", android.view.SurfaceControl.class, android.graphics.Rect.class);
                                m.invoke(tx, sc, new android.graphics.Rect(0, 0, w, h));
                            } catch (Throwable t2) {
                                try {
                                    java.lang.reflect.Method m = tx.getClass().getMethod("setDestinationFrame", android.view.SurfaceControl.class, int.class, int.class);
                                    m.invoke(tx, sc, w, h);
                                } catch (Throwable ignored) {}
                            }
                            tx.apply();
                            android.util.Log.i("ZygiskThrottlerOverlay", "applied BBQ setDestinationFrame: " + w + "x" + h);
                        }
                    }

                    if (enabled && scale > 0.05f && scale < 0.99f) {
                        sv.getHolder().setFixedSize(targetW, targetH);
                    } else {
                        sv.getHolder().setSizeFromLayout();
                    }

                    try {
                        java.lang.reflect.Field cbField = android.view.SurfaceView.class.getDeclaredField("mCallbacks");
                        cbField.setAccessible(true);
                        java.util.ArrayList<android.view.SurfaceHolder.Callback> callbacks =
                            (java.util.ArrayList<android.view.SurfaceHolder.Callback>) cbField.get(sv);
                        if (callbacks != null) {
                            synchronized (callbacks) {
                                for (android.view.SurfaceHolder.Callback cb : callbacks) {
                                    try {
                                        cb.surfaceChanged(sv.getHolder(), 0, targetW, targetH);
                                    } catch (Throwable tcb) {
                                        android.util.Log.w("ZygiskThrottlerOverlay", "callback surfaceChanged error", tcb);
                                    }
                                }
                            }
                            android.util.Log.i("ZygiskThrottlerOverlay", "dispatched surfaceChanged to " + callbacks.size() + " callbacks (" + targetW + "x" + targetH + ")");
                        }
                    } catch (Throwable tcb) {
                        android.util.Log.w("ZygiskThrottlerOverlay", "failed to dispatch surfaceChanged callbacks", tcb);
                    }
                } catch (Throwable t) {
                    android.util.Log.w("ZygiskThrottlerOverlay", "failed to update BBQ destination frame", t);
                }
                count++;
            } else if (child instanceof android.view.TextureView) {
                android.view.TextureView tv = (android.view.TextureView) child;
                if (enabled && scale > 0.05f && scale <= 1.0f) {
                    int w = tv.getWidth();
                    int h = tv.getHeight();
                    if (w <= 0 || h <= 0) {
                        android.util.DisplayMetrics dm = tv.getResources().getDisplayMetrics();
                        w = dm.widthPixels;
                        h = dm.heightPixels;
                    }
                    int targetW = (fixedWidth > 0) ? fixedWidth : (Math.max(2, (int)(w * scale)) & ~1);
                    int targetH = (fixedHeight > 0) ? fixedHeight : (Math.max(2, (int)(h * scale)) & ~1);
                    android.graphics.SurfaceTexture st = tv.getSurfaceTexture();
                    if (st != null) {
                        st.setDefaultBufferSize(targetW, targetH);
                        android.util.Log.i("ZygiskThrottlerOverlay", "TextureView setDefaultBufferSize(" + targetW + ", " + targetH + ")");
                    }
                }
                count++;
            } else if (child instanceof ViewGroup) {
                count += applyScaleToSurfaceViews((ViewGroup) child, enabled, scale, fixedWidth, fixedHeight);
            }
        }
        return count;
    }
}
