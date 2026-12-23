// A faster apriltag_quad_thresh(), which finds the quads in an image that
// might be tags. It takes most of the detector's time.
//
// This follows the same steps as upstream's version, which it includes for its
// types and helpers, but finds slightly different quads:
//
// - Thresholding uses SIMD, and ignores areas that vary no more than noise.
// - Connected components are found by joining horizontal runs of pixels,
//   rather than individual pixels.
// - Edges between components are found from the same runs. Those that are the
//   wrong size, too rough or the wrong way round to be a tag are dropped before
//   listing their points.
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
/** How many times longer than a straight one an edge can be, from being rough. */
#define ROUGHNESS 1.5f
/**
 * The least that pixels must vary to look for edges, out of 255. Upstream's
 * min_white_black_diff is 5, but gradual shading with a little noise exceeds
 * that, and breaks up into many tiny areas.
 */
#define MIN_CONTRAST 10
/** How much more than the flattest areas others can vary, from noise alone. */
#define NOISE_MARGIN 1.5f
/** The most variation to put down to noise, out of 255. */
#define MAX_NOISE 16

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
 * Estimates how much pixels vary from noise alone, given the extremes around
 * each tile, from the tiles that vary the least. Edges in areas that vary no
 * more than this couldn't be told from noise, and looking for them is slow.
 */
static int noise_level(const uint8_t *min, const uint8_t *max, int stride, int tw, int th) {
    uint32_t tiles[256] = {0};
    for (int ty = 0; ty < th; ty++) {
        for (int tx = 0; tx < tw; tx++) tiles[max[ty * stride + tx] - min[ty * stride + tx]]++;
    }
    uint32_t quarter = (uint32_t)tw * th / 4, total = 0;
    int level = 0;
    while (level < 255 && (total += tiles[level]) <= quarter) level++;
    // There might not be any flat areas, so don't ignore much.
    return imin(level * NOISE_MARGIN, MAX_NOISE);
}

/**
 * Makes each pixel black (0) or white (255), whichever it's closer to in the
 * surrounding tiles, or NO_CONTRAST. Gives the same result as threshold(), other
 * than ignoring more areas.
 */
static image_u8_t *fast_threshold(image_u8_t *im) {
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

    // What's in the tiles around each, with room to write past the end.
    uint8_t *mins3 = checked_realloc(NULL, size), *maxs3 = checked_realloc(NULL, size);
    for (int ty = 0; ty < th; ty++) {
        size_t at = (size_t)(ty + 1) * ts + 1;
        spread(mins + at, ts, tw, mins3 + ty * ts, false);
        spread(maxs + at, ts, tw, maxs3 + ty * ts, true);
    }
    int min_diff = imax(MIN_CONTRAST, noise_level(mins3, maxs3, ts, tw, th));
    for (int ty = 0; ty < th; ty++) {
        const uint8_t *min = mins3 + ty * ts, *max = maxs3 + ty * ts;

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

    free(mins);
    free(maxs);
    free(mins3);
    free(maxs3);
    return out;
}

// ---------------------------------------------------------------------------
// Connected components

/** A horizontal run of pixels with the same value. */
struct run {
    /** Another run in the same component, or itself. Never a later run. */
    uint32_t parent;
    /** The number of pixels in the component, for a run that is its own parent. */
    uint32_t size;
    /** The first and last pixels' x coordinates. */
    uint16_t start, end;
    uint8_t value;
    /** Whether the component is too small to matter. */
    bool small;
};

/**
 * Consecutive points, half a pixel apart, on the edge between two runs of
 * opposite colours in neighbouring rows.
 */
struct span {
    /** The runs above and below. */
    uint32_t above, below;
    /** The points' coordinates, in half pixels. */
    uint16_t x0, x1, y;
    /** Whether it's the run below that's white. */
    uint16_t white_below;
};

/** An array that keeps its memory for the next image. */
#define BUFFER(type) struct { type *at; size_t capacity; }

/** Makes room in a buffer, keeping what's in it. */
#define RESERVE(buffer, n)                                                      \
    do {                                                                        \
        size_t n_ = (n);                                                        \
        if (n_ > (buffer).capacity) {                                           \
            (buffer).capacity = n_ + n_ / 2;                                    \
            (buffer).at = checked_realloc(                                      \
                (buffer).at, (buffer).capacity * sizeof(*(buffer).at));         \
        }                                                                       \
    } while (0)

static BUFFER(struct run) runs;
static BUFFER(struct span) spans;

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
        run[n] = (struct run){n, end_ - start + 1, start, end_, p[end_], 0}; \
        start = end_ + 1;                                                    \
        n++;                                                                 \
    } while (0)

    int x = 0;
    for (; x + 64 < w; x += 64) {
        uint64_t ends = 0;
        for (int i = 0; i < 64; i += 16) {
            v128_t same = wasm_i8x16_eq(wasm_v128_load(p + x + i),
                                        wasm_v128_load(p + x + i + 1));
            ends |= (uint64_t)(~wasm_i8x16_bitmask(same) & 0xffff) << i;
        }
        for (; ends; ends &= ends - 1) END_RUN(x + __builtin_ctzll(ends));
    }
    for (; x < w - 1; x++) {
        if (p[x] != p[x + 1]) END_RUN(x);
    }
    END_RUN(w - 1);
