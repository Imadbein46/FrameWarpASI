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

    FrameStats s;
    assert(s.fps() == 0 && s.onePercentLow() == 0);
    for (int i = 0; i < 1000; ++i) s.add(10);
    assert(std::fabs(s.fps() - 100) < 0.01f && s.count() == FrameStats::kSize);
    for (int i = 0; i < 5; ++i) s.add(50);
    assert(std::fabs(s.onePercentLow() - 20) < 0.01f);
    std::puts("core: all tests passed");
}
