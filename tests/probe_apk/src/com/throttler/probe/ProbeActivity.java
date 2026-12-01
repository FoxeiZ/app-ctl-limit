package com.throttler.probe;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

public class ProbeActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "ThrottlerProbe";

    static {
        System.loadLibrary("probe");
    }

    private volatile boolean running = false;
    private Thread worker;
    private String mode = "gles";

    private static native void nativeRunGlesProbe(Surface surface, int pboBugMode);
    private static native void nativeRunVulkanProbe(Surface surface);
    private static native void nativeRenderLoopStep(Surface surface, boolean firstFrame);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        String m = getIntent() != null ? getIntent().getStringExtra("mode") : null;
        if (m != null && !m.isEmpty()) {
            mode = m;
        }
        Log.i(TAG, "PROBE_BUILD: MODEL=" + Build.MODEL + " MANUFACTURER=" + Build.MANUFACTURER + " MODE=" + mode);

        SurfaceView sv = new SurfaceView(this);
        sv.getHolder().addCallback(this);
        setContentView(sv);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        final Surface surface = holder.getSurface();
        running = true;
        worker = new Thread(() -> {
            if ("vulkan".equals(mode)) {
                nativeRunVulkanProbe(surface);
            } else if ("pbo_bug".equals(mode)) {
                nativeRunGlesProbe(surface, 1);
            } else {
                nativeRunGlesProbe(surface, 0);
                boolean first = true;
                while (running) {
                    nativeRenderLoopStep(surface, first);
                    first = false;
                }
            }
        }, "ProbeRenderThread");
        worker.start();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        running = false;
        if (worker != null) {
            try {
                worker.join(1000);
            } catch (InterruptedException ignored) {
            }
            worker = null;
        }
    }
}
