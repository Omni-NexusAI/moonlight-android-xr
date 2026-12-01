#pragma once
// Pure C++17 math, RayNeo X3 Pro projection/view helpers, per-session warmup/tracking
// quality gate, world-fixed desktop panel placement, and gaze-to-desktop raycasting.
//
// Zero Android/GL dependencies so every geometric and tracking-state invariant is
// verified directly on the host.
//
// RayNeo X3 Pro OpenXR runtime 1.1.7.9 specifics handled here:
//  - xrLocateViews returns angleLeft and angleDown as POSITIVE magnitudes; fixRayNeoFov()
//    negates them for projection math only, leaving the raw XrFovf unchanged for
//    XrCompositionLayerProjectionView submission.
//  - Both eye views carry a physical ~10.8 deg downward pitch relative to the head pose;
//    computeDisplayPose() includes the average eye-in-view rotation so "in front of user"
//    centers the panel inside the optical display rather than above it.
//  - predictedDisplayTime is constant (16666667 ns) and locationFlags stay 15 during
//    startup garbage / NaN poses / covered cameras; TrackingGate therefore uses host
//    CLOCK_MONOTONIC receipt timestamps, finite/unit checks, stale-start detection,
//    a 300 ms / 10-sample warmup window, and linear/angular jump detection.

#include <openxr/openxr.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rayneoxr {

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator-() const { return {-x, -y, -z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }

    float dot(const Vec3& o) const { return x * o.x + y * o.y + z * o.z; }
    Vec3 cross(const Vec3& o) const {
        return {
            y * o.z - z * o.y,
            z * o.x - x * o.z,
            x * o.y - y * o.x
        };
    }
    float length() const { return std::sqrt(dot(*this)); }
    Vec3 normalized() const {
        const float len = length();
        return len > 1e-7f ? (*this) * (1.0f / len) : Vec3{0.0f, 0.0f, 0.0f};
    }
};

struct Quat {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;

    static Quat identity() { return {0.0f, 0.0f, 0.0f, 1.0f}; }

    double norm() const {
        return std::sqrt(
            double(x) * double(x) + double(y) * double(y) +
            double(z) * double(z) + double(w) * double(w));
    }

    Quat normalized() const {
        const double n = norm();
        if (!(n > 1e-12) || !std::isfinite(n)) {
            return identity();
        }
        return {float(x / n), float(y / n), float(z / n), float(w / n)};
    }

    Quat conjugate() const { return {-x, -y, -z, w}; }

    Quat operator*(const Quat& o) const {
        return {
            w * o.x + x * o.w + y * o.z - z * o.y,
            w * o.y - x * o.z + y * o.w + z * o.x,
            w * o.z + x * o.y - y * o.x + z * o.w,
            w * o.w - x * o.x - y * o.y - z * o.z
        };
    }

    Vec3 rotate(const Vec3& v) const {
        const Vec3 u{x, y, z};
        const Vec3 t = u.cross(v) * 2.0f;
        return v + t * w + u.cross(t);
    }

    static Quat fromAxisAngle(const Vec3& axis, float radians) {
        const Vec3 a = axis.normalized();
        const float half = 0.5f * radians;
        const float s = std::sin(half);
        const float c = std::cos(half);
        return Quat{a.x * s, a.y * s, a.z * s, c}.normalized();
    }

    static Quat fromBasis(const Vec3& bx, const Vec3& by, const Vec3& bz) {
        const float trace = bx.x + by.y + bz.z;
        Quat q{};
        if (trace > 0.0f) {
            const float s = std::sqrt(trace + 1.0f) * 2.0f;
            q = {(by.z - bz.y) / s, (bz.x - bx.z) / s, (bx.y - by.x) / s, 0.25f * s};
        } else if (bx.x > by.y && bx.x > bz.z) {
            const float s = std::sqrt(1.0f + bx.x - by.y - bz.z) * 2.0f;
            q = {0.25f * s, (by.x + bx.y) / s, (bz.x + bx.z) / s, (by.z - bz.y) / s};
        } else if (by.y > bz.z) {
            const float s = std::sqrt(1.0f + by.y - bx.x - bz.z) * 2.0f;
            q = {(by.x + bx.y) / s, 0.25f * s, (bz.y + by.z) / s, (bz.x - bx.z) / s};
        } else {
            const float s = std::sqrt(1.0f + bz.z - bx.x - by.y) * 2.0f;
            q = {(bz.x + bx.z) / s, (bz.y + by.z) / s, 0.25f * s, (bx.y - by.x) / s};
        }
        return q.normalized();
    }

