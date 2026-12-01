// Host-side C++17 verification suite for Moonlight RayNeo X3 Pro AR desktop geometry,
// per-eye projection, world-fixed panel anchoring, independent width/distance/recenter,
// corner orientation & host pixel mapping, honest tracking-loss/warmup gate, HUD layout,
// and RayNeo runtime 1.1.7.9 OpenXR bootstrap invariants.

#define XR_USE_PLATFORM_ANDROID
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "../rayneo_xr_geometry.h"
#include "../rayneo_xr_hud.h"
#include "../rayneo_xr_instance.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

int gTestsRun = 0;
int gTestsFailed = 0;

void failCheck(const char* expr, const char* file, int line) {
    std::fprintf(stderr, "FAIL: %s (%s:%d)\n", expr, file, line);
    ++gTestsFailed;
}

#define EXPECT_TRUE(cond) do { if (!(cond)) failCheck(#cond, __FILE__, __LINE__); } while (0)
#define EXPECT_NEAR(a, b, eps) do { if (!(std::fabs(double(a) - double(b)) <= double(eps))) { \
    std::fprintf(stderr, "FAIL: |%g - %g| > %g (%s:%d)\n", double(a), double(b), double(eps), __FILE__, __LINE__); \
    ++gTestsFailed; } } while (0)

XrPosef makePose(float x, float y, float z, float qx = 0, float qy = 0, float qz = 0, float qw = 1) {
    XrPosef p{};
    p.position = {x, y, z};
    p.orientation = {qx, qy, qz, qw};
    return p;
}

std::array<float, 3> projectToNdc(const rayneoxr::Mat4& proj, const rayneoxr::Mat4& view, const rayneoxr::Vec3& world) {
    const rayneoxr::Mat4 vp = rayneoxr::multiply(proj, view);
    const auto clip = rayneoxr::transformVec4(vp, world.x, world.y, world.z, 1.0f);
    return {clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3]};
}

void testRayNeoFovSignFix() {
    ++gTestsRun;
    // Observed X3 Pro runtime 1.1.7.9 positive-magnitude FOV values.
    const XrFovf raw{0.2007f, 0.2229f, 0.1556f, 0.1620f};
    bool reinterpreted = false;
    const XrFovf fixed = rayneoxr::fixRayNeoFov(raw, &reinterpreted);
    EXPECT_TRUE(reinterpreted);
    EXPECT_NEAR(fixed.angleLeft, -0.2007f, 1e-6f);
    EXPECT_NEAR(fixed.angleRight, 0.2229f, 1e-6f);
    EXPECT_NEAR(fixed.angleUp, 0.1556f, 1e-6f);
    EXPECT_NEAR(fixed.angleDown, -0.1620f, 1e-6f);

    // Standard OpenXR negative-left / negative-down FOV stays unchanged.
    const XrFovf standard{-0.2007f, 0.2229f, 0.1556f, -0.1620f};
    bool stdReinterpreted = true;
    const XrFovf stdOut = rayneoxr::fixRayNeoFov(standard, &stdReinterpreted);
    EXPECT_TRUE(!stdReinterpreted);
    EXPECT_NEAR(stdOut.angleLeft, standard.angleLeft, 1e-6f);
    EXPECT_NEAR(stdOut.angleDown, standard.angleDown, 1e-6f);

    // Projection matrix from fixed FOV must keep x/y scale positive and finite.
    const rayneoxr::Mat4 proj = rayneoxr::createProjectionFov(fixed, 0.05f, 100.0f);
    EXPECT_TRUE(proj.m[0] > 0.0f && proj.m[5] > 0.0f);
    EXPECT_NEAR(proj.m[11], -1.0f, 1e-6f);
}