#undef END_RUN
    return n;
}

/**
 * Finds connected components and the edges between them. White pixels connect
 * to all 8 neighbours, but black ones only to 4. Afterwards, each run's parent
 * is its component's root. Outputs the numbers of runs and spans.
 */
static void find_components(image_u8_t *im, uint32_t *run_count, size_t *span_count) {
    int w = im->width, h = im->height;
    uint32_t n = 0, above = 0;
    size_t s = 0;

    for (int y = 0; y < h; y++) {
        RESERVE(runs, n + (size_t)w);
        struct run *run = runs.at;
        uint32_t i = above, j = n;
        above = n;
        n = find_runs(im->buf + y * im->stride, w, run, n);
        if (y == 0) continue;

        // Go through each pair of runs that touch, in this row and the one
        // above. There are at most two for each place that a run ends, and one
        // for each corner that four meet at.
        RESERVE(spans, s + 4 * (size_t)w);
        struct span *span = spans.at;
        const int edge_y = 2 * y - 1;
        for (;;) {
            struct run a = run[i], b = run[j];
            uint8_t different = a.value ^ b.value;
            // Inverting NO_CONTRAST gives 128, so it's not the opposite of
            // anything. Always write this, but only sometimes keep it, since
            // which is hard for the processor to predict.
            span[s] = (struct span){
                i, j,
                2 * imax(a.start, b.start) - (a.start != b.start),
                2 * imin(a.end, b.end) + (a.end != b.end), edge_y, b.value & 1};
            s += different == 255;
            if (different == 0 && a.value != NO_CONTRAST) join(run, i, j);

            if (a.end != b.end) {
                bool next_above = a.end < b.end;
                i += next_above;
                j += !next_above;
                continue;
            }
            if (a.end == w - 1) break;
            // Four runs meet at a corner, so also look at the diagonals.
            uint8_t a2 = run[i + 1].value, b2 = run[j + 1].value;
            bool down = (a.value ^ b2) == 255, up = (a2 ^ b.value) == 255;
            span[s] = (struct span){down ? i : i + 1, down ? j + 1 : j,
                                    2 * a.end + 1, 2 * a.end + 1, edge_y,
                                    (down ? b2 : b.value) & 1};
            s += down | up;
            if ((a.value & b2) == 255) join(run, i, j + 1);
            if ((a2 & b.value) == 255) join(run, i + 1, j);
            i++;
            j++;
        }
    }

    // Parents come before their children, so are already up to date.
    struct run *run = runs.at;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t root = run[run[i].parent].parent;
        run[i].parent = root;
        if (root != i) run[root].size += run[i].size;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (run[run[i].parent].size < MIN_COMPONENT_PIXELS) run[i].small = true;
    }
    *run_count = n;
    *span_count = s;
}

// ---------------------------------------------------------------------------
// Clustering

#define NONE UINT32_MAX

/** The points along the edge between one black and one white component. */
struct edge {
    uint32_t a, b;
    /** The next edge with the same hash, or NONE. */
    uint32_t next;
    /** How many points it has. */
    uint32_t size;
    /** The range of the points' coordinates, in half pixels. */
    uint16_t x0, x1, y0, y1;
    /**
     * Totals over the points where it's level, and then where it's upright, of
     * which way white is (-1 or 1), and that times the point's position. They
     * can overflow, but not for edges that are short enough to be used.
     */
    uint32_t down, down_y, right, right_x;
    /**
     * Where its points start in `points`, or NONE if it can't be a tag.
     * find_points() moves this to their end.
     */
    uint32_t start;
};

