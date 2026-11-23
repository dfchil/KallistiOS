/* KallistiOS ##version##

   pvr_buffers.c
   Copyright (C) 2002, 2004 Megan Potter
   Copyright (C) 2014 Lawrence Sebald

 */

#include <assert.h>
#include <stdio.h>
#include <dc/pvr.h>
#include <dc/video.h>
#include <kos/regfield.h>
#include <kos/dbglog.h>

#include <string.h>
#include "pvr_internal.h"

/*

  This module handles buffer allocation for the structures that the
  TA feed into, and which the ISP/TSP read from during the scene
  rendering.

*/


/* There's quite a bit of byte vs word conversion in this file
 * these macros just help make that more readable */
#define BYTES_TO_WORDS(x) ((x) >> 2)
#define WORDS_TO_BYTES(x) ((x) << 2)

#define LIST_ENABLED(i) (pvr_state.lists_enabled & BIT(i))

uint32_t pvr_ra_group_flags(int p, int group_count, bool presort) {
    uint32_t flags = presort ? PVR_RA_PRESORT : 0;

    /* Every group after the first keeps the depth and colour of the tile, and
       every group before the last keeps the tile on chip. */
    if(p > 0)
        flags |= PVR_RA_ZKEEP;

    if(p < group_count - 1)
        flags |= PVR_RA_NO_WRITEOUT;

    return flags;
}

size_t pvr_ra_write(uint32_t tile_matrix, int tw, int th,
                    const pvr_ra_group_t *groups, int group_count,
                    const volatile uint64_t *skipped) {
    uint32_t *vr, *first;   /* Note: We're working in 4-byte pointer maths here */
    const pvr_ra_group_t *group;
    uint32_t flags;
    int x, y, p, i, tn;

    vr = (uint32_t *)PVR_RAM_BASE + BYTES_TO_WORDS(tile_matrix - PVR_TILE_MATRIX_HEADER_SIZE);

    /*
        FIXME? Is this header necessary? If we're moving the tilematrix
        register to after it, how does the Dreamcast know this is here?
    */

    /* Header of zeros */
    for(i = 0; i < PVR_TILE_MATRIX_HEADER_SIZE; i += 4)
        *vr++ = 0;

    first = vr;

    /* Initial init tile */
    vr[0] = PVR_RA_NO_WRITEOUT;
    vr[1] = PVR_RA_LIST_EMPTY;
    vr[2] = PVR_RA_LIST_EMPTY;
    vr[3] = PVR_RA_LIST_EMPTY;
    vr[4] = PVR_RA_LIST_EMPTY;
    vr[5] = PVR_RA_LIST_EMPTY;
    vr += PVR_RA_ENTRY_WORDS;

    /*
        This sets up the addresses for each list, for each tile, for each
        group. If a list isn't enabled, then we set the address to 0x80000000
        which tells the PVR to ignore it.

        Memory for each frame is arranged sort-of like this:

        [vertex_buffer | object pointer buffers | tilematrix header | tile matrix]

        The entries of a tile's groups follow each other, in group order.
    */
    for(x = 0; x < tw; x++) {
        for(y = 0; y < th; y++) {
            if(skipped && ((skipped[y] >> x) & 1))
                continue;

            tn = (tw * y) + x;

            for(p = 0; p < group_count; p++) {
                group = groups + p;
                flags = group->flags & PVR_RA_FLAGS_MASK;

                if(group->presort && ((group->presort[y] >> x) & 1))
                    flags |= PVR_RA_PRESORT;

                /* Control word */
                vr[0] = PVR_RA_TILE_Y(y) | PVR_RA_TILE_X(x) | flags;

                /* Opaque poly, opaque volume mod, translucent poly,
                   translucent volume mod and punch-thru poly buffers */
                for(i = 0; i < PVR_OPB_COUNT; i++) {
                    if(group->opb[i] & PVR_RA_LIST_EMPTY)
                        vr[1 + i] = PVR_RA_LIST_EMPTY;
                    else
                        vr[1 + i] = group->opb[i] + (group->bin_size[i] * tn);
                }

                vr += PVR_RA_ENTRY_WORDS;
            }
        }
    }

    /* The hardware never finishes a render whose last entry has
       PVR_RA_NO_WRITEOUT set, as the dummy entry has. With every tile
       skipped, the array is marked empty and the render isn't started at
       all (see pvr_render_lists()). */
    vr[-PVR_RA_ENTRY_WORDS] |= PVR_RA_LAST;

    return WORDS_TO_BYTES(vr - first);
}

