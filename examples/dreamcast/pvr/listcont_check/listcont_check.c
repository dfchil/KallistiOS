/* KallistiOS ##version##

   listcont_check.c
   Copyright (C) 2026 Daniel Fairchild

   Hardware check of TA list continuation: renders scenes in several list
   groups, directly and with vertex DMA, with the same bins in every group
   and with each group's own bins, then reads pixels back from the frame
   buffer and compares them with the colours the groups must leave.

   Cases:
   - one group, as without list continuation;
   - three groups with the opaque, translucent and punch-through lists: depth
     carried from group to group, a translucent group between opaque ones;
   - the same scene where group 0 only has opaque bins, group 1 only
     translucent bins, group 2 opaque and punch-through bins;
   - eight groups, one stripe each;
   - 300 polygons in one tile in a middle group, with 8-word bins, so the
     tile's list runs into the shared overflow OPBs.

   Prints one line per checked pixel and "LISTCONT RESULT: PASS" or FAIL.
   Build with -DFSAA=1 to run every case with FSAA, -DFRAMES=n to render n
   frames per case (12 by default).
*/

#include <kos.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef FSAA
#define FSAA 0
#endif

/* Frames rendered per case before the pixels are read */
#ifndef FRAMES
#define FRAMES 12
#endif

KOS_INIT_FLAGS(INIT_DEFAULT);

#define DMA_BUF_SIZE (256 * 1024)
#define LIST_COUNT 5   /* opaque, opaque modifier, translucent, translucent modifier, punch-through */

static uint8_t dma_buf[LIST_COUNT][DMA_BUF_SIZE] __attribute__((aligned(32)));

static int failures;
static int checks;

enum {
    C_BG = 0x001f, C_RED = 0xf800, C_GREEN = 0x07e0, C_YELLOW = 0xffe0,
    C_CYAN = 0x07ff, C_MAGENTA = 0xf81f, C_WHITE = 0xffff, C_GREY = 0x8410,
    C_BLACK = 0x0000
};

static uint32_t argb_of(uint16_t c) {
    uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;

    return 0xff000000 | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) |
           (b << 3 | b >> 2);
}

static void quad(pvr_list_t list, float x0, float y0, float x1, float y1,
                 float z, uint16_t colour) {
    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t hdr;
    pvr_vertex_t v[4] __attribute__((aligned(32)));
    uint32_t argb = argb_of(colour);
    float sx = FSAA ? 2.0f : 1.0f;
    int i;

    pvr_poly_cxt_col(&cxt, list);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.comparison = PVR_DEPTHCMP_GREATER;
    cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
    pvr_poly_compile(&hdr, &cxt);

    for(i = 0; i < 4; i++) {
        v[i].flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        v[i].x = ((i & 1) ? x1 : x0) * sx;
        v[i].y = (i & 2) ? y1 : y0;
        v[i].z = z;
        v[i].argb = argb;
        v[i].oargb = 0;
    }

    pvr_prim(&hdr, sizeof(hdr));
    pvr_prim(v, sizeof(v));
}

static void check(const char *name, int x, int y, uint16_t want) {
    /* With FSAA too, the frame buffer is 640 pixels wide: the PVR scales
       the tiles down as it writes them out. */
    uint16_t got = vram_s[y * 640 + x];

    checks++;

    if(got != want)
        failures++;

    printf("LISTCONT %-14s %3d,%3d %04x want %04x %s\n", name, x, y, got,
           want, got == want ? "ok" : "FAIL");
}

/* Start a PVR with `groups` list groups, the given bins (one set for all,
   or one per group), DMA or not. */
static void start(int groups, const pvr_list_group_params_t *per_group,
                  const int bins[LIST_COUNT], int dma) {
    pvr_init_params_t params = {
        { bins[0], bins[1], bins[2], bins[3], bins[4] },
        512 * 1024, dma != 0, FSAA, 0, 3, 0, groups, per_group
    };
    int i;

    if(pvr_init(&params) < 0) {
        printf("LISTCONT pvr_init failed\n");
        exit(1);
    }

    pvr_set_bg_color(0.0f, 0.0f, 1.0f);

    if(dma) {
        for(i = 0; i < LIST_COUNT; i++) {
            int used = 0, g;

            for(g = 0; g < groups; g++)
                used |= per_group ? per_group[g].opb_sizes[i] : bins[i];

            /* dma 2: only the opaque list is collected in RAM, the others
               are submitted directly ("hybrid") */
            if(used && (dma == 1 || i == PVR_LIST_OP_POLY))
                pvr_set_vertbuf(i, dma_buf[i], DMA_BUF_SIZE);
        }
    }
}