    // Orientation whose local +Z points along backTowardViewer (panel front normal)
    // with zero roll relative to worldUp (+Y).
    static Quat facing(const Vec3& backTowardViewer, const Vec3& worldUp = {0.0f, 1.0f, 0.0f}) {
        Vec3 z = backTowardViewer.normalized();
        if (z.length() < 1e-6f) {
            z = {0.0f, 0.0f, 1.0f};
        }
        Vec3 x = worldUp.cross(z);
        if (x.length() < 1e-5f) {
            x = {1.0f, 0.0f, 0.0f};
        } else {
            x = x.normalized();
        }
        const Vec3 y = z.cross(x).normalized();
        return fromBasis(x, y, z);
    }
};

struct Pose3 {
    Vec3 position{};
    Quat rotation = Quat::identity();

    static Pose3 identity() { return {}; }
    static Pose3 fromXr(const XrPosef& p) {
        return {{p.position.x, p.position.y, p.position.z},
                {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}};
    }
    XrPosef toXr() const {
        XrPosef out{};
        out.position = {position.x, position.y, position.z};
        out.orientation = {rotation.x, rotation.y, rotation.z, rotation.w};
        return out;
    }

    Vec3 transformPoint(const Vec3& local) const {
        return position + rotation.rotate(local);
    }

    Pose3 operator*(const Pose3& child) const {
        return {position + rotation.rotate(child.position), (rotation * child.rotation).normalized()};
    }

    Pose3 inverse() const {
        const Quat invR = rotation.conjugate();
        return {-(invR.rotate(position)), invR};
    }
};

// Column-major 4x4 matrix matching OpenGL ES uniform mat4 layout: m[col * 4 + row].
struct Mat4 {
    std::array<float, 16> m{};

    static Mat4 identity() {
        Mat4 r;
        r.m = {
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, 0, 1
        };
        return r;
    }
};

inline Mat4 multiply(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a.m[k * 4 + row] * b.m[col * 4 + k];
            }
            r.m[col * 4 + row] = sum;
        }
    }
    return r;
}

inline std::array<float, 4> transformVec4(const Mat4& a, float x, float y, float z, float w = 1.0f) {
    std::array<float, 4> out{};
    for (int row = 0; row < 4; ++row) {
        out[row] = a.m[0 + row] * x + a.m[4 + row] * y + a.m[8 + row] * z + a.m[12 + row] * w;
    }
    return out;
}

inline Mat4 poseMatrix(const Pose3& p, float sx = 1.0f, float sy = 1.0f, float sz = 1.0f) {
    const Vec3 bx = p.rotation.rotate({1.0f, 0.0f, 0.0f}) * sx;
    const Vec3 by = p.rotation.rotate({0.0f, 1.0f, 0.0f}) * sy;
    const Vec3 bz = p.rotation.rotate({0.0f, 0.0f, 1.0f}) * sz;
    Mat4 r{};
    r.m = {
        bx.x, bx.y, bx.z, 0.0f,
        by.x, by.y, by.z, 0.0f,
        bz.x, bz.y, bz.z, 0.0f,
        p.position.x, p.position.y, p.position.z, 1.0f
    };
    return r;
}

inline Mat4 poseMatrix(const XrPosef& p) {
    return poseMatrix(Pose3::fromXr(p), 1.0f, 1.0f, 1.0f);
}

inline Mat4 inverseRigid(const Mat4& a) {
    Mat4 r{};
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row) {
            r.m[col * 4 + row] = a.m[row * 4 + col];
        }
    }
    for (int row = 0; row < 3; ++row) {
        r.m[12 + row] = -(r.m[row] * a.m[12] + r.m[4 + row] * a.m[13] + r.m[8 + row] * a.m[14]);
    }
    r.m[15] = 1.0f;
    return r;
}

