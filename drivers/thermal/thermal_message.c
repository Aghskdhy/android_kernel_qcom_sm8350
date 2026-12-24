// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi thermal_message interface.
 *
 * The vendor thermal daemon (mi_thermald) and init talk to the kernel through
 * /sys/class/thermal/thermal_message. "sconfig" selects the thermal profile.
 * Without it the daemon always uses the normal profile, which limits the big
 * cores to 1.2 GHz from 50 degrees on.
 */

#include <linux/cpufreq.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/kdev_t.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <drm/drm_panel.h>

#include "thermal_core.h"

struct cpu_limit {
	struct list_head node;
	unsigned int cpu;
	struct freq_qos_request req;
};

static struct device *message_dev;
static DEFINE_MUTEX(message_lock);
static LIST_HEAD(cpu_limit_list);

static atomic_t switch_mode = ATOMIC_INIT(-1);
static atomic_t temp_state = ATOMIC_INIT(0);
static atomic_t screen_state = ATOMIC_INIT(0);
static char boost_buf[128];
static char board_sensor_temp[128];
static const char *board_sensor = "invalid";

/* Called by the DRM panel notifier when the panel went on or off */
void thermal_message_panel_event(int blank)
{
	int state;

	if (blank == DRM_PANEL_BLANK_UNBLANK)
		state = 1;
	else if (blank == DRM_PANEL_BLANK_POWERDOWN)
		state = 0;
	else
		return;

	if (atomic_xchg(&screen_state, state) != state && message_dev)
		sysfs_notify(&message_dev->kobj, NULL, "screen_state");
}

static ssize_t screen_state_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&screen_state));
}
static DEVICE_ATTR_RO(screen_state);

static ssize_t int_store(atomic_t *v, const char *buf, size_t len)
{
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	atomic_set(v, val);
	return len;
}

static ssize_t sconfig_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&switch_mode));
}

static ssize_t sconfig_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t len)
{
	return int_store(&switch_mode, buf, len);
}
static DEVICE_ATTR(sconfig, 0664, sconfig_show, sconfig_store);

static ssize_t temp_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&temp_state));
}

static ssize_t temp_state_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	return int_store(&temp_state, buf, len);
}
static DEVICE_ATTR(temp_state, 0664, temp_state_show, temp_state_store);

/* The daemon reads these two strings back exactly as they were written */
static ssize_t string_show(const char *str, char *buf)
{
	ssize_t ret;

	mutex_lock(&message_lock);
	ret = scnprintf(buf, PAGE_SIZE, "%s", str);
	mutex_unlock(&message_lock);
	return ret;
}

static ssize_t string_store(char *str, size_t size, const char *buf, size_t len)
{
	mutex_lock(&message_lock);
	strlcpy(str, buf, size);
	mutex_unlock(&message_lock);
	return len;
}

static ssize_t boost_show(struct device *dev,
			  struct device_attribute *attr, char *buf)
{
	return string_show(boost_buf, buf);
}

static ssize_t boost_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t len)
{
	return string_store(boost_buf, sizeof(boost_buf), buf, len);
}
static DEVICE_ATTR_RW(boost);

static ssize_t board_sensor_temp_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	return string_show(board_sensor_temp, buf);
}

static ssize_t board_sensor_temp_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t len)
{
	return string_store(board_sensor_temp, sizeof(board_sensor_temp),
			    buf, len);
}
static DEVICE_ATTR(board_sensor_temp, 0664, board_sensor_temp_show,
		   board_sensor_temp_store);

static ssize_t board_sensor_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s", board_sensor);
}
static DEVICE_ATTR_RO(board_sensor);

static int set_cpu_limit(unsigned int cpu, unsigned int max)
{
	struct cpufreq_policy *policy;
	struct cpu_limit *limit;
	int ret = 0;

	if (cpu >= nr_cpu_ids)
		return -EINVAL;

	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return -ENODEV;

	mutex_lock(&message_lock);
	list_for_each_entry(limit, &cpu_limit_list, node) {
		if (limit->cpu == cpumask_first(policy->related_cpus)) {
			ret = freq_qos_update_request(&limit->req, max);
			goto unlock;
		}
	}

	limit = kzalloc(sizeof(*limit), GFP_KERNEL);
	if (!limit) {
		ret = -ENOMEM;
		goto unlock;
	}
	limit->cpu = cpumask_first(policy->related_cpus);
	ret = freq_qos_add_request(&policy->constraints, &limit->req,
				   FREQ_QOS_MAX, max);
	if (ret < 0) {
		kfree(limit);
		goto unlock;
	}
	list_add(&limit->node, &cpu_limit_list);
unlock:
	mutex_unlock(&message_lock);
	cpufreq_cpu_put(policy);
	return ret < 0 ? ret : 0;
}

static ssize_t cpu_limits_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct cpu_limit *limit;
	ssize_t len = 0;

	mutex_lock(&message_lock);
	list_for_each_entry(limit, &cpu_limit_list, node)
		len += scnprintf(buf + len, PAGE_SIZE - len, "cpu%u %d\n",
				 limit->cpu, limit->req.pnode.prio);
	mutex_unlock(&message_lock);
	return len;
}

static ssize_t cpu_limits_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	unsigned int cpu, max;
	int ret;

	if (sscanf(buf, "cpu%u %u", &cpu, &max) != 2 || !max || max > INT_MAX)
		return -EINVAL;

	ret = set_cpu_limit(cpu, max);
	return ret ? ret : len;
}
static DEVICE_ATTR(cpu_limits, 0664, cpu_limits_show, cpu_limits_store);

static struct attribute *thermal_message_attrs[] = {
	&dev_attr_screen_state.attr,
	&dev_attr_sconfig.attr,
	&dev_attr_temp_state.attr,
	&dev_attr_boost.attr,
	&dev_attr_board_sensor.attr,
	&dev_attr_board_sensor_temp.attr,
	&dev_attr_cpu_limits.attr,
	NULL
};
ATTRIBUTE_GROUPS(thermal_message);

static int __init thermal_message_init(void)
{
	struct device_node *np;
	struct device *dev;

	np = of_find_node_by_name(NULL, "thermal-message");
	if (!np)
		return 0;
	/* The string stays valid: the node is part of the live tree */
	of_property_read_string(np, "board-sensor", &board_sensor);
	of_node_put(np);

	dev = device_create_with_groups(&thermal_class, NULL, MKDEV(0, 0), NULL,
					thermal_message_groups,
					"thermal_message");
	if (IS_ERR(dev)) {
		pr_err("thermal_message: create failed: %ld\n", PTR_ERR(dev));
		return PTR_ERR(dev);
	}
	message_dev = dev;
	return 0;
}
device_initcall(thermal_message_init);
