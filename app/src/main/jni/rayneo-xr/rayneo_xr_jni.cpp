// Native OpenXR + OpenGL ES 3.0 renderer for Moonlight on RayNeo X3 Pro (runtime 1.1.7.9).
//
// Single owner of:
//  - EGL window surface (attached to the Activity's SurfaceView so runtime 1.1.7.9 presents
//    via eglSwapBuffers inside xrEndFrame) and GLES 3.0 context,
//  - External OES texture (GL_TEXTURE_EXTERNAL_OES) latched ONCE per XR frame from
//    MediaCodec's SurfaceTexture and sampled identically for both eyes,
//  - OpenXR instance/session/spaces/swapchains and strictly serialized frame loop,
//  - Per-session TrackingGate + WorldPanelState (world-fixed panel in LOCAL space).

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "rayneo_xr_geometry.h"
#include "rayneo_xr_hud.h"
#include "rayneo_xr_instance.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr const char* kTag = "MoonlightRayNeoXR";
constexpr float kNearZ = 0.05f;
constexpr float kFarZ = 100.0f;

std::atomic<bool> gCancelRequested{false};
std::mutex gSessionMutex;

struct ControlState {
    float widthMeters = 0.90f;
    float distanceMeters = 1.00f;
    int32_t videoWidth = 1920;
    int32_t videoHeight = 1080;
    bool recenterRequested = false;
    bool gazeEnabled = true;
    std::string topOverlay;
    std::string bottomBanner;
    int64_t bottomBannerUntilNs = 0;

    // Latest gaze hit published by the render thread for temple-tap clicks
    bool lastGazeHit = false;
    float lastGazeU = 0.5f;
    float lastGazeV = 0.5f;
    int32_t lastTrackingStatus = static_cast<int32_t>(rayneoxr::TrackingStatus::WARMING_UP);
    int32_t lastJumpCount = 0;
};

std::mutex gControlMutex;
ControlState gControl;

int64_t monotonicNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

