// SPDX-License-Identifier: GPL-2.0-only
/*
 * Early console on a framebuffer the bootloader has left running.
 *
 * For boards without an accessible UART. Use with
 * "earlycon=simplefb,<physical address> keep_bootcon".
 */
#define pr_fmt(fmt) "earlycon-simplefb: " fmt

#include <linux/console.h>
#include <linux/delay.h>
#include <linux/earlycon_simplefb.h>
#include <linux/font.h>
#include <linux/hang_trace.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/memblock.h>
#include <linux/moduleparam.h>
#include <linux/rcupdate.h>
#include <linux/serial_core.h>
#include <linux/string.h>

#include <asm/cacheflush.h>
#include <asm/early_ioremap.h>

#define FB_WIDTH	CONFIG_SERIAL_EARLYCON_SIMPLEFB_WIDTH
#define FB_HEIGHT	CONFIG_SERIAL_EARLYCON_SIMPLEFB_HEIGHT
#define FB_STRIDE	(FB_WIDTH * sizeof(u32))
/* Leave the area above alone, head.S draws its progress bars there. */
#define FB_TOP		160
#define SCALE		2
#define GAP_ROWS	2

static const struct font_desc *font;
static phys_addr_t fb_base;
static unsigned int row, col, rows, cols;
static void *fb_virt;
static struct console *fb_con;
static bool fb_held;
/* The memory belongs to somebody else now, never touch it again */
static bool fb_stopped;

/*
 * A reset by the secure world gives no time to read the last line, so hold
 * every line for a moment.
 */
static unsigned int line_delay = 12;

static int __init simplefb_line_delay(char *str)
{
	return kstrtouint(str, 0, &line_delay);
}
early_param("earlycon_line_delay", simplefb_line_delay);

static __ref u32 *fb_map(unsigned int y)
{
	if (READ_ONCE(fb_stopped))
		return NULL;
	if (fb_virt)
		return fb_virt + y * FB_STRIDE;
	return early_memremap_prot(fb_base + y * FB_STRIDE, FB_STRIDE,
			pgprot_val(pgprot_writecombine(PAGE_KERNEL)));
}

static __ref void fb_unmap(u32 *line)
{
	if (fb_virt)
		__flush_dcache_area(line, FB_STRIDE);
	else
		early_memunmap(line, FB_STRIDE);
}

static void fb_clear_row(unsigned int r, u32 colour)
{
	unsigned int y, h = font->height * SCALE;
	u32 *line;

	for (y = 0; y < h; y++) {
		line = fb_map(FB_TOP + r * h + y);
		if (!line)
			return;
		memset32(line, colour, FB_WIDTH);
		fb_unmap(line);
	}
}

static void fb_new_row(void)
{
	col = 0;
	row = (row + 1) % rows;
	/* start over at the top, a bar marks the end of the newest line */
	fb_clear_row(row, 0xff000000);
	fb_clear_row((row + 1) % rows, 0xff0000c0);
	if (line_delay)
		mdelay(line_delay);
}

static void fb_draw(const char *s, unsigned int n)
{
	unsigned int h, x, i, r = row * font->height * SCALE;
	const u8 *glyph = font->data;
	u32 *line, *dst;

	for (h = 0; h < font->height * SCALE; h++) {
		line = fb_map(FB_TOP + r + h);
		if (!line)
			return;
		dst = line + col * font->width * SCALE;
		for (i = 0; i < n; i++) {
			u8 bits = glyph[(u8)s[i] * font->height + h / SCALE];

			for (x = 0; x < font->width * SCALE; x++)
				*dst++ = bits & (0x80 >> (x / SCALE)) ?
					 0xffffffff : 0xff000000;
		}
		fb_unmap(line);
	}
	col += n;
}

static void fb_puts(const char *s, unsigned int num)
{
	unsigned int n;

	while (num) {
		if (*s == '\n') {
			fb_new_row();
			s++;
			num--;
			continue;
		}
		if (col == cols)
			fb_new_row();
		for (n = 0; n < num && s[n] != '\n' && col + n < cols; n++)
			;
		fb_draw(s, n);
		s += n;
		num -= n;
	}
}

static void simplefb_write(struct console *con, const char *s, unsigned int num)
{
	if (!READ_ONCE(fb_held) && !READ_ONCE(fb_stopped))
		fb_puts(s, num);
}

/*
 * The display driver gives the splash memory back to the system with its first
 * own frame. Everything is drawn with interrupts off, so nobody is in the
 * middle of a line after the grace period.
 */
void simplefb_stop(void)
{
	WRITE_ONCE(fb_stopped, true);
	synchronize_rcu();
}

#ifdef CONFIG_HANG_TRACE
/*
 * This does not go through printk, the CPU that hangs may own the console.
 * Another CPU can still be in the middle of a line, that is not worth a lock.
 */
void simplefb_show(const char *text)
{
	unsigned int r, delay = line_delay;

	if (!fb_virt || READ_ONCE(fb_stopped))
		return;
	WRITE_ONCE(fb_held, true);
	line_delay = 0;
	for (r = 0; r < rows; r++)
		fb_clear_row(r, 0xff000000);
	row = 0;
	col = 0;
	fb_puts(text, strlen(text));
	line_delay = delay;
}

void simplefb_release(void)
{
	WRITE_ONCE(fb_held, false);
}
#endif

/* early_memremap() is gone after boot */
static int __init simplefb_remap(void)
{
	void *virt;

	if (!fb_base)
		return 0;
	if (memblock_is_map_memory(fb_base))
		virt = phys_to_virt(fb_base);
	else
		virt = (void __force *)ioremap_wc(fb_base,
						  FB_STRIDE * FB_HEIGHT);

	console_lock();
	fb_virt = virt;
	if (!virt)
		fb_con->write = NULL;
	console_unlock();
	return 0;
}
early_initcall(simplefb_remap);

static int __init simplefb_setup(struct earlycon_device *device,
				 const char *opt)
{
	if (!device->port.mapbase)
		return -ENODEV;

	font = &font_vga_8x16;
	fb_base = device->port.mapbase;
	rows = (FB_HEIGHT - FB_TOP) / (font->height * SCALE);
	cols = FB_WIDTH / (font->width * SCALE);
	fb_con = device->con;
	fb_con->write = simplefb_write;
	return 0;
}
EARLYCON_DECLARE(simplefb, simplefb_setup);
