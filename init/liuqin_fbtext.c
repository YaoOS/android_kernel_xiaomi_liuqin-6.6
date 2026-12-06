// SPDX-License-Identifier: GPL-2.0
/*
 * Liuqin bring-up: render the tail of the kernel log onto the bootloader's
 * splash framebuffer.
 *
 * This device offers no usable log channel: the DDR is reinitialised on every
 * boot (so ramoops never survives), /dev/mem is blocked, ramoops files are
 * never exposed by the vendor kernel, pstore/blk needs UFS which comes up far
 * too late, and the framebuffer console only appears if SimpleDRM manages to
 * bind. Painting text ourselves through the linear mapping always works, so a
 * panic shows its own log on the panel and can simply be photographed.
 */
#include <linux/atomic.h>
#include <linux/font.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/liuqin_fbtext.h>
#include <linux/workqueue.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <asm/cacheflush.h>
#include <asm/memory.h>

#define LIUQIN_FB_PHYS		0xb8000000UL
/* Panel scans out in its native orientation: 1800 px wide, 2880 tall, 4 B/px.
 * 2880x1800 and 1800x2880 give the same 20.7 MiB total, which is why the band
 * calibration could not tell them apart - but only the 7200 B stride makes
 * row-wise drawing line up. */
#define LIUQIN_FB_STRIDE	7200		/* 1800 px * 4 */
#define LIUQIN_FB_ROWS		2880
/* Visible part of the splash buffer, matching the 2880x1800x4 mode. */
#define LIUQIN_FB_BYTES		0x13c6800UL
#define LIUQIN_TXT_COLS		112	/* 1800 / (8 px * scale 2) */
/* Total text rows on screen; leave the bottom 64 px for the panic marker. */
#define LIUQIN_TXT_LINES	88
#define LIUQIN_TXT_SCALE	2
/* printk records can contain several lines, with a prefix on each line. */
#define LIUQIN_LOG_RECORD_BYTES	2048

static char liuqin_lines[LIUQIN_TXT_LINES][LIUQIN_TXT_COLS + 1];
static int liuqin_head;
static int liuqin_count;
static char liuqin_log_record[LIUQIN_LOG_RECORD_BYTES];
static atomic_t liuqin_dump_busy = ATOMIC_INIT(0);

/* init's failing syscalls, kept separately so the panic dump cannot push them
 * off the screen (the dump prints ~20 lines per CPU). */
#define LIUQIN_SYSCALL_LINES	12
static char liuqin_syscall_lines[LIUQIN_SYSCALL_LINES][LIUQIN_TXT_COLS + 1];
static int liuqin_syscall_head;
/* Newest captured log line, drawn at the top when there is no panic banner. */
static char liuqin_last_line[LIUQIN_TXT_COLS + 1];

/*
 * Hardware status board: one slot per subsystem, holding the newest line that
 * mentions it. A plain ring loses the interesting line as soon as the next
 * probe fails (the deferred-probe bursts are dozens of lines long), so the
 * slot keeps, for example, the last dwc3 message visible no matter what the
 * rest of the log does. Empty slots are simply not drawn.
 */
struct liuqin_board_slot {
	const char *key;
	char line[LIUQIN_TXT_COLS + 1];
};

