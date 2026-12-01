package com.limelight.binding.video.rayneo;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.SurfaceTexture;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.preference.PreferenceManager;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

import com.limelight.LimeLog;
import com.limelight.binding.video.XrRenderer;
import com.limelight.preferences.PreferenceConfiguration;

import org.json.JSONObject;

import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Side-by-side Moonlight AR desktop renderer for RayNeo X3 Pro (Android 12, OpenXR runtime 1.1.7.9).
 *
 * Architecture:
 *  - Owns one detached SurfaceTexture + Surface handed to MediaCodec so decoded video frames survive
 *    transient focus-loss XR restarts cleanly.
 *  - Binds RayNeo's vendor runtime (FFalconXRClient) and loads RayNeo's libopenxr_loader.so before
 *    starting the native render thread (single owner of the EGL window surface, OES texture, and
 *    strictly serialized OpenXR projection frame loop).
 *  - Latches each new decoded frame ONCE per XR frame and renders both eyes from the same OES
 *    texture and SurfaceTexture transform matrix onto a world-fixed panel in LOCAL space.
 *  - Supports independent manual width, distance, recenter, gaze-aimed temple tap clicks, and
 *    honest tracking-loss / jump reporting. Native hand tracking stays OFF.
 *  - Releases XR, EGL, and vendor binding immediately on Activity.onPause() (no background service).
 */
public final class RayNeoXrRenderer implements SurfaceTexture.OnFrameAvailableListener {

    private static final String PREF_RAYNEO_WIDTH_M = "rayneo_panel_width_m";
    private static final String PREF_RAYNEO_DISTANCE_M = "rayneo_panel_distance_m";

    private static final float MIN_WIDTH_M = 0.35f;
    private static final float MAX_WIDTH_M = 3.00f;
    private static final float MIN_DISTANCE_M = 0.45f;
    private static final float MAX_DISTANCE_M = 4.00f;
    public static final float WIDTH_STEP_M = 0.10f;
    public static final float DISTANCE_STEP_M = 0.10f;

    private static final long BANNER_MS = 2500L;