// RayNeo X3 Pro runtime 1.1.7.9 returns angleLeft and angleDown as POSITIVE magnitudes
// (observed left 0.2007, right 0.2229, up 0.1556, down 0.1620 rad), violating OpenXR's
// negative left/down sign convention. When both horizontal (or both vertical) angles are
// positive, negate left (or down) for render projection only. Keep raw FOV for xrEndFrame.
inline XrFovf fixRayNeoFov(const XrFovf& raw, bool* reinterpreted = nullptr) {
    XrFovf fov = raw;
    if (fov.angleLeft > 0.0f && fov.angleRight > 0.0f) {
        fov.angleLeft = -fov.angleLeft;
    }
    if (fov.angleUp > 0.0f && fov.angleDown > 0.0f) {
        fov.angleDown = -fov.angleDown;
    }
    if (reinterpreted) {
        *reinterpreted = (fov.angleLeft != raw.angleLeft) || (fov.angleDown != raw.angleDown);
    }
    return fov;
}

// OpenGL ES projection matrix (clip Z in [-w, w]), matching XrMatrix4x4f_CreateProjectionFov.
inline Mat4 createProjectionFov(const XrFovf& fov, float nearZ, float farZ) {
    const float l = std::tan(fov.angleLeft);
    const float r = std::tan(fov.angleRight);
    const float u = std::tan(fov.angleUp);
    const float d = std::tan(fov.angleDown);
    const float w = r - l;
    const float h = u - d;
    Mat4 p{};
    p.m = {
        2.0f / w, 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f / h, 0.0f, 0.0f,
        (r + l) / w, (u + d) / h, -(farZ + nearZ) / (farZ - nearZ), -1.0f,
        0.0f, 0.0f, -2.0f * farZ * nearZ / (farZ - nearZ), 0.0f
    };
    return p;
}

// LOCAL -> eye view matrix: inverse(headInLocal * eyeInView).
inline Mat4 computeEyeViewMatrix(const XrPosef& headInLocal, const XrPosef& eyeInView) {
    return inverseRigid(multiply(poseMatrix(headInLocal), poseMatrix(eyeInView)));
}

// Head position combined with the average eye-in-VIEW orientation so "straight ahead"
// matches the physical display axis (~10.8 deg downward pitch on RayNeo X3 Pro).
inline Pose3 computeDisplayPose(const XrPosef& headInLocal,
                                const XrPosef& leftEyeInView,
                                const XrPosef& rightEyeInView) {
    const Pose3 head = Pose3::fromXr(headInLocal);
    const Quat a = Quat{leftEyeInView.orientation.x, leftEyeInView.orientation.y,
                        leftEyeInView.orientation.z, leftEyeInView.orientation.w}.normalized();
    Quat b = Quat{rightEyeInView.orientation.x, rightEyeInView.orientation.y,
                  rightEyeInView.orientation.z, rightEyeInView.orientation.w}.normalized();
    const float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    const Quat avgEye = Quat{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w}.normalized();
    return {head.position, (head.rotation * avgEye).normalized()};
}

inline bool isPoseFinite(const XrPosef& p) {
    const float vals[7] = {
        p.position.x, p.position.y, p.position.z,
        p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w
    };
    for (float v : vals) {
        if (!std::isfinite(v)) return false;
    }
    return true;
}

inline bool isPoseUnitQuaternion(const XrPosef& p, double tol = 1e-3) {
    if (!isPoseFinite(p)) return false;
    const double n = std::sqrt(
        double(p.orientation.x) * p.orientation.x +
        double(p.orientation.y) * p.orientation.y +
        double(p.orientation.z) * p.orientation.z +
        double(p.orientation.w) * p.orientation.w);
    return std::fabs(n - 1.0) <= tol;
}

inline bool sameRawPose(const XrPosef& a, const XrPosef& b) {
    return std::memcmp(&a, &b, sizeof(XrPosef)) == 0;
}

constexpr uint64_t kAllFourLocationFlags =
    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
    XR_SPACE_LOCATION_POSITION_VALID_BIT |
    XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT |
    XR_SPACE_LOCATION_POSITION_TRACKED_BIT;

enum class SampleQuality : int32_t {
    USABLE = 0,
    WARMING_UP = 1,
    STALE_START = 2,
    FLAGS_INCOMPLETE = 3,
    NON_FINITE = 4,
    NON_UNIT_QUATERNION = 5,
    JUMP = 6,
    LOCATE_FAILED = 7,
};

