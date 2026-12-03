package throttler;

import android.app.Activity;
import android.graphics.Matrix;
import android.graphics.SurfaceTexture;
import android.os.Handler;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.MotionEvent;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.WeakHashMap;

public class ResolutionHook {
    private static final String TAG = "ZygiskThrottlerResolution";
    private static final Handler sHandler = new Handler(Looper.getMainLooper());

    private static final class ActivityTouchState {
        Window.Callback originalCallback;
        Window.Callback proxyCallback;
        final Matrix touchMatrix = new Matrix();
        int retryCount = 0;
        float scaleX = 1.0f;
        float scaleY = 1.0f;
        boolean enabled = false;
        boolean hasSurfaceTarget = false;
    }

    private static final WeakHashMap<Activity, ActivityTouchState> sTouchStates = new WeakHashMap<>();

    private static ActivityTouchState getOrCreateTouchState(Activity activity) {
        ActivityTouchState state = sTouchStates.get(activity);
        if (state == null) {
            state = new ActivityTouchState();
            sTouchStates.put(activity, state);
        }
        return state;
    }

    private static void installOrUpdateTouchHook(final Activity activity, final boolean enabled,
                                                 final boolean hasSurfaceTarget,
                                                 final float scaleX, final float scaleY) {
        if (activity == null || activity.getWindow() == null) return;

        final Window window = activity.getWindow();
        final Window.Callback current = window.getCallback();
        if (current == null) return;

        ActivityTouchState state = getOrCreateTouchState(activity);
        state.scaleX = scaleX;
        state.scaleY = scaleY;
        state.hasSurfaceTarget = hasSurfaceTarget;
        state.enabled = enabled && hasSurfaceTarget &&
                        ((scaleX > 0.05f && scaleX < 0.99f) || (scaleY > 0.05f && scaleY < 0.99f));

        if (Proxy.isProxyClass(current.getClass()) && current == state.proxyCallback) {
            return;
        }

        final ActivityTouchState capturedState = state;
        capturedState.originalCallback = current;
        capturedState.proxyCallback = (Window.Callback) Proxy.newProxyInstance(
            Window.Callback.class.getClassLoader(),
            new Class<?>[]{ Window.Callback.class },
            new InvocationHandler() {
                @Override
                public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
                    String name = method.getName();
                    if (capturedState.enabled && ("dispatchTouchEvent".equals(name) || "dispatchGenericMotionEvent".equals(name))) {
                        if (args != null && args.length > 0 && args[0] instanceof MotionEvent) {
                            MotionEvent ev = (MotionEvent) args[0];
                            capturedState.touchMatrix.setScale(capturedState.scaleX, capturedState.scaleY);
                            ev.transform(capturedState.touchMatrix);
                        }
                    }
                    try {
                        return method.invoke(capturedState.originalCallback, args);
                    } catch (InvocationTargetException e) {
                        Throwable cause = e.getTargetException();
                        throw (cause != null) ? cause : e;
                    }
                }
            }
        );
        window.setCallback(capturedState.proxyCallback);
        Log.i(TAG, "installed Window.Callback touch scaling proxy (scaleX=" + scaleX + ", scaleY=" + scaleY + ")");
    }

    public static void applyResolutionScale(final Activity activity, final boolean scaleSurfaces,
                                            final boolean scaleTouch, final float scale,
                                            final int fixedWidth, final int fixedHeight) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        sHandler.post(() -> {
            ActivityTouchState state = getOrCreateTouchState(activity);
            state.retryCount = 0;
            applyResolutionScaleOnMainThread(activity, state, scaleSurfaces, scaleTouch, scale, fixedWidth, fixedHeight);
        });
    }

    private static void applyResolutionScaleOnMainThread(final Activity activity, final ActivityTouchState state,
                                                         final boolean scaleSurfaces, final boolean scaleTouch,
                                                         final float scale, final int fixedWidth, final int fixedHeight) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        try {
            if (activity.getWindow() == null) {
                return;
            }
            ViewGroup decor = (ViewGroup) activity.getWindow().getDecorView();
            if (decor == null) {
                return;
            }

            float[] computedScale = new float[]{ scale, scale };
            long[] bestArea = new long[]{ 0L };
            int count = applyScaleToSurfaceViews(decor, scaleSurfaces, scaleTouch, scale, fixedWidth, fixedHeight, computedScale, bestArea);
            if (count > 0 || state.proxyCallback != null) {
                installOrUpdateTouchHook(activity, scaleTouch, count > 0, computedScale[0], computedScale[1]);
            }
            if (count > 0 || state.retryCount == 0 || state.retryCount == 10) {
                Log.i(TAG, "applyResolutionScale: found " + count + " target views (surfaces=" + scaleSurfaces + ", touch=" + scaleTouch + ", scaleX=" + computedScale[0] + ", scaleY=" + computedScale[1] + ", retry=" + state.retryCount + ")");
            }
            if (count == 0 && (scaleSurfaces || scaleTouch) && state.retryCount < 10) {
                state.retryCount++;
                sHandler.postDelayed(() -> applyResolutionScaleOnMainThread(activity, state, scaleSurfaces, scaleTouch, scale, fixedWidth, fixedHeight), 500);
            }
        } catch (Throwable t) {
            Log.w(TAG, "failed to apply resolution scale", t);
        }
    }

    private static void updateBestTouchScale(int w, int h, int targetW, int targetH, boolean isTouchScaling,
                                             float[] outScaleXY, long[] bestArea) {
        long area = (w > 0 && h > 0) ? (long) w * (long) h : 0L;
        if (area < bestArea[0]) {
            return;
        }
        bestArea[0] = area;
        if (isTouchScaling && w > 0 && h > 0) {
            outScaleXY[0] = (float) targetW / (float) w;
            outScaleXY[1] = (float) targetH / (float) h;
        } else {
            outScaleXY[0] = 1.0f;
            outScaleXY[1] = 1.0f;
        }
    }

    private static int applyScaleToSurfaceViews(ViewGroup group, boolean scaleSurfaces, boolean scaleTouch,
                                                float scale, int fixedWidth, int fixedHeight,
                                                float[] outScaleXY, long[] bestArea) {
        if (group == null) {
            return 0;
        }
        int count = 0;
        boolean hasFixed = (fixedWidth > 0 && fixedHeight > 0);
        boolean hasScale = ((scale > 0.05f && scale < 0.99f) || hasFixed);
        boolean isBufferScaling = scaleSurfaces && hasScale;
        boolean isTouchScaling = scaleTouch && hasScale;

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

                    int targetW = hasFixed ? fixedWidth : (Math.max(2, (int) (w * scale)) & ~1);
                    int targetH = hasFixed ? fixedHeight : (Math.max(2, (int) (h * scale)) & ~1);

                    if (isBufferScaling) {
                        sv.getHolder().setFixedSize(targetW, targetH);
                    } else {
                        sv.getHolder().setSizeFromLayout();
                    }

                    updateBestTouchScale(w, h, targetW, targetH, isTouchScaling, outScaleXY, bestArea);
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
                    int targetW = hasFixed ? fixedWidth : (Math.max(2, (int) (w * scale)) & ~1);
                    int targetH = hasFixed ? fixedHeight : (Math.max(2, (int) (h * scale)) & ~1);
                    SurfaceTexture st = tv.getSurfaceTexture();
                    if (st != null) {
                        if (isBufferScaling) {
                            st.setDefaultBufferSize(targetW, targetH);
                            Log.i(TAG, "TextureView setDefaultBufferSize(" + targetW + ", " + targetH + ")");
                        } else if (!scaleSurfaces) {
                            st.setDefaultBufferSize(w, h);
                        }
                        updateBestTouchScale(w, h, targetW, targetH, isTouchScaling, outScaleXY, bestArea);
                        count++;
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "failed to update TextureView resolution", t);
                }
            } else if (child instanceof ViewGroup) {
                count += applyScaleToSurfaceViews((ViewGroup) child, scaleSurfaces, scaleTouch, scale, fixedWidth, fixedHeight, outScaleXY, bestArea);
            }
        }
        return count;
    }
}
