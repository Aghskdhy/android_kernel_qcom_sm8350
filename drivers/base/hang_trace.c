// SPDX-License-Identifier: GPL-2.0-only
/*
 * Find the driver and the register access that hang a CPU during boot.
 *
 * An access to a block without power or clock stalls the CPU for good. That
 * CPU takes no interrupt any more, so it can not report anything itself.
 * Record what every CPU does, and let the other CPUs notice the missing timer
 * tick and print the record on the framebuffer.
 *
 * The record is also kept in memory that survives a reset. The next boot
 * leaves out the probe that hung, so the boot gets one step further with
 * every reset. The memory is without refresh during the reset and some of the
 * bits flip, so there are several copies and every bit is what most of the
 * copies say. A power off clears the list. For debugging only.
 *
 * The record also has the end of the kernel log of the last crash, and how
 * and when the last boot ended. The files of ramoops have only one copy and
 * can lose the part that matters.
 */
#define pr_fmt(fmt) "hang_trace: " fmt

#include <linux/atomic.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hang_trace.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/debug.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <asm/pgtable.h>
#include <asm/sections.h>

#define HT_MAGIC	0x48545206
#define NAME_LEN	48
#define NR_SLOTS	32
#define NR_SKIP		16
#define NR_ACCESS	4
#define REPORT_LEN	3072
#define NR_REPORT	4
#define STATE_COPIES	15
#define REPORT_COPIES	3
#define CRASH_LEN	SZ_32K

#define TICK_NS		NSEC_PER_SEC
#define CPU_HUNG_NS	(4 * NSEC_PER_SEC)
#define PROBE_SLOW_NS	(20 * NSEC_PER_SEC)

struct ht_state {
	u32 magic;
	u32 boots;
	/* reports so far, and the boot that made the last one */
	u32 nreport;
	u32 report_boot;
	/* the boot that made the last crash text */
	u32 crash_boot;
	u32 crash_ms;
	u32 alive_ms;
	u32 nskip;
	/* how the boot ended, empty when nobody said so */
	char end[NAME_LEN];
	char culprit[NAME_LEN];
	char initcall[NAME_LEN];
	char skip[NR_SKIP][NAME_LEN];
};

struct ht_persist {
	struct ht_state state[STATE_COPIES];
	/* the report number n is in the slot n % NR_REPORT */
	char report[REPORT_COPIES][NR_REPORT][REPORT_LEN];
	char crash[REPORT_COPIES][CRASH_LEN];
};

struct ht_slot {
	struct task_struct *task;
	u64 start;
	u32 seq;
	char dev[NAME_LEN];
	char drv[NAME_LEN];
};

enum { ACC_NONE, ACC_READ, ACC_WRITE, ACC_SMC };

struct ht_access {
	unsigned long addr;
	unsigned long fp;
	struct task_struct *task;
	u64 time;
	u8 type;
	u8 done;
};

struct ht_cpu {
	struct ht_access acc[NR_ACCESS];
	unsigned int idx;
	u64 beat;
};

static struct ht_slot slots[NR_SLOTS];
static struct ht_cpu cpus[NR_CPUS];
static DEFINE_RAW_SPINLOCK(slot_lock);
static DEFINE_RAW_SPINLOCK(report_lock);
static DEFINE_PER_CPU(struct hrtimer, ht_timer);
static struct ht_persist *pers;
/* The copy in RAM, use ht_save() after a change */
static struct ht_state st;
/* The number of the report of this boot */
static u32 cur_report;
static char report[REPORT_LEN];
static char old_text[REPORT_LEN] __initdata;
static char crash_text[CRASH_LEN];
static bool crashed;
static char prev_culprit[NAME_LEN];
static initcall_t cur_initcall;
static u32 probe_seq;
static u64 next_status;

/* The culprit of the report on the screen */
static int shown_cpu = -1;
static int shown_slot = -1;
static u32 shown_seq;
/* The watchdog is about to reset, leave the screen alone */
static bool frozen;

/* Called from every MMIO accessor. Must not use MMIO, locks or printk. */
static __always_inline void ht_note(unsigned long addr, u8 type)
{
	struct ht_cpu *c = &cpus[raw_smp_processor_id()];
	unsigned int i = c->idx + 1;
	struct ht_access *a = &c->acc[i % NR_ACCESS];

	a->addr = addr;
	a->fp = (unsigned long)__builtin_frame_address(0);
	a->task = current;
	a->time = local_clock();
	a->type = type;
	a->done = 0;
	/* other CPUs look at this one only after it stopped */
	c->idx = i;
	dsb(ishst);
}