static void finish(void) {
    if(pvr_wait_ready() < 0) {
        printf("LISTCONT pvr_wait_ready timed out\n");
        failures++;
    }

    pvr_wait_render_done();
    vid_waitvbl();
    vid_waitvbl();
}

/* Three groups: red (opaque), green (translucent, nearer), then yellow
   (opaque, nearest), cyan (opaque, behind the red) and magenta
   (punch-through, nearest). */
static void scene3(void) {
    pvr_scene_begin();
    pvr_list_begin(PVR_LIST_OP_POLY);
    quad(PVR_LIST_OP_POLY, 80, 80, 560, 400, 1.0f, C_RED);
    pvr_list_finish();
    pvr_list_continue();
    pvr_list_begin(PVR_LIST_TR_POLY);
    quad(PVR_LIST_TR_POLY, 160, 120, 480, 360, 2.0f, C_GREEN);
    pvr_list_finish();
    pvr_list_continue();
    pvr_list_begin(PVR_LIST_OP_POLY);
    quad(PVR_LIST_OP_POLY, 240, 180, 400, 300, 3.0f, C_YELLOW);
    quad(PVR_LIST_OP_POLY, 500, 120, 540, 360, 0.5f, C_CYAN);
    pvr_list_finish();
    pvr_list_begin(PVR_LIST_PT_POLY);
    quad(PVR_LIST_PT_POLY, 300, 96, 340, 112, 4.0f, C_MAGENTA);
    pvr_list_finish();
    pvr_scene_finish();
}

static void check3(const char *name) {
    check(name, 10, 10, C_BG);
    check(name, 100, 100, C_RED);
    check(name, 200, 150, C_GREEN);
    check(name, 320, 240, C_YELLOW);
    check(name, 520, 240, C_RED);
    check(name, 320, 104, C_MAGENTA);
}

static void case3(int dma, int per_group) {
    static const pvr_list_group_params_t groups[3] = {
        { { PVR_BINSIZE_16, 0, 0, 0, 0 } },
        { { 0, 0, PVR_BINSIZE_16, 0, 0 } },
        { { PVR_BINSIZE_16, 0, 0, 0, PVR_BINSIZE_16 } },
    };
    static const int bins[LIST_COUNT] = {
        PVR_BINSIZE_16, 0, PVR_BINSIZE_16, 0, PVR_BINSIZE_16
    };
    char name[32];
    int f;

    snprintf(name, sizeof(name), "%s3%s",
             dma == 2 ? "mixed" : dma ? "dma" : "direct",
             per_group ? "-bins" : "");
    start(3, per_group ? groups : NULL, bins, dma);

    for(f = 0; f < FRAMES; f++) {
        pvr_wait_ready();
        scene3();
    }

    finish();
    check3(name);
    pvr_shutdown();
}

/* One group, as without list continuation: everything in one set of
   lists. */
static void case1(int dma) {
    static const int bins[LIST_COUNT] = {
        PVR_BINSIZE_16, 0, PVR_BINSIZE_16, 0, PVR_BINSIZE_16
    };
    const char *name = dma ? "dma1" : "direct1";
    int f;

    start(1, NULL, bins, dma);

    for(f = 0; f < FRAMES; f++) {
        pvr_wait_ready();
        pvr_scene_begin();
        pvr_list_begin(PVR_LIST_OP_POLY);
        quad(PVR_LIST_OP_POLY, 80, 80, 560, 400, 1.0f, C_RED);
        quad(PVR_LIST_OP_POLY, 240, 180, 400, 300, 3.0f, C_YELLOW);
        pvr_list_finish();
        pvr_list_begin(PVR_LIST_TR_POLY);
        quad(PVR_LIST_TR_POLY, 160, 120, 480, 360, 2.0f, C_GREEN);
        pvr_list_finish();
        pvr_list_begin(PVR_LIST_PT_POLY);
        quad(PVR_LIST_PT_POLY, 300, 96, 340, 112, 4.0f, C_MAGENTA);
        pvr_list_finish();
        pvr_scene_finish();
    }

    finish();
    check(name, 10, 10, C_BG);
    check(name, 100, 100, C_RED);
    check(name, 200, 150, C_GREEN);
    check(name, 320, 240, C_YELLOW);
    check(name, 320, 104, C_MAGENTA);
    pvr_shutdown();
}

static const uint16_t stripe[8] = {
    C_RED, C_GREEN, C_YELLOW, C_CYAN, C_MAGENTA, C_WHITE, C_GREY, C_BLACK
};