static struct liuqin_board_slot liuqin_board[] = {
	{ "liuqin: build" },		/* which image is actually running */
	{ "init: " },			/* the last thing init did before it died */
	{ "segfault" },			/* userspace crash of init or a service */
	{ "execv" },			/* init failing to exec the next stage */
	{ "usbfail" },			/* module whose init failed and killed init */
	{ "Unable to handle" },		/* oops reason: bad memory access */
	{ "Internal error" },		/* oops reason: BUG() */
	{ "liuqin: geni i2c" },		/* geni i2c driver probe result */
	{ "liuqin: repeater probe" },	/* is the i2c repeater probed? */
	{ "liuqin: repeater supplies" },/* which ldo name is missing */
	{ "liuqin: repeater" },		/* eUSB2->USB level converter state */
	{ "rpmh reg ldob2" },		/* the regulator the usb i2c bus waits for */
	{ "liuqin: eusb2 step 2" },	/* is the eusb2 repeater available? */
	{ "liuqin: dev event" },	/* host handshake: reset / connect / suspend */
	{ "liuqin: setup" },		/* control requests, the enumeration handshake */
	{ "liuqin: usb configured" },	/* host enumeration reached a configuration */
	{ "liuqin: sof seen" },		/* host is actually driving the bus */
	{ "liuqin: state run" },	/* run/halt/devspd as single digits */
	{ "liuqin: ffs" },		/* functionfs state, the adb gadget path */
	{ "liuqin: UDC" },		/* configfs bind retry outcome */
	{ "liuqin: ufs probe" },
	{ "liuqin: ufs platform" },
	{ "liuqin: ufs hba" },
	{ "liuqin: ufs variant" },
	{ "liuqin: ufs resource" },
	{ "^ufs_qcom_phy_qmp_v4_cape " },
	{ "partition(s) not found" },
	{ "Failed to mount required" },
	{ "liuqin: tlmm probe" },
	{ "liuqin: tlmm resource" },
	{ "liuqin: geni wrapper" },
	{ "liuqin: geni ICC" },
	{ "^i2c_geni 994000.i2c:" },
	{ "^qnoc-waipio 1700000.interconnect:" },
	{ "liuqin: icc src" },
	{ "liuqin: icc dst" },
	{ "liuqin: qmp seq" },
	{ "liuqin: simpledrm formats" },
	{ "liuqin: simpledrm" },
	{ "liuqin: usb diag cookie" },
	{ "liuqin: usb ICC raw0" },
	{ "liuqin: usb ICC raw6" },
	{ "liuqin: usb ICC raw12" },
};

#define LIUQIN_BOARD_SLOTS	ARRAY_SIZE(liuqin_board)

static void liuqin_board_note(const char *line)
{
	unsigned int i;

	for (i = 0; i < LIUQIN_BOARD_SLOTS; i++) {
		const char *key = liuqin_board[i].key;

		/*
		 * A key starting with '^' must match at the beginning of the
		 * line. The deferred-probe summary repeats the device name
		 * ("platform 88e3000.hsphy: deferred probe pending"), so a plain
		 * substring key would overwrite the device's own error with it.
		 */
		if (key[0] == '^') {
			if (strncmp(line, key + 1, strlen(key + 1)))
				continue;
		} else if (!strstr(line, key)) {
			continue;
		}

		strscpy(liuqin_board[i].line, line, LIUQIN_TXT_COLS + 1);
		/* A line can carry both an init message and a specific failure. */
	}
}

static int liuqin_syscall_count;

/* Set by the panic hook: draw the stride calibration instead of the log. */
bool liuqin_calibrate;

/* Keep the pre-panic tail: the CPU/notifier dumps do not explain init's exit. */
static bool liuqin_panic_seen;

static bool liuqin_is_noise(const char *line)
{
	/* register dumps and secondary-CPU traces eat the whole window */
	if (strstr(line, "pstate:") || strstr(line, " x0:") ||
	    strstr(line, "pc : ") || strstr(line, "lr : "))
		return true;
	if (strstr(line, "x19:") || strstr(line, "x20:") ||
	    strstr(line, " x29:") || strstr(line, " sp: "))
		return true;
	/* The real dump format is "x26: vvvv  x25: vvvv" and "sp : vvvv",
	 * i.e. the register name is at the start of the stripped line. */
	if (line[0] == 'x' && line[1] >= '0' && line[1] <= '9' &&
	    strchr(line, ':'))
		return true;
	if (line[0] == 's' && line[1] == 'p' && line[2] == ' ')
		return true;
	if (line[0] == 'p' && line[1] == 'c' && line[2] == ' ')
		return true;
	/* stack frames of the panic dump carry no information for us */
	if (strstr(line, "arch_local_irq") || strstr(line, "cpuidle_enter") ||
	    strstr(line, "do_idle") || strstr(line, "cpu_startup_entry") ||
	    strstr(line, "secondary_start_kernel") ||
	    strstr(line, "secondary_switched") || strstr(line, "ret_from_fork") ||
	    strstr(line, "worker_thread") || strstr(line, "kthread+") ||
	    strstr(line, "process_scheduled_works"))
		return true;
	/*
	 * The panic dump itself: "Hardware name:", the "Call trace:" header and
	 * the "VendorHooks: CPUn: stopping" lines are dozens of rows of
	 * register state that push the status board off screen exactly when we
	 * need it most.
	 */
	if (strstr(line, "Hardware name:") || strstr(line, "Call trace:") ||
	    strstr(line, "VendorHooks:") || strstr(line, "CPU0: stopping") ||
	    strstr(line, "CPU1: stopping") || strstr(line, "CPU2: stopping") ||
	    strstr(line, "CPU3: stopping") || strstr(line, "CPU4: stopping") ||
	    strstr(line, "CPU5: stopping") || strstr(line, "CPU6: stopping") ||
	    strstr(line, "CPU7: stopping"))
		return true;

	/* 374 modules loading would fill the whole screen twice over */
	if (strstr(line, "Loading module") || strstr(line, "Loaded kernel module"))
		return true;

	/* init's probe noise and the retries of our own helpers; the failing
	 * syscalls are pinned at the bottom of the screen anyway */
	if (!strncmp(line, "init: syscall", 13))
		return true;
	if (strstr(line, "pstore_blk:"))
		return true;
	if (!strncmp(line, "read descriptors", 16) ||
	    !strncmp(line, "read strings", 12))
		return true;
	if (strstr(line, "thermal_check_panel") ||
	    strstr(line, "screen_state_check"))
		return true;

	/* The OTG state machine retries "low power mode" every few ms while the
	 * dwc3 core child is not bound yet, which floods the window. */
	if (strstr(line, "DWC3 in low power mode") ||
	    strstr(line, "DWC3 exited from low power mode"))
		return true;
	if (strstr(line, "msm_eusb2_phy_flags"))
		return true;
	if (strstr(line, "cpufreq_panic_callback"))
		return true;
	/* Supplier sync summaries repeat after ten seconds and hide UFS errors. */
	if (strstr(line, "sync_state() pending due "))
		return true;

	return false;
}

