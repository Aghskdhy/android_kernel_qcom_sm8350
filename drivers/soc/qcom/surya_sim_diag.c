// SPDX-License-Identifier: GPL-2.0-only
/*
 * Log what the modem does with the SIM slots of surya.
 *
 * The modem drives the SIM pins and their supplies without any help of the
 * kernel, so a SIM that is not detected leaves nothing in the log. Watch the
 * pins and the regulators and log the changes. For debugging only.
 *
 * The driver only reads, with one exception: when the modem is up it turns on
 * the pull-up of the card detection pins for a few seconds. A pin that stays
 * low is tied to ground, a pin that goes high was floating.
 */
#define pr_fmt(fmt) "sim_diag: " fmt

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/string.h>

/* The SIM pins are in the west tile of the TLMM, see pinctrl-sdmmagpie.c */
#define TLMM_WEST	0x03500000
#define FIRST_PIN	75
#define NR_PINS		11
#define PIN_BATT	(85 - FIRST_PIN)

/* Fields of the control register: pull, function and output enable */
#define CTL_PULL(v)	((v) & 0x3)
#define PULL_UP		3
#define CTL_FUNC(v)	(((v) >> 2) & 0xf)
#define CTL_OE(v)	(((v) >> 9) & 0x1)

/* LDO4 and LDO5 of the PM6150L feed the pads and the cards of SIM 1 and 2 */
#define PM6150_SID	1
#define PM6150_LDOS	19
#define PM6150L_SID	5
#define PM6150L_LDOS	11
#define LDO_BASE(n)	(0x4000 + ((n) - 1) * 0x100)
#define LDO_STATUS	0x08
#define LDO_VSET	0x40
#define LDO_ENABLE	0x46

#define FAST_S		120	/* poll every 1 to 2 ms until then */
#define POLL_MS		20
#define LDO_EVERY	5	/* polls */
#define SUMMARY_S	60
#define PULL_ON_S	90
#define PULL_OFF_S	100
#define STOP_S		1800
#define MAX_LINES	300

struct sim_slot {
	const char *name;
	u8 data, clk, reset, present;	/* index from FIRST_PIN */
	u8 ldo;
	/* number of changes seen */
	u32 n_data, n_clk, n_reset, n_present, n_ldo, n_ldo_on;
	int status, enable, mv;
};

static struct sim_slot slots[] = {
	{ "SIM1", 4, 5, 6, 7, 4 },
	{ "SIM2", 0, 1, 2, 3, 5 },
};

static void __iomem *pins;
static struct regmap *pmic;
static u32 ctl[NR_PINS];
static u8 level[NR_PINS];
static int lines;
static u32 pull_test;	/* pins that have the pull-up of the test */

static struct regmap *find_pmic(u32 want)
{
	struct device_node *np, *child;
	struct platform_device *pdev;
	struct regmap *map = NULL;
	u32 sid;

	/* The regmap belongs to the parent of the functions of the PMIC */
	for_each_compatible_node(np, NULL, "qcom,spmi-pmic") {
		if (of_property_read_u32(np, "reg", &sid) || sid != want)
			continue;
		for_each_available_child_of_node(np, child) {
			pdev = of_find_device_by_node(child);
			if (!pdev)
				continue;
			map = dev_get_regmap(pdev->dev.parent, NULL);
			put_device(&pdev->dev);
			if (map) {
				of_node_put(child);
				break;
			}
		}
		of_node_put(np);
		break;
	}
	return map;
}

static void read_ldo(struct sim_slot *s, int *status, int *enable, int *mv)
{
	unsigned int base = LDO_BASE(s->ldo), v;
	u8 vset[2];
	int rc;

	rc = regmap_read(pmic, base + LDO_STATUS, &v);
	*status = rc ? rc : v;
	rc = regmap_read(pmic, base + LDO_ENABLE, &v);
	*enable = rc ? rc : v;
	rc = regmap_bulk_read(pmic, base + LDO_VSET, vset, sizeof(vset));
	*mv = rc ? rc : vset[0] | vset[1] << 8;
}