/* Bit mask of tile columns x0 to x1 (inclusive) in one row of the per-tile
   tables. */
static inline uint64_t pvr_tile_cols(int x0, int x1) {
    uint64_t hi = (x1 >= 63) ? ~0ULL : ((1ULL << (x1 + 1)) - 1);

    return hi & ~((1ULL << x0) - 1);
}

/* (Re)build the region array of TA buffer which from the per-tile tables.

   If skip is true, tiles marked in tile_skipped are left out in every group,
   so the PVR neither renders them nor writes them to the frame buffer. */
static void pvr_build_tile_matrix(int which, bool skip) {
    volatile pvr_ta_buffers_t *buf;
    struct pvr_cache *c;
    pvr_ra_group_t groups[PVR_MAX_LIST_GROUPS];
    uint32_t base;
    size_t size;
    int p, i, y;

    buf = pvr_state.ta_buffers + which;

    /* Each group has its own first object pointer blocks, one group after the
       other in the OPB area, each list's blocks after the previous list's. */
    for(p = 0; p < pvr_state.group_count; p++) {
        groups[p].flags = pvr_ra_group_flags(p, pvr_state.group_count, false);
        groups[p].presort = pvr_state.tile_presort[p];
        base = buf->opb + pvr_state.group_opb[p];

        for(i = 0; i < PVR_OPB_COUNT; i++) {
            groups[p].bin_size[i] = pvr_state.group_bin_size[p][i];

            if(pvr_state.group_lists[p] & BIT(i)) {
                groups[p].opb[i] = base;
                base += groups[p].bin_size[i] * pvr_state.tw * pvr_state.th;
            }
            else {
                groups[p].opb[i] = PVR_RA_LIST_EMPTY;
            }
        }
    }

    /* A cache attached to a list slot supplies that list in the first group,
       from the copy that belongs to this TA buffer. */
    for(i = 0; i < PVR_OPB_COUNT; i++) {
        c = pvr_state.slot_cache[i];

        if(c) {
            groups[0].opb[i] = c->base[which] + c->opb_addresses[i];
            groups[0].bin_size[i] = c->opb_block[i];
        }
    }

    size = pvr_ra_write(buf->tile_matrix, pvr_state.tw, pvr_state.th,
                        groups, pvr_state.group_count,
                        skip ? pvr_state.tile_skipped : NULL);

    buf->tile_matrix_empty = (size == PVR_RA_SIZE(0, 0, 0));

    /* Remember what this array was built from */
    for(y = 0; y < pvr_state.th; y++) {
        for(p = 0; p < pvr_state.group_count; p++)
            buf->tile_matrix_presort[p][y] = pvr_state.tile_presort[p][y];

        buf->tile_matrix_skipped[y] = pvr_state.tile_skipped[y];
    }

    buf->tile_matrix_skips = skip;
}

/* Does the region array of TA buffer which match the per-tile state? */
static bool pvr_tile_matrix_current(int which, bool skip) {
    volatile pvr_ta_buffers_t *buf = pvr_state.ta_buffers + which;
    int y, p;

    if(buf->tile_matrix_skips != skip)
        return false;

    for(y = 0; y < pvr_state.th; y++) {
        for(p = 0; p < pvr_state.group_count; p++)
            if(buf->tile_matrix_presort[p][y] != pvr_state.tile_presort[p][y])
                return false;

        if(skip && buf->tile_matrix_skipped[y] != pvr_state.tile_skipped[y])
            return false;
    }

    return true;
}

/* Fill all tile matrices */
void pvr_init_tile_matrices(bool presort) {
    int i, p;

    /* Every tile rendered, every tile of every group in the same sort mode */
    for(i = 0; i < PVR_TILE_MAX; i++) {
        for(p = 0; p < PVR_MAX_LIST_GROUPS; p++)
            pvr_state.tile_presort[p][i] = presort ? ~0ULL : 0;

        pvr_state.tile_skipped[i] = 0;
    }

    pvr_state.tiles_skipped = 0;

    for(i = 0; i < 2; i++)
        pvr_build_tile_matrix(i, false);
}