#define EDGE_BUCKETS 16384

static uint32_t bucket[EDGE_BUCKETS];
static BUFFER(struct edge) edges;
/** The edge that each span, and the end of each run, belongs to, or NONE. */
static BUFFER(uint32_t) span_edge;
static BUFFER(uint32_t) run_edge;
/** Points grouped by edge: x in the low half, and y in the high half. */
static BUFFER(uint32_t) points;

/** Finds or adds the edge between two components. Needs room for one more. */
static uint32_t find_edge(uint32_t a, uint32_t b, uint32_t *count) {
    uint32_t lo = a < b ? a : b, hi = a < b ? b : a;
    uint32_t hash = (lo * 0x9e3779b1u) ^ (hi * 0x85ebca77u);
    uint32_t *head = &bucket[(hash ^ hash >> 15) % EDGE_BUCKETS];
    struct edge *edge = edges.at;
    for (uint32_t i = *head; i != NONE; i = edge[i].next) {
        if (edge[i].a == lo && edge[i].b == hi) return i;
    }
    edge[*count] = (struct edge){
        .a = lo, .b = hi, .next = *head, .x0 = UINT16_MAX, .y0 = UINT16_MAX};
    return *head = (*count)++;
}

/** Adds points to what's known of an edge. */
static void extend(struct edge *e, int x0, int x1, int y) {
    e->size += x1 - x0 + 1;
    if (x0 < e->x0) e->x0 = x0;
    if (x1 > e->x1) e->x1 = x1;
    if (y < e->y0) e->y0 = y;
    if (y > e->y1) e->y1 = y;
}

/**
 * Groups the points halfway between black pixels and their white neighbours by
 * the components on either side. Returns the number of edges.
 */
static uint32_t find_edges(uint32_t run_count, size_t span_count) {
    const struct run *run = runs.at;
    memset(bucket, 0xff, sizeof(bucket));
    RESERVE(span_edge, span_count);
    RESERVE(run_edge, run_count);
    uint32_t count = 0;

    // The latest edge, since the next points are likely to be on it too.
    uint32_t last_a = NONE, last_b = NONE, last = NONE;
#define FIND(a, b)                                                             \
    do {                                                                       \
        if ((a) != last_a || (b) != last_b) {                                  \
            RESERVE(edges, count + (size_t)1);                                 \
            last = find_edge(a, b, &count);                                    \
            last_a = (a);                                                      \
            last_b = (b);                                                      \
        }                                                                      \
    } while (0)

    for (size_t i = 0; i < span_count; i++) {
        const struct span *s = &spans.at[i];
        const struct run *above = &run[s->above], *below = &run[s->below];
        span_edge.at[i] = NONE;
        if (above->small | below->small) continue;
        uint32_t a = above->parent, b = below->parent;
        FIND(a, b);
        span_edge.at[i] = last;
        struct edge *e = &edges.at[last];
        extend(e, s->x0, s->x1, s->y);
        int down = s->white_below ? s->x1 - s->x0 + 1 : s->x0 - s->x1 - 1;
        e->down += down;
        e->down_y += down * s->y;
    }

    // Where runs of opposite colours meet in the same row. The next run is in
    // the next row after a row's last one, which starts from 0.
    int y = 0;
    for (uint32_t i = 0; i + 1 < run_count; i++) {
        const struct run *r = &run[i];
        run_edge.at[i] = NONE;
        if (r[1].start == 0) {
            y++;
            continue;
        }
        if (((r[0].value ^ r[1].value) != 255) | r[0].small | r[1].small) continue;
        uint32_t a = r[0].parent, b = r[1].parent;
        FIND(a, b);
        run_edge.at[i] = last;
        struct edge *e = &edges.at[last];
        int x = 2 * r->end + 1;
        extend(e, x, x, 2 * y);
        int right = r[1].value ? 1 : -1;
        e->right += right;
        e->right_x += right * x;
    }
#undef FIND
    return count;
}

