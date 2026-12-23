// A faster apriltag_quad_thresh(), which finds the quads in an image that
// might be tags. It takes most of the detector's time.
//
// This follows the same steps as upstream's version, which it includes for its
// types and helpers, and finds the same tags other than a few borderline ones:
//
// - Thresholding uses SIMD.
// - Connected components are found by joining horizontal runs of pixels,
//   rather than individual pixels.
// - Points on the edges between components are found with SIMD, and grouped
//   without allocating memory for each group.
// - Quads are fitted with SIMD and a faster sort, without repeating line fits.
//
// It is single-threaded, and doesn't write upstream's debug images.
//
// Parts are adapted from upstream's apriltag_quad_thresh.c, whose license is:

/* Copyright (C) 2013-2016, The Regents of The University of Michigan.
All rights reserved.
This software was developed in the APRIL Robotics Lab under the
direction of Edwin Olson, ebolson@umich.edu. This software may be
available under alternative licensing terms; contact the address above.
Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.
THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
The views and conclusions contained in the software and documentation are those
of the authors and should not be interpreted as representing official policies,
either expressed or implied, of the Regents of The University of Michigan.
*/

#define apriltag_quad_thresh upstream_apriltag_quad_thresh
#include "apriltag_quad_thresh.c"
#undef apriltag_quad_thresh

#include <stddef.h>
#include <wasm_simd128.h>

#define TILE 4
/** Marks pixels in areas with too little contrast to contain an edge. */
#define NO_CONTRAST 127
/** Components with fewer pixels than this are ignored, as upstream. */
#define MIN_COMPONENT_PIXELS 25

static void *checked_realloc(void *p, size_t size) {
    p = realloc(p, size);
    if (!p) abort();
    return p;
}

// ---------------------------------------------------------------------------
// Thresholding

static v128_t min_across(v128_t v) {
    v = wasm_u8x16_min(v, wasm_u32x4_shr(v, 16));
    return wasm_u8x16_min(v, wasm_u32x4_shr(v, 8));
}

static v128_t max_across(v128_t v) {
    v = wasm_u8x16_max(v, wasm_u32x4_shr(v, 16));
    return wasm_u8x16_max(v, wasm_u32x4_shr(v, 8));
}

/** Finds the darkest and lightest pixel in each tile of a row of tiles. */
static void tile_extremes(const uint8_t *p, int s, int tw, uint8_t *min, uint8_t *max) {
    int tx = 0;
    for (; tx + 4 <= tw; tx += 4) {
        const uint8_t *q = p + tx * TILE;
        v128_t a = wasm_v128_load(q), b = wasm_v128_load(q + s);
        v128_t c = wasm_v128_load(q + 2 * s), d = wasm_v128_load(q + 3 * s);
        v128_t lo = min_across(wasm_u8x16_min(wasm_u8x16_min(a, b), wasm_u8x16_min(c, d)));
        v128_t hi = max_across(wasm_u8x16_max(wasm_u8x16_max(a, b), wasm_u8x16_max(c, d)));
        // Gather the lowest byte of each tile.
        lo = wasm_i8x16_shuffle(lo, lo, 0, 4, 8, 12, 0, 4, 8, 12, 0, 4, 8, 12, 0, 4, 8, 12);
        hi = wasm_i8x16_shuffle(hi, hi, 0, 4, 8, 12, 0, 4, 8, 12, 0, 4, 8, 12, 0, 4, 8, 12);
        wasm_v128_store32_lane(min + tx, lo, 0);
        wasm_v128_store32_lane(max + tx, hi, 0);
    }
    for (; tx < tw; tx++) {
        uint8_t lo = 255, hi = 0;
        for (int dy = 0; dy < TILE; dy++) {
            for (int dx = 0; dx < TILE; dx++) {
                uint8_t v = p[dy * s + tx * TILE + dx];
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
        }
        min[tx] = lo;
        max[tx] = hi;
    }
}

/**
 * Spreads extremes to neighbouring tiles. `in` has a spare tile on every side
 * holding a value that never wins; `stride` includes those.
 */
static void spread(const uint8_t *in, int stride, int tw, uint8_t *out, bool max) {
#define PICK(a, b) (max ? wasm_u8x16_max(a, b) : wasm_u8x16_min(a, b))
    // Reads and writes up to 15 tiles past the end, which the caller allows for.
    for (int tx = 0; tx < tw; tx += 16) {
        v128_t v = wasm_v128_load(in + tx);
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                v = PICK(v, wasm_v128_load(in + tx + dy * stride + dx));
            }
        }
        wasm_v128_store(out + tx, v);
    }
#undef PICK
}

/**
 * Makes each pixel black (0) or white (255), whichever it's closer to in the
 * surrounding tiles, or NO_CONTRAST. Gives the same result as threshold().
 */