enum class TrackingStatus : int32_t {
    WARMING_UP = 0,     // Session starting or recovering before warmup completes
    TRACKING = 1,       // Usable 6DoF poses, no recent discontinuity
    DEGRADED_JUMP = 2,  // Usable poses resumed, but a discontinuity/jump occurred
    TRACKING_LOST = 3,  // Tracking failed/invalid after previously tracking
};

struct TrackingGateConfig {
    int64_t warmupWindowNs = 300000000LL;       // 300 ms uninterrupted clean run
    int32_t warmupMinSamples = 10;              // >= 10 clean samples
    double unitTolerance = 1e-3;                // |norm(q) - 1| <= 1e-3
    double maxLinearSpeedMps = 4.0;             // m/s threshold for discontinuity
    double linearSlackM = 0.02;                 // 2 cm slack
    double maxAngularSpeedDegPerS = 1000.0;     // deg/s threshold
    double angularSlackDeg = 5.0;               // 5 deg slack
    int64_t degradedHoldNs = 5000000000LL;      // 5 s jump warning unless recentered
};

struct PoseObservation {
    bool located = false;
    int64_t hostReceiptNs = 0;
    uint64_t locationFlags = 0;
    XrPosef pose{};
};

struct TrackingDecision {
    SampleQuality quality = SampleQuality::WARMING_UP;
    TrackingStatus status = TrackingStatus::WARMING_UP;
    bool usable = false;
    bool jumpDetected = false;
    float jumpDistanceMeters = 0.0f;
    int32_t jumpCount = 0;
};

// Per-session stability and honesty gate. Reset completely on every new session epoch.
class TrackingGate {
public:
    explicit TrackingGate(TrackingGateConfig cfg = {}) : config_(cfg) {}

    void reset(int32_t sessionEpoch) {
        epoch_ = sessionEpoch;
        hasFirst_ = false;
        staleOver_ = false;
        hasPrevious_ = false;
        hasCleanSince_ = false;
        cleanSinceNs_ = 0;
        cleanCount_ = 0;
        everUsable_ = false;
        hasLastJump_ = false;
        lastJumpNs_ = 0;
        jumpCount_ = 0;
        lastJumpMeters_ = 0.0f;
        status_ = TrackingStatus::WARMING_UP;
    }

    void acknowledgeRecenter() {
        hasLastJump_ = false;
        if (status_ == TrackingStatus::DEGRADED_JUMP) {
            status_ = TrackingStatus::TRACKING;
        }
    }

