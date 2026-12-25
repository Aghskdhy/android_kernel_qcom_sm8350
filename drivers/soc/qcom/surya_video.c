// SPDX-License-Identifier: GPL-2.0-only
/*
 * Count the video frames that the decoder makes and that the screen shows, to
 * tell whether a video plays smoothly.
 *
 * The screen shows a video frame when a plane gets a new YUV framebuffer. A
 * video that SurfaceFlinger draws with the GPU has no such plane, then the
 * updates of the whole screen are the closest there is. The layers on the
 * screen tell which of the two it is.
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
#define NR_LAYERS	12

/* A layer that the display hardware reads */
struct layer {
	u32 fb;			/* 0 when unused */
	u32 format, fb_w, fb_h;
	u64 modifier;
	u32 src_w, src_h, w, h;
	s32 x, y;
	u32 changes;
};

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
	u32 gaps[NR_STEPS];
	struct layer layers[NR_LAYERS];
	/* what the composer asked for */
	u32 fbs, fbs_yuv, fbs_failed, tests, tests_failed;
	int error;
} windows[NR_WINDOWS];
static unsigned int last;
static struct layer layers[NR_LAYERS];
/* How many updates of the screen had this many layers */
static u32 nr_layers[NR_LAYERS + 1];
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
		memcpy(windows[last].layers, layers, sizeof(layers));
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

/* The composer has made a framebuffer of a layer */
void surya_log_fb(u32 format, int error)
{
	const struct drm_format_info *info = __drm_format_info(format);
	struct window *w;
	unsigned long flags;

	spin_lock_irqsave(&lock, flags);
	w = get_window(ktime_get_boottime());
	w->fbs++;
	if (info && info->is_yuv)
		w->fbs_yuv++;
	if (error) {
		w->fbs_failed++;
		w->error = error;
	}
	spin_unlock_irqrestore(&lock, flags);
}

/* The composer has tried or used a set of layers */
void surya_log_atomic(int error)
{
	struct window *w;
	unsigned long flags;

	spin_lock_irqsave(&lock, flags);
	w = get_window(ktime_get_boottime());
	w->tests++;
	if (error) {
		w->tests_failed++;
		w->error = error;
	}
	spin_unlock_irqrestore(&lock, flags);
}

static void set_layer(struct layer *l, const struct drm_plane_state *state)
{
	const struct drm_framebuffer *fb = state->crtc ? state->fb : NULL;
	u32 changes = l->changes;

	if (!fb) {
		memset(l, 0, sizeof(*l));
		l->changes = changes;
		return;
	}
	if (l->fb != fb->base.id)
		changes++;
	*l = (struct layer) {
		.fb = fb->base.id,
		.format = fb->format->format,
		.modifier = fb->modifier,
		.fb_w = fb->width,
		.fb_h = fb->height,
		.src_w = state->src_w >> 16,
		.src_h = state->src_h >> 16,
		.x = state->crtc_x,
		.y = state->crtc_y,
		.w = state->crtc_w,
		.h = state->crtc_h,
		.changes = changes,
	};
}

/*
 * The screen has taken over @state. The commit began at @start, the GPU had
 * finished its part at @ready.
 */
void surya_log_commit(struct drm_atomic_state *state, ktime_t start,
		      ktime_t ready)
{
	static ktime_t last_shown, last_commit;
	static u32 last_fb;
	struct drm_plane_state *plane_state;
	struct drm_plane *plane;
	struct window *w;
	unsigned long flags;
	ktime_t now = ktime_get();
	u32 fb = 0, us, step, used = 0;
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
	for_each_new_plane_in_state(state, plane, plane_state, i) {
		if (plane->index >= NR_LAYERS)
			continue;
		set_layer(&layers[plane->index], plane_state);
		layers[plane->index].changes = 0;
		set_layer(&w->layers[plane->index], plane_state);
	}
	for (i = 0; i < NR_LAYERS; i++)
		used += !!layers[i].fb;
	nr_layers[used]++;
	us = min_t(s64, ktime_us_delta(now, last_commit), U32_MAX);
	step = DIV_ROUND_CLOSEST(us, STEP_US);
	w->gaps[min_t(u32, step, NR_STEPS - 1)]++;
	last_commit = now;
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

static void show_steps(struct seq_file *m, const u32 *steps)
{
	int i;

	for (i = 0; i < NR_STEPS; i++)
		if (steps[i])
			seq_printf(m, " %d%sx%u", i,
				   i == NR_STEPS - 1 ? "+" : "", steps[i]);
}

static void show_layers(struct seq_file *m, const struct window *w)
{
	const struct layer *l;
	struct drm_format_name_buf name;
	int i;

	for (i = 0; i < NR_LAYERS; i++) {
		l = &w->layers[i];
		if (!l->fb && !l->changes)
			continue;
		if (!l->fb) {
			seq_printf(m, "  layer %d: off now, changed %u times\n",
				   i, l->changes);
			continue;
		}
		seq_printf(m, "  layer %d: %s mod %llx, %ux%u of %ux%u to %ux%u at %d,%d, changed %u times\n",
			   i, drm_get_format_name(l->format, &name),
			   l->modifier & 0xffffff, l->src_w, l->src_h,
			   l->fb_w, l->fb_h, l->w, l->h, l->x, l->y,
			   l->changes);
	}
}

void surya_log_video(struct seq_file *m)
{
	static struct window w;	/* the caller has a lock */
	unsigned int newest = READ_ONCE(last);
	int i;

	seq_puts(m, "layers on the screen x updates:");
	for (i = 0; i <= NR_LAYERS; i++)
		if (READ_ONCE(nr_layers[i]))
			seq_printf(m, " %dx%u", i, READ_ONCE(nr_layers[i]));
	seq_puts(m, "\nsteps: how long a frame stays, in 1/120 s, x how often\n");
	for (i = 1; i <= NR_WINDOWS; i++) {
		spin_lock_irq(&lock);
		w = windows[(newest + i) % NR_WINDOWS];
		spin_unlock_irq(&lock);
		/* The newest one tells what the screen without video is like */
		if (!w.decoded && !w.shown && (i < NR_WINDOWS || !w.commits))
			continue;
		seq_printf(m, "%u s: %ux%u decoded %u, one per %llu us, %u MHz; shown %u, longest %u ms, pauses %u, steps",
			   w.nr * WINDOW_S, w.width, w.height, w.decoded,
			   w.deltas ? div_u64(w.delta_us, w.deltas) : 0,
			   w.clk_mhz, w.shown, w.longest_us / 1000, w.pauses);
		show_steps(m, w.steps);
		seq_printf(m, "; screen %u, steps", w.commits);
		show_steps(m, w.gaps);
		seq_printf(m, "; slowest GPU %u us, commit %u us; buffers %u, YUV %u, failed %u; tests %u, failed %u, error %d\n",
			   w.fence_us, w.commit_us, w.fbs, w.fbs_yuv,
			   w.fbs_failed, w.tests, w.tests_failed, w.error);
		show_layers(m, &w);
	}
}