static image_u8_t *fast_threshold(apriltag_detector_t *td, image_u8_t *im) {
    int w = im->width, h = im->height, s = im->stride;
    int tw = w / TILE, th = h / TILE;
    image_u8_t *out = image_u8_create_alignment(w, h, s);

    // Extremes for each tile, with a border, and room to read past the end.
    int ts = tw + 2 + 16;
    size_t size = (size_t)ts * (th + 2) + 16;
    uint8_t *mins = checked_realloc(NULL, size), *maxs = checked_realloc(NULL, size);
    memset(mins, 255, size);
    memset(maxs, 0, size);
    for (int ty = 0; ty < th; ty++) {
        size_t at = (size_t)(ty + 1) * ts + 1;
        tile_extremes(im->buf + ty * TILE * s, s, tw, mins + at, maxs + at);
    }

    uint8_t *min = checked_realloc(NULL, tw + 16), *max = checked_realloc(NULL, tw + 16);
    int min_diff = td->qtp.min_white_black_diff;
    for (int ty = 0; ty < th; ty++) {
        size_t at = (size_t)(ty + 1) * ts + 1;
        spread(mins + at, ts, tw, min, false);
        spread(maxs + at, ts, tw, max, true);

        // Partial tiles at the edges use the nearest whole tile's threshold,
        // and are never NO_CONTRAST.
        int y0 = ty * TILE, y1 = ty == th - 1 ? h : y0 + TILE;
        for (int y = y0; y < y1; y++) {
            const uint8_t *p = im->buf + y * s;
            uint8_t *o = out->buf + y * s;
            bool partial = y >= th * TILE;
            int x = 0;
            for (; x + 16 <= tw * TILE; x += 16) {
                v128_t lo = wasm_v128_load32_zero(min + x / TILE);
                v128_t hi = wasm_v128_load32_zero(max + x / TILE);
                v128_t diff = wasm_i8x16_sub(hi, lo);
                v128_t thresh = wasm_i8x16_add(lo, wasm_u8x16_shr(diff, 1));
#define PER_PIXEL(v) \
    wasm_i8x16_shuffle(v, v, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3)
                v128_t light = wasm_u8x16_gt(wasm_v128_load(p + x), PER_PIXEL(thresh));
                if (!partial) {
                    v128_t flat = wasm_u8x16_lt(PER_PIXEL(diff), wasm_u8x16_splat(min_diff));
                    light = wasm_v128_bitselect(wasm_u8x16_splat(NO_CONTRAST), light, flat);
                }
#undef PER_PIXEL
                wasm_v128_store(o + x, light);
            }
            for (; x < w; x++) {
                int tx = imin(x / TILE, tw - 1);
                int diff = max[tx] - min[tx];
                bool whole = !partial && x < tw * TILE;
                if (whole && diff < min_diff) o[x] = NO_CONTRAST;
                else o[x] = p[x] > min[tx] + diff / 2 ? 255 : 0;
            }
        }
    }

    free(min);
    free(max);
    free(mins);
    free(maxs);
    return out;
}

// ---------------------------------------------------------------------------
// Connected components

/** A horizontal run of pixels with the same value. */
struct run {
    /** The last pixel's x coordinate. The run starts after the one before. */
    uint16_t end;
    uint8_t value;
    /** Another run in the same component, or itself. Never a later run. */
    uint32_t parent;
    /** The number of pixels in the component, for a run that is its own parent. */
    uint32_t size;
};

struct runs {
    struct run *run;
    /** The index of each row's first run, then the total. */
    uint32_t *row;
    size_t capacity;
};

static uint32_t find_root(struct run *run, uint32_t i) {
    while (run[i].parent != i) {
        run[i].parent = run[run[i].parent].parent;
        i = run[i].parent;
    }
    return i;
}

static void join(struct run *run, uint32_t a, uint32_t b) {
    if (run[a].parent == run[b].parent) return;
    a = find_root(run, a);
    b = find_root(run, b);
    if (a < b) run[b].parent = a;
    else run[a].parent = b;
}

/** Splits a row into runs, returning the index after its last one. */
static uint32_t find_runs(const uint8_t *p, int w, struct run *run, uint32_t n) {
    int start = 0;
#define END_RUN(at)                                                          \
    do {                                                                     \
        int end_ = (at);                                                     \
        run[n] = (struct run){end_, p[end_], n, end_ - start + 1};           \
        start = end_ + 1;                                                    \
        n++;                                                                 \
    } while (0)

    // The last pixel is always a run of its own, since upstream never joins
    // it to the one before.
    int x = 0, last = w - 2;
    for (; x + 16 <= last; x += 16) {
        v128_t same = wasm_i8x16_eq(wasm_v128_load(p + x), wasm_v128_load(p + x + 1));
        uint32_t ends = ~wasm_i8x16_bitmask(same) & 0xffff;
        for (; ends; ends &= ends - 1) END_RUN(x + __builtin_ctz(ends));
    }
    for (; x < last; x++) {
        if (p[x] != p[x + 1]) END_RUN(x);
    }
    END_RUN(last);
    END_RUN(w - 1);
#undef END_RUN
    return n;
}

/**
 * Finds connected components: white pixels connect to all 8 neighbours, but
 * black ones only to 4. Afterwards, each run's parent is its component's root,
 * and components too small to matter have been changed to NO_CONTRAST.
 */