void testForwardLeanEnlargesCentralTextBy25Percent() {
    ++gTestsRun;
    // Matches AR-DESKTOP-RESEARCH.md check:
    // Panel anchored 1.0 m ahead; leaning 20 cm straight forward (to 0.8 m) must
    // enlarge small central letters by exactly 25% (1.0 / 0.8 = 1.25), and moving
    // back to 1.0 m must return projected height to 1.00x.
    rayneoxr::WorldPanelState panel(0.90f, 1.00f, 9.0f / 16.0f);
    panel.resetForNewSession(1);

    const XrPosef headStart = makePose(0.0f, 0.0f, 0.0f);
    const XrPosef eyeLeft = makePose(-0.032f, 0.0f, 0.0f);
    const XrPosef eyeRight = makePose(+0.032f, 0.0f, 0.0f);
    const rayneoxr::Pose3 displayStart = rayneoxr::computeDisplayPose(headStart, eyeLeft, eyeRight);

    EXPECT_TRUE(panel.onUsableDisplayPose(displayStart, 1));
    EXPECT_TRUE(panel.isAnchored());
    EXPECT_NEAR(panel.pose().position.x, 0.0f, 1e-5f);
    EXPECT_NEAR(panel.pose().position.y, 0.0f, 1e-5f);
    EXPECT_NEAR(panel.pose().position.z, -1.00f, 1e-5f);

    const XrFovf fov = rayneoxr::fixRayNeoFov({0.2007f, 0.2229f, 0.1556f, 0.1620f});
    const rayneoxr::Mat4 proj = rayneoxr::createProjectionFov(fov, 0.05f, 100.0f);

    // Measure projected height of a 2 cm tall central letter at z = -1.0 m.
    const rayneoxr::Vec3 letterTop{0.0f, +0.01f, -1.0f};
    const rayneoxr::Vec3 letterBottom{0.0f, -0.01f, -1.0f};

    const rayneoxr::Mat4 viewStart = rayneoxr::computeEyeViewMatrix(headStart, eyeLeft);
    const auto ndcTop0 = projectToNdc(proj, viewStart, letterTop);
    const auto ndcBot0 = projectToNdc(proj, viewStart, letterBottom);
    const float height0 = ndcTop0[1] - ndcBot0[1];
    EXPECT_TRUE(height0 > 0.0f);

    // Lean 20 cm straight toward the panel (-Z); world pose must remain constant!
    const XrPosef headLean = makePose(0.0f, 0.0f, -0.20f);
    const rayneoxr::Pose3 displayLean = rayneoxr::computeDisplayPose(headLean, eyeLeft, eyeRight);
    EXPECT_TRUE(!panel.onUsableDisplayPose(displayLean, 1));
    EXPECT_NEAR(panel.pose().position.z, -1.00f, 1e-5f);

    const rayneoxr::Mat4 viewLean = rayneoxr::computeEyeViewMatrix(headLean, eyeLeft);
    const auto ndcTop1 = projectToNdc(proj, viewLean, letterTop);
    const auto ndcBot1 = projectToNdc(proj, viewLean, letterBottom);
    const float height1 = ndcTop1[1] - ndcBot1[1];

    EXPECT_NEAR(height1 / height0, 1.25f, 1e-4f);

    // Lean back to origin -> returns exactly to height0.
    const rayneoxr::Mat4 viewBack = rayneoxr::computeEyeViewMatrix(headStart, eyeLeft);
    const auto ndcTop2 = projectToNdc(proj, viewBack, letterTop);
    const auto ndcBot2 = projectToNdc(proj, viewBack, letterBottom);
    EXPECT_NEAR((ndcTop2[1] - ndcBot2[1]) / height0, 1.00f, 1e-5f);
}