static __always_inline void ht_done(void)
{
	struct ht_cpu *c = &cpus[raw_smp_processor_id()];

	/* the CPU can go on before the data of a read is there, wait for it */
	dsb(sy);
	c->acc[c->idx % NR_ACCESS].done = 1;
}

void notrace noinline hang_trace_mmio_read(const volatile void __iomem *addr)
{
	ht_note((unsigned long)addr, ACC_READ);
}
EXPORT_SYMBOL(hang_trace_mmio_read);

void notrace noinline hang_trace_mmio_write(const volatile void __iomem *addr)
{
	ht_note((unsigned long)addr, ACC_WRITE);
}
EXPORT_SYMBOL(hang_trace_mmio_write);

void notrace noinline hang_trace_mmio_done(void)
{
	ht_done();
}
EXPORT_SYMBOL(hang_trace_mmio_done);

void notrace noinline hang_trace_smc_begin(u32 id)
{
	ht_note(id, ACC_SMC);
}

void notrace noinline hang_trace_smc_end(void)
{
	ht_done();
}

static void ht_save(const void *field, size_t size)
{
	size_t off = field - (const void *)&st;
	int i;

	for (i = 0; pers && i < STATE_COPIES; i++)
		memcpy((void *)&pers->state[i] + off, field, size);
	/* push it out of the write buffer before the reset */
	wmb();
}

int hang_trace_probe_begin(struct device *dev, struct device_driver *drv)
{
	const char *name = dev_name(dev);
	unsigned long flags;
	u32 i;

	for (i = 0; i < st.nskip; i++) {
		if (strncmp(st.skip[i], name, NAME_LEN - 1))
			continue;
		pr_emerg("skip %s, it hung before\n", name);
		return -ENODEV;
	}

	raw_spin_lock_irqsave(&slot_lock, flags);
	for (i = 0; i < NR_SLOTS && slots[i].task; i++)
		;
	if (i < NR_SLOTS) {
		strlcpy(slots[i].dev, name, NAME_LEN);
		strlcpy(slots[i].drv, drv->name, NAME_LEN);
		slots[i].seq = ++probe_seq;
		slots[i].start = local_clock();
		slots[i].task = current;
	}
	raw_spin_unlock_irqrestore(&slot_lock, flags);
	return i;
}

/* The report was a false alarm */
static void ht_forget(void)
{
	st.culprit[0] = 0;
	st.nreport = cur_report;
	st.report_boot = 0;
	ht_save(&st, offsetof(struct ht_state, initcall));
}

void hang_trace_probe_end(int slot)
{
	unsigned long flags;

	if (slot < 0 || slot >= NR_SLOTS)
		return;

	raw_spin_lock_irqsave(&slot_lock, flags);
	slots[slot].task = NULL;
	raw_spin_unlock_irqrestore(&slot_lock, flags);

	/* It was only slow */
	if (READ_ONCE(shown_slot) == slot && READ_ONCE(shown_cpu) < 0) {
		ht_forget();
		shown_slot = -1;
		simplefb_release();
	}
}

void hang_trace_initcall(initcall_t fn)
{
	cur_initcall = fn;
	if (pers) {
		snprintf(st.initcall, NAME_LEN, "%ps", fn);
		ht_save(st.initcall, NAME_LEN);
	}
}

/* Without locks, unlike find_vm_area() */
static u64 ht_phys(unsigned long addr)
{
	pgd_t *pgd;
	p4d_t *p4d;
	pud_t *pud;
	pmd_t *pmd;
	pte_t *pte;

	if (!is_vmalloc_addr((void *)addr) &&
	    !(addr >= FIXADDR_START && addr < FIXADDR_TOP))
		return 0;

	pgd = pgd_offset_k(addr);
	if (pgd_none(READ_ONCE(*pgd)))
		return 0;
	p4d = p4d_offset(pgd, addr);
	if (p4d_none(READ_ONCE(*p4d)))
		return 0;
	pud = pud_offset(p4d, addr);
	if (pud_none(READ_ONCE(*pud)))
		return 0;
	if (pud_sect(READ_ONCE(*pud)))
		return pud_page_paddr(READ_ONCE(*pud)) + (addr & ~PUD_MASK);
	pmd = pmd_offset(pud, addr);
	if (pmd_none(READ_ONCE(*pmd)))
		return 0;
	if (pmd_sect(READ_ONCE(*pmd)))
		return pmd_page_paddr(READ_ONCE(*pmd)) + (addr & ~PMD_MASK);
	pte = pte_offset_kernel(pmd, addr);
	if (!pte_valid(READ_ONCE(*pte)))
		return 0;
	return __pte_to_phys(READ_ONCE(*pte)) + (addr & ~PAGE_MASK);
}

