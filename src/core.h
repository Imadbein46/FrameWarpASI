// Pure logic: no Windows, no graphics. Everything here is tested by tests/core_test.cpp.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace core {

constexpr float kPi = 3.14159265358979f;

// Running total of mouse counts over time, so "where did the mouse point at time t" can be asked.
class MouseHistory {
public:
    struct Sample { uint64_t us; int64_t x, y; };
    void add(uint64_t us, long dx, long dy) {
        const Sample last = latest();
        ring_[++count_ % kSize] = {us, last.x + dx, last.y + dy};
    }
    Sample latest() const { return ring_[count_ % kSize]; }
    // The totals as they were at `us` (the oldest still held if `us` is older than that).
    Sample at(uint64_t us) const {
        const uint64_t oldest = count_ >= kSize ? count_ - kSize + 1 : 0;
        for (uint64_t i = count_; i > oldest; --i)
            if (ring_[i % kSize].us <= us) return ring_[i % kSize];
        return ring_[oldest % kSize];
    }
private:
    static constexpr uint64_t kSize = 8192;
    Sample ring_[kSize] = {};
    uint64_t count_ = 0;
};

struct Cameras { float renderedView[16], targetView[16], projection[16]; };

// Row-major, row-vector, x right, y up, z forward. yaw > 0 turns right, pitch > 0 looks down.
// The drawn camera is taken as level and at the origin: the warp is rotation only, so depth does not matter.
// orbit > 0 models a third-person camera that swings round a point `orbit` units in front of it (the character):
// the point stays where it is on screen and the picture is warped as the camera moves on its circle.
// Units are arbitrary; only the ratio to the depth given by depthAt() counts.
inline Cameras makeCameras(float yaw, float pitch, float horizontalFovDeg, float aspect, float orbit = 0.0f) {
    Cameras c{};
    for (int i = 0; i < 4; ++i) c.renderedView[i * 5] = c.targetView[i * 5] = 1.0f;
    const float sy = std::sin(yaw), cy = std::cos(yaw), sp = std::sin(pitch), cp = std::cos(pitch);
    const float right[3] = {cy, 0, -sy}, up[3] = {sy * sp, cp, cy * sp}, fwd[3] = {sy * cp, -sp, cy * cp};
    for (int row = 0; row < 3; ++row) {
        c.targetView[row * 4 + 0] = right[row];
        c.targetView[row * 4 + 1] = up[row];
        c.targetView[row * 4 + 2] = fwd[row];
    }
    // The camera sits at (pivot - forward * orbit): its offset along its own axes is always (0, 0, -orbit).
    c.renderedView[14] = c.targetView[14] = orbit;
    const float xs = 1.0f / std::tan(horizontalFovDeg * kPi / 360.0f), n = 0.1f, f = 1000.0f;
    c.projection[0] = xs;
    c.projection[5] = xs * aspect;
    c.projection[10] = f / (f - n);
    c.projection[11] = 1.0f;
    c.projection[14] = -n * f / (f - n);
    return c;
}

// Depth-buffer value (the projection of makeCameras) for a point `z` units in front of the camera.
inline float depthAt(float z) {
    const float n = 0.1f, f = 1000.0f;
    return f / (f - n) - n * f / (f - n) / z;
}

// Where a third-person character is on screen, for the stand-in depth: an ellipse, in fractions of the screen.
struct Region { float cx = 0.55f, cy = 0.62f, rx = 0.09f, ry = 0.28f; };

// Stand-in depth of the pixel at (u, v), 0..1: the character at the orbit distance, everything else far away.
// First person (orbit == 0): flat, since a turn on the spot does not need depth.
inline float depthForPixel(float u, float v, float orbit, const Region& r) {
    if (orbit <= 0.0f) return 0.5f;
    const float dx = (u - r.cx) / r.rx, dy = (v - r.cy) / r.ry;
    return depthAt(dx * dx + dy * dy < 1.0f ? orbit : orbit * 200.0f);
}

// Mouse counts to radians, limited so that a wrong sensitivity or a mouse spike cannot throw the picture away.
inline float countsToAngle(int64_t counts, float degreesPerCount, float limitDeg = 20.0f) {
    const float deg = std::clamp(static_cast<float>(counts) * degreesPerCount, -limitDeg, limitDeg);
    return deg * kPi / 180.0f;
}

// Calibration: the person turned exactly 360 degrees. 0 if too few counts to be believed.
inline float degreesPerCountFromFullTurn(int64_t counts) {
    const int64_t n = counts < 0 ? -counts : counts;
    return n >= 200 ? 360.0f / static_cast<float>(n) : 0.0f;
}
// Mice and games give 0.005 to 0.15; outside that the counts were not the mouse turning the camera.
inline bool plausibleSensitivity(float degreesPerCount) { return degreesPerCount >= 0.003f && degreesPerCount <= 0.15f; }

class FrameStats {
public:
    static constexpr int kSize = 240;
    void add(float ms) {
        ms_[next_] = ms;
        next_ = (next_ + 1) % kSize;
        if (count_ < kSize) ++count_;
    }
    float averageMs() const {
        float sum = 0;
        for (int i = 0; i < count_; ++i) sum += ms_[i];
        return count_ ? sum / count_ : 0.0f;
    }
    float fps() const { const float a = averageMs(); return a > 0 ? 1000.0f / a : 0.0f; }
    // fps of the slowest 1% of the frames held.
    float onePercentLow() const {
        if (!count_) return 0;
        float sorted[kSize];
        std::memcpy(sorted, ms_, sizeof(float) * count_);
        std::sort(sorted, sorted + count_);
        const float worst = sorted[(count_ - 1) * 99 / 100];
        return worst > 0 ? 1000.0f / worst : 0.0f;
    }
    const float* values() const { return ms_; }
    int count() const { return count_; }
    int offset() const { return count_ < kSize ? 0 : next_; }
private:
    float ms_[kSize] = {};
    int next_ = 0, count_ = 0;
};

}  // namespace core