    // Matches rayneoxr::TrackingStatus in rayneo_xr_geometry.h
    public static final int TRACKING_WARMING_UP = 0;
    public static final int TRACKING_OK = 1;
    public static final int TRACKING_DEGRADED_JUMP = 2;
    public static final int TRACKING_LOST = 3;

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService bindExecutor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "RayNeoXR-Bind");
        t.setDaemon(true);
        return t;
    });

    private final RayNeoSessionStateMachine stateMachine = new RayNeoSessionStateMachine();
    private final RayNeoTouchController touchController = new RayNeoTouchController();
    private final AtomicInteger pendingVideoFrames = new AtomicInteger(0);
    private final float[] latestGazeScratch = new float[4];

    private Activity activity;
    private Context appContext;
    private SurfaceView surfaceView;
    private SurfaceHolder surfaceHolder;
    private PreferenceConfiguration prefs;
    private XrRenderer.InputListener inputListener;

    private SurfaceTexture surfaceTexture;
    private Surface inputSurface;
    private boolean textureAttached = false;
    private boolean nativeLibraryLoaded = false;

    private RayNeoClientBridge activeBridge;
    private boolean serviceBound = false;
    private Thread renderThread;

    private volatile boolean stopping = false;
    private volatile boolean activityPaused = false;
    private volatile boolean started = false;
    private boolean resumeAfterStop = false;

    private volatile float panelWidthMeters = 0.90f;
    private volatile float panelDistanceMeters = 1.00f;
    private volatile int videoWidth = 1920;
    private volatile int videoHeight = 1080;
    private volatile int trackingStatus = TRACKING_WARMING_UP;

    // Captured gaze UV at the moment a single-tap completes, used if the tap is not a double-tap.
    private boolean pendingTapHasHit = false;
    private float pendingTapU = 0.5f;
    private float pendingTapV = 0.5f;

    private final Runnable singleTapTimeoutRunnable = new Runnable() {
        @Override
        public void run() {
            if (stopping || !started) {
                return;
            }
            RayNeoTouchController.GestureAction action =
                    touchController.onSingleTapTimeout(System.currentTimeMillis());
            if (action == RayNeoTouchController.GestureAction.CLICK_AT_GAZE) {
                dispatchPendingTapClick();
            }
        }
    };

    private static native void nativeCancel();
    private static native void nativeResetCancel();
    private static native void nativeSetPanelGeometry(float widthMeters, float distanceMeters);
    private static native void nativeRequestRecenter();
    private static native void nativeSetVideoSize(int width, int height);
    private static native void nativeSetGazeEnabled(boolean enabled);
    private static native void nativeSetHudStatus(String topOverlay, String bottomBanner, long bannerDurationMs);
    private static native void nativeGetLatestGaze(float[] out4);

    private native String nativeRunSession(Activity activity,
                                           Context appContext,
                                           Surface windowSurface,
                                           RayNeoXrRenderer callbackObj,
                                           int sessionEpoch,
                                           int videoWidth,
                                           int videoHeight,
                                           float initialWidthMeters,
                                           float initialDistanceMeters);

    public void setInputListener(XrRenderer.InputListener listener) {
        this.inputListener = listener;
    }

    public Surface getInputSurface() {
        return inputSurface;
    }

    public float getPanelWidthMeters() {
        return panelWidthMeters;
    }

    public float getPanelDistanceMeters() {
        return panelDistanceMeters;
    }

    public int getTrackingStatus() {
        return trackingStatus;
    }

    /**
     * Initializes the detached decoder SurfaceTexture and starts the RayNeo AR session on the
     * Activity's SurfaceView. Safe to call from Moonlight's decoder setup thread.
     */
    public boolean start(Activity activity,
                         SurfaceHolder renderTarget,
                         SurfaceView surfaceView,
                         int videoWidth,
                         int videoHeight,
                         PreferenceConfiguration prefs) {
        if (activity == null || renderTarget == null || renderTarget.getSurface() == null
                || !renderTarget.getSurface().isValid()) {
            LimeLog.severe("RayNeo XR start failed: invalid activity or display surface");
            return false;
        }
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) {
            LimeLog.severe("RayNeo XR requires Android 8.0+ (target X3 Pro Android 12)");
            return false;
        }

        this.activity = activity;
        this.appContext = activity.getApplicationContext();
        this.surfaceHolder = renderTarget;
        this.surfaceView = surfaceView;
        this.prefs = prefs;
        this.videoWidth = Math.max(1, videoWidth);
        this.videoHeight = Math.max(1, videoHeight);
        this.stopping = false;
        this.activityPaused = false;

        loadSavedPanelGeometry(prefs);

        // Create SurfaceTexture in detached mode so MediaCodec's Surface stays valid across
        // transient focus-loss OpenXR session restarts.
        this.surfaceTexture = new SurfaceTexture(false);
        this.surfaceTexture.setDefaultBufferSize(this.videoWidth, this.videoHeight);
        this.surfaceTexture.setOnFrameAvailableListener(this);
        this.inputSurface = new Surface(this.surfaceTexture);
        this.started = true;

        mainHandler.post(() -> beginSessionAttempt(false));
        LimeLog.info(String.format(Locale.ROOT,
                "RayNeo XR renderer initialized at %dx%d (width=%.2fm distance=%.2fm)",
                this.videoWidth, this.videoHeight, panelWidthMeters, panelDistanceMeters));
        return true;
    }

    private void loadSavedPanelGeometry(PreferenceConfiguration config) {
        SharedPreferences sp = PreferenceManager.getDefaultSharedPreferences(appContext);
        float defaultW = clamp(config != null ? (config.vrScreenSize / 10.0f) : 0.90f, MIN_WIDTH_M, MAX_WIDTH_M);
        float defaultD = clamp(config != null ? (config.vrDistance / 10.0f) : 1.00f, MIN_DISTANCE_M, MAX_DISTANCE_M);
        panelWidthMeters = clamp(sp.getFloat(PREF_RAYNEO_WIDTH_M, defaultW), MIN_WIDTH_M, MAX_WIDTH_M);
        panelDistanceMeters = clamp(sp.getFloat(PREF_RAYNEO_DISTANCE_M, defaultD), MIN_DISTANCE_M, MAX_DISTANCE_M);
    }

    private void savePanelGeometry() {
        if (appContext == null) return;
        SharedPreferences sp = PreferenceManager.getDefaultSharedPreferences(appContext);
        sp.edit()
                .putFloat(PREF_RAYNEO_WIDTH_M, panelWidthMeters)
                .putFloat(PREF_RAYNEO_DISTANCE_M, panelDistanceMeters)
                .apply();
    }

    @Override
    public void onFrameAvailable(SurfaceTexture st) {
        if (!stopping) {
            pendingVideoFrames.incrementAndGet();
        }
    }

    // ---- Activity lifecycle forwarding ----

    public void onWindowFocusChanged(final boolean hasFocus) {
        mainHandler.post(() -> {
            if (stopping || activityPaused) {
                return;
            }
            boolean shouldResume = stateMachine.onFocusChanged(hasFocus);
            if (serviceBound && stateMachine.isNativeRunning() && activeBridge != null) {
                activeBridge.setWindowFocus(hasFocus);
            }
            if (shouldResume && hasValidDisplaySurface()) {
                beginSessionAttempt(true);
            }
        });
    }

    /**
     * Releases XR, EGL, and vendor runtime binding immediately on pause so nothing keeps drawing
     * or holds SLAM/tracking resources while the glasses sleep or another app is foregrounded.
     */
    public void onActivityPause() {
        activityPaused = true;
        resumeAfterStop = false;
        mainHandler.removeCallbacks(singleTapTimeoutRunnable);
        touchController.reset();
        mainHandler.post(this::stopActiveSessionAsync);
    }

    public void onActivityResume() {
        activityPaused = false;
        mainHandler.post(() -> {
            if (stopping || !started || !hasValidDisplaySurface()) {
                return;
            }
            RayNeoSessionStateMachine.State state = stateMachine.getState();
            if (state == RayNeoSessionStateMachine.State.STOPPED) {
                resumeAfterStop = false;
                beginSessionAttempt(false);
            } else if (state == RayNeoSessionStateMachine.State.PAUSED) {
                resumeAfterStop = false;
                beginSessionAttempt(true);
            } else {
                resumeAfterStop = true;
            }
        });
    }

    // ---- Manual panel controls (width, distance, recenter) ----

    public void adjustWidth(float deltaMeters) {
        panelWidthMeters = clamp(panelWidthMeters + deltaMeters, MIN_WIDTH_M, MAX_WIDTH_M);
        savePanelGeometry();
        pushGeometryAndBanner(null);
    }

    public void adjustDistance(float deltaMeters) {
        panelDistanceMeters = clamp(panelDistanceMeters + deltaMeters, MIN_DISTANCE_M, MAX_DISTANCE_M);
        savePanelGeometry();
        pushGeometryAndBanner(null);
    }

    public void requestRecenter() {
        if (nativeLibraryLoaded) {
            nativeRequestRecenter();
        }
        pushGeometryAndBanner("RECENTERED");
    }

    public void setOverlayText(String text) {
        if (!nativeLibraryLoaded) {
            return;
        }
        String sanitized = text == null ? "" : text.replace('\n', ' ').trim();
        nativeSetHudStatus(sanitized, null, 0);
    }

    private void pushGeometryAndBanner(String prefix) {
        if (!nativeLibraryLoaded) {
            return;
        }
        nativeSetPanelGeometry(panelWidthMeters, panelDistanceMeters);
        String modeTag = touchController.getSwipeMode() == RayNeoTouchController.SwipeMode.WIDTH
                ? "WIDTH" : "DIST";
        String banner = (prefix != null ? prefix + "  " : "")
                + String.format(Locale.ROOT, "W %.2fM  D %.2fM  [%s]",
                panelWidthMeters, panelDistanceMeters, modeTag);
        nativeSetHudStatus(null, banner, BANNER_MS);
    }

    /**
     * Handles temple touchpad MotionEvents without intercepting external mouse/keyboard/gamepad.
     * Returns true if the event was consumed by the temple touchpad controller.
     */
    public boolean onTouchEvent(MotionEvent event) {
        if (event == null || stopping || !started) {
            return false;
        }
        boolean isTouchscreen = (event.getSource() & InputDevice.SOURCE_TOUCHSCREEN) == InputDevice.SOURCE_TOUCHSCREEN;
        if (!isTouchscreen) {
            return false;
        }

        int action = event.getActionMasked();
        RayNeoTouchController.GestureAction gesture = touchController.onEvent(
                action,
                event.getPointerCount(),
                event.getX(),
                event.getY(),
                event.getEventTime(),
                event.getDownTime(),
                true);

        switch (gesture) {
            case PENDING_SINGLE_TAP:
                captureCurrentGazeForTap();
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                mainHandler.postDelayed(singleTapTimeoutRunnable, RayNeoTouchController.DOUBLE_TAP_WINDOW_MS);
                return true;

            case TOGGLE_SWIPE_MODE:
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                pushGeometryAndBanner("SWIPE");
                return true;

            case RECENTER:
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                requestRecenter();
                return true;

            case WIDTH_INCREASE:
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                adjustWidth(+WIDTH_STEP_M);
                return true;

            case WIDTH_DECREASE:
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                adjustWidth(-WIDTH_STEP_M);
                return true;

            case DISTANCE_INCREASE:
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                adjustDistance(+DISTANCE_STEP_M);
                return true;

            case DISTANCE_DECREASE:
                mainHandler.removeCallbacks(singleTapTimeoutRunnable);
                adjustDistance(-DISTANCE_STEP_M);
                return true;

            case CLICK_AT_GAZE:
                captureCurrentGazeForTap();
                dispatchPendingTapClick();
                return true;

            case NONE:
            default:
                // Consume temple touchscreen events while AR desktop is active so they do not
                // also inject stray Android trackpad moves underneath.
                return true;
        }
    }

    private void captureCurrentGazeForTap() {
        pendingTapHasHit = false;
        if (!nativeLibraryLoaded) {
            return;
        }
        nativeGetLatestGaze(latestGazeScratch);
        int status = Math.round(latestGazeScratch[3]);
        if (latestGazeScratch[0] > 0.5f && (status == TRACKING_OK || status == TRACKING_DEGRADED_JUMP)) {
            pendingTapHasHit = true;
            pendingTapU = latestGazeScratch[1];
            pendingTapV = latestGazeScratch[2];
        }
    }

    private void dispatchPendingTapClick() {
        XrRenderer.InputListener listener = inputListener;
        if (listener == null) {
            return;
        }
        if (pendingTapHasHit) {
            listener.onVrPointerMove(pendingTapU, pendingTapV);
            listener.onVrButton(0, true);
            listener.onVrButton(0, false);
        } else if (trackingStatus == TRACKING_WARMING_UP || trackingStatus == TRACKING_LOST) {
            requestRecenter();
        }
    }

    // ---- Session start / stop / teardown ----

    private boolean hasValidDisplaySurface() {
        return surfaceHolder != null
                && surfaceHolder.getSurface() != null
                && surfaceHolder.getSurface().isValid();
    }

    private void beginSessionAttempt(boolean resume) {
        if (stopping || activityPaused || activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        if (!hasValidDisplaySurface()) {
            LimeLog.warning("RayNeo XR: display surface not valid yet");
            return;
        }

        RayNeoClientBridge.AcquireResult acquired = RayNeoClientBridge.acquire();
        if (acquired.bridge == null) {
            LimeLog.severe("RayNeo XR unavailable: " + acquired.error);
            return;
        }
        RayNeoClientBridge bridge = acquired.bridge;
        if (!bridge.initAndroid(activity)) {
            LimeLog.severe("RayNeo XR initAndroid failed");
            return;
        }

        int generation = stateMachine.begin(resume);
        if (generation < 0) {
            bridge.uninitAndroid();
            return;
        }

        activeBridge = bridge;
        serviceBound = false;
        trackingStatus = TRACKING_WARMING_UP;

        bindExecutor.execute(() -> {
            boolean ok = bridge.bindService();
            mainHandler.post(() -> onVendorBindComplete(generation, bridge, ok));
        });
    }

    private void onVendorBindComplete(int generation, RayNeoClientBridge bridge, boolean ok) {
        RayNeoSessionStateMachine.BindOutcome outcome = stateMachine.onBindComplete(generation, ok);
        if (outcome == RayNeoSessionStateMachine.BindOutcome.STALE) {
            return;
        }
        if (outcome == RayNeoSessionStateMachine.BindOutcome.FAILED) {
            LimeLog.severe("RayNeo XR bindService failed");
            releaseSessionResources(bridge, false);
            stateMachine.markStopped();
            return;
        }
        serviceBound = true;
        if (outcome == RayNeoSessionStateMachine.BindOutcome.CANCELLED || stopping || activityPaused) {
            releaseSessionResources(bridge, true);
            stateMachine.markStopped();
            return;
        }
        if (!hasValidDisplaySurface()) {
            releaseSessionResources(bridge, true);
            stateMachine.markStopped();
            return;
        }

        Surface displaySurface = surfaceHolder.getSurface();
        int sw = surfaceView != null && surfaceView.getWidth() > 0 ? surfaceView.getWidth() : 1280;
        int sh = surfaceView != null && surfaceView.getHeight() > 0 ? surfaceView.getHeight() : 480;

        try {
            bridge.setWindowFocus(activity.hasWindowFocus());
            bridge.setSurface(displaySurface, sw, sh);
            String sdkVer = RayNeoClientBridge.querySdkVersion(activity);
            String rtVer = RayNeoClientBridge.queryRuntimeVersion(activity);
            LimeLog.info("RayNeo XR bound: sdk=" + sdkVer + " runtime=" + rtVer + " surface=" + sw + "x" + sh);

            // Load RayNeo's vendor OpenXR loader BEFORE our native renderer resolves symbols.
            System.loadLibrary("openxr_loader");
            System.loadLibrary("rayneo-xr-renderer");
            nativeLibraryLoaded = true;
        } catch (Throwable t) {
            LimeLog.severe("RayNeo XR loader init failed: " + t);
            releaseSessionResources(bridge, true);
            stateMachine.markStopped();
            return;
        }

        nativeResetCancel();
        nativeSetVideoSize(videoWidth, videoHeight);
        nativeSetPanelGeometry(panelWidthMeters, panelDistanceMeters);
        nativeSetGazeEnabled(prefs == null || prefs.vrGaze);

        final int epoch = stateMachine.getSessionEpoch();
        stateMachine.onNativeStarted(generation);
        if (stateMachine.isStopRequested() || stopping || activityPaused) {
            nativeCancel();
        }

        Thread t = new Thread(() -> {
            String json = nativeRunSession(
                    activity,
                    appContext,
                    displaySurface,
                    RayNeoXrRenderer.this,
                    epoch,
                    videoWidth,
                    videoHeight,
                    panelWidthMeters,
                    panelDistanceMeters);
            mainHandler.post(() -> onNativeSessionFinished(generation, bridge, json));
        }, "Video - RayNeo XR");
        renderThread = t;
        t.start();
    }

    private void onNativeSessionFinished(int generation, RayNeoClientBridge bridge, String json) {
        String endReason = "UNKNOWN";
        boolean clean = false;
        try {
            JSONObject root = new JSONObject(json);
            endReason = root.optString("endReason", "UNKNOWN");
            clean = "COMPLETED".equals(root.optString("status", ""));
        } catch (Throwable ignored) {
        }

        RayNeoSessionStateMachine.EndOutcome outcome = stateMachine.onNativeEnded(generation, endReason, clean);
        if (outcome == RayNeoSessionStateMachine.EndOutcome.STALE) {
            return;
        }
        stateMachine.markStopping();
        releaseSessionResources(bridge, true);
        if (outcome == RayNeoSessionStateMachine.EndOutcome.PAUSE_FOR_FOCUS && !stopping && !activityPaused) {
            stateMachine.markPaused();
            LimeLog.info("RayNeo XR paused on focus loss; waiting for focus return");
            if (activity != null && activity.hasWindowFocus() && hasValidDisplaySurface()) {
                beginSessionAttempt(true);
            }
        } else {
            stateMachine.markStopped();
            LimeLog.info("RayNeo XR session stopped: " + endReason);
            if (resumeAfterStop && !stopping && !activityPaused && hasValidDisplaySurface()) {
                resumeAfterStop = false;
                beginSessionAttempt(false);
            }
        }
    }

    private void releaseSessionResources(RayNeoClientBridge bridge, boolean wasBound) {
        if (bridge != null) {
            if (wasBound) {
                bridge.unbindService();
            }
            bridge.uninitAndroid();
        }
        serviceBound = false;
        activeBridge = null;
        trackingStatus = TRACKING_WARMING_UP;
    }

    private void stopActiveSessionAsync() {
        RayNeoSessionStateMachine.StopAction action = stateMachine.requestStop();
        if (action == RayNeoSessionStateMachine.StopAction.CANCEL_ACTIVE && nativeLibraryLoaded) {
            nativeCancel();
        }
    }

    /**
     * Stops rendering and releases XR/EGL/vendor resources before the display surface goes away.
     * Leaves the MediaCodec-facing SurfaceTexture and Surface alive until cleanup().
     */
    public void prepareForStop() {
        stopping = true;
        mainHandler.removeCallbacks(singleTapTimeoutRunnable);
        touchController.reset();

        if (nativeLibraryLoaded) {
            nativeCancel();
        }
        mainHandler.post(this::stopActiveSessionAsync);

        Thread t = renderThread;
        if (t != null && t != Thread.currentThread()) {
            try {
                t.join(2500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            if (t.isAlive()) {
                LimeLog.warning("RayNeo XR render thread did not stop in time");
            }
        }
        renderThread = null;
    }

    /**
     * Releases the MediaCodec-facing Surface and SurfaceTexture. Call ONLY after MediaCodec is released.
     */
    public void cleanup() {
        started = false;
        mainHandler.removeCallbacks(singleTapTimeoutRunnable);
        if (inputSurface != null) {
            inputSurface.release();
            inputSurface = null;
        }
        if (surfaceTexture != null) {
            surfaceTexture.release();
            surfaceTexture = null;
        }
        bindExecutor.shutdownNow();
    }

    // ---- Callbacks invoked from native render thread ----

    @SuppressWarnings("unused")
    private void onNativeGlReady(int oesTexId) {
        if (surfaceTexture != null && !textureAttached) {
            surfaceTexture.attachToGLContext(oesTexId);
            textureAttached = true;
            // Force a latch on the first frame if a decoded frame already arrived while detached.
            pendingVideoFrames.incrementAndGet();
        }
    }

    @SuppressWarnings("unused")
    private void onNativeGlRelease() {
        if (surfaceTexture != null && textureAttached) {
            try {
                surfaceTexture.detachFromGLContext();
            } catch (RuntimeException e) {
                LimeLog.warning("RayNeo XR detachFromGLContext failed: " + e);
            }
            textureAttached = false;
        }
    }

    @SuppressWarnings("unused")
    private void onNativeSessionCreated() {
        RayNeoClientBridge bridge = activeBridge;
        Activity act = activity;
        if (bridge != null && act != null) {
            bridge.setWindowFocus(act.hasWindowFocus());
        }
    }

    /**
     * Called ONCE per OpenXR frame on the render thread before left/right eyes draw.
     * Latches any newly decoded MediaCodec frame and outputs its 4x4 SurfaceTexture transform matrix.
     */
    @SuppressWarnings("unused")
    private boolean onNativeLatchVideoFrame(float[] outTexMatrix) {
        if (!textureAttached || surfaceTexture == null) {
            return false;
        }
        if (pendingVideoFrames.getAndSet(0) > 0) {
            try {
                surfaceTexture.updateTexImage();
                surfaceTexture.getTransformMatrix(outTexMatrix);
                return true;
            } catch (RuntimeException e) {
                LimeLog.warning("RayNeo XR updateTexImage failed: " + e);
                return false;
            }
        }
        return false;
    }

    @SuppressWarnings("unused")
    private void onNativeGazeUpdate(boolean hit, float u, float v) {
        XrRenderer.InputListener listener = inputListener;
        if (hit && listener != null) {
            listener.onVrPointerMove(u, v);
        }
    }

    @SuppressWarnings("unused")
    private void onNativeTrackingStatus(int status, int jumpCount, float jumpDistanceMeters) {
        trackingStatus = status;
        if (status == TRACKING_DEGRADED_JUMP) {
            LimeLog.warning(String.format(Locale.ROOT,
                    "RayNeo XR tracking discontinuity #%d (%.2fm); world pose held until recenter",
                    jumpCount, jumpDistanceMeters));
        } else if (status == TRACKING_LOST) {
            LimeLog.warning("RayNeo XR tracking lost; suppressing stale desktop panel until recovery");
        } else if (status == TRACKING_OK) {
            LimeLog.info("RayNeo XR tracking usable");
        }
    }

    private static float clamp(float v, float min, float max) {
        return Math.max(min, Math.min(max, v));
    }
}