static struct runs find_components(image_u8_t *im) {
    int w = im->width, h = im->height;
    struct runs runs = {.row = checked_realloc(NULL, sizeof(uint32_t) * (h + 1))};
    uint32_t n = 0;

    for (int y = 0; y < h; y++) {
        if (n + w > runs.capacity) {
            runs.capacity = 2 * runs.capacity + 16 * (size_t)w;
            runs.run = checked_realloc(runs.run, runs.capacity * sizeof(struct run));
        }
        struct run *run = runs.run;
        uint32_t first = n;
        runs.row[y] = first;
        n = find_runs(im->buf + y * im->stride, w, run, n);
        if (y == 0) continue;

        // Join these runs to those they touch in the row above. Upstream
        // doesn't look up from the first or last pixel in a row.
        uint32_t up = runs.row[y - 1];
        int start = 0;
        for (uint32_t i = first; i < n; i++) {
            int from = imax(start, 1), to = imin(run[i].end, w - 2);
            uint8_t value = run[i].value;
            start = run[i].end + 1;
            if (value == NO_CONTRAST || from > to) continue;
            if (value == 255) {
                from--;
                to++;
            }
            while (run[up].end < from) up++;
            for (uint32_t j = up;; j++) {
                if (run[j].value == value) join(run, i, j);
                if (run[j].end >= to) break;
            }
            // The next run can touch the last of these too, so `up` stays put.
        }
    }
    runs.row[h] = n;

    // Parents come before their children, so are already up to date.
    struct run *run = runs.run;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t root = run[run[i].parent].parent;
        run[i].parent = root;
        if (root != i) run[root].size += run[i].size;
    }
    for (int y = 0; y < h; y++) {
        uint8_t *p = im->buf + y * im->stride;
        int start = 0;
        for (uint32_t i = runs.row[y]; i < runs.row[y + 1]; i++) {
            int end = run[i].end + 1;
            if (run[run[i].parent].size < MIN_COMPONENT_PIXELS)
                memset(p + start, NO_CONTRAST, end - start);
            start = end;
        }
    }
    return runs;
}

// ---------------------------------------------------------------------------
// Clustering

/** The points along the edge between one black and one white component. */
struct edge {
    uint32_t a, b;
    /** The next edge with the same hash, or NONE. */
    uint32_t next;
    /** How many points it has. */
    uint32_t size;
};

#define NONE UINT32_MAX
#define EDGE_BUCKETS 8192

/** A point on an edge, in half pixels, and the direction to the white side. */
struct point {
    uint16_t x, y;
    int16_t gx, gy;
};

/** A point as a single number, whose x can be added to. */
static uint64_t pack_point(int x, int y, int gx, int gy) {
    return ((uint64_t)(uint16_t)gy << 48) + ((uint64_t)(uint16_t)gx << 32) +
           ((uint64_t)y << 16) + x;
}

struct edges {
    struct edge *edge;
    uint32_t count, capacity;
    uint32_t bucket[EDGE_BUCKETS];
    /** Every edge's points, in the order found. */
    struct point *point;
    /** The edge each point belongs to. */
    uint32_t *owner;
    size_t points, point_capacity;
};

static uint32_t find_edge(struct edges *edges, uint32_t a, uint32_t b) {
    if (a > b) {
        uint32_t tmp = a;
        a = b;
        b = tmp;
    }
    uint32_t *bucket =
        &edges->bucket[u64hash_2(((uint64_t)b << 32) + a) % EDGE_BUCKETS];
    for (uint32_t i = *bucket; i != NONE; i = edges->edge[i].next) {
        if (edges->edge[i].a == a && edges->edge[i].b == b) return i;
    }
    if (edges->count == edges->capacity) {
        edges->capacity = 2 * edges->capacity + 1024;
        edges->edge =
            checked_realloc(edges->edge, edges->capacity * sizeof(struct edge));
    }
    edges->edge[edges->count] = (struct edge){a, b, *bucket, 0};
    return *bucket = edges->count++;
}

/** Labels each pixel in a row with the root of its component. */
static void label_row(const struct runs *runs, int y, uint32_t *label) {
    int start = 0;
    for (uint32_t i = runs->row[y]; i < runs->row[y + 1]; i++) {
        int end = runs->run[i].end + 1;
        v128_t root = wasm_u32x4_splat(runs->run[i].parent);
        // Runs are mostly short, so write too much rather than exactly enough.
        for (int x = start; x < end; x += 4) wasm_v128_store(label + x, root);
        start = end;
    }
}

/** Which of 64 pixels are the opposite of those at `q`: black and white. */
static uint64_t opposites(const uint8_t *p, const uint8_t *q) {
    uint64_t bits = 0;
    for (int i = 0; i < 4; i++) {
        // Inverting NO_CONTRAST gives 128, which never matches.
        v128_t inverse = wasm_v128_not(wasm_v128_load(p + 16 * i));
        v128_t match = wasm_i8x16_eq(inverse, wasm_v128_load(q + 16 * i));
        bits |= (uint64_t)wasm_i8x16_bitmask(match) << (16 * i);
    }
    return bits;
}

