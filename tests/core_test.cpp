#include "../src/core.h"
#include <cassert>
#include <cstdio>
using namespace core;
static void mul(const float* v, const float* m, float* o) {
    for (int k = 0; k < 4; ++k) o[k] = v[0] * m[k] + v[1] * m[4 + k] + v[2] * m[8 + k] + v[3] * m[12 + k];
}
int main() {
    static MouseHistory h;
    assert(h.at(100).x == 0);
    h.add(10, 5, 1); h.add(20, 5, -3);
    assert(h.at(5).x == 0 && h.at(10).x == 5 && h.at(15).x == 5 && h.at(99).x == 10 && h.latest().y == -2);
    for (int i = 0; i < 10000; ++i) h.add(100 + i, 1, 0);
    assert(h.latest().x == 10010 && h.at(0).x > 0 && h.at(100 + 9000).x == 9011);

    const float ahead[4] = {0, 0, 10, 1};
    float v[4];
    Cameras c = makeCameras(0.1f, 0, 90, 16.0f / 9);
    mul(ahead, c.targetView, v); assert(v[0] < 0 && std::fabs(v[1]) < 1e-5f);  // turn right: the point goes left
    c = makeCameras(0, 0.1f, 90, 16.0f / 9);
    mul(ahead, c.targetView, v); assert(v[1] > 0);                             // look down: the point goes up
    c = makeCameras(0.3f, -0.2f, 103, 16.0f / 9);
    for (int a = 0; a < 3; ++a)
        for (int b = 0; b < 3; ++b) {                                          // the view stays a rotation
            float d = 0;
            for (int r = 0; r < 3; ++r) d += c.targetView[r * 4 + a] * c.targetView[r * 4 + b];
            assert(std::fabs(d - (a == b)) < 1e-5f);
        }
    assert(std::fabs(makeCameras(0, 0, 90, 2).projection[0] - 1) < 1e-5f);
    assert(countsToAngle(1000000, 1, 20) < 0.35f && countsToAngle(-10, 0.5f) < 0);
    assert(degreesPerCountFromFullTurn(50) == 0 && std::fabs(degreesPerCountFromFullTurn(-3600) - 0.1f) < 1e-6f);

    // Third person: the pivot stays where it is on screen; a far point moves as in a plain turn.
    {
        auto project = [](const float* view, const float* proj, float x, float y, float z, float out[2]) {
            float v[4]; const float p[4] = {x, y, z, 1};
            mul(p, view, v);
            float c[4]; mul(v, proj, c);
            out[0] = c[0] / c[3]; out[1] = c[1] / c[3];
        };
        const Cameras o = makeCameras(0.4f, -0.2f, 90, 16.0f / 9, 3.0f);
        float a[2], b[2];
        project(o.renderedView, o.projection, 0, 0, 0, a);
        project(o.targetView, o.projection, 0, 0, 0, b);
        assert(std::fabs(a[0] - b[0]) < 1e-5f && std::fabs(a[1] - b[1]) < 1e-5f);
        assert(std::fabs(a[0]) < 1e-5f && std::fabs(a[1]) < 1e-5f);                 // and it is in the middle
        const Cameras plain = makeCameras(0.4f, -0.2f, 90, 16.0f / 9);
        project(o.targetView, o.projection, 5000, 100, 40000, a);                  // far away: parallax is negligible
        project(plain.targetView, plain.projection, 5000, 100, 40000, b);
        assert(std::fabs(a[0] - b[0]) < 0.01f && std::fabs(a[1] - b[1]) < 0.01f);
        project(o.targetView, o.projection, 2, 0, 0, a);                           // beside the pivot: it does move
        project(o.renderedView, o.projection, 2, 0, 0, b);
        assert(std::fabs(a[0] - b[0]) > 0.05f);
        for (int i = 0; i < 16; ++i) assert(o.renderedView[i] == (i == 14 ? 3.0f : (i % 5 == 0 ? 1.0f : 0.0f)));
    }
    assert(std::fabs(depthAt(0.1f)) < 1e-4f && std::fabs(depthAt(1000.0f) - 1.0f) < 1e-4f && depthAt(3) < depthAt(600));
    {
        Region r;
        assert(depthForPixel(0.1f, 0.1f, 0, r) == 0.5f);
        assert(depthForPixel(r.cx, r.cy, 3, r) == depthAt(3) && depthForPixel(0.05f, 0.05f, 3, r) == depthAt(600));
    }
    assert(plausibleSensitivity(0.022f) && !plausibleSensitivity(0.309f) && !plausibleSensitivity(1.16f) && !plausibleSensitivity(0.0f));

    FrameStats s;
    assert(s.fps() == 0 && s.onePercentLow() == 0);
    for (int i = 0; i < 1000; ++i) s.add(10);
    assert(std::fabs(s.fps() - 100) < 0.01f && s.count() == FrameStats::kSize);
    for (int i = 0; i < 5; ++i) s.add(50);
    assert(std::fabs(s.onePercentLow() - 20) < 0.01f);
    std::puts("core: all tests passed");
}
