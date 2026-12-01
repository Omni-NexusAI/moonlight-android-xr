package com.limelight.binding.video.rayneo;

/**
 * Pure JVM-testable gesture recognizer for the RayNeo X3 Pro temple touchpad.
 *
 * Device observations (runtime 1.1.7.9):
 *  - Temple touchpad arrives as touchscreen MotionEvents (1280x480, x increases toward the eye).
 *  - Single tap: DOWN+UP in ~60-90 ms with near-zero movement.
 *  - Swipe forward/back: |dx| runs strongly across x in ~100-130 ms.
 *  - Double tap: two taps ~200 ms apart.
 *  - Two-finger tap: ACTION_POINTER_DOWN with 2 pointers.
 *  - Holding >= ~800 ms opens a RayNeo system app; long presses are therefore ignored here.
 *
 * Mapping:
 *  - Single tap (after 260 ms double-tap window): CLICK_AT_GAZE
 *  - Double tap: TOGGLE_SWIPE_MODE (WIDTH <-> DISTANCE)
 *  - Two-finger tap: RECENTER
 *  - Swipe forward (dx > 0): WIDTH_INCREASE or DISTANCE_INCREASE
 *  - Swipe back (dx < 0): WIDTH_DECREASE or DISTANCE_DECREASE
 *  - Non-touchscreen sources (Bluetooth mouse/trackball/gamepad) are never consumed.
 */
public final class RayNeoTouchController {

    public static final int ACTION_DOWN = 0;
    public static final int ACTION_UP = 1;
    public static final int ACTION_MOVE = 2;
    public static final int ACTION_CANCEL = 3;
    public static final int ACTION_POINTER_DOWN = 5;

    public static final long TAP_MAX_DURATION_MS = 300L;
    public static final long TWO_FINGER_TAP_MAX_DURATION_MS = 450L;
    public static final long SWIPE_MAX_DURATION_MS = 500L;
    public static final long LONG_PRESS_GUARD_MS = 750L;
    public static final long DOUBLE_TAP_WINDOW_MS = 260L;

    public static final float TAP_MAX_MOVE_PX = 60.0f;
    public static final float SWIPE_MIN_DX_PX = 120.0f;

    public enum SwipeMode {
        WIDTH,
        DISTANCE
    }

    public enum GestureAction {
        NONE,
        PENDING_SINGLE_TAP,
        CLICK_AT_GAZE,
        TOGGLE_SWIPE_MODE,
        RECENTER,
        WIDTH_INCREASE,
        WIDTH_DECREASE,
        DISTANCE_INCREASE,
        DISTANCE_DECREASE
    }

    private SwipeMode swipeMode = SwipeMode.WIDTH;
    private boolean trackingGesture = false;
    private float downX = 0.0f;
    private float downY = 0.0f;
    private float maxAbsDx = 0.0f;
    private float maxAbsDy = 0.0f;
    private long gestureDownMs = 0L;
    private int maxPointers = 0;

    private boolean hasPendingSingleTap = false;
    private long pendingTapUpMs = 0L;

    public SwipeMode getSwipeMode() {
        return swipeMode;
    }

    public boolean hasPendingSingleTap() {
        return hasPendingSingleTap;
    }

    public void reset() {
        trackingGesture = false;
        maxPointers = 0;
        hasPendingSingleTap = false;
        pendingTapUpMs = 0L;
    }