std::string jsonEscape(const std::string& in) {
    std::string out = "\"";
    for (char c : in) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::string javaString(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    if (!chars) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(s, chars);
    return out;
}

// Video quad shaders (GLES 3.0 + OES external image).
// SurfaceTexture.getTransformMatrix() maps GL bottom-left (0,0)->top-right (1,1)
// onto the decoded video buffer (handling vertical flip and crop).
const char* kVideoVertexShader =
    "#version 300 es\n"
    "layout(location = 0) in vec2 aPos;\n"
    "layout(location = 1) in vec2 aUv;\n"
    "uniform mat4 uMvp;\n"
    "uniform mat4 uTexMatrix;\n"
    "out vec2 vTexCoord;\n"
    "out vec2 vPanelUv;\n"
    "void main() {\n"
    "    gl_Position = uMvp * vec4(aPos, 0.0, 1.0);\n"
    "    vTexCoord = (uTexMatrix * vec4(aUv, 0.0, 1.0)).xy;\n"
    "    vPanelUv = vec2(aUv.x, 1.0 - aUv.y);\n"
    "}\n";

const char* kVideoFragmentShader =
    "#version 300 es\n"
    "#extension GL_OES_EGL_image_external_essl3 : require\n"
    "precision highp float;\n"
    "in vec2 vTexCoord;\n"
    "in vec2 vPanelUv;\n"
    "uniform samplerExternalOES uVideoTex;\n"
    "uniform float uSwapchainIsSrgb;\n"
    "uniform float uShowReticle;\n"
    "uniform vec2 uReticleUv;\n"
    "uniform float uAspect;\n"
    "uniform float uDegradedBorder;\n"
    "out vec4 outColor;\n"
    "vec3 srgbToLinear(vec3 c) {\n"
    "    vec3 lo = c / 12.92;\n"
    "    vec3 hi = pow((c + vec3(0.055)) / 1.055, vec3(2.4));\n"
    "    return mix(lo, hi, step(vec3(0.04045), c));\n"
    "}\n"
    "void main() {\n"
    "    vec3 rgb = texture(uVideoTex, vTexCoord).rgb;\n"
    "    if (uSwapchainIsSrgb > 0.5) {\n"
    "        rgb = srgbToLinear(clamp(rgb, 0.0, 1.0));\n"
    "    }\n"
    "    if (uDegradedBorder > 0.5) {\n"
    "        float edgeX = min(vPanelUv.x, 1.0 - vPanelUv.x);\n"
    "        float edgeY = min(vPanelUv.y, 1.0 - vPanelUv.y) * uAspect;\n"
    "        if (min(edgeX, edgeY) < 0.006) {\n"
    "            rgb = mix(rgb, vec3(0.95, 0.55, 0.05), 0.85);\n"
    "        }\n"
    "    }\n"
    "    if (uShowReticle > 0.5) {\n"
    "        vec2 d = vPanelUv - uReticleUv;\n"
    "        d.y *= uAspect;\n"
    "        float dist = length(d);\n"
    "        if (dist < 0.008) {\n"
    "            rgb = vec3(1.0, 1.0, 1.0);\n"
    "        } else if (dist < 0.012) {\n"
    "            rgb = vec3(0.05, 0.05, 0.05);\n"
    "        }\n"
    "    }\n"
    "    outColor = vec4(rgb, 1.0);\n"
    "}\n";

class RayNeoGlesContext {
public:
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    ANativeWindow* window = nullptr;

    std::array<GLuint, 2> fbo{};
    GLuint depthRb = 0;
    uint32_t depthW = 0;
    uint32_t depthH = 0;

    GLuint videoOesTex = 0;
    GLuint videoProgram = 0;
    GLuint quadVbo = 0;
    GLint locMvp = -1;
    GLint locTexMatrix = -1;
    GLint locVideoTex = -1;
    GLint locSwapchainIsSrgb = -1;
    GLint locShowReticle = -1;
    GLint locReticleUv = -1;
    GLint locAspect = -1;
    GLint locDegradedBorder = -1;

    std::string failure;
    std::string glVersion;
    std::string surfaceDesc = "NONE";

    bool create(int glesMinor, ANativeWindow* targetWindow) {
        window = targetWindow;
        if (!window) return fail("NoWindowSurface");

        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display == EGL_NO_DISPLAY) return fail("eglGetDisplay");
        if (eglInitialize(display, nullptr, nullptr) != EGL_TRUE) return fail("eglInitialize");
        initialized_ = true;

        if (eglBindAPI(EGL_OPENGL_ES_API) != EGL_TRUE) return fail("eglBindAPI");

        const EGLint cfgAttribs[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE
        };
        EGLint numConfigs = 0;
        if (eglChooseConfig(display, cfgAttribs, &config, 1, &numConfigs) != EGL_TRUE || numConfigs < 1) {
            return fail("eglChooseConfig");
        }

        surface = eglCreateWindowSurface(display, config, window, nullptr);
        if (surface == EGL_NO_SURFACE) return fail("eglCreateWindowSurface");

        EGLint w = 0, h = 0;
        eglQuerySurface(display, surface, EGL_WIDTH, &w);
        eglQuerySurface(display, surface, EGL_HEIGHT, &h);
        surfaceDesc = "WINDOW " + std::to_string(w) + "x" + std::to_string(h);

        const EGLint ctxAttribs[] = {
            EGL_CONTEXT_MAJOR_VERSION_KHR, 3,
            EGL_CONTEXT_MINOR_VERSION_KHR, std::max(0, glesMinor),
            EGL_NONE
        };
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttribs);
        if (context == EGL_NO_CONTEXT) return fail("eglCreateContext");

        if (eglMakeCurrent(display, surface, surface, context) != EGL_TRUE) {
            return fail("eglMakeCurrent");
        }

        GLint maj = 0, min = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &maj);
        glGetIntegerv(GL_MINOR_VERSION, &min);
        glVersion = std::to_string(maj) + "." + std::to_string(min);

        glGenFramebuffers(2, fbo.data());
        glGenRenderbuffers(1, &depthRb);

        glGenTextures(1, &videoOesTex);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, videoOesTex);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

        if (!buildVideoPipeline()) {
            return false;
        }
        return glGetError() == GL_NO_ERROR ? true : fail("glInitError");
    }

    bool beginEye(unsigned eye, GLuint swapchainTex, uint32_t width, uint32_t height) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[eye]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, swapchainTex, 0);
        if (depthW != width || depthH != height) {
            glBindRenderbuffer(GL_RENDERBUFFER, depthRb);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, GLsizei(width), GLsizei(height));
            glBindRenderbuffer(GL_RENDERBUFFER, 0);
            depthW = width;
            depthH = height;
        }
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            return false;
        }

        glViewport(0, 0, GLsizei(width), GLsizei(height));
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        // Additive optical display: black is transparent.
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClearDepthf(1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        return true;
    }

    void drawVideoQuad(const rayneoxr::Mat4& mvp,
                       const float texMatrix[16],
                       bool swapchainIsSrgb,
                       bool showReticle,
                       float reticleU,
                       float reticleV,
                       float aspect,
                       bool degradedBorder) {
        glUseProgram(videoProgram);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glDisable(GL_BLEND);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);

        glUniformMatrix4fv(locMvp, 1, GL_FALSE, mvp.m.data());
        glUniformMatrix4fv(locTexMatrix, 1, GL_FALSE, texMatrix);
        glUniform1i(locVideoTex, 0);
        glUniform1f(locSwapchainIsSrgb, swapchainIsSrgb ? 1.0f : 0.0f);
        glUniform1f(locShowReticle, showReticle ? 1.0f : 0.0f);
        glUniform2f(locReticleUv, reticleU, reticleV);
        glUniform1f(locAspect, aspect);
        glUniform1f(locDegradedBorder, degradedBorder ? 1.0f : 0.0f);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, videoOesTex);

        glBindBuffer(GL_ARRAY_BUFFER, quadVbo);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(0));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void*>(2 * sizeof(float)));

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        glDisable(GL_CULL_FACE);
        glDisable(GL_DEPTH_TEST);
        glUseProgram(0);
    }

    bool endEye(const std::vector<rayneoxr::HudRect>& hudRects, bool warningColor) {
        if (!hudRects.empty()) {
            glDisable(GL_DEPTH_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glEnable(GL_SCISSOR_TEST);
            if (warningColor) {
                glClearColor(0.95f, 0.65f, 0.10f, 1.0f);
            } else {
                glClearColor(0.85f, 0.90f, 0.95f, 1.0f);
            }
            for (const auto& r : hudRects) {
                glScissor(r.x, r.y, r.w, r.h);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glDisable(GL_SCISSOR_TEST);
        }

        for (unsigned i = 0; i < 2; ++i) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFlush();
        return glGetError() == GL_NO_ERROR;
    }

    void destroyGlObjects() {
        if (!initialized_ || context == EGL_NO_CONTEXT || eglGetCurrentContext() != context) {
            return;
        }
        if (quadVbo) glDeleteBuffers(1, &quadVbo);
        if (videoProgram) glDeleteProgram(videoProgram);
        if (videoOesTex) glDeleteTextures(1, &videoOesTex);
        if (fbo[0] || fbo[1]) glDeleteFramebuffers(2, fbo.data());
        if (depthRb) glDeleteRenderbuffers(1, &depthRb);
        quadVbo = 0;
        videoProgram = 0;
        videoOesTex = 0;
        fbo = {};
        depthRb = 0;
    }

    void destroy() {
        if (initialized_) {
            destroyGlObjects();
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            eglTerminate(display);
            eglReleaseThread();
            initialized_ = false;
            display = EGL_NO_DISPLAY;
            context = EGL_NO_CONTEXT;
            surface = EGL_NO_SURFACE;
        }
        if (window) {
            ANativeWindow_release(window);
            window = nullptr;
        }
    }

private:
    bool initialized_ = false;

    bool fail(const char* what) {
        failure = std::string(what) + ":" + std::to_string(eglGetError());
        return false;
    }

    GLuint compileShader(GLenum type, const char* src) {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512] = {};
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Shader compile failed: %s", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    bool buildVideoPipeline() {
        GLuint vs = compileShader(GL_VERTEX_SHADER, kVideoVertexShader);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, kVideoFragmentShader);
        if (!vs || !fs) {
            if (vs) glDeleteShader(vs);
            if (fs) glDeleteShader(fs);
            return fail("ShaderCompile");
        }
        videoProgram = glCreateProgram();
        glAttachShader(videoProgram, vs);
        glAttachShader(videoProgram, fs);
        glLinkProgram(videoProgram);
        glDeleteShader(vs);
        glDeleteShader(fs);

        GLint linked = 0;
        glGetProgramiv(videoProgram, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[512] = {};
            glGetProgramInfoLog(videoProgram, sizeof(log), nullptr, log);
            __android_log_print(ANDROID_LOG_ERROR, kTag, "Program link failed: %s", log);
            glDeleteProgram(videoProgram);
            videoProgram = 0;
            return fail("ProgramLink");
        }

        locMvp = glGetUniformLocation(videoProgram, "uMvp");
        locTexMatrix = glGetUniformLocation(videoProgram, "uTexMatrix");
        locVideoTex = glGetUniformLocation(videoProgram, "uVideoTex");
        locSwapchainIsSrgb = glGetUniformLocation(videoProgram, "uSwapchainIsSrgb");
        locShowReticle = glGetUniformLocation(videoProgram, "uShowReticle");
        locReticleUv = glGetUniformLocation(videoProgram, "uReticleUv");
        locAspect = glGetUniformLocation(videoProgram, "uAspect");
        locDegradedBorder = glGetUniformLocation(videoProgram, "uDegradedBorder");

        // Triangle strip in panel local space (z = 0, CCW front face toward +Z):
        // BL(-0.5,-0.5) uv(0,0), BR(+0.5,-0.5) uv(1,0), TL(-0.5,+0.5) uv(0,1), TR(+0.5,+0.5) uv(1,1)
        static const float kQuadVerts[16] = {
            -0.5f, -0.5f, 0.0f, 0.0f,
             0.5f, -0.5f, 1.0f, 0.0f,
            -0.5f,  0.5f, 0.0f, 1.0f,
             0.5f,  0.5f, 1.0f, 1.0f,
        };
        glGenBuffers(1, &quadVbo);
        glBindBuffer(GL_ARRAY_BUFFER, quadVbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadVerts), kQuadVerts, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        return true;
    }
};

