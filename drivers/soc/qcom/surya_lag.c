// SPDX-License-Identifier: GPL-2.0-only
/*
 * Write to the kernel log every few seconds what the phone is busy with.
 *
 * When the phone is too slow to open anything, nobody can read a report on it.
 * The kernel log stays in the memory over a reboot, so the recovery can show it
 * as /sys/fs/pstore/console-ramoops-0.
 *
 * For debugging only.
 */
#define pr_fmt(fmt) "surya_lag: " fmt

#include <linux/cpufreq.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/kernel.h>
#include <linux/kernel_stat.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/sched/cputime.h>
#include <linux/sched/loadavg.h>
#include <linux/sched/signal.h>
#include <linux/thermal.h>
#include <linux/threads.h>
#include <linux/workqueue.h>

#define PERIOD_S	15
#define NR_TOP		8
/* All of them, two processes in one slot would count from their start */
#define NR_PIDS		PID_MAX_DEFAULT
#define NR_LAG_IRQS	1024
#define NR_WAIT		8

struct top {
	char name[40];
	u64 n;
};

/* Only the work uses these, and it never runs twice at once */
static struct {
	pid_t pid;
	u64 ns;
} seen[NR_PIDS];
static unsigned int irqs_seen[NR_LAG_IRQS];
static struct top top[NR_TOP];
static char line[640];

static void top_add(const char *name, int id, u64 n)
{
	int i, j;

	for (i = 0; i < NR_TOP && top[i].n >= n; i++)
		;
	if (i == NR_TOP)
		return;
	for (j = NR_TOP - 1; j > i; j--)
		top[j] = top[j - 1];
	scnprintf(top[i].name, sizeof(top[i].name), "%s(%d)", name, id);
	top[i].n = n;
}

static void show_state(unsigned int secs)
{
	static const char * const zones[] = {
		"battery", "nvm-therm-adc", "quiet-therm-adc", "cpu-1-0-usr",
	};
	struct thermal_zone_device *tz;
	struct cpufreq_policy *policy;
	unsigned long load[3];
	int cpu, i, temp, n = 0;

	get_avenrun(load, FIXED_1 / 200, 0);
	n += scnprintf(line + n, sizeof(line) - n, "load %lu.%02lu",
		       LOAD_INT(load[0]), LOAD_FRAC(load[0]));
	for_each_online_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (cpu == cpumask_first(policy->cpus))
			n += scnprintf(line + n, sizeof(line) - n,
				       ", cpu%d %u of %u to %u", cpu,
				       policy->cur / 1000, policy->min / 1000,
				       policy->max / 1000);
		cpufreq_cpu_put(policy);
	}
	for (i = 0; i < ARRAY_SIZE(zones); i++) {
		tz = thermal_zone_get_zone_by_name(zones[i]);
		if (!IS_ERR(tz) && !thermal_zone_get_temp(tz, &temp))
			n += scnprintf(line + n, sizeof(line) - n, ", %s %d",
				       zones[i], temp / 1000);
	}
	pr_warn("%s, free %ld MB, available %ld MB, %u s\n", line,
		global_zone_page_state(NR_FREE_PAGES) >> (20 - PAGE_SHIFT),
		si_mem_available() >> (20 - PAGE_SHIFT), secs);
}

/* In percent of one CPU */
static void show_tasks(unsigned int secs)
{
	struct task_cputime t;
	struct task_struct *p;
	unsigned int slot;
	int i, n = 0;

	memset(top, 0, sizeof(top));
	rcu_read_lock();
	for_each_process(p) {
		thread_group_cputime(p, &t);
		slot = p->pid % NR_PIDS;
		if (seen[slot].pid == p->pid &&
		    t.sum_exec_runtime >= seen[slot].ns)
			top_add(p->comm, p->pid,
				t.sum_exec_runtime - seen[slot].ns);
		else
			top_add(p->comm, p->pid,
				min_t(u64, t.sum_exec_runtime,
				      (u64)secs * NSEC_PER_SEC * nr_cpu_ids));
		seen[slot].pid = p->pid;
		seen[slot].ns = t.sum_exec_runtime;
	}
	rcu_read_unlock();

	line[0] = '\0';
	for (i = 0; i < NR_TOP && top[i].n; i++)
		n += scnprintf(line + n, sizeof(line) - n, " %s %llu%%",
			       top[i].name,
			       div_u64(top[i].n, secs * (NSEC_PER_SEC / 100)));
	pr_warn("busy:%s\n", line);
}

static void show_irqs(unsigned int secs)
{
	struct irq_desc *desc;
	struct irqaction *action;
	unsigned int irq, count, diff;
	int i, n = 0;

	memset(top, 0, sizeof(top));
	for (irq = 0; irq < min_t(unsigned int, nr_irqs, NR_LAG_IRQS); irq++) {
		count = kstat_irqs_usr(irq);
		diff = count - irqs_seen[irq];
		irqs_seen[irq] = count;
		if (!diff)
			continue;
		rcu_read_lock();
		desc = irq_to_desc(irq);
		action = desc ? READ_ONCE(desc->action) : NULL;
		top_add(action && action->name ? action->name : "?", irq, diff);
		rcu_read_unlock();
	}

	line[0] = '\0';
	for (i = 0; i < NR_TOP && top[i].n; i++)
		n += scnprintf(line + n, sizeof(line) - n, " %s %llu/s",
			       top[i].name, div_u64(top[i].n, secs));
	pr_warn("interrupts:%s\n", line);
}

/* Threads that wait for a driver or the storage */
static void show_waiting(void)
{
	struct task_struct *p, *t;
	int n = 0, found = 0;

	line[0] = '\0';
	rcu_read_lock();
	for_each_process_thread(p, t) {
		if (t->state != TASK_UNINTERRUPTIBLE)
			continue;
		if (++found > NR_WAIT)
			break;
		n += scnprintf(line + n, sizeof(line) - n, " %s/%s %ps",
			       p->comm, t->comm, (void *)get_wchan(t));
	}
	rcu_read_unlock();
	if (found)
		pr_warn("waiting:%s\n", line);
}

static void surya_lag_work(struct work_struct *work);
static DECLARE_DELAYED_WORK(lag_work, surya_lag_work);

static void surya_lag_work(struct work_struct *work)
{
	static ktime_t last;
	ktime_t now = ktime_get();
	unsigned int secs = max_t(s64, ktime_to_ms(ktime_sub(now, last)) / 1000, 1);

	last = now;
	show_state(secs);
	show_tasks(secs);
	show_irqs(secs);
	show_waiting();
	queue_delayed_work(system_unbound_wq, &lag_work, PERIOD_S * HZ);
}

static int __init surya_lag_init(void)
{
	queue_delayed_work(system_unbound_wq, &lag_work, PERIOD_S * HZ);
	return 0;
}
late_initcall(surya_lag_init);
