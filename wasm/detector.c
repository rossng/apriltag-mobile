// Upstream's detector, with calls to modf(), which is slow in WebAssembly and
// takes much of the time spent refining the edges of tags, inlined.

#include <math.h>

static inline double inline_modf(double x, double *whole) {
    *whole = __builtin_trunc(x);
    return x - *whole;
}

#define modf inline_modf
#include "apriltag.c"