/**
 * Finds the points halfway between each black pixel and its white neighbours,
 * grouped by the components on either side.
 */
static struct edges *find_edges(image_u8_t *im, const struct runs *runs) {
    int w = im->width, h = im->height;
    struct edges *edges = checked_realloc(NULL, sizeof(struct edges));
    memset(edges, 0, sizeof(struct edges));
    memset(edges->bucket, 0xff, sizeof(edges->bucket));

    // This row of pixels and the next, and their labels, with room for SIMD to
    // go past the end.
    size_t padded = w + 80;
    uint8_t *rows = checked_realloc(NULL, 2 * padded);
    memset(rows, NO_CONTRAST, 2 * padded);
    uint8_t *here = rows, *below = rows + padded;
    uint32_t *labels = checked_realloc(NULL, 2 * padded * sizeof(uint32_t));
    uint32_t *label = labels, *label_below = labels + padded;
    memcpy(below, im->buf + im->stride, w);
    label_row(runs, 1, label_below);

    // The latest edge, since the next point is likely to be on it too.
    uint32_t last_a = NONE, last_b = NONE, last_edge = NONE;

    for (int y = 1; y < h - 1; y++) {
        uint8_t *swap = here;
        here = below;
        below = swap;
        memcpy(below, im->buf + (y + 1) * im->stride, w);
        uint32_t *swap_label = label;
        label = label_below;
        label_below = swap_label;
        label_row(runs, y + 1, label_below);

        if (edges->points + 4 * (size_t)w > edges->point_capacity) {
            size_t capacity = 2 * edges->point_capacity + 32 * (size_t)w;
            edges->point_capacity = capacity;
            edges->point = checked_realloc(edges->point, capacity * sizeof(struct point));
            edges->owner = checked_realloc(edges->owner, capacity * sizeof(uint32_t));
        }
        size_t n = edges->points;

        // Upstream skips the first and last pixel in each row.
        uint64_t last_down_right = 0;
        for (int x0 = 1; x0 < w - 1; x0 += 64) {
            const uint8_t *p = here + x0, *q = below + x0;
            int left = w - 1 - x0;
            uint64_t inside = left < 64 ? (1ull << left) - 1 : ~0ull;
            uint64_t right = opposites(p, p + 1) & inside;
            uint64_t down = opposites(p, q) & inside;
            uint64_t down_right = opposites(p, q + 1) & inside;
            // Where the previous pixel has a point down and right, a point
            // down and left would be the same.
            uint64_t down_left = opposites(p, q - 1) & inside &
                                 ~(down_right << 1 | last_down_right >> 63);
            last_down_right = down_right;

#define ADD_POINTS(bits, dx, dy, labels)                                       \
    do {                                                                       \
        /* From black to white, or white to black. */                          \
        const uint64_t point_[2] = {                                           \
            pack_point(2 * x0 + (dx), 2 * y + (dy), (dx) * 255, (dy) * 255),   \
            pack_point(2 * x0 + (dx), 2 * y + (dy), (dx) * -255, (dy) * -255)}; \
        for (uint64_t bits_ = (bits); bits_; bits_ &= bits_ - 1) {             \
            int i_ = __builtin_ctzll(bits_);                                   \
            uint32_t a_ = label[x0 + i_], b_ = (labels)[x0 + i_ + (dx)];       \
            if ((a_ != last_a) | (b_ != last_b)) {                             \
                last_edge = find_edge(edges, a_, b_);                          \
                last_a = a_;                                                   \
                last_b = b_;                                                   \
            }                                                                  \
            uint64_t packed_ = point_[p[i_] & 1] + 2 * i_;                     \
            memcpy(&edges->point[n], &packed_, sizeof(packed_));               \
            edges->owner[n++] = last_edge;                                     \
        }                                                                      \
    } while (0)
            ADD_POINTS(right, 1, 0, label);
            ADD_POINTS(down, 0, 1, label_below);
            ADD_POINTS(down_left, -1, 1, label_below);
            ADD_POINTS(down_right, 1, 1, label_below);
#undef ADD_POINTS
        }
        edges->points = n;
    }

    free(rows);
    free(labels);
    for (size_t i = 0; i < edges->points; i++) edges->edge[edges->owner[i]].size++;
    return edges;
}

// ---------------------------------------------------------------------------
// Quad fitting

/** Space for working on one edge at a time, enough for the longest. */
struct scratch {
    /** Points to sort: the angle in the high half, and (y, x) in the low half. */
    uint64_t *key, *key_tmp;
    struct line_fit_pt *lfp;
    double *err, *smooth;
};

/**
 * Sorts keys, using `tmp` as space, and returns whichever of the two the
 * result ends up in. Merges from both ends at once, without branches.
 */
