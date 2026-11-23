/* KallistiOS ##version##

   examples/dreamcast/pvr/region_tiles/region_tiles.c
   Copyright (C) 2026 Daniel Fairchild

   Switch single PVR tiles off and on, and set their sort mode.

   The whole screen animates, with the tile grid drawn over it. A skipped
   tile is left out of the region array (pvr_set_tile_enabled()): the PVR
   neither renders nor writes it, so it freezes with its last picture (in
   fact the last two, since KOS renders into two frame buffers in turn).
   Each tile also holds a pair of overlapping translucent squares, sent
   nearer one first: in an autosorted tile the nearer (white) square is on
   top, in a presorted tile (pvr_set_tile_presort()) the farther (red) one.

   It starts with the right half of the screen presorted, and after a second
   skips a block of tiles, which then keep that picture.

   Controls:
     D-pad      move the cursor
     A          skip / render the tile under the cursor
     B          presort / autosort the tile under the cursor
     X          render every tile again, all autosorted
     Start      quit
*/

#include <math.h>
#include <stdbool.h>
#include <stdio.h>

#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/pvr.h>

static pvr_poly_hdr_t op_hdr, tr_hdr, pt_hdr;
static int tile_cols, tile_rows, tile_px;
static bool skipped[64][64], presorted[64][64];
static int cur_x, cur_y;

static void vert(float x, float y, float z, uint32_t argb, bool eol) {
    pvr_vertex_t vx;

    vx.flags = eol ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
    vx.x = x;
    vx.y = y;
    vx.z = z;
    vx.u = vx.v = 0.0f;
    vx.argb = argb;
    vx.oargb = 0;
    pvr_prim(&vx, sizeof(vx));
}

static void quad(float x0, float y0, float x1, float y1, float z,
                 uint32_t argb) {
    vert(x0, y1, z, argb, false);
    vert(x0, y0, z, argb, false);
    vert(x1, y1, z, argb, false);
    vert(x1, y0, z, argb, true);
}

static void set_skipped(int x, int y, bool skip) {
    skipped[y][x] = skip;
    pvr_set_tile_enabled(x, y, !skip);
}

static void set_presorted(int x, int y, bool presort) {
    presorted[y][x] = presort;
    pvr_set_tile_presort(x, y, presort);
}

static void report(void) {
    printf("region_tiles: tile %d,%d %s, %s\n", cur_x, cur_y,
           skipped[cur_y][cur_x] ? "skipped" : "rendered",
           presorted[cur_y][cur_x] ? "presorted" : "autosorted");
}

static void setup(void) {
    pvr_init_params_t params = {
        .opb_sizes = { PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16,
                       PVR_BINSIZE_0, PVR_BINSIZE_16 },
        .vertex_buf_size = 512 * 1024,
        .opb_overflow_count = 3,
    };
    pvr_poly_cxt_t cxt;
    int x, y;

    pvr_init(&params);
    pvr_set_bg_color(0.0f, 0.0f, 0.0f);

    pvr_get_tile_grid(&tile_cols, &tile_rows);
    tile_px = 640 / tile_cols;

    pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
    pvr_poly_compile(&op_hdr, &cxt);
    pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    pvr_poly_compile(&tr_hdr, &cxt);
    pvr_poly_cxt_col(&cxt, PVR_LIST_PT_POLY);
    pvr_poly_compile(&pt_hdr, &cxt);

    /* The right half presorted */
    for(y = 0; y < tile_rows; y++)
        for(x = tile_cols / 2; x < tile_cols; x++)
            set_presorted(x, y, true);

    cur_x = tile_cols / 2;
    cur_y = tile_rows / 2;
}