/** Lists the points of each edge that has a start. */
static void find_points(uint32_t run_count, size_t span_count, uint32_t total) {
    // With room for SIMD to go past the end.
    RESERVE(points, total + (size_t)4);
    struct edge *edge = edges.at;
    // Moves each edge's start to its end.
    for (size_t i = 0; i < span_count; i++) {
        uint32_t owner = span_edge.at[i];
        if (owner == NONE || edge[owner].start == NONE) continue;
        const struct span *s = &spans.at[i];
        uint32_t *out = points.at + edge[owner].start;
        int n = s->x1 - s->x0 + 1;
        uint32_t first = (uint32_t)s->y << 16 | s->x0;
        for (int j = 0; j < n; j++) out[j] = first + j;
        edge[owner].start += n;
    }
    int y = 0;
    for (uint32_t i = 0; i + 1 < run_count; i++) {
        const struct run *r = &runs.at[i];
        uint32_t owner = run_edge.at[i];
        if (owner != NONE && edge[owner].start != NONE)
            points.at[edge[owner].start++] = (uint32_t)(2 * y) << 16 | (2 * r->end + 1);
        y += r[1].start == 0;
    }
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
static uint64_t *merge_sort(uint64_t *key, uint64_t *tmp, int n) {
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

#define MAX_SORT_BITS 14
/** More keys than this in one bucket are slow to sort by insertion. */
#define MAX_IN_BUCKET 32

/**
 * Sorts keys, using `tmp` as space, and returns whichever of the two the
 * result ends up in. Angles are usually spread quite evenly, so putting them in
 * about as many buckets as there are keys leaves them nearly sorted.
 */
static uint64_t *sort_keys(uint64_t *key, uint64_t *tmp, int n) {
    static uint32_t next[1 << MAX_SORT_BITS];
    int bits = imin(32 - __builtin_clz(n), MAX_SORT_BITS), shift = 64 - bits;
    memset(next, 0, sizeof(*next) << bits);
    for (int i = 0; i < n; i++) next[key[i] >> shift]++;
    uint32_t total = 0, most = 0;
    for (int i = 0; i < 1 << bits; i++) {
        uint32_t count = next[i];
        most = count > most ? count : most;
        next[i] = total;
        total += count;
    }
    if (most > MAX_IN_BUCKET) return merge_sort(key, tmp, n);

    for (int i = 0; i < n; i++) tmp[next[key[i] >> shift]++] = key[i];
    for (int i = 1; i < n; i++) {
        uint64_t k = tmp[i];
        int j = i;
        for (; j > 0 && tmp[j - 1] > k; j--) tmp[j] = tmp[j - 1];
        tmp[j] = k;
    }
    return tmp;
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

/** The middle of an edge. It's offset so as never to be level with a point. */
static float centre_x(const struct edge *edge) {
    return (edge->x0 + edge->x1) * 0.5 + 0.05118;
}
static float centre_y(const struct edge *edge) {
    return (edge->y0 + edge->y1) * 0.5 + -0.028581;
}

/** Whether an edge is white on the inside, which tells tags' borders apart. */
static bool is_reversed(const struct edge *edge) {
    float right = (int)edge->right, down = (int)edge->down;
    return (int)edge->right_x - centre_x(edge) * right + (int)edge->down_y -
               centre_y(edge) * down < 0;
}

/**
 * Fits a quad to an edge, returning whether it could be a tag. Does the same as
 * upstream's fit_quad(), but faster, for an edge that could_be_tag().
 */
static bool fast_fit_quad(apriltag_detector_t *td, image_u8_t *im, const struct edge *edge,
                          const uint32_t *point, int min_tag_width,
                          struct scratch *scratch, struct quad *quad) {
    int n = edge->size, i;
    // How many points to fit lines to, either side of each point.
    int ksz = imin(20, n / 12);
    float cx = centre_x(edge), cy = centre_y(edge);

    // Sort the points by angle around the centre. As in fit_quad(), compare the
    // quadrant and then the slope, but upstream adds these as floats, which
    // rounds the slope to 1/64 and leaves many points in an arbitrary order.
    uint64_t *key = scratch->key;
    const v128_t vcx = wasm_f32x4_splat(cx), vcy = wasm_f32x4_splat(cy);
    const v128_t low_half = wasm_u32x4_splat(0xffff);
    for (i = 0; i < n; i += 4) {
        // This can read past the edge's points, but not past all points.
        v128_t xy = wasm_v128_load(point + i);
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
        // How far through the quadrant it is, which increases with the slope
        // but is more evenly spread. This is always less than 1.
        v128_t part = wasm_f32x4_div(wasm_v128_bitselect(dx, dy, odd), wasm_f32x4_add(dx, dy));
        v128_t angle = wasm_v128_or(
            quadrant, wasm_i32x4_trunc_sat_f32x4(
                          wasm_f32x4_mul(part, wasm_f32x4_splat((1 << 30) - 64))));
        wasm_v128_store(key + i, wasm_i32x4_shuffle(xy, angle, 0, 4, 1, 5));
        wasm_v128_store(key + i + 2, wasm_i32x4_shuffle(xy, angle, 2, 6, 3, 7));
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

/** Which edges to look for tags in. */
struct limits {
    int min_tag_width;
    uint32_t min_size, max_size;
    bool normal_border, reversed_border;
};

static bool could_be_tag(const struct edge *edge, const struct limits *limits) {
    uint32_t n = edge->size;
    if (n < limits->min_size || n > limits->max_size) return false;
    int width = edge->x1 - edge->x0, height = edge->y1 - edge->y0;
    if (width * height < limits->min_tag_width) return false;
    // However it's turned, a quad's outline has as many points as its bounding
    // box's. Allow for some roughness, but not as much as noise and text have.
    if (n > ROUGHNESS * 2 * (width + height)) return false;
    return is_reversed(edge) ? limits->reversed_border : limits->normal_border;
}

/** Finds edges, and fits quads to those that could be the outlines of tags. */
static zarray_t *find_quads(apriltag_detector_t *td, image_u8_t *im) {
    // These are the same limits as in fit_quads(), do_quad_task() and fit_quad().
    struct limits limits = {.min_tag_width = 1000000};
    for (int i = 0; i < zarray_size(td->tag_families); i++) {
        apriltag_family_t *family;
        zarray_get(td->tag_families, i, &family);
        limits.min_tag_width = imin(limits.min_tag_width, family->width_at_border);
        limits.normal_border |= !family->reversed_border;
        limits.reversed_border |= family->reversed_border;
    }
    if (td->quad_decimate > 1) limits.min_tag_width /= td->quad_decimate;
    limits.min_tag_width = imax(limits.min_tag_width, 3);
    limits.min_size = imax(td->qtp.min_cluster_pixels, 24);
    limits.max_size = 2 * (2 * im->width + 2 * im->height);

    image_u8_t *threshim = fast_threshold(im);
    uint32_t run_count;
    size_t span_count;
    find_components(threshim, &run_count, &span_count);
    image_u8_destroy(threshim);
    uint32_t edge_count = find_edges(run_count, span_count);

    // Only find the points of the few edges that are needed.
    uint32_t total = 0, longest = 0;
    for (uint32_t i = 0; i < edge_count; i++) {
        struct edge *edge = &edges.at[i];
        edge->start = NONE;
        if (!could_be_tag(edge, &limits)) continue;
        edge->start = total;
        total += edge->size;
        longest = imax(longest, edge->size);
    }
    find_points(run_count, span_count, total);

    struct scratch scratch = {
        .key = checked_realloc(NULL, (longest + 4) * sizeof(uint64_t)),
        .key_tmp = checked_realloc(NULL, (longest + 4) * sizeof(uint64_t)),
        .lfp = checked_realloc(NULL, (longest + 1) * sizeof(struct line_fit_pt)),
        .err = checked_realloc(NULL, (longest + 1) * sizeof(double)),
        .smooth = checked_realloc(NULL, (longest + 1) * sizeof(double)),
    };

    zarray_t *quads = zarray_create(sizeof(struct quad));
    for (uint32_t i = 0; i < edge_count; i++) {
        const struct edge *edge = &edges.at[i];
        if (edge->start == NONE) continue;
        // `start` is now the end of the edge's points.
        const uint32_t *point = points.at + edge->start - edge->size;
        struct quad quad = {.reversed_border = is_reversed(edge)};
        if (fast_fit_quad(td, im, edge, point, limits.min_tag_width, &scratch, &quad))
            zarray_add(quads, &quad);
    }

    free(scratch.key);
    free(scratch.key_tmp);
    free(scratch.lfp);
    free(scratch.err);
    free(scratch.smooth);
    return quads;
}

zarray_t *apriltag_quad_thresh(apriltag_detector_t *td, image_u8_t *im) {
    // Points' coordinates are in half pixels, and must fit in 16 bits.
    assert(im->width < 32768 && im->height < 32768);
    return find_quads(td, im);
}