static uint64_t *sort_keys(uint64_t *key, uint64_t *tmp, int n) {
    const int block = 8;
    for (int from = 0; from < n; from += block) {
        int to = imin(from + block, n);
        for (int i = from + 1; i < to; i++) {
            uint64_t k = key[i];
            int j = i;
            for (; j > from && key[j - 1] > k; j--) key[j] = key[j - 1];
            key[j] = k;
        }
    }
    for (int width = block; width < n; width *= 2) {
        for (int from = 0; from < n; from += 2 * width) {
            int mid = imin(from + width, n), to = imin(from + 2 * width, n);
            if (mid == to || key[mid - 1] <= key[mid]) {
                memcpy(tmp + from, key + from, (to - from) * sizeof(uint64_t));
                continue;
            }
            // Each half takes this many steps before either list can run out.
            const uint64_t *a = key + from, *b = key + mid;
            const uint64_t *a_end = b - 1, *b_end = key + to - 1;
            uint64_t *out = tmp + from, *out_end = tmp + to - 1;
            for (int i = imin(mid - from, to - mid); i > 0; i--) {
                bool take_a = *a <= *b;
                *out++ = take_a ? *a : *b;
                a += take_a;
                b += !take_a;
                bool take_b = *b_end >= *a_end;
                *out_end-- = take_b ? *b_end : *a_end;
                b_end -= take_b;
                a_end -= !take_b;
            }
            while (out <= out_end) {
                bool take_a = b > b_end || (a <= a_end && *a <= *b);
                *out++ = take_a ? *a++ : *b++;
            }
        }
        uint64_t *swap = key;
        key = tmp;
        tmp = swap;
    }
    return key;
}

// line_errors() loads these in pairs.
_Static_assert(offsetof(struct line_fit_pt, My) == 1 * sizeof(double) &&
                   offsetof(struct line_fit_pt, Mxx) == 2 * sizeof(double) &&
                   offsetof(struct line_fit_pt, Myy) == 3 * sizeof(double) &&
                   offsetof(struct line_fit_pt, Mxy) == 4 * sizeof(double) &&
                   offsetof(struct line_fit_pt, W) == 5 * sizeof(double),
               "line_fit_pt has changed");

/**
 * How well a line fits the points around each point: N * eig_small in
 * fit_line(), for the `ksz` points either side.
 */
static void line_errors(struct line_fit_pt *lfp, int n, int ksz, double *err) {
    const v128_t half = wasm_f64x2_splat(0.5), four = wasm_f64x2_splat(4);
    const v128_t count = wasm_f64x2_splat(2 * ksz + 1);
    int i = 0;
    for (; i <= ksz; i++) {
        fit_line(lfp, n, (i + n - ksz) % n, i + ksz, NULL, &err[i], NULL);
    }
    for (; i + 1 < n - ksz; i += 2) {
        // Take the totals up to the window's start from those up to its end.
        const double *a0 = &lfp[i - ksz - 1].Mx, *a1 = &lfp[i - ksz].Mx;
        const double *b0 = &lfp[i + ksz].Mx, *b1 = &lfp[i + ksz + 1].Mx;
#define DIFF(b, a, at) wasm_f64x2_sub(wasm_v128_load(b + at), wasm_v128_load(a + at))
        v128_t m0 = DIFF(b0, a0, 0), m1 = DIFF(b1, a1, 0);      // Mx, My
        v128_t mm0 = DIFF(b0, a0, 2), mm1 = DIFF(b1, a1, 2);    // Mxx, Myy
        v128_t mw0 = DIFF(b0, a0, 4), mw1 = DIFF(b1, a1, 4);    // Mxy, W
#undef DIFF
#define LOW(p, q) wasm_i64x2_shuffle(p, q, 0, 2)
#define HIGH(p, q) wasm_i64x2_shuffle(p, q, 1, 3)
        v128_t w = HIGH(mw0, mw1);
        v128_t ex = wasm_f64x2_div(LOW(m0, m1), w);
        v128_t ey = wasm_f64x2_div(HIGH(m0, m1), w);
        v128_t cxx = wasm_f64x2_sub(wasm_f64x2_div(LOW(mm0, mm1), w), wasm_f64x2_mul(ex, ex));
        v128_t cxy = wasm_f64x2_sub(wasm_f64x2_div(LOW(mw0, mw1), w), wasm_f64x2_mul(ex, ey));
        v128_t cyy = wasm_f64x2_sub(wasm_f64x2_div(HIGH(mm0, mm1), w), wasm_f64x2_mul(ey, ey));
#undef LOW
#undef HIGH
        v128_t d = wasm_f64x2_sub(cxx, cyy);
        v128_t root2 = wasm_f64x2_add(wasm_f64x2_mul(d, d),
                                      wasm_f64x2_mul(wasm_f64x2_mul(four, cxy), cxy));
        // Upstream takes this square root in single precision.
        v128_t root = wasm_f64x2_promote_low_f32x4(
            wasm_f32x4_sqrt(wasm_f32x4_demote_f64x2_zero(root2)));
        v128_t eig = wasm_f64x2_mul(half, wasm_f64x2_sub(wasm_f64x2_add(cxx, cyy), root));
        wasm_v128_store(err + i, wasm_f64x2_mul(count, eig));
    }
    for (; i < n; i++) {
        fit_line(lfp, n, i - ksz, (i + ksz) % n, NULL, &err[i], NULL);
    }
}

