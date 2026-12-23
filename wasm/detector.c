// Upstream's detector, with some steps replaced by faster versions:
//
// - Halving the image averages pixels, rather than picking one in four. This
//   leaves less noise to look for tags in.
// - Refining the edges of tags uses SIMD, and doesn't read pixels twice.

#include <math.h>
#include <wasm_simd128.h>

#define image_u8_decimate decimate
#define apriltag_quad_thresh find_refined_quads
#define apriltag_detector_detect detect_unrefined
#include "common/image_u8.h"
#include "apriltag.c"
#undef image_u8_decimate
#undef apriltag_quad_thresh
#undef apriltag_detector_detect

image_u8_t *image_u8_decimate(image_u8_t *im, float factor);
zarray_t *apriltag_quad_thresh(apriltag_detector_t *td, image_u8_t *im);

/** The image being searched, at its full size. */
static image_u8_t *full_image;

/** Shrinks an image for finding quads in. */
image_u8_t *decimate(image_u8_t *im, float factor) {
    if (factor != 2) return image_u8_decimate(im, factor);
    int w = im->width / 2, h = im->height / 2, s = im->stride;
    image_u8_t *out = image_u8_create(w, h);
    for (int y = 0; y < h; y++) {
        const uint8_t *p = im->buf + 2 * y * s;
        uint8_t *o = out->buf + y * out->stride;
        int x = 0;
        for (; x + 16 <= w; x += 16) {
#define SUM(at)                                                               \
    wasm_i16x8_add(wasm_u16x8_extadd_pairwise_u8x16(wasm_v128_load(p + (at))), \
                   wasm_u16x8_extadd_pairwise_u8x16(wasm_v128_load(p + s + (at))))
            v128_t two = wasm_i16x8_splat(2);
            v128_t a = wasm_u16x8_shr(wasm_i16x8_add(SUM(2 * x), two), 2);
            v128_t b = wasm_u16x8_shr(wasm_i16x8_add(SUM(2 * x + 16), two), 2);
#undef SUM
            wasm_v128_store(o + x, wasm_u8x16_narrow_i16x8(a, b));
        }
        for (; x < w; x++) {
            const uint8_t *q = p + 2 * x;
            o[x] = (q[0] + q[1] + q[s] + q[s + 1] + 2) / 4;
        }
    }
    return out;
}

#define STEPS_PER_PIXEL 4
#define MAX_RANGE 3
#define MAX_SAMPLES (2 * STEPS_PER_PIXEL * (MAX_RANGE + 1) + 1)

/**
 * Reads pixels at `n` steps along a line from (x, y), interpolating between
 * them. Those outside the image are NAN. Can write 3 more than `n`.
 */
static void sample_line(const image_u8_t *im, float x, float y, float dx, float dy,
                        int n, float *out) {
    float x_end = x + (n + 2) * dx, y_end = y + (n + 2) * dy;
    int s = im->stride;
    if (fminf(x, x_end) >= 1 && fmaxf(x, x_end) < im->width - 2 &&
        fminf(y, y_end) >= 1 && fmaxf(y, y_end) < im->height - 2) {
        const v128_t step = wasm_f32x4_make(0, 1, 2, 3), one = wasm_f32x4_splat(1);
        for (int i = 0; i < n; i += 4) {
            v128_t at = wasm_f32x4_add(wasm_f32x4_splat(i), step);
            v128_t px = wasm_f32x4_add(wasm_f32x4_splat(x), wasm_f32x4_mul(at, wasm_f32x4_splat(dx)));
            v128_t py = wasm_f32x4_add(wasm_f32x4_splat(y), wasm_f32x4_mul(at, wasm_f32x4_splat(dy)));
            v128_t ix = wasm_i32x4_trunc_sat_f32x4(px), iy = wasm_i32x4_trunc_sat_f32x4(py);
            v128_t fx = wasm_f32x4_sub(px, wasm_f32x4_convert_i32x4(ix));
            v128_t fy = wasm_f32x4_sub(py, wasm_f32x4_convert_i32x4(iy));
            v128_t offset = wasm_i32x4_add(wasm_i32x4_mul(iy, wasm_i32x4_splat(s)), ix);
            // Pairs of neighbouring pixels, from this row and the next.
            v128_t top = wasm_i32x4_splat(0), bottom = top;
#define LOAD(lane)                                                             \
    do {                                                                       \
        const uint8_t *p = im->buf + wasm_i32x4_extract_lane(offset, lane);    \
        top = wasm_v128_load16_lane(p, top, 2 * (lane));                       \
        bottom = wasm_v128_load16_lane(p + s, bottom, 2 * (lane));             \
    } while (0)
            LOAD(0);
            LOAD(1);
            LOAD(2);
            LOAD(3);
#undef LOAD
            const v128_t low = wasm_i32x4_splat(0xff);
#define LEFT(v) wasm_f32x4_convert_i32x4(wasm_v128_and(v, low))
#define RIGHT(v) wasm_f32x4_convert_i32x4(wasm_u32x4_shr(v, 8))
            v128_t gx = wasm_f32x4_sub(one, fx), gy = wasm_f32x4_sub(one, fy);
            v128_t t = wasm_f32x4_add(wasm_f32x4_mul(LEFT(top), gx), wasm_f32x4_mul(RIGHT(top), fx));
            v128_t b = wasm_f32x4_add(wasm_f32x4_mul(LEFT(bottom), gx), wasm_f32x4_mul(RIGHT(bottom), fx));
#undef LEFT
#undef RIGHT
            wasm_v128_store(out + i, wasm_f32x4_add(wasm_f32x4_mul(t, gy), wasm_f32x4_mul(b, fy)));
        }
        return;
    }
    for (int i = 0; i < n; i++) {
        float px = x + i * dx, py = y + i * dy;
        if (!(px >= 0 && py >= 0 && px < im->width - 1 && py < im->height - 1)) {
            out[i] = NAN;
            continue;
        }
        int ix = px, iy = py;
        float fx = px - ix, fy = py - iy;
        const uint8_t *p = im->buf + iy * s + ix;
        out[i] = (p[0] * (1 - fx) + p[1] * fx) * (1 - fy) +
                 (p[s] * (1 - fx) + p[s + 1] * fx) * fy;
    }
}

