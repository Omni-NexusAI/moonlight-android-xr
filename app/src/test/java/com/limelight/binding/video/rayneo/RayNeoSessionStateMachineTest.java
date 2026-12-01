package com.limelight.binding.video.rayneo;

import org.junit.Test;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class RayNeoSessionStateMachineTest {

    @Test
    public void normalStartRunAndUserStopLifecycle() {
        RayNeoSessionStateMachine sm = new RayNeoSessionStateMachine();
        assertEquals(RayNeoSessionStateMachine.State.STOPPED, sm.getState());

        int gen1 = sm.begin(false);
        assertTrue(gen1 > 0);
        assertEquals(1, sm.getSessionEpoch());
        assertEquals(RayNeoSessionStateMachine.State.STARTING, sm.getState());

        assertEquals(RayNeoSessionStateMachine.BindOutcome.START_NATIVE, sm.onBindComplete(gen1, true));
        sm.onNativeStarted(gen1);
        assertEquals(RayNeoSessionStateMachine.State.RUNNING, sm.getState());
        assertTrue(sm.isNativeRunning());

        assertEquals(RayNeoSessionStateMachine.StopAction.CANCEL_ACTIVE, sm.requestStop());
        assertEquals(RayNeoSessionStateMachine.EndOutcome.FINISH,
                sm.onNativeEnded(gen1, "STOPPING_AFTER_EXIT_REQUEST", true));
        sm.markStopping();
        sm.markStopped();
        assertEquals(RayNeoSessionStateMachine.State.STOPPED, sm.getState());
        assertFalse(sm.isNativeRunning());
    }

    @Test
    public void focusLossPausesAndFocusReturnStartsFreshSessionEpoch() {
        RayNeoSessionStateMachine sm = new RayNeoSessionStateMachine();
        int gen1 = sm.begin(false);
        assertEquals(1, sm.getSessionEpoch());
        assertEquals(RayNeoSessionStateMachine.BindOutcome.START_NATIVE, sm.onBindComplete(gen1, true));
        sm.onNativeStarted(gen1);

        // Losing window focus causes runtime 1.1.7.9 to send RUNTIME_STOPPING.
        assertFalse(sm.onFocusChanged(false));
        assertEquals(RayNeoSessionStateMachine.EndOutcome.PAUSE_FOR_FOCUS,
                sm.onNativeEnded(gen1, "RUNTIME_STOPPING", true));
        sm.markStopping();
        sm.markPaused();
        assertEquals(RayNeoSessionStateMachine.State.PAUSED, sm.getState());

        // Returning focus triggers a resume in a NEW sessionEpoch (new LOCAL space).
        assertTrue(sm.onFocusChanged(true));
        int gen2 = sm.begin(true);
        assertTrue(gen2 > gen1);
        assertEquals(2, sm.getSessionEpoch());
        assertEquals(RayNeoSessionStateMachine.State.STARTING, sm.getState());

        // Stale callbacks from gen1 must be ignored.
        assertEquals(RayNeoSessionStateMachine.BindOutcome.STALE, sm.onBindComplete(gen1, true));
        assertEquals(RayNeoSessionStateMachine.EndOutcome.STALE, sm.onNativeEnded(gen1, "RUNTIME_STOPPING", true));
    }

    @Test
    public void stopWhilePausedTransitionsImmediatelyToStopped() {
        RayNeoSessionStateMachine sm = new RayNeoSessionStateMachine();
        int gen1 = sm.begin(false);
        sm.onBindComplete(gen1, true);
        sm.onNativeStarted(gen1);
        sm.onFocusChanged(false);
        sm.onNativeEnded(gen1, "RUNTIME_STOPPING", true);
        sm.markPaused();

        assertEquals(RayNeoSessionStateMachine.StopAction.STOPPED_IMMEDIATELY, sm.requestStop());
        assertEquals(RayNeoSessionStateMachine.State.STOPPED, sm.getState());
    }

    @Test
    public void stopDuringBindCancelsBeforeStartingNative() {
        RayNeoSessionStateMachine sm = new RayNeoSessionStateMachine();
        int gen1 = sm.begin(false);
        assertEquals(RayNeoSessionStateMachine.StopAction.CANCEL_ACTIVE, sm.requestStop());
        assertEquals(RayNeoSessionStateMachine.BindOutcome.CANCELLED, sm.onBindComplete(gen1, true));
    }
}