/* Rebuild both region arrays, for a change the per-tile tables don't show
   (a cache attached to a list slot). No render may be reading them. */
void pvr_rebuild_tile_matrices(void) {
    int i;

    for(i = 0; i < 2; i++)
        pvr_build_tile_matrix(i, pvr_state.ta_buffers[i].tile_matrix_skips);
}

/* Bring the region array of the TA buffer about to be filled up to date.
   Called once per scene, when the TA buffer is known to be free (no render
   reads it), and after curr_to_texture is set for the scene. */
void pvr_update_tile_matrix(void) {
    bool skip = !pvr_state.curr_to_texture && pvr_state.tiles_skipped;

    if(!pvr_tile_matrix_current(pvr_state.ta_target, skip))
        pvr_build_tile_matrix(pvr_state.ta_target, skip);
}

/* Set or clear a rectangle of tiles (inclusive tile coordinates, already
   clipped to the screen) in one of the per-tile tables. The region arrays
   are compared against the tables when a scene starts, so setting a state
   and setting it back before then costs nothing. */
static void pvr_tile_table_set(volatile uint64_t *table, int tx0, int ty0,
                               int tx1, int ty1, bool set) {
    uint64_t mask = pvr_tile_cols(tx0, tx1);
    int y, n;

    for(y = ty0; y <= ty1; y++)
        table[y] = set ? (table[y] | mask) : (table[y] & ~mask);

    if(table == pvr_state.tile_skipped) {
        for(y = 0, n = 0; y < pvr_state.th; y++)
            n += __builtin_popcountll(pvr_state.tile_skipped[y]);

        pvr_state.tiles_skipped = n;
    }
}

/* Set the sort mode of a rectangle of tiles in every group. */
static void pvr_tile_presort_set(int tx0, int ty0, int tx1, int ty1,
                                 bool presort) {
    int p;

    for(p = 0; p < pvr_state.group_count; p++)
        pvr_tile_table_set(pvr_state.tile_presort[p], tx0, ty0, tx1, ty1,
                           presort);
}

/* Clip a rectangle in tiles to the screen. Returns false if nothing is
   left. */
static bool pvr_tile_clip(int *tx0, int *ty0, int *tx1, int *ty1) {
    if(*tx0 < 0) *tx0 = 0;
    if(*ty0 < 0) *ty0 = 0;
    if(*tx1 >= pvr_state.tw) *tx1 = pvr_state.tw - 1;
    if(*ty1 >= pvr_state.th) *ty1 = pvr_state.th - 1;

    return pvr_state.valid && *tx0 <= *tx1 && *ty0 <= *ty1;
}

/* Convert a rectangle in screen pixels to the tiles it touches. With FSAA,
   each tile covers 16 screen pixels horizontally. */
static bool pvr_tile_rect(int x, int y, int w, int h,
                          int *tx0, int *ty0, int *tx1, int *ty1) {
    int tpw = pvr_state.fsaa ? 16 : 32;

    if(w <= 0 || h <= 0)
        return false;

    /* Clip first so that the divisions below never see negative values */
    if(x < 0) { w += x; x = 0; }
    if(y < 0) { h += y; y = 0; }

    if(w <= 0 || h <= 0)
        return false;

    *tx0 = x / tpw;
    *ty0 = y / 32;
    *tx1 = (x + w - 1) / tpw;
    *ty1 = (y + h - 1) / 32;

    return pvr_tile_clip(tx0, ty0, tx1, ty1);
}

int pvr_set_tile_presort(int tx, int ty, bool presort) {
    if(!pvr_state.valid || tx < 0 || ty < 0 ||
       tx >= pvr_state.tw || ty >= pvr_state.th)
        return -1;

    pvr_tile_presort_set(tx, ty, tx, ty, presort);

    return 0;
}

int pvr_set_tile_enabled(int tx, int ty, bool enabled) {
    if(!pvr_state.valid || tx < 0 || ty < 0 ||
       tx >= pvr_state.tw || ty >= pvr_state.th)
        return -1;

    pvr_tile_table_set(pvr_state.tile_skipped, tx, ty, tx, ty, !enabled);

    return 0;
}

