// box_stack_test.cpp - boxes of a grade stick that share a face.
#include "box_stack.h"
#include "test.h"

#include <map>

struct Rows {
    std::vector<float> f;
    // a box of the size w x h x d, its middle y up a stick that stands at (x, z) and leans by t
    void add(float x, float y, float z, float w, float h, float d, float t) {
        const float c = std::cos(t), s = std::sin(t), l[3] = {w, h, d};
        const float ax[3][3] = {{c, s, 0}, {-s, c, 0}, {0, 0, 1}};
        const size_t o = f.size();
        f.resize(o + boxes::kRow, 0.5f);
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) f[o + 4 * i + j] = ax[j][i] * l[j];
        f[o + 3] = x - s * y; f[o + 7] = c * y - 1.6f; f[o + 11] = z;
    }
    std::map<int, float> run() {  // row -> its new width
        std::map<int, float> r;
        std::vector<boxes::Box> work;
        boxes::spread(f.data(), (int)(f.size() / boxes::kRow), work, [&](int row, const float *m) { r[row] = std::sqrt(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]); });
        return r;
    }
};

TEST(grade_stick_bands_and_knot_get_a_step_each) {
    for (float lean : {0.0f, 0.3f}) {
        Rows r;
        r.add(20, 0.60f, 5, 0.040f, 1.200f, 0.020f, lean);  // the stick
        r.add(20, 1.00f, 5, 0.046f, 0.100f, 0.026f, lean);  // two bands that overlap by 6 mm
        r.add(20, 1.094f, 5, 0.046f, 0.100f, 0.026f, lean);
        r.add(20, 1.10f, 5, 0.046f, 0.030f, 0.026f, lean);  // the knot, inside the upper one
        const auto w = r.run();
        CHECK(w.size() == 2 && !w.count(0) && !w.count(1));
        CHECK(w.count(2) && w.count(3) && std::fabs(w.at(2) - 0.0475f) < 1e-4f && std::fabs(w.at(3) - 0.049f) < 1e-4f);
    }
}

TEST(other_boxes_keep_their_size) {
    Rows r;
    r.add(3, 1, 0, 0.5f, 1.0f, 0.5f, 0); r.add(3, 1.5f, 0, 0.5f, 1.0f, 0.5f, 0);        // big ones, sharing faces: a machine's
    r.add(6, 1, 0, 0.04f, 0.5f, 0.04f, 0); r.add(6, 1.5f, 0, 0.04f, 0.5f, 0.04f, 0);    // end to end
    r.add(9, 1, 0, 0.04f, 0.5f, 0.04f, 0); r.add(9.04f, 1, 0, 0.04f, 0.5f, 0.04f, 0);   // side by side
    r.add(12, 1, 0, 0.04f, 0.5f, 0.04f, 0); r.add(12, 1, 0, 0.04f, 0.5f, 0.04f, 0.2f);  // crossed
    r.add(15, 1, 0, 0.04f, 0.5f, 0.04f, 0); r.add(15, 1, 0, 0.04f, 0.5f, 0.04f, 0);     // the same box twice
    for (int i = 0; i < 24; i++) r.f.push_back(i % 2 ? NAN : 1e30f);                    // no box at all
    CHECK(r.run().empty());
}