    TrackingDecision classify(const PoseObservation& obs) {
        TrackingDecision out{};
        if (!obs.located) {
            resetCleanRun(false, obs);
            out.quality = SampleQuality::LOCATE_FAILED;
            status_ = everUsable_ ? TrackingStatus::TRACKING_LOST : TrackingStatus::WARMING_UP;
            out.status = status_;
            out.jumpCount = jumpCount_;
            return out;
        }

        if (!hasFirst_) {
            firstPose_ = obs.pose;
            hasFirst_ = true;
        }

        const bool finite = isPoseFinite(obs.pose);
        const bool sameAsFirst = sameRawPose(obs.pose, firstPose_);
        bool rejected = false;
        SampleQuality rejectReason = SampleQuality::WARMING_UP;
        float jumpDist = 0.0f;

        if ((obs.locationFlags & kAllFourLocationFlags) != kAllFourLocationFlags) {
            rejected = true;
            rejectReason = SampleQuality::FLAGS_INCOMPLETE;
        } else if (!finite) {
            rejected = true;
            rejectReason = SampleQuality::NON_FINITE;
        } else if (!isPoseUnitQuaternion(obs.pose, config_.unitTolerance)) {
            rejected = true;
            rejectReason = SampleQuality::NON_UNIT_QUATERNION;
        } else if (!staleOver_ && hasPrevious_ && sameAsFirst) {
            rejected = true;
            rejectReason = SampleQuality::STALE_START;
        } else if (checkJump(obs, &jumpDist)) {
            rejected = true;
            rejectReason = SampleQuality::JUMP;
        }

        if (finite && !sameAsFirst) {
            staleOver_ = true;
        }

        if (rejected) {
            if (rejectReason == SampleQuality::JUMP && everUsable_) {
                ++jumpCount_;
                hasLastJump_ = true;
                lastJumpNs_ = obs.hostReceiptNs;
                lastJumpMeters_ = jumpDist;
                out.jumpDetected = true;
                out.jumpDistanceMeters = jumpDist;
            }
            resetCleanRun(rejectReason == SampleQuality::JUMP, obs);
            out.quality = rejectReason;
            if (everUsable_) {
                status_ = (rejectReason == SampleQuality::JUMP)
                    ? TrackingStatus::DEGRADED_JUMP
                    : TrackingStatus::TRACKING_LOST;
            } else {
                status_ = TrackingStatus::WARMING_UP;
            }
            out.status = status_;
            out.jumpCount = jumpCount_;
            return out;
        }

        previousPose_ = obs.pose;
        previousReceiptNs_ = obs.hostReceiptNs;
        hasPrevious_ = true;

        if (!hasCleanSince_) {
            cleanSinceNs_ = obs.hostReceiptNs;
            hasCleanSince_ = true;
        }
        ++cleanCount_;

        const bool warmedUp = (obs.hostReceiptNs - cleanSinceNs_ >= config_.warmupWindowNs) &&
                              (cleanCount_ >= config_.warmupMinSamples);
        if (!warmedUp) {
            out.quality = SampleQuality::WARMING_UP;
            status_ = everUsable_
                ? (isRecentJump(obs.hostReceiptNs) ? TrackingStatus::DEGRADED_JUMP : TrackingStatus::TRACKING_LOST)
                : TrackingStatus::WARMING_UP;
            out.status = status_;
            out.jumpCount = jumpCount_;
            return out;
        }

        everUsable_ = true;
        out.quality = SampleQuality::USABLE;
        out.usable = true;
        status_ = isRecentJump(obs.hostReceiptNs) ? TrackingStatus::DEGRADED_JUMP : TrackingStatus::TRACKING;
        out.status = status_;
        out.jumpCount = jumpCount_;
        out.jumpDistanceMeters = lastJumpMeters_;
        return out;
    }

    int32_t sessionEpoch() const { return epoch_; }
    int32_t jumpCount() const { return jumpCount_; }
    TrackingStatus status() const { return status_; }

private:
    bool isRecentJump(int64_t nowNs) const {
        return hasLastJump_ && (nowNs - lastJumpNs_ < config_.degradedHoldNs);
    }

    void resetCleanRun(bool keepPreviousAsJumpReference, const PoseObservation& obs) {
        hasCleanSince_ = false;
        cleanSinceNs_ = 0;
        cleanCount_ = 0;
        if (keepPreviousAsJumpReference) {
            previousPose_ = obs.pose;
            previousReceiptNs_ = obs.hostReceiptNs;
            hasPrevious_ = true;
        } else {
            hasPrevious_ = false;
        }
    }

    bool checkJump(const PoseObservation& obs, float* outDist) const {
        if (!hasPrevious_) return false;
        const int64_t dtNs = std::max<int64_t>(obs.hostReceiptNs - previousReceiptNs_, 1000000LL);
        const double dt = double(dtNs) / 1e9;
        const double dx = double(obs.pose.position.x) - previousPose_.position.x;
        const double dy = double(obs.pose.position.y) - previousPose_.position.y;
        const double dz = double(obs.pose.position.z) - previousPose_.position.z;
        const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (outDist) *outDist = float(dist);
        if (dist > config_.maxLinearSpeedMps * dt + config_.linearSlackM) {
            return true;
        }
        const double dot = std::fabs(
            double(previousPose_.orientation.x) * obs.pose.orientation.x +
            double(previousPose_.orientation.y) * obs.pose.orientation.y +
            double(previousPose_.orientation.z) * obs.pose.orientation.z +
            double(previousPose_.orientation.w) * obs.pose.orientation.w);
        const double clamped = std::min(1.0, dot);
        const double angleDeg = 2.0 * std::acos(clamped) * (180.0 / 3.14159265358979323846);
        return angleDeg > config_.maxAngularSpeedDegPerS * dt + config_.angularSlackDeg;
    }