#define P(fmt, ...) \
	(len += scnprintf(report + len, REPORT_LEN - len, fmt, ##__VA_ARGS__))

static size_t ht_print_task(size_t len, struct task_struct *task)
{
	char comm[TASK_COMM_LEN] = "?";

	copy_from_kernel_nofault(comm, task->comm, sizeof(comm) - 1);
	P("%s\n", comm);
	return len;
}

static size_t ht_print_frames(size_t len, unsigned long fp, int max)
{
	unsigned long rec[2];

	while (max-- && fp && !(fp & 15)) {
		if (copy_from_kernel_nofault(rec, (void *)fp, sizeof(rec)))
			break;
		if (!__kernel_text_address(rec[1]))
			break;
		P("    %pS\n", (void *)rec[1]);
		if (rec[0] <= fp)
			break;
		fp = rec[0];
	}
	return len;
}

static size_t ht_print_cpu(size_t len, int cpu, u64 now)
{
	static const char * const types[] = { "-", "READ", "WRITE", "SMC" };
	struct ht_cpu *c = &cpus[cpu];
	unsigned int i;

	P("\nCPU %d no tick for %llu ms, last accesses:\n", cpu,
	  div_u64(now - c->beat, NSEC_PER_MSEC));
	for (i = 0; i < NR_ACCESS; i++) {
		struct ht_access *a = &c->acc[(c->idx - i) % NR_ACCESS];

		if (a->type == ACC_NONE || a->type > ACC_SMC)
			continue;
		P(" %s %s 0x%08llx  %llu ms ago\n",
		  i == 0 && !a->done && a->type != ACC_WRITE ?
		  ">> STUCK" : "  ", types[a->type],
		  a->type == ACC_SMC ? (u64)a->addr : ht_phys(a->addr),
		  div_u64(now - a->time, NSEC_PER_MSEC));
		if (i == 0) {
			P("  task ");
			len = ht_print_task(len, a->task);
			len = ht_print_frames(len, a->fp, 12);
		}
	}
	return len;
}

/*
 * Copy a report to the kernel log, for the console in ramoops. The CPU that
 * hangs may own the console, printk_deferred() does not wait for it.
 */
static void ht_log(const char *tag, const char *text)
{
	size_t n;

	while (*text) {
		n = strcspn(text, "\n");
		printk_deferred(KERN_EMERG "%s| %.*s\n", tag, (int)n, text);
		text += n;
		if (*text)
			text++;
	}
}

static void ht_report(int cpu, int slot, u64 now)
{
	size_t len = 0;
	int i;

	P("=== SURYA DIAG 21: HANG === please take a photo of this\n");
	P("boot %u, time %llu ms, initcall %ps%s\n",
	  st.boots, div_u64(now, NSEC_PER_MSEC), cur_initcall,
	  system_state >= SYSTEM_RUNNING ? " (all done)" : "");
	P("culprit: %s (%s)\n", slot >= 0 ? slots[slot].dev : "no probe",
	  slot >= 0 ? slots[slot].drv : "-");

	if (cpu >= 0)
		len = ht_print_cpu(len, cpu, now);
	for_each_online_cpu(i)
		if (i != cpu && now > cpus[i].beat &&
		    now - cpus[i].beat > CPU_HUNG_NS && !idle_cpu(i))
			len = ht_print_cpu(len, i, now);

	P("\nprobes in progress:\n");
	for (i = 0; i < NR_SLOTS; i++) {
		struct task_struct *task = READ_ONCE(slots[i].task);

		if (!task)
			continue;
		P(" #%u %s (%s) %llu ms, cpu %d state %ld at %ps\n",
		  slots[i].seq, slots[i].dev, slots[i].drv,
		  div_u64(now - slots[i].start, NSEC_PER_MSEC),
		  task_cpu(task), READ_ONCE(task->state),
		  (void *)(task->on_cpu ? 0 : get_wchan(task)));
	}

	P("\nskipped in this boot:");
	for (i = 0; i < st.nskip; i++)
		P(" %s", st.skip[i]);
	P("\n=== END, the phone resets by itself, let it ===\n");

	if (pers) {
		for (i = 0; i < REPORT_COPIES; i++)
			memcpy(pers->report[i][cur_report % NR_REPORT],
			       report, REPORT_LEN);
		if (slot >= 0)
			memcpy(st.culprit, slots[slot].dev, NAME_LEN);
		st.nreport = cur_report + 1;
		st.report_boot = st.boots;
		ht_save(&st, offsetof(struct ht_state, initcall));
	}
	simplefb_show(report);
	ht_log("HT", report);
}

/* The innermost probe on the CPU, or the innermost running one */
static int ht_find_slot(int cpu, u64 now, u64 min_age)
{
	struct task_struct *task;
	int i, best = -1;

	for (i = 0; i < NR_SLOTS; i++) {
		task = READ_ONCE(slots[i].task);
		if (!task || now < slots[i].start ||
		    now - slots[i].start < min_age)
			continue;
		if (cpu >= 0 && (task_cpu(task) != cpu || !task->on_cpu))
			continue;
		if (best < 0 || slots[i].seq > slots[best].seq)
			best = i;
	}
	return best;
}

/*
 * Several CPUs can stop at once when they wait for the one that is stuck. A
 * read or SMC that never returned is the best sign for the stuck one.
 */
static int ht_rank(int cpu)
{
	struct ht_cpu *c = &cpus[cpu];
	struct ht_access *a = &c->acc[c->idx % NR_ACCESS];

	if (a->done || a->type == ACC_NONE)
		return 0;
	return a->type == ACC_WRITE ? 1 : 2;
}

static void ht_check(int self, u64 now)
{
	int cpu, slot, hung = -1;
	u32 i;

	if (READ_ONCE(frozen))
		return;

	st.alive_ms = div_u64(now, NSEC_PER_MSEC);
	ht_save(&st.alive_ms, sizeof(st.alive_ms));

	for_each_online_cpu(cpu) {
		if (cpu == self || !cpus[cpu].beat || now < cpus[cpu].beat ||
		    now - cpus[cpu].beat < CPU_HUNG_NS || idle_cpu(cpu))
			continue;
		if (hung < 0 || ht_rank(cpu) > ht_rank(hung))
			hung = cpu;
	}

	if (hung >= 0) {
		slot = ht_find_slot(hung, now, 0);
		if (shown_cpu == hung && shown_slot == slot)
			return;
	} else {
		if (shown_cpu >= 0) {
			/* back again */
			shown_cpu = -1;
			shown_slot = -1;
			ht_forget();
			simplefb_release();
		}
		slot = ht_find_slot(-1, now, PROBE_SLOW_NS);
		if (slot >= 0 && shown_seq == slots[slot].seq)
			return;
	}

	if (hung >= 0 || slot >= 0) {
		shown_cpu = hung;
		shown_slot = slot;
		shown_seq = slot >= 0 ? slots[slot].seq : 0;
		ht_report(hung, slot, now);
		return;
	}

	if (now < next_status)
		return;
	/* Often while it can hang, seldom once the phone is up */
	next_status = now + (now < 60 * NSEC_PER_SEC ? 10 : 300) * NSEC_PER_SEC;
	pr_emerg("boot %u alive, initcall %ps%s, %u skipped\n",
		 st.boots, cur_initcall,
		 system_state >= SYSTEM_RUNNING ? " (all done)" : "",
		 st.nskip);
	for (i = 0; i < st.nskip; i++)
		pr_emerg("  skipped: %s\n", st.skip[i]);
}

/* True when there is a report on the screen, and keeps it there. */
bool hang_trace_freeze(void)
{
	if (READ_ONCE(shown_cpu) < 0 && READ_ONCE(shown_slot) < 0)
		return false;
	WRITE_ONCE(frozen, true);
	return true;
}

/* Called with the text of the crash at the end of the log. No locks here. */
static void ht_dump(struct kmsg_dumper *dumper, enum kmsg_dump_reason reason)
{
	size_t len = 0;
	int i;

	/* An oops is followed by a panic, the first one has the cause */
	if (!pers || xchg(&crashed, true))
		return;
	/* The CPU stops now, that is not a hang */
	WRITE_ONCE(frozen, true);

	kmsg_dump_get_buffer(dumper, true, crash_text, CRASH_LEN, &len);
	memset(crash_text + len, 0, CRASH_LEN - len);
	for (i = 0; i < REPORT_COPIES; i++)
		memcpy(pers->crash[i], crash_text, CRASH_LEN);

	st.crash_boot = st.boots;
	st.crash_ms = div_u64(local_clock(), NSEC_PER_MSEC);
	st.alive_ms = st.crash_ms;
	snprintf(st.end, NAME_LEN, "%s in %s",
		 reason == KMSG_DUMP_OOPS ? "oops" : "panic", current->comm);
	ht_save(&st, offsetof(struct ht_state, culprit));
}

static struct kmsg_dumper ht_dumper = {
	.dump = ht_dump,
	.max_reason = KMSG_DUMP_OOPS,
};

static int ht_reboot(struct notifier_block *nb, unsigned long event, void *cmd)
{
	snprintf(st.end, NAME_LEN, "%s '%s' by %s",
		 event == SYS_RESTART ? "restart" : "power off",
		 cmd ? (char *)cmd : "", current->comm);
	ht_save(st.end, NAME_LEN);
	return NOTIFY_DONE;
}

static struct notifier_block ht_reboot_nb = {
	.notifier_call = ht_reboot,
	.priority = INT_MAX,
};

static enum hrtimer_restart ht_tick(struct hrtimer *timer)
{
	int cpu = smp_processor_id();
	u64 now = local_clock();

	cpus[cpu].beat = now;
	if (raw_spin_trylock(&report_lock)) {
		ht_check(cpu, now);
		raw_spin_unlock(&report_lock);
	}
	hrtimer_forward_now(timer, ns_to_ktime(TICK_NS));
	return HRTIMER_RESTART;
}

static int ht_cpu_online(unsigned int cpu)
{
	struct hrtimer *timer = this_cpu_ptr(&ht_timer);

	cpus[cpu].beat = local_clock();
	hrtimer_init(timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED);
	timer->function = ht_tick;
	hrtimer_start(timer, ns_to_ktime(TICK_NS), HRTIMER_MODE_REL_PINNED);
	return 0;
}

static int ht_cpu_offline(unsigned int cpu)
{
	hrtimer_cancel(this_cpu_ptr(&ht_timer));
	cpus[cpu].beat = 0;
	return 0;
}

static int __init ht_start(void)
{
	int ret;

	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "hang_trace:online",
				ht_cpu_online, ht_cpu_offline);
	return ret < 0 ? ret : 0;
}
core_initcall(ht_start);

/* Uncached like ramoops, a reset by the watchdog does not write caches back */
static void __init *ht_map(phys_addr_t base, size_t size)
{
	unsigned int i, n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	struct page **pages;
	void *virt;

	if (!pfn_valid(__phys_to_pfn(base)))
		return (void __force *)ioremap_wc(base, size);

	pages = kmalloc_array(n, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for (i = 0; i < n; i++)
		pages[i] = pfn_to_page(__phys_to_pfn(base) + i);
	virt = vmap(pages, n, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	kfree(pages);
	return virt;
}

/* Every bit is what most of the copies say */
static void __init ht_vote(void *dst, const void *src, size_t stride,
			   int copies, size_t size)
{
	size_t n;
	int i, bit;

	for (n = 0; n < size; n++) {
		u8 ones[8] = { 0 }, val = 0;

		for (i = 0; i < copies; i++) {
			u8 b = *((const u8 *)src + i * stride + n);

			for (bit = 0; bit < 8; bit++)
				ones[bit] += (b >> bit) & 1;
		}
		for (bit = 0; bit < 8; bit++)
			if (ones[bit] > copies / 2)
				val |= BIT(bit);
		((u8 *)dst)[n] = val;
	}
}

static void __init ht_clean(char *text, size_t size)
{
	text[size - 1] = 0;
	for (; *text; text++)
		if (!isascii(*text) || (!isprint(*text) && *text != '\n'))
			*text = '?';
}

/* One lost bit turns a space into the end of the text, so put those back */
static void __init ht_fill(char *text, size_t size)
{
	size_t i;

	for (i = 0; i + 8 < size; i++)
		if (!text[i] && memchr_inv(text + i, 0, 8))
			text[i] = ' ';
}

static int __init ht_init(void)
{
	struct ht_persist *p;
	bool fresh;
	u32 i;

	BUILD_BUG_ON(sizeof(*p) > SZ_256K);
	p = ht_map(CONFIG_HANG_TRACE_BASE, sizeof(*p));
	if (!p)
		return 0;

	ht_vote(&st, p->state, sizeof(st), STATE_COPIES, sizeof(st));
	if (st.magic != HT_MAGIC || st.nskip > NR_SKIP) {
		pr_emerg("no record of an earlier boot\n");
		memset(&st, 0, sizeof(st));
		st.magic = HT_MAGIC;
	}
	ht_clean(st.culprit, NAME_LEN);
	ht_clean(st.initcall, NAME_LEN);
	ht_clean(st.end, NAME_LEN);
	for (i = 0; i < st.nskip; i++)
		ht_clean(st.skip[i], NAME_LEN);
	fresh = st.boots && st.report_boot == st.boots;
	st.boots++;

	if (st.culprit[0]) {
		strlcpy(prev_culprit, st.culprit, NAME_LEN);
		pr_emerg("last boot hung in %s\n", prev_culprit);
		if (st.nskip < NR_SKIP)
			strlcpy(st.skip[st.nskip++], prev_culprit, NAME_LEN);
		st.culprit[0] = 0;
	} else if (st.boots > 1) {
		pr_emerg("last boot ended in initcall %s, %s\n", st.initcall,
			 fresh ? "hung outside of a probe" : "no hang seen");
	}
	if (st.boots > 1)
		pr_emerg("last boot ran for %u ms, end: %s\n", st.alive_ms,
			 st.end[0] ? st.end :
			 "unknown (keys, watchdog or no power)");
	st.end[0] = 0;
	st.alive_ms = 0;
	for (i = 0; i < st.nskip; i++)
		pr_emerg("will skip %s\n", st.skip[i]);

	cur_report = st.nreport;
	pers = p;
	ht_save(&st, sizeof(st));

	/* The log in ramoops only has the last boot, so repeat the others */
	i = st.nreport > NR_REPORT ? st.nreport - NR_REPORT : 0;
	for (; i < st.nreport; i++) {
		ht_vote(old_text, p->report[0][i % NR_REPORT],
			sizeof(p->report[0]), REPORT_COPIES, REPORT_LEN);
		ht_fill(old_text, REPORT_LEN);
		ht_clean(old_text, REPORT_LEN);
		pr_emerg("report %u of %u from earlier boots\n", i + 1,
			 st.nreport);
		ht_log("HT", old_text);
	}
	if (st.crash_boot) {
		ht_vote(crash_text, p->crash[0], CRASH_LEN, REPORT_COPIES,
			CRASH_LEN);
		ht_fill(crash_text, CRASH_LEN);
		ht_clean(crash_text, CRASH_LEN);
		pr_emerg("crash of boot %u at %u ms\n", st.crash_boot,
			 st.crash_ms);
		ht_log("HC", crash_text);
	}
	/* Before the one of pstore, so this comes first */
	kmsg_dump_register(&ht_dumper);
	register_reboot_notifier(&ht_reboot_nb);

	if (fresh && old_text[0]) {
		/* A second chance to take the photo */
		memcpy(report, old_text, REPORT_LEN);
		simplefb_show(report);
		mdelay(10000);
		simplefb_release();
	}
	return 0;
}
early_initcall(ht_init);

/*
 * hang_trace.test=1 makes a probe hang like a stalled read does, to check the
 * report and the skipping without the hardware.
 */
static bool test;
module_param(test, bool, 0444);

static int ht_test_probe(struct platform_device *pdev)
{
	unsigned long flags;

	pr_emerg("test: this CPU hangs now\n");
	local_irq_save(flags);
	hang_trace_mmio_read((void __iomem *)pers);
	while (1)
		cpu_relax();
	return 0;
}

static struct platform_driver ht_test_driver = {
	.probe = ht_test_probe,
	.driver = {
		.name = "hang-trace-test",
	},
};

static int __init ht_test_init(void)
{
	if (!test)
		return 0;
	platform_device_register_simple("hang-trace-test", -1, NULL, 0);
	return platform_driver_register(&ht_test_driver);
}
late_initcall(ht_test_init);
