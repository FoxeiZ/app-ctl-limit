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
import java.lang.ref.WeakReference;

public class FpsOverlay {
    private static final String VIEW_TAG = "zygisk_throttler_fps_overlay";
    private static final Handler sHandler = new Handler(Looper.getMainLooper());
    private static WeakReference<TextView> sTextViewRef = null;

    private static int sAlignment = 0;
    private static int sFontSizeSp = 13;
    private static int sTextColor = 0xFF00E676;
    private static int sBgColor = 0x99000000;
    private static int sBorderColor = 0xFF00E676;
    private static int sBorderWidthPx = 3;
    private static int sShadowColor = 0x80000000;
    private static int sOffsetX = 0;
    private static int sOffsetY = 0;

    private static TextView getCurrentTextView() {
        return (sTextViewRef != null) ? sTextViewRef.get() : null;
    }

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
        sHandler.post(() -> {
            try {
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

                TextView tv = getCurrentTextView();
                if (tv == null && activity.getWindow() != null) {
                    ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
                    if (decor != null) {
                        tv = decor.findViewWithTag(VIEW_TAG);
                        if (tv != null) {
                            sTextViewRef = new WeakReference<>(tv);
                        }
                    }
                }
                if (tv != null) {
                    applyStyle(tv, activity);
                    tv.setLayoutParams(createLayoutParams(activity));
                }
            } catch (Throwable ignored) {}
        });
    }

    public static void updateText(final Activity activity, final String text) {
        if (activity == null || text == null) return;

        sHandler.post(() -> {
            try {
                ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
                TextView tv = getCurrentTextView();
                if (tv == null || tv.getParent() != decor) {
                    TextView existing = decor.findViewWithTag(VIEW_TAG);
                    if (existing != null) {
                        tv = existing;
                    } else {
                        tv = new TextView(activity);
                        tv.setTag(VIEW_TAG);
                        decor.addView(tv, createLayoutParams(activity));
                    }
                    sTextViewRef = new WeakReference<>(tv);
                    applyStyle(tv, activity);
                }

                tv.setText(text);
                tv.setVisibility(View.VISIBLE);
            } catch (Throwable ignored) {}
        });
    }

    public static void hide(final Activity activity) {
        if (activity == null) return;

        sHandler.post(() -> {
            try {
                TextView tv = getCurrentTextView();
                if (tv == null && activity.getWindow() != null) {
                    ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
                    if (decor != null) {
                        tv = decor.findViewWithTag(VIEW_TAG);
                    }
                }
                if (tv != null) {
                    tv.setVisibility(View.GONE);
                }
            } catch (Throwable ignored) {}
        });
    }
}