int pvr_set_rect_presort(int x, int y, int w, int h, bool presort) {
    int tx0, ty0, tx1, ty1;

    if(!pvr_tile_rect(x, y, w, h, &tx0, &ty0, &tx1, &ty1))
        return -1;

    pvr_tile_presort_set(tx0, ty0, tx1, ty1, presort);

    return 0;
}

int pvr_set_rect_enabled(int x, int y, int w, int h, bool enabled) {
    int tx0, ty0, tx1, ty1;

    if(!pvr_tile_rect(x, y, w, h, &tx0, &ty0, &tx1, &ty1))
        return -1;

    pvr_tile_table_set(pvr_state.tile_skipped, tx0, ty0, tx1, ty1, !enabled);

    return 0;
}

void pvr_get_tile_grid(int *tw, int *th) {
    if(tw)
        *tw = pvr_state.tw;

    if(th)
        *th = pvr_state.th;
}

/* As before per-tile control existed, a change to the sort mode of the whole
   screen or of a group also applies to the scene being registered (if any),
   so rewrite the array of the TA buffer being filled right away. The other
   one follows at its next scene. */
static void pvr_apply_presort(void) {
    bool skip = !(pvr_state.ta_checked_ready ? pvr_state.curr_to_texture :
                  pvr_state.next_to_texture) && pvr_state.tiles_skipped;

    if(pvr_tile_matrix_current(pvr_state.ta_target, skip))
        return;

    if(__predict_false(!pvr_state.vbuf_doublebuf))
            pvr_wait_render_done();

    pvr_build_tile_matrix(pvr_state.ta_target, skip);
}

void pvr_set_presort_mode(bool presort) {
    if(!pvr_state.valid)
        return;

    pvr_tile_presort_set(0, 0, pvr_state.tw - 1, pvr_state.th - 1, presort);
    pvr_apply_presort();
}

int pvr_set_group_presort(int group, bool presort) {
    if(!pvr_state.valid || group < 0 || group >= pvr_state.group_count)
        return -1;

    pvr_tile_table_set(pvr_state.tile_presort[group], 0, 0, pvr_state.tw - 1,
                       pvr_state.th - 1, presort);
    pvr_apply_presort();

    return 0;
}

