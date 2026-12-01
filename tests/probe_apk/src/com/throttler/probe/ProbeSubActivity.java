package com.throttler.probe;

import android.app.Activity;
import android.app.Application;
import android.os.Bundle;
import android.util.Log;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

public class ProbeSubActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "ThrottlerProbeSub";

    static {
        System.loadLibrary("probe");
    }

    private volatile boolean running = false;
    private Thread worker;

    private static native void nativeRenderLoopStep(Surface surface, boolean firstFrame);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG, "PROBE_SUB_START: process=" + Application.getProcessName());
        SurfaceView sv = new SurfaceView(this);
        sv.getHolder().addCallback(this);
        setContentView(sv);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        final Surface surface = holder.getSurface();
        running = true;
        worker = new Thread(() -> {
            boolean first = true;
            while (running) {
                nativeRenderLoopStep(surface, first);
                first = false;
            }
        }, "ProbeSubRenderThread");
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