static void draw(float t) {
    int x, y;
    float px, py, s;

    pvr_wait_ready();
    pvr_scene_begin();

    /* Moving stripes over the whole screen */
    pvr_list_begin(PVR_LIST_OP_POLY);
    pvr_prim(&op_hdr, sizeof(op_hdr));

    for(y = 0; y < 480; y += 16) {
        s = sinf(t * 2.0f + y * 0.02f);
        vert(0, y + 16, 1.0f, 0xff202060, false);
        vert(0, y, 1.0f, 0xff4040a0, false);
        vert(320 + 300 * s, y + 16, 1.0f, 0xff20a040, false);
        vert(320 + 300 * s, y, 1.0f, 0xff60e080, false);
        vert(640, y + 16, 1.0f, 0xffa04020, false);
        vert(640, y, 1.0f, 0xffe08040, true);
    }

    pvr_list_finish();

    /* In every tile, a white square in front of a red one, sent first */
    pvr_list_begin(PVR_LIST_TR_POLY);
    pvr_prim(&tr_hdr, sizeof(tr_hdr));

    for(y = 0; y < tile_rows; y++) {
        for(x = 0; x < tile_cols; x++) {
            px = x * tile_px + tile_px / 2.0f;
            py = y * 32 + 16;
            s = tile_px / 4.0f;
            quad(px - s, py - 8, px + s / 2, py + 4, 5.0f, 0xc0ffffff);
            quad(px - s / 2, py - 4, px + s, py + 8, 4.0f, 0xc0ff2020);
        }
    }

    pvr_list_finish();

    /* Grid and cursor */
    pvr_list_begin(PVR_LIST_PT_POLY);
    pvr_prim(&pt_hdr, sizeof(pt_hdr));

    for(x = 1; x < tile_cols; x++)
        quad(x * tile_px, 0, x * tile_px + 1, 480, 50.0f, 0xff000000);

    for(y = 1; y < tile_rows; y++)
        quad(0, y * 32, 640, y * 32 + 1, 50.0f, 0xff000000);

    px = cur_x * tile_px;
    py = cur_y * 32;
    quad(px, py, px + tile_px, py + 2, 60.0f, 0xffffff00);
    quad(px, py + 30, px + tile_px, py + 32, 60.0f, 0xffffff00);
    quad(px, py, px + 2, py + 32, 60.0f, 0xffffff00);
    quad(px + tile_px - 2, py, px + tile_px, py + 32, 60.0f, 0xffffff00);
    pvr_list_finish();

    pvr_scene_finish();
}

int main(int argc, char *argv[]) {
    maple_device_t *cont;
    cont_state_t *st;
    uint32_t buttons, prev = 0, pressed;
    float t = 0.0f;
    int x, y, frame = 0;

    (void)argc;
    (void)argv;

    setup();
    printf("region_tiles: D-pad = cursor, A = skip, B = presort, X = reset, "
           "Start = exit\n");

    for(;;) {
        buttons = 0;

        if((cont = maple_enum_type(0, MAPLE_FUNC_CONTROLLER)) &&
           (st = (cont_state_t *)maple_dev_status(cont)))
            buttons = st->buttons;

        pressed = buttons & ~prev;
        prev = buttons;

        if(pressed & CONT_START)
            break;

        if((pressed & CONT_DPAD_LEFT) && cur_x > 0)
            cur_x--;
        if((pressed & CONT_DPAD_RIGHT) && cur_x < tile_cols - 1)
            cur_x++;
        if((pressed & CONT_DPAD_UP) && cur_y > 0)
            cur_y--;
        if((pressed & CONT_DPAD_DOWN) && cur_y < tile_rows - 1)
            cur_y++;

        if(pressed & CONT_A)
            set_skipped(cur_x, cur_y, !skipped[cur_y][cur_x]);

        if(pressed & CONT_B)
            set_presorted(cur_x, cur_y, !presorted[cur_y][cur_x]);

        if(pressed & CONT_X) {
            for(y = 0; y < tile_rows; y++)
                for(x = 0; x < tile_cols; x++)
                    skipped[y][x] = presorted[y][x] = false;

            pvr_set_rect_enabled(0, 0, 640, 480, true);
            pvr_set_presort_mode(false);
        }

        if(pressed)
            report();

        /* After a second, a block of tiles stops being rendered */
        if(++frame == 60) {
            for(y = 4; y < 8; y++)
                for(x = 3; x < 7; x++)
                    set_skipped(x, y, true);
        }

        draw(t);
        t += 1.0f / 60.0f;
    }

    pvr_wait_ready();
    pvr_shutdown();

    return 0;
}
