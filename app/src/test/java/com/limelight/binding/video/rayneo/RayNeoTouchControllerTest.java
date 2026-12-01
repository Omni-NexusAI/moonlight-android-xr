package com.limelight.binding.video.rayneo;

import org.junit.Test;

import static org.junit.Assert.assertEquals;

public class RayNeoTouchControllerTest {

    @Test
    public void singleTapCommitsClickAfterDoubleTapWindow() {
        RayNeoTouchController c = new RayNeoTouchController();
        assertEquals(RayNeoTouchController.GestureAction.NONE,
                c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 640f, 240f, 1000L, 1000L, true));
        assertEquals(RayNeoTouchController.GestureAction.PENDING_SINGLE_TAP,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 645f, 242f, 1080L, 1000L, true));

        // Too early -> still pending
        assertEquals(RayNeoTouchController.GestureAction.NONE, c.onSingleTapTimeout(1200L));
        // Past 260 ms -> fires desktop click at gaze
        assertEquals(RayNeoTouchController.GestureAction.CLICK_AT_GAZE, c.onSingleTapTimeout(1350L));
    }

    @Test
    public void doubleTapTogglesWidthAndDistanceSwipeModes() {
        RayNeoTouchController c = new RayNeoTouchController();
        assertEquals(RayNeoTouchController.SwipeMode.WIDTH, c.getSwipeMode());

        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 600f, 200f, 1000L, 1000L, true);
        assertEquals(RayNeoTouchController.GestureAction.PENDING_SINGLE_TAP,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 600f, 200f, 1070L, 1000L, true));

        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 605f, 200f, 1200L, 1200L, true);
        assertEquals(RayNeoTouchController.GestureAction.TOGGLE_SWIPE_MODE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 605f, 200f, 1270L, 1200L, true));
        assertEquals(RayNeoTouchController.SwipeMode.DISTANCE, c.getSwipeMode());

        // Single-tap timeout must NOT fire a stray click after a double-tap
        assertEquals(RayNeoTouchController.GestureAction.NONE, c.onSingleTapTimeout(2000L));
    }

    @Test
    public void swipesAdjustWidthAndDistanceIndependently() {
        RayNeoTouchController c = new RayNeoTouchController();

        // Forward swipe in WIDTH mode -> WIDTH_INCREASE
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 300f, 240f, 1000L, 1000L, true);
        c.onEvent(RayNeoTouchController.ACTION_MOVE, 1, 600f, 240f, 1060L, 1000L, true);
        assertEquals(RayNeoTouchController.GestureAction.WIDTH_INCREASE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 900f, 245f, 1120L, 1000L, true));

        // Backward swipe in WIDTH mode -> WIDTH_DECREASE
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 900f, 240f, 2000L, 2000L, true);
        assertEquals(RayNeoTouchController.GestureAction.WIDTH_DECREASE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 400f, 240f, 2110L, 2000L, true));

        // Double tap -> DISTANCE mode
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 500f, 200f, 3000L, 3000L, true);
        c.onEvent(RayNeoTouchController.ACTION_UP, 1, 500f, 200f, 3060L, 3000L, true);
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 500f, 200f, 3180L, 3180L, true);
        c.onEvent(RayNeoTouchController.ACTION_UP, 1, 500f, 200f, 3240L, 3180L, true);
        assertEquals(RayNeoTouchController.SwipeMode.DISTANCE, c.getSwipeMode());

        // Forward/backward swipes in DISTANCE mode
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 300f, 240f, 4000L, 4000L, true);
        assertEquals(RayNeoTouchController.GestureAction.DISTANCE_INCREASE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 800f, 240f, 4120L, 4000L, true));
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 800f, 240f, 5000L, 5000L, true);
        assertEquals(RayNeoTouchController.GestureAction.DISTANCE_DECREASE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 300f, 240f, 5120L, 5000L, true));
    }

    @Test
    public void twoFingerTapTriggersRecenterAndLongPressIsIgnored() {
        RayNeoTouchController c = new RayNeoTouchController();

        // Two-finger tap -> RECENTER
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 600f, 240f, 1000L, 1000L, true);
        c.onEvent(RayNeoTouchController.ACTION_POINTER_DOWN, 2, 600f, 240f, 1020L, 1000L, true);
        assertEquals(RayNeoTouchController.GestureAction.RECENTER,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 610f, 245f, 1140L, 1000L, true));

        // Long press (>= 750 ms) is ignored because X3 Pro opens a system app at ~800 ms.
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 600f, 240f, 2000L, 2000L, true);
        assertEquals(RayNeoTouchController.GestureAction.NONE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 600f, 240f, 2850L, 2000L, true));

        // External mouse events (non-touchscreen) are ignored.
        c.onEvent(RayNeoTouchController.ACTION_DOWN, 1, 600f, 240f, 3000L, 3000L, false);
        assertEquals(RayNeoTouchController.GestureAction.NONE,
                c.onEvent(RayNeoTouchController.ACTION_UP, 1, 600f, 240f, 3060L, 3000L, false));
    }
}