/* Strip only recognized printk fields, never an arbitrary bracketed message. */
static const char *liuqin_strip_prefix(const char *text, int *len)
{
	const char *src = text;
	int i, n = *len;

	if (n >= 3 && src[0] == '<') {
		for (i = 1; i < n && src[i] >= '0' && src[i] <= '9'; i++)
			;
		if (i > 1 && i < n && src[i] == '>') {
			src += i + 1;
			n -= i + 1;
		}
	}

	while (n > 0 && src[0] == ' ') {
		src++;
		n--;
	}

	/* info_print_prefix() emits [timestamp][    Tpid] or [    Ccpu]. */
	for (i = 0; i < 2 && n > 0 && src[0] == '['; i++) {
		const char *end = memchr(src, ']', n);
		bool caller;
		int p = 1, start, last;

		if (!end)
			break;
		last = end - src;
		while (p < last && src[p] == ' ')
			p++;
		caller = p < last && (src[p] == 'T' || src[p] == 'C');
		if (caller)
			p++;
		start = p;
		while (p < last && src[p] >= '0' && src[p] <= '9')
			p++;
		if (p == start)
			break;
		if (!caller) {
			if (p == last || src[p++] != '.')
				break;
			start = p;
			while (p < last && src[p] >= '0' && src[p] <= '9')
				p++;
			if (p == start)
				break;
		}
		while (p < last && src[p] == ' ')
			p++;
		if (p != last)
			break;
		src += last + 1;
		n -= last + 1;
		while (n > 0 && src[0] == ' ') {
			src++;
			n--;
		}
	}

	*len = n;
	return src;
}

static void liuqin_store_line(const char *line)
{
	char *dst = liuqin_lines[liuqin_head];

	strscpy(dst, line, LIUQIN_TXT_COLS + 1);
	liuqin_head = (liuqin_head + 1) % LIUQIN_TXT_LINES;
	if (liuqin_count < LIUQIN_TXT_LINES)
		liuqin_count++;
	strscpy(liuqin_last_line, dst, LIUQIN_TXT_COLS + 1);
	liuqin_board_note(dst);
	if (!strncmp(line, "Kernel panic", 12))
		liuqin_panic_seen = true;
}

