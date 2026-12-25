// The changed area of a copied image (runtime/snap_area.h): no Vulkan, no game files.
#include <stdio.h>
#include <string.h>

#include "snap_area.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

#define N 64   // the image is N x N
static uint8_t image[N][N], copy[N][N];
static uint32_t seed = 1;
static int rnd(int n) { return (int)((seed = seed * 1664525u + 1013904223u) >> 16) % n; }

static int overlaps(const SnapArea *a) {
    for (int i = 0; i < a->n; i++)
        for (int j = i + 1; j < a->n; j++)
            if (a->r[i].x0 < a->r[j].x1 && a->r[j].x0 < a->r[i].x1 && a->r[i].y0 < a->r[j].y1 && a->r[j].y0 < a->r[i].y1) return 1;
    return 0;
}

int main(void) {
    SnapArea a = {0};
    snap_area_add(&a, (SnapRect){5, 5, 5, 9});   // empty
    snap_area_add(&a, (SnapRect){5, 9, 8, 5});
    CHECK(a.n == 0 && snap_area_size(&a) == 0);
    snap_area_add(&a, (SnapRect){0, 0, 10, 10});
    snap_area_add(&a, (SnapRect){2, 2, 4, 4});     // inside
    snap_area_add(&a, (SnapRect){10, 0, 20, 10});  // side by side: they stay two
    CHECK(a.n == 2 && snap_area_size(&a) == 200);
    snap_area_add(&a, (SnapRect){9, 9, 11, 11});   // touches both: one around all three
    CHECK(a.n == 1 && a.r[0].x1 == 20 && a.r[0].y1 == 11);
    // the largest image: no overflow
    a.n = 0;
    snap_area_add(&a, (SnapRect){0, 0, 32768, 32768});
    CHECK(snap_area_size(&a) == 32768ll * 32768);

    // Painting at random and copying only the area keeps the copy equal to the image, whatever the order.
    for (int round = 0; round < 20000; round++) {
        a.n = 0;
        int paints = 1 + rnd(30);
        for (int p = 0; p < paints; p++) {
            int x = rnd(N), y = rnd(N), w = rnd(round & 1 ? 6 : N - x + 1), h = rnd(round & 1 ? 6 : N - y + 1);
            SnapRect q = {x, y, x + w < N ? x + w : N, y + h < N ? y + h : N};
            for (int j = q.y0; j < q.y1; j++)
                for (int i = q.x0; i < q.x1; i++) image[j][i] = (uint8_t)rnd(256);
            snap_area_add(&a, q);
            if (a.n > SNAP_RECTS || overlaps(&a)) { CHECK(!"more rectangles than fit, or two that overlap"); break; }
        }
        for (int k = 0; k < a.n; k++)
            for (int j = a.r[k].y0; j < a.r[k].y1; j++)
                memcpy(&copy[j][a.r[k].x0], &image[j][a.r[k].x0], (size_t)(a.r[k].x1 - a.r[k].x0));
        if (memcmp(image, copy, sizeof image)) { CHECK(!"the copy differs from the image"); break; }
    }
    checks++;
    printf("snap_area: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
