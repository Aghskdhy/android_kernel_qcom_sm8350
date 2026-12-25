// SPDX-License-Identifier: GPL-2.0-only
/*
 * Keep the pull-up of the card detection pins of the SIM slots of surya on.
 *
 * The switch in the SIM tray opens when the tray is in, and then only a pull-up
 * makes the detection pin high. The modem sets the pins up without a pull. With
 * this kernel nothing else pulls them up, so the modem takes both slots for
 * empty and never powers a card. It does find the cards as soon as the pull-up
 * of the TLMM is on.
 *
 * The modem writes the whole control register when it starts, so the pull-up
 * can only be set after that. There is no event for it, look at the pins often
 * after the modem has started and now and then later.
 */
#define pr_fmt(fmt) "surya_sim_detect: " fmt

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/workqueue.h>
#include <soc/qcom/subsystem_notif.h>

/* Control registers of the pins in the west tile of the TLMM */
#define TLMM_WEST	0x03500000
#define PIN_SIZE	0x1000
#define PIN_UIM2	78
#define PIN_UIM1	82

#define CTL_PULL	GENMASK(1, 0)
#define PULL_UP		0x3
#define CTL_FUNC	GENMASK(5, 2)
#define FUNC_UIM	BIT(2)

#define FAST_MS		1000
#define FAST_CHECKS	60
#define SLOW_MS		15000

static struct {
	const char *name;
	unsigned int pin;
	void __iomem *ctl;
} slots[] = {
	{ "SIM1", PIN_UIM1 },
	{ "SIM2", PIN_UIM2 },
};

static void check_pins(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(check_work, check_pins);
static atomic_t fast_checks = ATOMIC_INIT(FAST_CHECKS);

static void check_pins(struct work_struct *work)
{
	bool fast = atomic_add_unless(&fast_checks, -1, 0);
	int i;

	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		u32 val = readl_relaxed(slots[i].ctl);

		/* Only when the modem uses the pin, and has not set a pull */
		if ((val & CTL_FUNC) != FUNC_UIM || val & CTL_PULL)
			continue;
		writel_relaxed(val | PULL_UP, slots[i].ctl);
		pr_info("%s: pull-up on\n", slots[i].name);
	}

	queue_delayed_work(system_power_efficient_wq, &check_work,
			   msecs_to_jiffies(fast ? FAST_MS : SLOW_MS));
}

static int modem_event(struct notifier_block *nb, unsigned long event,
		       void *data)
{
	if (event == SUBSYS_AFTER_POWERUP) {
		atomic_set(&fast_checks, FAST_CHECKS);
		mod_delayed_work(system_power_efficient_wq, &check_work, 0);
	}
	return NOTIFY_OK;
}

static struct notifier_block modem_nb = {
	.notifier_call = modem_event,
};

static int __init surya_sim_detect_init(void)
{
	void *notif;
	int i;

	if (!of_machine_is_compatible("qcom,sdmmagpie"))
		return 0;

	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		slots[i].ctl = ioremap(TLMM_WEST + slots[i].pin * PIN_SIZE, 4);
		if (!slots[i].ctl)
			goto err;
	}

	notif = subsys_notif_register_notifier("modem", &modem_nb);
	if (IS_ERR_OR_NULL(notif))
		pr_warn("no events of the modem\n");
	queue_delayed_work(system_power_efficient_wq, &check_work, 0);
	return 0;

err:
	while (i--)
		iounmap(slots[i].ctl);
	return -ENOMEM;
}
late_initcall(surya_sim_detect_init);