    TrackingGateConfig config_;
    int32_t epoch_ = 0;
    bool hasFirst_ = false;
    bool staleOver_ = false;
    XrPosef firstPose_{};
    bool hasPrevious_ = false;
    XrPosef previousPose_{};
    int64_t previousReceiptNs_ = 0;
    bool hasCleanSince_ = false;
    int64_t cleanSinceNs_ = 0;
    int32_t cleanCount_ = 0;
    bool everUsable_ = false;
    bool hasLastJump_ = false;
    int64_t lastJumpNs_ = 0;
    int32_t jumpCount_ = 0;
    float lastJumpMeters_ = 0.0f;
    TrackingStatus status_ = TrackingStatus::WARMING_UP;
};

struct PanelHit {
    bool hit = false;
    float distanceMeters = 0.0f;
    Vec3 worldPoint{};
    float u = 0.0f;  // 0.0 left -> 1.0 right
    float v = 0.0f;  // 0.0 top  -> 1.0 bottom
};

struct HostPixel {
    int32_t x = 0;
    int32_t y = 0;
};

inline HostPixel uvToHostPixel(float u, float v, int32_t videoWidth, int32_t videoHeight) {
    if (videoWidth <= 0 || videoHeight <= 0) {
        return {0, 0};
    }
    const int32_t x = std::clamp<int32_t>(int32_t(std::floor(u * float(videoWidth))), 0, videoWidth - 1);
    const int32_t y = std::clamp<int32_t>(int32_t(std::floor(v * float(videoHeight))), 0, videoHeight - 1);
    return {x, y};
}

// World-fixed desktop panel in OpenXR LOCAL space.
// - Anchors once on the first USABLE pose of a session epoch, or on recenter().
// - Keeps world pose constant during ordinary head movement (6DoF parallax & lean-in).
// - Width and distance are adjusted independently: changing width does not move center
//   or distance; changing distance moves along the anchor ray without changing width.
class WorldPanelState {
public:
    static constexpr float kMinWidthMeters = 0.35f;
    static constexpr float kMaxWidthMeters = 3.00f;
    static constexpr float kMinDistanceMeters = 0.45f;
    static constexpr float kMaxDistanceMeters = 4.00f;

    WorldPanelState(float widthMeters = 0.90f, float distanceMeters = 1.00f, float aspectHeightOverWidth = 9.0f / 16.0f)
        : widthMeters_(clampWidth(widthMeters)),
          distanceMeters_(clampDistance(distanceMeters)),
          aspect_(aspectHeightOverWidth > 0.01f ? aspectHeightOverWidth : (9.0f / 16.0f)) {}

    void resetForNewSession(int32_t newEpoch) {
        sessionEpoch_ = newEpoch;
        anchored_ = false;
        recenterPending_ = false;
        anchorOrigin_ = {};
        anchorDirection_ = {0.0f, 0.0f, -1.0f};
        panelPose_ = Pose3::identity();
    }

    void setVideoDimensions(int32_t videoWidth, int32_t videoHeight) {
        if (videoWidth > 0 && videoHeight > 0) {
            aspect_ = float(videoHeight) / float(videoWidth);
        }
    }

    void requestRecenter() {
        recenterPending_ = true;
    }

    void setWidthMeters(float widthMeters) {
        widthMeters_ = clampWidth(widthMeters);
    }

    void adjustWidthMeters(float deltaMeters) {
        setWidthMeters(widthMeters_ + deltaMeters);
    }

    void setDistanceMeters(float distanceMeters) {
        distanceMeters_ = clampDistance(distanceMeters);
        if (anchored_) {
            panelPose_.position = anchorOrigin_ + anchorDirection_ * distanceMeters_;
        }
    }

    void adjustDistanceMeters(float deltaMeters) {
        setDistanceMeters(distanceMeters_ + deltaMeters);
    }

    // Call once per frame with the display pose (head position + display axis rotation)
    // when tracking is USABLE. Anchors on first usable pose or explicit recenter only.
    // Returns true if the panel was anchored/recentered on this call.
    bool onUsableDisplayPose(const Pose3& displayPose, int32_t poseEpoch) {
        if (poseEpoch != sessionEpoch_) {
            resetForNewSession(poseEpoch);
        }
        if (!anchored_ || recenterPending_) {
            anchorAt(displayPose);
            recenterPending_ = false;
            return true;
        }
        return false;
    }