/** Smooths errors, as quad_segment_maxima() does. */
static void smooth_errors(const double *err, int n, double *out) {
    static float f[7];
    if (!f[3]) {
        for (int j = -3; j <= 3; j++) f[j + 3] = exp(-j * j / 2.0);
    }
    for (int i = 0; i < n; i++) {
        double acc = 0;
        if (i >= 3 && i + 3 < n) {
            for (int j = 0; j < 7; j++) acc += err[i + j - 3] * f[j];
        } else {
            for (int j = 0; j < 7; j++) acc += err[(i + j - 3 + n) % n] * f[j];
        }
        out[i] = acc;
    }
}

#define MAX_CORNERS 16

/** Lines fitted between two corners, worked out when first needed. */
struct fits {
    struct line_fit_pt *lfp;
    int n;
    const int *corner;
    bool known[MAX_CORNERS][MAX_CORNERS];
    double line[MAX_CORNERS][MAX_CORNERS][4];
    double err[MAX_CORNERS][MAX_CORNERS], mse[MAX_CORNERS][MAX_CORNERS];
};

static void fit(struct fits *fits, int a, int b) {
    if (fits->known[a][b]) return;
    fits->known[a][b] = true;
    fit_line(fits->lfp, fits->n, fits->corner[a], fits->corner[b],
             fits->line[a][b], &fits->err[a][b], &fits->mse[a][b]);
}

/** Where the lines fitted to two sides of a quad meet, or false if they don't. */
static bool intersect(const double *a, const double *b, float *p) {
    double det = b[2] * a[3] - a[2] * b[3];
    if (fabs(det) < 0.001) return false;
    double along = b[2] / det * (b[0] - a[0]) + b[3] / det * (b[1] - a[1]);
    p[0] = a[0] + along * a[3];
    p[1] = a[1] - along * a[2];
    return true;
}

static double triangle_area(const float *a, const float *b, const float *c) {
    double ab = sqrt(sq(b[0] - a[0]) + sq(b[1] - a[1]));
    double bc = sqrt(sq(c[0] - b[0]) + sq(c[1] - b[1]));
    double ca = sqrt(sq(a[0] - c[0]) + sq(a[1] - c[1]));
    double p = (ab + bc + ca) / 2;
    return sqrt(p * (p - ab) * (p - bc) * (p - ca));
}

/**
 * Finds the four corners that make the quad that best fits an edge, as in
 * quad_segment_maxima() and the rest of fit_quad(). Returns whether it could
 * be a tag.
 */
static bool best_quad(apriltag_detector_t *td, struct line_fit_pt *lfp, int n,
                      const int *corner, int corners, int min_tag_width,
                      struct quad *quad) {
    static struct fits fits;
    fits.lfp = lfp;
    fits.n = n;
    fits.corner = corner;
    memset(fits.known, 0, sizeof(fits.known));
    double max_mse = td->qtp.max_line_fit_mse, max_cos = td->qtp.cos_critical_rad;
    double best_err = HUGE_VAL;
    int best[4] = {0};
#define FITS(a, b) (fit(&fits, a, b), !(fits.mse[a][b] > max_mse))
    for (int a = 0; a < corners - 3; a++) {
        for (int b = a + 1; b < corners - 2; b++) {
            if (!FITS(a, b)) continue;
            for (int c = b + 1; c < corners - 1; c++) {
                if (!FITS(b, c)) continue;
                const double *ab = fits.line[a][b], *bc = fits.line[b][c];
                if (fabs(ab[2] * bc[2] + ab[3] * bc[3]) > max_cos) continue;
                for (int d = c + 1; d < corners; d++) {
                    if (!FITS(c, d) || !FITS(d, a)) continue;
                    double err = fits.err[a][b] + fits.err[b][c] +
                                 fits.err[c][d] + fits.err[d][a];
                    if (err >= best_err) continue;
                    best_err = err;
                    memcpy(best, (int[]){a, b, c, d}, sizeof(best));
                }
            }
        }
    }
#undef FITS
    if (!(best_err / n < max_mse)) return false;

    const double *line[4];
    for (int i = 0; i < 4; i++) line[i] = fits.line[best[i]][best[(i + 1) & 3]];
    for (int i = 0; i < 4; i++) {
        if (!intersect(line[i], line[(i + 1) & 3], quad->p[i])) return false;
    }

    double area = triangle_area(quad->p[0], quad->p[1], quad->p[2]) +
                  triangle_area(quad->p[2], quad->p[3], quad->p[0]);
    if (area < 0.95 * min_tag_width * min_tag_width) return false;

    // Every corner must turn the same way, and not be too straight or sharp.
    for (int i = 0; i < 4; i++) {
        const float *a = quad->p[i], *b = quad->p[(i + 1) & 3], *c = quad->p[(i + 2) & 3];
        double dx1 = b[0] - a[0], dy1 = b[1] - a[1];
        double dx2 = c[0] - b[0], dy2 = c[1] - b[1];
        double lengths = sqrt((dx1 * dx1 + dy1 * dy1) * (dx2 * dx2 + dy2 * dy2));
        if (lengths == 0) return false;
        double cos_turn = (dx1 * dx2 + dy1 * dy2) / lengths;
        if (fabs(cos_turn) > max_cos || dx1 * dy2 < dy1 * dx2) return false;
    }
    return true;
}

