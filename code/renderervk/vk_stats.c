/*
 * vk_stats.c -- r_vkStats: where a frame's CPU time goes, in microseconds.
 *
 * The engine's frame loop counts whole milliseconds, so fps and timedemo
 * can't show renderer costs below a millisecond. This times the renderer's
 * own stages with a microsecond clock and prints averages every
 * VK_STATS_FRAMES frames:
 *
 *   front end  RE_BeginFrame to RE_EndFrame: cgame's drawing and the renderer
 *              calls it makes (scene setup, culling, surface sorting)
 *   back end   RE_EndFrame to the swap: recording the frame's commands
 *   submit     submitting, acquiring and presenting
 *   throttle   waiting for the GPU to finish an earlier frame
 *   rest       the rest of the engine frame: server, input, sound, and the
 *              frame loop's own wait for its next millisecond
 */

#include "tr_local.h"
#include "vk_local.h"
#include "vk_imp.h"

#define VK_STATS_FRAMES 500

static cvar_t* r_vkStats;

static struct {
    uint64_t marks[VK_STATS_POINTS];
    uint64_t lastBegin;
    uint64_t sums[VK_STATS_POINTS];  // per stage: time from the previous point
    uint64_t wall;
    int      counts[VK_STATS_COUNTERS];
    int      frames;
} s;



void vk_stats_init(void) {
    r_vkStats = ri.Cvar_Get("r_vkStats", "0", CVAR_TEMP);
    ri.Cvar_SetDescription(r_vkStats, "Print the renderer's CPU time per frame in microseconds, split by stage, every 500 frames. For development.");
    Com_Memset(&s, 0, sizeof(s));
}



void vk_stats_mark(vkStatsPoint_t in_point) {
    uint64_t now;
    int      i;

    // off: forget everything, so turning it on starts a clean batch
    if (!r_vkStats || !r_vkStats->integer) {
        if (s.lastBegin) {
            Com_Memset(&s, 0, sizeof(s));
        }
        return;
    }

    now = VKimp_Microseconds();

    if (in_point == VK_STATS_BEGIN_FRAME) {
        if (s.lastBegin) {
            s.wall += now - s.lastBegin;
        }
        s.lastBegin = now;
        s.marks[in_point] = now;
        return;
    }

    // a frame that began before stats were on, or a point out of order: skip it
    if (!s.marks[VK_STATS_BEGIN_FRAME] || s.marks[in_point - 1] < s.marks[VK_STATS_BEGIN_FRAME]) {
        return;
    }
    s.marks[in_point] = now;
    s.sums[in_point] += now - s.marks[in_point - 1];

    if (in_point != VK_STATS_FRAME_DONE || ++s.frames < VK_STATS_FRAMES) {
        return;
    }

    {
        double   n = (double)s.frames;
        uint64_t stages = 0;

        for (i = 1; i < VK_STATS_POINTS; i++) {
            stages += s.sums[i];
        }
        ri.Printf(PRINT_ALL, "Vulkan stats, %d frames: frame %.0f us = front end %.0f + back end %.0f + submit %.0f + throttle %.0f + rest %.0f | per frame: %.0f draws, %.0f pipeline binds, %.0f descriptor pushes\n", s.frames, s.wall / n, s.sums[VK_STATS_END_FRAME] / n, s.sums[VK_STATS_BACKEND_DONE] / n, s.sums[VK_STATS_PRESENTED] / n, s.sums[VK_STATS_FRAME_DONE] / n, (s.wall > stages ? s.wall - stages : 0) / n, s.counts[VK_STATS_DRAWS] / n, s.counts[VK_STATS_PIPELINE_BINDS] / n, s.counts[VK_STATS_DESCRIPTOR_PUSHES] / n);
    }

    Com_Memset(s.sums, 0, sizeof(s.sums));
    Com_Memset(s.counts, 0, sizeof(s.counts));
    s.wall   = 0;
    s.frames = 0;
}



void vk_stats_count(vkStatsCounter_t in_counter) {
    if (r_vkStats && r_vkStats->integer) {
        s.counts[in_counter]++;
    }
}
