package com.limelight.binding.video.rayneo;

import android.app.Activity;
import android.content.Context;
import android.view.Surface;

import com.limelight.LimeLog;

import java.lang.reflect.Field;
import java.lang.reflect.Method;

/**
 * Runtime binding to RayNeo OpenXR ARDK 1.1.2 (RayNeoSDK-client.aar + RayNeoOpenXRLoader.aar).
 *
 * Calls the exact verified sequence documented by rayneo-x3-spatial-sdk for X3 Pro runtime 1.1.7.9:
 *   FxrApi.Get() -> FFalconXRClient.initAndroid(activity) -> bindService()
 *   -> setWindowFocus(hasFocus) -> setSurface(surface, w, h) -> System.loadLibrary("openxr_loader")
 * and reverses cleanly via unbindService() -> uninitAndroid().
 *
 * Reflection keeps the rayneo flavor's Java sources and host tests verifiable before proprietary
 * vendor AARs are placed in vendor/rayneo-sdk-1.1.2/, while app/build.gradle strictly enforces the
 * verified vendor AAR checksums before assembling any RayNeo APK.
 */
public final class RayNeoClientBridge {

    private static final String FXR_API_CLASS = "com.rayneo.xr.sdk.FxrApi";
    private static final String CLIENT_CLASS = "com.rayneo.xr.client.FFalconXRClient";
    private static final String LOCAL_LOADER_CLASS = "com.rayneo.xr.client.LocalLoader";

    private final Object client;
    private final Method mInitAndroid;
    private final Method mUninitAndroid;
    private final Method mBindService;
    private final Method mUnbindService;
    private final Method mSetWindowFocus;
    private final Method mSetSurface;

    private RayNeoClientBridge(Object client,
                               Method mInitAndroid,
                               Method mUninitAndroid,
                               Method mBindService,
                               Method mUnbindService,
                               Method mSetWindowFocus,
                               Method mSetSurface) {
        this.client = client;
        this.mInitAndroid = mInitAndroid;
        this.mUninitAndroid = mUninitAndroid;
        this.mBindService = mBindService;
        this.mUnbindService = mUnbindService;
        this.mSetWindowFocus = mSetWindowFocus;
        this.mSetSurface = mSetSurface;
    }

    public static final class AcquireResult {
        public final RayNeoClientBridge bridge;
        public final String error;

        private AcquireResult(RayNeoClientBridge bridge, String error) {
            this.bridge = bridge;
            this.error = error;
        }

        public static AcquireResult ok(RayNeoClientBridge bridge) {
            return new AcquireResult(bridge, null);
        }

        public static AcquireResult fail(String error) {
            return new AcquireResult(null, error);
        }
    }

    public static AcquireResult acquire() {
        try {
            Class<?> fxrApiClass = Class.forName(FXR_API_CLASS);
            Class<?> clientClass = Class.forName(CLIENT_CLASS);
            Method getMethod = fxrApiClass.getMethod("Get");
            Object instance = getMethod.invoke(null);
            if (instance == null || !clientClass.isInstance(instance)) {
                return AcquireResult.fail("FxrApi.Get returned null or unexpected type");
            }
            Method initAndroid = clientClass.getMethod("initAndroid", Activity.class);
            Method uninitAndroid = clientClass.getMethod("uninitAndroid");
            Method bindService = clientClass.getMethod("bindService");
            Method unbindService = clientClass.getMethod("unbindService");
            Method setWindowFocus = clientClass.getMethod("setWindowFocus", boolean.class);
            Method setSurface = clientClass.getMethod("setSurface", Surface.class, int.class, int.class);
            return AcquireResult.ok(new RayNeoClientBridge(
                    instance, initAndroid, uninitAndroid, bindService, unbindService, setWindowFocus, setSurface));
        } catch (ClassNotFoundException e) {
            return AcquireResult.fail("RayNeoSDK-client.aar missing: " + e.getMessage());
        } catch (Throwable t) {
            return AcquireResult.fail("FxrApi.Get failed: " + t.getClass().getSimpleName() + ": " + t.getMessage());
        }
    }

    public boolean initAndroid(Activity activity) {
        try {
            Object ret = mInitAndroid.invoke(client, activity);
            return ret instanceof Boolean && (Boolean) ret;
        } catch (Throwable t) {
            LimeLog.warning("RayNeo initAndroid failed: " + t);
            return false;
        }
    }

    public boolean bindService() {
        try {
            Object ret = mBindService.invoke(client);
            return ret instanceof Boolean && (Boolean) ret;
        } catch (Throwable t) {
            LimeLog.warning("RayNeo bindService failed: " + t);
            return false;
        }
    }

    public void setWindowFocus(boolean hasFocus) {
        try {
            mSetWindowFocus.invoke(client, hasFocus);
        } catch (Throwable t) {
            LimeLog.warning("RayNeo setWindowFocus failed: " + t);
        }
    }

    public void setSurface(Surface surface, int width, int height) {
        try {
            mSetSurface.invoke(client, surface, width, height);
        } catch (Throwable t) {
            LimeLog.warning("RayNeo setSurface failed: " + t);
        }
    }

    public void unbindService() {
        try {
            mUnbindService.invoke(client);
        } catch (Throwable t) {
            LimeLog.warning("RayNeo unbindService failed: " + t);
        }
    }

    public void uninitAndroid() {
        try {
            mUninitAndroid.invoke(client);
        } catch (Throwable t) {
            LimeLog.warning("RayNeo uninitAndroid failed: " + t);
        }
    }

    public static String querySdkVersion(Context context) {
        return queryLocalLoaderVersion(context, "Version");
    }

    public static String queryRuntimeVersion(Context context) {
        return queryLocalLoaderVersion(context, "runtimeVersion");
    }

    private static String queryLocalLoaderVersion(Context context, String methodName) {
        try {
            Class<?> loaderClass = Class.forName(LOCAL_LOADER_CLASS);
            Method m = loaderClass.getMethod(methodName, Context.class);
            Object info = m.invoke(null, context);
            if (info == null) return "null";
            try {
                Field versionField = info.getClass().getField("version");
                Object v = versionField.get(info);
                return v != null ? v.toString() : "null";
            } catch (NoSuchFieldException ignored) {
                return info.toString();
            }
        } catch (Throwable t) {
            return "unavailable";
        }
    }
}