/**
 * Fits a quad to an edge, returning whether it could be a tag. Does the same as
 * upstream's fit_quad(), but faster.
 */
static bool fast_fit_quad(apriltag_detector_t *td, image_u8_t *im, const struct point *point,
                          int n, int min_tag_width, bool normal_border,
                          bool reversed_border, struct scratch *scratch,
                          struct quad *quad) {
    // How many points to fit lines to, either side of each point.
    int ksz = imin(20, n / 12);
    if (ksz < 2) return false;

    v128_t lo = wasm_v128_load64_splat(point), hi = lo;
    int i = 0;
    for (; i + 2 <= n; i += 2) {
        v128_t v = wasm_v128_load(point + i);
        lo = wasm_u16x8_min(lo, v);
        hi = wasm_u16x8_max(hi, v);
    }
    if (i < n) {
        v128_t v = wasm_v128_load64_splat(point + i);
        lo = wasm_u16x8_min(lo, v);
        hi = wasm_u16x8_max(hi, v);
    }
    lo = wasm_u16x8_min(lo, wasm_i64x2_shuffle(lo, lo, 1, 0));
    hi = wasm_u16x8_max(hi, wasm_i64x2_shuffle(hi, hi, 1, 0));
    int xmin = wasm_u16x8_extract_lane(lo, 0), xmax = wasm_u16x8_extract_lane(hi, 0);
    int ymin = wasm_u16x8_extract_lane(lo, 1), ymax = wasm_u16x8_extract_lane(hi, 1);
    if ((xmax - xmin) * (ymax - ymin) < min_tag_width) return false;

    // Which side is white tells tags' borders from other edges.
    float cx = (xmin + xmax) * 0.5 + 0.05118, cy = (ymin + ymax) * 0.5 + -0.028581;
    float dot = 0;
    for (i = 0; i < n; i++) {
        dot += (point[i].x - cx) * point[i].gx + (point[i].y - cy) * point[i].gy;
    }
    quad->reversed_border = dot < 0;
    if (dot < 0 ? !reversed_border : !normal_border) return false;

    // Sort the points by angle around the centre. As in fit_quad(), compare the
    // quadrant and then the slope, but upstream adds these as floats, which
    // rounds the slope to 1/64 and leaves many points in an arbitrary order.
    uint64_t *key = scratch->key;
    const v128_t vcx = wasm_f32x4_splat(cx), vcy = wasm_f32x4_splat(cy);
    const v128_t low_half = wasm_u32x4_splat(0xffff);
    for (i = 0; i < n; i += 4) {
        // This can read past the edge's points, but not past all points.
        v128_t p = wasm_v128_load(point + i), q = wasm_v128_load(point + i + 2);
        v128_t xy = wasm_i32x4_shuffle(p, q, 0, 2, 4, 6);
        v128_t dx = wasm_f32x4_sub(wasm_f32x4_convert_i32x4(wasm_v128_and(xy, low_half)), vcx);
        v128_t dy = wasm_f32x4_sub(wasm_f32x4_convert_i32x4(wasm_u32x4_shr(xy, 16)), vcy);
        // The centre is never level with a point, so neither of these is zero.
        v128_t left = wasm_i32x4_shr(dx, 31), up = wasm_i32x4_shr(dy, 31);
        // Clockwise from the left: up and left is 0, up and right is 1, etc.
        v128_t odd = wasm_v128_xor(left, up);
        v128_t quadrant = wasm_v128_or(wasm_v128_andnot(wasm_u32x4_splat(2u << 30), up),
                                       wasm_v128_and(odd, wasm_u32x4_splat(1u << 30)));
        dx = wasm_f32x4_abs(dx);
        dy = wasm_f32x4_abs(dy);
        v128_t slope = wasm_f32x4_div(wasm_v128_bitselect(dx, dy, odd),
                                      wasm_v128_bitselect(dy, dx, odd));
        // Positive floats sort as integers. Halving one leaves its top two
        // bits clear for the quadrant.
        slope = wasm_v128_or(wasm_u32x4_shr(slope, 1), quadrant);
        wasm_v128_store(key + i, wasm_i32x4_shuffle(xy, slope, 0, 4, 1, 5));
        wasm_v128_store(key + i + 2, wasm_i32x4_shuffle(xy, slope, 2, 6, 3, 7));
    }
    key = sort_keys(key, scratch->key_tmp, n);

    // As compute_lfps().
    struct line_fit_pt *lfp = scratch->lfp;
    struct line_fit_pt sum = {0};
    for (i = 0; i < n; i++) {
        double x = (key[i] & 0xffff) * .5 + .5, y = ((key[i] >> 16) & 0xffff) * .5 + .5;
        int ix = x, iy = y;
        double weight = 1;
        if (ix > 0 && ix + 1 < im->width && iy > 0 && iy + 1 < im->height) {
            const uint8_t *p = im->buf + iy * im->stride + ix;
            int grad_x = p[1] - p[-1], grad_y = p[im->stride] - p[-im->stride];
            weight = sqrt(grad_x * grad_x + grad_y * grad_y) + 1;
        }
        sum.Mx += weight * x;
        sum.My += weight * y;
        sum.Mxx += weight * x * x;
        sum.Mxy += weight * x * y;
        sum.Myy += weight * y * y;
        sum.W += weight;
        lfp[i] = sum;
    }

    // Corners are where a line fits worst.
    line_errors(lfp, n, ksz, scratch->err);
    double *err = scratch->smooth;
    smooth_errors(scratch->err, n, err);
    int max_corners = imin(td->qtp.max_nmaxima, MAX_CORNERS);
    int corner[MAX_CORNERS + 1], corners = 0;
    for (i = 0; i < n; i++) {
        double e = err[i];
        if (!(e > err[i + 1 == n ? 0 : i + 1] && e > err[i == 0 ? n - 1 : i - 1])) continue;
        corner[corners++] = i;
        if (corners <= max_corners) continue;
        // Too many, so drop the least likely.
        int worst = 0;
        for (int j = 1; j < corners; j++) {
            if (err[corner[j]] < err[corner[worst]]) worst = j;
        }
        corners--;
        for (int j = worst; j < corners; j++) corner[j] = corner[j + 1];
    }
    return corners >= 4 &&
           best_quad(td, lfp, n, corner, corners, min_tag_width, quad);
}