static void show_slot(const char *why, struct sim_slot *s)
{
	pr_info("%s %s: present=%d/f%d/p%d reset=%d/f%d/oe%d data=%d/f%d clk=%d/f%d ldo%dc: status=%d enable=%d %dmV, changes: present %u reset %u data %u clk %u ldo %u on %u, ctl %x %x %x %x\n",
		why, s->name,
		level[s->present], CTL_FUNC(ctl[s->present]),
		CTL_PULL(ctl[s->present]),
		level[s->reset], CTL_FUNC(ctl[s->reset]),
		CTL_OE(ctl[s->reset]),
		level[s->data], CTL_FUNC(ctl[s->data]),
		level[s->clk], CTL_FUNC(ctl[s->clk]),
		s->ldo, s->status, s->enable, s->mv,
		s->n_present, s->n_reset, s->n_data, s->n_clk, s->n_ldo,
		s->n_ldo_on, ctl[s->present], ctl[s->reset], ctl[s->data],
		ctl[s->clk]);
}

static void show_all(const char *why)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(slots); i++)
		show_slot(why, &slots[i]);
	pr_info("%s battery alarm: %d ctl %x\n", why, level[PIN_BATT],
		ctl[PIN_BATT]);
}

static void check_slot(struct sim_slot *s, const u32 *new_ctl,
		       const u8 *new_level, bool with_ldo)
{
	int status = s->status, enable = s->enable, mv = s->mv;
	bool changed = false;

	if (with_ldo && pmic)
		read_ldo(s, &status, &enable, &mv);
	if (status != s->status || enable != s->enable || mv != s->mv) {
		s->n_ldo++;
		s->n_ldo_on += enable != s->enable && enable > 0;
		changed = true;
	}
	if (new_level[s->present] != level[s->present]) {
		s->n_present++;
		changed = true;
	}
	if (new_level[s->reset] != level[s->reset]) {
		s->n_reset++;
		changed = true;
	}
	/* These two toggle all the time while a card is in use */
	s->n_data += new_level[s->data] != level[s->data];
	s->n_clk += new_level[s->clk] != level[s->clk];

	if (new_ctl[s->present] != ctl[s->present] ||
	    new_ctl[s->reset] != ctl[s->reset] ||
	    new_ctl[s->data] != ctl[s->data] ||
	    new_ctl[s->clk] != ctl[s->clk])
		changed = true;

	s->status = status;
	s->enable = enable;
	s->mv = mv;
	level[s->present] = new_level[s->present];
	level[s->reset] = new_level[s->reset];
	level[s->data] = new_level[s->data];
	level[s->clk] = new_level[s->clk];
	ctl[s->present] = new_ctl[s->present];
	ctl[s->reset] = new_ctl[s->reset];
	ctl[s->data] = new_ctl[s->data];
	ctl[s->clk] = new_ctl[s->clk];

	if (changed && lines < MAX_LINES) {
		lines++;
		show_slot("change", s);
	}
}

static void read_pins(u32 *c, u8 *l)
{
	int i;

	for (i = 0; i < NR_PINS; i++) {
		c[i] = readl_relaxed(pins + i * 0x1000);
		l[i] = readl_relaxed(pins + i * 0x1000 + 4) & 1;
	}
}

/* Which LDOs are on, and at which voltage */
static void show_rails(char name, struct regmap *map, int count)
{
	char buf[256];
	int i, len = 0;

	if (!map) {
		pr_info("rails %c: no access\n", name);
		return;
	}
	for (i = 1; i <= count; i++) {
		unsigned int en;
		u8 vset[2];

		if (regmap_read(map, LDO_BASE(i) + LDO_ENABLE, &en) ||
		    regmap_bulk_read(map, LDO_BASE(i) + LDO_VSET, vset, 2))
			continue;
		if (en & 0x80)
			len += scnprintf(buf + len, sizeof(buf) - len,
					 " L%d%c=%d", i, name,
					 vset[0] | vset[1] << 8);
	}
	pr_info("rails %c on:%s\n", name, len ? buf : " none");
}