struct JavaBridge {
    JNIEnv* env = nullptr;
    jobject callbackObj = nullptr;
    jmethodID onGlReady = nullptr;
    jmethodID onGlRelease = nullptr;
    jmethodID onSessionCreated = nullptr;
    jmethodID onLatchVideoFrame = nullptr;
    jmethodID onGazeUpdate = nullptr;
    jmethodID onTrackingState = nullptr;
    jfloatArray texMatrixArray = nullptr;

    bool init(JNIEnv* e, jobject cb) {
        env = e;
        callbackObj = cb;
        if (!cb) return false;
        jclass cls = env->GetObjectClass(cb);
        onGlReady = env->GetMethodID(cls, "onNativeGlReady", "(I)V");
        onGlRelease = env->GetMethodID(cls, "onNativeGlRelease", "()V");
        onSessionCreated = env->GetMethodID(cls, "onNativeSessionCreated", "()V");
        onLatchVideoFrame = env->GetMethodID(cls, "onNativeLatchVideoFrame", "([F)Z");
        onGazeUpdate = env->GetMethodID(cls, "onNativeGazeUpdate", "(ZFF)V");
        onTrackingState = env->GetMethodID(cls, "onNativeTrackingStatus", "(IIF)V");
        env->DeleteLocalRef(cls);
        if (!onGlReady || !onGlRelease || !onSessionCreated || !onLatchVideoFrame ||
            !onGazeUpdate || !onTrackingState) {
            env->ExceptionClear();
            return false;
        }
        jfloatArray arr = env->NewFloatArray(16);
        if (!arr) return false;
        texMatrixArray = static_cast<jfloatArray>(env->NewGlobalRef(arr));
        env->DeleteLocalRef(arr);
        return texMatrixArray != nullptr;
    }

    void clearException() {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
    }

    void release() {
        if (texMatrixArray) {
            env->DeleteGlobalRef(texMatrixArray);
            texMatrixArray = nullptr;
        }
    }
};

template <typename Fn>
bool lookupProc(PFN_xrGetInstanceProcAddr getProc, XrInstance instance, const char* name, Fn& out) {
    PFN_xrVoidFunction fn = nullptr;
    const XrResult r = getProc(instance, name, &fn);
    if (r != XR_SUCCESS || !fn) return false;
    out = reinterpret_cast<Fn>(fn);
    return true;
}