static void case8(int dma) {
    static const int bins[LIST_COUNT] = { PVR_BINSIZE_16, 0, 0, 0, 0 };
    const char *name = dma ? "dma8" : "direct8";
    int f, g;

    start(8, NULL, bins, dma);

    for(f = 0; f < FRAMES; f++) {
        pvr_wait_ready();
        pvr_scene_begin();

        for(g = 0; g < 8; g++) {
            if(g)
                pvr_list_continue();

            pvr_list_begin(PVR_LIST_OP_POLY);
            quad(PVR_LIST_OP_POLY, 40 + 70 * g, 100, 100 + 70 * g, 380, 1.0f,
                 stripe[g]);
            pvr_list_finish();
        }

        pvr_scene_finish();
    }

    finish();
    check(name, 10, 10, C_BG);

    for(g = 0; g < 8; g++)
        check(name, 70 + 70 * g, 240, stripe[g]);

    pvr_shutdown();
}

/* 300 polygons in one tile in group 1 of 3, 8-word bins. */
static void case_overflow(int dma) {
    static const int bins[LIST_COUNT] = { PVR_BINSIZE_8, 0, 0, 0, 0 };
    const char *name = dma ? "dma-overflow" : "direct-overflow";
    int f, i;

    start(3, NULL, bins, dma);

    for(f = 0; f < FRAMES; f++) {
        pvr_wait_ready();
        pvr_scene_begin();
        pvr_list_begin(PVR_LIST_OP_POLY);
        quad(PVR_LIST_OP_POLY, 80, 80, 560, 400, 1.0f, C_RED);
        pvr_list_finish();
        pvr_list_continue();
        pvr_list_begin(PVR_LIST_OP_POLY);

        for(i = 0; i < 300; i++)
            quad(PVR_LIST_OP_POLY, 484, 100, 500, 116, 2.0f + i * 0.001f,
                 i == 299 ? C_WHITE : C_GREY);

        pvr_list_finish();
        pvr_list_continue();
        pvr_list_begin(PVR_LIST_OP_POLY);
        quad(PVR_LIST_OP_POLY, 240, 180, 400, 300, 3.0f, C_YELLOW);
        pvr_list_finish();
        pvr_scene_finish();
    }

    finish();
    check(name, 100, 100, C_RED);
    check(name, 492, 108, C_WHITE);
    check(name, 320, 240, C_YELLOW);
    pvr_shutdown();
}

/* Three groups with vertex DMA, 60 KB of opaque polygons in the first: the
   time pvr_list_continue() takes (it must not wait for the DMA), and the
   time the next one waits. */
static void case_work(int dma) {
    static const int bins[LIST_COUNT] = { PVR_BINSIZE_16, 0, 0, 0, 0 };
    uint64_t t0, t1, t2, cont = 0, wait = 0;
    int f, i;

    const char *name = dma ? "dma-work" : "direct-work";

    start(3, NULL, bins, dma);

    for(f = 0; f < FRAMES; f++) {
        pvr_wait_ready();
        pvr_scene_begin();
        pvr_list_begin(PVR_LIST_OP_POLY);

        for(i = 0; i < 400; i++)
            quad(PVR_LIST_OP_POLY, 80, 80, 560, 400, 1.0f + i * 0.001f, C_RED);

        pvr_list_finish();
        t0 = timer_us_gettime64();
        pvr_list_continue();
        t1 = timer_us_gettime64();
        pvr_list_begin(PVR_LIST_OP_POLY);
        t2 = timer_us_gettime64();
        quad(PVR_LIST_OP_POLY, 240, 180, 400, 300, 3.0f, C_YELLOW);
        pvr_list_finish();
        pvr_list_continue();
        pvr_scene_finish();

        if(f) {
            cont += t1 - t0;
            wait += t2 - t1;
        }
    }

    finish();
    check(name, 100, 100, C_RED);
    check(name, 320, 240, C_YELLOW);
    printf("LISTCONT %s: continue %lu us, next list begin %lu us\n", name,
           (unsigned long)(cont / (FRAMES - 1)),
           (unsigned long)(wait / (FRAMES - 1)));
    pvr_shutdown();
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    printf("LISTCONT FSAA=%d\n", FSAA);

    case1(0);
    case1(1);
    case3(0, 0);
    case3(0, 1);
    case3(1, 0);
    case3(1, 1);
    case3(2, 0);
    case3(2, 1);
    case_work(0);
    case_work(1);
    case8(0);
    case8(1);
    case_overflow(0);
    case_overflow(1);

    printf("LISTCONT RESULT: %s (%d of %d pixels wrong)\n",
           failures ? "FAIL" : "PASS", failures, checks);

    return 0;
}