static void set_pull(int pin, u32 pull)
{
	void __iomem *reg = pins + pin * 0x1000;

	writel_relaxed((readl_relaxed(reg) & ~0x3) | pull, reg);
	/* The write has to arrive before the delay of the caller */
	readl_relaxed(reg);
}

static void start_pull_test(void)
{
	int i, pin;

	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		pin = slots[i].present;
		if (CTL_PULL(readl_relaxed(pins + pin * 0x1000)))
			continue;
		set_pull(pin, PULL_UP);
		pull_test |= BIT(pin);
	}
	msleep(20);
	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		pin = slots[i].present;
		pr_info("pull-up test %s: %s present=%d ctl %x\n",
			slots[i].name,
			pull_test & BIT(pin) ? "on" : "skipped",
			readl_relaxed(pins + pin * 0x1000 + 4) & 1,
			readl_relaxed(pins + pin * 0x1000));
	}
}

static void stop_pull_test(void)
{
	int i, pin;

	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		pin = slots[i].present;
		/* Leave it alone if the modem has changed it */
		if (pull_test & BIT(pin) &&
		    CTL_PULL(readl_relaxed(pins + pin * 0x1000)) == PULL_UP)
			set_pull(pin, 0);
	}
	pull_test = 0;
	pr_info("pull-up test done\n");
}

static int sim_diag_thread(void *unused)
{
	time64_t start = ktime_get_seconds(), next = start + SUMMARY_S;
	time64_t now = start;
	bool pull_on = false, pull_off = false;
	struct regmap *pm6150;
	u32 new_ctl[NR_PINS];
	u8 new_level[NR_PINS];
	unsigned int n = 0;
	int i;

	pm6150 = find_pmic(PM6150_SID);
	pmic = find_pmic(PM6150L_SID);
	if (!pmic)
		pr_err("no PM6150L, the regulators are not shown\n");

	read_pins(ctl, level);
	for (i = 0; i < ARRAY_SIZE(slots) && pmic; i++)
		read_ldo(&slots[i], &slots[i].status, &slots[i].enable,
			 &slots[i].mv);
	show_all("start");
	show_rails('A', pm6150, PM6150_LDOS);
	show_rails('C', pmic, PM6150L_LDOS);

	do {
		if (now < start + FAST_S)
			usleep_range(1000, 2000);
		else
			msleep(POLL_MS);
		read_pins(new_ctl, new_level);
		for (i = 0; i < ARRAY_SIZE(slots); i++)
			check_slot(&slots[i], new_ctl, new_level,
				   n % LDO_EVERY == 0);
		n++;

		if ((new_level[PIN_BATT] != level[PIN_BATT] ||
		     new_ctl[PIN_BATT] != ctl[PIN_BATT]) && lines < MAX_LINES) {
			lines++;
			pr_info("change battery alarm: %d ctl %x\n",
				new_level[PIN_BATT], new_ctl[PIN_BATT]);
		}
		level[PIN_BATT] = new_level[PIN_BATT];
		ctl[PIN_BATT] = new_ctl[PIN_BATT];

		now = ktime_get_seconds();
		if (now >= next) {
			next = now + SUMMARY_S;
			show_all("summary");
			show_rails('A', pm6150, PM6150_LDOS);
			show_rails('C', pmic, PM6150L_LDOS);
		}
		if (!pull_on && now >= start + PULL_ON_S) {
			pull_on = true;
			start_pull_test();
		}
		if (!pull_off && now >= start + PULL_OFF_S) {
			pull_off = true;
			stop_pull_test();
		}
	} while (now < start + STOP_S);

	pr_info("stopped\n");
	return 0;
}

static int __init sim_diag_init(void)
{
	struct task_struct *t;

	if (!of_machine_is_compatible("qcom,sdmmagpie"))
		return 0;

	pins = ioremap(TLMM_WEST + FIRST_PIN * 0x1000, NR_PINS * 0x1000);
	if (!pins)
		return -ENOMEM;

	t = kthread_run(sim_diag_thread, NULL, "sim_diag");
	if (IS_ERR(t)) {
		iounmap(pins);
		return PTR_ERR(t);
	}
	return 0;
}
late_initcall(sim_diag_init);
