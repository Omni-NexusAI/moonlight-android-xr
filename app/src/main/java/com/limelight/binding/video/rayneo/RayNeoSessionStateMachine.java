package com.limelight.binding.video.rayneo;

/**
 * Pure JVM-testable lifecycle state machine for the RayNeo X3 Pro OpenXR session.
 *
 * Guarantees:
 *  - Never overlaps two native OpenXR runs.
 *  - Assigns a monotonic sessionEpoch and generation token to every start or focus-loss resume,
 *    so stale bind callbacks or stale session exits are ignored and every restarted session starts
 *    a fresh LOCAL coordinate system.
 *  - Distinguishes transient focus-loss pause (runtime sent STOPPING while unfocused and user did
 *    not request stop) from explicit stop or genuine session error.
 */
public final class RayNeoSessionStateMachine {

    public enum State {
        STOPPED,
        STARTING,
        RUNNING,
        PAUSED,
        STOPPING
    }

    public enum StopAction {
        NONE,
        STOPPED_IMMEDIATELY,
        CANCEL_ACTIVE
    }

    public enum BindOutcome {
        STALE,
        FAILED,
        CANCELLED,
        START_NATIVE
    }

    public enum EndOutcome {
        STALE,
        PAUSE_FOR_FOCUS,
        FINISH
    }

    private volatile State state = State.STOPPED;
    private int generation = 0;
    private int sessionEpoch = 0;
    private boolean nativeRunning = false;
    private boolean stopRequested = false;
    private boolean focusLostDuringRun = false;

    public State getState() {
        return state;
    }

    public int getGeneration() {
        return generation;
    }

    public int getSessionEpoch() {
        return sessionEpoch;
    }

    public boolean isNativeRunning() {
        return nativeRunning;
    }

    public boolean isStopRequested() {
        return stopRequested;
    }

    /**
     * Begins a fresh session (resume == false, from STOPPED) or resumes after focus-loss pause
     * (resume == true, from PAUSED). Returns the new generation token, or -1 if invalid state.
     */
    public int begin(boolean resume) {
        State expected = resume ? State.PAUSED : State.STOPPED;
        if (state != expected) {
            return -1;
        }
        generation++;
        sessionEpoch++;
        state = State.STARTING;
        stopRequested = false;
        focusLostDuringRun = false;
        nativeRunning = false;
        return generation;
    }

    public StopAction requestStop() {
        if (state == State.STOPPED) {
            return StopAction.NONE;
        }
        if (state == State.PAUSED) {
            state = State.STOPPED;
            stopRequested = false;
            nativeRunning = false;
            return StopAction.STOPPED_IMMEDIATELY;
        }
        stopRequested = true;
        return StopAction.CANCEL_ACTIVE;
    }

    public BindOutcome onBindComplete(int attemptGeneration, boolean success) {
        if (attemptGeneration != generation || state != State.STARTING) {
            return BindOutcome.STALE;
        }
        if (!success) {
            return BindOutcome.FAILED;
        }
        if (stopRequested) {
            return BindOutcome.CANCELLED;
        }
        return BindOutcome.START_NATIVE;
    }

    public void onNativeStarted(int attemptGeneration) {
        if (attemptGeneration != generation) {
            return;
        }
        nativeRunning = true;
        state = State.RUNNING;
    }

    /**
     * Records window focus changes. Returns true when a focus-paused session should resume now.
     */
    public boolean onFocusChanged(boolean hasFocus) {
        if (!hasFocus && nativeRunning) {
            focusLostDuringRun = true;
        }
        return hasFocus && state == State.PAUSED;
    }

    /**
     * Evaluates native session exit. Focus-loss pause happens ONLY when the runtime ended the
     * session cleanly via RUNTIME_STOPPING while focus was lost and no stop was requested.
     */
    public EndOutcome onNativeEnded(int attemptGeneration, String endReason, boolean cleanStatus) {
        if (attemptGeneration != generation || !nativeRunning) {
            return EndOutcome.STALE;
        }
        nativeRunning = false;
        boolean pausedByFocus = cleanStatus
                && "RUNTIME_STOPPING".equals(endReason)
                && focusLostDuringRun
                && !stopRequested;
        return pausedByFocus ? EndOutcome.PAUSE_FOR_FOCUS : EndOutcome.FINISH;
    }

    public void markStopping() {
        state = State.STOPPING;
    }

    public void markStopped() {
        state = State.STOPPED;
        nativeRunning = false;
        stopRequested = false;
    }

    public void markPaused() {
        state = State.PAUSED;
        nativeRunning = false;
    }
}
