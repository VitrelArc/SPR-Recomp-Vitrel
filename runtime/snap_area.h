// The part of an image that changed since it was last copied, as a few rectangles that do not overlap
// (vk_exec_draw.c feedback_snapshot). Pure arithmetic: tests/snap_area_test.c runs it alone.
#pragma once
#include <stdint.h>

#define SNAP_RECTS 8

typedef struct { int32_t x0, y0, x1, y1; } SnapRect;   // x1 and y1 lie outside
typedef struct { int n; SnapRect r[SNAP_RECTS]; } SnapArea;

static inline int64_t snap_rect_size(SnapRect q) { return (int64_t)(q.x1 - q.x0) * (q.y1 - q.y0); }

static inline SnapRect snap_rect_union(SnapRect a, SnapRect b) {
    return (SnapRect){a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1};
}

// Adds q. Rectangles that overlap become the one around both; so do the two that grow least when all are in use.
static inline void snap_area_add(SnapArea *a, SnapRect q) {
    if (q.x1 <= q.x0 || q.y1 <= q.y0) return;
    for (int i = 0; i < a->n; i++)
        if (q.x0 >= a->r[i].x0 && q.y0 >= a->r[i].y0 && q.x1 <= a->r[i].x1 && q.y1 <= a->r[i].y1) return;
    for (;;) {
        int hit = -1;
        for (int i = 0; i < a->n && hit < 0; i++)
            if (q.x0 < a->r[i].x1 && a->r[i].x0 < q.x1 && q.y0 < a->r[i].y1 && a->r[i].y0 < q.y1) hit = i;
        if (hit < 0) {
            if (a->n < SNAP_RECTS) break;
            int64_t least = INT64_MAX;
            for (int i = 0; i < a->n; i++) {
                int64_t grow = snap_rect_size(snap_rect_union(q, a->r[i])) - snap_rect_size(a->r[i]);
                if (grow < least) least = grow, hit = i;
            }
        }
        q = snap_rect_union(q, a->r[hit]);
        a->r[hit] = a->r[--a->n];
    }
    a->r[a->n++] = q;
}

static inline int64_t snap_area_size(const SnapArea *a) {
    int64_t n = 0;
    for (int i = 0; i < a->n; i++) n += snap_rect_size(a->r[i]);
    return n;
}