/* Allocate PVR buffers given a set of parameters

There's some confusion in here that is explained more fully in pvr_internal.h.

The other confusing thing is that texture ram is a 64-bit multiplexed space
rather than a copy of the flat 32-bit VRAM. So in order to maximize the
available texture RAM, the PVR structures for the two frames are broken
up and placed at 0x000000 and 0x400000.

If cached object lists are wanted (params->cached_list_size), the same
amount is reserved at the end of each buffer set. Texture RAM starts at
twice the end of the lower set, so the reserve takes twice its size from
textures, and the two reserved areas sit at the same offset in each half.
See pvr_cache.c.

*/
int pvr_allocate_buffers(const pvr_init_params_t *params) {
    volatile pvr_ta_buffers_t   *buf;
    volatile pvr_frame_buffers_t    *fbuf;
    int i, j, g;
    uint32_t  outaddr, sconst, opb_size_accum, opb_total_size, opb_group_max;
    uint32_t  cache_size;

    /* Set screen sizes; pvr_init has ensured that we have a valid mode
       and all that by now, so we can freely dig into the vid_mode
       structure here. */
    pvr_state.w = vid_mode->width;
    pvr_state.h = vid_mode->height;
    pvr_state.tw = pvr_state.w / 32;
    pvr_state.th = pvr_state.h / 32;

    /* FSAA -> double the tile buffer width */
    if(pvr_state.fsaa)
        pvr_state.tw *= 2;

    /* We can actually handle non-mod-32 heights pretty easily -- just extend
       the frame buffer a bit, but use a pixel clip for the real mode. */
    if(!__is_aligned(pvr_state.h, 32)) {
        pvr_state.h = (pvr_state.h + 32) & ~31;
        pvr_state.th++;
    }

    /* The region array addresses tiles with 6-bit coordinates */
    assert(pvr_state.tw <= PVR_TILE_MAX && pvr_state.th <= PVR_TILE_MAX);

    pvr_state.tsize_const = ((pvr_state.th - 1) << 16)
                            | ((pvr_state.tw - 1) << 0);

    /* Set clipping parameters */
    pvr_state.zclip = 0.0001f;
    pvr_state.pclip_left = 0;
    pvr_state.pclip_right = vid_mode->width - 1;
    pvr_state.pclip_top = 0;
    pvr_state.pclip_bottom = vid_mode->height - 1;
    pvr_state.pclip_x = (pvr_state.pclip_right << 16) | (pvr_state.pclip_left);
    pvr_state.pclip_y = (pvr_state.pclip_bottom << 16) | (pvr_state.pclip_top);

    /* Look at active lists and figure out how much to allocate
       for each poly type, in each list group */
    opb_total_size = 0;
    opb_group_max = 0;
    pvr_state.lists_enabled = 0;
    memset((void *)pvr_state.lists_done_target, 0,
           sizeof(pvr_state.lists_done_target));

    for(g = 0; g < pvr_state.group_count; g++) {
        const int *sizes = params->list_groups ?
                           params->list_groups[g].opb_sizes : params->opb_sizes;
        uint32_t group_size = 0;

        /* Previously, we specified BIT(20) to say that the OPB grows "down"
           when the TA needs more than one. To make it grow "up" instead
           (increasing addresses), we set 0 as the default value. */
        pvr_state.group_reg_mask[g] = 0;
        pvr_state.group_lists[g] = 0;
        pvr_state.group_opb[g] = opb_total_size;

        for(i = 0; i < PVR_OPB_COUNT; i++) {
            /* in bytes */
            pvr_state.group_bin_size[g][i] = WORDS_TO_BYTES(sizes[i]);

            /* Calculate the total size of the OPBs for this list */
            group_size += pvr_state.group_bin_size[g][i] * pvr_state.tw * pvr_state.th;

            switch(sizes[i]) {
                case PVR_BINSIZE_0:
                    sconst = 0;
                    break;
                case PVR_BINSIZE_8:
                    sconst = 1;
                    break;
                case PVR_BINSIZE_16:
                    sconst = 2;
                    break;
                case PVR_BINSIZE_32:
                    sconst = 3;
                    break;
                default:
                    assert_msg(0, "invalid poly_buf_size");
                    sconst = 2;
                    break;
            }

            if(sconst > 0) {
                pvr_state.group_lists[g] |= BIT(i);
                pvr_state.group_reg_mask[g] |= sconst << (4 * i);
                pvr_state.lists_done_target[i]++;
            }
        }

        pvr_state.lists_enabled |= pvr_state.group_lists[g];
        opb_total_size += group_size;

        if(group_size > opb_group_max)
            opb_group_max = group_size;
    }

    /* The first group's settings are the ones a new scene starts with */
    pvr_state.list_reg_mask = pvr_state.group_reg_mask[0];

    for(i = 0; i < PVR_OPB_COUNT; i++)
        pvr_state.opb_size[i] = pvr_state.group_bin_size[0][i];

    /* Space reserved for cached object lists, in each buffer set */
    cache_size = 0;

    if(params->cached_list_size > 0)
        cache_size = __align_up((uint32_t)params->cached_list_size, 128);

    /* Initialize each buffer set */
    for(i = 0; i < 2; i++) {
        /* Frame 0 goes at 0, Frame 1 goes at 0x400000 (half way) */
        if(i == 0)
            outaddr = 0;
        else
            outaddr = 0x400000;

        /* Select a pvr_buffers_t. Note that there's no good reason
           to allocate the frame buffers at the same time as the TA
           buffers except that it's handy to do it all in one place. */
        buf = pvr_state.ta_buffers + i;
        fbuf = pvr_state.frame_buffers + i;

        /* Vertex buffer */
        buf->vertex = outaddr;
        buf->vertex_size = params->vertex_buf_size;
        outaddr += buf->vertex_size;
        /* N-byte align */
        outaddr = __align_up(outaddr, 128);

        /* Object Pointer Blocks: the first OPBs of every list group, one
           group after the other, then extra space for overflow (when one OPB
           isn't big enough), shared by the groups and sized after the
           largest. */
        buf->opb = outaddr;
        buf->opb_size = opb_total_size;
        buf->opb_overflow_count = params->opb_overflow_count;
        buf->opb_overflow_size = opb_group_max * buf->opb_overflow_count;
        outaddr += buf->opb_size + buf->opb_overflow_size;

        /* Set up the opb pointers to each section of the first group */
        opb_size_accum = 0;
        for(j = 0; j < PVR_OPB_COUNT; j++) {
            buf->opb_addresses[j] = buf->opb + opb_size_accum;
            opb_size_accum += pvr_state.opb_size[j] * pvr_state.tw * pvr_state.th;
        }

        /* N-byte align */
        outaddr = __align_up(outaddr, 128);

        /* Tile Matrix header */
        outaddr += PVR_TILE_MATRIX_HEADER_SIZE;

        /* Tile Matrix */
        buf->tile_matrix = outaddr;
        buf->tile_matrix_size = PVR_RA_SIZE(pvr_state.tw, pvr_state.th, pvr_state.group_count);
        outaddr += buf->tile_matrix_size;

        /* N-byte align */
        outaddr = __align_up(outaddr, 128);

        /* Output buffer */
        fbuf->frame = outaddr;
        fbuf->frame_size = pvr_state.w * pvr_state.h * vid_pmode_bpp[vid_mode->pm];
        outaddr += fbuf->frame_size;

        /* N-byte align */
        outaddr = __align_up(outaddr, 128);

        /* Reserved area for cached object lists */
        if(cache_size) {
            /* Both halves are laid out alike, so the reserved areas
               are 0x400000 apart */
            if(i == 0)
                pvr_state.cache_area = outaddr;
            else
                assert(outaddr == pvr_state.cache_area + 0x400000);

            outaddr += cache_size;
        }
    }

    /* The upper buffer set must end within the upper half of VRAM */
    if(outaddr > 0x800000) {
        dbglog(DBG_ERROR, "pvr: buffers end at %08lx, past the end of VRAM\n",
               (unsigned long)outaddr);
        return -1;
    }

    pvr_state.cache_area_size = cache_size;

    /* Texture ram is whatever is left */
    pvr_state.texture_base = (outaddr - 0x400000) * 2;

#if 0
    dbglog(DBG_KDEBUG, "pvr: initialized PVR buffers:\n");
    dbglog(DBG_KDEBUG, "  texture RAM begins at %08lx\n", pvr_state.texture_base);

    for(i = 0; i < 2; i++) {
        buf = pvr_state.ta_buffers + i;
        fbuf = pvr_state.frame_buffers + i;
        dbglog(DBG_KDEBUG, "  vertex/vertex_size: %08lx/%08lx\n", buf->vertex, buf->vertex_size);
        dbglog(DBG_KDEBUG, "  opb base/opb_size: %08lx/%08lx\n", buf->opb, buf->opb_size);
        dbglog(DBG_KDEBUG, "  opbs per type: %08lx %08lx %08lx %08lx %08lx\n",
               buf->opb_type[0],
               buf->opb_type[1],
               buf->opb_type[2],
               buf->opb_type[3],
               buf->opb_type[4]);
        dbglog(DBG_KDEBUG, "  tile_matrix/tile_matrix_size: %08lx/%08lx\n", buf->tile_matrix, buf->tile_matrix_size);
        dbglog(DBG_KDEBUG, "  frame/frame_size: %08lx/%08lx\n", fbuf->frame, fbuf->frame_size);
    }

    dbglog(DBG_KDEBUG, "  list_mask %08lx\n", pvr_state.list_reg_mask);
    dbglog(DBG_KDEBUG, "  w/h = %d/%d, tw/th = %d/%d\n", pvr_state.w, pvr_state.h,
           pvr_state.tw, pvr_state.th);
    dbglog(DBG_KDEBUG, "  zclip %08lx\n", *((uint32_t *)&pvr_state.zclip));
    dbglog(DBG_KDEBUG, "  pclip_left/right %08lx/%08lx\n", pvr_state.pclip_left, pvr_state.pclip_right);
    dbglog(DBG_KDEBUG, "  pclip_top/bottom %08lx/%08lx\n", pvr_state.pclip_top, pvr_state.pclip_bottom);
    dbglog(DBG_KDEBUG, "  lists_enabled %08lx\n", pvr_state.lists_enabled);
    dbglog(DBG_KDEBUG, "Free texture memory: %ld bytes\n",
           0x800000 - pvr_state.texture_base);
#endif  /* !NDEBUG */

    return 0;
}