void testSidewaysTranslationParallax() {
    ++gTestsRun;
    rayneoxr::WorldPanelState panel(1.00f, 1.00f, 9.0f / 16.0f);
    panel.resetForNewSession(1);

    const XrPosef eyeCenter = makePose(0.0f, 0.0f, 0.0f);
    const rayneoxr::Pose3 startDisplay = rayneoxr::computeDisplayPose(makePose(0, 0, 0), eyeCenter, eyeCenter);
    panel.onUsableDisplayPose(startDisplay, 1);

    // Center gaze hits u = 0.5, v = 0.5.
    const auto hit0 = panel.raycast({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
    EXPECT_TRUE(hit0.hit);
    EXPECT_NEAR(hit0.u, 0.5f, 1e-5f);
    EXPECT_NEAR(hit0.v, 0.5f, 1e-5f);

    // Step 0.25 m to the right without rotating: panel stays fixed, gaze reveals u = 0.75.
    const rayneoxr::Pose3 shiftedDisplay = rayneoxr::computeDisplayPose(makePose(0.25f, 0.0f, 0.0f), eyeCenter, eyeCenter);
    EXPECT_TRUE(!panel.onUsableDisplayPose(shiftedDisplay, 1));
    EXPECT_NEAR(panel.pose().position.x, 0.0f, 1e-5f);

    const auto hitRight = panel.raycast({0.25f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
    EXPECT_TRUE(hitRight.hit);
    EXPECT_NEAR(hitRight.u, 0.75f, 1e-5f);
    EXPECT_NEAR(hitRight.v, 0.5f, 1e-5f);
}

void testIndependentWidthDistanceAndRecenter() {
    ++gTestsRun;
    rayneoxr::WorldPanelState panel(0.90f, 1.00f, 9.0f / 16.0f);
    panel.resetForNewSession(1);

    const rayneoxr::Pose3 initialDisplay{{0.0f, 0.0f, 0.0f}, rayneoxr::Quat::identity()};
    panel.onUsableDisplayPose(initialDisplay, 1);

    // 1. Widen panel without changing distance or center position.
    const rayneoxr::Vec3 posBeforeWidth = panel.pose().position;
    panel.adjustWidthMeters(+0.40f);
    EXPECT_NEAR(panel.widthMeters(), 1.30f, 1e-5f);
    EXPECT_NEAR(panel.distanceMeters(), 1.00f, 1e-5f);
    EXPECT_NEAR(panel.pose().position.x, posBeforeWidth.x, 1e-5f);
    EXPECT_NEAR(panel.pose().position.y, posBeforeWidth.y, 1e-5f);
    EXPECT_NEAR(panel.pose().position.z, posBeforeWidth.z, 1e-5f);

    // 2. Move closer without changing width.
    panel.adjustDistanceMeters(-0.25f);
    EXPECT_NEAR(panel.widthMeters(), 1.30f, 1e-5f);
    EXPECT_NEAR(panel.distanceMeters(), 0.75f, 1e-5f);
    EXPECT_NEAR(panel.pose().position.z, -0.75f, 1e-5f);

    // 3. Turn 90 deg left (+Y rotation) and recenter -> anchors along -X at preserved width/distance.
    const rayneoxr::Quat yawLeft90 = rayneoxr::Quat::fromAxisAngle({0.0f, 1.0f, 0.0f}, 3.14159265f * 0.5f);
    const rayneoxr::Pose3 turnedDisplay{{0.5f, 0.1f, -0.2f}, yawLeft90};
    panel.requestRecenter();
    EXPECT_TRUE(panel.onUsableDisplayPose(turnedDisplay, 1));
    EXPECT_NEAR(panel.widthMeters(), 1.30f, 1e-5f);
    EXPECT_NEAR(panel.distanceMeters(), 0.75f, 1e-5f);
    // Forward (-Z) rotated +90 deg about +Y is (-1, 0, 0).
    EXPECT_NEAR(panel.pose().position.x, 0.5f - 0.75f, 1e-4f);
    EXPECT_NEAR(panel.pose().position.y, 0.1f, 1e-4f);
    EXPECT_NEAR(panel.pose().position.z, -0.2f, 1e-4f);
}

void testCornerOrientationAndHostPixelMapping() {
    ++gTestsRun;
    rayneoxr::WorldPanelState panel(1.00f, 1.50f, 1080.0f / 1920.0f);
    panel.resetForNewSession(1);
    panel.onUsableDisplayPose({{0.0f, 0.0f, 0.0f}, rayneoxr::Quat::identity()}, 1);

    const XrFovf fov = rayneoxr::fixRayNeoFov({0.45f, 0.45f, 0.35f, 0.35f});
    const rayneoxr::Mat4 proj = rayneoxr::createProjectionFov(fov, 0.05f, 100.0f);
    const rayneoxr::Mat4 view = rayneoxr::computeEyeViewMatrix(makePose(0, 0, 0), makePose(0, 0, 0));

    // Corners: 0=TL, 1=TR, 2=BL, 3=BR
    const auto corners = panel.worldCorners();
    const auto ndcTL = projectToNdc(proj, view, corners[0]);
    const auto ndcTR = projectToNdc(proj, view, corners[1]);
    const auto ndcBL = projectToNdc(proj, view, corners[2]);
    const auto ndcBR = projectToNdc(proj, view, corners[3]);

    // Verify non-mirrored, upright projection quadrants.
    EXPECT_TRUE(ndcTL[0] < 0.0f && ndcTL[1] > 0.0f);
    EXPECT_TRUE(ndcTR[0] > 0.0f && ndcTR[1] > 0.0f);
    EXPECT_TRUE(ndcBL[0] < 0.0f && ndcBL[1] < 0.0f);
    EXPECT_TRUE(ndcBR[0] > 0.0f && ndcBR[1] < 0.0f);

    // Verify gaze ray near each corner maps to the intended host desktop pixel (1920x1080).
    const float inset = 0.002f;
    const float hw = 0.5f * panel.widthMeters() - inset;
    const float hh = 0.5f * panel.heightMeters() - inset;
    const rayneoxr::Vec3 targets[4] = {
        {-hw, +hh, -1.50f},  // near TL -> (0..5, 0..5)
        {+hw, +hh, -1.50f},  // near TR -> (1914..1919, 0..5)
        {-hw, -hh, -1.50f},  // near BL -> (0..5, 1074..1079)
        {+hw, -hh, -1.50f},  // near BR -> (1914..1919, 1074..1079)
    };
    const auto hitTL = panel.raycast({0, 0, 0}, targets[0]);
    const auto hitTR = panel.raycast({0, 0, 0}, targets[1]);
    const auto hitBL = panel.raycast({0, 0, 0}, targets[2]);
    const auto hitBR = panel.raycast({0, 0, 0}, targets[3]);
    EXPECT_TRUE(hitTL.hit && hitTR.hit && hitBL.hit && hitBR.hit);

    const auto pxTL = rayneoxr::uvToHostPixel(hitTL.u, hitTL.v, 1920, 1080);
    const auto pxTR = rayneoxr::uvToHostPixel(hitTR.u, hitTR.v, 1920, 1080);
    const auto pxBL = rayneoxr::uvToHostPixel(hitBL.u, hitBL.v, 1920, 1080);
    const auto pxBR = rayneoxr::uvToHostPixel(hitBR.u, hitBR.v, 1920, 1080);

    EXPECT_TRUE(pxTL.x < 10 && pxTL.y < 10);
    EXPECT_TRUE(pxTR.x > 1910 && pxTR.y < 10);
    EXPECT_TRUE(pxBL.x < 10 && pxBL.y > 1070);
    EXPECT_TRUE(pxBR.x > 1910 && pxBR.y > 1070);
}

void testPhysicalDownwardEyePitchCentering() {
    ++gTestsRun;
    // RayNeo X3 Pro eyes are pitched ~10.8 deg down (-X rotation) relative to head pose.
    const float pitchDownRad = -10.8f * (3.14159265f / 180.0f);
    const rayneoxr::Quat eyePitch = rayneoxr::Quat::fromAxisAngle({1.0f, 0.0f, 0.0f}, pitchDownRad);
    const XrPosef head = makePose(0.0f, 0.0f, 0.0f);
    const XrPosef leftEye = makePose(-0.032f, 0.0f, 0.0f, eyePitch.x, eyePitch.y, eyePitch.z, eyePitch.w);
    const XrPosef rightEye = makePose(+0.032f, 0.0f, 0.0f, eyePitch.x, eyePitch.y, eyePitch.z, eyePitch.w);

    const rayneoxr::Pose3 display = rayneoxr::computeDisplayPose(head, leftEye, rightEye);
    rayneoxr::WorldPanelState panel(0.90f, 1.00f, 9.0f / 16.0f);
    panel.resetForNewSession(1);
    panel.onUsableDisplayPose(display, 1);

    // Panel center must lie along the pitched optical display axis (y ≈ -sin(10.8°)*1m ≈ -0.187 m),
    // projecting near vertical center (NDC y ≈ 0) of both pitched eyes!
    EXPECT_NEAR(panel.pose().position.y, std::sin(pitchDownRad), 1e-3f);

    const XrFovf symFov{-0.21f, 0.21f, 0.16f, -0.16f};
    const rayneoxr::Mat4 proj = rayneoxr::createProjectionFov(symFov, 0.05f, 100.0f);
    const rayneoxr::Mat4 leftView = rayneoxr::computeEyeViewMatrix(head, leftEye);
    const auto centerNdc = projectToNdc(proj, leftView, panel.pose().position);
    EXPECT_NEAR(centerNdc[1], 0.0f, 1e-3f);
}

void testHonestTrackingGateWarmupJumpLossAndEpochReset() {
    ++gTestsRun;
    rayneoxr::TrackingGate gate;
    gate.reset(1);

    int64_t tNs = 1000000000LL;
    const int64_t dt16ms = 16666667LL;

    // 1. Stale previous-session pose repeated at startup (flags=15) must stay WARMING_UP / STALE_START.
    const XrPosef stalePose = makePose(0.5f, 0.2f, -0.3f);
    auto d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, stalePose});
    EXPECT_TRUE(!d.usable && d.status == rayneoxr::TrackingStatus::WARMING_UP);
    tNs += dt16ms;
    d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, stalePose});
    EXPECT_TRUE(!d.usable && d.quality == rayneoxr::SampleQuality::STALE_START);

    // 2. Startup NaN and zero quaternion with flags=15 must be rejected.
    tNs += dt16ms;
    XrPosef nanPose = makePose(std::numeric_limits<float>::quiet_NaN(), 0, 0);
    d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, nanPose});
    EXPECT_TRUE(!d.usable && d.quality == rayneoxr::SampleQuality::NON_FINITE);

    tNs += dt16ms;
    XrPosef zeroQuat = makePose(0, 0, 0, 0, 0, 0, 0);
    d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, zeroQuat});
    EXPECT_TRUE(!d.usable && d.quality == rayneoxr::SampleQuality::NON_UNIT_QUATERNION);

    // 3. Clean stream must wait >= 300 ms AND >= 10 samples before becoming USABLE.
    bool becameUsable = false;
    int usableAtStep = -1;
    for (int i = 0; i < 25; ++i) {
        tNs += dt16ms;
        XrPosef clean = makePose(0.001f * float(i), 0.0f, 0.0f);
        d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, clean});
        if (d.usable && !becameUsable) {
            becameUsable = true;
            usableAtStep = i;
        }
    }
    EXPECT_TRUE(becameUsable);
    EXPECT_TRUE(usableAtStep >= 18);  // 18 * 16.67 ms ≈ 300 ms
    EXPECT_TRUE(d.status == rayneoxr::TrackingStatus::TRACKING);

    // 4. Sudden 0.40 m jump in 16 ms -> honestly flagged as JUMP / DEGRADED_JUMP!
    tNs += dt16ms;
    d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, makePose(0.424f, 0.0f, 0.0f)});
    EXPECT_TRUE(!d.usable);
    EXPECT_TRUE(d.quality == rayneoxr::SampleQuality::JUMP);
    EXPECT_TRUE(d.jumpDetected);
    EXPECT_TRUE(d.status == rayneoxr::TrackingStatus::DEGRADED_JUMP);
    EXPECT_TRUE(d.jumpCount == 1);

    // 5. After re-stabilizing, stays DEGRADED_JUMP until recenter acknowledged (within hold window).
    for (int i = 0; i < 22; ++i) {
        tNs += dt16ms;
        d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, makePose(0.424f + 0.0005f * float(i), 0.0f, 0.0f)});
    }
    EXPECT_TRUE(d.usable);
    EXPECT_TRUE(d.status == rayneoxr::TrackingStatus::DEGRADED_JUMP);
    gate.acknowledgeRecenter();
    tNs += dt16ms;
    d = gate.classify({true, tNs, rayneoxr::kAllFourLocationFlags, makePose(0.435f, 0.0f, 0.0f)});
    EXPECT_TRUE(d.usable && d.status == rayneoxr::TrackingStatus::TRACKING);

    // 6. Locate failure after tracking -> TRACKING_LOST, usable == false (never draw stale desktop!).
    tNs += dt16ms;
    d = gate.classify({false, tNs, 0, makePose(0, 0, 0)});
    EXPECT_TRUE(!d.usable && d.status == rayneoxr::TrackingStatus::TRACKING_LOST);

    // 7. New session epoch resets gate and panel anchor cleanly.
    gate.reset(2);
    rayneoxr::WorldPanelState panel(0.90f, 1.00f, 9.0f / 16.0f);
    panel.onUsableDisplayPose({{1.0f, 0.0f, 0.0f}, rayneoxr::Quat::identity()}, 1);
    EXPECT_TRUE(panel.isAnchored());
    panel.resetForNewSession(2);
    EXPECT_TRUE(!panel.isAnchored());
    EXPECT_TRUE(gate.sessionEpoch() == 2 && gate.jumpCount() == 0);
}

