// SPDX-License-Identifier: GPL-2.0-only
/*
 * Count the video frames that the decoder makes and that the screen shows, to
 * tell whether a video plays smoothly.
 *
 * The screen shows a video frame when a plane gets a new YUV framebuffer. A
 * video that SurfaceFlinger draws with the GPU has no such plane, then only
 * the decoder and the updates of the screen are counted.
 *
 * For debugging only.
 */
#include <drm/drm_atomic.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/surya_log.h>

#define WINDOW_S	5
#define NR_WINDOWS	72
/* A frame stays on for this many periods of 120 Hz, the last one is more */
#define NR_STEPS	13
#define STEP_US		8333
/* Longer is a pause or the next video */
#define PAUSE_US	USEC_PER_SEC

static struct window {
	u32 nr;			/* time / WINDOW_S */
	/* decoder */
	u32 width, height, decoded, clk_mhz;
	u32 deltas;
	u64 delta_us;
	/* video on the screen */
	u32 shown, pauses, longest_us;
	u32 steps[NR_STEPS];
	/* everything on the screen */
	u32 commits, fence_us, commit_us;
} windows[NR_WINDOWS];
static unsigned int last;
static DEFINE_SPINLOCK(lock);

/* The windows without any frame are left out */
static struct window *get_window(ktime_t now)
{
	u32 nr = div_u64(ktime_to_ms(now), WINDOW_S * MSEC_PER_SEC);

	if (windows[last].nr != nr) {
		/* Keep the ones with video, the screen alone says little */
		if (windows[last].decoded || windows[last].shown)
			last = (last + 1) % NR_WINDOWS;
		memset(&windows[last], 0, sizeof(windows[last]));
		windows[last].nr = nr;
	}
	return &windows[last];
}

/* A frame of the decoder, @ts_us is its time in the video */
void surya_log_decoded(const void *inst, u32 width, u32 height, u64 ts_us,
		       unsigned long clk)
{
	static const void *last_inst;
	static u64 last_ts;
	struct window *w;
	unsigned long flags;

	spin_lock_irqsave(&lock, flags);
	w = get_window(ktime_get_boottime());
	w->width = width;
	w->height = height;
	w->clk_mhz = max_t(u32, w->clk_mhz, clk / 1000000);
	w->decoded++;
	if (inst == last_inst && ts_us > last_ts && ts_us - last_ts < PAUSE_US) {
		w->delta_us += ts_us - last_ts;
		w->deltas++;
	}
	last_inst = inst;
	last_ts = ts_us;
	spin_unlock_irqrestore(&lock, flags);
}

/*
 * The screen has taken over @state. The commit began at @start, the GPU had
 * finished its part at @ready.
 */
void surya_log_commit(struct drm_atomic_state *state, ktime_t start,
		      ktime_t ready)
{
	static ktime_t last_shown;
	static u32 last_fb;
	struct drm_plane_state *plane_state;
	struct drm_plane *plane;
	struct window *w;
	unsigned long flags;
	ktime_t now = ktime_get();
	u32 fb = 0, us, step;
	int i;

	for_each_new_plane_in_state(state, plane, plane_state, i) {
		if (plane_state->fb && plane_state->fb->format->is_yuv) {
			fb = plane_state->fb->base.id;
			break;
		}
	}

	spin_lock_irqsave(&lock, flags);
	w = get_window(ktime_get_boottime());
	w->commits++;
	w->fence_us = max_t(u32, w->fence_us, ktime_us_delta(ready, start));
	w->commit_us = max_t(u32, w->commit_us, ktime_us_delta(now, ready));
	if (fb && fb != last_fb) {
		us = min_t(s64, ktime_us_delta(now, last_shown), U32_MAX);
		w->shown++;
		if (us >= PAUSE_US) {
			w->pauses++;
		} else {
			step = DIV_ROUND_CLOSEST(us, STEP_US);
			w->steps[min_t(u32, step, NR_STEPS - 1)]++;
			w->longest_us = max(w->longest_us, us);
		}
		last_fb = fb;
		last_shown = now;
	}
	spin_unlock_irqrestore(&lock, flags);
}

void surya_log_video(struct seq_file *m)
{
	static struct window w;	/* the caller has a lock */
	unsigned int first = READ_ONCE(last) + 1;
	int i, j;

	seq_puts(m, "steps: how long a frame stays, in 1/120 s, x how often\n");
	for (i = 0; i < NR_WINDOWS; i++) {
		spin_lock_irq(&lock);
		w = windows[(first + i) % NR_WINDOWS];
		spin_unlock_irq(&lock);
		if (!w.decoded && !w.shown)
			continue;
		seq_printf(m, "%u s: %ux%u decoded %u, one per %llu us, %u MHz; shown %u, longest %u ms, pauses %u, steps",
			   w.nr * WINDOW_S, w.width, w.height, w.decoded,
			   w.deltas ? div_u64(w.delta_us, w.deltas) : 0,
			   w.clk_mhz, w.shown, w.longest_us / 1000, w.pauses);
		for (j = 0; j < NR_STEPS; j++)
			if (w.steps[j])
				seq_printf(m, " %d%sx%u", j,
					   j == NR_STEPS - 1 ? "+" : "",
					   w.steps[j]);
		seq_printf(m, "; screen %u, slowest GPU %u us, commit %u us\n",
			   w.commits, w.fence_us, w.commit_us);
	}
}