std::string runRayNeoSession(JNIEnv* env,
                             jobject activity,
                             jobject appContext,
                             jobject windowSurface,
                             jobject callbackObj,
                             int32_t sessionEpoch,
                             int32_t videoWidth,
                             int32_t videoHeight,
                             float initialWidthMeters,
                             float initialDistanceMeters) {
    std::lock_guard<std::mutex> sessionLock(gSessionMutex);

    JavaBridge java;
    if (!java.init(env, callbackObj)) {
        return "{\"status\":\"ERROR\",\"failure\":\"JavaCallbacksMissing\",\"endReason\":\"SETUP_FAILURE\"}";
    }

    void* loaderLib = dlopen("libopenxr_loader.so", RTLD_NOW | RTLD_NOLOAD);
    rayneoxr::LoaderFunctions loaderFns;
    if (loaderLib) {
        loaderFns.getInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(loaderLib, "xrGetInstanceProcAddr"));
        loaderFns.enumerateExtensions = reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(dlsym(loaderLib, "xrEnumerateInstanceExtensionProperties"));
        loaderFns.createInstance = reinterpret_cast<PFN_xrCreateInstance>(dlsym(loaderLib, "xrCreateInstance"));
        loaderFns.destroyInstance = reinterpret_cast<PFN_xrDestroyInstance>(dlsym(loaderLib, "xrDestroyInstance"));
        loaderFns.getInstanceProperties = reinterpret_cast<PFN_xrGetInstanceProperties>(dlsym(loaderLib, "xrGetInstanceProperties"));
        loaderFns.getSystem = reinterpret_cast<PFN_xrGetSystem>(dlsym(loaderLib, "xrGetSystem"));
        loaderFns.getSystemProperties = reinterpret_cast<PFN_xrGetSystemProperties>(dlsym(loaderLib, "xrGetSystemProperties"));
        loaderFns.enumerateViewConfigurationViews = reinterpret_cast<PFN_xrEnumerateViewConfigurationViews>(dlsym(loaderLib, "xrEnumerateViewConfigurationViews"));
        loaderFns.enumerateEnvironmentBlendModes = reinterpret_cast<PFN_xrEnumerateEnvironmentBlendModes>(dlsym(loaderLib, "xrEnumerateEnvironmentBlendModes"));
    }
    if (!loaderLib || !loaderFns.complete()) {
        java.release();
        return "{\"status\":\"ERROR\",\"failure\":\"VendorLoaderNotLoaded\",\"endReason\":\"LOADER_MISSING\"}";
    }

    JavaVM* vm = nullptr;
    env->GetJavaVM(&vm);
    jobject activityRef = env->NewGlobalRef(activity);
    jobject contextRef = env->NewGlobalRef(appContext);

    rayneoxr::RayNeoInstanceBootstrap bootstrap(loaderFns, {vm, contextRef, activityRef}, "MoonlightRayNeo");
    std::string failure;
    std::string endReason = "SETUP_FAILURE";
    uint32_t framesEnded = 0;
    int64_t swapchainFormat = 0;
    int32_t jumpCount = 0;
    bool stoppingObserved = false;
    bool exitRequested = false;

    if (!bootstrap.create()) {
        failure = bootstrap.info().failure + ":" + std::to_string(int(bootstrap.info().lastError));
    } else {
        const XrInstance instance = bootstrap.instance();
        const PFN_xrGetInstanceProcAddr getProc = bootstrap.getInstanceProcAddr();
        const uint32_t viewW = bootstrap.info().viewWidth;
        const uint32_t viewH = bootstrap.info().viewHeight;
        const XrEnvironmentBlendMode blendMode = bootstrap.info().blendMode;

        PFN_xrGetOpenGLESGraphicsRequirementsKHR getGlesReqs = nullptr;
        PFN_xrCreateSession createSession = nullptr;
        PFN_xrDestroySession destroySession = nullptr;
        PFN_xrPollEvent pollEvent = nullptr;
        PFN_xrBeginSession beginSession = nullptr;
        PFN_xrEndSession endSession = nullptr;
        PFN_xrRequestExitSession requestExitSession = nullptr;
        PFN_xrCreateReferenceSpace createRefSpace = nullptr;
        PFN_xrDestroySpace destroySpace = nullptr;
        PFN_xrEnumerateSwapchainFormats enumFormats = nullptr;
        PFN_xrCreateSwapchain createSwapchain = nullptr;
        PFN_xrDestroySwapchain destroySwapchain = nullptr;
        PFN_xrEnumerateSwapchainImages enumImages = nullptr;
        PFN_xrAcquireSwapchainImage acquireImage = nullptr;
        PFN_xrWaitSwapchainImage waitImage = nullptr;
        PFN_xrReleaseSwapchainImage releaseImage = nullptr;
        PFN_xrWaitFrame waitFrame = nullptr;
        PFN_xrBeginFrame beginFrame = nullptr;
        PFN_xrEndFrame endFrame = nullptr;
        PFN_xrLocateViews locateViews = nullptr;
        PFN_xrLocateSpace locateSpace = nullptr;

        const bool procsOk =
            lookupProc(getProc, instance, "xrGetOpenGLESGraphicsRequirementsKHR", getGlesReqs) &&
            lookupProc(getProc, instance, "xrCreateSession", createSession) &&
            lookupProc(getProc, instance, "xrDestroySession", destroySession) &&
            lookupProc(getProc, instance, "xrPollEvent", pollEvent) &&
            lookupProc(getProc, instance, "xrBeginSession", beginSession) &&
            lookupProc(getProc, instance, "xrEndSession", endSession) &&
            lookupProc(getProc, instance, "xrRequestExitSession", requestExitSession) &&
            lookupProc(getProc, instance, "xrCreateReferenceSpace", createRefSpace) &&
            lookupProc(getProc, instance, "xrDestroySpace", destroySpace) &&
            lookupProc(getProc, instance, "xrEnumerateSwapchainFormats", enumFormats) &&
            lookupProc(getProc, instance, "xrCreateSwapchain", createSwapchain) &&
            lookupProc(getProc, instance, "xrDestroySwapchain", destroySwapchain) &&
            lookupProc(getProc, instance, "xrEnumerateSwapchainImages", enumImages) &&
            lookupProc(getProc, instance, "xrAcquireSwapchainImage", acquireImage) &&
            lookupProc(getProc, instance, "xrWaitSwapchainImage", waitImage) &&
            lookupProc(getProc, instance, "xrReleaseSwapchainImage", releaseImage) &&
            lookupProc(getProc, instance, "xrWaitFrame", waitFrame) &&
            lookupProc(getProc, instance, "xrBeginFrame", beginFrame) &&
            lookupProc(getProc, instance, "xrEndFrame", endFrame) &&
            lookupProc(getProc, instance, "xrLocateViews", locateViews) &&
            lookupProc(getProc, instance, "xrLocateSpace", locateSpace);

        XrGraphicsRequirementsOpenGLESKHR glesReqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
        RayNeoGlesContext gl;
        if (!procsOk) {
            failure = "LookupOpenXrProcs";
        } else if (XrResult r = getGlesReqs(instance, bootstrap.system(), &glesReqs); r != XR_SUCCESS) {
            failure = "xrGetOpenGLESGraphicsRequirementsKHR:" + std::to_string(int(r));
        } else if (!gl.create(int(XR_VERSION_MINOR(glesReqs.minApiVersionSupported)),
                              windowSurface ? ANativeWindow_fromSurface(env, windowSurface) : nullptr)) {
            failure = gl.failure;
        } else {
            // Attach MediaCodec's SurfaceTexture to our GL_TEXTURE_EXTERNAL_OES on this thread.
            env->CallVoidMethod(java.callbackObj, java.onGlReady, jint(gl.videoOesTex));
            java.clearException();

            XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
            binding.display = gl.display;
            binding.config = gl.config;
            binding.context = gl.context;

            XrSessionCreateInfo sessInfo{XR_TYPE_SESSION_CREATE_INFO};
            sessInfo.next = &binding;
            sessInfo.systemId = bootstrap.system();

            XrSession session = XR_NULL_HANDLE;
            XrResult r = createSession(instance, &sessInfo, &session);
            if (r != XR_SUCCESS || session == XR_NULL_HANDLE) {
                failure = "xrCreateSession:" + std::to_string(int(r));
            } else {
                // Runtime 1.1.7.9 ignores focus notifications made prior to xrCreateSession.
                env->CallVoidMethod(java.callbackObj, java.onSessionCreated);
                java.clearException();

                XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
                bool sessionBegun = false;
                bool exitingObserved = false;

                auto pollAllEvents = [&]() -> bool {
                    for (int i = 0; i < 16; ++i) {
                        XrEventDataBuffer ev{};
                        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
                        XrResult pr = pollEvent(instance, &ev);
                        if (pr == XR_EVENT_UNAVAILABLE) return true;
                        if (pr != XR_SUCCESS) {
                            failure = "xrPollEvent:" + std::to_string(int(pr));
                            return false;
                        }
                        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                            const auto& s = *reinterpret_cast<const XrEventDataSessionStateChanged*>(&ev);
                            if (s.session == session) {
                                sessionState = s.state;
                                if (s.state == XR_SESSION_STATE_STOPPING) stoppingObserved = true;
                                if (s.state == XR_SESSION_STATE_EXITING || s.state == XR_SESSION_STATE_LOSS_PENDING) {
                                    exitingObserved = true;
                                }
                            }
                        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                            exitingObserved = true;
                        }
                    }
                    return true;
                };

                const int64_t readyDeadlineNs = monotonicNs() + 5000000000LL;
                while (sessionState != XR_SESSION_STATE_READY) {
                    if (gCancelRequested.load()) {
                        endReason = "CANCELLED_BEFORE_READY";
                        break;
                    }
                    if (monotonicNs() > readyDeadlineNs) {
                        failure = "ReadyTimeout";
                        break;
                    }
                    if (!pollAllEvents()) break;
                    if (stoppingObserved || exitingObserved) {
                        endReason = stoppingObserved ? "RUNTIME_STOPPING" : "SESSION_LOST";
                        break;
                    }
                    if (sessionState != XR_SESSION_STATE_READY) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }

                XrSpace localSpace = XR_NULL_HANDLE;
                XrSpace viewSpace = XR_NULL_HANDLE;
                std::array<XrSwapchain, 2> swapchains{};
                std::array<std::vector<XrSwapchainImageOpenGLESKHR>, 2> swapImages;

                if (failure.empty() && sessionState == XR_SESSION_STATE_READY) {
                    XrReferenceSpaceCreateInfo localInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
                    localInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
                    localInfo.poseInReferenceSpace.orientation.w = 1.0f;

                    XrReferenceSpaceCreateInfo viewInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
                    viewInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
                    viewInfo.poseInReferenceSpace.orientation.w = 1.0f;

                    if (XrResult lr = createRefSpace(session, &localInfo, &localSpace); lr != XR_SUCCESS) {
                        failure = "xrCreateReferenceSpace(LOCAL):" + std::to_string(int(lr));
                    } else if (XrResult vr = createRefSpace(session, &viewInfo, &viewSpace); vr != XR_SUCCESS) {
                        failure = "xrCreateReferenceSpace(VIEW):" + std::to_string(int(vr));
                    }
                }

                if (failure.empty() && localSpace != XR_NULL_HANDLE && viewSpace != XR_NULL_HANDLE) {
                    uint32_t fmtCount = 0;
                    if (XrResult fr = enumFormats(session, 0, &fmtCount, nullptr); fr != XR_SUCCESS || fmtCount == 0) {
                        failure = "xrEnumerateSwapchainFormats:" + std::to_string(int(fr));
                    } else {
                        std::vector<int64_t> fmts(fmtCount);
                        if (XrResult fr2 = enumFormats(session, fmtCount, &fmtCount, fmts.data()); fr2 != XR_SUCCESS) {
                            failure = "xrEnumerateSwapchainFormats(data):" + std::to_string(int(fr2));
                        } else {
                            fmts.resize(fmtCount);
                            for (int64_t pref : {int64_t(GL_SRGB8_ALPHA8), int64_t(GL_RGBA8)}) {
                                if (std::find(fmts.begin(), fmts.end(), pref) != fmts.end()) {
                                    swapchainFormat = pref;
                                    break;
                                }
                            }
                            if (swapchainFormat == 0) {
                                failure = "NoSupportedSwapchainFormat";
                            }
                        }
                    }
                }

                if (failure.empty() && swapchainFormat != 0) {
                    for (unsigned eye = 0; eye < 2; ++eye) {
                        XrSwapchainCreateInfo scInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
                        scInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
                        scInfo.format = swapchainFormat;
                        scInfo.sampleCount = 1;  // Views may report 0 on X3 Pro; 1 is accepted.
                        scInfo.width = viewW;
                        scInfo.height = viewH;
                        scInfo.faceCount = 1;
                        scInfo.arraySize = 1;
                        scInfo.mipCount = 1;
                        XrResult sr = createSwapchain(session, &scInfo, &swapchains[eye]);
                        if (sr != XR_SUCCESS || swapchains[eye] == XR_NULL_HANDLE) {
                            failure = "xrCreateSwapchain:" + std::to_string(int(sr));
                            break;
                        }
                        uint32_t imgCount = 0;
                        sr = enumImages(swapchains[eye], 0, &imgCount, nullptr);
                        if (sr != XR_SUCCESS || imgCount == 0 || imgCount > 16) {
                            failure = "xrEnumerateSwapchainImages(count):" + std::to_string(int(sr));
                            break;
                        }
                        swapImages[eye].assign(imgCount, XrSwapchainImageOpenGLESKHR{XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
                        sr = enumImages(swapchains[eye], imgCount, &imgCount,
                                        reinterpret_cast<XrSwapchainImageBaseHeader*>(swapImages[eye].data()));
                        if (sr != XR_SUCCESS) {
                            failure = "xrEnumerateSwapchainImages(data):" + std::to_string(int(sr));
                            break;
                        }
                    }
                }

                if (failure.empty() && swapchains[0] != XR_NULL_HANDLE && swapchains[1] != XR_NULL_HANDLE) {
                    XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
                    beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    XrResult br = beginSession(session, &beginInfo);
                    if (br != XR_SUCCESS) {
                        failure = "xrBeginSession:" + std::to_string(int(br));
                    } else {
                        sessionBegun = true;
                    }
                }

                if (failure.empty() && sessionBegun) {
                    rayneoxr::TrackingGate trackingGate;
                    trackingGate.reset(sessionEpoch);

                    rayneoxr::WorldPanelState panel(initialWidthMeters, initialDistanceMeters,
                                                    videoWidth > 0 ? float(videoHeight) / float(videoWidth) : 9.0f / 16.0f);
                    panel.resetForNewSession(sessionEpoch);

                    std::array<XrView, 2> lastValidViews{};
                    bool haveValidViews = false;
                    float texMatrix[16] = {
                        1, 0, 0, 0,
                        0, 1, 0, 0,
                        0, 0, 1, 0,
                        0, 0, 0, 1
                    };
                    bool hasVideoFrame = false;
                    const bool swapchainIsSrgb = (swapchainFormat == GL_SRGB8_ALPHA8);
                    int32_t lastReportedStatus = -1;
                    int64_t exitRequestedAtNs = 0;

                    while (true) {
                        if (!pollAllEvents()) {
                            endReason = "EVENT_ERROR";
                            break;
                        }
                        if (stoppingObserved) {
                            endReason = exitRequested ? "STOPPING_AFTER_EXIT_REQUEST" : "RUNTIME_STOPPING";
                            break;
                        }
                        if (exitingObserved) {
                            endReason = exitRequested ? "EXITING_AFTER_EXIT_REQUEST" : "SESSION_LOST";
                            break;
                        }
                        if (!exitRequested && gCancelRequested.load()) {
                            XrResult er = requestExitSession(session);
                            exitRequested = true;
                            exitRequestedAtNs = monotonicNs();
                            if (er != XR_SUCCESS) {
                                endReason = "CANCELLED_EXIT_FAILED";
                                break;
                            }
                        } else if (exitRequested && (monotonicNs() - exitRequestedAtNs) > 3000000000LL) {
                            endReason = "STOP_TIMEOUT";
                            break;
                        }

                        // Strictly serialized frame lifecycle: one frame in flight.
                        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
                        XrFrameState frameState{XR_TYPE_FRAME_STATE};
                        XrResult wr = waitFrame(session, &waitInfo, &frameState);
                        if (wr != XR_SUCCESS) {
                            failure = "xrWaitFrame:" + std::to_string(int(wr));
                            endReason = "FRAME_FAILURE";
                            break;
                        }

                        XrFrameBeginInfo beginFrameInfo{XR_TYPE_FRAME_BEGIN_INFO};
                        XrResult bfr = beginFrame(session, &beginFrameInfo);
                        if (bfr != XR_SUCCESS && bfr != XR_FRAME_DISCARDED) {
                            failure = "xrBeginFrame:" + std::to_string(int(bfr));
                            endReason = "FRAME_FAILURE";
                            break;
                        }

                        const XrTime displayTime = frameState.predictedDisplayTime;

                        // Locate head in LOCAL space and stamp CLOCK_MONOTONIC immediately.
                        XrSpaceLocation headLoc{XR_TYPE_SPACE_LOCATION};
                        XrResult lr = locateSpace(viewSpace, localSpace, displayTime, &headLoc);
                        const int64_t receiptNs = monotonicNs();

                        rayneoxr::PoseObservation obs{};
                        obs.located = (lr == XR_SUCCESS);
                        obs.hostReceiptNs = receiptNs;
                        obs.locationFlags = headLoc.locationFlags;
                        obs.pose = headLoc.pose;
                        const rayneoxr::TrackingDecision decision = trackingGate.classify(obs);
                        jumpCount = decision.jumpCount;

                        // Locate eye views in VIEW space (raw FOV preserved for layer submission).
                        XrViewLocateInfo viewLocInfo{XR_TYPE_VIEW_LOCATE_INFO};
                        viewLocInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        viewLocInfo.displayTime = displayTime;
                        viewLocInfo.space = viewSpace;
                        XrViewState viewState{XR_TYPE_VIEW_STATE};
                        std::array<XrView, 2> views{XrView{XR_TYPE_VIEW}, XrView{XR_TYPE_VIEW}};
                        uint32_t viewCount = 0;
                        XrResult vr = locateViews(session, &viewLocInfo, &viewState, 2, &viewCount, views.data());
                        const XrViewStateFlags neededViewBits =
                            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
                        if (vr == XR_SUCCESS && viewCount == 2 && (viewState.viewStateFlags & neededViewBits) == neededViewBits) {
                            lastValidViews = views;
                            haveValidViews = true;
                        } else if (haveValidViews) {
                            views = lastValidViews;
                        } else {
                            for (unsigned eye = 0; eye < 2; ++eye) {
                                views[eye] = XrView{XR_TYPE_VIEW};
                                views[eye].pose.orientation.w = 1.0f;
                                views[eye].pose.position.x = eye ? 0.032f : -0.032f;
                                views[eye].fov = {-0.22f, 0.22f, 0.16f, -0.16f};
                            }
                        }

                        // Pull pending manual width/distance/recenter commands from Java thread.
                        bool gazeEnabled = true;
                        std::string topOverlay;
                        std::string bottomBanner;
                        {
                            std::lock_guard<std::mutex> lock(gControlMutex);
                            panel.setWidthMeters(gControl.widthMeters);
                            panel.setDistanceMeters(gControl.distanceMeters);
                            panel.setVideoDimensions(gControl.videoWidth, gControl.videoHeight);
                            if (gControl.recenterRequested) {
                                panel.requestRecenter();
                                gControl.recenterRequested = false;
                            }
                            gazeEnabled = gControl.gazeEnabled;
                            topOverlay = gControl.topOverlay;
                            if (receiptNs < gControl.bottomBannerUntilNs) {
                                bottomBanner = gControl.bottomBanner;
                            }
                        }

                        // Anchor/recenter ONLY on usable poses in this session epoch.
                        rayneoxr::PanelHit gazeHit{};
                        if (decision.usable) {
                            const rayneoxr::Pose3 displayPose = rayneoxr::computeDisplayPose(
                                headLoc.pose, views[0].pose, views[1].pose);
                            if (panel.onUsableDisplayPose(displayPose, sessionEpoch)) {
                                trackingGate.acknowledgeRecenter();
                            }
                            const rayneoxr::Vec3 gazeDir = displayPose.rotation.rotate({0.0f, 0.0f, -1.0f});
                            gazeHit = panel.raycast(displayPose.position, gazeDir);
                        }

                        {
                            std::lock_guard<std::mutex> lock(gControlMutex);
                            gControl.lastGazeHit = gazeHit.hit;
                            gControl.lastGazeU = gazeHit.u;
                            gControl.lastGazeV = gazeHit.v;
                            gControl.lastTrackingStatus = static_cast<int32_t>(decision.status);
                            gControl.lastJumpCount = decision.jumpCount;
                        }

                        if (static_cast<int32_t>(decision.status) != lastReportedStatus || decision.jumpDetected) {
                            lastReportedStatus = static_cast<int32_t>(decision.status);
                            env->CallVoidMethod(java.callbackObj, java.onTrackingState,
                                                jint(decision.status), jint(decision.jumpCount),
                                                jfloat(decision.jumpDistanceMeters));
                            java.clearException();
                        }

                        if (gazeEnabled && decision.usable) {
                            env->CallVoidMethod(java.callbackObj, java.onGazeUpdate,
                                                jboolean(gazeHit.hit ? JNI_TRUE : JNI_FALSE),
                                                jfloat(gazeHit.u), jfloat(gazeHit.v));
                            java.clearException();
                        }

                        // Latch decoded Moonlight video frame ONCE per OpenXR frame (same texture + transform for both eyes).
                        const jboolean latched = env->CallBooleanMethod(java.callbackObj, java.onLatchVideoFrame, java.texMatrixArray);
                        java.clearException();
                        if (latched == JNI_TRUE) {
                            env->GetFloatArrayRegion(java.texMatrixArray, 0, 16, texMatrix);
                            hasVideoFrame = true;
                        }

                        // Build honest head-locked status HUD.
                        std::string hudTop = topOverlay;
                        std::string hudCenter;
                        std::string hudBottom = bottomBanner;
                        bool hudWarning = false;

                        if (decision.status == rayneoxr::TrackingStatus::WARMING_UP) {
                            hudCenter = "WAITING FOR TRACKING";
                        } else if (decision.status == rayneoxr::TrackingStatus::TRACKING_LOST) {
                            hudCenter = "TRACKING LOST - HOLD STILL";
                            hudWarning = true;
                        } else if (decision.status == rayneoxr::TrackingStatus::DEGRADED_JUMP) {
                            hudTop = "TRACKING JUMP - RECENTER";
                            hudWarning = true;
                            if (!hasVideoFrame) hudCenter = "WAITING FOR STREAM";
                        } else if (!hasVideoFrame) {
                            hudCenter = "WAITING FOR STREAM";
                        }

                        const std::vector<rayneoxr::HudRect> hudRects =
                            rayneoxr::buildHudLayout(hudTop, hudCenter, hudBottom, int(viewW), int(viewH));

                        const bool drawDesktop = decision.usable && panel.isAnchored() && hasVideoFrame;
                        const rayneoxr::Mat4 panelModel = panel.modelMatrix();

                        // Acquire, draw, and release both eye swapchain images.
                        bool eyeDrawOk = true;
                        for (unsigned eye = 0; eye < 2; ++eye) {
                            uint32_t imgIdx = 0;
                            XrSwapchainImageAcquireInfo acqInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                            XrResult ar = acquireImage(swapchains[eye], &acqInfo, &imgIdx);
                            if (ar != XR_SUCCESS || imgIdx >= swapImages[eye].size()) {
                                failure = "xrAcquireSwapchainImage:" + std::to_string(int(ar));
                                eyeDrawOk = false;
                                break;
                            }
                            XrSwapchainImageWaitInfo waitImgInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                            waitImgInfo.timeout = 100000000LL;  // 100 ms
                            XrResult wir = waitImage(swapchains[eye], &waitImgInfo);
                            if (wir != XR_SUCCESS) {
                                failure = "xrWaitSwapchainImage:" + std::to_string(int(wir));
                                eyeDrawOk = false;
                                break;
                            }

                            if (!gl.beginEye(eye, swapImages[eye][imgIdx].image, viewW, viewH)) {
                                failure = "glBeginEye";
                                eyeDrawOk = false;
                            } else {
                                if (drawDesktop) {
                                    const rayneoxr::Mat4 viewMat = rayneoxr::computeEyeViewMatrix(headLoc.pose, views[eye].pose);
                                    const rayneoxr::Mat4 projMat = rayneoxr::createProjectionFov(
                                        rayneoxr::fixRayNeoFov(views[eye].fov), kNearZ, kFarZ);
                                    const rayneoxr::Mat4 mvp = rayneoxr::multiply(rayneoxr::multiply(projMat, viewMat), panelModel);
                                    gl.drawVideoQuad(mvp, texMatrix, swapchainIsSrgb,
                                                     gazeEnabled && gazeHit.hit, gazeHit.u, gazeHit.v,
                                                     panel.aspectHeightOverWidth(),
                                                     decision.status == rayneoxr::TrackingStatus::DEGRADED_JUMP);
                                }
                                if (!gl.endEye(hudRects, hudWarning)) {
                                    failure = "glEndEye";
                                    eyeDrawOk = false;
                                }
                            }

                            XrSwapchainImageReleaseInfo relInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                            XrResult rir = releaseImage(swapchains[eye], &relInfo);
                            if (rir != XR_SUCCESS) {
                                failure = "xrReleaseSwapchainImage:" + std::to_string(int(rir));
                                eyeDrawOk = false;
                                break;
                            }
                            if (!eyeDrawOk) break;
                        }

                        if (!eyeDrawOk) {
                            endReason = "FRAME_FAILURE";
                            break;
                        }

                        // Submit ONE projection layer in VIEW space with raw eye poses/FOVs
                        // (runtime 1.1.7.9 crashes if layerCount == 0).
                        std::array<XrCompositionLayerProjectionView, 2> projViews{};
                        for (unsigned eye = 0; eye < 2; ++eye) {
                            projViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                            projViews[eye].pose = views[eye].pose;
                            projViews[eye].fov = views[eye].fov;  // Raw FOV unchanged!
                            projViews[eye].subImage.swapchain = swapchains[eye];
                            projViews[eye].subImage.imageRect.offset = {0, 0};
                            projViews[eye].subImage.imageRect.extent = {int32_t(viewW), int32_t(viewH)};
                            projViews[eye].subImage.imageArrayIndex = 0;
                        }

                        XrCompositionLayerProjection projLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
                        projLayer.space = viewSpace;
                        projLayer.viewCount = 2;
                        projLayer.views = projViews.data();

                        const XrCompositionLayerBaseHeader* layers[] = {
                            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projLayer)
                        };
                        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
                        endInfo.displayTime = displayTime;
                        endInfo.environmentBlendMode = blendMode;
                        endInfo.layerCount = 1;
                        endInfo.layers = layers;

                        XrResult efr = endFrame(session, &endInfo);
                        if (efr != XR_SUCCESS && efr != XR_SESSION_LOSS_PENDING) {
                            failure = "xrEndFrame:" + std::to_string(int(efr));
                            endReason = "FRAME_FAILURE";
                            break;
                        }
                        ++framesEnded;
                    }
                }

                // Graceful OpenXR session cleanup.
                if (sessionBegun && !stoppingObserved && !exitingObserved && exitRequested) {
                    for (int i = 0; i < 10 && !stoppingObserved && !exitingObserved; ++i) {
                        pollAllEvents();
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
                if (sessionBegun && sessionState == XR_SESSION_STATE_STOPPING) {
                    endSession(session);
                }
                for (unsigned eye = 0; eye < 2; ++eye) {
                    if (swapchains[eye] != XR_NULL_HANDLE) {
                        destroySwapchain(swapchains[eye]);
                        swapchains[eye] = XR_NULL_HANDLE;
                    }
                }
                if (viewSpace != XR_NULL_HANDLE) destroySpace(viewSpace);
                if (localSpace != XR_NULL_HANDLE) destroySpace(localSpace);
                destroySession(session);
            }

            // Detach SurfaceTexture BEFORE destroying the EGL context!
            env->CallVoidMethod(java.callbackObj, java.onGlRelease);
            java.clearException();
        }
        gl.destroy();
    }

    const auto& info = bootstrap.info();
    bootstrap.destroy();
    env->DeleteGlobalRef(activityRef);
    env->DeleteGlobalRef(contextRef);
    java.release();

    std::ostringstream json;
    json << "{\"status\":" << jsonEscape(failure.empty() ? "COMPLETED" : "ERROR")
         << ",\"failure\":" << jsonEscape(failure)
         << ",\"endReason\":" << jsonEscape(endReason)
         << ",\"runtimeName\":" << jsonEscape(info.runtimeName)
         << ",\"runtimeVersion\":" << jsonEscape(info.runtimeVersion)
         << ",\"systemName\":" << jsonEscape(info.systemName)
         << ",\"viewWidth\":" << info.viewWidth
         << ",\"viewHeight\":" << info.viewHeight
         << ",\"swapchainFormat\":" << swapchainFormat
         << ",\"framesEnded\":" << framesEnded
         << ",\"jumpCount\":" << jumpCount
         << ",\"stoppingObserved\":" << (stoppingObserved ? "true" : "false")
         << "}";
    __android_log_print(ANDROID_LOG_INFO, kTag, "RayNeo session ended: %s", json.str().c_str());
    return json.str();
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeRunSession(
    JNIEnv* env, jobject /*thiz*/, jobject activity, jobject appContext, jobject windowSurface,
    jobject callbackObj, jint sessionEpoch, jint videoWidth, jint videoHeight,
    jfloat initialWidthMeters, jfloat initialDistanceMeters) {
    {
        std::lock_guard<std::mutex> lock(gControlMutex);
        gControl.widthMeters = initialWidthMeters;
        gControl.distanceMeters = initialDistanceMeters;
        gControl.videoWidth = videoWidth;
        gControl.videoHeight = videoHeight;
        gControl.recenterRequested = false;
        gControl.lastGazeHit = false;
    }
    const std::string result = runRayNeoSession(
        env, activity, appContext, windowSurface, callbackObj,
        sessionEpoch, videoWidth, videoHeight, initialWidthMeters, initialDistanceMeters);
    return env->NewStringUTF(result.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeCancel(JNIEnv*, jclass) {
    gCancelRequested.store(true);
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeResetCancel(JNIEnv*, jclass) {
    gCancelRequested.store(false);
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeSetPanelGeometry(
    JNIEnv*, jclass, jfloat widthMeters, jfloat distanceMeters) {
    std::lock_guard<std::mutex> lock(gControlMutex);
    gControl.widthMeters = widthMeters;
    gControl.distanceMeters = distanceMeters;
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeRequestRecenter(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lock(gControlMutex);
    gControl.recenterRequested = true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeSetVideoSize(
    JNIEnv*, jclass, jint videoWidth, jint videoHeight) {
    std::lock_guard<std::mutex> lock(gControlMutex);
    if (videoWidth > 0 && videoHeight > 0) {
        gControl.videoWidth = videoWidth;
        gControl.videoHeight = videoHeight;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeSetGazeEnabled(
    JNIEnv*, jclass, jboolean enabled) {
    std::lock_guard<std::mutex> lock(gControlMutex);
    gControl.gazeEnabled = (enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeSetHudStatus(
    JNIEnv* env, jclass, jstring topOverlay, jstring bottomBanner, jlong bannerDurationMs) {
    std::lock_guard<std::mutex> lock(gControlMutex);
    if (topOverlay != nullptr) {
        gControl.topOverlay = javaString(env, topOverlay);
    }
    if (bottomBanner != nullptr) {
        gControl.bottomBanner = javaString(env, bottomBanner);
        gControl.bottomBannerUntilNs = bannerDurationMs > 0
            ? monotonicNs() + int64_t(bannerDurationMs) * 1000000LL
            : 0;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_binding_video_rayneo_RayNeoXrRenderer_nativeGetLatestGaze(
    JNIEnv* env, jclass, jfloatArray out4) {
    float data[4] = {0.0f, 0.5f, 0.5f, 0.0f};
    {
        std::lock_guard<std::mutex> lock(gControlMutex);
        data[0] = gControl.lastGazeHit ? 1.0f : 0.0f;
        data[1] = gControl.lastGazeU;
        data[2] = gControl.lastGazeV;
        data[3] = float(gControl.lastTrackingStatus);
    }
    if (out4 && env->GetArrayLength(out4) >= 4) {
        env->SetFloatArrayRegion(out4, 0, 4, data);
    }
}