// ---- Mock OpenXR loader for RayNeoInstanceBootstrap verification ----
struct MockLoaderState {
    bool loaderInitialized = false;
    bool androidChainSeen = false;
    bool handTrackingRequested = false;
    bool advertiseAndroidExt = false;
    bool advertiseHandTrackingExt = true;
    bool destroyed = false;
};
MockLoaderState gMock;

XrResult XRAPI_CALL mockInitLoader(const XrLoaderInitInfoBaseHeaderKHR* info) {
    if (!info || info->type != XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR) return XR_ERROR_VALIDATION_FAILURE;
    gMock.loaderInitialized = true;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockGetProc(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    if (std::strcmp(name, "xrInitializeLoaderKHR") == 0) {
        *fn = reinterpret_cast<PFN_xrVoidFunction>(&mockInitLoader);
        return XR_SUCCESS;
    }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

XrResult XRAPI_CALL mockEnumExt(const char*, uint32_t cap, uint32_t* outCount, XrExtensionProperties* props) {
    std::vector<std::string> names;
    if (gMock.advertiseHandTrackingExt) names.emplace_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    if (gMock.advertiseAndroidExt) names.emplace_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
    *outCount = uint32_t(names.size());
    if (cap == 0) return XR_SUCCESS;
    for (size_t i = 0; i < names.size() && i < cap; ++i) {
        std::strncpy(props[i].extensionName, names[i].c_str(), XR_MAX_EXTENSION_NAME_SIZE - 1);
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockCreateInstance(const XrInstanceCreateInfo* info, XrInstance* out) {
    // Verify XrInstanceCreateInfoAndroidKHR is ALWAYS chained (even when not advertised).
    const auto* next = reinterpret_cast<const XrBaseInStructure*>(info->next);
    while (next) {
        if (next->type == XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR) {
            gMock.androidChainSeen = true;
        }
        next = next->next;
    }
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        if (std::strcmp(info->enabledExtensionNames[i], XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0) {
            gMock.handTrackingRequested = true;
        }
    }
    *out = reinterpret_cast<XrInstance>(0x1234);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockDestroyInstance(XrInstance) { gMock.destroyed = true; return XR_SUCCESS; }

XrResult XRAPI_CALL mockGetInstProps(XrInstance, XrInstanceProperties* props) {
    std::strcpy(props->runtimeName, "RayNeo OpenXR Mock");
    props->runtimeVersion = XR_MAKE_VERSION(1, 1, 7);
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockGetSystem(XrInstance, const XrSystemGetInfo*, XrSystemId* id) {
    *id = 42;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockGetSysProps(XrInstance, XrSystemId, XrSystemProperties* props) {
    std::strcpy(props->systemName, "RayNeo X3 Pro");
    props->trackingProperties.positionTracking = XR_TRUE;
    props->trackingProperties.orientationTracking = XR_TRUE;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockEnumViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap,
                                  uint32_t* count, XrViewConfigurationView* views) {
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    // Simulate runtime reporting 0 recommended size -> bootstrap must fall back to 640x480.
    for (uint32_t i = 0; i < 2 && i < cap; ++i) {
        views[i].recommendedImageRectWidth = 0;
        views[i].recommendedImageRectHeight = 0;
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL mockEnumBlends(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap,
                                   uint32_t* count, XrEnvironmentBlendMode* modes) {
    *count = 1;
    if (cap > 0) modes[0] = XR_ENVIRONMENT_BLEND_MODE_ADDITIVE;
    return XR_SUCCESS;
}

void testOpenXrBootstrapInvariants() {
    ++gTestsRun;
    gMock = {};
    rayneoxr::LoaderFunctions fns{};
    fns.getInstanceProcAddr = &mockGetProc;
    fns.enumerateExtensions = &mockEnumExt;
    fns.createInstance = &mockCreateInstance;
    fns.destroyInstance = &mockDestroyInstance;
    fns.getInstanceProperties = &mockGetInstProps;
    fns.getSystem = &mockGetSystem;
    fns.getSystemProperties = &mockGetSysProps;
    fns.enumerateViewConfigurationViews = &mockEnumViews;
    fns.enumerateEnvironmentBlendModes = &mockEnumBlends;

    int dummyVm = 1, dummyCtx = 2, dummyAct = 3;
    {
        rayneoxr::RayNeoInstanceBootstrap boot(fns, {&dummyVm, &dummyCtx, &dummyAct}, "MoonlightRayNeo");
        EXPECT_TRUE(boot.create());
        EXPECT_TRUE(gMock.loaderInitialized);
        EXPECT_TRUE(gMock.androidChainSeen);
        EXPECT_TRUE(!gMock.handTrackingRequested);  // Native hand tracking MUST stay off!
        EXPECT_TRUE(boot.info().viewWidth == 640 && boot.info().viewHeight == 480);
        EXPECT_TRUE(boot.info().blendMode == XR_ENVIRONMENT_BLEND_MODE_ADDITIVE);
        EXPECT_TRUE(boot.info().enabledExtensions.empty());
    }
    EXPECT_TRUE(gMock.destroyed);
}

void testHudLayoutWithinViewport() {
    ++gTestsRun;
    const auto rects = rayneoxr::buildHudLayout("TRACKING JUMP - RECENTER", "WAITING FOR TRACKING", "W 0.90M D 1.00M [WIDTH]", 640, 480);
    EXPECT_TRUE(!rects.empty());
    for (const auto& r : rects) {
        EXPECT_TRUE(r.x >= 0 && r.y >= 0);
        EXPECT_TRUE(r.w > 0 && r.h > 0);
        EXPECT_TRUE(r.x + r.w <= 640);
        EXPECT_TRUE(r.y + r.h <= 480);
    }
}

}  // namespace

int main() {
    testRayNeoFovSignFix();
    testForwardLeanEnlargesCentralTextBy25Percent();
    testSidewaysTranslationParallax();
    testIndependentWidthDistanceAndRecenter();
    testCornerOrientationAndHostPixelMapping();
    testPhysicalDownwardEyePitchCentering();
    testHonestTrackingGateWarmupJumpLossAndEpochReset();
    testOpenXrBootstrapInvariants();
    testHudLayoutWithinViewport();

    if (gTestsFailed == 0) {
        std::printf("PASS: all %d RayNeo XR native geometry & runtime tests succeeded.\n", gTestsRun);
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d check(s) failed across %d tests.\n", gTestsFailed, gTestsRun);
    return 1;
}
