/**
 * RAW recording. Similar to lv_rec, with some different internals:
 * 
 * - buffering strategy:
 *      - group the frames in contiguous chunks, up to 32MB, to maximize writing speed
 *        (speed profile depends on buffer size: http://www.magiclantern.fm/forum/index.php?topic=5471 )
 *      - always write if there's something to write, even if that means using a small buffer
 *        (this minimizes idle time for the writing task, keeps memory free in the startup phase,
 *        and has no impact on the sustained write speeds
 *      - always choose the largest unused chunk => this maximizes the sustained writing speed 
 *        (small chunks will only be used in extreme situations, to squeeze the last few frames)
 *      - use any memory chunks that can contain at least one video frame
 *        (they will only be used when recording is about to stop, so no negative impact in sustained write speed)
 * 
 * - edmac_copy_rectangle: we can crop the image and trim the black borders!
 * - edmac operation done outside the LV task (in background, synchronized)
 * - on buffer overflow, it stops or skips frames (user-selected)
 * - using generic raw routines, no hardcoded stuff (should be easier to port)
 * - only for RAW in a single file (do one thing and do it well)
 * - goal #1: 1920x1080 on 1000x cards (achieved and exceeded, reports say 1920x1280 continuous!)
 * - goal #2: maximize number of frames for any given resolution + buffer + card speed configuration
 *   (see buffering strategy; I believe it's close to optimal, though I have no idea how to write a mathematical proof for it)
 */

/*
 * Copyright (C) 2013 Magic Lantern Team
 * 
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

#define __MLV_LITE_C__

#include <module.h>
#include <dryos.h>
#include <property.h>
#include <bmp.h>
#include <menu.h>
#include <config.h>
#include <math.h>
#include <cropmarks.h>
#include <screenshot.h>
#include "../../lv_rec/lv_rec.h"
#include "edmac.h"
#include "edmac-memcpy.h"
#include "../../file_man/file_man.h"
#include "patch.h"
#include "lvinfo.h"
#include "beep.h"
#include "raw.h"
#include "zebra.h"
#include "focus.h"
#include "lens.h"
#include "focus.h"
#include "fps.h"
#include "../mlv_rec/mlv.h"
#include "../mlv_rec/mlv_rec_interface.h"
#include "../../trace/trace.h"
#include "powersave.h"
#include "shoot.h"
#include "fileprefix.h"
#include "timer.h"
#include "ml-cbr.h"
#include "../../silent/lossless.h"
#include "ml-cbr.h"

THREAD_ROLE(RawRecTask);            /* our raw recording task */
THREAD_ROLE(ShootTask);             /* polling CBR */

static GUARDED_BY(GuiMainTask) int show_graph = 0;
static GUARDED_BY(GuiMainTask) int show_edmac = 0;

/* from mlv_play module */
extern WEAK_FUNC(ret_0) void mlv_play_file(char *filename);

/* camera-specific tricks */
static int cam_eos_m = 0;
static int cam_5d2 = 0;
static int cam_50d = 0;
static int cam_500d = 0;
static int cam_550d = 0;
static int cam_6d = 0;
static int cam_600d = 0;
static int cam_650d = 0;
static int cam_7d = 0;
static int cam_7d2 = 0;
static int cam_70d = 0;
static int cam_700d = 0;
static int cam_60d = 0;
static int cam_100d = 0;
static int cam_1100d = 0;

static int cam_5d3 = 0;
static int cam_5d3_113 = 0;
static int cam_5d3_123 = 0;

/**
 * resolution (in pixels) should be multiple of 16 horizontally (see http://www.magiclantern.fm/forum/index.php?topic=5839.0)
 * furthermore, resolution (in bytes) should be multiple of 8 in order to use the fastest EDMAC flags ( http://magiclantern.wikia.com/wiki/Register_Map#EDMAC ),
 * which copy 16 bytes at a time, but only check for overflows every 8 bytes (can be verified experimentally)
 * => if my math is not broken, this traslates to resolution being multiple of 32 pixels horizontally
 * use roughly 10% increments
 **/

static const int resolution_presets_x[] = {  640,  960,  1280,  1600,  1920,  2240,  2560,  2880,  3072,  3520,  4096,  5796 };
#define  RESOLUTION_CHOICES_X CHOICES("640","960","1280","1600","1920","2240","2560","2880","3072","3520","4096","5796")

static const int aspect_ratio_presets_num[]      = {   5,    4,    3,       8,      25,     239,     235,      22,    2,     185,     16,    5,    3,    4,    12,    1175,    1,    1 };
static const int aspect_ratio_presets_den[]      = {   1,    1,    1,       3,      10,     100,     100,      10,    1,     100,      9,    3,    2,    3,    10,    1000,    1,    2 };
static const char * aspect_ratio_choices[] =       {"5:1","4:1","3:1","2.67:1","2.50:1","2.39:1","2.35:1","2.20:1","2:1","1.85:1", "16:9","5:3","3:2","4:3","1.2:1","1.175:1","1:1","1:2"};

/* config variables */

CONFIG_INT("raw.video.enabled", raw_video_enabled, 0);

#define CARD_COUNT 2
static int is_card_spanning_possible = 0;
static CONFIG_INT("raw.card_spanning", card_spanning, 0);

static CONFIG_INT("raw.res_x", resolution_index_x, 4);
static CONFIG_INT("raw.res_x_fine", res_x_fine, 0);
static CONFIG_INT("raw.aspect.ratio", aspect_ratio_index, 10);

static CONFIG_INT("raw.write.speed", measured_write_speed, 0);
static int measured_write_speeds[CARD_COUNT] = {0};
static int measured_compression_ratio = 0;

static CONFIG_INT("raw.pre-record", pre_record, 0);
static int pre_record_triggered = 0;    /* becomes 1 once you press REC twice */
static int pre_record_num_frames = 0;   /* how many frames we should pre-record */
static int pre_record_first_frame = 0;  /* first frame index from pre-recording buffer */

static CONFIG_INT("raw.rec-trigger", rec_trigger, 0);
#define REC_TRIGGER_HALFSHUTTER_START_STOP 1
#define REC_TRIGGER_HALFSHUTTER_HOLD 2
#define REC_TRIGGER_HALFSHUTTER_PRE_ONLY 3

static CONFIG_INT("raw.dolly", dolly_mode, 0);
#define FRAMING_CENTER (dolly_mode == 0)
#define FRAMING_PANNING (dolly_mode == 1)

static CONFIG_INT("raw.preview", preview_mode, 0);
#define PREVIEW_AUTO   (preview_mode == 0)
#define PREVIEW_CANON  (preview_mode == 1)
#define PREVIEW_ML     (preview_mode == 2)
#define PREVIEW_HACKED (preview_mode == 3)

static CONFIG_INT("raw.warm.up", warm_up, 0);
static CONFIG_INT("raw.use.srm.memory", use_srm_memory, 1);
static CONFIG_INT("raw.small.hacks", small_hacks, 1);

static CONFIG_INT("raw.h264.proxy", h264_proxy_menu, 0);
static CONFIG_INT("raw.sync_beep", sync_beep, 1);

static CONFIG_INT("raw.output_format", output_format, 3);
/* M50 status banner at the top of LiveView, see raw_banner_draw() */
static CONFIG_INT("raw.banner", raw_banner, 1);
/* M50: outline of the recorded area on Canon's LiveView, see rec_frame_draw() */
static CONFIG_INT("raw.frame.outline", raw_frame_outline, 1);
static CONFIG_INT("raw.banner.expo", raw_banner_expo, 1);
/* M50 on-screen panel, see panel_key(): 0 off, 1 M.Fn opens it, 2 always shown */
static CONFIG_INT("raw.panel", raw_panel, 1);
/* timelapse: keep 1 sensor frame every N ms; the clip still says 23.976 so it plays back fast */
static CONFIG_INT("raw.timelapse", raw_timelapse, 0);
static const int timelapse_ms[] = { 0, 500, 1000, 2000, 3000, 5000, 10000, 15000, 30000, 60000 };
#define TIMELAPSE_CHOICES "OFF", "1 frame / 0.5 s", "1 frame / 1 s", "1 frame / 2 s", "1 frame / 3 s", "1 frame / 5 s", "1 frame / 10 s", "1 frame / 15 s", "1 frame / 30 s", "1 frame / 60 s"
#define TIMELAPSE_MS (raw_timelapse > 0 && raw_timelapse < (int) COUNT(timelapse_ms) ? timelapse_ms[raw_timelapse] : 0)
static int timelapse_next_ms = 0;
/* M50: lossless (CRX) in movie mode is a test: Canon's H.264 path may share the encoder engine */
static CONFIG_INT("raw.lossless.movie", lossless_movie, 0);

/* record from photo-mode LiveView too (M50: Open Gate 3:2 = full sensor, 2096x838) */
static CONFIG_INT("raw.photo.lv", allow_photo_lv, 0);
#define RAW_LV_MODE_OK (is_movie_mode() || (allow_photo_lv && lv))
/* photo mode LV: Canon needs its shoot memory there (playback, captures),
 * so only hold it while recording (M50 Open Gate hang, 2026-11-03) */
#define PHOTO_LV_LAZY_ALLOC (!is_movie_mode())
static volatile int photo_lv_alloc = 0;

/* photo mode LV runs at 59.94 fps on M50 (timer A 0x2d1, B 0x26f, 27 MHz TG).
 * Canon rewrites timer B every frame there, so we rewrite it after Canon on every
 * frame with the movie 23.976p value (0x617, rawdump FPS24 test: 24.0 fps).
 * Two signs: ROM per-mode tables + camera reads of B at 24/30/60p. */
#define M50_FPS_CONFIRM 0xD0406190
#define M50_FPS_TIMER_A 0xD0406198
#define M50_FPS_TIMER_B 0xD04061A4
#define M50_PHOTO_LV_TIMER_A 0x2d1
#define M50_TIMER_B_23976 0x617
#define M50_TIMER_B_29970 0x4df

/* 0 = 23.976p, 1 = 29.97p, 2 = off (Canon 59.94, every 2nd frame recorded), then more rates.
 * Frame = timer B + 1 lines of timer A + 1 = 722 ticks of 27 MHz: B = 27e6 / 722 / fps - 1.
 * That gives exactly Canon's own 0x617 (23.976), 0x4df (29.97) and 0x26f (59.94).
 * 1x photo LV (3x5) natively runs 59.94, so 50/59.94 are real high-speed RAW; x5 (1:1,
 * 1202 lines) natively runs 29.97 and cannot go faster: there the rate is capped at Canon's. */
static CONFIG_INT("raw.photo.lv.fps", photo_lv_fps, 0);
#define PHOTO_LV_FPS_OFF 2
/* 72 / 80 / 96 (2026-12-01): only with fewer rows than Canon's 838 (rawdump "Short 1x"), see
 * photo_lv_timer_b_now(); otherwise capped at 59.94 */
static const int      photo_lv_fps_x1000[] = { 23976, 29970, 0, 25000, 24000, 50000, 59940, 48000, 20000, 15000, 12000, 72000, 80000, 96000 };
static const uint16_t photo_lv_timer_b[]   = { 0x617, 0x4df, 0, 0x5d7, 0x615, 0x2eb, 0x26f, 0x30a, 0x74d, 0x9bc, 0xc2b, 0x206, 0x1d2, 0x185 };
#define PHOTO_LV_FPS_IDX COERCE(photo_lv_fps, 0, (int) COUNT(photo_lv_timer_b) - 1)

static volatile int timer_a_changes = 0;
static volatile uint32_t last_timer_a = 0;

static int photo_lv_24p()
{
    /* only the readouts we measured: seq 1 (photo 1x) and 13 (x5). Others (the rawdump high-fps
     * test hands Canon seq 6 = HFR) keep Canon's own timers */
    uint32_t seq = *(volatile uint32_t *) (0x123c8 + 0xc);
    /* SetTgParam copies the readout it is handed (b + 0xc) to ctrl + 0x60: check that one too,
     * so a readout swapped in by rawdump is seen even if + 0xc still says 1 */
    uint32_t seq_tg = *(volatile uint32_t *) (0x123c8 + 0x60);
    return PHOTO_LV_LAZY_ALLOC && allow_photo_lv && raw_video_enabled && lv && photo_lv_fps != PHOTO_LV_FPS_OFF &&
           (seq == 1 || seq == 13) && seq_tg != 6 &&
           *(volatile uint32_t *) M50_FPS_TIMER_A == M50_PHOTO_LV_TIMER_A;
}

static int photo_lv_timer_b_now();
/* timer B we ask for; photo_lv_timer_b_now() caps it at the readout's native speed */
static int photo_lv_timer_b_want()
{
    int b = photo_lv_timer_b[PHOTO_LV_FPS_IDX];
    return b ? b : M50_TIMER_B_23976;
}

/* Timer B alone left Canon's exposure kicks at 60p (dark band at the bottom at low ISO).
 * Also give Canon the movie-mode frame length and the ESync BaseVD kick pattern
 * (rawdump FPS24 run 4, ISO 100: no band). Values = Canon's own movie 24p / 30p:
 * m_VSize 0xef34, VSize-38 0xef40, VD 0xa3594, VD-38 0xa359c (FPSRAM),
 * ESync rate 0x17730 (FPSRAM2; read on every kick by FUN_e081b248). */
#define M50_RAM_VSIZE      (0xef24 + 0x10)
#define M50_RAM_VSIZE_MAX  (0xef24 + 0x1c)
#define M50_RAM_VD         (0xa3594)
#define M50_RAM_VD_MAX     (0xa3594 + 8)
#define M50_RAM_ESYNC_RATE (0x1770c + 0x24)
#define M50_PHOTO_LV_VSIZE 0x270

/* experimental, default OFF: with it the band got bigger (vdfix_rec2: edge row ~560 at
 * AC 292 vs ~722 with timer B only) -> edge ~ 560 + 2 * (1268 - (VD - AC)) rows */
static CONFIG_INT("raw.photo.lv.vdfix", photo_lv_vdfix, 0);

static const uint32_t photo_lv_vsize[2] = { 0x618, 0x4e0 };    /* 23.976, 29.97 */
static const uint32_t photo_lv_rate[2]  = { 2, 1 };
static int photo_lv_fix_applied = 0;
static uint32_t photo_lv_orig[5];

/* Shutter in photo LV 24p: AC = exposure in sensor lines of 26.74 us (0x123c8+0x7c = 2674).
 * Movie mode, Canon 1/50: AC = 747 lines = 19.97 ms (FPSRAM2) -> AC is the exposure.
 * Canon's photo-LV AE picks short AC at low ISO (112 = 1/334 at ISO 100), which starts the
 * exposure late in a 24p frame -> dark band. Forcing a film shutter keeps the start early.
 * Copies: 0xef24+0x20 (u32) and u16 at 0xa3594+0xe, both read back as AC. */
#define M50_RAM_AC         (0xef24 + 0x20)
#define M50_RAM_VD_AC_U16  (0xa3594 + 0xe)
#define M50_US_PER_LINE_X100 2674
#define M50_FRAMEDATA_PTR  (0x7180 + 0x40)

/* Shutter angle (Shosho shoots 24p at 180 deg): exposure = angle / 360 of the frame,
 * and the frame is VSize lines long -> AC = VSize * angle / 360 (180 deg @ 24p = 780 lines
 * = 1/48 s). Index 0 = Canon (auto). Edge model: start = VD - AC <= ~1180 lines has no
 * band, i.e. angle >= ~90 deg @ 24p. VSize - 38 is Canon's max AC (~351 deg). */
/* angle180_1: AC 780 was written but Canon's SetTgParam (FUN_e00da8b4) rewrites AC from
 * FrameData before the exposure is scheduled -> no effect (brightness unchanged, band
 * edge ~640). Default back to Canon (auto) until AC is set at SetTgParam's input. */
static CONFIG_INT("raw.photo.lv.angle2", photo_lv_shutter, 0);
static const int photo_lv_angle_x10[] = { 0, 450, 900, 1200, 1440, 1728, 1800, 2160, 2700, 3450 };

static int photo_lv_min_ac();

static int photo_lv_shutter_lines()
{
    if (!photo_lv_shutter) return 0;
    int angle_x10 = photo_lv_angle_x10[COERCE(photo_lv_shutter, 0, COUNT(photo_lv_angle_x10) - 1)];
    int vsize = photo_lv_timer_b_now() + 1;     /* frame length in lines */
    int lines = (vsize * angle_x10 + 1800) / 3600;
    lines = MAX(lines, photo_lv_min_ac());      /* shorter would leave a black band at the bottom */
    return COERCE(lines, 1, vsize - 38);
}

/* shutter angle actually used (x10), after the floor above; 0 = Canon (auto) */
static int photo_lv_angle_used_x10()
{
    int ac = photo_lv_shutter_lines();
    if (!ac) return 0;
    return ac * 3600 / (photo_lv_timer_b_now() + 1);
}

/* EXPERIMENT (FRAMEDAT shutter/aperture/ISO sweeps, photo LV 60p): FrameData fd[3] tracks
 * the exposure setting (+0x300 per stop of Tv/Av, -0x300 per stop of ISO) and fd[0] is its
 * complement (fd[0] + fd[3] = 0x1ec0); fd[4] (AC) stays 378. The dark band grows exactly when
 * fd[0] is small (ISO 100: 0xf00, f/11: 0x10e0; bright f/5.6 ISO 800: 0x16e0 = small band).
 * Hypothesis: fd[0] = the exposure Canon really applies in LV. Force it to fixed codes,
 * 0x300 apart, and compare RAW brightness + band per code. OFF = Canon's value. */
static CONFIG_INT("raw.photo.lv.expcode", photo_lv_expcode, 0);
static const uint16_t photo_lv_expcodes[] = { 0, 0x1b00, 0x1800, 0x1500, 0x1200, 0x0f00 };

static void photo_lv_expcode_step()
{
    if (!photo_lv_expcode) return;
    uint32_t fd = *(volatile uint32_t *) M50_FRAMEDATA_PTR;
    if (fd < 0x1000 || fd >= 0x40000000 || (fd & 1)) return;
    int i = COERCE(photo_lv_expcode, 0, COUNT(photo_lv_expcodes) - 1);
    ((volatile uint16_t *) fd)[0] = photo_lv_expcodes[i];
}

/* ROOT FIX (VDPATCH run, raw_tests/vdpatch1): Canon computes the photo-LV frame length every
 * frame from its VD table, VD = u16 table[*(0x123c8+0x5c) + mode*0x1a + rate*2] (FUN_e00da408),
 * photo LV = mode 1, rate 0 -> 0x26f. The photo row has no 24p column; the movie row's 24p
 * value is 0x617 (= our timer B). With the photo 60p entry patched to 0x617, Canon itself
 * programmed timer B 0x617, VD/m_VSize 0x618, sensor CMOS 0x50 = 0x618 and
 * 0x29 = 1560 - AC + 9 (follows AE), RAW exposure correct, no band. 29.97 uses Canon's own
 * photo 30p value 0x4df. Restored when our 24p turns off. */
#define M50_VD_TABLE_PTR   (0x123c8 + 0x5c)
#define M50_VD_SEQ_MODE    (0x123c8 + 0xc)
#define M50_VD_SEQ_RATE    (0x123c8 + 2)
#define M50_VD_PHOTO_60P   0x26f
static volatile uint16_t *photo_lv_tab_entry = 0;
static uint16_t photo_lv_tab_orig = 0;

/* never faster than the row Canon runs (x5 readout needs ~1250 lines = max ~30 fps) */
static int photo_lv_timer_b_now()
{
    int b = photo_lv_timer_b_want();
    if (photo_lv_tab_entry)
    {
        int floor = photo_lv_tab_orig;
        /* x5 with a band height other than Canon's 1202 (rawdump "Tall 5x", 2026-12-01): Canon's
         * own floor is rows + 45 line periods (0x4df = 1202 + 45), so use that for the real height:
         * taller bands get a slower floor, shorter ones a faster one (720 rows -> 48 fps). */
        if (lv_dispsize > 1 && raw_info.width > 4000 && raw_info.height >= 400 && raw_info.height != 1202)
            floor = raw_info.height + 45;
        /* 1x with fewer rows than Canon's 838 (rawdump "Short 1x"): Canon's own 60p frame is
         * 0x26f line periods for 838 rows; scale that, plus a margin (500 rows -> ~96 fps) */
        if (lv_dispsize == 1 && raw_info.width > 0 && raw_info.width < 3000 && raw_info.height >= 200 && raw_info.height < 838)
            floor = raw_info.height * M50_VD_PHOTO_60P / 838 + 12;
        if (floor > b) b = floor;
    }
    return b;
}
static uint32_t photo_lv_tab_key = 0;   /* (mode << 16) | rate of the patched row */

/* The 1x photo row is seq mode 1, rate 0 (0x26f). Other photo-LV readouts (x5 zoom = SensorMode 13,
 * same timer A 0x2d1 per the ROM TG lists, 0x4b4 capture lines) use another row: patch whichever
 * row Canon is using now, but only if its value is a plausible faster-than-24p frame length, and
 * put back exactly what was there. */
static void photo_lv_table_step()
{
    if (photo_lv_24p())
    {
        uint32_t mode = *(volatile uint32_t *) M50_VD_SEQ_MODE;
        uint32_t rate = *(volatile uint16_t *) M50_VD_SEQ_RATE;
        /* seq mode 13 is the x5 1:1 readout; the rawdump "1x crop" test runs it at 1x too */
        int zoomed = lv_dispsize > 1 || mode == 13;
        /* at 1x the measured 1x row stays patched whatever the seq mode reads (as before);
         * only a zoomed readout, or leaving one, re-picks the row */
        if (photo_lv_tab_entry && photo_lv_tab_key != ((mode << 16) | rate) &&
            (zoomed || photo_lv_tab_key != ((1 << 16) | 0)))
        {
            /* readout changed (1x <-> x5): give the old row back, then find the new one */
            *photo_lv_tab_entry = photo_lv_tab_orig;
            photo_lv_tab_entry = 0;
        }
        if (!photo_lv_tab_entry)
        {
            uint32_t tab = *(volatile uint32_t *) M50_VD_TABLE_PTR;
            /* x5 zoom reports seq mode 13, rate 2 (2026-11-28 log: timer B stayed 0x4df, 29.97 fps) */
            if (tab > 0x1000 && tab < 0x60000000 && !(tab & 1) && mode <= 15 && rate <= 12)
            {
                volatile uint16_t *e = (volatile uint16_t *) (tab + mode * 0x1a + rate * 2);
                uint16_t v = *e;
                /* other rows only in zoomed LV (x5): at 1x keep exactly the measured 1x patch, so a
                 * transient seq mode during an LV transition never gets a row patched */
                if ((mode == 1 && rate == 0) ? (v == M50_VD_PHOTO_60P)
                                             : (zoomed && v >= 0x200 && v < 0x2000))
                {
                    photo_lv_tab_entry = e;
                    photo_lv_tab_orig = v;
                    photo_lv_tab_key = (mode << 16) | rate;
                    if (mode != 1 || rate != 0)
                        printf("Photo LV: VD table row %d rate %d = %x, patched for 24p\n", mode, rate, v);
                }
                else if (zoomed)
                {
                    /* once per row: what Canon has there (x5 takes stayed at 29.97, 2026-11-28) */
                    static uint32_t logged_key = 0xFFFFFFFF;
                    if (logged_key != ((mode << 16) | rate))
                    {
                        logged_key = (mode << 16) | rate;
                        printf("Photo LV: x%d VD table %x row %d rate %d = %x, not patched (row 1: %x %x %x)\n",
                               lv_dispsize, tab, mode, rate, v,
                               ((volatile uint16_t *) (tab + 0x1a))[0], ((volatile uint16_t *) (tab + 0x1a))[1], ((volatile uint16_t *) (tab + 0x1a))[2]);
                    }
                }
            }
        }
        if (photo_lv_tab_entry)
            *photo_lv_tab_entry = photo_lv_timer_b_now();
    }
    else if (photo_lv_tab_entry)
    {
        /* back to Canon's own value for that row */
        *photo_lv_tab_entry = photo_lv_tab_orig;
        photo_lv_tab_entry = 0;
    }
}

/* shutter angle: with the table fix the sensor follows Canon's AC (FrameData[4] -> SetTgParam
 * -> VD struct -> m_ShutterSpeed -> CMOS 0x29), so set it at FrameData */
static void photo_lv_angle_step()
{
    int ac = photo_lv_shutter_lines();
    uint32_t fd = *(volatile uint32_t *) M50_FRAMEDATA_PTR;
    if (!(fd >= 0x1000 && fd < 0x60000000 && !(fd & 1))) return;
    if (ac)
    {
        ((volatile uint16_t *) fd)[4] = ac;
        return;
    }
    /* Canon (auto): keep Canon's exposure, only lengthen one too short for the recorded area
     * (Canon's 60p AE sits at 300 lines = 1/125: M30-2035 was black on its last row) */
    int floor = photo_lv_min_ac();
    int cap = photo_lv_timer_b_now() + 1 - 38;
    if (floor > cap) floor = cap;
    uint16_t cur = ((volatile uint16_t *) fd)[4];
    if (floor > 0 && cur > 0 && cur < floor)
        ((volatile uint16_t *) fd)[4] = floor;
}

/* 4K movie mode at a lower frame rate (TEST, 2026-12-01). Canon's 4K movie readout (seq 11 ->
 * SensorMode 12, timer A 0x1c5) is the biggest 1:1 area the sensor sends: 4368x2202. Movie mode
 * records uncompressed only, too much for the card at 23.98, but at 10-15 fps a tall 1:1 crop
 * (e.g. 2560x1440 10-bit, 4.6 MB/frame) fits. Same mechanism as photo LV: patch the VD table row
 * Canon uses (row 11: 0x9b0 at 23.98, 0x94a at 25) so Canon itself programs the longer frame,
 * and set timer B; the row goes back as soon as the readout or the setting changes. */
static CONFIG_INT("raw.movie4k.fps", movie4k_fps, 0);
static const int movie4k_fps_x1000[] = { 0, 15000, 12000, 10000, 20000 };
#define M50_4K_TIMER_A 0x1c5
#define M50_4K_SEQ 11
static volatile uint16_t *m4k_entry = 0;
static uint16_t m4k_orig = 0;
static int m4k_b = 0;                       /* timer B we run now, 0 = Canon's */
/* 2026-12-01 (M01-1808, 15 fps): every other frame came out nearly empty (pink after WB). Canon's
 * other row-11 timings are line counts sized for its 0x9b0-line frame: +0x208 0x7ae, +0x410 0x8ad
 * (PSave in, "ROD"), +0x618 0x965 (PSave out, "RPS"). Moved later by the lines we add. Canon reads
 * them when LiveView starts (Playback and back after picking the preset). */
/* 2026-12-01: the pink frames (M01-1804/1808) were all taken without a LiveView restart after
 * the patch: the TG ran 15 fps but the sensor kept its own 24 fps frame (CMOS frame length and
 * shutter are programmed by Canon from this table only when LiveView starts). The patch stays
 * while LiveView is off (no vsync), so Playback + half-press makes Canon program 15 fps itself.
 * m4k_ready = LiveView restarted since the patch (vsync gap). */
static int m4k_ready = 0, m4k_left = 0;
static volatile uint16_t *m4k_ps[3];
static uint16_t m4k_ps_orig[3];
static const int m4k_ps_off[3] = { 0x208, 0x410, 0x618 };

static int movie4k_readout()
{
    return is_movie_mode() && lv &&
           *(volatile uint32_t *) M50_VD_SEQ_MODE == M50_4K_SEQ &&
           *(volatile uint32_t *) M50_FPS_TIMER_A == M50_4K_TIMER_A;
}

/* 12 fps by Canon's own frame multiplier (2026-12-02, research_pink.md): e00da408 computes the
 * frame length as table x N, N = byte [0x123c8], N in {1,2,4,..}; Canon's per-frame code then
 * programs the sensor from it. N = 2 on 4K 23.976 = 11.988 fps, no table patch, no timer write
 * (the table/timer way gave pink frames).
 * Camera test 2026-12-02: writing N into RAM (FrameData byte 14 and [0x123c8]) did nothing, timer B
 * stayed 0x9b0 across FHD -> 4K: SetTgParam (e00da8b4) gets a fresh FrameData from its caller
 * (e0084f68, message +4) and copies its byte 14 into [0x123c8] at e00da8f0/f2, then computes the
 * frame. So patch that copy: "ldrb r0,[r7,#14]" -> "movs r0,#2" (MMU, one 64 KB page, undone by
 * unpatch / restart). Active only in movie mode with this preset; FHD LiveView runs x2 meanwhile. */
#define M4K_N_INSN      0xe00da8f0
#define M4K_N_INSN_OLD  0x70287bb8              /* ldrb r0,[r7,#14]; strb r0,[r5,#0] */
#define M4K_N_INSN_NEW  0x70282002              /* movs r0,#2;       strb r0,[r5,#0] */
static int m4k_n_on = 0, m4k_n_failed = 0;

static void m4k_n_restore()
{
    if (!m4k_n_on) return;
    int err = unpatch_memory(M4K_N_INSN);
    if (*(volatile uint8_t *) 0x123c8 == 2) *(volatile uint8_t *) 0x123c8 = 1;
    printf("4K movie: x2 frame patch removed (err %d)\n", err);
    m4k_n_on = 0;
}

static void m4k_n_step()
{
    if (!m4k_n_on)
    {
        if (m4k_n_failed) return;
        uint32_t cur = *(volatile uint32_t *) M4K_N_INSN;
        if (cur != M4K_N_INSN_OLD)
        {
            m4k_n_failed = 1;
            printf("4K movie: SetTgParam code is %x, not %x: x2 frame not applied\n", cur, M4K_N_INSN_OLD);
            return;
        }
        struct patch p = {
            .addr = (uint8_t *) M4K_N_INSN,
            .old_value = M4K_N_INSN_OLD,
            .new_value = M4K_N_INSN_NEW,
            .size = 4,
            .description = "mlv_lite: 4K movie x2 frame (12 fps)",
            .is_instruction = 1,
        };
        int err = apply_patches(&p, 1);
        if (err)
        {
            m4k_n_failed = 1;
            printf("4K movie: x2 frame patch failed (err %d): no free MMU page (ML ISO on?)\n", err);
            return;
        }
        m4k_n_on = 1;
        m4k_ready = 0;
        printf("4K movie: x2 frame patch on (SetTgParam now takes N = 2)\n");
    }
    *(volatile uint8_t *) 0x123c8 = 2;      /* Canon's other frame calculations read it too */
    int b = *(volatile uint32_t *) M50_FPS_TIMER_B;
    if (!m4k_ready && b >= 0xe00)
    {
        m4k_ready = 1;
        printf("4K movie: Canon runs the doubled frame, timer B %x\n", b);
    }
    m4k_b = m4k_ready ? b : 0;
}

static void movie4k_step()
{
    int on = movie4k_fps && raw_video_enabled;
    if (!on)
    {
        if (m4k_entry)
        {
            *m4k_entry = m4k_orig;
            for (int i = 0; i < 3; i++) if (m4k_ps[i]) { *m4k_ps[i] = m4k_ps_orig[i]; m4k_ps[i] = 0; }
            printf("4K movie: VD row back to %x\n", m4k_orig);
            m4k_entry = 0;
        }
        m4k_n_restore();
        m4k_b = 0;
        m4k_ready = m4k_left = 0;
        return;
    }
    if (!movie4k_readout())
    {
        /* another readout (Canon movie size FHD, photo mode): keep the 4K row patched, so the
         * next 4K LiveView start programs the sensor from it (2026-12-01: a pause without a
         * readout change, e.g. ML's clip player, does not re-program it: pink frames) */
        if (m4k_entry && !m4k_left) { m4k_left = 1; printf("4K movie: left 4K, row 11 stays %x\n", *m4k_entry); }
        /* keep the multiplier through Canon movie size FHD -> 4K (if Canon only takes it at LV
         * start); give it back when leaving movie mode */
        if (m4k_n_on) { if (!is_movie_mode()) m4k_n_restore(); m4k_ready = 0; }
        m4k_b = 0;
        return;
    }
    int f = movie4k_fps_x1000[COERCE(movie4k_fps, 0, COUNT(movie4k_fps_x1000) - 1)];
    if (f == 12000)
    {
        if (m4k_entry) { *m4k_entry = m4k_orig; m4k_entry = 0; m4k_left = 0; }
        m4k_n_step();
        return;
    }
    m4k_n_restore();
    int want = (int)(27000000000LL / ((M50_4K_TIMER_A + 1) * (int64_t) f)) - 1;
    if (m4k_entry && m4k_left)
    {
        m4k_left = 0;
        m4k_ready = (*m4k_entry == want);
        printf("4K movie: 4K LiveView started from row 11 = %x, timer B %x: %s\n", *m4k_entry,
               *(volatile uint32_t *) M50_FPS_TIMER_B, m4k_ready ? "Canon programs it (ready)" : "other rate, not ready");
    }
    if (!m4k_entry)
    {
        uint32_t tab = *(volatile uint32_t *) M50_VD_TABLE_PTR;
        uint32_t rate = *(volatile uint16_t *) M50_VD_SEQ_RATE;
        if (!(tab > 0x1000 && tab < 0x60000000 && !(tab & 1) && rate <= 12)) return;
        volatile uint16_t *e = (volatile uint16_t *) (tab + M50_4K_SEQ * 0x1a + rate * 2);
        uint16_t v = *e;
        if (v < 0x900 || v > 0xa00)
        {
            /* not one of Canon's 4K frame lengths: leave it */
            static uint32_t logged = 0xFFFFFFFF;
            if (logged != rate) { logged = rate; printf("4K movie: VD row 11 rate %d = %x, not patched\n", rate, v); }
            return;
        }
        m4k_entry = e;
        m4k_orig = v;
        m4k_ready = 0;
        printf("4K movie: VD row 11 rate %d = %x -> %x (%d fps)\n", rate, v, want,
               movie4k_fps_x1000[movie4k_fps] / 1000);
    }
    if (m4k_b && m4k_b != want)
    {
        m4k_ready = 0;                      /* new frame rate: needs another restart */
        /* fps changed while the row stays patched (T5 -> T6): say so, card.sh tests looks for it */
        printf("4K movie: VD row 11 = %x -> %x (%d fps)\n", m4k_orig, want,
               movie4k_fps_x1000[movie4k_fps] / 1000);
    }
    *m4k_entry = want;
    /* 2026-12-01: moving the PSave entries turned the screen black as soon as the preset was
     * picked (Canon's Vram timers read them live). Off; the pink frames remain open. */
    if (0)
    {
        uint32_t base = (uint32_t) m4k_entry;      /* T + 11*0x1a + rate*2 */
        int delta = want - m4k_orig;
        for (int i = 0; i < 3; i++)
        {
            volatile uint16_t *e = (volatile uint16_t *) (base + m4k_ps_off[i]);
            if (!m4k_ps[i])
            {
                if (*e < 0x700 || *e > 0x9b0) continue;   /* only Canon's 4K values seen so far */
                m4k_ps[i] = e;
                m4k_ps_orig[i] = *e;
            }
            if (*e != m4k_ps_orig[i] + delta)
            {
                *e = m4k_ps_orig[i] + delta;
                printf("4K movie: timing +%x = %x -> %x\n", m4k_ps_off[i], m4k_ps_orig[i], *e);
            }
        }
    }
    *(volatile uint32_t *) M50_FPS_TIMER_B = want;
    *(volatile uint32_t *) M50_FPS_CONFIRM = 1;
    m4k_b = want;
}

static void photo_lv_24p_step()
{
    photo_lv_table_step();

    /* the experimental VD fix only knows 23.976 / 29.97 */
    if (!photo_lv_24p() || !photo_lv_vdfix || photo_lv_fps >= PHOTO_LV_FPS_OFF)
    {
        if (photo_lv_fix_applied)
        {
            /* our setting turned off, Canon still in the same photo LV mode: put its values back */
            if (!is_movie_mode() && *(volatile uint32_t *) M50_FPS_TIMER_A == M50_PHOTO_LV_TIMER_A)
            {
                *(volatile uint32_t *) M50_RAM_VSIZE = photo_lv_orig[0];
                *(volatile uint32_t *) M50_RAM_VSIZE_MAX = photo_lv_orig[1];
                *(volatile uint32_t *) M50_RAM_VD = photo_lv_orig[2];
                *(volatile uint32_t *) M50_RAM_VD_MAX = photo_lv_orig[3];
                *(volatile uint32_t *) M50_RAM_ESYNC_RATE = photo_lv_orig[4];
                *(volatile uint32_t *) M50_FPS_TIMER_B = M50_PHOTO_LV_VSIZE - 1;
                *(volatile uint32_t *) M50_FPS_CONFIRM = 1;
            }
            photo_lv_fix_applied = 0;
        }
        if (photo_lv_24p())
        {
            /* timer B (Canon writes the same value itself with the table fix) */
            *(volatile uint32_t *) M50_FPS_TIMER_B = photo_lv_timer_b_now();
            *(volatile uint32_t *) M50_FPS_CONFIRM = 1;
            photo_lv_angle_step();
            photo_lv_expcode_step();
        }
        return;
    }

    int i = photo_lv_fps ? 1 : 0;

    /* Canon flickers VSize/VD by 1 (0x26f / 0x270, FPS24 run 4b) */
    uint32_t vsize = *(volatile uint32_t *) M50_RAM_VSIZE;
    if (!photo_lv_fix_applied &&
        (vsize == M50_PHOTO_LV_VSIZE || vsize == M50_PHOTO_LV_VSIZE - 1) &&
        *(volatile uint32_t *) M50_RAM_ESYNC_RATE == 0)
    {
        photo_lv_orig[0] = *(volatile uint32_t *) M50_RAM_VSIZE;
        photo_lv_orig[1] = *(volatile uint32_t *) M50_RAM_VSIZE_MAX;
        photo_lv_orig[2] = *(volatile uint32_t *) M50_RAM_VD;
        photo_lv_orig[3] = *(volatile uint32_t *) M50_RAM_VD_MAX;
        photo_lv_orig[4] = *(volatile uint32_t *) M50_RAM_ESYNC_RATE;
        photo_lv_fix_applied = 1;
    }

    *(volatile uint32_t *) M50_FPS_TIMER_B = photo_lv_timer_b_now();
    *(volatile uint32_t *) M50_FPS_CONFIRM = 1;

    if (photo_lv_fix_applied)
    {
        *(volatile uint32_t *) M50_RAM_VSIZE = photo_lv_vsize[i];
        *(volatile uint32_t *) M50_RAM_VSIZE_MAX = photo_lv_vsize[i] - 38;
        *(volatile uint32_t *) M50_RAM_VD = photo_lv_vsize[i];
        *(volatile uint32_t *) M50_RAM_VD_MAX = photo_lv_vsize[i] - 38;
        *(volatile uint32_t *) M50_RAM_ESYNC_RATE = photo_lv_rate[i];

        int ac = photo_lv_shutter_lines();
        if (ac)
        {
            *(volatile uint32_t *) M50_RAM_AC = ac;
            *(volatile uint16_t *) M50_RAM_VD_AC_U16 = ac;

            /* the copy Canon actually uses: FrameData[4] ("Acc"), read by
             * evfSetParamInterrupt -> SetTgParam at the start of the next frame.
             * FRAMEDAT.TXT: FrameData = *(0x7180+0x40) = 0x9c4440 in movie and photo LV,
             * fd[4] == AC used (747 / 292 / 378); our hooks run ~38 ms before it is read. */
            uint32_t fd = *(volatile uint32_t *) M50_FRAMEDATA_PTR;
            if (fd >= 0x1000 && fd < 0x40000000 && (fd & 1) == 0)
            {
                ((volatile uint16_t *) fd)[4] = ac;
            }
        }
    }
}

/* fallback if the timer override is not active: record every 2nd frame (29.97p) */
static int rec_frame_skip()
{
    if (photo_lv_24p()) return 1;
    /* "OFF" = Canon's 59.94 recorded as 29.97; any other choice (an unknown readout) keeps all frames */
    return (PHOTO_LV_LAZY_ALLOC && photo_lv_fps == PHOTO_LV_FPS_OFF && fps_get_current_x1000() > 45000) ? 2 : 1;
}

static int rec_fps_x1000()
{
    /* only when Canon really runs our frame length (VD table patched or VD fix applied); in x5 the
     * patch once missed and the clips said 23.976 while the sensor ran at 29.97 */
    if (photo_lv_24p() && (photo_lv_tab_entry || photo_lv_fix_applied))
    {
        int b = photo_lv_timer_b_now();
        if (b == photo_lv_timer_b_want() && photo_lv_fps_x1000[PHOTO_LV_FPS_IDX])
            return photo_lv_fps_x1000[PHOTO_LV_FPS_IDX];
        return (int)(27000000000LL / (722 * (b + 1)));    /* capped (x5): what really runs */
    }
    if (m4k_b)
        return (int)(27000000000LL / ((M50_4K_TIMER_A + 1) * (m4k_b + 1)));
    return fps_get_current_x1000() / rec_frame_skip();
}
#define OUTPUT_14BIT_NATIVE 0
#define OUTPUT_12BIT_UNCOMPRESSED 1
#define OUTPUT_10BIT_UNCOMPRESSED 2
#define OUTPUT_14BIT_LOSSLESS 3
#define OUTPUT_12BIT_LOSSLESS 4
#define OUTPUT_AUTO_BIT_LOSSLESS 5
#define OUTPUT_COMPRESSION_REQUESTED (output_format>2)
static int lossless_ok = 0;     /* lossless_init() result; M50 has no lossless path yet */
#define OUTPUT_COMPRESSION (OUTPUT_COMPRESSION_REQUESTED && lossless_ok && lossless_ready())

/* container BPP (variable for uncompressed, always 14 for lossless JPEG) */
static const int bpp_container[] = { 14, 12, 10, 14, 14, 14, 14, 14, 14 };

/* "fake" lower bit depths using digital gain (for lossless JPEG) */
//static const int bpp_digi_gain[] = { 14, 14, 14, 14, 12, 11, 10,  9,  8 };

extern void edmac_copy_set_output_bpp(int bpp);
extern int edmac_copy_output_bpp_supported();

/* M50: Canon's LV RAW stays 14-bit, the EDMAC copy converts to 10/12-bit */
#define BPP_BY_EDMAC (!raw_lv_bpp_change_supported() && edmac_copy_output_bpp_supported())
#define BPP     ((raw_lv_bpp_change_supported() || BPP_BY_EDMAC) && !(OUTPUT_COMPRESSION_REQUESTED && !lossless_ok) \
                 ? bpp_container[output_format] : 14)
/* bit depth of the buffer we copy from (14 when the EDMAC converts) */
#define BPP_SRC (BPP_BY_EDMAC ? 14 : BPP)
#define BPP_D   (raw_digital_gain_ok() ? bpp_digital_gain() : 14)

static int bpp_digital_gain()
{
    if (output_format <= OUTPUT_14BIT_LOSSLESS)
    {
        return 14;
    }

    if (output_format == OUTPUT_12BIT_LOSSLESS)
    {
        return 12;
    }

    /* auto, depending on ISO */
    /* 5D3 noise levels (raw_diag, dark frame, 1/50, ISO 100-25600, ~50C):
     * octave code to get recommendations (copy/paste):
     * see https://theory.uchicago.edu/~ejm/pix/20d/tests/noise/noise-p3.html (third figure)
           isos   = [100 200 400 800 1600 3200 6400 12800 25600];
           noises = [6.7 6.9 7.1 7.8  9.0 11.7 16.8  33.6  66.7];   % 3x3 (1080p; 720p is very close)
           noisez = [6.1 6.4 7.1 8.6 11.8 18.4 31.4  62.5 123.5];   % 1:1 (5x zoom, crop modes)
           divide = [1 4 8 16 32 64];
           for i = 1:6,
               fullhd = [log2(2**14/divide(i)), isos(noises/divide(i) < 2.5 & noises/divide(i) > 0.49 )]
               crop11 = [log2(2**14/divide(i)), isos(noisez/divide(i) < 2.5 & noisez/divide(i) > 0.49 )]
           end
     */

    int sampling_x   = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int sampling_y   = raw_capture_info.binning_y + raw_capture_info.skipping_y;
    int is_crop = (sampling_x == 1 && sampling_y == 1);

    if (lens_info.raw_iso == 0)
    {
        /* no auto ISO, please */
        return 11;
    }

    if (lens_info.iso_analog_raw <= (is_crop ? ISO_400 : ISO_800))
    {
        return 11;
    }

    if (lens_info.iso_analog_raw <= (is_crop ? ISO_1600 : ISO_3200))
    {
        return 10;
    }

    if (lens_info.iso_analog_raw <= (is_crop ? ISO_3200 : ISO_6400))
    {
        return 9;
    }

    return 8;
}

static int raw_digital_gain_ok()
{
    /* M50: the lossless modes are Canon CRX (modules/silent/lossless.c), never the DIGIC 5 digital-gain trick */
    if (is_camera("M50", "*")) return 0;

    if (output_format > OUTPUT_14BIT_LOSSLESS)
    {
        /* fixme: not working in modes with higher resolution */
        /* the numbers here are an upper bound that should cover all models */
        /* our hi-res crop_rec modes will go higher than these limits, so this heuristic should be OK */
        int default_width  = (lv_dispsize > 1) ? 3744 : 2080;
        int default_height = (lv_dispsize > 1) ? 1380 : video_mode_fps <= 30 ? 2080 : 728;

        if (raw_info.width > default_width || raw_info.height > default_height)
        {
            return 0;
        }
    }

    /* no known contraindications */
    /* note: temporary overrides such as half-shutter
     * are handled in setup_bit_depth_digital_gain */
    return 1;
}

/* Recording Status Indicator Options */
#define INDICATOR_OFF        0
#define INDICATOR_IN_LVINFO  1
#define INDICATOR_ON_SCREEN  2
#define INDICATOR_RAW_BUFFER 3

/* auto-choose the indicator style based on global draw settings */
/* GD off: only "on screen" works, obviously */
/* GD on: place it on the info bars to be minimally invasive */
#define indicator_display (show_graph ? INDICATOR_RAW_BUFFER : get_global_draw() ? INDICATOR_IN_LVINFO : INDICATOR_ON_SCREEN)

/* state variables */
static struct semaphore *settings_sem = NULL;

/* fixme: resolution parameters are updated from multiple tasks */
/* (though they do not run all at the same time) */
static GUARDED_BY(settings_sem) int res_x = 0;
static GUARDED_BY(settings_sem) int res_y = 0;
static GUARDED_BY(settings_sem) int max_res_x = 0;
static GUARDED_BY(settings_sem) int max_res_y = 0;
static GUARDED_BY(settings_sem) float squeeze_factor = 0;
static GUARDED_BY(settings_sem) int max_frame_size = 0;
static GUARDED_BY(settings_sem) int frame_size_uncompressed = 0;
static GUARDED_BY(settings_sem) int configured_max_frame_size = 0;
static GUARDED_BY(settings_sem) int configured_fullres_buf_size = 0;
static GUARDED_BY(settings_sem) int configured_pre_recording_settings = 0;

static GUARDED_BY(LiveViewTask) int skip_x = 0;
static GUARDED_BY(LiveViewTask) int skip_y = 0;

/* 1x photo LV (3x5, 838 rows): the sensor's reset scan for the next frame runs 2 rows per line
 * period and stops at the frame end, so raw rows below about 2 * AC + 79 get no exposure and come
 * out black (M01-0750, 60p at 1/180 = AC 208: black from row 502; M30-2035, Canon's 1/125 =
 * AC 300: black from row 679; the old "angle >= ~90 deg at 24p" fits too). Lowest AC that still
 * exposes the recorded area, 16 rows spare; 0 when it doesn't apply. */
static int photo_lv_min_ac()
{
    if (lv_dispsize != 1 || raw_info.width <= 0 || raw_info.width >= 3000) return 0;
    int bottom = skip_y + res_y;
    if (res_y <= 0 || bottom <= 0 || bottom > raw_info.height) return 0;
    return MAX(0, (bottom + 16 - 79 + 1) / 2);
}
static GUARDED_BY(LiveViewTask) int frame_offset_x = 0;
static GUARDED_BY(LiveViewTask) int frame_offset_y = 0;
static GUARDED_BY(GuiMainTask)  int frame_offset_delta_x = 0;
static GUARDED_BY(GuiMainTask)  int frame_offset_delta_y = 0;

#define RAW_IDLE      0
#define RAW_PREPARING 1
#define RAW_RECORDING 2
#define RAW_FINISHING 3
#define RAW_PRE_RECORDING 4

static volatile int raw_recording_state = RAW_IDLE;

#define RAW_IS_IDLE      (raw_recording_state == RAW_IDLE)
#define RAW_IS_PREPARING (raw_recording_state == RAW_PREPARING)
#define RAW_IS_RECORDING (raw_recording_state == RAW_RECORDING || \
                          raw_recording_state == RAW_PRE_RECORDING)
#define RAW_IS_FINISHING (raw_recording_state == RAW_FINISHING)

#define VIDF_HDR_SIZE 64
/* 2026-12-01 afternoon: 32 frames / 30 MB (was 16 / 24). The card was still getting faster at the
 * biggest writes measured (72-82 MB/s at 19-21 MB), and a single SD transfer can be up to
 * 0xFFFE sectors (~32 MB, where add_mem_region splits slot groups anyway). Small groups were for a
 * 51 MB buffer; with the encoder rings it is ~100 MB. Take end prints "Writes:" to check. */
#define CRX_MAX_WRITE_GROUP 32    /* frames per FIO write in lossless mode, at most... */
/* 2026-12-02: every lossless write was 1 frame (Writes: "<8MB 976"): the card finishes a 2.5 MB write
 * before the next frame arrives, so the writer never had more than one. The card is faster with
 * bigger writes, so in lossless mode wait until this much is queued (unless slots run low). */
static CONFIG_INT("raw.crx.minwrite2", crx_min_write, 1);  /* 0 one frame, 1 8 MB, 2 16 MB */
#define CRX_MAX_WRITE_BYTES (30 * 1024 * 1024)   /* ...and about this many bytes */

/* one video frame */
struct frame_slot
{
    void* ptr;          /* image data */
    int size;           /* total size, including overheads (VIDF, padding);
                           max_frame_size for uncompressed data, lower for compressed */
    int payload_size;   /* size effectively used by image data */
    int frame_number;   /* from 0 to n */
    int is_meta;        /* when used by some other module and does not contain VIDF, disables consistency checks used for video frame slots */
    enum {
        SLOT_FREE,          /* available for image capture */
        SLOT_RESERVED,      /* it may become available when resizing the previous slots */
        SLOT_CAPTURING,     /* in progress */
        SLOT_LOCKED,        /* locked by some other module */
        SLOT_FULL,          /* contains fully captured image data */
        SLOT_WRITING        /* it's being saved to card */
    } status;
};

static GUARDED_BY(settings_sem) struct memSuite * shoot_mem_suite = 0;  /* memory suite for our buffers */
static GUARDED_BY(settings_sem) struct memSuite * srm_mem_suite = 0;

static GUARDED_BY(settings_sem) void * fullsize_buffers[2];         /* original image, before cropping, double-buffered */
static GUARDED_BY(LiveViewTask) int fullsize_buffer_pos = 0;        /* which of the full size buffers (double buffering) is currently in use */

// Protect frame slots and the write queue, for card spanning
static struct semaphore *write_queue_sem = NULL;

static volatile                 struct frame_slot slots[1023];      /* frame slots */
static GUARDED_BY(settings_sem) int total_slot_count = 0;           /* how many frame slots we have (including the reserved ones) */
static GUARDED_BY(settings_sem) int valid_slot_count = 0;           /* total minus reserved */
static int last_buffer_bytes = 0;
static int last_buffer_slots = 0;                                    /* frame buffer of the last take */
static GUARDED_BY(LiveViewTask) int capture_slot = -1;              /* in what slot are we capturing now (index) */
static volatile                 int force_new_buffer = 0;           /* if some other task decides it's better to search for a new buffer */


static GUARDED_BY(LiveViewTask) int writing_queue[COUNT(slots)+1];  /* queue of completed frames (slot indices) waiting to be saved */
static GUARDED_BY(LiveViewTask) int writing_queue_tail = 0;         /* place captured frames here */
static GUARDED_BY(RawRecTask)   int writing_queue_head = 0;         /* extract frames to be written from here */ 

static GUARDED_BY(LiveViewTask) int frame_count = 0;                /* how many frames we have processed */
static GUARDED_BY(LiveViewTask) int skipped_frames = 0;             /* how many frames we had to drop (only done during pre-recording) */
static GUARDED_BY(RawRecTask)   int chunk_frame_count[CARD_COUNT] = {0};          /* how many frames in the current file chunk */
static volatile                 int buffer_full = 0;                /* true when the memory becomes full */
       GUARDED_BY(RawRecTask)   char *raw_movie_filename = NULL;      /* file name for current (or last) movie */
static int sensor_gain;         /* M50 sensor gain, see sg_setting() */
static int take_temp_start = 0;
#define SG_PROBE 8      /* Dual ISO probe; 9..11 Dual ISO */
#define SG_AUTO 12      /* ML auto: picks the level from the exposure assistant, slowly, never mid-take */
#define SG_CHOICES 13
extern volatile int bmp_refresh_hold;     /* src/bmp.c: no compositor refresh during a take */
int raw_sensor_gain_is_dual();
static int m50_clip_info(char *buf, int n);   /* text for the MLV INFO block, near the panel code */
static int sg_auto_level = 2;
static GUARDED_BY(RawRecTask)   char chunk_filename[CARD_COUNT][FIO_MAX_PATH_LENGTH] = {0};          /* file name for current movie chunk */
static GUARDED_BY(RawRecTask)   int64_t written_total[CARD_COUNT] = {0};          /* how many bytes we have written in this movie */
static GUARDED_BY(RawRecTask)   int64_t written_chunk[CARD_COUNT] = {0};          /* same for current chunk */
static GUARDED_BY(RawRecTask)   int writing_time[CARD_COUNT] = {0};               /* time spent by raw_video_rec_task in FIO_WriteFile calls */
static GUARDED_BY(RawRecTask)   int idle_time[CARD_COUNT] = {0};                  /* time spent by raw_video_rec_task doing something else */
static volatile                 uint32_t edmac_active = 0;
static volatile                 int realloc_after_recording = 0;
static volatile                 uint32_t skip_frames = 0;

/* for compress_task */
static struct msg_queue * compress_mq = 0;

static GUARDED_BY(RawRecTask)   mlv_file_hdr_t file_hdr[CARD_COUNT];
static GUARDED_BY(RawRecTask)   mlv_rawi_hdr_t rawi_hdr;
static GUARDED_BY(RawRecTask)   mlv_rawc_hdr_t rawc_hdr;
static GUARDED_BY(RawRecTask)   mlv_idnt_hdr_t idnt_hdr;
static GUARDED_BY(RawRecTask)   mlv_expo_hdr_t expo_hdr;
static GUARDED_BY(RawRecTask)   mlv_lens_hdr_t lens_hdr;
static GUARDED_BY(RawRecTask)   mlv_rtci_hdr_t rtci_hdr;
static GUARDED_BY(RawRecTask)   mlv_wbal_hdr_t wbal_hdr;
static GUARDED_BY(LiveViewTask) mlv_vidf_hdr_t vidf_hdr;
static GUARDED_BY(RawRecTask)   uint64_t mlv_start_timestamp = 0;
       GUARDED_BY(RawRecTask)   uint32_t raw_rec_trace_ctx = TRACE_ERROR;

static int raw_rec_should_preview(void);

/* old mlv_rec interface stuff here */
struct msg_queue *mlv_block_queue = NULL;
/* registry of all other modules CBRs */
static cbr_entry_t registered_cbrs[32];


/* allow modules to set how many frames should be skipped */
void mlv_rec_skip_frames(uint32_t count)
{
    skip_frames = count;
}

/* register a callback function that is called when one of the events specified happens.
   event can be a OR'ed list of the events specified in mlv_rec_interface.h
 */
uint32_t mlv_rec_register_cbr(uint32_t event, event_cbr_t cbr, void *ctx)
{
    if(RAW_IS_RECORDING)
    {
        return 0;
    }
    
    uint32_t ret = 0;
    uint32_t old_int = cli();
    for(int pos = 0; pos < COUNT(registered_cbrs); pos++)
    {
        if(registered_cbrs[pos].cbr == NULL)
        {
            registered_cbrs[pos].event = event;
            registered_cbrs[pos].cbr = cbr;
            registered_cbrs[pos].ctx = ctx;
            ret = 1;
            break;
        }
    }
    sei(old_int);
    
    return ret;
}

/* unregister the specified CBR from all registered events */
uint32_t mlv_rec_unregister_cbr(event_cbr_t cbr)
{
    if(RAW_IS_RECORDING)
    {
        return 0;
    }
    
    uint32_t ret = 0;
    uint32_t old_int = cli();
    for(int pos = 0; (registered_cbrs[pos].cbr != NULL) && (pos < COUNT(registered_cbrs)); pos++)
    {
        /* is this the callback routine to be unregistered? */
        if(registered_cbrs[pos].cbr == cbr)
        {
            /* if so, just shift all entries below one entry up. this keeps a void-less list with all CBRs to improve performance */
            int32_t remaining = COUNT(registered_cbrs) - pos - 1;
            
            registered_cbrs[pos].cbr = NULL;
            
            if(remaining > 0)
            {
                memcpy(&registered_cbrs[pos], &registered_cbrs[pos + 1], remaining * sizeof(cbr_entry_t));
                registered_cbrs[COUNT(registered_cbrs)-1].ctx = NULL;
                ret = 1;
                break;
            }
        }
    }
    sei(old_int);
    
    return ret;
}

/* call registered callbacks for the events specified */
static void mlv_rec_call_cbr(uint32_t event, mlv_hdr_t *hdr)
{
    for(int pos = 0; (registered_cbrs[pos].cbr != NULL) && (pos < COUNT(registered_cbrs)); pos++)
    {
        /* there is still a possible race condition - if a module unregisters it's CBR during this function being called.
           while this is unlikely to ever happen (all current modules register their CBRs upon init and not within a CBR,
           this is still something that should be hardened. locks might be a bit too expensive.
           copying every entry to stack also a bit costly, but will cause other side effects.
        */
        if(registered_cbrs[pos].event & event)
        {
            registered_cbrs[pos].cbr(event, registered_cbrs[pos].ctx, hdr);
        }
    }
}

/* helper to write a MLV block into a FILE* and return if successful */
static int32_t mlv_write_hdr(FILE* f, mlv_hdr_t *hdr)
{
    mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, hdr);

    uint32_t written = FIO_WriteFile(f, hdr, hdr->blockSize);

    return written == hdr->blockSize;
}

/* return details about allocated slot */
void mlv_rec_get_slot_info(int32_t slot, uint32_t *size, void **address)
{
    if(slot < 0 || slot >= total_slot_count)
    {
        *address = NULL;
        *size = 0;
        return;
    }
    
    *address = slots[slot].ptr;
    *size = slots[slot].size;
}

/* this can be called from anywhere to get a free memory slot. must be submitted using mlv_rec_release_slot() */
int32_t mlv_rec_get_free_slot()
{
    int32_t ret = -1;
    
    for (int i = 0; (i < total_slot_count) && (ret == -1); i++)
    {
        uint32_t old_int = cli();
        if (slots[i].status == SLOT_FREE)
        {
            slots[i].status = SLOT_LOCKED;
            ret = i;
        }
        sei(old_int);
    }
    
    return ret;
}

/* mark a previously with mlv_rec_get_free_slot() allocated slot for being reused or written into the file */
void mlv_rec_release_slot(int32_t slot, uint32_t write)
{
    if(slot < 0 || slot >= total_slot_count)
    {
        return;
    }

    if(write)
    {
        uint32_t old_int = cli();
        slots[slot].status = SLOT_FULL;
        slots[slot].is_meta = 1;
        writing_queue[writing_queue_tail] = slot;
        INC_MOD(writing_queue_tail, COUNT(writing_queue));
        sei(old_int);
    }
    else
    {
        slots[slot].status = SLOT_FREE;
    }
}

/* set the timestamp relative to recording start */
void mlv_rec_set_rel_timestamp(mlv_hdr_t *hdr, uint64_t timestamp)
{
    hdr->timestamp = timestamp - mlv_start_timestamp;
}

/* queuing of blocks from other modules */
uint32_t mlv_rec_queue_block(mlv_hdr_t *hdr)
{
    mlv_set_timestamp(hdr, mlv_start_timestamp);
    msg_queue_post(mlv_block_queue, (uint32_t) hdr);
    
    return 1;
}

static inline int pre_recording_buffer_full()
{
    /* fixme: not very accurate with variable frame sizes */
    return 
        raw_recording_state == RAW_PRE_RECORDING &&
        frame_count - pre_record_first_frame >= pre_record_num_frames;
}

static inline int pre_recorded_frames()
{
    return (raw_recording_state == RAW_PRE_RECORDING)
        ? frame_count - pre_record_first_frame
        : 0;
}

static void refresh_cropmarks()
{
    if (lv_dispsize > 1 || raw_rec_should_preview() || !raw_video_enabled)
    {
        reset_movie_cropmarks();
    }
    else
    {
        int x = RAW2BM_X(skip_x);
        int y = RAW2BM_Y(skip_y);
        int w = RAW2BM_DX(res_x);
        int h = RAW2BM_DY(res_y);
        
        set_movie_cropmarks(x, y, w, h);
    }
}

static int calc_res_y(int res_x, int max_res_y, int num, int den, float squeeze)
{
    int res_y;
    
    if (squeeze != 1.0f)
    {
        /* image should be enlarged vertically in post by a factor equal to "squeeze" */
        res_y = (int)(roundf(res_x * den / num / squeeze) + 1);
    }
    else
    {
        /* assume square pixels */
        res_y = (res_x * den / num + 1);
    }
    
    res_y = MIN(res_y, max_res_y);

    if (OUTPUT_COMPRESSION)
    {
        /* no W*H alignment restrictions in this case */
        /* just make sure res_y is even */
        return res_y & ~1;
    }

    /* res_x * res_y must be modulo 16 bytes */
    switch (MOD(res_x * BPP / 8, 8))
    {
        case 0:     /* res_x is modulo 8 bytes, so res_y must be even */
            return res_y & ~1;

        case 4:     /* res_x is modulo 4 bytes, so res_y must be modulo 4 as well */
            return res_y & ~3;
        
        case 2:
        case 6:     /* res_x is modulo 2 bytes, so res_y must be modulo 8 */
            return res_y & ~7;

        default:    /* should be unreachable */
            return res_y & ~15;
    }
}

/* fixme: called from many tasks */
static REQUIRES(LiveViewTask)
void update_cropping_offsets()
{
    int left_margin = (raw_info.active_area.x1 + 7) & ~7;
    int top_margin  = (raw_info.active_area.y1 + 1) & ~1;

    int sx = left_margin + (max_res_x - res_x) / 2;
    int sy = top_margin  + (max_res_y - res_y) / 2;

    if (FRAMING_PANNING)
    {
        sx += frame_offset_x;
        sy += frame_offset_y;
    }
    else if (FRAMING_CENTER && lv_dispsize > 1)
    {
        /* try to center the recording window on the YUV frame */
        int delta_x, delta_y;
        int ok = focus_box_get_raw_crop_offset(&delta_x, &delta_y);
        if (ok)
        {
            sx = COERCE(sx - delta_x, raw_info.active_area.x1, raw_info.active_area.x2 - res_x);
            sy = COERCE(sy - delta_y, raw_info.active_area.y1, raw_info.active_area.y2 - res_y);
        }
    }

    skip_x = sx;
    skip_y = sy;
    
    refresh_cropmarks();
    
    /* mv640crop needs this to center the recorded image */
    if (is_movie_mode() && video_mode_resolution == 2 && video_mode_crop)
    {
        skip_x = skip_x + 51;
        skip_y = skip_y - 6;
    }
}

static REQUIRES(settings_sem)
void update_resolution_params()
{
    /* max res X */
    /* make sure we don't get dead pixels from rounding */
    int left_margin  = (raw_info.active_area.x1 + 7) & ~7;   /* ceil rounding to multiple of 8 pixels */
    int right_margin = (raw_info.active_area.x2 + 0) & ~7;   /* floor rounding */
    int max = (right_margin - left_margin);
    
    /* max image width is modulo 2 bytes and 8 pixels */
    /* (EDMAC requires W x H to be modulo 16 bytes) */
    /* (processing tools require W modulo 8 pixels for struct raw_pixblock) */
    
    max_res_x = max;
    
    /* max res Y */
    max_res_y = raw_info.jpeg.height & ~1;

    /* squeeze factor */
    int sampling_x   = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int sampling_y   = raw_capture_info.binning_y + raw_capture_info.skipping_y;

    squeeze_factor = sampling_y * 1.0 / sampling_x;

    /* res X */
    res_x = MIN(resolution_presets_x[resolution_index_x] + res_x_fine, max_res_x);
    if (is_camera("7D2", "1.1.2"))
    {
        // We don't know how to do EDMAC rect copies yet on this cam.
        // We use a fast memcpy variant, but are limited to full width copies.
        res_x = max_res_x;
    }

    /* res Y */
    int num = aspect_ratio_presets_num[aspect_ratio_index];
    int den = aspect_ratio_presets_den[aspect_ratio_index];
    res_y = calc_res_y(res_x, max_res_y, num, den, squeeze_factor);

    if (!OUTPUT_COMPRESSION)
    {
        /* check EDMAC restrictions (W * H multiple of 16 bytes) */
        ASSERT((res_x * BPP / 8 * res_y) % 16 == 0);
    }

    /* frame size */
    /* should be multiple of 512, so there's no write speed penalty (see http://chdk.setepontos.com/index.php?topic=9970 ; confirmed by benchmarks) */
    /* let's try 64 for EDMAC alignment */
    /* 64 at the front for the VIDF header */
    /* 4 bytes after for checking EDMAC operation */
    int frame_size_padded = (VIDF_HDR_SIZE + (res_x * res_y * BPP/8) + 4 + 511) & ~511;
    
    /* frame size without padding */
    /* must be multiple of 4 */
    frame_size_uncompressed = res_x * res_y * BPP/8;
    ASSERT(frame_size_uncompressed % 4 == 0);
    
    max_frame_size = frame_size_padded;

    if (OUTPUT_COMPRESSION)
    {
        /* assume the compressed output will not exceed uncompressed frame size */
        /* max frame size for the lossless routine also has unusual alignment requirements */
        if (max_frame_size > 10*1024*1024)
        {
            /* at very high resolutions, restricting compressed frame size to 85%
             * (relative to uncompressed size) will help allocating more buffers */
            max_frame_size = (max_frame_size / 100 * 85) & ~4095;
        }
        else
        {
            max_frame_size &= ~4095;
        }
        /* M50 CRX (2026-12-02): frames are 38-56 % of 14-bit uncompressed in 12-bit lossless (57-66 %
         * in 14-bit), and a full-size slot each left 6 slots in 35 MB: the first slow frames of a
         * take filled them (buffer full at frame 8). An oversized frame stops the take cleanly. */
        if (is_camera("M50", "*"))
        {
            int pct = (output_format == OUTPUT_12BIT_LOSSLESS) ? 72 : 82;
            max_frame_size = (frame_size_padded / 100 * pct) & ~4095;
        }
    }

    update_cropping_offsets();
}

static char* guess_aspect_ratio(int res_x, int res_y)
{
    static char msg[20];
    int best_num = 0;
    int best_den = 0;
    float ratio = (float)res_x / res_y;
    float minerr = 100;
    /* common ratios that are expressed as integer numbers, e.g. 3:2, 16:9, but not 2.35:1 */
    static int common_ratios_x[] = {1, 2, 3, 4, 5, 3, 4, 16, 5, 5};
    static int common_ratios_y[] = {1, 1, 1, 1, 1, 2, 3, 9,  4, 3};
    for (int i = 0; i < COUNT(common_ratios_x); i++)
    {
        int num = common_ratios_x[i];
        int den = common_ratios_y[i];
        float err = ABS((float)num / den - ratio);
        if (err < minerr)
        {
            minerr = err;
            best_num = num;
            best_den = den;
        }
    }
    
    if (minerr < 0.05)
    {
        int h = calc_res_y(res_x, max_res_y, best_num, best_den, squeeze_factor);
        /* if the difference is 1 pixel, consider it exact */
        char* qualifier = ABS(h - res_y) > 1 ? "almost " : "";
        snprintf(msg, sizeof(msg), "%s%d:%d", qualifier, best_num, best_den);
    }
    else if (ratio > 1)
    {
        int r = (int)roundf(ratio * 100);
        /* is it 2.35:1 or 2.353:1? */
        int h = calc_res_y(res_x, max_res_y, r, 100, squeeze_factor);
        char* qualifier = ABS(h - res_y) > 1 ? "almost " : "";
        if (r%100) snprintf(msg, sizeof(msg), "%s%d.%02d:1", qualifier, r/100, r%100);
    }
    else
    {
        int r = (int)roundf((1/ratio) * 100);
        int h = calc_res_y(res_x, max_res_y, 100, r, squeeze_factor);
        char* qualifier = ABS(h - res_y) > 1 ? "almost " : "";
        if (r%100) snprintf(msg, sizeof(msg), "%s1:%d.%02d", qualifier, r/100, r%100);
    }
    return msg;
}

static int count_free_slots()
{
    int free_slots = 0;
    for (int i = 0; i < total_slot_count; i++)
        if (slots[i].status == SLOT_FREE)
            free_slots++;
    return free_slots;
}

static int get_estimated_compression_ratio()
{
    if (OUTPUT_COMPRESSION == 0)
    {
        /* no compression (100%) */
        return 100;
    }

    if (measured_compression_ratio)
    {
        /* we have a measurement from a recent frame */
        return measured_compression_ratio;
    }

    /* reasonable defaults */
    switch (output_format)
    {
        case OUTPUT_14BIT_LOSSLESS:
            /* M50 CRX, rounded bits off: 1805376 / 2825028 B = 64 % (Open Gate, M28-1837 frame 0) */
            return is_camera("M50", "*") ? 65 : 60;
        case OUTPUT_12BIT_LOSSLESS:
            return 52;
        default:
            /* handle possible overflows from old config */
            output_format = OUTPUT_AUTO_BIT_LOSSLESS;
            /* M50 compact test, likely 10-bit: 12-bit lossless measured ~6.7 bits/px, minus 2 */
            return is_camera("M50", "*") ? 35 : 50;
    }
    
    /* should be unreachable */
    ASSERT(0);
    return 0;
}

static int predict_frames(int write_speed, int available_slots)
{
    int fps = rec_fps_x1000();
    if (fps == 0)
        return INT_MAX;

    int avg_frame_size = (OUTPUT_COMPRESSION)
         ? frame_size_uncompressed / 100 * get_estimated_compression_ratio()
         : max_frame_size;
    int capture_speed = avg_frame_size / 1000 * fps;
    int buffer_fill_speed = capture_speed - write_speed;

    if (buffer_fill_speed <= 0)
        return INT_MAX;
    
    float buffer_fill_time = available_slots * avg_frame_size / (float) buffer_fill_speed;
    int frames = buffer_fill_time * fps / 1000;
    return frames;
}

/* how many frames can we record with current settings, without dropping? */
static char* guess_how_many_frames()
{
    if (!measured_write_speed) return "";

    /* assume some variation around the measured value */
    int write_speed    = measured_write_speed * 1024 / 100 * 1024;
    int write_speed_lo = measured_write_speed * 1024 / 100 * 1024 / 100 * 95;
    int write_speed_hi = measured_write_speed * 1024 / 100 * 1024 / 100 * 105;

    int f_lo = predict_frames(write_speed_lo / 100 * 97, valid_slot_count);
    int f_hi = predict_frames(write_speed_hi / 100 * 97, valid_slot_count);
    
    static char msg[50];
    if (f_lo < 5000)
    {
        f_hi = MIN(f_hi, 10000);
        write_speed = (write_speed * 10 + 512 * 1024) / (1024 * 1024);
        if (f_lo != f_hi)
            snprintf(msg, sizeof(msg), "Expect %d-%d frames at %d.%dMB/s.", f_lo, f_hi, write_speed / 10, write_speed % 10);
        else
            snprintf(msg, sizeof(msg), "Expect around %d frames at %d.%dMB/s.", f_lo, write_speed / 10, write_speed % 10);
    }
    else
    {
        snprintf(msg, sizeof(msg), "Continuous recording OK.");
    }
    
    return msg;
}

static MENU_UPDATE_FUNC(write_speed_update)
{
    int fps = rec_fps_x1000();

    int speed = (res_x * res_y * BPP/8 / 1024) * fps / 1024
        * get_estimated_compression_ratio() / 100 / 10;
    int ok = speed < measured_write_speed;
    speed /= 10;

    if (max_frame_size % 512)
    {
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Frame size not multiple of 512 bytes!");
    }
    else
    {
        char compress[8];
        snprintf(compress, sizeof(compress),
            OUTPUT_COMPRESSION ? " (%d%%)" : "",
            get_estimated_compression_ratio(), 0
        );
        if (fps != 0)
        {
            MENU_SET_WARNING(ok ? MENU_WARN_INFO : MENU_WARN_ADVICE,
                "%d.%d MB/s, %dx%s, %d.%03dp%s. %s",
                speed/10, speed%10,
                valid_slot_count, format_memory_size(max_frame_size),
                fps/1000, fps%1000,
                compress, guess_how_many_frames()
            );
        }
    }
}

/* for lossless compression: on recording start/stop, in standby
 * we configure this in standby to estimate compression ratio
 * when BPP_D is 14, it will restore default settings */
static REQUIRES(settings_sem)
void setup_bit_depth_digital_gain(int force_off)
{
    static int prev_bpp_d = 0;
    int bpp_d = BPP_D;

    if (RAW_IS_IDLE && (lv_dispsize == 10 || get_halfshutter_pressed()))
    {
        /* undo bit depth setup while focusing */
        bpp_d = 14;
    }

    if (force_off)
    {
        bpp_d = 14;
    }

    if (bpp_d != prev_bpp_d)
    {
        int div = 1 << (14 - bpp_d);
        raw_lv_request_digital_gain(bpp_d == 14 ? 0 : 4096 / div);
        wait_lv_frames(2);
        prev_bpp_d = bpp_d;
    }
}

/* called when starting to record */
static REQUIRES(settings_sem)
void setup_bit_depth()
{
    raw_lv_request_bpp(BPP);
    edmac_copy_set_output_bpp(BPP_BY_EDMAC ? BPP : 14);
    setup_bit_depth_digital_gain(0);
}

/* called when recording ends, or when raw video is turned off */
static REQUIRES(settings_sem)
void restore_bit_depth()
{
    raw_lv_request_bpp(14);
    edmac_copy_set_output_bpp(14);
    setup_bit_depth_digital_gain(1);
}

static void measure_compression_ratio()
{
    ASSERT(RAW_IS_IDLE);

    /* compress the current frame to estimate the ratio */
    /* assume we have at least one valid slot */
    /* note: we have the shooting memory pre-allocated while idle */
    if (valid_slot_count == 0)
    {
        /* no valid buffers yet? */
        return;
    }
    
    ASSERT(slots[0].ptr);
    ASSERT(fullsize_buffers[0]);

    slots[0].status = SLOT_CAPTURING;

    msg_queue_post(compress_mq, INT_MAX);
    msg_queue_post(compress_mq, 1 << 16);
    msg_queue_post(compress_mq, INT_MIN);

    /* compression ratio will be updated in compress_task */
    while (slots[0].status == SLOT_CAPTURING)
    {
        msleep(10);
    }

    /* fixme: may not succeed from the first try (allow some retries) */
    //ASSERT(measured_compression_ratio);
}

static int setup_buffers();

static EXCLUDES(settings_sem)
void refresh_raw_settings(int force)
{
    if (!lv) return;
    
    if (!RAW_IS_IDLE) return;

    take_semaphore(settings_sem, 0);

    /* if we got the semaphore before raw_rec_task started, all fine */
    /* if we got it afterwards, RAW_IS_IDLE is no longer true => stop */
    /* raw_rec_task is unable to change the state while we have the semaphore */
    if (!RAW_IS_IDLE) goto end;

    /* autodetect the resolution (update 4 times per second) */
    static int aux = INT_MIN;
    static int aux2 = INT_MIN;
    if (force || should_run_polling_action(250, &aux))
    {
        if (raw_update_params())
        {
            update_resolution_params();
            setup_buffers();
            setup_bit_depth_digital_gain(0);

            /* update compression ratio once every 2 seconds */
            if (OUTPUT_COMPRESSION && compress_mq && should_run_polling_action(2000, &aux2))
            {
                measure_compression_ratio();
            }
        }
    }

end:
    give_semaphore(settings_sem);
}

static int calc_crop_factor()
{
    int sensor_res_x = raw_capture_info.sensor_res_x;
    int camera_crop  = raw_capture_info.sensor_crop;
    int sampling_x   = raw_capture_info.binning_x + raw_capture_info.skipping_x;

    if (res_x == 0) return 0;
    return camera_crop * (sensor_res_x / sampling_x) / res_x;
}

static MENU_UPDATE_FUNC(raw_main_update)
{
    // reset_movie_cropmarks if raw_rec is disabled
    refresh_cropmarks();
    
    if (!raw_video_enabled) return;
    
    refresh_raw_settings(0);

    if (!RAW_IS_IDLE)
    {
        MENU_SET_VALUE(RAW_IS_RECORDING ? "Recording..." : RAW_IS_PREPARING ? "Starting..." : RAW_IS_FINISHING ? "Stopping..." : "err");
        MENU_SET_ICON(MNI_RECORD, 0);
    }
    else
    {
        MENU_SET_VALUE("ON, %dx%d", res_x, res_y);
        int crop_factor = calc_crop_factor();
        if (crop_factor) MENU_SET_RINFO("%s%d.%02dx", FMT_FIXEDPOINT2( crop_factor ));
    }

    write_speed_update(entry, info);
}

static MENU_UPDATE_FUNC(aspect_ratio_update_info)
{
    if (squeeze_factor == 1.0f)
    {
        char* ratio = guess_aspect_ratio(res_x, res_y);
        MENU_SET_HELP("%dx%d (%s).", res_x, res_y, ratio);

        if (!streq(ratio, info->value))
        {
            /* aspect ratio different from requested value? */
            MENU_SET_RINFO("%s", ratio);
        }
    }
    else
    {
        int num = aspect_ratio_presets_num[aspect_ratio_index];
        int den = aspect_ratio_presets_den[aspect_ratio_index];
        int sq100 = (int)roundf(squeeze_factor*100);
        int res_y_corrected = calc_res_y(res_x, max_res_y*squeeze_factor, num, den, 1.0f);
        MENU_SET_HELP("%dx%d. Stretch by %s%d.%02dx to get %dx%d (%s) in post.", res_x, res_y, FMT_FIXEDPOINT2(sq100), res_x, res_y_corrected, aspect_ratio_choices[aspect_ratio_index]);
    }
}

static MENU_UPDATE_FUNC(resolution_update)
{
    if (!raw_video_enabled || !lv)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Enable RAW video first.");
        MENU_SET_VALUE("N/A");
        return;
    }
    
    refresh_raw_settings(1);

    MENU_SET_VALUE("%dx%d", res_x, res_y);
    int crop_factor = calc_crop_factor();
    if (crop_factor) MENU_SET_RINFO("%s%d.%02dx", FMT_FIXEDPOINT2( crop_factor ));

    int selected_x = resolution_presets_x[resolution_index_x] + res_x_fine;
    if (is_camera("7D2", "1.1.2"))
    {
        // We don't know how to do EDMAC rect copies yet on this cam.
        // We use a fast memcpy variant, but are limited to full width copies.
        selected_x = raw_info.pitch * 8 / BPP_SRC;
    }
    
    if (selected_x > max_res_x)
    {
        MENU_SET_HELP("%d is not possible in current video mode (max %d).", selected_x, max_res_x);
    }
    else
    {
        aspect_ratio_update_info(entry, info);
    }

    write_speed_update(entry, info);
    
    if (!get_menu_edit_mode())
    {
        int len = strlen(info->help);
        if (len < 20)
        {
            snprintf(info->help + len, MENU_MAX_HELP_LEN - len,
                " Fine-tune with LEFT/RIGHT or top scrollwheel."
            );
        }
    }
}

static MENU_SELECT_FUNC(resolution_change_fine_value)
{
    if (!raw_video_enabled || !lv)
    {
        return;
    }
    
    if (get_menu_edit_mode()) {
        /* pickbox: select a preset */
        resolution_index_x = COERCE(resolution_index_x + delta, 0, COUNT(resolution_presets_x) - 1);
        res_x_fine = 0;
        return;
    }
    
    /* fine-tune resolution in small increments */
    int cur_res = ((resolution_presets_x[resolution_index_x] + res_x_fine) + 15) & ~15;
    cur_res = COERCE(cur_res + delta * 16, resolution_presets_x[0], max_res_x); 

    /* select the closest preset */
    int max_delta = INT_MAX;
    for (int i = 0; i < COUNT(resolution_presets_x); i++)
    {
        int preset_res = resolution_presets_x[i];
        int delta = MAX(cur_res * 1024 / preset_res, preset_res * 1024 / cur_res);
        if (delta < max_delta)
        {
            resolution_index_x = i;
            max_delta = delta;
        }
    }
    res_x_fine = cur_res - resolution_presets_x[resolution_index_x];
}

static MENU_UPDATE_FUNC(aspect_ratio_update)
{
    if (!raw_video_enabled || !lv)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Enable RAW video first.");
        MENU_SET_VALUE("N/A");
        return;
    }

    refresh_raw_settings(0);

    int num = aspect_ratio_presets_num[aspect_ratio_index];
    int den = aspect_ratio_presets_den[aspect_ratio_index];
    int selected_y = calc_res_y(res_x, max_res_y, num, den, squeeze_factor);
    
    if (selected_y > max_res_y + 2)
    {
        char* ratio = guess_aspect_ratio(res_x, res_y * squeeze_factor);
        MENU_SET_VALUE(ratio);
        MENU_SET_HELP("Could not get %s. Max vertical resolution: %d.", aspect_ratio_choices[aspect_ratio_index], res_y);
    }
    else
    {
        aspect_ratio_update_info(entry, info);
    }
    write_speed_update(entry, info);
}

static MENU_UPDATE_FUNC(lossless_movie_update)
{
    if (!OUTPUT_COMPRESSION_REQUESTED)
        MENU_SET_WARNING(MENU_WARN_INFO, "Only matters with a lossless Data format.");
    else if (!is_movie_mode())
        MENU_SET_WARNING(MENU_WARN_INFO, "Photo mode (Open Gate) lossless works without this.");
}

static MENU_UPDATE_FUNC(output_format_update)
{
    refresh_raw_settings(0);

    if (OUTPUT_COMPRESSION_REQUESTED && !lossless_ok)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Lossless not available on this camera yet: records 14-bit uncompressed.");
    }
    else if (OUTPUT_COMPRESSION_REQUESTED && !lossless_ready())
    {
        /* M50: try once per change to get the 5 MB encoder buffer */
        static int tried_format = -1;
        if (tried_format != output_format && RAW_IS_IDLE) { tried_format = output_format; lossless_m50_prealloc(); }
        if (!lossless_ready())
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Lossless needs 5 MB: restart the camera with this setting (records 14-bit now).");
    }
    else if (OUTPUT_COMPRESSION_REQUESTED && is_camera("M50", "*") && is_movie_mode() && !lossless_movie)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Movie mode: lossless records 0 frames. Use photo mode, or the TEST below.");
    }
    else if (!raw_lv_bpp_change_supported() && !BPP_BY_EDMAC && output_format != OUTPUT_14BIT_NATIVE)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "This camera records 14-bit only for now.");
    }

    switch (output_format)
    {
        case OUTPUT_14BIT_NATIVE:
            break;
        case OUTPUT_12BIT_UNCOMPRESSED:
            MENU_SET_RINFO("85%%");
            break;
        case OUTPUT_10BIT_UNCOMPRESSED:
            MENU_SET_RINFO("70%%");
            break;
        default:
            MENU_SET_RINFO("~%d%%", get_estimated_compression_ratio());
            break;
    }

    if (output_format == OUTPUT_14BIT_LOSSLESS && is_camera("M50", "*"))
    {
        MENU_SET_HELP("M50: exact 14-bit, Canon CRX lossless (~65%%). PC: contrib/m50/mlvcrx.");
    }
    else if (output_format == OUTPUT_12BIT_LOSSLESS && is_camera("M50", "*"))
    {
        MENU_SET_VALUE("12-bit lossless");
        MENU_SET_HELP("M50: exact 12-bit data (2 lowest bits dropped by the EDMAC), CRX lossless.");
    }
    else if (output_format == OUTPUT_AUTO_BIT_LOSSLESS && is_camera("M50", "*"))
    {
        MENU_SET_VALUE("Lossless compact (=12-bit)");
        MENU_SET_HELP("M50: EDMAC depth setting 0 turned out to give 12-bit samples, same as 12-bit lossless.");
    }
    else if (output_format > OUTPUT_14BIT_LOSSLESS)
    {
        MENU_SET_VALUE("%d-bit lossless", BPP_D);

        if (!raw_digital_gain_ok())
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Lossless 8...12-bit not working in video modes with increased resolution.");
        }
    }
}

static int pre_record_calc_max_frames(int slot_count)
{
    /* reserve at least 10 frames for buffering 
     * but no more than half of available RAM */
    int max_frames = MAX(slot_count / 2, slot_count - 10);

    /* if resolution is very high, reserve more, to avoid running out of steam */
    /* heuristic: reserve enough to get 500 frames with 90% of the measured write speed */
    /* but not more than half of available memory */
    int assumed_write_speed = measured_write_speed  * 1024 / 100 * 1024 * 9 / 10;
    while (max_frames > slot_count / 2 &&
        predict_frames(assumed_write_speed, slot_count - max_frames) < 500)
    {
        max_frames--;
    }

    /* if we only have to save the pre-recorded frames,
     * we can simply use the entire buffer for pre-recording
     * (one frame is required for capturing)
     */
    if (rec_trigger == REC_TRIGGER_HALFSHUTTER_PRE_ONLY)
    {
        max_frames = slot_count - 1;
    }

    ASSERT(max_frames > 0);
    return max_frames;
}

static int pre_record_calc_num_frames(int slot_count, int max_frames)
{
    int requested_seconds = pre_record;
    int requested_frames = (requested_seconds * rec_fps_x1000() + 500) / 1000;
    return COERCE(requested_frames, 1, max_frames);
}

static MENU_UPDATE_FUNC(pre_recording_update)
{
    MENU_SET_VALUE(
        pre_record ? "%d second%s" : "OFF",
        pre_record, pre_record == 1 ? "" : "s"
    );

    if (rec_trigger == REC_TRIGGER_HALFSHUTTER_PRE_ONLY && !pre_record)
    {
        MENU_SET_VALUE("1 frame");
        MENU_SET_ENABLED(1);
        MENU_SET_WARNING(MENU_WARN_INFO, "Half-shutter trigger uses pre-recording internally.");
    }

    int slot_count = valid_slot_count;
    if (slot_count)
    {
        int max_frames = pre_record_calc_max_frames(slot_count);
        int pre_frames = pre_record_calc_num_frames(slot_count, max_frames);
        if (pre_frames == max_frames)
        {
            int fps = rec_fps_x1000();
            if (fps != 0)
            {
                int total_sec = (slot_count * 1000 * 10 + fps/2) / fps;
                int pre_sec   = (pre_frames * 1000 * 10 + fps/2) / fps;
                MENU_SET_RINFO("max %d.%d", pre_sec/10, pre_sec%10);
                MENU_SET_WARNING(
                    MENU_WARN_INFO,
                    "Using %d.%ds (%d frames) out of %d.%ds (%d frames) for pre-recording.",
                    pre_sec/10, pre_sec%10, pre_frames,
                    total_sec/10, total_sec%10, slot_count
                );
            }
        }
    }
}

static MENU_UPDATE_FUNC(h264_proxy_update)
{

    if (h264_proxy_menu)
    {
        if (lv_dispsize == 5)
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not compatible with x5 zoom.");
        }

        /* fixme: duplicate code */
        int default_width  = 2080;
        int default_height = video_mode_fps <= 30 ? 2080 : 692;

        if (raw_info.width > default_width)
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not working in video modes with broken preview.");
        }

        if (raw_info.height > default_height)
        {
            MENU_SET_WARNING(MENU_WARN_ADVICE, "Framing in H.264 is not accurate in modes with higher vertical resolution.");
        }

        if (get_shooting_card()->drive_letter[0] == 'A')
        {
            MENU_SET_WARNING(MENU_WARN_ADVICE, "For best performance, record H.264 on SD. RAW is always saved on CF.");
        }
    }
}

static inline int use_h264_proxy()
{
    if (!h264_proxy_menu)
    {
        return 0;
    }

    if (lv_dispsize == 5)
    {
        return 0;
    }

    int default_width  = 2080;
    if (raw_info.width > default_width)
    {
        return 0;
    }

    /* no known contraindications */
    return 1;
}

static void * alloc_fullsize_buffer(struct memSuite * mem_suite, int fullres_buf_size)
{
    void * best_buffer = 0;
    int min_wasted_space = INT_MAX;

    if(mem_suite)
    {
        /* use all chunks larger than max_frame_size for recording */
        struct memChunk * chunk = GetFirstChunkFromSuite(mem_suite);
        while(chunk)
        {
            int size = GetSizeOfMemoryChunk(chunk);
            intptr_t ptr = (intptr_t) GetMemoryAddressOfMemoryChunk(chunk);

            /* pick the buffer with the least amount of wasted space */
            if (size >= fullres_buf_size)
            {
                int wasted = (size - fullres_buf_size - 64) % max_frame_size;
                if (wasted < min_wasted_space)
                {
                    /* found a better one */ 
                    best_buffer = (void *) ptr;
                    min_wasted_space = wasted;
                }
            }

            /* next chunk */
            chunk = GetNextMemoryChunk(mem_suite, chunk);
        }
    }

    if (best_buffer)
    {
        printf("Using double-buffering (frame size %s", format_memory_size(max_frame_size));
        printf(", wasted %s).\n", format_memory_size(min_wasted_space));
    }

    return best_buffer;
}

static REQUIRES(settings_sem)
void add_reserved_slots(void * ptr, int n)
{
    /* each group has some additional (empty) slots,
     * to be used when frames are compressed
     * (we don't know the compressed size in advance,
     * so we'll resize them on the fly) */
    for (int i = 0; i < n && total_slot_count < COUNT(slots); i++)
    {
        slots[total_slot_count].ptr = ptr;
        slots[total_slot_count].size = 0;
        slots[total_slot_count].status = SLOT_RESERVED;
        total_slot_count++;
    }
}

/* one contiguous block of memory -> frame slots */
static REQUIRES(settings_sem)
void add_mem_region(intptr_t ptr, int size, int max_frame_size)
{
    /* align pointer at 64 bytes */
    intptr_t ptr_raw = ptr;
    ptr   = (ptr + 63) & ~63;
    size -= (ptr - ptr_raw);

    /* fit as many frames as we can */
    int group_size = 0;
    while (size >= max_frame_size && total_slot_count < COUNT(slots))
    {
        slots[total_slot_count].ptr = (void*) ptr;
        slots[total_slot_count].status = SLOT_FREE;
        slots[total_slot_count].size = max_frame_size;

        /* fixme: duplicate code (shrink_slot, frame_size_uncompressed etc) */
        slots[total_slot_count].payload_size = 
            (OUTPUT_COMPRESSION) ? max_frame_size - VIDF_HDR_SIZE - 4
                                 : frame_size_uncompressed ;
        int checked_size = (slots[total_slot_count].payload_size + VIDF_HDR_SIZE + 4 + 511) & ~511;
        ASSERT(checked_size == slots[total_slot_count].size);

        ptr += max_frame_size;
        size -= max_frame_size;
        group_size += max_frame_size;
        total_slot_count++;
        valid_slot_count++;
        //printf("slot #%d: %x\n", total_slot_count, ptr);

        /* split the group at 32M-512K */
        /* (after this number, write speed decreases) */
        /* (CFDMA can write up to FFFF sectors at once) */
        /* (FFFE just in case) */
        if (group_size + max_frame_size > 0xFFFE * 512)
        {
            /* insert a small gap to split the group here */
            add_reserved_slots((void*)ptr, group_size / max_frame_size);
            ptr += 64;
            size -= 64;
            group_size = 0;
        }
    }
    
    add_reserved_slots((void*)ptr, group_size / max_frame_size);
}

static REQUIRES(settings_sem)
int add_mem_suite(struct memSuite * mem_suite, int chunk_index, int max_frame_size, int fullres_buf_size)
{
    if(mem_suite)
    {
        /* use all chunks larger than max_frame_size for recording */
        struct memChunk * chunk = GetFirstChunkFromSuite(mem_suite);
        while(chunk)
        {
            int size = GetSizeOfMemoryChunk(chunk);
            intptr_t ptr = (intptr_t) GetMemoryAddressOfMemoryChunk(chunk);

            /* already used for a full-size buffer? */
            if ((void*)ptr == fullsize_buffers[0])
            {
                ptr += fullres_buf_size;
                size -= fullres_buf_size;
                printf("%x: %s after full-res buffer.\n", ptr, format_memory_size(size));
            }

            add_mem_region(ptr, size, max_frame_size);

            /* next chunk */
            chunk = GetNextMemoryChunk(mem_suite, chunk);
        }
    }
    
    return chunk_index;
}

static REQUIRES(settings_sem)
void free_buffers()
{
    /* invalidate current buffers */
    configured_max_frame_size = 0;
    configured_fullres_buf_size = 0;
    configured_pre_recording_settings = 0;
    total_slot_count = 0;
    valid_slot_count = 0;

    /* this buffer is allocated from one of the suites -> nothing to do */
    fullsize_buffers[0] = 0;

    if (fullsize_buffers[1] && raw_info.buffer)
    {
        ASSERT(fullsize_buffers[1] == UNCACHEABLE(raw_info.buffer));
    }
    fullsize_buffers[1] = 0;

    if (shoot_mem_suite)
    {
        shoot_free_suite(shoot_mem_suite);
        shoot_mem_suite = 0;
    }
    if (srm_mem_suite)
    {
        srm_free_suite(srm_mem_suite);
        srm_mem_suite = 0;
    }
}

static REQUIRES(settings_sem)
void realloc_buffers()
{
    /* reallocate all memory from Canon */
    info_led_on();
    free_buffers();

    /* movie lossless TEST: the encoder's own buffers first (4 x 8 MB, held until a restart) */
    if (OUTPUT_COMPRESSION_REQUESTED && (is_movie_mode() ? lossless_movie : raw_info.height == 2202))
        lossless_m50_movie_prepare();

    /* allocate the entire memory, but only use large chunks */
    /* yes, this may be a bit wasteful, but at least it works */
    /* note: full memory allocation is very slow (1-2 seconds) */
    shoot_mem_suite = shoot_malloc_suite(0);
    srm_mem_suite = use_srm_memory ? srm_malloc_suite(0) : 0;
    info_led_off();

    printf("Shoot memory: %s\n", shoot_mem_suite ? format_memory_size(shoot_mem_suite->size) : "N/A");
    printf("SRM memory: %s\n", srm_mem_suite ? format_memory_size(srm_mem_suite->size) : "N/A");
}

/* internal memory management - allocate frame slots and fullsize raw buffers
 * from memory suites already allocated from Canon with realloc_buffers
 * this routine is fast and will get called every time we refresh the raw parameters */
// Returns 0 on failure.
// Returns 2 if no changes required (a form of success).
// Returns 1 for "normal" success.
//
// SJE no current code checks the return status.
// We do check valid_slot_count and total_slot_count, globals updated by this function.
static REQUIRES(settings_sem)
int setup_buffers()
{
    /* allocate memory for double buffering */
    /* (we need a single large contiguous chunk) */

    /* the EDMAC on old models might copy a little more,
     * depending on how the EDMAC size was interpreted back then
     * todo: double-check (for now, allocate a bit more, just in case)
     */
    int fullres_buf_size = raw_info.width * (raw_info.height + 2) * BPP_SRC/8;

    int pre_recording_settings = pre_record | (rec_trigger << 8);

    if (configured_max_frame_size == max_frame_size &&
        configured_fullres_buf_size == fullres_buf_size &&
        configured_pre_recording_settings == pre_recording_settings)
    {
        /* current configuration still valid, nothing to do */
        return 2;
    }

    // We expect these to get incremented when we add memory suites.
    // See code in add_mem_suite() and add_reserved_slots()
    total_slot_count = 0;
    valid_slot_count = 0;

    static int said_no_suites = 0;
    if (!shoot_mem_suite && !srm_mem_suite)
    {
        /* normal while idle (memory is only taken at REC): every console line is a card write,
         * so say it once until memory shows up again */
        if (!said_no_suites++) printf("No memory suites.\n");
        return 0;
    }
    said_no_suites = 0;

    printf("Setting up buffers (frame size %s, ", format_memory_size(max_frame_size));
    printf("fullres size %s)\n", format_memory_size(fullres_buf_size));

    /* discard old full-size buffers */
    fullsize_buffers[0] = fullsize_buffers[1] = 0;

    if (fullres_buf_size > 20 * 1024 * 1024 - 1024 && !OUTPUT_COMPRESSION)
    {
        /* large buffers? assume single-buffering is safe for uncompressed output */
        printf("Using single buffering (check with Show EDMAC).\n");
        fullsize_buffers[0] = UNCACHEABLE(raw_info.buffer);
    }

    if (!fullsize_buffers[0] && !raw_lv_redirect_supported())
    {
        /* LV RAW output can't be redirected here (M50): both buffers must be Canon's */
        printf("No LV RAW redirect: single buffering.\n");
        fullsize_buffers[0] = UNCACHEABLE(raw_info.buffer);
    }

    /* allocate a full-size buffer, if we haven't one already */
    if (!fullsize_buffers[0])
    {
        printf("Trying double buffering (shoot, full size %s)...\n", format_memory_size(fullres_buf_size));
        fullsize_buffers[0] = alloc_fullsize_buffer(shoot_mem_suite, fullres_buf_size);
    }
    if (!fullsize_buffers[0])
    {
        printf("Trying double buffering (SRM)...\n");
        fullsize_buffers[0] = alloc_fullsize_buffer(srm_mem_suite, fullres_buf_size);
    }
    if (!fullsize_buffers[0])
    {
        /* still unsuccessful? */
        printf("Falling back to single buffering (check with Show EDMAC).\n");
        fullsize_buffers[0] = UNCACHEABLE(raw_info.buffer);
    }

    /* reuse Canon's buffer */
    fullsize_buffers[1] = UNCACHEABLE(raw_info.buffer);

    /* anything wrong? */
    if(fullsize_buffers[0] == 0 || fullsize_buffers[1] == 0)
    {
        /* buffers will be freed by caller in the cleanup section */
        printf("Could not allocate full-size buffers.\n");
        return 0;
    }

    /* allocate frame slots from the two memory suites */
    int chunk_index = 0;
    chunk_index = add_mem_suite(shoot_mem_suite, chunk_index, max_frame_size, fullres_buf_size);
    printf("%d slots from shoot_malloc.\n", valid_slot_count);
    chunk_index = add_mem_suite(srm_mem_suite, chunk_index, max_frame_size, fullres_buf_size);

    /* M50 photo LV, lossless: ALGSMGR's two unused output rings hold more frames, so a longer card
     * pause does not stop the take (raw_tests/crxrec8, 9, 11). */
    if (OUTPUT_COMPRESSION && PHOTO_LV_LAZY_ALLOC && shoot_mem_suite)
    {
        uint32_t ex_addr[2]; int ex_size[2];
        int ex_n = lossless_m50_extra_regions(res_x, res_y, ex_addr, ex_size);
        int ex_slots = valid_slot_count;
        for (int r = 0; r < ex_n; r++)
        {
            int overlap = 0;
            struct memChunk * chunk = GetFirstChunkFromSuite(shoot_mem_suite);
            while (chunk)
            {
                uint32_t c0 = (uint32_t) GetMemoryAddressOfMemoryChunk(chunk) & 0x3FFFFFFF;
                uint32_t c1 = c0 + GetSizeOfMemoryChunk(chunk);
                uint32_t e0 = ex_addr[r] & 0x3FFFFFFF;
                uint32_t e1 = e0 + ex_size[r];
                if (c0 < e1 && e0 < c1) overlap = 1;
                chunk = GetNextMemoryChunk(shoot_mem_suite, chunk);
            }
            if (overlap)
            {
                printf("CRX extra buffer %x overlaps the shoot memory, not used.\n", ex_addr[r]);
                continue;
            }
            add_mem_region((intptr_t) ex_addr[r], ex_size[r], max_frame_size);
        }
        printf("%d extra slots from the encoder buffers.\n", valid_slot_count - ex_slots);
    }

    if (0)
    {
        /* keeping SRM allocated will block the half-shutter
         * and may show BUSY on the screen. */
        /* assuming no other task will allocate during recording, 
         * this intentional use-after-free should be fine */
        srm_free_suite(srm_mem_suite);
        srm_mem_suite = 0;
    }

    printf("Allocated %d slots.\n", valid_slot_count);
    last_buffer_bytes = valid_slot_count * max_frame_size;     /* for the panel's take estimate */
    last_buffer_slots = valid_slot_count;

    /* we need at least 2 slots */
    if (valid_slot_count < 2)
    {
        return 0;
    }

    /* note: rec_trigger is implemented via pre_recording
     * even if pre_record is turned off, we still reuse its state machine
     * for the rec_trigger feature - with an empty pre-recording buffer
     */
    if (pre_record || rec_trigger)
    {
        /* how much should we pre-record? */
        int max_frames = pre_record_calc_max_frames(valid_slot_count);
        pre_record_num_frames = pre_record_calc_num_frames(valid_slot_count, max_frames);
        printf("Pre-rec: %d frames (max %d)\n", pre_record_num_frames, max_frames);
    }

    configured_max_frame_size = max_frame_size;
    configured_fullres_buf_size = fullres_buf_size;
    configured_pre_recording_settings = pre_recording_settings;
    return 1;
}

#define BUFFER_DISPLAY_X 30
#define BUFFER_DISPLAY_Y 50

static void show_buffer_status()
{
    if (!liveview_display_idle()) return;
    
    if (show_graph == 1)
    {
        int y = BUFFER_DISPLAY_Y + 50;
        uint32_t chunk_start = (uint32_t) slots[0].ptr;

        for (int i = 0; i < total_slot_count; i++)
        {
            if (i > 0 && slots[i].ptr != slots[i-1].ptr + slots[i-1].size)
            {
                /* new chunk */
                chunk_start = (uint32_t) slots[i].ptr;
                y += 10;
                if (y > 400) return;
            }

            int color = slots[i].status == SLOT_FREE      ? COLOR_GRAY(10) :
                        slots[i].is_meta                  ? COLOR_BLUE :
                        slots[i].status == SLOT_WRITING   ? COLOR_GREEN1 :
                        slots[i].status == SLOT_FULL      ? COLOR_LIGHT_BLUE :
                        slots[i].status == SLOT_RESERVED  ? COLOR_GRAY(50) :
                        slots[i].status == SLOT_LOCKED    ? COLOR_YELLOW :
                                                            COLOR_RED ;

            uint32_t x1 = (uint32_t) slots[i].ptr - chunk_start;
            uint32_t x2 = x1 + slots[i].size;
            x1 = 650 * (x1/1024) / (32*1024) + BUFFER_DISPLAY_X;
            x2 = 650 * (x2/1024) / (32*1024) + BUFFER_DISPLAY_X;
            x1 = COERCE(x1, 0, 720);
            x2 = COERCE(x2, 0, 720);

            for (uint32_t x = x1; x < x2; x++)
            {
                draw_line(x, y, x, y+7, color);
            }
            draw_line(x1, y, x1, y+7, COLOR_BLACK);
            draw_line(x2, y, x2, y+7, COLOR_BLACK);
        }
    }
    else
    {
        int free = count_free_slots();
        int x = frame_count % 720;
        int ymin = 120;
        int ymax = 400;
        int y = ymin + free * (ymax - ymin) / valid_slot_count;
        fill_circle(x, y, 3, COLOR_BLACK);
        static int prev_x = 0;
        static int prev_y = 0;
        if (prev_x && prev_y && prev_x < x)
        {
            draw_line(prev_x, prev_y, x, y, COLOR_BLACK);
        }
        prev_x = x;
        prev_y = y;
        bmp_draw_rect(COLOR_BLACK, 0, ymin, 720, ymax-ymin);

        /* absolute estimation of number of frames, with current write speed */
        int xp = predict_frames(
            measured_write_speed * 1024 / 100 * 1024,
            valid_slot_count
        ) % 720;
        draw_line(xp, ymax, xp, ymin, COLOR_RED);

        /* relative estimation, from now on*/
        int xr = predict_frames(
            measured_write_speed * 1024 / 100 * 1024,
            free
        ) % 720;

        draw_line(x, y, x+xr, ymin, COLOR_YELLOW);
    }
}

static REQUIRES(LiveViewTask)
void panning_update()
{
    if (!FRAMING_PANNING) return;

    int sx = raw_info.active_area.x1 + (max_res_x - res_x) / 2;
    int sy = raw_info.active_area.y1 + (max_res_y - res_y) / 2;

    frame_offset_x = COERCE(
        frame_offset_x + frame_offset_delta_x, 
        raw_info.active_area.x1 - sx,
        raw_info.active_area.x1 + max_res_x - res_x - sx
    );
    
    frame_offset_y = COERCE(
        frame_offset_y + frame_offset_delta_y, 
        raw_info.active_area.y1 - sy,
        raw_info.active_area.y1 + max_res_y - res_y - sy
    );

    update_cropping_offsets();
}

static REQUIRES(ShootTask) EXCLUDES(settings_sem)
void raw_video_enable()
{
    take_semaphore(settings_sem, 0);

    /* toggle the lv_save_raw flag from raw.c */
    raw_lv_request();
    
    msleep(50);

    give_semaphore(settings_sem);
}

static REQUIRES(ShootTask) EXCLUDES(settings_sem)
void raw_video_disable()
{
    take_semaphore(settings_sem, 0);
    restore_bit_depth();
    raw_lv_release();
    give_semaphore(settings_sem);
}

static REQUIRES(ShootTask)
void raw_lv_request_update()
{
    static int raw_lv_requested = 0;

    if (raw_video_enabled && lv && RAW_LV_MODE_OK)
    {
        if (!raw_lv_requested)
        {
            raw_video_enable();
            raw_lv_requested = 1;
        }
    }
    else if (RAW_IS_IDLE)
    {
        if (raw_lv_requested)
        {
            raw_video_disable();
            raw_lv_requested = 0;
        }
    }
}

/* returns color */
static int update_status(char * buffer, int buffer_size)
{
    /* Calculate the stats */
    int fps = rec_fps_x1000();  /* FPS x1000 */
    int p = pre_recorded_frames();      /* pre-recorded frames */

    if (fps == 0)
    {
        return COLOR_DARK_RED;
    }

    int r = (frame_count - 1 - p);      /* recorded frames */
    int t = (r * 1000) / fps;           /* recorded time - truncated */

    /* estimate how many number of frames we can record from now on */
    int predicted_frames_left = predict_frames(
        measured_write_speed * 1024 / 105 * 1024,
        count_free_slots()
    );

    /* estimate time left */
    int time_left = predicted_frames_left * 1000 / fps;

    /* string length */
    int len = 0;

    if (!buffer_full) 
    {
        /* time display while recording */
        len = snprintf(buffer, buffer_size, "%02d:%02d", t/60, t%60);

        /* special display for pre-recording */
        if (raw_recording_state == RAW_PRE_RECORDING)
        {
            /* display as recorded + pre-recorded (optionally with frames) */
            /* sequence at 7.4 fps: 0.0, 0.1 ... 0.7, 1.0, 1.1 ... 1.6, 2.0, 2.1 ... 2.7, 3.0 ... */
            /* (full seconds considered at 0, 8, 15, 23, 30, 37, 45, 52, 60, 67, 74...) */
            int P = (p * 1000) / fps;
            int R = (r * 1000) / fps;
            int rm = R / 60;
            int rs = R % 60;
            int rf = r - ((rs + rm * 60) * fps + 999) / 1000;
            int ps = P % 60;
            int pf = p - (ps * fps + 999) / 1000;

            /* show decimals? */
            /* recorded time: only for very short times (otherwise it's visual clutter) */
            /* pre-recorded: only when buffer is limited by available memory */
            int rd = rf && R < 5;
            int pd = pf && pre_recording_buffer_full();

            /* build the string */
            len = 0;
            if (1)  len += snprintf(buffer + len, buffer_size - len, "%02d:%02d", rm, rs);
            if (rd) len += snprintf(buffer + len, buffer_size - len, ".%df", rf);
            if (1)  len += snprintf(buffer + len, buffer_size - len, " + %02d", ps);
            if (pd) len += snprintf(buffer + len, buffer_size - len, ".%df", pf);

            /* display in blue */
            return COLOR_BLUE;
        }
        else if (predicted_frames_left > 10000)
        {
            /* assume continuous recording */
            return COLOR_GREEN1;
        }
        else if (RAW_IS_RECORDING)
        {
            if (time_left < 100)
            {
                len += snprintf(buffer + len, buffer_size - len, " ~ %02d", time_left);
            }

            /* warning - recording not continuous */
            return (time_left < 10) ? COLOR_DARK_RED : COLOR_ORANGE;
        }
        else
        {
            /* preparing, finishing */
            return COLOR_YELLOW;
        }
    } 
    else 
    {
        /* recording stopped - show number of frames */ 
        len = snprintf(buffer, buffer_size, "%d frames", frame_count - 1);
        return COLOR_DARK_RED;
    }
}

/* Display recording status in top info bar */
static LVINFO_UPDATE_FUNC(recording_status)
{
    static int aux = 0;
    static int prev_color = 0;
    if (!should_run_polling_action(800, &aux))
    {
        /* don't update much more often than 1 second */
        item->color_bg = prev_color;
        return;
    }

    LVINFO_BUFFER(24);
    
    if ((indicator_display != INDICATOR_IN_LVINFO) || RAW_IS_IDLE) return;
    if (!measured_write_speed) return;

    prev_color = item->color_bg = update_status(buffer, sizeof(buffer));
}

/* Display the 'Recording...' icon and status */
static REQUIRES(ShootTask)
void show_recording_status()
{
    static int auxrec = INT_MIN;
    int redraw_interval = (show_graph == 2) ? 50 : 1000;
    if (!should_run_polling_action(redraw_interval, &auxrec))
    {
        /* don't update very often */
        return;
    }

    /* update average write speed */
    int speed[CARD_COUNT] = {0};
    int idle_percent[CARD_COUNT] = {0};
    int num_tasks = (card_spanning) ? CARD_COUNT : 1;
    if (RAW_IS_RECORDING && !buffer_full)
    {
        measured_write_speed = 0;
        for (int i = 0; i < num_tasks; ++i)
        {
            if (writing_time[i])
            {
                speed[i] += written_total[i] * 100 / 1024 / writing_time[i]; // KiB and msec -> MiB/s x100
                idle_percent[i] = idle_time[i] * 100 / (writing_time[i] + idle_time[i]);
                measured_write_speeds[i] = speed[i];
                measured_write_speed += measured_write_speeds[i];
                speed[i] /= 10;
            }
        }
    }

    /* Determine if we should redraw */
    if (!RAW_IS_IDLE && liveview_display_idle())
    {
        switch (indicator_display)
        {
            case INDICATOR_IN_LVINFO:
                /* If displaying in the info bar, force a refresh */
                lens_display_set_dirty();
                break;

            case INDICATOR_RAW_BUFFER:
                show_buffer_status();
                /* fall-through */
                break;

            case INDICATOR_ON_SCREEN:
            {
                /* Position the Recording Icon */
                int rl_x = 500;
                int rl_y = 40;
                int rl_icon_width=0;

                /* Use the same status as the LVInfo indicator */
                char status[16];
                int rl_color = update_status(status, sizeof(status));
                int len = strlen(status);
                snprintf(status + len, sizeof(status) - len, "               ");

                /* Draw the movie camera icon */
                rl_icon_width = bfnt_draw_char(
                    ICON_ML_MOVIE,
                    rl_x, rl_y,
                    rl_color, NO_BG_ERASE
                );

                /* Display the Status */
                bmp_printf(
                    FONT(FONT_MED, COLOR_WHITE, COLOR_BG_DARK),
                    rl_x+rl_icon_width+5, rl_y+5,
                    status
                );

                /* Additional info over the LVInfo indicator */
                /* (recording speed etc) */
                for (int i = 0; i < num_tasks; ++i)
                {
                    if (writing_time[i])
                    {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "%d.%01dMB/s", speed[i]/10, speed[i]%10);
                        if (idle_time[i])
                        {
                            if (idle_percent[i])
                            {
                                STR_APPEND(msg, ", %d%% idle", idle_percent[i]);
                            }
                            else
                            {
                                STR_APPEND(msg,", %dms idle", idle_time[i]);
                            }
                        }
                        bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BG_DARK),
                                   rl_x + rl_icon_width + 5,
                                   rl_y + 5 + font_med.height + font_small.height * i,
                                   "%s  ", msg);
                    }
                }
            }
        }
    }
}

static REQUIRES(ShootTask) EXCLUDES(settings_sem)
unsigned int raw_rec_polling_cbr(unsigned int unused)
{
    if (!compress_mq) return 0;

    raw_lv_request_update();

    /* auto-disable raw video in photo mode or outside LiveView */
    int raw_video_active = raw_video_enabled && lv && RAW_LV_MODE_OK;

    /* when Canon state changes, their memory layout may change too
     * reallocate the memory when this happens */
    static int prev_state = -1;
    static int realloc = 0;

    /* buffers were freed at the end of a recording: get them back */
    if (realloc_after_recording)
    {
        realloc_after_recording = 0;
        realloc = 1;
    }
    int current_state =
        (raw_video_active   ? 1 : 0) |      /* force realloc when re-enabling */
        (RECORDING_H264     ? 2 : 0) ;      /* this one can be tricky */
      //(lv_dispsize == 1   ? 4 : 0) ;      /* needed? */

    /* changing video mode or picture quality
     * may also require reallocation
     * squeeze everything here (a bit hackish) */
    current_state ^= (pic_quality << 4);
    current_state ^= (video_mode_resolution << 8);
    current_state ^= (video_mode_fps << 16);
    current_state ^= (video_mode_crop << 24);

    if (current_state != prev_state)
    {
        realloc = 1;
    }
    prev_state = current_state;

    /* caveat: we may get out of LiveView before recording fully stops
     * don't free the resources if the raw video task is still active */
    /* photo mode LV: memory is requested by the rec task only */
    if (PHOTO_LV_LAZY_ALLOC && photo_lv_alloc && !shoot_mem_suite && !srm_mem_suite)
    {
        realloc = 1;
    }

    if ((!raw_video_active || (PHOTO_LV_LAZY_ALLOC && !photo_lv_alloc)) && RAW_IS_IDLE)
    {
        /* raw video turned off? free any resources we might have got */
        if (shoot_mem_suite || srm_mem_suite)
        {
            gui_uilock(UILOCK_EVERYTHING);
            take_semaphore(settings_sem, 0);
            free_buffers();
            give_semaphore(settings_sem);
            gui_uilock(UILOCK_NONE);
        }
        return 0;
    }

    /* reallocate buffers if needed (only if not recording) */
    if (realloc && (RAW_IS_IDLE || RAW_IS_PREPARING) && gui_state == GUISTATE_IDLE)
    {
        gui_uilock(UILOCK_EVERYTHING);
        take_semaphore(settings_sem, 0);
        realloc_buffers();
        realloc = 0;
        give_semaphore(settings_sem);
        gui_uilock(UILOCK_NONE);
    }

    /* update settings when changing video modes (outside menu) */
    if (RAW_IS_IDLE && !gui_menu_shown())
    {
        refresh_raw_settings(0);
    }
    
    /* update status messages */
    show_recording_status();

    return 0;
}

static void unhack_liveview_vsync(int unused);

static REQUIRES(LiveViewTask)
void FAST hack_liveview_vsync()
{
    if (cam_5d2 || cam_50d)
    {
        /* try to fix pink preview in zoom mode (5D2/50D) */
        if (lv_dispsize > 1 && !get_halfshutter_pressed())
        {
            if (RAW_IS_IDLE)
            {
                /**
                 * This register seems to be raw type on digic 4; digic 5 has it at c0f37014
                 * - default is 5 on 5D2 with lv_save_raw, 0xB without, 4 is lv_af_raw
                 * - don't record this: you will have lots of bad pixels (no big deal if you can remove them)
                 * - don't record lv_af_raw: you will have random colored dots that contain focus info; their position is not fixed, so you can't remove them
                 * - use half-shutter heuristic for clean silent pics
                 * 
                 * Reason for overriding here:
                 * - if you use lv_af_raw, you can no longer restore it when you start recording.
                 * - if you override here, image quality is restored as soon as you stop overriding
                 * - but pink preview is also restored, you can't have both
                 */
                
                *(volatile uint32_t*)0xc0f08114 = 0;
            }
            else
            {
                /**
                 * While recording, we will have pink image
                 * Make it grayscale and bring the shadows down a bit
                 * (these registers will only touch the preview, not the recorded image)
                 */
                *(volatile uint32_t*)0xc0f0f070 = 0x01000100;
                //~ *(volatile uint32_t*)0xc0f0e094 = 0;
                *(volatile uint32_t*)0xc0f0f1c4 = 0xFFFFFFFF;
            }
        }
    }
    
    if (!PREVIEW_HACKED) return;
    
    if (RAW_IS_RECORDING && frame_count == 0)
    {
        for (int channel = 0; channel < 32; channel++)
        {
            /* silence out the EDMACs used for HD and LV buffers */
            int pitch = edmac_get_length(channel) & 0xFFFF;
            if (pitch == vram_lv.pitch || pitch == vram_hd.pitch)
            {
                uint32_t reg = edmac_get_base(channel);
                //printf("Hack %d %x %dx%d\n", channel, reg, shamem_read(reg + 0x10) & 0xFFFF, shamem_read(reg + 0x10) >> 16);
                *(volatile uint32_t *)(reg + 0x10) = shamem_read(reg + 0x10) & 0xFFFF;
            }
        }
    }

    /* note: we are pausing and resuming LiveView at the end anyway
     * so undoing this hack is no longer needed */
}

static REQUIRES(RawRecTask)
void hack_liveview(int unhack)
{
    if (small_hacks)
    {
        /* disable canon graphics (gains a little speed) */
        static int canon_gui_was_enabled;
        if (!unhack)
        {
            canon_gui_was_enabled = !canon_gui_front_buffer_disabled();
            canon_gui_disable_front_buffer();
        }
        else if (canon_gui_was_enabled)
        {
            canon_gui_enable_front_buffer(0);
            canon_gui_was_enabled = 0;
        }

        /* disable auto exposure and auto white balance */
        call("aewb_enableaewb", unhack ? 1 : 0);  /* for new cameras */
        call("lv_ae",           unhack ? 1 : 0);  /* for old cameras */
        call("lv_wb",           unhack ? 1 : 0);
        
        /* change dialog refresh timer from 50ms to 8192ms */
        uint32_t dialog_refresh_timer_addr = /* in StartDialogRefreshTimer */
            cam_50d ? 0xffa84e00 :
            cam_5d2 ? 0xffaac640 :
            cam_5d3_113 ? 0xff4acda4 :
            cam_5d3_123 ? 0xFF4B7648 :
            cam_550d ? 0xFF2FE5E4 :
            cam_600d ? 0xFF37AA18 :
            cam_650d ? 0xFF527E38 :
            cam_6d   ? 0xFF52C684 :
            cam_eos_m ? 0xFF539C1C :
            cam_700d ? 0xFF52BB60 :
            cam_70d ? 0xff558ff0 :
            cam_7d  ? 0xFF345788 :
            cam_60d ? 0xff36fa3c :
            cam_100d ? 0xFF542580 :
            cam_500d ? 0xFF2ABEF8 :
            cam_1100d ? 0xFF373384 :
            /* ... */
            0;
        uint32_t dialog_refresh_timer_orig_instr = 0xe3a00032; /* mov r0, #50 */
        uint32_t dialog_refresh_timer_new_instr  = 0xe3a00a02; /* change to mov r0, #8192 */

        if (dialog_refresh_timer_addr)
        {
            if (!unhack) /* hack */
            {
                struct patch patch =
                {
                    .addr = (uint8_t *)dialog_refresh_timer_addr,
                    .old_value = dialog_refresh_timer_orig_instr,
                    .new_value = dialog_refresh_timer_new_instr,
                    .size = 4,
                    .description = "raw_rec: slow down Canon dialog refresh timer",
                    .is_instruction = 1
                };
                int err = apply_patches(&patch, 1);
                
                if (err)
                {
                    NotifyBox(1000, "Hack error at %x:\nexpected %x, got %x", dialog_refresh_timer_addr, dialog_refresh_timer_orig_instr, *(volatile uint32_t*)dialog_refresh_timer_addr);
                    beep_custom(1000, 2000, 1);
                }
            }
            else /* unhack */
            {
                unpatch_memory(dialog_refresh_timer_addr);
            }
        }
    }
}

static REQUIRES(LiveViewTask) FAST
int choose_next_capture_slot()
{
    /* keep on rolling? */
    /* O(1) */
    if (
        capture_slot >= 0 && 
        capture_slot + 1 < total_slot_count && 
        slots[capture_slot + 1].ptr == slots[capture_slot].ptr + slots[capture_slot].size && 
        slots[capture_slot + 1].status == SLOT_FREE &&
        !force_new_buffer
       )
        return capture_slot + 1;

    /* choose a new buffer? */
    /* choose the largest contiguous free section */
    /* O(n), n = total_slot_count */
    int len = 0;
    void* prev_ptr = PTR_INVALID;
    int prev_size = 0;
    int best_len = 0;
    int best_index = -1;
    for (int i = 0; i < total_slot_count; i++)
    {
        if (slots[i].status == SLOT_FREE)
        {
            if (slots[i].ptr == prev_ptr + prev_size)
            {
                len++;
                prev_ptr = slots[i].ptr;
                prev_size = slots[i].size;
                if (len > best_len)
                {
                    best_len = len;
                    best_index = i - len + 1;
                }
            }
            else
            {
                len = 1;
                prev_ptr = slots[i].ptr;
                prev_size = slots[i].size;
                if (len > best_len)
                {
                    best_len = len;
                    best_index = i;
                }
            }
        }
        else
        {
            len = 0;
            prev_ptr = PTR_INVALID;
        }
    }

    /* fixme: */
    /* avoid 32MB writes, they are slower (they require two DMA calls) */
    /* go back a few K and the speed is restored */
    //~ best_len = MIN(best_len, (32*1024*1024 - 8192) / max_frame_size);
    
    force_new_buffer = 0;

    return best_index;
}

static NO_THREAD_SAFETY_ANALYSIS    /* fixme */
void shrink_slot(int slot_index, int new_frame_size)
{
    uint32_t old_int = cli();

    int i = slot_index;
    if (i < 0)
        return;

    /* round to 512 multiples for file write speed - see frame_size_padded */
    int new_size = (VIDF_HDR_SIZE + new_frame_size + 4 + 511) & ~511;
    int old_size = slots[i].size;
    int dif_size = old_size - new_size;
    ASSERT(dif_size >= 0);

    //printf("Shrink slot %d from %d to %d.\n", i, old_size, new_size);
    
    if (dif_size ==  0)
    {
        /* nothing to do */
        sei(old_int);
        return;
    }

    slots[i].size = new_size;
    slots[i].payload_size = new_frame_size;
    ((mlv_vidf_hdr_t*)slots[i].ptr)->blockSize
        = slots[i].size;

    int linked =
        (i+1 < total_slot_count) &&
        (slots[i+1].status == SLOT_FREE || slots[i+1].status == SLOT_RESERVED) &&
        (slots[i+1].ptr == slots[i].ptr + old_size);

    if (linked)
    {
        /* adjust the next slot from the same chunk (increase its size) */
        slots[i+1].ptr  -= dif_size;
        slots[i+1].size += dif_size;
        
        /* if it's big enough, mark it as available */
        if (slots[i+1].size >= max_frame_size)
        {
            if (slots[i+1].status == SLOT_RESERVED)
            {
                //printf("Slot %d becomes available (%d >= %d).\n", i, slots[i+1].size, max_frame_size);
                slots[i+1].status = SLOT_FREE;
                valid_slot_count++;
            }
            else
            {
                /* existing free slots will get shifted, without changing their size */
                ASSERT(slots[i+1].size - dif_size == max_frame_size);
                ASSERT(slots[i+1].status == SLOT_FREE);
            }
            shrink_slot(i+1, max_frame_size - VIDF_HDR_SIZE - 4);
            ASSERT(slots[i+1].size == max_frame_size);
        }
    }

    sei(old_int);
}

static NO_THREAD_SAFETY_ANALYSIS    /* fixme */
void free_slot(int slot_index)
{
    /* this is called from both vsync and raw_rec_task */
    uint32_t old_int = cli();

    int i = slot_index;

    slots[i].status = SLOT_RESERVED;
    valid_slot_count--;

    if (slots[i].size == max_frame_size)
    {
        slots[i].status = SLOT_FREE;
        valid_slot_count++;
        sei(old_int);
        return;
    }

    ASSERT(slots[i].size < max_frame_size);

    /* re-allocate all reserved slots from this chunk to full frames */
    /* the remaining reserved slots will be moved at the end */

    /* find first slot from this chunk */
    while ((i-1 >= 0) &&
           (slots[i-1].status == SLOT_FREE || slots[i-1].status == SLOT_RESERVED) &&
           (slots[i].ptr == slots[i-1].ptr + slots[i-1].size))
    {
        i--;
    }
    int start = i;

    /* find last slot from this chunk */
    i = slot_index;
    while ((i+1 < total_slot_count) &&
           (slots[i+1].status == SLOT_FREE || slots[i+1].status == SLOT_RESERVED) &&
           (slots[i+1].ptr == slots[i].ptr + slots[i].size))
    {
        i++;
    }
    int end = i;

    //printf("Reallocating slots %d...%d.\n", start, end);
    void * start_ptr = slots[start].ptr;
    void * end_ptr = slots[end].ptr + slots[end].size;
    void * ptr = start_ptr;
    for (i = start; i <= end; i++)
    {
        slots[i].ptr = ptr;
        
        if (slots[i].status == SLOT_FREE)
        {
            valid_slot_count--;
        }

        if (ptr + max_frame_size <= end_ptr)
        {
            slots[i].status = SLOT_FREE;
            slots[i].size = max_frame_size;
            valid_slot_count++;
        }
        else
        {
            /* first reserved slot will have non-zero size */
            /* all others 0 */
            slots[i].status = SLOT_RESERVED;
            slots[i].size = end_ptr - ptr;
            ASSERT(slots[i].size < max_frame_size);
        }
        ptr += slots[i].size;
    }

    sei(old_int);
}

static REQUIRES(LiveViewTask)
void FAST pre_record_discard_frame()
{
    /* discard old frames */
    /* also adjust frame_count so all frames start from 1,
     * just like the rest of the code assumes */

    for (int i = 0; i < total_slot_count; i++)
    {
        /* at the moment of this call, there should be no slots in progress */
        ASSERT(slots[i].status != SLOT_CAPTURING);

        /* first frame is "pre_record_first_frame" */
        if (slots[i].status == SLOT_FULL)
        {
            if (slots[i].frame_number == pre_record_first_frame)
            {
                free_slot(i);
                frame_count--;
            }
            else if (slots[i].frame_number > pre_record_first_frame)
            {
                slots[i].frame_number--;
                ((mlv_vidf_hdr_t*)slots[i].ptr)->frameNumber
                    = slots[i].frame_number - 1;
            }
        }
    }
}

static REQUIRES(LiveViewTask)
void FAST pre_record_queue_frames()
{
    /* queue all captured frames for writing */
    /* (they are numbered from 1 to frame_count-1; frame 0 is skipped) */
    /* they are not ordered, which complicates things a bit */
    printf("Pre-rec: queueing frames %d to %d.\n", pre_record_first_frame, frame_count-1);

    int i = 0;
    for (int current_frame = pre_record_first_frame; current_frame < frame_count; current_frame++)
    {
        /* consecutive frames tend to be grouped, 
         * so this loop will not run every time */
        while (slots[i].status != SLOT_FULL || slots[i].frame_number != current_frame)
        {
            INC_MOD(i, total_slot_count);
        }
        
        writing_queue[writing_queue_tail] = i;
        INC_MOD(writing_queue_tail, COUNT(writing_queue));
        INC_MOD(i, total_slot_count);
    }
}

static REQUIRES(LiveViewTask)
void pre_record_discard_frame_if_no_free_slots()
{
    for (int i = 0; i < total_slot_count; i++)
    {
        if (slots[i].status == SLOT_FREE)
        {
            return;
        }
    }

    pre_record_discard_frame();
}

static REQUIRES(LiveViewTask)
void FAST pre_record_vsync_step()
{
    if (raw_recording_state == RAW_RECORDING)
    {
        if (!pre_record_triggered)
        {
            /* return to pre-recording state */
            pre_record_first_frame = frame_count;
            raw_recording_state = RAW_PRE_RECORDING;
            printf("Pre-rec: back to pre-recording (frame %d).\n", pre_record_first_frame);
            /* fall through the next block */
        }
    }

    if (raw_recording_state == RAW_PRE_RECORDING)
    {
        ASSERT(pre_record_num_frames);

        if (!pre_record_first_frame)
        {
            /* start pre-recording (first attempt) */
            pre_record_first_frame = frame_count;
            printf("Pre-rec: starting from frame %d.\n", pre_record_first_frame);
        }

        if (pre_record_triggered)
        {
            /* make sure we have a free slot, no matter what */
            pre_record_discard_frame_if_no_free_slots();

            pre_record_queue_frames();
    
            if (rec_trigger != REC_TRIGGER_HALFSHUTTER_PRE_ONLY)
            {
                /* done, from now on we can just record normally */
                raw_recording_state = RAW_RECORDING;
            }
            else
            {
                /* do not resume recording; just start a new pre-recording "session" */
                /* trick to allow reusing all frames for pre-recording */
                pre_record_triggered = 0;
                pre_record_first_frame = frame_count;
            }
        }
        else if (pre_recording_buffer_full())
        {
            pre_record_discard_frame();
        }
    }
}

#define FRAME_SENTINEL 0xA5A5A5A5 /* for double-checking EDMAC operations */

static REQUIRES(LiveViewTask)
void frame_add_checks(int slot_index)
{
    ASSERT(slots[slot_index].ptr);
    void* ptr = slots[slot_index].ptr + VIDF_HDR_SIZE;
    uint32_t edmac_size = (slots[slot_index].payload_size + 3) & ~3;
    uint32_t* frame_end = ptr + edmac_size - 4;
    uint32_t* after_frame = ptr + edmac_size;
    uint32_t* last_valid = slots[slot_index].ptr + slots[slot_index].size - 4;
    ASSERT(after_frame <= last_valid);
    *(volatile uint32_t*) frame_end = FRAME_SENTINEL; /* this will be overwritten by EDMAC */
    *(volatile uint32_t*) after_frame = FRAME_SENTINEL; /* this shalt not be overwritten */
}

static void frame_fake_edmac_check(int slot_index)
{
    ASSERT(slots[slot_index].ptr);
    void* ptr = slots[slot_index].ptr + VIDF_HDR_SIZE;
    uint32_t edmac_size = (slots[slot_index].payload_size + 3) & ~3;
    uint32_t* after_frame = ptr + edmac_size;
    *(volatile uint32_t*) after_frame = FRAME_SENTINEL;
}

// Returns:
// 1 for success.
// 0 for incomplete.
// -1 for data corruption detected.
static REQUIRES(RawRecTask)
int get_frame_save_status(int slot_index)
{
    ASSERT(slots[slot_index].ptr);
    void* ptr = slots[slot_index].ptr + VIDF_HDR_SIZE;
    uint32_t edmac_size = (slots[slot_index].payload_size + 3) & ~3;
    uint32_t* frame_end = ptr + edmac_size - 4;
    uint32_t* after_frame = ptr + edmac_size;
    if (*(volatile uint32_t*) after_frame != FRAME_SENTINEL)
    {
        /* EDMAC overflow */
        return -1;
    }
    
    if (*(volatile uint32_t*) frame_end == FRAME_SENTINEL)
    {
        /* frame not yet complete */
        return 0;
    }
    
    /* looks alright */
    return 1;
}

/* log EDMAC state every X microseconds */
static const int LOG_INTERVAL = 500;

static uint32_t edmac_start_clock = 0;

/* from edmac-memcpy.c */
extern uint32_t edmac_read_chan;
extern uint32_t raw_write_chan;

static uint32_t edmac_read_base;
static uint32_t edmac_wraw_base;
static uint32_t edmac_frame_duration;

static volatile uint32_t edmac_spy_active = 0;

static void FAST edmac_spy_poll(int last_expiry, void* unused)
{
    if (!edmac_spy_active)
    {
        /* finished */
        return;
    }

    /* schedule next call */
    SetHPTimerNextTick(last_expiry, LOG_INTERVAL, edmac_spy_poll, edmac_spy_poll, 0);

    /* this routine requires LCLK enabled */
    // SJE FIXME this MMIO seems the same on 200D and old cams,
    // but it should still be turned into a named constant or something.
    // See usage near string "hSemSio[channel]" by both 200D and 5D3.
    if (!(MEM(0xC0400008) & 0x2))
    {
        return;
    }

    /* both pointers are operating on raw buffer */
    /* make sure read is always in advance of write */
    uint32_t rd = MEM(edmac_read_base + 8);
    uint32_t wr = MEM(edmac_wraw_base + 8);

    /* only check when the channels are operating on raw buffer */
    uint32_t buf = (uint32_t) CACHEABLE(raw_info.buffer);
    uint32_t end = (uint32_t) CACHEABLE(raw_info.buffer) + raw_info.frame_size;
    if (rd < buf || rd > end) return;
    if (wr < buf || wr > end) return;

    /* plot the read and write pointers */
    uint32_t clock = GET_DIGIC_TIMER();
    uint32_t r_active = MEM(edmac_read_base);
    uint32_t w_active = MEM(edmac_wraw_base);
    int x  = 50 + (clock - edmac_start_clock) * 512 / edmac_frame_duration;
    if (x < 0 || x > 700) return;
    int yr = 360 - ((rd - buf) / 128) * 200 / (raw_info.frame_size / 128);
    int yw = 360 - ((wr - buf) / 128) * 200 / (raw_info.frame_size / 128);
    bmp_putpixel(x, yr, r_active ? COLOR_GREEN1 : COLOR_GRAY(50));
    bmp_putpixel(x, yw, w_active ? COLOR_RED : COLOR_BLACK);
}

static void edmac_start_spy()
{
    /* double-check whether we can use single-buffering */
    /* read from raw buffer is done on edmac_read_chan (edmac-memcpy) or 8 (5D3 lossless) */
    /* write to raw buffer is always done on raw_write_chan (EDMAC_RAW_SLURP) */
    edmac_read_base = edmac_get_base(OUTPUT_COMPRESSION ? 8 : edmac_read_chan);
    edmac_wraw_base = edmac_get_base(raw_write_chan);
    int fps = rec_fps_x1000();
    if (fps == 0)
        return;

    edmac_frame_duration = 1e9 / fps;
    if (show_edmac && !edmac_spy_active && !RAW_IS_IDLE
        && edmac_read_base != 0xffffffff && edmac_wraw_base != 0xffffffff)
    {
        edmac_spy_active = 1;
        SetHPTimerAfterNow(LOG_INTERVAL, edmac_spy_poll, edmac_spy_poll, 0);
    }
}

static void edmac_stop_spy()
{
    edmac_spy_active = 0;
}


static void edmac_cbr_r(void *ctx)
{
}

static void edmac_cbr_w(void *ctx)
{
    edmac_active = 0;
    edmac_copy_rectangle_adv_cleanup();
}

static void compress_task()
{
    ASSERT(compress_mq == 0);
    compress_mq = msg_queue_create("compress_mq", 10);
    ASSERT(compress_mq);

    /* fixme: setting size 0x41a100, 0x41a200 or nearby value results in lockup, why?! */
    /* fixme: will overflow if the input data is not a valid image */

    /* run forever */
    while (1)
    {
        uint32_t msg;
        msg_queue_receive(compress_mq, (struct event**)&msg, 0);

        if (msg == (uint32_t) INT_MAX)
        {
            /* start recording */

            if (OUTPUT_COMPRESSION == 0)
            {
                /* get exclusive access to our edmac channels */
                edmac_memcpy_res_lock();
                printf("EDMAC copy resources locked.\n");
            }
            else
            {
                /* M50: the CRX backend locks ch61/24 itself and sets up encoder Id 1 */
                lossless_m50_round_field = 1;
                /* movie-mode lossless stays off whatever the menu says: the encoder times out there
                 * (2026-11-28) and the timeout also broke the next photo-mode takes */
                lossless_m50_allow_movie = lossless_movie;   /* only test 2 of "M50 Tests" sets it */
                lossless_m50_mode = (output_format == OUTPUT_12BIT_LOSSLESS) ? 1 : (output_format == OUTPUT_AUTO_BIT_LOSSLESS) ? 2 : 0;
                printf("CRX mode %d (%s)\n", lossless_m50_mode, lossless_m50_mode == 1 ? "12-bit lossless" : lossless_m50_mode == 2 ? "compact test" : "14-bit lossless");
                lossless_rec_start();
            }

            edmac_start_spy();

            continue;
        }

        if (msg == (uint32_t) INT_MIN)
        {
            /* stop_recording */

            if (OUTPUT_COMPRESSION == 0)
            {
                /* exclusive edmac access no longer needed */
                edmac_memcpy_res_unlock();
                printf("EDMAC copy resources unlocked.\n");
            }
            else
            {
                lossless_rec_stop();
            }

            edmac_stop_spy();

            continue;
        }

        int slot_index = msg & 0xFFFF;
        if (slot_index < 0)
            continue;

        int fullsize_index = msg >> 16;

        /* we must receive a slot marked as "capturing in progress" */
        ASSERT(slots[slot_index].status == SLOT_CAPTURING);
        ASSERT(slots[slot_index].ptr);

        void* out_ptr = slots[slot_index].ptr + VIDF_HDR_SIZE;
        void* fullSizeBuffer = fullsize_buffers[fullsize_index];

        edmac_start_clock = GET_DIGIC_TIMER();

        if (OUTPUT_COMPRESSION)
        {
            /* PackMem appears to require stricter memory alignment */
            ASSERT(((uint32_t)out_ptr & 0x3F) == 0);
            ASSERT((max_frame_size & 0xFFF) == 0);
            struct memSuite * outSuite = CreateMemorySuite(out_ptr, max_frame_size, 0);
            ASSERT(outSuite);

            int compressed_size = lossless_compress_raw_rectangle(
                outSuite, fullSizeBuffer,
                raw_info.width, (skip_x + 7) & ~7, skip_y & ~1,
                res_x, res_y
            );

            /* only report compression errors while recording
             * some of them appear during video mode switches
             * unlikely to cause actual trouble - silence them for now */
            if (compressed_size < 0)
            {
                /* M50 CRX: stop the take cleanly instead of writing a bad frame size */
                if (!RAW_IS_IDLE)
                {
                    printf("Compression error %d at frame %d\n", compressed_size, frame_count-1);
                    buffer_full = 1;
                    if (compressed_size == -10 && is_camera("M50", "*"))
                        NotifyBox(6000, "Lossless encoder stuck after a timeout.\nTurn the camera off and on.");
                }
                memset(out_ptr, 0, 64);
                memcpy(out_ptr, "CRXERR", 6);
                compressed_size = 64;
            }

            DeleteMemorySuite(outSuite);

            if (1)
            {
                if (compressed_size >= frame_size_uncompressed)
                {
                    printf("\nCompressed size higher than uncompressed - corrupted frame?\n");
                    printf("Please reboot, then decrease vertical resolution in crop_rec menu.\n\n");
                    buffer_full = 1;
                    ASSERT(0);
                }
                else if (compressed_size > max_frame_size - VIDF_HDR_SIZE - 4)
                {
                    printf("Compressed size too high - too much detail or noise?\n");
                    printf("Consider using uncompressed 10/12-bit.");
                    buffer_full = 1;
                    ASSERT(0);
                }

                /* resize frame slots on the fly, to compressed size */
                if (!RAW_IS_IDLE)
                {
                    shrink_slot(slot_index, MIN(compressed_size, max_frame_size - VIDF_HDR_SIZE - 4));
                }
                
                /* our old EDMAC check assumes frame sizes known in advance - not the case here */
                frame_fake_edmac_check(slot_index);
            }

            if (compressed_size > 0)
            {
                measured_compression_ratio = (compressed_size/128) * 100 / (frame_size_uncompressed/128);
            }

            /* M50 CRX timing, every 48 frames: EDMAC 14->16, encode, chunk copy, total (us) */
            if (is_camera("M50", "*") && !RAW_IS_IDLE && (frame_count <= 4 || (frame_count % 48) == 1 || lossless_m50_last_us[3] > 40000))
            {
                printf("CRX t%d f%d %dB (%d%%) %d/%d/%d us\n", get_ms_clock(), frame_count - 1, compressed_size, measured_compression_ratio,
                       lossless_m50_last_us[0], lossless_m50_last_us[1], lossless_m50_last_us[2]);
            }
        }
        else
        {
            edmac_active = 1;
            edmac_copy_rectangle_cbr_start(
                (void*)out_ptr, fullSizeBuffer,
                raw_info.pitch, (skip_x + 7)/8*BPP_SRC, skip_y/2*2,
                res_x * BPP/8, 0, 0,
                res_x * BPP_SRC/8, res_y,
                &edmac_cbr_r, &edmac_cbr_w, NULL
            );
        }
        
        /* mark it as completed */
        slots[slot_index].status = SLOT_FULL;
    }
}

static REQUIRES(LiveViewTask) FAST
void process_frame(int next_fullsize_buffer_pos)
{
    /* skip the first frame(s) */
    if (frame_count <= 0)
    {
        printf("vsync: first frame callback\n");
        frame_count++;
        return;
    }

    /* some modules may do some specific stuff right when we started recording */
    if (frame_count == 1)
    {
        mlv_rec_call_cbr(MLV_REC_EVENT_STARTED, NULL);
    }

    /* other modules can ask for some frames to skip, e.g. for syncing audio */
    if (skip_frames > 0)
    {
        skip_frames--;
        return;
    }
    
    if (edmac_active)
    {
        /* EDMAC too slow */
        printf("vsync: EDMAC still busy at frame %d, stopping.\n", frame_count);
        NotifyBox(2000, "EDMAC timeout.");
        buffer_full = 1;
        return;
    }
    
    pre_record_vsync_step();
    
    /* where to save the next frame? */
    capture_slot = choose_next_capture_slot(capture_slot);

    if (capture_slot < 0 && raw_recording_state == RAW_PRE_RECORDING)
    {
        /* pre-recording? we can just discard frames as needed */
        do
        {
            pre_record_discard_frame();
            capture_slot = choose_next_capture_slot();
            skipped_frames++;
        }
        while (capture_slot < 0);
        bmp_printf(FONT_MED, 50, 50, "Skipped %d frames", skipped_frames);
    }

    if (capture_slot >= 0)
    {
        /* okay */
        slots[capture_slot].frame_number = frame_count;
        slots[capture_slot].status = SLOT_CAPTURING;
        frame_add_checks(capture_slot);

        if (raw_recording_state == RAW_PRE_RECORDING)
        {
            /* pre-recording before trigger? don't queue frames for writing */
            /* (do nothing here) */
        }
        else
        {
            /* send it for saving, even if it isn't done yet */
            /* (the recording thread will wait until it's done) */
            writing_queue[writing_queue_tail] = capture_slot;
            INC_MOD(writing_queue_tail, COUNT(writing_queue));
        }
    }
    else
    {
        /* card too slow */
        if (OUTPUT_COMPRESSION)
        {
            printf("CRX buffer full at frame %d\n", frame_count);
        }
        buffer_full = 1;
        return;
    }

    /* set VIDF metadata for this frame */
    vidf_hdr.frameNumber = slots[capture_slot].frame_number - 1;
    mlv_set_timestamp((mlv_hdr_t*)&vidf_hdr, mlv_start_timestamp);
    vidf_hdr.cropPosX = (skip_x + 7) & ~7;
    vidf_hdr.cropPosY = skip_y & ~1;
    vidf_hdr.panPosX = skip_x;
    vidf_hdr.panPosY = skip_y;
    *(mlv_vidf_hdr_t*)(slots[capture_slot].ptr) = vidf_hdr;

    //~ printf("saving frame %d: slot %d ptr %x\n", frame_count, capture_slot, ptr);

    /* copy current frame to our buffer and crop it to its final size */
    /* for some reason, compression cannot be started from vsync */
    /* let's delegate it to another task */
    ASSERT(compress_mq);
    msg_queue_post(compress_mq, capture_slot | (next_fullsize_buffer_pos << 16));

    /* advance to next frame */
    frame_count++;

    return;
}

static REQUIRES(LiveViewTask)
unsigned int FAST raw_rec_vsync_cbr(unsigned int unused)
{
    movie4k_step();     /* first: it also puts Canon's row back when RAW video is off */
    if (!raw_video_enabled) return 0;
    if (!compress_mq) return 0;
    if (!RAW_LV_MODE_OK) return 0;

    photo_lv_24p_step();

    hack_liveview_vsync();
 
    /* panning window is updated when recording, but also when not recording */
    panning_update();

    if (!RAW_IS_RECORDING) return 0;

    /* M50 AF test: report sensor timer changes while recording in photo LV */
    if (PHOTO_LV_LAZY_ALLOC)
    {
        static uint32_t prev_a = 0;
        uint32_t a = *(volatile uint32_t *) M50_FPS_TIMER_A;
        if (a != prev_a)
        {
            prev_a = a;
            timer_a_changes++;
            last_timer_a = a;
        }
    }

    if (!raw_lv_settings_still_valid())
    {
        printf("vsync: LV RAW settings changed, stopping.\n");
        raw_recording_state = RAW_FINISHING;
        return 0;
    }
    if (buffer_full) return 0;

    static int vsync_phase = 0;
    if (vsync_phase++ % rec_frame_skip()) return 0;

    /* timelapse: the first frame right away, then one every TIMELAPSE_MS.
     * frame_count 0 -> 1 is process_frame's "first frame callback" (nothing captured), so the
     * gate starts after it (M29-1426..1429: 0 frames, the first real one was a whole interval late) */
    if (TIMELAPSE_MS)
    {
        int now = get_ms_clock();
        if (frame_count > 1 && now - timelapse_next_ms < 0) return 0;
        timelapse_next_ms = now + TIMELAPSE_MS;
    }
    
    /* double-buffering */
    raw_lv_redirect_edmac(fullsize_buffers[fullsize_buffer_pos % 2]);

    /* advance to next buffer for the upcoming capture */
    int next_fullsize_buffer_pos = (fullsize_buffer_pos + 1) % 2;

    process_frame(next_fullsize_buffer_pos);

    fullsize_buffer_pos = next_fullsize_buffer_pos;

    return 0;
}

static REQUIRES(LiveViewTask)
unsigned int FAST raw_rec_vsync_setparam_cbr(unsigned int unused)
{
    photo_lv_24p_step();

    if (use_h264_proxy() && (RAW_IS_PREPARING || RAW_IS_FINISHING))
    {
        /* blacken the H.264 frames that won't end up in the RAW clip */
        /* H.264 might contain a few more frames; important? */
        /* note: the new setting applies to next LiveView frame
         * so the first RAW frame would also end up black;
         * to skip it, we initialize frame_count with -1 */
        set_frame_shutter_timer(0);
        return CBR_RET_STOP;
    }

    return CBR_RET_CONTINUE;
}

static const char* get_cf_dcim_dir()
{
    static char dcim_dir[FIO_MAX_PATH_LENGTH];
    struct card_info * card = get_shooting_card();
    if (is_dir("A:/")) card = get_card(CARD_A);
    snprintf(dcim_dir, sizeof(dcim_dir), "%s:/DCIM/%03d%s", card->drive_letter, card->folder_number, get_dcim_dir_suffix());
    return dcim_dir;
}

static char* get_next_raw_movie_file_name()
{
    static char filename[100];

    struct tm now;
    LoadCalendarFromRTC(&now);

    for (int number = 0 ; number < 100; number++)
    {
        if (use_h264_proxy())
        {
            /**
             * Try to match Canon movie file names
             * Use the file number from the H.264 card; increment if there are duplicates
             */
            snprintf(filename, sizeof(filename), "%s/%s%04d.MLV", get_cf_dcim_dir(), get_file_prefix(), MOD(get_shooting_card()->file_number + number, 10000));
        }
        else
        {
            /**
             * Get unique file names from the current date/time
             * last field gets incremented if there's another video with the same name
             */
            snprintf(filename, sizeof(filename), "%s/M%02d-%02d%02d.MLV", get_cf_dcim_dir(), now.tm_mday, now.tm_hour, COERCE(now.tm_min + number, 0, 99));
        }
        
        /* already existing file? */
        uint32_t size;
        if( FIO_GetFileSize( filename, &size ) != 0 ) break;
        if (size == 0) break;
    }
    
    return filename;
}

static void get_next_chunk_file_name(char *base_name, int chunk, char *filename_out, int card_index)
{
    /* change file extension, according to chunk number: RAW, R00, R01 and so on */
    if (base_name == NULL)
    {
        return;
    }
    if (filename_out == NULL)
    {
        return;
    }

    snprintf(filename_out, FIO_MAX_PATH_LENGTH, "%s", base_name);
    int len = strlen(filename_out);
    snprintf(filename_out + len - 2, 3, "%02d", chunk - 1);

    if (card_spanning)
    {
        if (card_index)
            filename_out[0] = 'B';
        else
            filename_out[0] = 'A';
    }
}

/* this tells the audio backend that we are going to record sound */
static ml_cbr_action h264_proxy_snd_rec_cbr (const char *event, void *data)
{
    uint32_t *status = (uint32_t*)data;
    
    if (use_h264_proxy() && sound_recording_enabled_canon())
    {
        *status = 1;
        return ML_CBR_STOP;
    }
    
    return ML_CBR_CONTINUE;
}

static REQUIRES(RawRecTask)
void init_mlv_chunk_headers(struct raw_info *raw_info)
{
    mlv_start_timestamp = mlv_set_timestamp(NULL, 0);
    if (raw_info == NULL)
        return;
    
    uint64_t file_guid = mlv_generate_guid();
    for (int i = 0; i < CARD_COUNT; ++i)
    {
        memset(&file_hdr[i], 0, sizeof(mlv_file_hdr_t));
        mlv_init_fileheader(&file_hdr[i]);
        file_hdr[i].fileGuid = file_guid;
        file_hdr[i].fileNum = 0;
        file_hdr[i].fileCount = 0; //autodetect
        file_hdr[i].fileFlags = 4;
        /* M50 lossless = Canon CRX (CR3) planes, not LJ92: flag 0x1000 (+0x2000 12-bit, +0x4000 compact test);
         * decoded by contrib/m50/mlvcrx on the PC and modules/raw_video/mlv_play/crx_m50.c on the camera */
        file_hdr[i].videoClass = MLV_VIDEO_CLASS_RAW |
            (OUTPUT_COMPRESSION ? (is_camera("M50", "*") ? (0x1000 | (output_format == OUTPUT_12BIT_LOSSLESS ? 0x2000 : output_format == OUTPUT_AUTO_BIT_LOSSLESS ? 0x4000 : 0)) : MLV_VIDEO_CLASS_FLAG_LJ92) : 0);
        file_hdr[i].audioClass = 0;
        file_hdr[i].videoFrameCount = 0; //autodetect
        file_hdr[i].audioFrameCount = 0;
        int fps = rec_fps_x1000();
        if (fps == 0)
            file_hdr[i].sourceFpsNom = 1;
        else
            file_hdr[i].sourceFpsNom = fps;
        file_hdr[i].sourceFpsDenom = 1000;
    }

    memset(&rawi_hdr, 0, sizeof(mlv_rawi_hdr_t));
    mlv_set_type((mlv_hdr_t *)&rawi_hdr, "RAWI");
    mlv_set_timestamp((mlv_hdr_t *)&rawi_hdr, mlv_start_timestamp);
    rawi_hdr.blockSize = sizeof(mlv_rawi_hdr_t);
    rawi_hdr.xRes = res_x;
    rawi_hdr.yRes = res_y;
    rawi_hdr.raw_info = *raw_info;

    memset(&rawc_hdr, 0, sizeof(mlv_rawc_hdr_t));
    mlv_set_type((mlv_hdr_t *)&rawc_hdr, "RAWC");
    mlv_set_timestamp((mlv_hdr_t *)&rawc_hdr, mlv_start_timestamp);
    rawc_hdr.blockSize = sizeof(mlv_rawc_hdr_t);

    /* copy all fields from raw_capture_info */
    rawc_hdr.sensor_res_x = raw_capture_info.sensor_res_x;
    rawc_hdr.sensor_res_y = raw_capture_info.sensor_res_y;
    rawc_hdr.sensor_crop  = raw_capture_info.sensor_crop;
    rawc_hdr.reserved     = raw_capture_info.reserved;
    rawc_hdr.binning_x    = raw_capture_info.binning_x;
    rawc_hdr.skipping_x   = raw_capture_info.skipping_x;
    rawc_hdr.binning_y    = raw_capture_info.binning_y;
    rawc_hdr.skipping_y   = raw_capture_info.skipping_y;
    rawc_hdr.offset_x     = raw_capture_info.offset_x;
    rawc_hdr.offset_y     = raw_capture_info.offset_y;

    /* overwrite bpp relevant information */
    rawi_hdr.raw_info.bits_per_pixel = BPP;
    rawi_hdr.raw_info.pitch = rawi_hdr.raw_info.width * BPP / 8;

    /* scale black and white levels, minimizing the roundoff error */
    int black14 = rawi_hdr.raw_info.black_level;
    int white14 = rawi_hdr.raw_info.white_level;
    int bpp_scaling = (1 << (14 - BPP));
    rawi_hdr.raw_info.black_level = (black14 + bpp_scaling/2) / bpp_scaling;
    rawi_hdr.raw_info.white_level = (white14 + bpp_scaling/2) / bpp_scaling;

    mlv_fill_idnt(&idnt_hdr, mlv_start_timestamp);
    mlv_fill_expo(&expo_hdr, mlv_start_timestamp);
    {
        /* M50: ML sets the sensor gain itself: write that ISO (Canon's auto gives 0 here).
         * Dual ISO clips get their base ISO; dualiso.py finds the pattern on its own. */
        static const int dual_base[3] = { 100, 100, 200 };
        int iso = 0;
        if (sensor_gain >= 1 && sensor_gain <= 7) iso = 100 << (sensor_gain - 1);
        else if (sensor_gain == SG_AUTO)          iso = 100 << sg_auto_level;
        else if (raw_sensor_gain_is_dual())       iso = dual_base[sensor_gain - SG_PROBE - 1];
        if (iso)
        {
            expo_hdr.isoMode = 0;
            expo_hdr.isoValue = iso;
            expo_hdr.isoAnalog = iso;
            expo_hdr.digitalGain = 0;
        }
    }
    if (photo_lv_24p() && (photo_lv_tab_entry || photo_lv_fix_applied) && photo_lv_shutter_lines())
    {
        /* our photo-LV shutter, not Canon's photo setting (shutterValue in us, see mlv.c) */
        expo_hdr.shutterValue = photo_lv_shutter_lines() * M50_US_PER_LINE_X100 / 100;
    }
    mlv_fill_lens(&lens_hdr, mlv_start_timestamp);
    mlv_fill_rtci(&rtci_hdr, mlv_start_timestamp);
    mlv_fill_wbal(&wbal_hdr, mlv_start_timestamp);
    
    /* init MLV header for each frame (VIDF) */
    memset(&vidf_hdr, 0, sizeof(mlv_vidf_hdr_t));
    mlv_set_type((mlv_hdr_t*)&vidf_hdr, "VIDF");
    vidf_hdr.blockSize  = max_frame_size;
    vidf_hdr.frameSpace = VIDF_HDR_SIZE - sizeof(mlv_vidf_hdr_t);
}

static REQUIRES(RawRecTask)
int write_mlv_chunk_headers(FILE *f, int chunk, int card_index)
{
    /* looks a bit cleaner not to have several return points */
    int fail = 0;
    
    /* all chunks contain the MLVI header */
    fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&file_hdr[card_index]);
    
    /* only the first chunk contains this information if nothing changes */
    if(chunk == 0)
    {
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&rawi_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&rawc_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&idnt_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&expo_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&lens_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&rtci_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&wbal_hdr);
        fail |= mlv_write_vers_blocks(f, mlv_start_timestamp);
        /* 2026-12-01: what this clip is (preset, readout, format, ISO), for card.sh list / mlvcrx */
        {
            static union { mlv_info_hdr_t h; uint8_t raw[sizeof(mlv_info_hdr_t) + 160]; } info;
            char *txt = (char *) info.raw + sizeof(mlv_info_hdr_t);
            memset(&info, 0, sizeof(info));
            int len = m50_clip_info(txt, 156);
            mlv_set_type((mlv_hdr_t *) &info.h, "INFO");
            mlv_set_timestamp((mlv_hdr_t *) &info.h, mlv_start_timestamp);
            info.h.blockSize = sizeof(mlv_info_hdr_t) + ((len + 1 + 3) & ~3);
            fail |= !mlv_write_hdr(f, (mlv_hdr_t *) &info.h);
        }
    }
    
    /* write all queued blocks, if any */
    uint32_t msg_count = 0;
    msg_queue_count(mlv_block_queue, &msg_count);
    
    for(uint32_t msg = 0; msg < msg_count; msg++)
    {
        mlv_hdr_t *block = NULL;

        /* there is a block in the queue, try to get that block */
        if(!msg_queue_receive(mlv_block_queue, &block, 0))
        {
            fail |= !mlv_write_hdr(f, block);
            free(block);
        }
    }
    
    /* any of the above writes failed, exit */
    if(fail)
    {
        return 0;
    }
    
    int hdr_size = FIO_SeekSkipFile(f, 0, SEEK_CUR);
    
    /* insert a null block so the header size is multiple of 512 bytes */
    mlv_hdr_t nul_hdr;
    mlv_set_type(&nul_hdr, "NULL");
    int padded_size = (hdr_size + sizeof(nul_hdr) + 511) & ~511;
    nul_hdr.blockSize = padded_size - hdr_size;
    if (FIO_WriteFile(f, &nul_hdr, nul_hdr.blockSize) != (int)nul_hdr.blockSize) return 0;
    
    return padded_size;
}

static GUARDED_BY(RawRecTask) int file_size_limit = 0;         /* have we run into the 4GB limit? */
static GUARDED_BY(RawRecTask) int mlv_chunk = 0;               /* MLV chunk index from header */

/* update the frame count and close the chunk */
static REQUIRES(RawRecTask)
void finish_chunk(FILE *f, int card_index)
{
    file_hdr[card_index].videoFrameCount = chunk_frame_count[card_index];
    
    /* call the CBRs which may update fields */
    mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, (mlv_hdr_t *)&file_hdr[card_index]);
    
    FIO_SeekSkipFile(f, 0, SEEK_SET);
    FIO_WriteFile(f, &file_hdr[card_index], file_hdr[card_index].blockSize);
    FIO_CloseFile(f);
    chunk_frame_count[card_index] = 0;
}

/* This saves a group of frames, also taking care of file splitting if required.
   Parameter num_frames is meant for counting the VIDF blocks for updating MLVI header.
 */
static REQUIRES(RawRecTask)
int write_frames(FILE **pf, void *ptr, int group_size, int num_frames, int card_index)
{
    FILE *f = *pf;
    
    /* if we know there's a 4GB file size limit and we're about to exceed it, go ahead and make a new chunk */
    if (file_size_limit && written_chunk[card_index] + group_size > 0xFFFFFFFF)
    {
        finish_chunk(f, card_index);
        get_next_chunk_file_name(raw_movie_filename, ++mlv_chunk, chunk_filename[card_index], card_index);

        printf("About to reach 4GB limit.\n");
        printf("Creating new chunk: %s\n", chunk_filename[card_index]);
        FILE* g = FIO_CreateFile(chunk_filename[card_index]);

        if (!g)
            return 0;

        file_hdr[card_index].fileNum = mlv_chunk;
        written_chunk[card_index] = write_mlv_chunk_headers(g, mlv_chunk, card_index);
        written_total[card_index] += written_chunk[card_index];

        if (written_chunk[card_index])
        {
            printf("Success!\n");
            *pf = f = g;
        }
        else
        {
            printf("New chunk didn't work. Card full?\n");
            FIO_CloseFile(g);
            FIO_RemoveFile(chunk_filename[card_index]);
            mlv_chunk--;
            return 0;
        }
    }
    
    int r = FIO_WriteFile(f, ptr, group_size);

    if (r != group_size) /* 4GB limit or card full? */
    {
        printf("Write error.\n");
        
        /* failed, but not at 4GB limit, card must be full */
        if (written_chunk[card_index] + group_size < 0xFFFFFFFF)
        {
            printf("Failed before 4GB limit. Card full?\n");
            /* don't try and write the remaining frames, the card is full */
            if (card_spanning)
                take_semaphore(write_queue_sem, 0);

            writing_queue_head = writing_queue_tail;
            if (card_spanning)
                give_semaphore(write_queue_sem);

            return 0;
        }

        file_size_limit = 1;
        
        /* 5D2 does not write anything if the call failed, but 5D3 writes exactly 4294967295 */
        /* We need to write a null block to cover to the end of the file if anything was written */
        /* otherwise the file could end in the middle of a block */
        int64_t pos = FIO_SeekSkipFile(f, 0, SEEK_CUR);
        if (pos > written_chunk[card_index] + 1)
        {
            printf("Covering incomplete block.\n");
            FIO_SeekSkipFile(f, written_chunk[card_index], SEEK_SET);
            mlv_hdr_t nul_hdr;
            mlv_set_type(&nul_hdr, "NULL");
            nul_hdr.blockSize = MAX(sizeof(nul_hdr), pos - written_chunk[card_index]);
            FIO_WriteFile(f, &nul_hdr, sizeof(nul_hdr));
        }
        
        finish_chunk(f, card_index);
        /* try to create a new chunk */
        get_next_chunk_file_name(raw_movie_filename, ++mlv_chunk, chunk_filename[card_index], card_index);
        printf("Creating new chunk: %s\n", chunk_filename[card_index]);
        FILE *g = FIO_CreateFile(chunk_filename[card_index]);
        if (!g) return 0;
        
        file_hdr[card_index].fileNum = mlv_chunk;
        written_chunk[card_index] = write_mlv_chunk_headers(g, mlv_chunk, card_index);
        written_total[card_index] += written_chunk[card_index];
        
        int r2 = written_chunk[card_index] ? FIO_WriteFile(g, ptr, group_size) : 0;
        if (r2 == group_size) /* new chunk worked, continue with it */
        {
            printf("Success!\n");
            *pf = f = g;
            written_total[card_index] += group_size;
            written_chunk[card_index] += group_size;
            chunk_frame_count[card_index] += num_frames;
        }
        else /* new chunk didn't work, card full */
        {
            printf("New chunk didn't work. Card full?\n");
            FIO_CloseFile(g);
            FIO_RemoveFile(chunk_filename[card_index]);
            mlv_chunk--;
            return 0;
        }
    }
    else
    {
        /* all fine */
        written_total[card_index] += group_size;
        written_chunk[card_index] += group_size;
        chunk_frame_count[card_index] += num_frames;
    }
    
    return 1;
}

extern thunk ErrCardForLVApp_handler;

/* note: called from raw_video_rec_task */
/* vsync does not run at this time, so we can take its role momentarily */
static REQUIRES(LiveViewTask)
void init_vsync_vars()
{
    frame_count = use_h264_proxy() ? -1 : 0;    /* see setparam_cbr */
    capture_slot = -1;
    fullsize_buffer_pos = 0;
    edmac_active = 0;
    skipped_frames = 0;
}

static REQUIRES(RawRecTask) EXCLUDES(settings_sem)
void raw_video_rec_task(uint32_t card_index)
{
    //~ console_show();
    /* locals */
    FILE *f = 0;
    int last_block_size = 0; /* for detecting early stops */
    int liveview_hacked = 0;
    int last_write_timestamp = 0; /* last FIO_WriteFile call */
    int crx_write_count = 0;      /* lossless: writes in this take, for the slow-write log */
    /* card speed by write size, this take: < 8, 8-16, 16-24, >= 24 MB (count, KB, ms) */
    int wst_n[4] = {0}, wst_kb[4] = {0}, wst_ms[4] = {0};
    int last_processed_frame = 0;
    int fps = 1;
    int created_file = 0;         /* this take created raw_movie_filename (only then may an empty take delete it) */

    written_total[card_index] = 0; /* in bytes */
    writing_time[card_index] = 0;
    idle_time[card_index] = 0;
    measured_write_speeds[card_index] = 0;

    if (card_index == 0)
    {
        // We are main task, do init

        // Make sure preview or raw updates are not running.
        // (they won't start in RAW_PREPARING, but we might catch them running)
        take_semaphore(settings_sem, 0);
        raw_recording_state = RAW_PREPARING;
        give_semaphore(settings_sem);

        /* no compositor refresh for the whole take (src/bmp.c): a stray draw from any error
         * path can't crash the M50's encoder; whatever was drawn shows after the take */
        bmp_refresh_hold = 1;

        mlv_rec_call_cbr(MLV_REC_EVENT_PREPARING, NULL);

        /* globals - updated by vsync hook */
        NO_THREAD_SAFETY_CALL(init_vsync_vars)();

        /* globals - updated by RawRecTask or shared */
        for (int t = 0; t < CARD_COUNT; ++t) {
            chunk_frame_count[t] = 0;
        }
        mlv_chunk = 0;
        buffer_full = 0;

        if (lv_dispsize == 10)
        {
            /* assume x10 is for focusing */
            /* todo: detect x5 preset in crop_rec? */
            set_lv_zoom(1);
        }

        /* note: rec_trigger is implemented via pre_recording */
        pre_record_triggered = !pre_record && !rec_trigger;
        pre_record_first_frame = 0;

        if (PHOTO_LV_LAZY_ALLOC)
        {
            /* ask the polling cbr for Canon's shoot memory, wait up to 5 s */
            photo_lv_alloc = 1;
            for (int t = 0; t < 50 && !shoot_mem_suite && !srm_mem_suite; t++)
            {
                msleep(100);
            }
            printf("Photo LV: memory %s\n", (shoot_mem_suite || srm_mem_suite) ? "OK" : "timeout");
            if (!shoot_mem_suite && !srm_mem_suite)
            {
                NotifyBox(3000, "No memory for RAW");
                goto cleanup;
            }
        }

        if (use_h264_proxy())
        {
            /* Canon's memory layout WILL change - free our buffers now */
            free_buffers();
            /* start H.264 recording */
            printf("Starting H.264...\n");
            ASSERT(!RECORDING_H264);
            movie_start();

            /* wait until our buffers are reallocated */
            while (shoot_mem_suite == 0 && srm_mem_suite == 0)
            {
                msleep(100);
            }
        }

        /* disable Canon's powersaving (30 min in LiveView) */
        powersave_prohibit();
        /* wait for two frames to be sure everything is refreshed */
        wait_lv_frames(2);

        /* 4K movie slowed: the sensor only follows after a LiveView restart (else pink frames) */
        if (m4k_n_failed && movie4k_fps == 2)
        {
            NotifyBox(6000, "12 fps needs a free patch page: panel ISO to Canon/auto, restart.");
            goto cleanup;
        }
        if ((m4k_entry || m4k_n_on) && !m4k_ready)
        {
            NotifyBox(6000, "Canon movie size FHD, then back to 4K, first (applies %d fps).",
                      movie4k_fps_x1000[movie4k_fps] / 1000);
            goto cleanup;
        }

        /* detect raw parameters (geometry, black level etc). M50 (2026-12-01): the black-level
         * check sometimes trips on one frame (noisy optical-black rows): try a few frames before
         * giving up, instead of an empty take. */
        int raw_ok = 0;
        for (int tries = 0; tries < 6 && !raw_ok; tries++)
        {
            if (tries) wait_lv_frames(1);
            raw_set_dirty();
            raw_ok = raw_update_params();
        }
        if (!raw_ok)
        {
            NotifyBox(5000, "Raw detect error");
            goto cleanup;
        }

        take_semaphore(settings_sem, 0);
        update_resolution_params();
        setup_buffers();
        setup_bit_depth();
        give_semaphore(settings_sem);

        /* create output file */
        raw_movie_filename = get_next_raw_movie_file_name();
        take_temp_start = efic_temp;
        if (raw_movie_filename == NULL)
        {
            goto cleanup;
        }
        strcpy(chunk_filename[card_index], raw_movie_filename);
        f = FIO_CreateFile(raw_movie_filename);
        if (!f)
        {
            NotifyBox(5000, "File create error");
            goto cleanup;
        }
        created_file = 1;

        /* Need to start the recording of audio before the init of the mlv chunk */
        mlv_rec_call_cbr(MLV_REC_EVENT_STARTING, NULL);

        init_mlv_chunk_headers(&raw_info);
        written_total[card_index] = written_chunk[card_index] = write_mlv_chunk_headers(f, mlv_chunk, card_index);
        if (!written_chunk[card_index])
        {
            NotifyBox(5000, "Card Full");
            goto cleanup;
        }
        hack_liveview(0);
        liveview_hacked = 1;

        /* try a sync beep (not very precise, but better than nothing) */
        if(sync_beep)
        {
            beep();
        }

        fps = rec_fps_x1000();
        if (fps == 0)
            goto cleanup;

        /* signal start of recording to the compression task */
        // FIXME SJE let's not use INT_MAX as a signal with meaning,
        // it's lazy and deceptive.  We should probably use an enum instead.
        msg_queue_post(compress_mq, INT_MAX);

        /* fake recording status, to integrate with other ml stuff (e.g. hdr video */
        set_recording_custom(CUSTOM_RECORDING_RAW);

        /* this will enable the vsync CBR and the other task(s) */
        raw_recording_state = pre_record ? RAW_PRE_RECORDING : RAW_RECORDING;
    }
    else if (card_index == 1)
    {
        // Here we are the SD card task, wait for the main one to prepare everything
        while (raw_recording_state == RAW_PREPARING)
        {
            msleep(10);
        }
        get_next_chunk_file_name(raw_movie_filename, ++mlv_chunk, chunk_filename[card_index], card_index);
        f = FIO_CreateFile(chunk_filename[card_index]);
        if (!f)
        {
            NotifyBox(5000, "File create error");
            goto cleanup;
        }
        written_total[card_index] = written_chunk[card_index] = write_mlv_chunk_headers(f, mlv_chunk, card_index);
    }


    /* main recording loop */
    while (RAW_IS_RECORDING && lv)
    {
        if (buffer_full)
        {
            goto abort_and_check_early_stop;
        }
        
        if (use_h264_proxy())
        {
            if (raw_movie_filename != NULL
                && get_shooting_card()->drive_letter[0] == raw_movie_filename[0])
            {
                /* both H.264 and RAW on the same card? */
                /* throttle the raw recording task to make sure H.264 is not starving */
                /* fixme: this is open loop */
                msleep(20);
            }

            /* fixme: not very portable */
            if (get_current_dialog_handler() == &ErrCardForLVApp_handler)
            {
                /* emergency stop - free all resources ASAP to prevent crash */
                /* the video will be incomplete */
                NotifyBox(5000, "Emergency Stop");
                raw_recording_state = RAW_FINISHING;
                wait_lv_frames(2);

                if (card_spanning)
                    take_semaphore(write_queue_sem, 0);

                writing_queue_head = writing_queue_tail;

                if (card_spanning)
                    give_semaphore(write_queue_sem);
                break;
            }
        }

        if (card_spanning)
            take_semaphore(write_queue_sem, 0);

        int w_tail = writing_queue_tail; /* this one can be modified outside the loop, so grab it here, just in case */
        int w_head = writing_queue_head; /* this one is modified only here, but use it just for the shorter name */

        /* writing queue empty? nothing to do */ 
        if (w_head == w_tail)
        {
            if (card_spanning)
                give_semaphore(write_queue_sem);
            msleep(10);
            continue;
        }

        int first_slot = writing_queue[w_head];

        /* check whether the first frame was filled by EDMAC (it may be sent in advance) */
        /* we need at least one valid frame */
        
        if (slots[first_slot].status != SLOT_FULL)
        {
            if (card_spanning)
                give_semaphore(write_queue_sem);
            msleep(20);
            continue;
        }

        /* group items from the queue in a contiguous block - as many as we can */
        int last_grouped = w_head;
        
        int group_size = 0;
        int meta_slots = 0;
        int group_cut = 0;          /* 1: the next ready frame is not contiguous */
        for (int i = w_head; i != w_tail; INC_MOD(i, COUNT(writing_queue)))
        {
            int slot_index = writing_queue[i];
            if (slot_index < 0)
            {
                if (card_spanning)
                    give_semaphore(write_queue_sem);
                continue;
            }

            if (slots[slot_index].status != SLOT_FULL)
            {
                /* frame not yet ready - stop here */
                ASSERT(i != w_head);
                break;
            }

            /* consistency checks for VIDF slots */
            if (!slots[slot_index].is_meta)
            {
                ASSERT(((mlv_vidf_hdr_t*)slots[slot_index].ptr)->blockSize == (uint32_t) slots[slot_index].size);
                ASSERT(((mlv_vidf_hdr_t*)slots[slot_index].ptr)->frameNumber == (uint32_t) slots[slot_index].frame_number - 1);
                
                if (OUTPUT_COMPRESSION)
                {
                    ASSERT(slots[slot_index].size < max_frame_size);
                }
            }
            else
            {
                /* count the number of slots being non-VIDF */
                meta_slots++;
            }

            /* TBH, I don't care if these are part of the same group or not,
             * as long as pointers are ordered correctly */
            if (slots[slot_index].ptr == slots[first_slot].ptr + group_size)
            {
                last_grouped = i;
            }
            else
            {
                group_cut = 1;
                break;
            }
            
            group_size += slots[slot_index].size;
        }

        /* grouped frames from w_head to last_grouped (including both ends) */
        int num_frames = MOD(last_grouped - w_head + 1, COUNT(writing_queue));
        
        int free_slots = count_free_slots();

        /* lossless: collect a bigger write first (see crx_min_write) */
        {
            static int wait_since = 0;
            int min_bytes = crx_min_write == 1 ? 8 << 20 : crx_min_write == 2 ? 16 << 20 : 0;
            if (OUTPUT_COMPRESSION && min_bytes && raw_recording_state == RAW_RECORDING &&
                !group_cut && free_slots >= 4 && group_size < min_bytes)
            {
                if (!wait_since) wait_since = get_ms_clock();
                if (get_ms_clock() - wait_since < 1500)
                {
                    if (card_spanning)
                        give_semaphore(write_queue_sem);
                    msleep(10);
                    continue;
                }
            }
            wait_since = 0;
        }
        
        /* if we are about to overflow, save a smaller number of frames, so they can be freed quicker */
        if (measured_write_speeds[card_index])
        {
            /* measured_write_speed unit: 0.01 MB/s */
            /* FPS unit: 0.001 Hz */
            /* overflow time unit: 0.1 seconds */
            int overflow_time = free_slots * 1000 * 10 / fps;
            /* better underestimate write speed a little */
            int avg_frame_size = group_size / num_frames;
            int frame_limit = overflow_time * 1024 / 10
                              * (measured_write_speeds[card_index] * 85 / 1000) * 1024
                              / avg_frame_size / 10;

            if (frame_limit >= 0 && frame_limit < num_frames)
            {
                //printf("will overflow in %d.%d seconds; writing %d/%d frames\n", overflow_time/10, overflow_time%10, frame_limit, num_frames);
                num_frames = MAX(1, frame_limit);
            }
        }
        
        /* lossless: after a card stall the frame_limit above may not work yet (measured speed stays 0
         * until the status code updates it, and a whole-queue group keeps every slot busy until it is
         * written: M05-1224 stopped at frame 30 with an 18-frame group). Small groups free slots sooner. */
        if (OUTPUT_COMPRESSION && num_frames > CRX_MAX_WRITE_GROUP)
        {
            num_frames = CRX_MAX_WRITE_GROUP;
        }
        /* 2026-12-01: cap by bytes, not only by frames. The card writes faster in bigger pieces
         * (takes so far: 34 MB/s at 0.5 MB per frame, 60 at 2 MB, 82 at 3.5 MB; 6 frames per write),
         * and the speed left over after a card pause is what refills the buffer (2.5K needs 53 MB/s
         * and its 13 MB writes ran at ~60). 6 frames of 1 MB were also needlessly small. */
        if (OUTPUT_COMPRESSION && num_frames > 1)
        {
            int bytes = 0, k = 0;
            for (int i = w_head; k < num_frames; INC_MOD(i, COUNT(writing_queue)), k++)
            {
                int slot_index = writing_queue[i];
                int sz = slot_index >= 0 ? slots[slot_index].size : 0;
                if (k > 0 && bytes + sz > CRX_MAX_WRITE_BYTES)
                    break;
                bytes += sz;
            }
            num_frames = MAX(1, k);
        }

        int after_last_grouped = MOD(w_head + num_frames, COUNT(writing_queue));

        // remove these frames from the queue
        writing_queue_head = after_last_grouped;

        if (card_spanning)
            give_semaphore(write_queue_sem);

        /* write queue empty? better search for a new larger buffer */
        if (after_last_grouped == writing_queue_tail)
        {
            force_new_buffer = 1;
        }

        void* ptr = slots[first_slot].ptr;

        /* mark these frames as "writing" */
        /* also recompute group_size, as the group might be smaller than initially selected */
        group_size = 0;
    
        for (int i = w_head; i != after_last_grouped; INC_MOD(i, COUNT(writing_queue)))
        {
            int slot_index = writing_queue[i];
            if (slot_index < 0)
                continue;

            if (OUTPUT_COMPRESSION && !slots[slot_index].is_meta)
            {
                ASSERT(slots[slot_index].size < max_frame_size);
            }

            if (slots[slot_index].status != SLOT_FULL)
            {
                bmp_printf(FONT_LARGE, 30, 70, "Slot check error");
                beep();
            }

            slots[slot_index].status = SLOT_WRITING;
            group_size += slots[slot_index].size;
        }

        int t0 = get_ms_clock();
        if (!last_write_timestamp) last_write_timestamp = t0;
        idle_time[card_index] += t0 - last_write_timestamp;

        /* save a group of frames and measure execution time */
        if (!write_frames(&f, ptr, group_size, num_frames - meta_slots, card_index))
        {
            goto abort;
        }
        
        last_write_timestamp = get_ms_clock();
        writing_time[card_index] += last_write_timestamp - t0;
        {
            int b = COERCE(group_size >> 23, 0, 3);     /* 8 MB buckets */
            wst_n[b]++; wst_kb[b] += group_size >> 10; wst_ms[b] += last_write_timestamp - t0;
        }

        crx_write_count++;
        /* first write, and real card pauses: 300 ms more than the write takes at 40 MB/s
         * (with up to 30 MB per write, a fixed 300 ms would flag ordinary writes) */
        if (OUTPUT_COMPRESSION && (crx_write_count == 1 || last_write_timestamp - t0 > 300 + group_size / 40000))
        {
            printf("CRX write %d: %d frames, %d KB, %d ms, free slots %d\n", crx_write_count, num_frames,
                   group_size / 1024, last_write_timestamp - t0, free_slots);
        }

        /* for detecting early stops */
        last_block_size = MOD(after_last_grouped - w_head, COUNT(writing_queue));

        /* mark these frames as "free" so they can be reused */
        for (int i = w_head; i != after_last_grouped; INC_MOD(i, COUNT(writing_queue)))
        {
            if (i == writing_queue_tail)
            {
                bmp_printf( FONT_MED, 30, 110,
                    "Queue overflow"
                );
                beep();
            }

            int slot_index = writing_queue[i];
            if (slot_index < 0)
                continue;

            if (!slots[slot_index].is_meta)
            {
                int frame_status = get_frame_save_status(slot_index);
                if (frame_status == -1)
                { // next frame shows signs of overflow writing this frame
                    bmp_printf( FONT_MED, 30, 110,
                        "Data corruption at slot %d, frame %d, err %d ",
                        slot_index, slots[slot_index].frame_number, frame_status
                    );
                    beep();
                }
                else if (frame_status == 0)
                { // frame not yet saved
                    bmp_printf( FONT_MED, 30, 110,
                        "Frame incomplete at slot %d, frame %d ", slot_index, slots[slot_index].frame_number
                    );
                }
                
                if (slots[slot_index].frame_number != last_processed_frame + 1)
                {
                    /* FIXME: Frame order error is always presented when using Card Spanning, does frame order matter in this case? */
                    if (!card_spanning)
                    {
                        bmp_printf(FONT_MED, 30, 110,
                                   "Frame order error: slot %d, frame %d, expected %d ",
                                   slot_index,
                                   slots[slot_index].frame_number,
                                   last_processed_frame + 1);
                        beep();
                    }
                }
                last_processed_frame++;
            }
            else
            {
                slots[slot_index].is_meta = 0;
            }

            free_slot(slot_index);
        }
        
        /* remove these frames from the queue */
        writing_queue_head = after_last_grouped;

        /* error handling */
        if (0)
        {
abort:
            last_block_size = 0; /* ignore early stop check */

abort_and_check_early_stop:

            if (!RECORDING_H264 && card_index == 0)
            {
                /* faster writing speed that way */
                PauseLiveView();
            }

            if (last_block_size > 3)
            {
                bmp_printf( FONT_MED, 30, 90, 
                    "Early stop (%d). Should have recorded a few more frames.", last_block_size
                );
                beep_times(last_block_size);
            }
            else
            {
                bmp_printf( FONT_MED, 30, 90, 
                    "Movie recording stopped automagically         "
                );
                /* this is error beep, not audio sync beep */
                beep_times(2);
            }
            break;
        }
    }

    /* make sure the user doesn't rush to turn off the camera or something */
    gui_uilock(UILOCK_EVERYTHING);
    
    /* done, this will stop the vsync CBR and the copying task */
    raw_recording_state = RAW_FINISHING;
    mlv_rec_call_cbr(MLV_REC_EVENT_STOPPING, NULL);

    /* wait until the other tasks calm down */
    wait_lv_frames(2);

    /* signal end of recording to the compression task */
    msg_queue_post(compress_mq, INT_MIN);

    set_recording_custom(CUSTOM_RECORDING_NOT_RECORDING);

    if (!RECORDING_H264 && card_index == 0)
    {
        /* faster writing speed that way */
        PauseLiveView();

        /* PauseLiveView breaks UI locks - why? */
        gui_uilock(UILOCK_EVERYTHING);
    }

    /* write all queued blocks, if any */
    uint32_t msg_count = 0;
    msg_queue_count(mlv_block_queue, &msg_count);
    
    for(uint32_t msg = 0; msg < msg_count; msg++)
    {
        mlv_hdr_t *block = NULL;
        /* there is a block in the queue, try to get that block */
        if(!msg_queue_receive(mlv_block_queue, &block, 0))
        {
            /* when this block will get written, call the CBR */
            mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, block);
            
            /* use the write func to write the block */
            write_frames(&f, block, block->blockSize, 0, card_index);
            
            /* free the block */
            free(block);
        }
    }

    if (card_index == 0)
    {
        /* write remaining frames */
        /* H.264: we will be recording black frames during this time,
         * so there shouldn't be any starving issues - at least in theory */
        for (; writing_queue_head != writing_queue_tail; INC_MOD(writing_queue_head, COUNT(writing_queue)))
        {
            bmp_printf( FONT_MED, 30, 110, 
                "Flushing buffers... %d frames left  ", MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue))
            );

            int slot_index = writing_queue[writing_queue_head];
            if (slot_index < 0)
                continue;

            if (slots[slot_index].status != SLOT_FULL)
            {
                bmp_printf( FONT_MED, 30, 110, 
                    "Slot %d: frame %d not saved ", slot_index, slots[slot_index].frame_number
                );
                beep();
            }

            /* video frame consistency checks only for VIDF */
            if(!slots[slot_index].is_meta)
            {
                int frame_status = get_frame_save_status(slot_index);
                if (frame_status == -1)
                { // next frame shows signs of overflow writing this frame
                    bmp_printf( FONT_MED, 30, 110, 
                        "Data corruption at slot %d, frame %d, err %d ",
                        slot_index, slots[slot_index].frame_number, frame_status
                    );
                    beep();
                }
                else if (frame_status == 0)
                { // frame not yet saved
                    bmp_printf( FONT_MED, 30, 110,
                        "Frame incomplete at slot %d, frame %d ", slot_index, slots[slot_index].frame_number
                    );
                }

                if (slots[slot_index].frame_number != last_processed_frame + 1
                    && !card_spanning)
                {
                    bmp_printf( FONT_MED, 30, 110, 
                        "Frame order error: slot %d, frame %d, expected %d ", slot_index, slots[slot_index].frame_number, last_processed_frame + 1
                    );
                    beep();
                }
                last_processed_frame++;

                /* if it's a VIDF, then it should be smaller than the max frame size when compression is enabled */
                if (OUTPUT_COMPRESSION)
                {
                    ASSERT(slots[slot_index].size < max_frame_size);
                }
            }

            slots[slot_index].status = SLOT_WRITING;

            if (indicator_display == INDICATOR_RAW_BUFFER) show_buffer_status();
            if (!write_frames(&f, slots[slot_index].ptr, slots[slot_index].size,
                              slots[slot_index].is_meta ? 0 : 1, card_index))
            {
                NotifyBox(5000, (card_index == 0) ? "Card Full" : "SD Card Full");
                beep();
                break;
            }
            free_slot(slot_index);
        }
    }

    if (!written_total[card_index] || !f)
    {
        bmp_printf( FONT_MED, 30, 110, 
            "Nothing saved, card full maybe."
        );
        beep_times(3);
        msleep(2000);
    }

cleanup:
    if (PHOTO_LV_LAZY_ALLOC)
    {
        printf("Photo LV: timer A changes %d (last %x), 24p override %s, VD fix %d (VSize %x rate %x AC %d / %d, want %d)\n",
               timer_a_changes, last_timer_a, photo_lv_24p() ? "on" : "off", photo_lv_fix_applied,
               *(volatile uint32_t *) M50_RAM_VSIZE, *(volatile uint32_t *) M50_RAM_ESYNC_RATE,
               ((volatile uint16_t *) M50_RAM_VD)[7], *(volatile uint32_t *) M50_RAM_AC,
               photo_lv_shutter_lines());
        uint32_t fdp = *(volatile uint32_t *) M50_FRAMEDATA_PTR;
        if (fdp >= 0x1000 && fdp < 0x40000000 && !(fdp & 1))
        {
            volatile uint16_t *fd = (volatile uint16_t *) fdp;
            printf("Photo LV: FrameData %x %x %x %x %x %x, expcode %x\n",
                   fd[0], fd[1], fd[2], fd[3], fd[4], fd[5], photo_lv_expcodes[photo_lv_expcode]);
        }
        printf("Photo LV: VD table entry %x, VD %x, m_VSize %x, angle AC %d\n",
               photo_lv_tab_entry ? *photo_lv_tab_entry : 0, ((volatile uint16_t *) M50_RAM_VD)[0],
               *(volatile uint32_t *) M50_RAM_VSIZE, photo_lv_shutter_lines());
        /* x5 test (2026-11-07): magnify, raw readout, recorded window, Canon seq mode/rate, timers, fps */
        printf("Photo LV: zoom x%d, raw %dx%d active %dx%d, window %dx%d at %d,%d, seq mode %d rate %d, timer A %x B %x, fps %d.%03d, frame skip %d\n",
               lv_dispsize, raw_info.width, raw_info.height,
               raw_info.active_area.x2 - raw_info.active_area.x1, raw_info.active_area.y2 - raw_info.active_area.y1,
               res_x, res_y, skip_x, skip_y,
               *(volatile uint32_t *) M50_VD_SEQ_MODE, *(volatile uint16_t *) M50_VD_SEQ_RATE,
               *(volatile uint32_t *) M50_FPS_TIMER_A, *(volatile uint32_t *) M50_FPS_TIMER_B,
               fps_get_current_x1000() / 1000, fps_get_current_x1000() % 1000, rec_frame_skip());
        timer_a_changes = 0;
    }
    /* for contrib/m50/report.py: which file, and the ML sensor gain it was shot with
     * (0 Canon, 1..7 ~ISO 100..6400, 8 probe, 9..11 Dual ISO, 12 auto at level a) */
    printf("Take file: %s gain %d a%d temp %d->%d\n", raw_movie_filename ? raw_movie_filename : "-", sensor_gain,
           sg_auto_level, take_temp_start, efic_temp);
    /* card speed actually achieved by this take (FIO_WriteFile time only) */
    printf("Take: %d frames, %d MB written, write time %d ms, %d MB/s\n",
           frame_count, (int)(written_total[card_index] >> 20), writing_time[card_index],
           writing_time[card_index] ? (int)((written_total[card_index] >> 10) * 1000 / writing_time[card_index] >> 10) : 0);
    /* for contrib/m50/report.py: write size -> card speed (MB/s), only buckets that were used */
    printf("Writes: <8MB %d %d, 8-16MB %d %d, 16-24MB %d %d, 24MB+ %d %d (count MB/s)\n",
           wst_n[0], wst_ms[0] ? wst_kb[0] / wst_ms[0] * 1000 / 1024 : 0,
           wst_n[1], wst_ms[1] ? wst_kb[1] / wst_ms[1] * 1000 / 1024 : 0,
           wst_n[2], wst_ms[2] ? wst_kb[2] / wst_ms[2] * 1000 / 1024 : 0,
           wst_n[3], wst_ms[3] ? wst_kb[3] / wst_ms[3] * 1000 / 1024 : 0);
    if (f)
        finish_chunk(f, card_index);
    /* only delete a file this take created: a take that stops before creating one (REC guard,
     * resolution change) used to delete the PREVIOUS clip, whose name was still here */
    if (!written_total[card_index] && created_file
        && raw_movie_filename != NULL)
    {
        FIO_RemoveFile(raw_movie_filename);
        raw_movie_filename[0] = '\0';
    }

    if (card_index == 0) // avoid cleaning up twice on dual slot cams
    {
        take_semaphore(settings_sem, 0);
        free_buffers();
        restore_bit_depth();
        give_semaphore(settings_sem);
        photo_lv_alloc = 0;

        /* don't rely on a Canon state change to reallocate (M50 has none here) */
        realloc_after_recording = 1;

        /* everything saved, we can unlock the buttons */
        gui_uilock(UILOCK_NONE);

        if (liveview_hacked)
        {
            hack_liveview(1);
        }

        /* re-enable powersaving  */
        powersave_permit();

        if (use_h264_proxy() && RECORDING_H264 &&
            get_current_dialog_handler() != &ErrCardForLVApp_handler)
        {
            /* stop H.264 recording */
            printf("Stopping H.264...\n");
            movie_end();
            while (RECORDING_H264) msleep(100);
            printf("H.264 stopped.\n");
        }

        ResumeLiveView();
        bmp_refresh_hold = 0;
        redraw();
        raw_recording_state = RAW_IDLE;
        mlv_rec_call_cbr(MLV_REC_EVENT_STOPPED, NULL);
    }
}

static REQUIRES(GuiMainTask)
void raw_start_stop()
{
    if (!RAW_IS_IDLE)
    {
        printf("Stopping raw recording...\n");
        raw_recording_state = RAW_FINISHING;
        beep();
    }
    else
    {
        printf("Starting raw recording...\n");
        /* raw_rec_task will change state to RAW_PREPARING */
        gui_stop_menu();
        task_create("raw_rec_task1", 0x19, 0x1200, raw_video_rec_task, (void*)0);

        if (card_spanning)
        { // Create second task for SD card
            task_create("raw_rec_task2", 0x1a, 0x1200, raw_video_rec_task, (void*)1);
        }
    }
}

static MENU_SELECT_FUNC(raw_playback_start)
{
    if (RAW_IS_IDLE)
    {
        if (raw_movie_filename == NULL
            || raw_movie_filename[0] == '\0')
        {
            bmp_printf(FONT_MED, 20, 50, "Please record a movie first.");
            return;
        }
        mlv_play_file(raw_movie_filename);
    }
}

static MENU_UPDATE_FUNC(raw_playback_update)
{
    if ((thunk)mlv_play_file == (thunk)ret_0)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "You need to load the mlv_play module.");
    
    if (raw_movie_filename != NULL
        && raw_movie_filename[0])
        MENU_SET_VALUE(raw_movie_filename + 17);
    else
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Record a video clip first.");
}


/* M50 quick setup: one menu item that sets the RAW options for the modes that work well
 * (2026-11-28 camera tests). Canon's own mode (photo / movie size / 5x) is still set on the
 * camera; the item says which one, and warns when the camera is not in it. */
/* 2026-11-30: reordered best first, with a rating; new config name so an old saved number
 * doesn't silently pick a different preset */
static CONFIG_INT("raw.preset2", raw_preset, 0);
#define RAW_PRESET_COUNT 19
#define PRESET_LL4K 18          /* 1080p 12-bit lossless in Canon's 4K movie mode (own encoder buffers, 2026-12-02) */
#define PRESET_T1 10            /* T1..T7: one-pick camera tests (2026-12-01), see RESOLUTION-TESTS.md */
#define PRESET_OGP 9            /* Open Gate 3x3 experiment */
/* rating shown on the panel and in the menu: BEST = every pixel read (1:1), runs continuously */
static const char *raw_preset_rating[RAW_PRESET_COUNT] =
    { "", "BEST", "BEST", "BEST", "MAX", "GOOD", "SOFT", "SOFT", "SOFT", "TEST",
      "BEST", "BEST", "MAX", "MAX", "TEST", "TEST", "TEST", "TEST", "BEST" };
/* the tests: Canon mode needed, width index, aspect index, format, photo LV fps index / 4K movie fps */
static const struct { int movie; int res; int aspect; int fmt; int fps; int m4k; const char *help; } raw_tests[8] = {
    { 0,  8, 4, OUTPUT_12BIT_LOSSLESS, 0, 0, "3072x1168 at 23.98, every pixel, 12-bit lossless. Continuous (tested 28 s). Photo M, 5x." },
    { 0, 10, 2, OUTPUT_12BIT_LOSSLESS, 9, 0, "4024x1168, the whole 5x band, at 15 fps. Continuous (tested 19 s). Photo M, 5x." },
    { 0, 10, 2, OUTPUT_12BIT_LOSSLESS, 8, 0, "4024x1168 at 20 fps: at the card limit (tested 14 s, no drops). Calm scenes. Photo M, 5x." },
    { 0,  9, 4, OUTPUT_12BIT_LOSSLESS, 0, 0, "3520x1168 at 23.98: just over the card speed (tested 33 s, buffer never filled). Photo M, 5x." },
    { 1,  6, 10, OUTPUT_10BIT_UNCOMPRESSED, 0, 0, "2560x1440 16:9 at Canon 23.98, every pixel, 10-bit: ~105 MB/s, card ~67: short takes (TEST). Movie 4K."},
    { 1,  7, 10, OUTPUT_10BIT_UNCOMPRESSED, 0, 2, "2880x1620 at 11.99 fps via Canon's own frame multiplier (TEST, new 2026-12-02). Movie 4K." },
    { 0,  4, 6, OUTPUT_12BIT_LOSSLESS, 6, 0, "60p slow motion with the shutter floor: no black bottom? Record 5 s." },
    { 0,  6, 10, OUTPUT_12BIT_LOSSLESS, 0, 0, "After Debug > 4K readout in photo: 2560x1440 1:1 lossless at 23.98. Record 10 s." },
};
/* rawdump module: arms the Open Gate 3x3 experiment (0 if rawdump is not loaded) */
extern WEAK_FUNC(ret_0) int rawdump_ogp_arm();

static void raw_preset_apply(int p)
{
    lossless_movie = 0;     /* movie-mode lossless is a test: every preset turns it off */
    /* data rates: lossless measured at ~45% of 12-bit (CRX f1 817280 B for 1.7 MB) at low ISO;
     * more at high ISO / busy scenes. The card writes 51-62 MB/s (Take: lines 2026-11-30). */
    int photo5x = 1;
    switch (p)
    {
        case 1: /* BEST: 2560x1090 (2.35:1) 1:1 from the x5 band, 12-bit lossless: ~45 MB/s */
            resolution_index_x = 6; aspect_ratio_index = 6;
            output_format = OUTPUT_12BIT_LOSSLESS;
            break;
        case 2: /* BEST: 1920x1080 1:1 from the x5 band, 12-bit lossless: ~34 MB/s, the safest */
            resolution_index_x = 4; aspect_ratio_index = 10;
            output_format = OUTPUT_12BIT_LOSSLESS;
            break;
        case 3: /* BEST: 1920x1080 1:1, 14-bit lossless (more shadow latitude): ~42 MB/s */
            resolution_index_x = 4; aspect_ratio_index = 10;
            output_format = OUTPUT_14BIT_LOSSLESS;
            break;
        case 4: /* MAX: 2880 wide 1:1, 2880x1168 (active height of the x5 band), 12-bit lossless:
                 * 3.2 MB/frame = ~72 MB/s, and the card did 72 (M30-2028, 16 s, 2026-11-30) */
            resolution_index_x = 7; aspect_ratio_index = 5;
            output_format = OUTPUT_12BIT_LOSSLESS;
            break;
        case 5: /* GOOD: 1:1 crop 1080p in Canon's 4K movie mode, 10-bit: 62 MB/s */
            photo5x = 0;
            resolution_index_x = 4; aspect_ratio_index = 10;
            output_format = OUTPUT_10BIT_UNCOMPRESSED;
            break;
        case 6: /* SOFT: Open Gate, whole 3:2 sensor, squeezed 5:3 (804 lines), 12-bit lossless */
            resolution_index_x = 5; aspect_ratio_index = 12;
            output_format = OUTPUT_12BIT_LOSSLESS;
            break;
        case 7: /* SOFT: 60p slow motion, 1x photo LV (Canon's native 59.94), 1920x490 (2.35:1
                 * desqueezed, 3x5), 12-bit lossless: ~39 MB/s. 1920x648 needed ~52 MB/s and
                 * filled the buffer (M29-1444/1445) */
            resolution_index_x = 4; aspect_ratio_index = 6;
            output_format = OUTPUT_12BIT_LOSSLESS;
            break;
        case PRESET_LL4K: /* BEST: 1080p 1:1 in Canon's 4K movie mode, 12-bit lossless ~40 MB/s
                           * (M02-1728: 351 frames until stopped; lossless.c own encoder buffers) */
            photo5x = 0;
            resolution_index_x = 4; aspect_ratio_index = 10;
            output_format = OUTPUT_12BIT_LOSSLESS;
            break;
        case 8: /* SOFT: full view 1080p in movie FHD (3x3), 10-bit: 62 MB/s */
            photo5x = 0;
            resolution_index_x = 4; aspect_ratio_index = 10;
            output_format = OUTPUT_10BIT_UNCOMPRESSED;
            break;
        case PRESET_OGP: /* TEST: Open Gate 3x3, full 3:2 sensor at 1 row in 3 (rawdump experiment) */
            allow_photo_lv = 1; photo_lv_fps = 0; photo_lv_vdfix = 0; photo_lv_expcode = 0;
            resolution_index_x = 5; res_x_fine = 0; aspect_ratio_index = 12;
            output_format = OUTPUT_12BIT_LOSSLESS;
            refresh_raw_settings(1);
            /* 2026-12-01 (M01-0752): the edited lists don't change the sensor's rows, every frame
             * repeats at row 840 (stretched, purple strip). Not armed until the rows really change;
             * rawdump's Debug items still run the experiment. */
            NotifyBox(5000, "Open Gate 3x3 doesn't work yet (picture repeats). Use OpenGate.");
            return;
        default:
            if (p >= PRESET_T1 && p < PRESET_T1 + (int) COUNT(raw_tests))
            {
                int t = p - PRESET_T1;
                photo5x = !raw_tests[t].movie;
                resolution_index_x = raw_tests[t].res;
                aspect_ratio_index = raw_tests[t].aspect;
                output_format = raw_tests[t].fmt;
                movie4k_fps = raw_tests[t].m4k;
                /* the lossless encoder takes one CRX tile, at most 4088 wide (lossless.c M50_ONE_TILE_W),
                 * and 4088x1168 exactly fills its 9549568-byte input buffer */
                res_x_fine = (raw_tests[t].res == 10) ? -8 : 0;
                if (photo5x)
                {
                    allow_photo_lv = 1; photo_lv_vdfix = 0; photo_lv_expcode = 0;
                    photo_lv_fps = raw_tests[t].fps;
                }
                refresh_raw_settings(1);
                return;
            }
            return;
    }
    movie4k_fps = 0;        /* the normal presets run Canon's own 4K frame rate */
    if (p == PRESET_LL4K) lossless_movie = 1;
    res_x_fine = 0;
    if (photo5x)
    {
        allow_photo_lv = 1; photo_lv_vdfix = 0; photo_lv_expcode = 0;
        photo_lv_fps = (p == 7) ? 6 : 0;    /* 59.94 for slow motion, else 23.976 */
    }
    refresh_raw_settings(1);
}

/* ---- "M50 Tests": a few buttons, the rest of ML's menus hidden while testing (2026-12-02) ----
 * 1 lossless in photo mode with the encoder log (what normal looks like)
 * 2 lossless in 4K movie mode with the encoder log (where it stops)
 * 3 Canon's 4K readout in photo mode (T8): rawdump's arm, then the T8 preset
 * Hiding uses shidden (not saved in the menu config), undone by "Show full menu". */
extern WEAK_FUNC(ret_0) int rawdump_k4_go();
extern WEAK_FUNC(ret_0) int rawdump_k4_state();
extern WEAK_FUNC(ret_0) int rawdump_algs_go();
static CONFIG_INT("raw.testui", test_ui, 1);
static CONFIG_INT("raw.test.k4size", test_k4_size, 1);     /* 0 1920x1080, 1 2240x1260, 2 2560x1440 */
static void test_k4_preset()
{
    raw_video_enabled = 1;
    raw_preset = PRESET_T1 + 7; raw_preset_apply(raw_preset);
    resolution_index_x = 4 + COERCE(test_k4_size, 0, 2);   /* 1920 / 2240 / 2560, 16:9 */
    aspect_ratio_index = 10;
    refresh_raw_settings(1);
}
static struct menu_entry test_menu[];
#define TEST_HIDE_MAX 600
static struct menu_entry *test_hidden[TEST_HIDE_MAX];
static int test_nhidden = 0;

static void test_ui_apply(int on)
{
    struct menu *mine = test_menu[0].parent_menu;
    if (!mine) return;
    if (!on)
    {
        for (int i = 0; i < test_nhidden; i++) test_hidden[i]->shidden = 0;
        test_nhidden = 0;
        return;
    }
    struct menu *m = mine;
    while (m->prev) m = m->prev;
    for (; m; m = m->next)
    {
        if (m == mine || IS_SUBMENU(m)) continue;
        for (struct menu_entry *e = m->children; e; e = e->next)
            if (!e->shidden && test_nhidden < TEST_HIDE_MAX) { e->shidden = 1; test_hidden[test_nhidden++] = e; }
    }
    select_menu_by_name("M50 Tests", test_menu[0].name);
}

static void test_ui_task()
{
    msleep(4000);           /* after every module has added its menus */
    if (test_ui) test_ui_apply(1);
}

/* silent module (Shoot -> Silent Picture): half-press takes a DNG of the LiveView raw frame */
static int silent_on()
{
    int v = menu_get_value_from_script("Shoot", "Silent Picture");
    return v == INT_MIN ? -1 : v;
}

static void silent_set(int on)
{
    if (silent_on() < 0) return;
    menu_set_value_from_script("Shoot", "Silent Picture", on);
}

static MENU_SELECT_FUNC(test_silent)
{
    if (!RAW_IS_IDLE) return;
    int v = silent_on();
    if (v < 0) { NotifyBox(5000, "silent.mo is not loaded (ML/MODULES)."); return; }
    silent_set(!v);
    if (!v)
    {
        raw_video_enabled = 0;      /* one raw user at a time; the video tests turn it back on */
        NotifyBox(6000, "Silent photo ON: half-press = DNG of the LiveView frame. RAW video off.");
    }
    else NotifyBox(3000, "Silent photo OFF.");
}

static MENU_UPDATE_FUNC(test_silent_update)
{
    int v = silent_on();
    MENU_SET_VALUE(v < 0 ? "not loaded" : v ? "ON" : "OFF");
    if (v > 0) MENU_SET_WARNING(MENU_WARN_INFO, "Half-press: photo M 1x = whole view (soft); 5x or 4K arm = 1:1 crop.");
}

static MENU_SELECT_FUNC(test_lossless_photo)
{
    if (!RAW_IS_IDLE) return;
    silent_set(0);
    raw_video_enabled = 1;
    raw_preset = 6; raw_preset_apply(6);                    /* Open Gate, 12-bit lossless, photo 1x */
    rawdump_algs_go();
    NotifyBox(6000, "Test 1: photo M, 1x. Press REC, record 5 s, stop.");
}

static MENU_SELECT_FUNC(test_lossless_movie)
{
    if (!RAW_IS_IDLE) return;
    silent_set(0);
    raw_video_enabled = 1;
    raw_preset = PRESET_LL4K; raw_preset_apply(PRESET_LL4K);   /* 1080p 1:1 lossless in 4K movie mode */
    rawdump_algs_go();
    if (!is_movie_mode())
    {
        NotifyBox(6000, "Test 2: switch to movie mode, Canon size 4K, then press again.");
        return;
    }
    NotifyBox(8000, "Test 2 ready. REC 5 s, stop. Frozen: battery out, restart.");
}

static MENU_SELECT_FUNC(test_k4)
{
    if (!RAW_IS_IDLE) return;
    silent_set(0);
    if (rawdump_k4_state() == 2)
    {
        /* armed: this press only picks the record settings (again) */
        test_k4_preset();
        NotifyBox(6000, "4K photo set: %s lossless. Press REC, record 10 s.",
                  test_k4_size == 0 ? "1920x1080" : test_k4_size == 2 ? "2560x1440" : "2240x1260");
        return;
    }
    if (!rawdump_k4_go()) NotifyBox(5000, "rawdump module is not loaded (Modules tab).");
    test_k4_preset();
}

static MENU_UPDATE_FUNC(test_k4_update)
{
    switch (rawdump_k4_state())
    {
        case 0:
            MENU_SET_VALUE("step 1");
            MENU_SET_WARNING(MENU_WARN_ADVICE, "Movie mode, Canon size 4K, ML ISO off (panel ISO Canon/auto). Then press.");
            break;
        case 1:
            MENU_SET_VALUE("step 2");
            MENU_SET_WARNING(MENU_WARN_ADVICE, "Now photo M, 1x, press again. Then Playback, half-press back.");
            break;
        default:
            MENU_SET_VALUE("ARMED");
            MENU_SET_WARNING(MENU_WARN_ADVICE, "Playback, half-press back. If it runs: REC 10 s. Stuck: battery out.");
            break;
    }
}

static MENU_SELECT_FUNC(test_ui_toggle)
{
    test_ui = !test_ui;
    test_ui_apply(test_ui);
}

static struct menu_entry test_menu[] = {
    {
        .name   = "1 Lossless photo",
        .select = test_lossless_photo,
        .help   = "Normal case: Open Gate 12-bit lossless in photo mode, with the encoder log.",
        .help2  = "Photo M, 1x. Press, then REC 5 s.",
    },
    {
        .name   = "2 Lossless 4K movie",
        .select = test_lossless_movie,
        .help   = "1080p lossless in Canon's 4K movie mode (blocked so far), with the encoder log.",
        .help2  = "Movie mode, Canon 4K: press, then REC 10 s. Frozen: battery out, restart.",
    },
    {
        .name   = "3 4K readout in photo",
        .select = test_k4,
        .update = test_k4_update,
        .help   = "Canon's 4K readout in photo mode (lossless works there): 2560x1440 1:1 at 24.",
        .help2  = "Press in movie 4K, press again in photo M 1x, Playback + half-press, REC 10 s.",
    },
    {
        .name   = "3 size",
        .priv   = &test_k4_size,
        .max    = 2,
        .choices = CHOICES("1920x1080", "2240x1260", "2560x1440"),
        .help   = "Size for test 3 (lossless, 1:1 from the 4K readout, 24 fps).",
        .help2  = "1080p ~39 MB/s and 2240x1260 ~53 MB/s should run on; 2560x1440 ~70 MB/s: a few seconds.",
    },
    {
        .name   = "Silent photo",
        .select = test_silent,
        .update = test_silent_update,
        .help   = "Photos without the shutter moving: half-press saves a DNG of the LiveView frame.",
        .help2  = "Size = the current readout: 1x whole view (soft), 5x band or 4K arm (1:1, sharp).",
    },
    {
        .name   = "Card write size",
        .priv   = &crx_min_write,
        .max    = 2,
        .choices = CHOICES("1 frame", "8 MB", "16 MB"),
        .help   = "Lossless: how much to collect before each card write. Bigger = faster card.",
        .help2  = "Was 1 frame: 61 MB/s; 8-16 MB writes ran 75 MB/s (M02-1732). Waits only with 4+ free slots.",
    },
    {
        .name   = "Show full menu",
        .priv   = &test_ui,
        .max    = 1,
        .select = test_ui_toggle,
        .choices = CHOICES("ON", "OFF"),
        .help   = "OFF here = tests only (ML's other menus hidden). Press to switch.",
    },
};

static MENU_SELECT_FUNC(raw_preset_select)
{
    if (!RAW_IS_IDLE) return;
    menu_numeric_toggle(&raw_preset, delta, 0, RAW_PRESET_COUNT - 1);
    raw_preset_apply(raw_preset);
}

static MENU_UPDATE_FUNC(raw_preset_update)
{
    int wide = raw_info.width > 3000;           /* 1:1 readouts: 4K movie or x5 */
    int need5x = 0;
    switch (raw_preset)
    {
        case 0:
            MENU_SET_HELP("Pick a preset. BEST = every pixel read, sharpest. SOFT = skips lines.");
            return;
        case 1:
            MENU_SET_HELP("Sharpest wide image: 2560x1090 cinema 2.35:1, 12-bit lossless, ~45 MB/s.");
            need5x = 1; break;
        case 2:
            MENU_SET_HELP("Sharp 1080p 16:9, 12-bit lossless, ~34 MB/s: most card headroom.");
            need5x = 1; break;
        case 3:
            MENU_SET_HELP("Sharp 1080p 16:9, 14-bit lossless: most room to grade shadows. ~42 MB/s.");
            need5x = 1; break;
        case 4:
            MENU_SET_HELP("Biggest: 2880x1168, ~72 MB/s. Ran 16 s fine (M30-2028); may stop on a slow card.");
            need5x = 1; break;
        case 5:
            MENU_SET_HELP("Movie mode, Canon movie size 4K 23.98. 1:1 crop, 10-bit, 62 MB/s.");
            if (!is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch to movie mode, Canon movie size 4K.");
            else if (lv && !wide) MENU_SET_WARNING(MENU_WARN_ADVICE, "Set Canon movie size to 4K (no magnify).");
            return;
        case 6:
            MENU_SET_HELP("Whole sensor 3:2, but 1 row in 5: soft, moire. Stretch 1.67x in post.");
            if (is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch the camera to photo mode (M).");
            return;
        case 7:
            MENU_SET_HELP("59.94 fps for 2.5x slow motion. 1 row in 5: soft. Stretch 1.67x in post.");
            if (is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch the camera to photo mode (M).");
            else if (lv && lv_dispsize > 1) MENU_SET_WARNING(MENU_WARN_ADVICE, "Leave magnify (x5 tops out at 29.97).");
            return;
        case PRESET_LL4K:
            MENU_SET_HELP("Movie mode, Canon size 4K. 1080p 1:1, 12-bit lossless, ~40 MB/s. New: restart if it stalls.");
            if (!is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch to movie mode, Canon movie size 4K.");
            else if (lv && !wide) MENU_SET_WARNING(MENU_WARN_ADVICE, "Set Canon movie size to 4K (no magnify).");
            return;
        case 8:
            MENU_SET_HELP("Movie mode, Canon movie size FHD. Whole 16:9 view, 1 row in 3: soft.");
            if (!is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch to movie mode, Canon movie size FHD.");
            else if (lv && wide) MENU_SET_WARNING(MENU_WARN_ADVICE, "Set Canon movie size to FHD (this is 4K).");
            return;
        default:
            if (raw_preset >= PRESET_T1 && raw_preset < PRESET_T1 + (int) COUNT(raw_tests))
            {
                int t = raw_preset - PRESET_T1;
                MENU_SET_HELP("%s", raw_tests[t].help);
                if (raw_tests[t].movie)
                {
                    if (!is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch to movie mode, Canon movie size 4K.");
                    else if (lv && !wide) MENU_SET_WARNING(MENU_WARN_ADVICE, "Set Canon movie size to 4K.");
                    else if (m4k_n_failed && movie4k_fps == 2)
                        MENU_SET_WARNING(MENU_WARN_ADVICE, "x2 frame patch failed (no free patch page): panel ISO to Canon/auto, restart.");
                    else if ((m4k_entry || m4k_n_on) && !m4k_ready)
                        MENU_SET_WARNING(MENU_WARN_ADVICE, "Now set Canon movie size to FHD, then back to 4K: applies the frame rate.");
                    return;
                }
                if (t == 6 || t == 7)
                {
                    if (is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch the camera to photo mode (M).");
                    else if (lv && lv_dispsize > 1) MENU_SET_WARNING(MENU_WARN_ADVICE, "Leave magnify (1x).");
                    return;
                }
                need5x = 1;
            }
            break;
        case PRESET_OGP:
            MENU_SET_HELP("Not working yet: the sensor still sends 838 rows, so the picture repeats.");
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Off for now (2026-12-01 test). Use the OpenGate preset.");
            return;
    }
    if (need5x)
    {
        if (is_movie_mode()) MENU_SET_WARNING(MENU_WARN_ADVICE, "Switch the camera to photo mode (M), manual focus.");
        else if (lv && lv_dispsize == 1) MENU_SET_WARNING(MENU_WARN_ADVICE, "Press magnify for 5x. The outline shows the recorded area.");
    }
}

static MENU_UPDATE_FUNC(timelapse_update)
{
    int ms = TIMELAPSE_MS;
    if (!ms) return;
    /* 1 minute of shooting = 60000/ms frames = that / 24 s of video */
    int per_min = 60000 / ms;
    MENU_SET_RINFO("1 min = %d.%ds video", per_min / 24, (per_min % 24) * 10 / 24);
    if (shooting_mode != SHOOTMODE_M || lens_info.raw_iso == 0)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Set M mode, manual ISO and WB, or the timelapse will flicker.");
}

/* M50 sensor gain TEST (2026-11-29, ISOFIND.TXT): CMOS reg 0x2d is the analog gain, 7 levels
 * 3, 11113, .. 66663 (one digit per channel group), with 0x33 / 0x34..0x37 switched alongside.
 * Canon's LV auto-brightness drives it (it moved with shutter at fixed ISO too). ROM 0xe0b3a93c
 * holds 5 tables of 7 (0x2d, 0x33) pairs: levels 0..6 only (= ISO 100..6400 analog, 1 stop each,
 * presumably); the table at 0xe0b3aa1c lowers one digit at high gain (44040 / 33 1131): per
 * channel-group gain, i.e. the sensor can do Dual-ISO-like mixed gains. The values sit
 * in the accum list P + mode * 0x6c + 0x2f14 (P = *(0xeedc + 0x18), mode from SensorMode) and go
 * to the sensor via FUN_e0824d02 (list of (reg << 22) | value, 0xffffffff ends it).
 * Here: patch Canon's gain table so every step is our gain (see the no-flash note below).
 * RAM only, not saved: a restart (or "Canon") gives Canon its gain back. */
static int sensor_gain = 0;     /* 0 = Canon, 1..7 = level 0..6 */
static int sensor_gain_sends = 0;
static const uint32_t sg_34[7] = { 0x1111, 0x1111, 0x1010, 0xf0f, 0xf0f, 0xf0f, 0xe0e };
/* A gain setting = 4 digits of 0x2d (one per channel group, bits 4..19; Canon's own mixed entry
 * 044040 shows they can differ) + 0x33, which follows the digits one nibble each (digit <= 2 ->
 * 3, else 1: 3333 / 1111 / Canon's 1131 for 4404) + the 0x34..0x37 set of one step (Canon uses
 * the high step's set for its mixed entry).
 * Dual ISO probe (choice 8): which digit drives which sensor lines? It holds each pattern for
 * 1 s, cycling; one take + contrib/m50/dualiso_probe.py on the PC shows it.
 * Dual ISO (9..11): digits A,B at the base gain, C,D at the high gain, like ML's 200D
 * dual_iso ("0xRRR ABCD 0", alternate ISO in C,D). The probe confirms that mapping. */
static int sg_auto_level;   /* (tentative definition above) */
static const uint16_t sg_probe_nib[6] = { 0x0000, 0x4000, 0x0400, 0x0040, 0x0004, 0x4444 };
static const uint16_t sg_dual_nib[3] = { 0x0033, 0x0044, 0x1144 };   /* 100/800, 100/1600, 200/1600 */

static uint32_t sg_nib_33(uint32_t nib)
{
    uint32_t v = 0;
    for (int d = 0; d < 4; d++)
        v |= (((nib >> (d * 4)) & 15) <= 2 ? 3u : 1u) << (d * 4);
    return v;
}

static int sg_nib_max(uint32_t nib)
{
    int m = 0;
    for (int d = 0; d < 4; d++) m = MAX(m, (int) ((nib >> (d * 4)) & 15));
    return MIN(m, 6);
}

/* the gain the sensor should get now: 0 = leave Canon's. nib = 4 digits, step = 0x34.. set */
static int sg_setting(uint32_t *nib, int *step)
{
    if (sensor_gain >= 1 && sensor_gain <= 7)
        *nib = 0x1111 * (sensor_gain - 1);
    else if (sensor_gain == SG_PROBE)
        *nib = sg_probe_nib[(get_ms_clock() / 1000) % 6];
    else if (sensor_gain > SG_PROBE && sensor_gain < SG_AUTO)
        *nib = sg_dual_nib[sensor_gain - SG_PROBE - 1];
    else if (sensor_gain == SG_AUTO)
        *nib = 0x1111 * sg_auto_level;
    else
        return 0;
    *step = sg_nib_max(*nib);
    return 1;
}

static int sg_values(uint32_t *v2d, uint32_t *v33, uint32_t *v34)
{
    uint32_t nib; int step;
    if (!sg_setting(&nib, &step)) return 0;
    *v2d = (nib << 4) | 3;
    *v33 = sg_nib_33(nib);
    *v34 = sg_34[step];
    return 1;
}

int raw_sensor_gain_is_dual()
{
    return sensor_gain > SG_PROBE && sensor_gain < SG_AUTO;
}

/* ML auto gain: keep the brightest 0.5 % of the recorded area 0.7..3 stops under clipping
 * (exposure assistant numbers; up a level above 3 stops of room), 1 stop at a time, every 1.5 s at most,
 * only while idle: a take keeps the level it started with, so the clip never pumps. */
static int expo_room_x10, expo_clip_x10, expo_valid;
static void sg_auto_step()
{
    static int last_ms = 0;
    if (sensor_gain != SG_AUTO || !RAW_IS_IDLE || !expo_valid) return;
    int now = get_ms_clock();
    if (now - last_ms < 1500) return;
    int g = sg_auto_level;
    if ((expo_room_x10 < 7 || expo_clip_x10 > 3) && g > 0) g--;
    else if (expo_room_x10 > 20 + 10 && g < 6) g++;      /* > 3 stops of room: one up */
    if (g != sg_auto_level)
    {
        sg_auto_level = g;
        last_ms = now;
        expo_valid = 0;     /* wait for a fresh measurement at the new level */
    }
}

#define SG_CMOS_WRITE_LIST 0xe0824d03
#define SG_W(reg, val) ((((uint32_t) (reg)) << 22) | ((val) & 0x3fffff))
static uint32_t sg_saved[6];
static int sg_have_saved = 0;
static uint32_t sg_list[8];

/* No-flash version (2026-11-30, ROM0 RE): Canon builds the gain part of the accum list in
 * FUN_e0824612, from
 *   - the ROM gain table 0xe0b3a93c (5 sections x 7 steps of {0x2d, 0x33} words), and
 *   - 7 RAM arrays of 7 pointers at 0x8b918 + k * 0x1c, each pointing to 4 words for
 *     0x34..0x37, indexed by the same gain step.
 * Canon's auto gain only picks a step. So: make every step of the ROM table say our gain (one
 * MMU data patch, no code hook) and point every RAM pointer at our step's 0x34..0x37 set
 * (plain RAM writes, no MMU). Whatever step Canon picks, the sensor gets our gain: no flash.
 * Two 64k ROM pages can be remapped (ML_MMU_REMAP_PAGES, platform/M50.110/internals.h): this
 * table + rawdump's readout hook fit together. If others (Open Gate tests) hold both, the table
 * patch fails and the 20 ms re-send below is the fallback.
 * Still photos taken while this is on get the ML gain too. */
#define SG_TAB 0xe0b3a93c
#define SG_TAB_N 35
#define SG_PTRS 0x8b918
static int sg_tab_on = 0, sg_tab_err = 0, sg_ptr_on = 0;
static uint32_t sg_tab_2d = 0;                /* 0x2d nibble pattern currently in the table */
static uint32_t sg_ptr_saved[49];

static int sg_ptr_ok(uint32_t p)
{
    if (p & 3) return 0;
    /* 2026-11-30 on camera: Canon's are uncached RAM (0x40d1fba8 = 0xd1fba8 | 0x40000000) */
    if (!((p >= 0x1000 && p < 0x80000000) || (p >= 0xe0000000 && p < 0xe2000000))) return 0;
    for (int i = 0; i < 4; i++)
        if (((volatile uint32_t *) p)[i] > 0x3fffff) return 0;
    return 1;
}

/* point all 7 steps of each companion array at step g (g < 0: give Canon's back).
 * Canon may refill these arrays (mode change): an entry that no longer holds what ML wrote is
 * Canon's again, so it is re-read before writing and never "restored" over. */
static int sg_ptr_g = -1;
static void sg_ptr_set(int g)
{
    volatile uint32_t *a = (volatile uint32_t *) SG_PTRS;
    if (sg_ptr_on)
    {
        /* entries Canon rewrote since: take them as Canon's new values */
        for (int i = 0; i < 49; i++)
            if (a[i] != sg_ptr_saved[(i / 7) * 7 + sg_ptr_g] && sg_ptr_ok(a[i]))
                sg_ptr_saved[i] = a[i];
    }
    if (g < 0)
    {
        if (sg_ptr_on)
            for (int i = 0; i < 49; i++)
                if (a[i] == sg_ptr_saved[(i / 7) * 7 + sg_ptr_g])
                    a[i] = sg_ptr_saved[i];
        sg_ptr_on = 0;
        sg_ptr_g = -1;
        return;
    }
    if (!sg_ptr_on)
    {
        for (int i = 0; i < 49; i++)
        {
            if (!sg_ptr_ok(a[i]))
            {
                /* expected since 2026-11-30 (the arrays aren't what the RE suggested; the table
                 * patch alone gives no-flash ISO): say it once per boot, not on every change */
                static int said = 0;
                if (!said++) printf("Sensor gain: companion pointer %d = %x unexpected, left alone (once)\n", i, a[i]);
                return;
            }
            sg_ptr_saved[i] = a[i];
        }
    }
    for (int k = 0; k < 7; k++)
        for (int i = 0; i < 7; i++)
            a[k * 7 + i] = sg_ptr_saved[k * 7 + g];
    sg_ptr_on = 1;
    sg_ptr_g = g;
}

/* write the 0x2d digits (bits 4..19, low flag nibble kept per entry) and 0x33 into every step */
static int sg_tab_set(uint32_t nib2d, uint32_t v33)
{
    static uint8_t ov[SG_TAB_N * 8], nv[SG_TAB_N * 8];
    if (sg_tab_on && sg_tab_2d == nib2d) return 0;
    if (sg_tab_on) { unpatch_memory(SG_TAB); sg_tab_on = 0; }
    memcpy(ov, (void *) SG_TAB, sizeof(ov));
    memcpy(nv, ov, sizeof(nv));
    for (int i = 0; i < SG_TAB_N; i++)
    {
        uint32_t *w = (uint32_t *) nv + i * 2;
        if ((w[0] >> 22) != 0x2d || (w[1] >> 22) != 0x33) return -100 - i;
        w[0] = (w[0] & ~0xffff0u) | ((nib2d & 0xffff) << 4);
        w[1] = (0x33 << 22) | v33;
    }
    struct patch p = { .addr = (uint8_t *) SG_TAB, .old_values = ov, .new_values = nv,
                       .size = sizeof(nv), .description = "mlv_lite: sensor gain table",
                       .is_instruction = 0 };
    int err = apply_patches(&p, 1);
    if (!err) { sg_tab_on = 1; sg_tab_2d = nib2d; }
    return err;
}

static void sg_tab_off()
{
    if (sg_tab_on) unpatch_memory(SG_TAB);
    sg_tab_on = 0;
    sg_ptr_set(-1);
}

static volatile uint32_t *sg_find_list()
{
    uint32_t P = *(volatile uint32_t *) (0xeedc + 0x18);
    uint32_t smode = *(volatile uint32_t *) (0xef24 + 8);
    if (P < 0x1000 || P >= 0x60000000 || smode >= 14) return 0;
    uint32_t mode = *(volatile uint32_t *) (0xe0b3ab64 + smode * 4 + 0xa8);
    if (mode >= 14) return 0;
    return (volatile uint32_t *) (P + mode * 0x6c + 0x2f14);
}

/* index of reg in the accum list, -1 if absent */
static int sg_idx(volatile uint32_t *l, int reg)
{
    for (int i = 0; i < 27; i++)
    {
        if (l[i] == 0xffffffff) return -1;
        if ((int)(l[i] >> 22) == reg) return i;
    }
    return -1;
}

static void sg_apply(volatile uint32_t *l, const uint32_t v[6])
{
    static const int regs[6] = { 0x2d, 0x33, 0x34, 0x35, 0x36, 0x37 };
    int n = 0;
    for (int k = 0; k < 6; k++)
    {
        int i = sg_idx(l, regs[k]);
        if (i < 0) continue;
        l[i] = SG_W(regs[k], v[k]);
        sg_list[n++] = l[i];
    }
    sg_list[n] = 0xffffffff;
    if (n) ((void (*)(uint32_t *)) SG_CMOS_WRITE_LIST)(sg_list);
    sensor_gain_sends++;
}

static void sensor_gain_task()
{
    int last = 0;
    uint32_t last_nib = 0xffffffff;
    TASK_LOOP
    {
        msleep((sensor_gain && !sg_tab_on) || sensor_gain == SG_PROBE ? 20 : 200);
        if (!is_camera("M50", "*")) break;

        if (!sensor_gain)
        {
            if (last)
            {
                sg_tab_off();
                volatile uint32_t *l = sg_find_list();
                if (l && sg_have_saved) sg_apply(l, sg_saved);
                printf("Sensor gain: back to Canon (2d=%x)\n", sg_saved[0]);
                last = 0; last_nib = 0xffffffff;
            }
            continue;
        }

        volatile uint32_t *l = (lv && !gui_menu_shown()) || sensor_gain != last ? sg_find_list() : 0;
        if (!l) continue;
        int i2d = sg_idx(l, 0x2d);
        if (i2d < 0) continue;

        if (!last)
        {
            /* remember Canon's values to give back */
            static const int regs[6] = { 0x2d, 0x33, 0x34, 0x35, 0x36, 0x37 };
            for (int k = 0; k < 6; k++)
            {
                int i = sg_idx(l, regs[k]);
                sg_saved[k] = i >= 0 ? (l[i] & 0x3fffff) : 0;
            }
            sg_have_saved = 1;
        }

        sg_auto_step();
        uint32_t nib; int step;
        if (!sg_setting(&nib, &step)) { last = sensor_gain; continue; }
        uint32_t w2d = (nib << 4) | 3, w33 = sg_nib_33(nib), w34 = sg_34[step];

        if (nib != last_nib)
        {
            /* make every step of Canon's table / companion pointers say this gain.
             * Not for the probe: it changes every second, also mid-take, and each table
             * patch syncs caches on both cores; the probe just sends (a plain wall does
             * not make Canon's auto gain move anyway). */
            if (sensor_gain == SG_PROBE) { sg_tab_off(); sg_tab_err = 0; }
            else
            {
                sg_tab_err = sg_tab_set(nib, w33);
                sg_ptr_set(step);
            }
            if (sensor_gain != last || sensor_gain != SG_PROBE)
                printf("Sensor gain: %s 2d digits %04x (Canon had %x), table %s (%d), companions %s, SensorMode %d\n",
                       sensor_gain == SG_PROBE ? "Dual ISO probe" : raw_sensor_gain_is_dual() ? "Dual ISO" : "level",
                       nib, l[i2d] & 0x3fffff, sg_tab_on ? "patched" : "FAILED", sg_tab_err,
                       sg_ptr_on ? "set" : "left", *(volatile uint32_t *) (0xef24 + 8));
        }
        /* Canon only re-reads the table when its step changes: push ours now, and again
         * whenever the list holds something else (fallback when the table patch failed) */
        if (nib != last_nib || (l[i2d] & 0xffff0) != (w2d & 0xffff0))
        {
            uint32_t v[6] = { w2d, w33, w34, w34, w34, w34 };
            /* keep the entry's own flag nibble */
            v[0] = (w2d & ~0xfu) | (l[i2d] & 0xf);
            sg_apply(l, v);
        }
        last = sensor_gain;
        last_nib = nib;
    }
}

/* ISO sweep: one short take per ML gain level (~ISO 100 .. 6400) of whatever the camera points at,
 * so contrib/m50/card.sh report --stops can measure what each level really is. Takes are started
 * and stopped with fake REC presses through the normal REC path, so every guard applies. Photo LV
 * only, idle only; nothing is drawn mid-take (status goes to the console). */
static volatile int iso_sweep_running = 0;
static void iso_sweep_task()
{
    int saved = sensor_gain;
    iso_sweep_running = 1;
    printf("ISO sweep: start\n");
    gui_stop_menu();
    msleep(1500);
    for (int g = 1; g <= 7 && iso_sweep_running; g++)
    {
        if (!lv || is_movie_mode() || !raw_video_enabled || !RAW_IS_IDLE) { printf("ISO sweep: not ready, stop\n"); break; }
        if (raw_info.height == 0 || raw_info.height == 1164 || raw_info.height == 2202) { printf("ISO sweep: LV raw %dx%d, stop\n", raw_info.width, raw_info.height); break; }
        sensor_gain = g;
        msleep(2500);                         /* table patch + a few frames at the new gain */
        module_send_keypress(MODULE_KEY_REC);
        int t0 = get_ms_clock();
        while (!RAW_IS_RECORDING && get_ms_clock() - t0 < 5000) msleep(50);
        if (!RAW_IS_RECORDING) { printf("ISO sweep: take %d did not start, stop\n", g); break; }
        t0 = get_ms_clock();
        while (RAW_IS_RECORDING && frame_count < 36 && get_ms_clock() - t0 < 4000) msleep(50);
        if (RAW_IS_RECORDING) module_send_keypress(MODULE_KEY_REC);
        t0 = get_ms_clock();
        while (!RAW_IS_IDLE && get_ms_clock() - t0 < 30000) msleep(100);
        if (!RAW_IS_IDLE) { printf("ISO sweep: take %d did not stop, stop\n", g); break; }
        printf("ISO sweep: ~ISO %d done\n", 100 << (g - 1));
        msleep(1000);
    }
    sensor_gain = saved;
    iso_sweep_running = 0;
    printf("ISO sweep: end\n");
    NotifyBox(4000, "ISO sweep done: card.sh report --stops on the PC");
}

static MENU_SELECT_FUNC(iso_sweep_start)
{
    if (iso_sweep_running) { iso_sweep_running = 0; return; }   /* second press: stop after this take */
    if (!lv || is_movie_mode() || !raw_video_enabled || !RAW_IS_IDLE)
    {
        NotifyBox(3000, "ISO sweep: photo mode, LiveView, RAW video on");
        return;
    }
    task_create("iso_sweep", 0x1e, 0x1000, iso_sweep_task, 0);
}

static MENU_UPDATE_FUNC(iso_sweep_update)
{
    MENU_SET_VALUE(iso_sweep_running ? "running (select to stop)" : "");
    MENU_SET_WARNING(MENU_WARN_INFO, "7 takes of ~1.5 s, ISO 100..6400, ~25 s. Keep camera and scene still; nothing should clip at 6400.");
}

static MENU_UPDATE_FUNC(sensor_gain_update)
{
    if (sensor_gain == SG_PROBE)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Probe: record a 10 s lossless take of an evenly lit wall, then set Canon (auto).");
    else if (sensor_gain == SG_AUTO)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "ML auto: now ~ISO %d. Steps 1 stop at a time while idle; holds during takes. %s",
                         100 << sg_auto_level, sg_tab_on ? "" : "Table busy: may flash.");
    else if (raw_sensor_gain_is_dual())
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Dual ISO TEST: lines alternate gain; convert with card.sh import --dual. %s",
                         sg_tab_on ? "Table patched." : "Table busy: may flash.");
    else if (sensor_gain)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "TEST: %s, %d sends. Restart or Canon (auto) undoes.",
                         sg_tab_on ? (sg_ptr_on ? "no-flash table in" : "table in, companions left")
                                   : sg_tab_err ? "table busy (ML patch slots full, rawdump test?): re-send mode, may flash" : "starting",
                         sensor_gain_sends);
}

static MENU_UPDATE_FUNC(photo_lv_shutter_update)
{
    if (!lv || !photo_lv_24p()) return;
    int floor = photo_lv_min_ac();
    if (!floor) return;
    int min_x10 = floor * 3600 / (photo_lv_timer_b_now() + 1);
    if (photo_lv_shutter)
    {
        int want = photo_lv_angle_x10[COERCE(photo_lv_shutter, 0, COUNT(photo_lv_angle_x10) - 1)];
        if (want < photo_lv_angle_used_x10())
            MENU_SET_WARNING(MENU_WARN_INFO, "Using %d deg here: shorter leaves the bottom of the frame black.", photo_lv_angle_used_x10() / 10);
    }
    else
        MENU_SET_WARNING(MENU_WARN_INFO, "Canon's choice, but at least %d deg here (shorter = black bottom rows).", (min_x10 + 9) / 10);
}

static MENU_UPDATE_FUNC(photo_lv_fps_update)
{
    if (photo_lv_fps == PHOTO_LV_FPS_OFF) return;
    int want = photo_lv_fps_x1000[PHOTO_LV_FPS_IDX];
    int now = rec_fps_x1000();
    if (lv && !is_movie_mode() && photo_lv_tab_entry && now + 50 < want)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "This readout tops out at %d.%02d fps (rows / crop): capped.",
                         now / 1000, now % 1000 / 10);
    else if (want > 30000)
        MENU_SET_WARNING(MENU_WARN_INFO, "Slow motion: plays at %d fps; conform to 23.976 in the editor for %d.%dx slow-mo.",
                         want / 1000, want / 23976, (want % 23976) * 10 / 23976);
    else if (want < 23000)
        MENU_SET_WARNING(MENU_WARN_INFO, "Experimental low rate: check the clip for a dark band at the bottom.");
}

static struct menu_entry raw_video_menu[] =
{
    {
        .name = "RAW video",
        .priv = &raw_video_enabled,
        .max = 1,
        .update = raw_main_update,
        .submenu_width = 710,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "Record RAW video (MLV format, no sound, basic metadata).",
        .help2 = "Press LiveView to start recording.",
        .children =  (struct menu_entry[]) {
            {
                .name = "Quick setup",
                .priv = &raw_preset,
                .max = RAW_PRESET_COUNT - 1,
                .select = raw_preset_select,
                .update = raw_preset_update,
                .choices = CHOICES("Custom", "BEST 2.5K wide (5x)", "BEST 1080p (5x)",
                                   "BEST 1080p 14-bit (5x)", "MAX 2.8K wide (5x)",
                                   "GOOD 1080p (4K movie)", "SOFT Open Gate",
                                   "SOFT 60p slow motion", "SOFT 1080p full view",
                                   "TEST Open Gate 3x3",
                                   "BEST 3K wide (5x)", "BEST 4K band 15 fps (5x)", "MAX 4K band 20 fps (5x)",
                                   "MAX 3.5K wide (5x)", "TEST 1440p 24 fps (4K movie)", "TEST 1620p 12 fps (4K movie)",
                                   "T7 60p shutter floor", "T8 4K photo 2560x1440",
                                   "BEST 1080p lossless (4K movie)"),
                .help2 = "Sets the RAW options; Canon's mode is up to you (see the line above).",
            },
            {
                .name = "Sensor gain (TEST)",
                .priv = &sensor_gain,
                .max = SG_CHOICES - 1,
                .update = sensor_gain_update,
                .choices = CHOICES("Canon (auto)", "~ISO 100", "~ISO 200", "~ISO 400", "~ISO 800", "~ISO 1600", "~ISO 3200", "~ISO 6400",
                                   "Dual ISO probe", "Dual ISO 100/800", "Dual ISO 100/1600", "Dual ISO 200/1600",
                                   "ML auto (no flash)"),
                .help = "Sensor analog gain (CMOS 0x2d, Canon's 7-step ROM table) instead of Canon's LV auto gain.",
                .help2 = "TEST, not saved: a restart gives Canon its gain back. 1 step = 1 stop (to be measured).",
            },
            {
                .name = "ISO sweep (test)",
                .select = iso_sweep_start,
                .update = iso_sweep_update,
                .help = "Records one short take at each ML ISO level (100..6400), for card.sh report --stops.",
                .help2 = "Photo mode, LiveView. Point at a still, evenly lit, dim scene. Select again to stop.",
            },
            {
                .name = "On-screen panel",
                .priv = &raw_panel,
                .max = 2,
                .choices = CHOICES("OFF", "M.Fn opens it", "Always shown"),
                .help = "Buttons over LiveView: preset, FPS, ISO, format, timelapse, frame outline.",
                .help2 = "M.Fn: open. Left/right: pick. Up/SET/dial: change. M.Fn again: full ML menu.",
            },
            {
                .name = "Recording frame",
                .priv = &raw_frame_outline,
                .max = 1,
                .help = "White/black outline on Canon's LiveView = exactly the area being recorded.",
                .help2 = "Photo mode 1x and 5x. Any INFO screen. Hidden during a take (frozen).",
            },
            {
                .name = "Exposure assistant",
                .priv = &raw_banner_expo,
                .max = 1,
                .help = "Banner line 2: stops left before the sensor clips, from the raw data.",
                .help2 = "Aim for 0.3-1 stop to spare (ETTR); darker = more noise in the shadows.",
            },
            {
                .name = "Timelapse",
                .priv = &raw_timelapse,
                .max = COUNT(timelapse_ms) - 1,
                .choices = CHOICES(TIMELAPSE_CHOICES),
                .update = timelapse_update,
                .help = "RAW timelapse: keeps 1 frame every N seconds, plays back at 24 fps.",
                .help2 = "Use manual exposure, ISO and WB (flicker). Same presets and crops apply.",
            },
            {
                .name = "Status banner",
                .priv = &raw_banner,
                .max = 1,
                .help = "Top of LiveView: what will be recorded, and what needs attention.",
                .help2 = "While recording: time, size, buffer, card time left (and timelapse progress).",
            },
            {
                .name = "Resolution",
                .priv = &resolution_index_x,
                .max = COUNT(resolution_presets_x) - 1,
                .select = resolution_change_fine_value,
                .update = resolution_update,
                .choices = RESOLUTION_CHOICES_X,
            },
            {
                .name = "Aspect ratio",
                .priv = &aspect_ratio_index,
                .max = COUNT(aspect_ratio_presets_num) - 1,
                .update = aspect_ratio_update,
                .choices = aspect_ratio_choices,
            },
            {
                .name       = "Photo mode LV (Open Gate)",
                .priv       = &allow_photo_lv,
                .max        = 1,
                .help       = "Also record from photo-mode LiveView (dial M, 3:2 = full sensor).",
                .help2      = "Vertically squeezed 5:3; MLV players desqueeze from the RAWC block.",
            },
            {
                .name       = "Photo mode LV FPS",
                .priv       = &photo_lv_fps,
                .max        = 13,
                .update     = photo_lv_fps_update,
                .choices    = CHOICES("23.976", "29.97", "OFF (60, skip 1/2)", "25", "24.000",
                                      "50 (slow-mo)", "59.94 (slow-mo)", "48", "20", "15", "12",
                                      "72 (Short 1x)", "80 (Short 1x)", "96 (Short 1x)"),
                .help       = "Sensor frame rate in photo-mode LV (sensor timer set every frame).",
                .help2      = "50/59.94: real high-speed RAW at 1x. 72-96 need rawdump Short 1x (fewer rows).",
            },
            {
                .name       = "4K movie FPS (TEST)",
                .priv       = &movie4k_fps,
                .max        = 4,
                .choices    = CHOICES("Canon", "15", "12", "10", "20"),
                .help       = "Movie mode, Canon size 4K: slower sensor frame rate for a tall 1:1 crop.",
                .help2      = "4368x2202 1:1 readout. 15 fps: 2560x1440 10-bit fits the card. Don't press Canon's REC.",
            },
            {
                .name       = "Shutter angle",
                .priv       = &photo_lv_shutter,
                .max        = 9,
                .update     = photo_lv_shutter_update,
                .choices    = CHOICES("Canon (auto)", "45 (1/192)", "90 (1/96)", "120 (1/72)", "144 (1/60)",
                                      "172.8 (1/50)", "180 (1/48)", "216 (1/40)", "270 (1/32)", "345 (1/25)"),
                .help       = "RAW shutter angle in photo-mode LV (1/x shown for 23.976; 30p is faster).",
                .help2      = "Sets Canon FrameData exposure (sensor follows). Canon (auto) = Canon's AE.",
            },
            {
                .name       = "Exposure code (test)",
                .priv       = &photo_lv_expcode,
                .max        = 5,
                .choices    = CHOICES("OFF (Canon)", "0x1B00", "0x1800", "0x1500", "0x1200", "0x0F00"),
                .help       = "EXPERIMENT: force Canon FrameData[0] every frame in photo LV 24p.",
                .help2      = "Codes are 1 stop apart (0x300). Keep Shutter angle = Canon (auto).",
            },
            {
                .name       = "Photo LV VD fix (exp.)",
                .priv       = &photo_lv_vdfix,
                .max        = 1,
                .help       = "EXPERIMENTAL: also set Canon VSize/VD + ESync rate to movie 24p values.",
                .help2      = "Made the low-ISO dark band bigger in tests. Keep OFF; use ISO 800+.",
            },
            {
                .name       = "Data format",
                .priv       = &output_format,
                .max        = 5,
                .update     = output_format_update,
                .choices    = CHOICES(
                                "14-bit",
                                "12-bit",
                                "10-bit",
                                "14-bit lossless",
                                "12-bit lossless",
                                "11...8-bit lossless",
                              ),
                .help       = "Choose the output format (bit depth, compression) for the raw stream:",
                .help2      = "14-bit: native uncompressed format used in Canon firmware.\n"
                              "12-bit: uncompressed, 2 LSB trimmed (nearly lossless on current sensor).\n"
                              "10-bit: uncompressed, 4 LSB trimmed (small loss of detail in shadows).\n"
                              "14-bit compressed with Canon's Lossless JPEG. Recommended ISO < 100.\n"
                              "Signal divided by 4 before compression. Recommended ISO 100-1600.\n"
                              "Signal divided by 8/16/32/64 before compression, depending on ISO.\n"
            },
            {
                .name       = "Lossless in movie mode",
                .priv       = &lossless_movie,
                .max        = 1,
                .update     = lossless_movie_update,
                .help       = "DISABLED: in movie mode Canon keeps the encoder busy (warm-up 1.7 s or",
                .help2      = "timeout, 0 frames, 2026-11-28). This switch does nothing. Use photo mode (Open Gate / 5x).",
            },
            {
                .name = "Preview",
                .priv = &preview_mode,
                .max = 3,
                .choices = CHOICES("Auto", "Real-time", "Framing", "Frozen LV"),
                .help  = "Raw video preview (long half-shutter press to override):",
                .help2 = "Auto: ML chooses what's best for each video mode\n"
                         "Plain old LiveView (color and real-time). Framing is not always correct.\n"
                         "Slow (not real-time) and low-resolution, but has correct framing.\n"
                         "Freeze LiveView for more speed; uses 'Framing' preview if Global Draw ON.\n",
                .depends_on = DEP_GLOBAL_DRAW,
            },
            {
                .name    = "Pre-record",
                .priv    = &pre_record,
                .max     = 10,
                .update  = pre_recording_update,
                .help    = "Pre-records a few seconds of video into memory, discarding old frames.",
                .help2   = "Press REC twice: 1 - to start pre-recording, 2 - for normal recording.",
            },
            {
                .name    = "Rec trigger",
                .priv    = &rec_trigger,
                .max     = 3,
                .choices = CHOICES("OFF", "Half-shutter: start/pause", "Half-shutter: hold", "Half-shutter: pre only"),
                .help    = "Use external trigger to start/pause recording within a video clip.",
                .help2   = "Disabled (press REC as usual).\n"
                           "Press half-shutter to start/pause recording within the current clip.\n"
                           "Press and hold the shutter halfway to record (e.g. for short events).\n"
                           "Half-shutter to save only the pre-recorded frames (at least 1 frame).\n",
            },
            {
                .name = "Card Spanning",
                .priv = &card_spanning,
                .max = 1,
                .help  = "Span video file over SD + CF cards.",
                .help2 = "Can increase write speed.",
            },
            {
                .name = "Digital dolly",
                .priv = &dolly_mode,
                .max = 1,
                .help = "Smooth panning of the recording window (software dolly).",
                .help2 = "Use arrow keys (joystick) to move the window.",
                .advanced = 1,
            },
            {
                .name   = "H.264 proxy",
                .priv   = &h264_proxy_menu,
                .max    = 1,
                .update = h264_proxy_update,
                .help   = "Record a H.264 video at the same time.",
                .help2  = "For best performance, record H.264 on SD and RAW on CF.",
                .advanced = 1,
            },
            {
                .name = "Card warm-up",
                .priv = &warm_up,
                .max = 7,
                .choices = CHOICES("OFF", "16 MB", "32 MB", "64 MB", "128 MB", "256 MB", "512 MB", "1 GB"),
                .help  = "Write a large file on the card at camera startup.",
                .help2 = "Some cards seem to get a bit faster after this.",
                .advanced = 1,
            },
            {
                .name = "Use SRM memory",
                .priv = &use_srm_memory,
                .max = 1,
                .help = "Allocate memory from SRM job buffers (normally used for still capture).",
                .help2 = "Side effect: will show BUSY on the screen and might affect other functions.",
                .advanced = 1,
            },
            {
                .name = "Small hacks",
                .priv = &small_hacks,
                .max = 1,
                .help  = "Slow down Canon GUI, disable auto exposure, white balance...",
                .advanced = 1,
            },
            {
                .name = "Show graph",
                .priv = &show_graph,
                .choices = CHOICES("OFF", "Buffers", "Buffer usage"),
                .max = 2,
                .help = "Displays a graph of the current buffer usage and expected frames.",
                .advanced = 1,
            },
            {
                .name = "Sync beep",
                .priv = &sync_beep,
                .max    = 1,
                .help = "Beeps on recording start for better sync.",
                .advanced = 1,
            },
            {
                .name   = "Show EDMAC",
                .priv   = &show_edmac,
                .max    = 1,
                .help   = "Plots the EDMAC read/write pointers within the source raw buffer.",
                .help2  = "If green (RD) is always above red (WR), it's safe to use single-buffering.",
                .advanced = 1,
            },
            {
                .name = "Playback",
                .select = raw_playback_start,
                .update = raw_playback_update,
                .icon_type = IT_ACTION,
                .help = "Play back the last raw video clip.",
            },
            MENU_ADVANCED_TOGGLE,
            MENU_EOL,
        },
    }
};


static REQUIRES(GuiMainTask)
unsigned int raw_rec_keypress_cbr(unsigned int key)
{
    if (!raw_video_enabled)
        return 1;

    if (!RAW_LV_MODE_OK)
        return 1;

    /* keys are only hooked in LiveView */
    if (!liveview_display_idle() && !RECORDING_RAW)
    {
        /* M50 photo LV: REC fell through to Canon H.264 once (2026-11-04, MVI_8337.MP4);
         * log why, and don't let Canon start a movie while RAW video owns photo LV */
        if (PHOTO_LV_LAZY_ALLOC && (key == MODULE_KEY_REC || key == MODULE_KEY_LV))
        {
            printf("REC ignored: LV not idle (menu %d, gui_state %d, job_ready %d, VD fix %d)\n",
                   menu_active_and_not_hidden(), gui_state, job_state_ready_to_take_pic(),
                   photo_lv_fix_applied);
            NotifyBox(2000, "RAW: LiveView busy, press REC again");
            return 0;
        }
        return 1;
    }

    /* if you somehow managed to start recording H.264, let it stop */
    if (RECORDING_H264 && !use_h264_proxy())
        return 1;
    
    /* block the zoom key while recording */
    if (!RAW_IS_IDLE && key == MODULE_KEY_PRESS_ZOOMIN)
        return 0;

    /* photo mode LV: don't let Canon enter playback while we hold its memory */
    if (PHOTO_LV_LAZY_ALLOC && !RAW_IS_IDLE && key == MODULE_KEY_PLAY)
        return 0;

    /* start/stop recording with the LiveView key */
    int rec_key_pressed = (key == MODULE_KEY_LV || key == MODULE_KEY_REC);
    
    /* ... or SET on 5D2/50D */
    if (cam_50d || cam_5d2) rec_key_pressed = (key == MODULE_KEY_PRESS_SET);
    
    if (rec_key_pressed)
    {
        printf("REC key pressed.\n");

        /* M50 photo mode: a REC press before ML is ready goes to Canon, which starts H.264 and switches
         * LV raw to 2096x1164; RECORDING_H264 stays 0 then (2026-11-06, MVI_8345/8346). The next press
         * started RAW on top of it (encoder timeout -15, assert, H.264 could not be stopped). */
        /* x5 zoom too: REC before Canon's LV raw exists would start with a 0-line frame */
        if (PHOTO_LV_LAZY_ALLOC && RAW_IS_IDLE && lv_dispsize > 1 && raw_info.height == 0)
        {
            printf("REC: LV raw not ready yet (x%d)\n", lv_dispsize);
            NotifyBox(2000, "RAW not ready, press REC again");
            return 0;
        }
        if (PHOTO_LV_LAZY_ALLOC && RAW_IS_IDLE && lv_dispsize == 1)
        {
            /* Canon's own movie path in photo mode is 2096x1164 (or the 4K one); a taller photo LV
             * from the Open Gate 3x3 test (rawdump, 1370 rows) is ours to record */
            /* except Canon's 4K readout forced into photo LV by rawdump (test 3 / T8): ours */
            if ((raw_info.height == 1164 || raw_info.height == 2202) && !(raw_info.height == 2202 && rawdump_k4_state() == 2))
            {
                printf("REC: Canon movie LV in photo mode (%dx%d), key goes to Canon\n", raw_info.width, raw_info.height);
                NotifyBox(3000, "RAW off: Canon movie is on. REC stops it.");
                return 1;
            }
            if (raw_info.height == 0)
            {
                printf("REC: LV raw not ready yet\n");
                NotifyBox(2000, "RAW not ready, press REC again");
                return 0;
            }
        }

        if (!compress_mq)
        {
            /* not initialized; block the event */
            return 0;
        }

        switch(raw_recording_state)
        {
            case RAW_IDLE:
            case RAW_RECORDING:
                raw_start_stop();
                break;
            
            case RAW_PRE_RECORDING:
            {
                if (rec_trigger) {
                    /* use the external trigger for pre-recording */
                    raw_start_stop();
                } else {
                    /* use REC key to trigger pre-recording */
                    pre_record_triggered = 1;
                }
                break;
            }
        }
        return 0;
    }

    /* half-shutter trigger keys */
    if (RAW_IS_RECORDING)
    {
        if (key == MODULE_KEY_PRESS_HALFSHUTTER)
        {
            switch (rec_trigger)
            {
                case REC_TRIGGER_HALFSHUTTER_START_STOP:
                {
                    pre_record_triggered = !pre_record_triggered;
                    break;
                }

                case REC_TRIGGER_HALFSHUTTER_HOLD:
                case REC_TRIGGER_HALFSHUTTER_PRE_ONLY:
                {
                    pre_record_triggered = 1;
                    break;
                }
            }
        }
        
        if (key == MODULE_KEY_UNPRESS_HALFSHUTTER)
        {
            switch (rec_trigger)
            {
                case REC_TRIGGER_HALFSHUTTER_HOLD:
                    pre_record_triggered = 0;
                    break;
            }
        }
    }
    
    /* panning (with arrow keys) */
    if (FRAMING_PANNING)
    {
        switch (key)
        {
            case MODULE_KEY_PRESS_LEFT:
                frame_offset_delta_x -= 8;
                return 0;
            case MODULE_KEY_PRESS_RIGHT:
                frame_offset_delta_x += 8;
                return 0;
            case MODULE_KEY_PRESS_UP:
                frame_offset_delta_y -= 2;
                return 0;
            case MODULE_KEY_PRESS_DOWN:
                frame_offset_delta_y += 2;
                return 0;
            case MODULE_KEY_PRESS_DOWN_LEFT:
                frame_offset_delta_y += 2;
                frame_offset_delta_x -= 8;
                return 0;
            case MODULE_KEY_PRESS_DOWN_RIGHT:
                frame_offset_delta_y += 2;
                frame_offset_delta_x += 8;
                return 0;
            case MODULE_KEY_PRESS_UP_LEFT:
                frame_offset_delta_y -= 2;
                frame_offset_delta_x -= 8;
                return 0;
            case MODULE_KEY_PRESS_UP_RIGHT:
                frame_offset_delta_y -= 2;
                frame_offset_delta_x += 8;
                return 0;
            case MODULE_KEY_JOY_CENTER:
                /* first click stop the motion, second click center the window */
                if (frame_offset_delta_x || frame_offset_delta_y)
                {
                    frame_offset_delta_y = 0;
                    frame_offset_delta_x = 0;
                }
                else
                {
                    frame_offset_y = 0;
                    frame_offset_x = 0;
                }
        }
    }
    
    return 1;
}

static int panel_key(struct event *e);

static REQUIRES(GuiMainTask)
unsigned int raw_rec_keypress_cbr_raw(unsigned int raw_event)
{
    struct event * event = (struct event *) raw_event;

    if (use_h264_proxy())
    {
        if (RAW_IS_PREPARING || RAW_IS_FINISHING)
        {
            /* some of these events are for starting/stopping H.264 */
            /* fixme: which ones exactly? */
            printf("Pass event %d %s\n", event->param, IS_FAKE(event) ? "(fake)" : "");
            return 1;
        }
    }

    /* M50 AF test: log every GUI event while recording in photo LV
     * (full-shutter code unknown on M50, needed to block captures) */
    if (PHOTO_LV_LAZY_ALLOC && !RAW_IS_IDLE)
    {
        /* every console line is a card write mid-take (console_task appends CONSOLE.LOG every
         * 200 ms when there is something new): only the events that get blocked are logged
         * below (2026-12-01: 862 "rec event" lines, nearly all REC / half-press) */

        /* M50 photo LV: Canon does not know a take is running, so every button does its
         * photo-mode thing under the encoder. Moving the 5x box reset the camera; M29-1433 died
         * 20 s in after touch (0x7f/0x80), half-shutter and a capture ("job" state). While a take
         * runs only these get through: REC (0x61 + 0x20, to stop), half-shutter (0x5b/0x5c,
         * autofocus) with the 0x5f/0x60 that always come with it, and 0x79 (hundreds per
         * session, periodic: Canon's own). Everything else (touch, arrows, dials, full shutter
         * = probably 0x5d/0x5e + 0x7b..0x7d, MENU, INFO, Play) is swallowed. Nothing is drawn
         * (see raw_banner_task). */
        if (!IS_FAKE(event) && is_camera("M50", "*"))
        {
            int p = event->param;
            int allowed = (p == 0x20 || p == 0x61 || p == 0x5b || p == 0x5c ||
                           p == 0x5f || p == 0x60 || p == 0x79);
            if (!allowed)
            {
                if (p != 0x81) printf("rec event 0x%x blocked\n", p);
                return 0;
            }
        }
    }

    if (panel_key(event) == 0) return 0;

    int key = module_translate_key(event->param, MODULE_KEY_PORTABLE);
    return raw_rec_keypress_cbr(key);
}

static int preview_dirty = 0;

static int raw_rec_should_preview(void)
{
    if (!raw_video_enabled) return 0;
    if (!RAW_LV_MODE_OK) return 0;

    /* keep x10 mode unaltered, for focusing */
    if (lv_dispsize == 10) return 0;

    /* framing is incorrect in modes with high resolutions
     * (e.g. x5 zoom, crop_rec) */
    int raw_active_width = raw_info.active_area.x2 - raw_info.active_area.x1;
    int raw_active_height = raw_info.active_area.y2 - raw_info.active_area.y1;
    int framing_incorrect =
        raw_active_width > 2000 ||
        raw_active_height > (video_mode_fps <= 30 ? 1300 : 720);

    /* some modes have Canon preview totally broken */
    int preview_broken = (lv_dispsize == 1 && raw_active_width > 2000);

    int prefer_framing_preview = 
        (res_x < max_res_x * 80/100) ? 1 :  /* prefer correct framing instead of large black bars */
        (res_x*9 < res_y*16)         ? 1 :  /* tall aspect ratio -> prevent image hiding under info bars*/
        (framing_incorrect)          ? 1 :  /* use correct framing in modes where Canon preview is incorrect */
                                       0 ;  /* otherwise, use plain LiveView */

    /* only override on long half-shutter press, when not autofocusing */
    /* todo: move these in core, with a proper API */
    static int long_halfshutter_press = 0;
    static int last_hs_unpress = 0;
    static int autofocusing = 0;

    if (!get_halfshutter_pressed())
    {
        autofocusing = 0;
        long_halfshutter_press = 0;
        last_hs_unpress = get_ms_clock();
    }
    else
    {
        if (lv_focus_status == 3)
        {
            autofocusing = 1;
        }
        if (get_ms_clock() - last_hs_unpress > 500)
        {
            long_halfshutter_press = 1;
        }
    }

    if (autofocusing)
    {
        /* disable our preview during autofocus */
        return 0;
    }

    if (PREVIEW_AUTO)
    {
        /* half-shutter overrides default choice */
        if (preview_broken) return 1;
        return prefer_framing_preview ^ long_halfshutter_press;
    }
    else if (PREVIEW_CANON)
    {
        return long_halfshutter_press;
    }
    else if (PREVIEW_ML)
    {
        return !long_halfshutter_press;
    }
    else if (PREVIEW_HACKED)
    {
        if (preview_broken) return 1;
        return (RAW_IS_RECORDING || prefer_framing_preview)
            ^ long_halfshutter_press;
    }
    
    return 0;
}

static REQUIRES(LiveVHiPrioTask) EXCLUDES(settings_sem)
unsigned int raw_rec_update_preview(unsigned int ctx)
{
    if (!compress_mq) return 0;

    /* just say whether we can preview or not */
    if (ctx == 0)
    {
        int enabled = raw_rec_should_preview();
        if (!enabled && preview_dirty)
        {
            /* cleanup the mess, if any */
            raw_set_dirty();
            preview_dirty = 0;
        }
        return enabled;
    }

    /* only consider speed when the recorder is actually busy */
    int queued_frames = MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue));
    int need_for_speed = (RAW_IS_RECORDING) && (
        (PREVIEW_HACKED && queued_frames > valid_slot_count / 8) ||
        (queued_frames > valid_slot_count / 4)
    );

    struct display_filter_buffers * buffers = (struct display_filter_buffers *) ctx;

    /* fixme: any call to raw_update_params() from another task
     * will reset the preview window (possibly during our preview)
     * resulting in some sort of flicker.
     * We'll take care of our own updates with settings_sem.
     * Raw overlays (histogram etc) seem to be well-behaved. */
    take_semaphore(settings_sem, 0);

    raw_set_preview_rect(skip_x, skip_y, res_x, res_y, 1);
    raw_force_aspect_ratio(0, 0);

    /* when recording, preview both full-size buffers,
     * to make sure it's not recording every other frame */
    static int fi = 0; fi = !fi;
    raw_preview_fast_ex(
        RAW_IS_RECORDING ? fullsize_buffers[fi] : (void*)-1,
        PREVIEW_HACKED && RAW_IS_RECORDING ? (void*)-1 : buffers->dst_buf,
        -1,
        -1,
        (need_for_speed && !get_halfshutter_pressed())
            ? RAW_PREVIEW_GRAY_ULTRA_FAST
            : RAW_PREVIEW_COLOR_HALFRES
    );

    give_semaphore(settings_sem);

    /* be gentle with the CPU, save it for recording (especially if the buffer is almost full) */
    msleep(
        (need_for_speed)
            ? ((queued_frames > valid_slot_count / 2) ? 1000 : 500)
            : 50
    );

    preview_dirty = 1;
    return 1;
}

static struct lvinfo_item info_items[] = {
    /* Top bar */
    {
        .name = "Rec. Status",
        .which_bar = LV_TOP_BAR_ONLY,
        .update = recording_status,
        .preferred_position = 50,
        .priority = 10,
    }
};

/* core hook (state-object.c): runs just before evfSetParamInterrupt reads FrameData */
extern void (*evf_setparam_pre_hook)(void);

static void photo_lv_setparam_pre()
{
    if (photo_lv_24p() && photo_lv_tab_entry)
        photo_lv_angle_step();
}


/* M50: status banner at the top of LiveView while RAW video is on and idle. Line 1 says what
 * will be recorded, line 2 the one thing that needs attention (2026-11-29: overlays and the crop
 * preview silently needed the clean INFO screen, crops were framed on Canon's view, a stuck
 * encoder gave empty takes, and it was not obvious which settings record continuously). */
#define M50_LV_OVERLAYS_MODE (*(volatile uint32_t *) 0x13CC8)   /* 3 = Canon's clean INFO screen */
#define BANNER_Y 64      /* below Canon's top icon row */
#define BANNER_H 40

/* exposure assistant: sample the recorded window of the LV raw frame; how many stops are left
 * above the brightest 0.5 % before the sensor clips, and how much is clipped already.
 * (2026-11-28: the clips so far sat 2-4 stops under, which means noise.) */
static int expo_room_x10 = 0, expo_clip_x10 = 0, expo_valid = 0;  /* (declared above too) */
static void exposure_measure()
{
    expo_valid = 0;
    if (!raw_info.buffer || !raw_info.width || !res_x || !res_y) return;
    int black = raw_info.black_level, white = raw_info.white_level;
    if (white <= black + 100) return;
    static uint16_t v[2048], v2[2048];
    int n = 0, clipped = 0;
    int x0 = skip_x, y0 = skip_y, x1 = MIN(skip_x + res_x, raw_info.width), y1 = MIN(skip_y + res_y, raw_info.height);
    int sx = MAX((x1 - x0) / 64, 2) & ~1, sy = MAX((y1 - y0) / 32, 2) & ~1;
    /* Dual ISO: highlights are kept by the low-gain rows only; judge clipping there. M50 probe
     * M01-0211 (2026-12-01): the two gains alternate in groups of 4 rows (period 8). Which group
     * is low depends on where the recorded window starts, so both are sampled and the darker
     * one is taken as the low-gain group. */
    int dual = raw_sensor_gain_is_dual();
    if (dual)
    {
        sy = MAX(sy, 8) & ~7;
        int n2 = 0, clipped2 = 0;
        uint32_t s1 = 0, s2 = 0;
        for (int y = (y0 + 7) & ~7; y + 5 < y1 && n < 2040; y += sy)
            for (int x = x0; x < x1 && n < 2040; x += sx)
                for (int k = 0; k < 2; k++)     /* rows 0,1 of group 0 and rows 4,5 of group 1: both Bayer rows */
                {
                    int p = MAX(raw_get_pixel(x, y + k) - black, 1);
                    int q = MAX(raw_get_pixel(x, y + 4 + k) - black, 1);
                    v[n++] = MIN(p, 65535);   s1 += MIN(p, 65535);
                    v2[n2++] = MIN(q, 65535); s2 += MIN(q, 65535);
                    if (p + black >= white - 64) clipped++;
                    if (q + black >= white - 64) clipped2++;
                }
        if (s2 < s1) { memcpy(v, v2, n2 * sizeof(v[0])); n = n2; clipped = clipped2; }
    }
    else
    for (int y = y0; y < y1 && n < 2040; y += sy)
        for (int x = x0; x < x1 && n < 2040; x += sx)
            for (int k = 0; k < 2; k++)     /* a G and an R/B of each 2x2 */
            {
                int p = raw_get_pixel(x + k, y);
                p = MAX(p - black, 1);
                v[n++] = MIN(p, 65535);
                if (p + black >= white - 64) clipped++;
            }
    if (n < 64) return;
    /* brightest 0.5 %: partial selection */
    int want = MAX(n / 200, 1), hi = 0;
    for (int r = 0; r < want; r++)
    {
        int best = 0, bi = 0;
        for (int i = 0; i < n; i++) if (v[i] > best) { best = v[i]; bi = i; }
        hi = best; v[bi] = 0;
    }
    float room = log2f((float)(white - black) / (float) MAX(hi, 1));
    expo_room_x10 = (int)(room * 10 + (room >= 0 ? 0.5f : -0.5f));
    expo_clip_x10 = clipped * 1000 / n;      /* per mille */
    expo_valid = 1;
}

static void raw_banner_draw()
{
    char l1[96], l2[96];
    int c2 = COLOR_YELLOW;
    l2[0] = 0;

    int rx = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int ry = raw_capture_info.binning_y + raw_capture_info.skipping_y;
    char readout[24];
    if (rx == 1 && ry == 1) snprintf(readout, sizeof(readout), "1:1");
    else                   snprintf(readout, sizeof(readout), "%dx%d", rx, ry);

    int fps = rec_fps_x1000();
    int lossless = OUTPUT_COMPRESSION_REQUESTED;
    int avg = lossless ? frame_size_uncompressed / 100 * get_estimated_compression_ratio() : max_frame_size;
    int mbps10 = fps ? (int)((int64_t)avg * fps / 100000000) : 0;     /* MB/s x10 */
    const char *fmt = !lossless ? (BPP == 10 ? "10b" : BPP == 12 ? "12b" : "14b")
                    : (output_format == OUTPUT_14BIT_LOSSLESS ? "14b LL" : "12b LL");

    int frames = measured_write_speed ? predict_frames(measured_write_speed * 1024 / 100 * 1024, valid_slot_count) : INT_MAX;
    int secs = (frames != INT_MAX && fps) ? (int)((int64_t)frames * 1000 / fps) : -1;

    /* minutes of recording the card still holds at this data rate (timelapse: far fewer frames) */
    int tl = TIMELAPSE_MS;
    int64_t bps = tl ? (int64_t) avg * 1000 / tl : (int64_t) avg * fps / 1000;
    int64_t free_b = (int64_t) get_free_space_32k(get_shooting_card()) * 32768;
    int card_min = bps > 0 ? (int)(free_b / bps / 60) : 0;
    char card[24];
    if (card_min >= 120) snprintf(card, sizeof(card), " | card %dh", card_min / 60);
    else                 snprintf(card, sizeof(card), " | card %dm", card_min);
    char tls[24] = "";
    if (tl) snprintf(tls, sizeof(tls), " TL %d%ss", tl >= 1000 ? tl / 1000 : 0, tl >= 1000 ? "" : ".5");

    /* ML sensor gain on: say so, it overrides Canon's ISO */
    char gs[20] = "";
    if (sensor_gain >= 1 && sensor_gain <= 7) snprintf(gs, sizeof(gs), " ISO~%d", 100 << (sensor_gain - 1));
    else if (sensor_gain == SG_PROBE) snprintf(gs, sizeof(gs), " DISO probe");
    else if (sensor_gain == SG_AUTO) snprintf(gs, sizeof(gs), " ISO~auto %d", 100 << sg_auto_level);
    else if (raw_sensor_gain_is_dual())
    {
        static const char *dn[3] = { "100/800", "100/1600", "200/1600" };
        snprintf(gs, sizeof(gs), " DISO %s", dn[sensor_gain - SG_PROBE - 1]);
    }

    snprintf(l1, sizeof(l1), "%dx%d %s %s %dp %dMB/s%s%s%s%s",
             res_x, res_y, readout, fmt, (fps + 500) / 1000, (mbps10 + 5) / 10, gs, tls,
             !measured_write_speed || tl ? "" : secs < 0 ? " OK" : "", card);

    int clean = (M50_LV_OVERLAYS_MODE == 3);
    if (lossless && lossless_m50_stuck())
    {
        snprintf(l2, sizeof(l2), "Encoder stuck: restart camera");
        c2 = COLOR_RED;
    }
    else if (lossless && is_movie_mode())
    {
        snprintf(l2, sizeof(l2), "Lossless: photo mode only");
        c2 = COLOR_RED;
    }
    else if (!clean && (lv_dispsize > 1 || (rx == 1 && ry == 1) || ry != rx))
    {
        snprintf(l2, sizeof(l2), "INFO until clean = true framing");
    }
    else if (secs >= 0 && !tl)
    {
        snprintf(l2, sizeof(l2), "Too fast for card: stops ~%ds", secs);
        c2 = secs < 10 ? COLOR_RED : COLOR_YELLOW;
    }
    else if (tl && (shooting_mode != SHOOTMODE_M || lens_info.raw_iso == 0))
    {
        snprintf(l2, sizeof(l2), "Timelapse: use M + manual ISO (flicker)");
    }
    else if (expo_valid && expo_clip_x10 >= 5)
    {
        snprintf(l2, sizeof(l2), "Clipping %d.%d%%: lower exposure", expo_clip_x10 / 10, expo_clip_x10 % 10);
        c2 = COLOR_RED;
    }
    else if (expo_valid)
    {
        int r = expo_room_x10;
        if (r > 25)      { snprintf(l2, sizeof(l2), "Dark: %d.%d stops to spare (raise ISO/shutter)", r / 10, r % 10); c2 = COLOR_YELLOW; }
        else if (r >= 3) { snprintf(l2, sizeof(l2), "Exposure good: %d.%d stops to spare", r / 10, r % 10); c2 = COLOR_GREEN1; }
        else             { snprintf(l2, sizeof(l2), "Exposure at the limit (ETTR)"); c2 = COLOR_GREEN1; }
    }
    else if (!clean)
    {
        l2[0] = 0;   /* nothing urgent */
    }

    int y = BANNER_Y;
    bmp_fill(COLOR_EMPTY, 0, y, 720, BANNER_H);
    bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, y, "%s", l1);
    if (l2[0])
        bmp_printf(FONT(FONT_SMALL, c2, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, y + 16, "%s", l2);
}

/* M50: recording HUD in the banner spot: time, size, buffer, card left; timelapse progress */
static void raw_rec_hud_draw(int t0)
{
    char l1[96], l2[96];
    int el = (get_ms_clock() - t0) / 1000;
    int fr = MAX(frame_count, 0);
    int64_t wr = written_total[0];
    int mb = (int)(wr >> 20);

    int full = 0, total = 0;
    for (int i = 0; i < total_slot_count; i++)
    {
        if (slots[i].status == SLOT_RESERVED) continue;
        total++;
        if (slots[i].status == SLOT_FULL || slots[i].status == SLOT_WRITING) full++;
    }
    int buf = total ? full * 100 / total : 0;

    int64_t bps = el > 2 ? wr / el : 0;
    int64_t free_b = (int64_t) get_free_space_32k(get_shooting_card()) * 32768;
    int card_min = bps > 0 ? (int)(free_b / bps / 60) : -1;
    char card[24] = "";
    if (card_min >= 120)     snprintf(card, sizeof(card), " | card %dh left", card_min / 60);
    else if (card_min >= 0)  snprintf(card, sizeof(card), " | card %dm left", card_min);

    snprintf(l1, sizeof(l1), "REC %02d:%02d  %d fr  %d.%d GB  %dMB/s", el / 60, el % 60, fr,
             mb / 1024, (mb % 1024) * 10 / 1024, el ? mb / MAX(el, 1) : 0);

    int tl = TIMELAPSE_MS;
    int c2 = buf > 70 ? COLOR_RED : buf > 40 ? COLOR_YELLOW : COLOR_GREEN1;
    if (tl)
    {
        int vid10 = fr * 10000 / 23976;   /* seconds of video x10 at 23.976 */
        int next = MAX(0, (timelapse_next_ms - get_ms_clock() + 999) / 1000);
        snprintf(l2, sizeof(l2), "TL: %d.%ds of video, next in %ds%s", vid10 / 10, vid10 % 10, next, card);
        c2 = COLOR_CYAN;
    }
    else
    {
        snprintf(l2, sizeof(l2), "buffer %d%%%s", buf, card);
    }

    int y = BANNER_Y;
    bmp_fill(COLOR_EMPTY, 0, y, 720, BANNER_H);
    bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_RED) | FONT_ALIGN_CENTER, 360, y, "%s", l1);
    bmp_printf(FONT(FONT_SMALL, c2, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, y + 16, "%s", l2);
}

/* M50: outline of the recorded area on Canon's own LiveView (any INFO screen), so framing
 * matches the take. Photo LV only, where Canon's image fills the 720x480 screen:
 *  - 1x: Canon shows the whole active area of the 3x5 raw frame
 *  - 5x: Canon shows raw x 2677..3880, y 213..1015 of the 4288x1202 band (measured 2026-11-29,
 *    zoom box at its default spot; see focus_box_get_raw_crop_offset in src/shoot.c)
 * Hidden while ML's own true-view preview is up (that already is the recorded area). Drawn only
 * while idle: drawing during a take crashes the camera. */
static int rec_frame_last[4] = { 0, 0, 0, 0 };
static int rec_frame_shown = 0;

static int rec_frame_note = 0;    /* "records more than shown" line is up */
#define REC_NOTE_Y (BANNER_Y + BANNER_H)

static void rec_frame_erase()
{
    if (rec_frame_note) { bmp_fill(COLOR_EMPTY, 0, REC_NOTE_Y, 720, 20); rec_frame_note = 0; }
    if (!rec_frame_shown) return;
    int *r = rec_frame_last;
    bmp_draw_rect(COLOR_EMPTY, r[0], r[1], r[2], r[3]);
    bmp_draw_rect(COLOR_EMPTY, r[0] + 1, r[1] + 1, r[2] - 2, r[3] - 2);
    rec_frame_shown = 0;
}

static void rec_frame_draw()
{
    int vx, vy, vw, vh;     /* raw area Canon shows on screen */
    /* ML's true-view preview is only on screen with Canon's clean INFO screen (global draw);
     * raw_rec_should_preview() alone is true in every photo-LV mode (active width 2008 > 2000),
     * which hid the outline everywhere (2026-11-29) */
    /* 2026-11-30: but M50 has no display filters (CONFIG_DISPLAY_FILTERS), so that preview never
     * shows and the outline was missing on the clean screen. Canon's image is the view there too. */
    int ml_preview_visible = 0;
    if (is_movie_mode() || ml_preview_visible || !raw_frame_outline || !res_x || !res_y)
    {
        rec_frame_erase();
        return;
    }
    if (lv_dispsize == 5 && raw_info.width > 4000)
    {
        vx = 2677; vy = 213; vw = 1203; vh = 802;
    }
    else if (lv_dispsize == 1)
    {
        vx = raw_info.active_area.x1; vy = raw_info.active_area.y1;
        vw = raw_info.active_area.x2 - vx; vh = raw_info.active_area.y2 - vy;
    }
    else
    {
        rec_frame_erase();
        return;
    }
    if (vw <= 0 || vh <= 0) { rec_frame_erase(); return; }

    int x = (skip_x - vx) * 720 / vw;
    int y = (skip_y - vy) * 480 / vh;
    int w = res_x * 720 / vw;
    int h = res_y * 480 / vh;
    /* 2026-11-29: Open Gate = the whole view, and the 5x crops are bigger than Canon's 5x view
     * (1920 of 1203 raw px), so the frame sat on the screen edge = invisible. Keep it 4 px
     * inside, and say when the take is bigger than what Canon shows. */
    int wx10 = res_x * 10 / vw, hx10 = res_y * 10 / vh;
    int x2 = MIN(x + w, 715), y2 = MIN(y + h, 475);
    x = MAX(x, 4); y = MAX(y, 4);
    w = x2 - x; h = y2 - y;
    if (w < 8 || h < 8) { rec_frame_erase(); return; }

    if (wx10 > 10 || hx10 > 10)
    {
        bmp_printf(FONT(FONT_SMALL, COLOR_YELLOW, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, REC_NOTE_Y,
                   "Records %d.%dx wider, %d.%dx taller than shown",
                   wx10 / 10, wx10 % 10, MAX(hx10, 10) / 10, MAX(hx10, 10) % 10);
        rec_frame_note = 1;
    }
    else if (rec_frame_note)
    {
        bmp_fill(COLOR_EMPTY, 0, REC_NOTE_Y, 720, 20);
        rec_frame_note = 0;
    }

    int *r = rec_frame_last;
    if (rec_frame_shown && (r[0] != x || r[1] != y || r[2] != w || r[3] != h))
        rec_frame_erase();
    r[0] = x; r[1] = y; r[2] = w; r[3] = h;
    bmp_draw_rect(COLOR_WHITE, x, y, w, h);
    bmp_draw_rect(COLOR_BLACK, x + 1, y + 1, w - 2, h - 2);
    rec_frame_shown = 1;
}

/* M50 on-screen panel (2026-11-30): the RAW settings you change while shooting, as a row of
 * buttons over LiveView, so they don't need the ML menu.
 *   M.Fn          open the panel (again: close it and open the full ML menu, as before)
 *   left / right  pick a button
 *   up, SET, dial change it (down / dial back: the other way)
 *   INFO / MENU   close (or wait 10 s)
 * Only while idle: nothing is drawn during a take (it would crash the camera), and REC still
 * works with the panel open. Touch: not yet (its coordinates are unknown); touches are
 * logged to the console so the next build can learn them. */
static int panel_focus = 0, panel_sel = 2, panel_dirty = 0, panel_shown = 0, panel_t = 0;
#define PANEL_N 6
#define PANEL_Y 384
#define PANEL_H 44
#define PANEL_W 108              /* 6 setting cells of 108 px, then the ML menu button */
#define PANEL_MENU_X (PANEL_N * PANEL_W)

/* 2026-12-18 (trip build): only presets with many good takes. Out: 1080 LL4K and the 4K-readout
 * modes (buffer full after 12 frames on 2026-12-18: slow memory copies at the start of a take),
 * and the 10-bit movie-mode ones (need ~62 MB/s, the card's limit). Still in the Quick setup menu. */
static const int panel_presets[] = { 2, 1, 3, 4, 10, 6, 7 };
static const char *panel_preset_names[RAW_PRESET_COUNT] =
    { "custom", "2.5K 5x", "1080 5x", "1080 14b", "2.8K 5x", "4K mode", "OpenGate", "60p", "FHD", "OG 3x3",
      "3K 5x", "4K15 5x", "4K20 5x", "3.5K 5x", "1440p24", "1620p12", "T7", "T8", "1080 LL4K" };
static const int panel_fps[] = { 10, 9, 8, 0, 4, 3, 1, 7, 5, 6, 11, 12, 13, 2 };   /* 12 .. 59.94, 72 80 96, Canon */
static const char *panel_fps_names[] = { "23.98", "29.97", "Canon", "25", "24", "50", "59.94", "48", "20", "15", "12", "72", "80", "96" };
static const int panel_gains[] = { 0, 12, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11 };
static const int panel_formats[] = { OUTPUT_12BIT_LOSSLESS, OUTPUT_14BIT_LOSSLESS, OUTPUT_10BIT_UNCOMPRESSED,
                                     OUTPUT_12BIT_UNCOMPRESSED, OUTPUT_14BIT_NATIVE };
static const char *panel_format_names[] = { "14 raw", "12 raw", "10 raw", "14 LL", "12 LL", "auto LL" };
static const char *panel_tl_names[] = { "OFF", "0.5 s", "1 s", "2 s", "3 s", "5 s", "10 s", "15 s", "30 s", "60 s" };

static int m50_clip_info(char *buf, int n)
{
    int rx = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int ry = raw_capture_info.binning_y + raw_capture_info.skipping_y;
    char iso[24];
    if (!sensor_gain)                 snprintf(iso, sizeof(iso), "Canon");
    else if (sensor_gain <= 7)        snprintf(iso, sizeof(iso), "~%d (ML)", 100 << (sensor_gain - 1));
    else if (sensor_gain == SG_AUTO)  snprintf(iso, sizeof(iso), "auto ~%d (ML)", 100 << sg_auto_level);
    else if (sensor_gain == SG_PROBE) snprintf(iso, sizeof(iso), "Dual ISO probe");
    else                              snprintf(iso, sizeof(iso), "Dual ISO %d", sensor_gain);
    const char *fmt = OUTPUT_COMPRESSION ? (output_format == OUTPUT_14BIT_LOSSLESS ? "14-bit lossless" : "12-bit lossless")
                                         : (BPP == 10 ? "10-bit" : BPP == 12 ? "12-bit" : "14-bit");
    int p = COERCE(raw_preset, 0, RAW_PRESET_COUNT - 1);
    int len = snprintf(buf, n, "preset %s%s%s%s; readout %dx%d; %dx%d %s; ISO %s",
                       p ? panel_preset_names[p] : "custom", p ? " (" : "", p ? raw_preset_rating[p] : "", p ? ")" : "",
                       rx, ry, res_x, res_y, fmt, iso);
    return MIN(len, n - 1);
}

/* How long a take lasts with the current settings (M50, 2026-12-01). The card's speed depends on
 * how much is written at once: 81 takes on this card (6 frames per write) gave about 34 MB/s at
 * 3 MB writes, 50 at 6, 60 at 12, 82 at 21 MB. Lossless now writes up to 16 frames / 24 MB at a
 * time; beyond 21 MB we assume no further gain. The buffer is what the last take got (51-59 MB
 * in the logs, more when the encoder buffers are free). Returns a colour for the line. */
static int card_speed_kbs(int write_bytes)
{
    static const int mb[] = { 3, 6, 9, 12, 15, 18, 21 };
    static const int sp[] = { 34, 50, 57, 60, 62, 72, 82 };
    int w = write_bytes / 1024;                     /* KB */
    if (w <= mb[0] * 1024) return sp[0] * 1024;
    for (int i = 1; i < (int) COUNT(mb); i++)
        if (w <= mb[i] * 1024)
            return (sp[i - 1] * 1024) + (sp[i] - sp[i - 1]) * (w - mb[i - 1] * 1024) / (mb[i] - mb[i - 1]);
    return sp[COUNT(sp) - 1] * 1024;
}

static int panel_take_estimate(char *buf, int n)
{
    int fps = rec_fps_x1000();
    int frame = (OUTPUT_COMPRESSION) ? frame_size_uncompressed / 100 * get_estimated_compression_ratio()
                                     : max_frame_size;
    if (fps <= 0 || frame <= 0) { snprintf(buf, n, " "); return COLOR_WHITE; }
    if (raw_timelapse) { snprintf(buf, n, "timelapse: card is never the limit"); return COLOR_GREEN1; }
    int need = frame / 1000 * fps / 1024;           /* KB/s */
    int group = OUTPUT_COMPRESSION ? MIN(CRX_MAX_WRITE_GROUP * frame, CRX_MAX_WRITE_BYTES) : 16 * frame;
    int card = card_speed_kbs(group) * 9 / 10;      /* 10% margin: card pauses */
    /* slots hold up to 2 compressed frames each (shrink_slot + one reserved slot per full one),
     * so the buffer in frames is min(memory / frame, 2 x slots). Photo lossless gets the encoder
     * rings too: ~21-26 slots, ~100 MB (M30-2028 ran 16 s at 76 MB/s on 6-frame writes). */
    int buffer = last_buffer_bytes ? last_buffer_bytes : (OUTPUT_COMPRESSION && !is_movie_mode() ? 100 : 51) * 1024 * 1024;
    if (OUTPUT_COMPRESSION && last_buffer_slots && max_frame_size)
        buffer = MIN(buffer, 2 * last_buffer_slots * frame);
    int len = snprintf(buf, n, "%dx%d %d MB/s, card ~%d: ", res_x, res_y, (need + 512) / 1024, (card + 512) / 1024);
    if (need <= card)
    {
        snprintf(buf + len, n - len, "continuous");
        return COLOR_GREEN1;
    }
    int secs = buffer / 1024 / (need - card);
    snprintf(buf + len, n - len, "about %d s", secs);
    return secs >= 20 ? COLOR_YELLOW : COLOR_ORANGE;
}

static int panel_find(const int *list, int n, int v)
{
    for (int i = 0; i < n; i++) if (list[i] == v) return i;
    return -1;
}

static int panel_step(const int *list, int n, int v, int d)
{
    int i = panel_find(list, n, v);
    if (i < 0) return list[0];
    return list[MOD(i + d, n)];
}

static void panel_label(int i, char *name, char *val, int n)
{
    switch (i)
    {
        case 0: snprintf(name, n, "%s", raw_preset > 0 && raw_preset < RAW_PRESET_COUNT ? raw_preset_rating[raw_preset] : "Preset");
                snprintf(val, n, "%s", panel_preset_names[COERCE(raw_preset, 0, RAW_PRESET_COUNT - 1)]);
                break;
        case 1: snprintf(name, n, "FPS");
                snprintf(val, n, "%s", is_movie_mode() ? "movie" : panel_fps_names[PHOTO_LV_FPS_IDX]);
                break;
        case 2: snprintf(name, n, "ISO");
                if (!sensor_gain)                   snprintf(val, n, "Canon");
                else if (sensor_gain <= 7)          snprintf(val, n, "%d", 100 << (sensor_gain - 1));
                else if (sensor_gain == SG_PROBE)   snprintf(val, n, "probe");
                else if (sensor_gain == SG_AUTO)    snprintf(val, n, "auto %d", 100 << sg_auto_level);
                else { static const char *dn[3] = { "D100/800", "D100/1600", "D200/1600" };
                       snprintf(val, n, "%s", dn[sensor_gain - SG_PROBE - 1]); }
                break;
        case 3: snprintf(name, n, "Format");
                snprintf(val, n, "%s", panel_format_names[COERCE(output_format, 0, 5)]);
                break;
        case 4: snprintf(name, n, "Timelapse");
                snprintf(val, n, "%s", panel_tl_names[COERCE(raw_timelapse, 0, 9)]);
                break;
        case 5: snprintf(name, n, "More");
                snprintf(val, n, "%s", silent_on() > 0 ? "silent ON" : "tools");
                break;
    }
}

static void panel_change(int d)
{
    switch (panel_sel)
    {
        case 0:
            raw_preset = panel_step(panel_presets, COUNT(panel_presets), raw_preset, d);
            raw_preset_apply(raw_preset);
            break;
        case 1:
            if (!is_movie_mode()) photo_lv_fps = panel_step(panel_fps, COUNT(panel_fps), photo_lv_fps, d);
            break;
        case 2:
            sensor_gain = panel_step(panel_gains, COUNT(panel_gains), sensor_gain, d);
            break;
        case 3:
            output_format = panel_step(panel_formats, COUNT(panel_formats), output_format, d);
            raw_preset = 0;
            refresh_raw_settings(1);
            break;
        case 4:
            raw_timelapse = MOD(raw_timelapse + d, 10);
            break;
        case 5:
            raw_frame_outline = !raw_frame_outline;
            if (!raw_frame_outline) rec_frame_erase();
            break;
    }
}

/* Picker (2026-12-03): in LiveView only touch reaches ML, and stepping a setting one value per
 * tap was slow. A tap on a panel button now shows every choice of that setting as a grid above
 * the panel; one tap picks it. A tap outside the grid, the same button again, half-shutter or REC
 * closes it (REC then needs a second press: nothing may be drawn or erased once a take starts).
 * Button 6 ("More") holds the tools that were only in the menus. */
static int picker_for = -1, picker_shown = 0;
#define PK_COLS 4
#define PK_W 170
#define PK_H 50
#define PK_X0 20
#define PK_BOTTOM (PANEL_Y - 40)
#define PK_TOP 108
static const char *picker_titles[PANEL_N] = { "Preset", "FPS", "ISO", "Format", "Timelapse", "More" };

static void iso_name(int v, char *val, int n)
{
    if (!v)                   snprintf(val, n, "Canon");
    else if (v <= 7)          snprintf(val, n, "%d", 100 << (v - 1));
    else if (v == SG_PROBE)   snprintf(val, n, "probe");
    else if (v == SG_AUTO)    snprintf(val, n, "ML auto");
    else { static const char *dn[3] = { "D100/800", "D100/1600", "D200/1600" };
           snprintf(val, n, "%s", dn[COERCE(v - SG_PROBE - 1, 0, 2)]); }
}

static int picker_count(int c)
{
    switch (c)
    {
        case 0: return COUNT(panel_presets);
        case 1: return is_movie_mode() ? 0 : COUNT(panel_fps);
        case 2: return COUNT(panel_gains);
        case 3: return COUNT(panel_formats);
        case 4: return 10;
        case 5: return 4;
    }
    return 0;
}

static int picker_y0(int c)
{
    return PK_BOTTOM - (picker_count(c) + PK_COLS - 1) / PK_COLS * PK_H;
}

/* option k of setting c: small top line (may be empty) and value; returns 1 if it is the current one */
static int picker_label(int c, int k, char *top, char *val, int n)
{
    top[0] = 0;
    switch (c)
    {
        case 0: { int p = panel_presets[k];
                  snprintf(top, n, "%s", raw_preset_rating[p]); snprintf(val, n, "%s", panel_preset_names[p]);
                  return raw_preset == p; }
        case 1: snprintf(val, n, "%s", panel_fps_names[panel_fps[k]]); return photo_lv_fps == panel_fps[k];
        case 2: iso_name(panel_gains[k], val, n); return sensor_gain == panel_gains[k];
        case 3: snprintf(val, n, "%s", panel_format_names[panel_formats[k]]); return output_format == panel_formats[k];
        case 4: snprintf(val, n, "%s", panel_tl_names[k]); return raw_timelapse == k;
        case 5:
            switch (k)
            {
                case 0: snprintf(top, n, "Frame outline"); snprintf(val, n, "%s", raw_frame_outline ? "ON" : "OFF");
                        return raw_frame_outline;
                case 1: { int v = silent_on(); snprintf(top, n, "Silent photo");
                          snprintf(val, n, "%s", v < 0 ? "no module" : v ? "ON" : "OFF"); return v > 0; }
                case 2: snprintf(top, n, "Card write");
                        snprintf(val, n, "%s", crx_min_write == 1 ? "8 MB" : crx_min_write == 2 ? "16 MB" : "1 frame"); return 0;
                case 3: snprintf(top, n, "everything"); snprintf(val, n, "ML menu"); return 0;
            }
    }
    return 0;
}

/* returns 1 to keep the grid open (the More toggles), 0 to close it */
static int picker_apply(int c, int k)
{
    switch (c)
    {
        case 0: raw_preset = panel_presets[k]; raw_preset_apply(raw_preset); return 0;
        case 1: photo_lv_fps = panel_fps[k]; return 0;
        case 2: sensor_gain = panel_gains[k]; return 0;
        case 3: output_format = panel_formats[k]; raw_preset = 0; refresh_raw_settings(1); return 0;
        case 4: raw_timelapse = k; return 0;
        case 5:
            switch (k)
            {
                case 0: raw_frame_outline = !raw_frame_outline; if (!raw_frame_outline) rec_frame_erase(); return 1;
                case 1: test_silent(0, 1); return 1;
                case 2: crx_min_write = MOD(crx_min_write + 1, 3); return 1;
                case 3: panel_focus = 0; gui_open_menu(); return 0;
            }
    }
    return 0;
}

static int picker_hit(int x, int y)
{
    int c = picker_for, y0 = picker_y0(c);
    if (y < y0 || y >= PK_BOTTOM || x < PK_X0 || x >= PK_X0 + PK_COLS * PK_W) return -1;
    int k = (y - y0) / PK_H * PK_COLS + (x - PK_X0) / PK_W;
    return k < picker_count(c) ? k : -1;
}

static void picker_erase()
{
    if (!picker_shown) return;
    bmp_fill(COLOR_EMPTY, 0, PK_TOP, 720, PK_BOTTOM - PK_TOP + 4);
    picker_shown = 0;
}

static void picker_draw()
{
    int c = picker_for, n = picker_count(c);
    if (c < 0 || n <= 0) { picker_erase(); return; }
    char top[24], val[24];
    int y0 = picker_y0(c);
    bmp_fill(COLOR_EMPTY, 0, PK_TOP, 720, PK_BOTTOM - PK_TOP + 4);
    bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, y0 - 28, " %s: tap one ", picker_titles[c]);
    for (int k = 0; k < n; k++)
    {
        int x = PK_X0 + (k % PK_COLS) * PK_W, y = y0 + (k / PK_COLS) * PK_H;
        int cur = picker_label(c, k, top, val, sizeof(val));
        int bg = cur ? COLOR_YELLOW : COLOR_BLACK, fg = cur ? COLOR_BLACK : COLOR_WHITE;
        int tc = cur ? COLOR_BLACK : COLOR_GRAY(70);
        if (c == 0 && !cur)
        {
            char r = top[0];      /* B(EST) G(OOD) M(AX) S(OFT) T(EST), as on the panel */
            tc = r == 'B' ? COLOR_GREEN1 : r == 'G' ? COLOR_CYAN : r == 'M' ? COLOR_YELLOW : r == 'S' ? COLOR_ORANGE : COLOR_RED;
        }
        bmp_fill(bg, x + 3, y + 3, PK_W - 6, PK_H - 6);
        bmp_draw_rect(COLOR_GRAY(50), x + 3, y + 3, PK_W - 6, PK_H - 6);
        if (top[0])
        {
            bmp_printf(FONT(FONT_SMALL, tc, bg) | FONT_ALIGN_CENTER, x + PK_W / 2, y + 6, "%s", top);
            bmp_printf(FONT(FONT_MED, fg, bg) | FONT_ALIGN_CENTER, x + PK_W / 2, y + 21, "%s", val);
        }
        else
            bmp_printf(FONT(FONT_MED, fg, bg) | FONT_ALIGN_CENTER, x + PK_W / 2, y + 14, "%s", val);
    }
    picker_shown = 1;
}

/* the panel is also wanted with silent photos on (they turn RAW video off), so it can turn them off */
static int panel_raw_ok()
{
    return raw_video_enabled || silent_on() > 0;
}

static int panel_wanted()
{
    return raw_panel && panel_raw_ok() && lv && RAW_IS_IDLE && RAW_LV_MODE_OK && display_is_on()
           && !gui_menu_shown() && (panel_focus || raw_panel == 2);
}

static void panel_draw()
{
    char name[24], val[24];
    for (int i = 0; i < PANEL_N; i++)
    {
        int x = i * PANEL_W;
        int sel = panel_focus && i == panel_sel;
        int bg = sel ? COLOR_YELLOW : COLOR_BLACK;
        int fg = sel ? COLOR_BLACK : COLOR_WHITE;
        panel_label(i, name, val, sizeof(name));
        bmp_fill(bg, x + 2, PANEL_Y, PANEL_W - 4, PANEL_H);
        int nc = sel ? COLOR_BLACK : COLOR_GRAY(60);
        if (i == 0 && !sel && raw_preset > 0 && raw_preset < RAW_PRESET_COUNT)
        {
            char r = raw_preset_rating[raw_preset][0];      /* B(EST) G(OOD) M(AX) S(OFT) T(EST) */
            nc = r == 'B' ? COLOR_GREEN1 : r == 'G' ? COLOR_CYAN : r == 'M' ? COLOR_YELLOW
               : r == 'S' ? COLOR_ORANGE : COLOR_RED;
        }
        bmp_printf(FONT(FONT_SMALL, nc, bg) | FONT_ALIGN_CENTER, x + PANEL_W / 2, PANEL_Y + 3, "%s", name);
        bmp_printf(FONT(FONT_MED, fg, bg) | FONT_ALIGN_CENTER, x + PANEL_W / 2, PANEL_Y + 18, "%s", val);
    }
    /* tap: the full ML menu (2026-11-30: keys may not reach the panel, touch does) */
    bmp_fill(COLOR_GRAY(40), PANEL_MENU_X + 2, PANEL_Y, 720 - PANEL_MENU_X - 4, PANEL_H);
    bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_GRAY(40)) | FONT_ALIGN_CENTER,
               (PANEL_MENU_X + 720) / 2, PANEL_Y + 3, "ML");
    bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_GRAY(40)) | FONT_ALIGN_CENTER,
               (PANEL_MENU_X + 720) / 2, PANEL_Y + 18, "menu");
    /* line above: how long a take lasts with these settings; the hint above that while picking */
    char est[64];
    int ec = panel_take_estimate(est, sizeof(est));
    bmp_fill(COLOR_EMPTY, 0, PANEL_Y - 36, 720, 34);
    bmp_printf(FONT(FONT_SMALL, ec, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, PANEL_Y - 18, "%s", est);
    if (panel_focus)
        bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BLACK) | FONT_ALIGN_CENTER, 360, PANEL_Y - 36,
                   picker_for >= 0 ? "tap a choice   tap outside: close" : "tap a button: all its choices   ML menu: everything");
    if (picker_for >= 0) picker_draw(); else picker_erase();
    panel_shown = 1;
}

static void panel_erase()
{
    picker_for = -1;
    picker_erase();
    if (!panel_shown) return;
    bmp_fill(COLOR_EMPTY, 0, PANEL_Y - 36, 720, PANEL_H + 36);
    panel_shown = 0;
}

/* Touch coordinates (2026-11-30, ROM0): eventproc DebugTch_RegNotifyTouch registers a printer
 * "test (X:%d,Y:%d) Touch:%d, ID:%d" through RegisterReceiveTouchEventCallback (0xe0144810),
 * which for the M50's panel (type 2, FUN_e012d16c) stores ONE callback: at *(0x8f8c) + 0x18,
 * or 0x8f8c + 4 before the driver object exists. So Canon's GUI has that slot. We wrap it: our
 * trampoline notes r0..r3 (x, y, touch, id per that string) in a ring and jumps on to Canon's
 * callback with every register and the stack untouched. Nothing else is done in the callback
 * (it may run in the touch driver's own task). The panel uses the noted x / y only when they
 * look like 720x480 screen coordinates; everything is logged for checking. */
#define TOUCH_DRV_PTR 0x8f8c
static volatile uint32_t touch_orig = 0;
static volatile uint32_t *touch_slot = 0;
static volatile struct { uint32_t r0, r1, r2, r3, ms; } touch_ring[8];
static volatile uint32_t touch_n = 0;

static void __attribute__((used)) touch_note(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3)
{
    uint32_t n = touch_n & 7;
    touch_ring[n].r0 = r0; touch_ring[n].r1 = r1; touch_ring[n].r2 = r2; touch_ring[n].r3 = r3;
    touch_ring[n].ms = get_ms_clock();
    touch_n++;
}

static void __attribute__((naked)) touch_tramp(void)
{
    asm volatile(
        "push {r0-r5, ip, lr}\n"       /* 8 registers: keeps the stack 8-byte aligned */
        "ldr ip, =touch_note\n"
        "blx ip\n"
        "pop {r0-r5, ip, lr}\n"
        "ldr ip, =touch_orig\n"
        "ldr ip, [ip]\n"
        "bx ip\n"
        ".ltorg\n");
}

static int touch_hook_try()
{
    uint32_t drv = *(volatile uint32_t *) TOUCH_DRV_PTR;
    volatile uint32_t *slot = (drv >= 0x1000 && drv < 0x40000000 && !(drv & 3))
                              ? (volatile uint32_t *) (drv + 0x18) : (volatile uint32_t *) (TOUCH_DRV_PTR + 4);
    uint32_t cur = *slot;
    if (cur == (uint32_t) &touch_tramp) return 1;               /* still ours */
    /* Canon's callback: thumb code in ROM */
    if (!(cur >= 0xe0000000 && cur < 0xe2000000 && (cur & 1))) return 0;
    touch_orig = cur;
    touch_slot = slot;
    *slot = (uint32_t) &touch_tramp;
    printf("Touch: callback %x at %x wrapped\n", cur, (uint32_t) slot);
    return 1;
}

/* latest noted touch within max_ms, as screen x/y; 0 if none or not screen-like */
static int touch_xy(int max_ms, int *x, int *y)
{
    if (!touch_n) return 0;
    uint32_t n = (touch_n - 1) & 7;
    if (get_ms_clock() - (int) touch_ring[n].ms > max_ms) return 0;
    uint32_t a = touch_ring[n].r0, b = touch_ring[n].r1;
    if (a >= 720 || b >= 480) return 0;
    *x = a; *y = b;
    return 1;
}

/* touch learning: the M50 sends 0x7f (down), 0x81 (move), 0x80 (up); where are x/y? */
static void __attribute__((unused)) panel_log_touch(struct event *e)
{
    static int moves = 0;
    if (e->param == 0x81 && ++moves > 12) return;
    if (e->param == 0x7f) moves = 0;
    if (touch_n)
    {
        uint32_t n = (touch_n - 1) & 7;
        printf("touchcb #%d: %d %d %d %d (%d ms ago)\n", touch_n, touch_ring[n].r0, touch_ring[n].r1,
               touch_ring[n].r2, touch_ring[n].r3, get_ms_clock() - (int) touch_ring[n].ms);
    }
    uint32_t o = (uint32_t) e->obj;
    if (o >= 0x1000 && o < 0x40000000 && !(o & 3))
    {
        volatile uint32_t *w = (volatile uint32_t *) o;
        printf("touch 0x%x arg %x obj %x: %x %x %x %x %x %x %x %x\n", e->param, e->arg, o,
               w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    else
        printf("touch 0x%x arg %x obj %x\n", e->param, e->arg, o);
}

/* M50 raw GUI event codes (platform/M50.110/gui.h; modules can't include it) */
#define K50_MFN 0x1a
#define K50_INFO 0x08
#define K50_MENU 0x06
#define K50_SET 0x04
#define K50_UNSET 0x05
#define K50_RIGHT 0x2d
#define K50_UNRIGHT 0x2e
#define K50_LEFT 0x2f
#define K50_UNLEFT 0x30
#define K50_UP 0x31
#define K50_UNUP 0x32
#define K50_DOWN 0x33
#define K50_UNDOWN 0x34
#define K50_WHEEL_L 0x02
#define K50_WHEEL_R 0x03
#define K50_REC 0x20

/* 1 = pass on, 0 = swallowed */
static int panel_key(struct event *e)
{
    if (IS_FAKE(e) || !is_camera("M50", "*")) return 1;
    int p = e->param;
    if (p == 0x7f || p == 0x80 || p == 0x81)
    {
        /* a tap on the panel row (only if the coordinates look real) opens that button's grid of
         * choices; a tap in the grid picks one. Canon doesn't get these taps, nor any tap while a
         * grid is open (closing it shouldn't also move the AF point). */
        int x, y;
        if (panel_shown && RAW_IS_IDLE && touch_xy(300, &x, &y))
        {
            int in_panel = y >= PANEL_Y - 4 && y < PANEL_Y + PANEL_H + 8;
            int in_grid = picker_for >= 0 && picker_hit(x, y) >= 0;
            if (in_panel || picker_for >= 0)
            {
                if (p != 0x80) return 0;
                panel_t = get_ms_clock(); panel_dirty = 1;
                if (in_grid)
                {
                    if (!picker_apply(picker_for, picker_hit(x, y))) picker_for = -1;
                }
                else if (!in_panel) picker_for = -1;
                else if (x >= PANEL_MENU_X)
                {
                    picker_for = -1; panel_focus = 0;
                    gui_open_menu();
                }
                else
                {
                    int i = COERCE(x / PANEL_W, 0, PANEL_N - 1);
                    panel_sel = i; panel_focus = 1;
                    picker_for = (picker_for == i || picker_count(i) <= 0) ? -1 : i;
                }
                return 0;
            }
            /* a tap elsewhere closes the panel (M.Fn mode); Canon still gets the tap */
            if (p == 0x80 && panel_focus)
            {
                panel_focus = 0; panel_dirty = 1;
            }
        }
        return 1;
    }
    /* grid open: REC closes it and does nothing else (press again to record: no drawing or
     * erasing is allowed once a take runs); half-shutter closes it and goes on to Canon */
    if (picker_for >= 0 && !RAW_IS_IDLE) picker_for = -1;     /* never block REC-to-stop */
    if (picker_for >= 0 && (p == K50_REC || p == 0x61))
    {
        picker_for = -1; panel_dirty = 1;
        return 0;
    }
    if (picker_for >= 0 && p == 0x5b) { picker_for = -1; panel_dirty = 1; }
    if (!raw_panel || !panel_raw_ok() || !lv || !RAW_IS_IDLE || !RAW_LV_MODE_OK || gui_menu_shown())
    {
        panel_focus = 0;
        return 1;
    }
    if (!panel_focus)
    {
        if (p == K50_MFN)    /* M.Fn on M50 */
        {
            if (panel_shown) gui_open_menu();   /* "always shown": M.Fn is the ML menu again */
            else { panel_focus = 1; panel_t = get_ms_clock(); panel_dirty = 1; }
            return 0;
        }
        return 1;
    }
    panel_t = get_ms_clock();
    if (p != 0x79) printf("Panel: key 0x%x\n", p);
    switch (p)
    {
        case K50_MFN:        /* second M.Fn: the full ML menu, as before */
            panel_focus = 0; panel_dirty = 1;
            gui_open_menu();
            return 0;
        case K50_INFO: case K50_MENU:
            panel_focus = 0; panel_dirty = 1;
            return 0;
        case K50_LEFT:  panel_sel = MOD(panel_sel - 1, PANEL_N); panel_dirty = 1; return 0;
        case K50_RIGHT: panel_sel = MOD(panel_sel + 1, PANEL_N); panel_dirty = 1; return 0;
        case K50_UP: case K50_SET: case K50_WHEEL_R:
            panel_change(1); panel_dirty = 1; return 0;
        case K50_DOWN: case K50_WHEEL_L:
            panel_change(-1); panel_dirty = 1; return 0;
        case K50_UNLEFT: case K50_UNRIGHT: case K50_UNUP: case K50_UNDOWN:
        case K50_UNSET:
            return 0;
        case K50_REC: case 0x61:
            panel_focus = 0;    /* the take starts: the banner task erases nothing mid-take */
            return 1;
        case 0x5b: case 0x5c: case 0x5f: case 0x60: case 0x79:   /* half-shutter, periodic */
            return 1;
    }
    /* 2026-11-30 on camera: with the panel open, the buttons still did Canon things. Modal now:
     * any other key is swallowed while the panel has focus, and logged (idle, so no card write
     * mid-take), to learn which codes the buttons really send in LiveView. */
    printf("Panel: key 0x%x swallowed\n", p);
    return 0;
}

static void raw_banner_task()
{
    int shown = 0;
    TASK_LOOP
    {
        /* wake every 50 ms for the panel (keys feel instant), full work every 500 ms */
        for (int w = 0; w < 10 && !panel_dirty; w++) msleep(50);
        if (!is_camera("M50", "*")) break;
        if ((panel_focus || picker_for >= 0) && get_ms_clock() - panel_t > 15000) { panel_focus = 0; picker_for = -1; panel_dirty = 1; }
        {
            /* wrap Canon's touch callback (again if Canon re-registered its own), every ~2 s */
            static int t_last = 0;
            if (raw_panel && get_ms_clock() - t_last > 2000) { t_last = get_ms_clock(); touch_hook_try(); }
            /* panel OFF: give Canon its own callback back */
            if (!raw_panel && touch_slot && *touch_slot == (uint32_t) &touch_tramp && touch_orig)
            {
                *touch_slot = touch_orig;
                printf("Touch: callback %x restored\n", touch_orig);
            }
        }
        if (panel_dirty && RAW_IS_IDLE)
        {
            panel_dirty = 0;
            if (panel_wanted()) panel_draw(); else panel_erase();
        }

        /* 2026-11-29: drawing while a take runs reboots the camera. Lossless: ASSERT
         * ImageController.c:905 in INT130h, every take after 15-19 frames = the first HUD
         * redraw (each ML redraw fires Canon's Ximr compositor). Uncompressed 10-bit too
         * (M29-1419, 2 frames, no crash log). So while a take starts, runs or stops, ML draws
         * nothing at all: the banner stays frozen. */
        if (!RAW_IS_IDLE)
        {
            shown = 0;
            continue;
        }

        /* readout log for the high-fps hunt: Canon's VD table (ROM 0xe19f1ec4) has much shorter
         * frames for seq 6 rate 10/11 (0x1a5/0x1f9: HFR 120/100?), seq 2 (0x159), seq 19 (0x54).
         * Log every change of readout / timers in any mode (console only, nothing drawn). */
        if (lv)
        {
            static uint32_t last_sig = 0;
            uint32_t sm = *(volatile uint32_t *) (0xef24 + 8);
            uint32_t seq = *(volatile uint32_t *) M50_VD_SEQ_MODE;
            uint32_t rate = *(volatile uint16_t *) M50_VD_SEQ_RATE;
            uint32_t ta = *(volatile uint32_t *) M50_FPS_TIMER_A;
            uint32_t tb = *(volatile uint32_t *) M50_FPS_TIMER_B;
            uint32_t tg_seq = *(volatile uint32_t *) (0x123c8 + 0x60);
            uint32_t tg_rate = *(volatile uint32_t *) (0x123c8 + 0x64);
            /* Canon flickers timer B by 1 (0x26e / 0x26f): ignore its low bit */
            uint32_t sig = (sm << 24) ^ (seq << 16) ^ (rate << 12) ^ (ta << 8) ^ (tb >> 1) ^ (tg_seq << 20) ^ (tg_rate << 4);
            if (sig != last_sig)
            {
                last_sig = sig;
                int fps = (ta && tb) ? (int)(27000000000LL / ((int64_t)(ta + 1) * (tb + 1))) : 0;
                printf("Readout: movie=%d SensorMode %d seq %d rate %d (TG %d/%d) timer A %x B %x -> %d.%03d fps, raw %dx%d, zoom x%d\n",
                       is_movie_mode(), sm, seq, rate, tg_seq, tg_rate, ta, tb, fps / 1000, fps % 1000,
                       raw_info.width, raw_info.height, lv_dispsize);
            }
        }
        (void) raw_rec_hud_draw;
        int want = raw_banner && raw_video_enabled && lv && RAW_IS_IDLE && RAW_LV_MODE_OK && display_is_on()
                   && !gui_menu_shown() && raw_info.width && res_x && !get_halfshutter_pressed();
        if (want)
        {
            if (raw_banner_expo) exposure_measure(); else expo_valid = 0;
            raw_banner_draw();
            if (picker_for < 0) rec_frame_draw();
            shown = 1;
        }
        else if (shown)
        {
            if (!gui_menu_shown())
            {
                bmp_fill(COLOR_EMPTY, 0, BANNER_Y, 720, BANNER_H);
                rec_frame_erase();
            }
            shown = 0;
        }
        /* ML auto ISO needs the exposure numbers even with the banner (or its assistant) off */
        if ((!want || !raw_banner_expo) && sensor_gain == SG_AUTO && raw_video_enabled && lv && RAW_IS_IDLE
            && RAW_LV_MODE_OK && raw_info.width && res_x)
            exposure_measure();
        if (RAW_IS_IDLE)
        {
            if (panel_wanted()) panel_draw();
            else if (panel_shown && !gui_menu_shown()) panel_erase();
        }
    }
}

static unsigned int raw_rec_init()
{
    /* photo_lv_24p() itself only matches the M50 photo-LV timer state */
    evf_setparam_pre_hook = photo_lv_setparam_pre;

    cam_eos_m = is_camera("EOSM", "2.0.2");
    cam_5d2   = is_camera("5D2",  "2.1.2");
    cam_50d   = is_camera("50D",  "1.0.9");
    cam_550d  = is_camera("550D", "1.0.9");
    cam_6d    = is_camera("6D",   "1.1.6");
    cam_600d  = is_camera("600D", "1.0.2");
    cam_650d  = is_camera("650D", "1.0.4");
    cam_7d    = is_camera("7D",   "2.0.3");
    cam_7d2   = is_camera("7D2",  "1.1.2");
    cam_70d   = is_camera("70D",  "1.1.2");
    cam_700d  = is_camera("700D", "1.1.5");
    cam_60d   = is_camera("60D",  "1.1.1");
    cam_100d  = is_camera("100D", "1.0.1");
    cam_500d  = is_camera("500D", "1.1.1");
    cam_1100d = is_camera("1100D", "1.0.5");

    cam_5d3_113 = is_camera("5D3",  "1.1.3");
    cam_5d3_123 = is_camera("5D3",  "1.2.3");
    cam_5d3 = (cam_5d3_113 || cam_5d3_123);

    // Only enable card spanning if dual slot cam,
    // and both SD and CF cards are present.
    //
    // FIXME this is fairly horrible logic and should be changed when we
    // expose cam properties directly to modules.
    if ((cam_5d3 || cam_7d2)
        && (is_dir("A:/") && is_dir("B:/"))
       )
    {
        is_card_spanning_possible = 1;
    }

    if (cam_5d2 || cam_50d)
    {
       raw_video_menu[0].help = "Record RAW video. Press SET to start.";
    }

    // Hide card spanning on unsupported cams
    for (struct menu_entry *e = raw_video_menu[0].children; !MENU_IS_EOL(e); e++)
    {
        if (!is_card_spanning_possible && streq(e->name, "Card Spanning"))
        {
            e->shidden = 1;
            card_spanning = 0; /* Just to make sure */
        }
    }

    int version = get_digic_version();
    if (version > 5)
    { // hide features unsupported on modern cams
        raw_video_menu->children[11].shidden = 1; // Hide "Small hacks"
        small_hacks = 0;
    }
    if (version != 5 && is_camera("M50", "*"))
    { // M50: lossless = Canon's CRX encoder; 3 = 14-bit, 4 = 12-bit (EDMAC >> 2), 5 = 10-bit (12-bit + CRX field 2)
        raw_video_menu->children[2].max = 5;
        if (output_format > 5) output_format = 0;
    }
    else if (version != 5)
    { // so far, only Digic 5 has working lossless compression, hide on other cams
        if (raw_video_menu->children[2].max > 2)
        {
            raw_video_menu->children[2].max = 2; // hide lossless options, which are 3, 4, 5
            output_format = 0; // plain 14-bit, no lossless support on D4, D678 (yet)
        }
    }

    menu_add("Movie", raw_video_menu, COUNT(raw_video_menu));
    menu_add("M50 Tests", test_menu, COUNT(test_menu));
    task_create("test_ui", 0x1e, 0x800, test_ui_task, 0);

    /* hack: force proper alignment in menu */
    raw_video_menu->children->parent_menu->split_pos = 15;

    lvinfo_add_items(info_items, COUNT(info_items));

    /* some cards may like this */
    if (warm_up)
    {
        NotifyBox(100000, "Card warming up...");
        char warmup_filename[100];
        snprintf(warmup_filename, sizeof(warmup_filename), "%s/warmup.raw", get_dcim_dir());
        FILE* f = FIO_CreateFile(warmup_filename);
        if (f)
        {
            FIO_WriteFile(f, (void*)0x40000000, 8*1024*1024 * (1 << warm_up));
            FIO_CloseFile(f);
            FIO_RemoveFile(warmup_filename);
        }
        NotifyBoxHide();
    }
    
    /* allocate queue that other modules will fill with blocks to write to the current file */
    mlv_block_queue = msg_queue_create("mlv_block_queue", 100);

    lossless_ok = lossless_init();
    if (lossless_ok && OUTPUT_COMPRESSION_REQUESTED)
    {
        lossless_m50_prealloc();   /* M50 CRX: before any shoot memory is taken */
    }

    settings_sem = create_named_semaphore(NULL, SEM_CREATE_UNLOCKED);
    if (is_card_spanning_possible)
        write_queue_sem = create_named_semaphore("queue_sem", SEM_CREATE_UNLOCKED);

    ASSERT(((uint32_t)task_create("compress_task", 0x0F, 0x1000, compress_task, (void*)0) & 1) == 0);
    task_create("raw_banner", 0x1e, 0x1000, raw_banner_task, (void*)0);
    task_create("sensor_gain", 0x1e, 0x1000, sensor_gain_task, (void*)0);

    return 0;
}

static unsigned int raw_rec_deinit()
{
    if (evf_setparam_pre_hook == photo_lv_setparam_pre)
        evf_setparam_pre_hook = 0;
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(raw_rec_init)
    MODULE_DEINIT(raw_rec_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_VSYNC, raw_rec_vsync_cbr, 0)
    MODULE_CBR(CBR_VSYNC_SETPARAM, raw_rec_vsync_setparam_cbr, 0)
    MODULE_CBR(CBR_KEYPRESS_RAW, raw_rec_keypress_cbr_raw, 0)
    MODULE_CBR(CBR_SHOOT_TASK, raw_rec_polling_cbr, 0)
    MODULE_CBR(CBR_DISPLAY_FILTER, raw_rec_update_preview, 0)
    MODULE_NAMED_CBR("snd_rec_enabled", h264_proxy_snd_rec_cbr)
MODULE_CBRS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(raw_video_enabled)
    MODULE_CONFIG(resolution_index_x)
    MODULE_CONFIG(res_x_fine)
    MODULE_CONFIG(aspect_ratio_index)
    MODULE_CONFIG(measured_write_speed)
    MODULE_CONFIG(pre_record)
    MODULE_CONFIG(rec_trigger)
    MODULE_CONFIG(card_spanning)
    MODULE_CONFIG(dolly_mode)
    MODULE_CONFIG(preview_mode)
    MODULE_CONFIG(use_srm_memory)
    MODULE_CONFIG(photo_lv_fps)
    MODULE_CONFIG(photo_lv_vdfix)
    MODULE_CONFIG(photo_lv_shutter)
    MODULE_CONFIG(movie4k_fps)
    MODULE_CONFIG(photo_lv_expcode)
    MODULE_CONFIG(allow_photo_lv)
    MODULE_CONFIG(small_hacks)
    MODULE_CONFIG(warm_up)
    MODULE_CONFIG(sync_beep)
    MODULE_CONFIG(output_format)
    MODULE_CONFIG(lossless_movie)
    MODULE_CONFIG(test_ui)
    MODULE_CONFIG(test_k4_size)
    MODULE_CONFIG(crx_min_write)
    MODULE_CONFIG(raw_preset)
    MODULE_CONFIG(raw_banner)
    MODULE_CONFIG(raw_banner_expo)
    MODULE_CONFIG(raw_timelapse)
    MODULE_CONFIG(raw_frame_outline)
    MODULE_CONFIG(raw_panel)
    MODULE_CONFIG(h264_proxy_menu)
MODULE_CONFIGS_END()