/**
 * Moves the corners of a quad to fit the edges in the full image. Does the same
 * as refine_edges().
 */
static void refine_quad(const image_u8_t *im, struct quad *quad, int range) {
    double line[4][4]; // A point on each line, and its normal.
    // Edges are where pixels 1 either side of a point differ, so sample that
    // much further than the points to consider.
    const int steps = 2 * STEPS_PER_PIXEL * range + 1, apart = 2 * STEPS_PER_PIXEL;
    const float step = 1.0f / STEPS_PER_PIXEL;

    for (int edge = 0; edge < 4; edge++) {
        const float *a = quad->p[edge], *b = quad->p[(edge + 1) & 3];
        double nx = b[1] - a[1], ny = a[0] - b[0];
        double length = sqrt(nx * nx + ny * ny);
        nx /= length;
        ny /= length;
        if (quad->reversed_border) {
            nx = -nx;
            ny = -ny;
        }

        int points = imax(16, length / 8);
        double Mx = 0, My = 0, Mxx = 0, Mxy = 0, Myy = 0, N = 0;
        for (int i = 0; i < points; i++) {
            double along = (1.0 + i) / (points + 1);
            double x0 = along * a[0] + (1 - along) * b[0];
            double y0 = along * a[1] + (1 - along) * b[1];

            float value[MAX_SAMPLES + 3];
            sample_line(im, x0 - (range + 1) * nx - 0.5, y0 - (range + 1) * ny - 0.5,
                        nx * step, ny * step, steps + apart, value);
            // Average the points, weighted by the square of how much darker it
            // gets, ignoring those where it gets lighter.
            v128_t total = wasm_f32x4_splat(0), weights = total;
            v128_t at = wasm_f32x4_make(0, 1, 2, 3);
            const v128_t zero = total, four = wasm_f32x4_splat(4);
            for (int j = 0; j + 4 <= steps; j += 4) {
                v128_t rise = wasm_f32x4_sub(wasm_v128_load(value + j + apart), wasm_v128_load(value + j));
                // This makes NAN zero too.
                rise = wasm_f32x4_pmax(zero, rise);
                v128_t weight = wasm_f32x4_mul(rise, rise);
                total = wasm_f32x4_add(total, wasm_f32x4_mul(weight, at));
                weights = wasm_f32x4_add(weights, weight);
                at = wasm_f32x4_add(at, four);
            }
            // There's always one more than a multiple of four.
            float rise = value[steps - 1 + apart] - value[steps - 1];
            float last = rise > 0 ? rise * rise : 0;
#define ACROSS(v)                                                       \
    (wasm_f32x4_extract_lane(v, 0) + wasm_f32x4_extract_lane(v, 1) +    \
     wasm_f32x4_extract_lane(v, 2) + wasm_f32x4_extract_lane(v, 3))
            double weight = ACROSS(weights) + last;
            if (weight == 0) continue;
            double n = (ACROSS(total) + last * (steps - 1)) / weight * step - range;
#undef ACROSS

            double x = x0 + n * nx, y = y0 + n * ny;
            Mx += x;
            My += y;
            Mxx += x * x;
            Mxy += x * y;
            Myy += y * y;
            N++;
        }

        double Ex = Mx / N, Ey = My / N;
        double Cxx = Mxx / N - Ex * Ex, Cxy = Mxy / N - Ex * Ey, Cyy = Myy / N - Ey * Ey;
        double normal = .5 * atan2f(-2 * Cxy, Cyy - Cxx);
        line[edge][0] = Ex;
        line[edge][1] = Ey;
        line[edge][2] = cosf(normal);
        line[edge][3] = sinf(normal);
    }

    // The corners are where the lines meet.
    for (int i = 0; i < 4; i++) {
        const double *a = line[i], *b = line[(i + 1) & 3];
        double det = a[3] * b[2] - a[2] * b[3];
        if (!(fabs(det) > 0.001)) continue;
        double along = (b[2] * (b[0] - a[0]) + b[3] * (b[1] - a[1])) / det;
        quad->p[(i + 1) & 3][0] = a[0] + along * a[3];
        quad->p[(i + 1) & 3][1] = a[1] - along * a[2];
    }
}

/** Finds quads, already refined as quad_decode_task() would have. */
zarray_t *find_refined_quads(apriltag_detector_t *td, image_u8_t *im) {
    zarray_t *quads = apriltag_quad_thresh(td, im);
    float scale = td->quad_decimate;
    for (int i = 0; i < zarray_size(quads); i++) {
        struct quad *quad;
        zarray_get_volatile(quads, i, &quad);
        float *p = quad->p[0];
        for (int j = 0; j < 8; j++) p[j] *= scale;
        refine_quad(full_image, quad, imin(scale + 1, MAX_RANGE));
        // The caller scales them up again.
        for (int j = 0; j < 8; j++) p[j] /= scale;
    }
    return quads;
}

zarray_t *apriltag_detector_detect(apriltag_detector_t *td, image_u8_t *im) {
    full_image = im;
    td->refine_edges = false;
    return detect_unrefined(td, im);
}