    /**
     * Feeds one pointer event. Returns GestureAction.NONE if ignored or still in progress.
     */
    public GestureAction onEvent(int actionMasked,
                                 int pointerCount,
                                 float x,
                                 float y,
                                 long eventTimeMs,
                                 long downTimeMs,
                                 boolean isTouchscreenSource) {
        if (!isTouchscreenSource) {
            return GestureAction.NONE;
        }

        switch (actionMasked) {
            case ACTION_DOWN:
                trackingGesture = true;
                downX = x;
                downY = y;
                maxAbsDx = 0.0f;
                maxAbsDy = 0.0f;
                gestureDownMs = downTimeMs > 0 ? downTimeMs : eventTimeMs;
                maxPointers = Math.max(1, pointerCount);
                return GestureAction.NONE;

            case ACTION_POINTER_DOWN:
                if (trackingGesture) {
                    maxPointers = Math.max(maxPointers, pointerCount);
                }
                return GestureAction.NONE;

            case ACTION_MOVE:
                if (trackingGesture) {
                    maxAbsDx = Math.max(maxAbsDx, Math.abs(x - downX));
                    maxAbsDy = Math.max(maxAbsDy, Math.abs(y - downY));
                }
                return GestureAction.NONE;

            case ACTION_CANCEL:
                trackingGesture = false;
                maxPointers = 0;
                return GestureAction.NONE;

            case ACTION_UP:
                if (!trackingGesture) {
                    return GestureAction.NONE;
                }
                trackingGesture = false;
                long durationMs = Math.max(0L, eventTimeMs - gestureDownMs);
                float dx = x - downX;
                float dy = y - downY;
                float totalDx = Math.max(maxAbsDx, Math.abs(dx));
                float totalDy = Math.max(maxAbsDy, Math.abs(dy));

                // Never bind long press: X3 Pro triggers system app at ~800 ms.
                if (durationMs >= LONG_PRESS_GUARD_MS) {
                    hasPendingSingleTap = false;
                    return GestureAction.NONE;
                }

                // Two-finger tap -> immediate Recenter.
                if (maxPointers >= 2) {
                    hasPendingSingleTap = false;
                    if (durationMs <= TWO_FINGER_TAP_MAX_DURATION_MS && totalDx < SWIPE_MIN_DX_PX) {
                        return GestureAction.RECENTER;
                    }
                    return GestureAction.NONE;
                }

                // Single-finger horizontal swipe -> adjust width or distance independently.
                if (durationMs <= SWIPE_MAX_DURATION_MS
                        && Math.abs(dx) >= SWIPE_MIN_DX_PX
                        && Math.abs(dx) > Math.abs(dy) * 1.3f) {
                    hasPendingSingleTap = false;
                    boolean forward = dx > 0.0f;
                    if (swipeMode == SwipeMode.WIDTH) {
                        return forward ? GestureAction.WIDTH_INCREASE : GestureAction.WIDTH_DECREASE;
                    } else {
                        return forward ? GestureAction.DISTANCE_INCREASE : GestureAction.DISTANCE_DECREASE;
                    }
                }

                // Single-finger tap vs double-tap.
                if (durationMs <= TAP_MAX_DURATION_MS
                        && totalDx <= TAP_MAX_MOVE_PX
                        && totalDy <= TAP_MAX_MOVE_PX) {
                    if (hasPendingSingleTap && (eventTimeMs - pendingTapUpMs) <= DOUBLE_TAP_WINDOW_MS) {
                        hasPendingSingleTap = false;
                        swipeMode = (swipeMode == SwipeMode.WIDTH) ? SwipeMode.DISTANCE : SwipeMode.WIDTH;
                        return GestureAction.TOGGLE_SWIPE_MODE;
                    }
                    hasPendingSingleTap = true;
                    pendingTapUpMs = eventTimeMs;
                    return GestureAction.PENDING_SINGLE_TAP;
                }

                return GestureAction.NONE;

            default:
                return GestureAction.NONE;
        }
    }

    /**
     * Call after DOUBLE_TAP_WINDOW_MS elapses without a second tap to commit the single-tap click.
     */
    public GestureAction onSingleTapTimeout(long nowMs) {
        if (hasPendingSingleTap && (nowMs - pendingTapUpMs) >= DOUBLE_TAP_WINDOW_MS) {
            hasPendingSingleTap = false;
            return GestureAction.CLICK_AT_GAZE;
        }
        return GestureAction.NONE;
    }
}