static void liuqin_push_line(const char *text, int len)
{
	char line[LIUQIN_TXT_COLS + 1];
	const char *src;
	int i, width, n = len;
	bool wrap;

	if (!text || n <= 0)
		return;

	src = liuqin_strip_prefix(text, &n);
	while (n > 0 && (src[n - 1] == '\n' || src[n - 1] == '\r'))
		n--;
	if (!n)
		return;

	width = min(n, LIUQIN_TXT_COLS);
	for (i = 0; i < width; i++)
		line[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? src[i] : ' ';
	line[width] = '\0';

	if (liuqin_panic_seen)
		return;

	/* Capture these before the noise filter drops them from the main ring. */
	if (!strncmp(line, "init: syscall", 13)) {
		strscpy(liuqin_syscall_lines[liuqin_syscall_head], line,
			LIUQIN_TXT_COLS + 1);
		liuqin_syscall_head = (liuqin_syscall_head + 1) % LIUQIN_SYSCALL_LINES;
		if (liuqin_syscall_count < LIUQIN_SYSCALL_LINES)
			liuqin_syscall_count++;
		return;
	}

	if (liuqin_is_noise(line))
		return;

	/* Init's C++ function signature can consume a row before partition names. */
	wrap = !strncmp(line, "init: ", 6);
	for (;;) {
		liuqin_store_line(line);
		src += width;
		n -= width;
		if (!wrap || !n || liuqin_panic_seen)
			break;
		width = min(n, LIUQIN_TXT_COLS);
		for (i = 0; i < width; i++)
			line[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? src[i] : ' ';
		line[width] = '\0';
	}
}

static void liuqin_draw_char(u32 *fb, const struct font_desc *font,
			     int x, int y, unsigned char c)
{
	const u8 *glyph;
	int row, col, sx, sy, width, height;

	if (!fb || !font || !font->data || font->width != 8 ||
	    !font->height || font->height > LIUQIN_FB_ROWS / LIUQIN_TXT_SCALE ||
	    c >= font->charcount || x < 0 || y < 0)
		return;
	width = font->width;
	height = font->height;
	if (x > LIUQIN_FB_STRIDE / 4 - width * LIUQIN_TXT_SCALE ||
	    y > LIUQIN_FB_ROWS - height * LIUQIN_TXT_SCALE)
		return;
	glyph = (const u8 *)font->data + c * height;

	for (row = 0; row < height; row++) {
		u8 bits = glyph[row];
		u32 *line = fb + (y + row * LIUQIN_TXT_SCALE) *
			    (LIUQIN_FB_STRIDE / 4);

		for (col = 0; col < width; col++) {
			u32 color = (bits & (0x80 >> col)) ?
				    0x00ffffff : 0x00000000;
			u32 *p = line + x + col * LIUQIN_TXT_SCALE;

			/* Replicate both ways: without the vertical loop each
			 * glyph row lands on a single scan line and the text
			 * turns into sparse horizontal streaks. */
			for (sx = 0; sx < LIUQIN_TXT_SCALE; sx++)
				p[sx] = color;

			for (sy = 1; sy < LIUQIN_TXT_SCALE; sy++)
				memcpy(line + sy * (LIUQIN_FB_STRIDE / 4) + x +
				       col * LIUQIN_TXT_SCALE,
				       line + x + col * LIUQIN_TXT_SCALE,
				       LIUQIN_TXT_SCALE * 4);
		}
	}
}

static void liuqin_draw_text(u32 *fb, const struct font_desc *font,
			     int row, const char *text)
{
	int col;

	if (row < 0 || row >= LIUQIN_TXT_LINES)
		return;
	for (col = 0; col < LIUQIN_TXT_COLS && text[col]; col++)
		liuqin_draw_char(fb, font, col * font->width * LIUQIN_TXT_SCALE,
				 row * font->height * LIUQIN_TXT_SCALE, text[col]);
}

/*
 * Stride calibration: fill the visible buffer with alternating 1 MiB white and
 * black chunks. The number of white bands on the panel is
 * (stride_bytes * 1800) / (2 MiB), so counting them gives the real row stride:
 *   10 bands -> 11520 B (2880 px * 4)
 *    5 bands -> 5760 B (1440 px * 4)
 *    8 bands -> 8640 B (2880 px * 3, packed RGB888)
 */
void liuqin_fb_calibrate(void)
{
	u32 *base;
	u32 *p;
	unsigned int chunk, i;
	unsigned int chunks = LIUQIN_FB_BYTES / SZ_1M;

	if (!LIUQIN_FB_BOOT_BARS)
		return;
	base = (u32 *)phys_to_virt(LIUQIN_FB_PHYS);
	if (!base)
		return;

	for (chunk = 0; chunk < chunks; chunk++) {
		u32 color = (chunk & 1) ? 0x00000000 : 0x00ffffff;

		p = base + chunk * (SZ_1M / 4);
		for (i = 0; i < SZ_1M / 4; i++)
			p[i] = color;
	}

	dcache_clean_poc((unsigned long)base,
			 (unsigned long)base + (unsigned long)chunks * SZ_1M);
}

/* The panic reason handed over by kernel/panic.c, always drawn as the
 * first line so it cannot be pushed off by the per-CPU dump. */
static char liuqin_banner[LIUQIN_TXT_COLS + 1];

/* Last failing syscall of PID 1, drawn as the second line. */
static int liuqin_last_scno;
static long liuqin_last_ret;
static bool liuqin_last_syscall_valid;

/* Last module that failed to load, drawn as the third line. */
static char liuqin_bad_module[48];

/* Copy of the module name, taken while the module image is still live. */
static char liuqin_module_name[40];

/* Where the oops happened, drawn on its own pinned row when set. */
static char liuqin_fault_info[80];

void liuqin_fb_note_fault(unsigned long pc, unsigned long lr)
{
	snprintf(liuqin_fault_info, sizeof(liuqin_fault_info),
		 "pc %pS lr %pS", (void *)pc, (void *)lr);
}

void liuqin_fb_note_syscall(int scno, long ret)
{
	liuqin_last_scno = scno;
	liuqin_last_ret = ret;
	liuqin_last_syscall_valid = true;
}

void liuqin_fb_stash_module(const char *name)
{
	int i;

	for (i = 0; i < 32 && name && name[i]; i++)
		liuqin_module_name[i] = (name[i] >= 0x20 && name[i] < 0x7f) ?
					name[i] : ' ';
	liuqin_module_name[i] = '\0';
}

/* Name of the module most recently handed to the loader. Used by the failure
 * print in kernel/module/main.c, where the real name is already freed. */
const char *liuqin_fb_module_name(void)
{
	return liuqin_module_name;
}

void liuqin_fb_note_module(const char *name, int err)
{
	const char *src = name ? name : liuqin_module_name;

	snprintf(liuqin_bad_module, sizeof(liuqin_bad_module), "%.32s err %d",
		 src[0] ? src : "(unknown)", err);
}

void liuqin_fb_panic_banner(const char *msg)
{
	int i;

	for (i = 0; i < LIUQIN_TXT_COLS && msg[i]; i++)
		liuqin_banner[i] = (msg[i] >= 0x20 && msg[i] < 0x7f) ? msg[i] : ' ';
	liuqin_banner[i] = '\0';
}

void liuqin_fb_dump_log(void)
{
	const struct font_desc *font = find_font("VGA8x16");
	u32 *fb = (u32 *)phys_to_virt(LIUQIN_FB_PHYS);
	unsigned int i;
	int row = 0, line, first, height, visible, syscall_row;
	char info[64];

	if (LIUQIN_FB_BOOT_BARS && liuqin_calibrate) {
		liuqin_fb_calibrate();
		return;
	}

	if (!font || !fb || font->width != 8 || font->height != 16)
		return;

	height = LIUQIN_TXT_LINES * font->height * LIUQIN_TXT_SCALE;

	/* Clear the text area. */
	for (line = 0; line < height; line++)
		memset(fb + line * (LIUQIN_FB_STRIDE / 4), 0,
		       LIUQIN_FB_STRIDE);

	/* Every pinned item owns a row; none can overwrite another one. */
	liuqin_draw_text(fb, font, row++, liuqin_banner[0] ?
			 liuqin_banner : liuqin_last_line);
	if (liuqin_last_syscall_valid) {
		snprintf(info, sizeof(info), "last syscall %d returned %ld",
			 liuqin_last_scno, liuqin_last_ret);
		liuqin_draw_text(fb, font, row++, info);
	}
	if (liuqin_bad_module[0])
		liuqin_draw_text(fb, font, row++, liuqin_bad_module);
	if (liuqin_fault_info[0])
		liuqin_draw_text(fb, font, row++, liuqin_fault_info);

	/* Keep init's error history at the bottom, above the red panic marker. */
	syscall_row = LIUQIN_TXT_LINES - liuqin_syscall_count;
	for (i = 0; i < LIUQIN_BOARD_SLOTS && row < syscall_row; i++) {
		if (liuqin_board[i].line[0])
			liuqin_draw_text(fb, font, row++, liuqin_board[i].line);
	}
	if (row < syscall_row)
		row++;

	/* Only the newest tail that fits below the status board is visible. */
	visible = min(liuqin_count, syscall_row - row);
	first = (liuqin_head + LIUQIN_TXT_LINES - visible) % LIUQIN_TXT_LINES;
	for (line = 0; line < visible; line++)
		liuqin_draw_text(fb, font, row++,
			liuqin_lines[(first + line) % LIUQIN_TXT_LINES]);

	first = (liuqin_syscall_head + LIUQIN_SYSCALL_LINES -
		 liuqin_syscall_count) % LIUQIN_SYSCALL_LINES;
	for (line = 0; line < liuqin_syscall_count; line++)
		liuqin_draw_text(fb, font, syscall_row + line,
			liuqin_syscall_lines[(first + line) % LIUQIN_SYSCALL_LINES]);

	dcache_clean_poc((unsigned long)fb,
			 (unsigned long)fb + (unsigned long)height * LIUQIN_FB_STRIDE);
}

static void liuqin_kmsg_dump(struct kmsg_dumper *dumper,
			     enum kmsg_dump_reason reason)
{
	struct kmsg_dump_iter iter;
	size_t len;

	/* Never wait for a worker that the panic path may already have stopped. */
	if (reason == KMSG_DUMP_PANIC)
		atomic_set(&liuqin_dump_busy, 1);
	else if (atomic_cmpxchg(&liuqin_dump_busy, 0, 1))
		return;

	kmsg_dump_rewind(&iter);
	liuqin_head = 0;
	liuqin_count = 0;
	liuqin_syscall_head = 0;
	liuqin_syscall_count = 0;
	liuqin_panic_seen = false;
	liuqin_last_line[0] = '\0';
	/* Keep pinned status even if its original record has left the printk ring. */

	while (!liuqin_panic_seen &&
	       kmsg_dump_get_line(&iter, true, liuqin_log_record,
				  sizeof(liuqin_log_record), &len)) {
		const char *text = liuqin_log_record;
		size_t left = len;

		/* kmsg_dump_get_line() returns a record, not necessarily one line. */
		while (left) {
			const char *end = memchr(text, '\n', left);
			size_t part = end ? end - text : left;

			liuqin_push_line(text, (int)part);
			if (!end || liuqin_panic_seen)
				break;
			text = end + 1;
			left -= part + 1;
		}
	}

	liuqin_fb_dump_log();
	if (reason != KMSG_DUMP_PANIC)
		atomic_set(&liuqin_dump_busy, 0);
}

#define LIUQIN_PERIODIC_MAX 400
static struct kmsg_dumper liuqin_dumper;
static struct delayed_work liuqin_dump_work;

/*
 * Snapshot the log every few seconds. A hang never triggers the panic path, so
 * without this the panel would keep showing the boot-time indicators and we
 * would have no idea where userspace or the kernel got stuck.
 */
static void liuqin_periodic_dump(struct work_struct *work)
{
	static int snapshots;

	/* DIAGNOSTIC: paint continuously so a hang/watchdog reset still leaves
	 * the last kernel lines readable on the panel. */
	if (++snapshots > LIUQIN_PERIODIC_MAX)
		return;
	liuqin_kmsg_dump(NULL, KMSG_DUMP_OOPS);
	schedule_delayed_work(&liuqin_dump_work, msecs_to_jiffies(3000));
}

static int __init liuqin_fbtext_init(void)
{
	/*
	 * Make the running image identifiable from a single photo. Without this
	 * there is no way to tell a freshly flashed kernel from the previous one.
	 * __DATE__/__TIME__ are exactly what we want here, even though they make
	 * the build non-reproducible (which is why -Wdate-time exists).
	 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdate-time"
	pr_err("liuqin: build " __DATE__ " " __TIME__ "\n");
#pragma GCC diagnostic pop

	liuqin_dumper.dump = liuqin_kmsg_dump;
	liuqin_dumper.max_reason = KMSG_DUMP_OOPS;

	kmsg_dump_register(&liuqin_dumper);

	INIT_DELAYED_WORK(&liuqin_dump_work, liuqin_periodic_dump);
	/* diag4: never arm the periodic repaint. It draws the whole kmsg ring
	 * buffer over the fbcon console, so the two outputs overlap and the
	 * screen becomes unreadable. fbcon alone is the observation channel.
	 */
	/* Keep panic/oops dumps only: periodic painting overwrote the bootloader
	 * splash and made the whole first screen look gray. */

	return 0;
}
late_initcall(liuqin_fbtext_init);