    bool isAnchored() const { return anchored_; }
    int32_t sessionEpoch() const { return sessionEpoch_; }
    float widthMeters() const { return widthMeters_; }
    float heightMeters() const { return widthMeters_ * aspect_; }
    float distanceMeters() const { return distanceMeters_; }
    float aspectHeightOverWidth() const { return aspect_; }
    const Pose3& pose() const { return panelPose_; }
    const Vec3& anchorOrigin() const { return anchorOrigin_; }
    const Vec3& anchorDirection() const { return anchorDirection_; }

    // Model matrix for a unit quad [-0.5, +0.5] x [-0.5, +0.5] in z = 0.
    Mat4 modelMatrix() const {
        return poseMatrix(panelPose_, widthMeters_, heightMeters(), 1.0f);
    }

    // World coordinates of corners: 0=TL, 1=TR, 2=BL, 3=BR.
    std::array<Vec3, 4> worldCorners() const {
        const float hw = 0.5f * widthMeters_;
        const float hh = 0.5f * heightMeters();
        return {{
            panelPose_.transformPoint({-hw, +hh, 0.0f}),  // Top-Left
            panelPose_.transformPoint({+hw, +hh, 0.0f}),  // Top-Right
            panelPose_.transformPoint({-hw, -hh, 0.0f}),  // Bottom-Left
            panelPose_.transformPoint({+hw, -hh, 0.0f}),  // Bottom-Right
        }};
    }

    // Raycast from origin along dir onto the front (+Z) side of the world-fixed panel.
    PanelHit raycast(const Vec3& rayOrigin, const Vec3& rayDir) const {
        PanelHit out{};
        if (!anchored_ || widthMeters_ <= 0.0f || heightMeters() <= 0.0f) {
            return out;
        }
        const Vec3 dir = rayDir.normalized();
        if (dir.length() < 1e-6f) {
            return out;
        }
        const Vec3 normal = panelPose_.rotation.rotate({0.0f, 0.0f, 1.0f});
        const float denom = dir.dot(normal);
        if (denom > -1e-6f) {
            // Parallel or viewing panel from behind
            return out;
        }
        const float t = (panelPose_.position - rayOrigin).dot(normal) / denom;
        if (t < 0.0f) {
            return out;
        }
        const Vec3 hitPoint = rayOrigin + dir * t;
        const Vec3 local = panelPose_.inverse().transformPoint(hitPoint);
        const float hw = 0.5f * widthMeters_;
        const float hh = 0.5f * heightMeters();
        if (std::fabs(local.x) > hw || std::fabs(local.y) > hh) {
            return out;
        }
        out.hit = true;
        out.distanceMeters = t;
        out.worldPoint = hitPoint;
        out.u = local.x / widthMeters_ + 0.5f;
        out.v = 0.5f - local.y / heightMeters();
        return out;
    }

private:
    static float clampWidth(float w) {
        if (!std::isfinite(w)) return 0.90f;
        return std::clamp(w, kMinWidthMeters, kMaxWidthMeters);
    }

    static float clampDistance(float d) {
        if (!std::isfinite(d)) return 1.00f;
        return std::clamp(d, kMinDistanceMeters, kMaxDistanceMeters);
    }

    void anchorAt(const Pose3& displayPose) {
        anchorOrigin_ = displayPose.position;
        Vec3 forward = displayPose.rotation.rotate({0.0f, 0.0f, -1.0f}).normalized();
        if (forward.length() < 1e-6f) {
            forward = {0.0f, 0.0f, -1.0f};
        }
        anchorDirection_ = forward;
        panelPose_.position = anchorOrigin_ + anchorDirection_ * distanceMeters_;
        // Face straight back toward the viewer with zero roll relative to gravity (+Y).
        panelPose_.rotation = Quat::facing(-anchorDirection_, {0.0f, 1.0f, 0.0f});
        anchored_ = true;
    }

    int32_t sessionEpoch_ = 0;
    bool anchored_ = false;
    bool recenterPending_ = false;
    float widthMeters_ = 0.90f;
    float distanceMeters_ = 1.00f;
    float aspect_ = 9.0f / 16.0f;
    Vec3 anchorOrigin_{};
    Vec3 anchorDirection_{0.0f, 0.0f, -1.0f};
    Pose3 panelPose_ = Pose3::identity();
};

}  // namespace rayneoxr
