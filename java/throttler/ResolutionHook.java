package throttler;

import android.app.Activity;
import android.graphics.Matrix;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.os.Handler;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.MotionEvent;
import android.view.SurfaceControl;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;

public class ResolutionHook {
    private static final String TAG = "ZygiskThrottlerResolution";
    private static final Handler sHandler = new Handler(Looper.getMainLooper());
    private static int sScaleRetryCount = 0;

    private static Window.Callback sOriginalCallback = null;
    private static Object sProxyCallback = null;
    private static volatile float sCurrentScale = 1.0f;
    private static volatile boolean sTouchScalingEnabled = false;

    private static void installTouchHook(final Activity activity, final boolean enabled, final float scale) {
        if (activity == null || activity.getWindow() == null) return;
        sCurrentScale = scale;
        sTouchScalingEnabled = enabled && scale > 0.05f && scale < 0.99f;

        final Window window = activity.getWindow();
        final Window.Callback current = window.getCallback();
        if (current == null) return;

        if (Proxy.isProxyClass(current.getClass()) && current == sProxyCallback) {
            return;
        }

        sOriginalCallback = current;
        sProxyCallback = Proxy.newProxyInstance(
            Window.Callback.class.getClassLoader(),
            new Class<?>[]{ Window.Callback.class },
            new InvocationHandler() {
                @Override
                public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
                    String name = method.getName();
                    if (sTouchScalingEnabled && ("dispatchTouchEvent".equals(name) || "dispatchGenericMotionEvent".equals(name))) {
                        if (args != null && args.length > 0 && args[0] instanceof MotionEvent) {
                            MotionEvent ev = (MotionEvent) args[0];
                            Matrix m = new Matrix();
                            m.setScale(sCurrentScale, sCurrentScale);
                            ev.transform(m);
                        }
                    }
                    return method.invoke(sOriginalCallback, args);
                }
            }
        );
        window.setCallback((Window.Callback) sProxyCallback);
        Log.i(TAG, "installed Window.Callback touch scaling proxy (scale=" + scale + ")");
    }

    public static void applyResolutionScale(final Activity activity, final boolean enabled, final float scale, final int fixedWidth, final int fixedHeight) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        sScaleRetryCount = 0;
        applyResolutionScaleInternal(activity, enabled, scale, fixedWidth, fixedHeight);
    }

    public static void reset(final Activity activity) {
        applyResolutionScale(activity, false, 1.0f, 0, 0);
    }

    private static void applyResolutionScaleInternal(final Activity activity, final boolean enabled, final float scale, final int fixedWidth, final int fixedHeight) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        sHandler.post(() -> {
            try {
                if (activity.getWindow() == null) {
                    return;
                }
                installTouchHook(activity, enabled, scale);
                ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
                if (decor == null) {
                    return;
                }

                int count = applyScaleToSurfaceViews(decor, enabled, scale, fixedWidth, fixedHeight);
                Log.i(TAG, "applyResolutionScale: found " + count + " target views (enabled=" + enabled + ", scale=" + scale + ", retry=" + sScaleRetryCount + ")");
                if (count == 0 && enabled && sScaleRetryCount < 10) {
                    sScaleRetryCount++;
                    sHandler.postDelayed(() -> applyResolutionScaleInternal(activity, enabled, scale, fixedWidth, fixedHeight), 500);
                }
            } catch (Throwable t) {
                Log.w(TAG, "failed to apply resolution scale", t);
            }
        });
    }

    private static int applyScaleToSurfaceViews(ViewGroup group, boolean enabled, float scale, int fixedWidth, int fixedHeight) {
        if (group == null) {
            return 0;
        }
        int count = 0;
        boolean isScaling = enabled && ((scale > 0.05f && scale < 0.99f) || (fixedWidth > 0 && fixedHeight > 0));

        for (int i = 0; i < group.getChildCount(); i++) {
            View child = group.getChildAt(i);
            if (child instanceof SurfaceView) {
                SurfaceView sv = (SurfaceView) child;
                try {
                    int w = sv.getWidth();
                    int h = sv.getHeight();
                    if (w <= 0 || h <= 0) {
                        DisplayMetrics dm = sv.getResources().getDisplayMetrics();
                        w = dm.widthPixels;
                        h = dm.heightPixels;
                    }

                    int targetW = (fixedWidth > 0) ? fixedWidth : (Math.max(2, (int) (w * scale)) & ~1);
                    int targetH = (fixedHeight > 0) ? fixedHeight : (Math.max(2, (int) (h * scale)) & ~1);
                    if (!isScaling) {
                        targetW = w;
                        targetH = h;
                    }

                    if (isScaling) {
                        sv.getHolder().setFixedSize(targetW, targetH);
                    } else {
                        sv.getHolder().setSizeFromLayout();
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "failed to update SurfaceView resolution", t);
                }
                count++;
            } else if (child instanceof TextureView) {
                TextureView tv = (TextureView) child;
                try {
                    int w = tv.getWidth();
                    int h = tv.getHeight();
                    if (w <= 0 || h <= 0) {
                        DisplayMetrics dm = tv.getResources().getDisplayMetrics();
                        w = dm.widthPixels;
                        h = dm.heightPixels;
                    }
                    int targetW = isScaling ? ((fixedWidth > 0) ? fixedWidth : (Math.max(2, (int) (w * scale)) & ~1)) : w;
                    int targetH = isScaling ? ((fixedHeight > 0) ? fixedHeight : (Math.max(2, (int) (h * scale)) & ~1)) : h;
                    SurfaceTexture st = tv.getSurfaceTexture();
                    if (st != null) {
                        st.setDefaultBufferSize(targetW, targetH);
                        Log.i(TAG, "TextureView setDefaultBufferSize(" + targetW + ", " + targetH + ")");
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "failed to update TextureView resolution", t);
                }
                count++;
            } else if (child instanceof ViewGroup) {
                count += applyScaleToSurfaceViews((ViewGroup) child, enabled, scale, fixedWidth, fixedHeight);
            }
        }
        return count;
    }
}