/** Fits quads to the edges that could be the outlines of tags. */
static zarray_t *fit_edges(apriltag_detector_t *td, image_u8_t *im, struct edges *edges) {
    // These are the same limits as in fit_quads() and do_quad_task().
    bool normal_border = false, reversed_border = false;
    int min_tag_width = 1000000;
    for (int i = 0; i < zarray_size(td->tag_families); i++) {
        apriltag_family_t *family;
        zarray_get(td->tag_families, i, &family);
        min_tag_width = imin(min_tag_width, family->width_at_border);
        normal_border |= !family->reversed_border;
        reversed_border |= family->reversed_border;
    }
    if (td->quad_decimate > 1) min_tag_width /= td->quad_decimate;
    min_tag_width = imax(min_tag_width, 3);
    uint32_t min_size = imax(td->qtp.min_cluster_pixels, 1);
    uint32_t max_size = 2 * (2 * im->width + 2 * im->height);

    // Sort the points by edge, dropping edges that are too short or long.
    uint32_t *next = checked_realloc(NULL, (edges->count + 1) * sizeof(uint32_t));
    uint32_t total = 0, longest = 0;
    for (uint32_t i = 0; i < edges->count; i++) {
        uint32_t size = edges->edge[i].size;
        bool keep = size >= min_size && size <= max_size;
        next[i] = keep ? total : NONE;
        if (!keep) continue;
        total += size;
        longest = imax(longest, size);
    }
    // With room for SIMD to read past the end.
    struct point *sorted = checked_realloc(NULL, (total + 4) * sizeof(struct point));
    for (size_t i = 0; i < edges->points; i++) {
        uint32_t owner = edges->owner[i];
        if (next[owner] != NONE) sorted[next[owner]++] = edges->point[i];
    }

    struct scratch scratch = {
        .key = checked_realloc(NULL, (longest + 4) * sizeof(uint64_t)),
        .key_tmp = checked_realloc(NULL, (longest + 4) * sizeof(uint64_t)),
        .lfp = checked_realloc(NULL, (longest + 1) * sizeof(struct line_fit_pt)),
        .err = checked_realloc(NULL, (longest + 1) * sizeof(double)),
        .smooth = checked_realloc(NULL, (longest + 1) * sizeof(double)),
    };

    zarray_t *quads = zarray_create(sizeof(struct quad));
    for (uint32_t i = 0; i < edges->count; i++) {
        if (next[i] == NONE) continue;
        int size = edges->edge[i].size;
        // `next` is now the end of the edge's points.
        const struct point *point = sorted + next[i] - size;
        struct quad quad = {0};
        if (fast_fit_quad(td, im, point, size, min_tag_width, normal_border,
                          reversed_border, &scratch, &quad))
            zarray_add(quads, &quad);
    }

    free(scratch.key);
    free(scratch.key_tmp);
    free(scratch.lfp);
    free(scratch.err);
    free(scratch.smooth);
    free(sorted);
    free(next);
    return quads;
}

zarray_t *apriltag_quad_thresh(apriltag_detector_t *td, image_u8_t *im) {
    // Points' coordinates are in half pixels, and must fit in 16 bits.
    assert(im->width < 32768 && im->height < 32768);
    image_u8_t *threshim = fast_threshold(td, im);
    struct runs runs = find_components(threshim);
    struct edges *edges = find_edges(threshim, &runs);
    image_u8_destroy(threshim);
    free(runs.run);
    free(runs.row);

    zarray_t *quads = fit_edges(td, im, edges);
    free(edges->edge);
    free(edges->point);
    free(edges->owner);
    free(edges);
    return quads;
}
