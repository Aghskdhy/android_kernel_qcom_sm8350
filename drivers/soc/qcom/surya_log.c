// SPDX-License-Identifier: GPL-2.0-only
/*
 * /proc/<pid>/surya_log: why video, sound, the camera, NFC, the fingerprint
 * reader, the storage or the SIM does not work.
 *
 * The log of Android can only be read with a bug report, which is hard to get
 * off the phone. All the log messages also go through /dev/pmsg0, so keep the
 * ones about these there and show them together with the matching lines of the
 * kernel log. The file is in the directory of the reading
 * process because apps can read nothing else in /proc.
 *
 * Everybody can read this. For debugging only.
 */
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/ctype.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/sched/cputime.h>
#include <linux/sched/loadavg.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/surya_log.h>
#include <linux/thermal.h>
#include <linux/uio.h>
#include <linux/usb.h>
#include <linux/utsname.h>
#include <linux/workqueue.h>
#include <sound/core.h>

/*
 * A message has the header of pmsg (magic, length, uid, pid), the header of
 * logd (id, tid, time), the priority, the tag and the text.
 */
#define LOG_MAGIC	'l'
#define OFS_PID		5
#define OFS_ID		7
#define OFS_PRIO	18
#define OFS_TAG		19
#define ID_MAIN		0
#define ID_SYSTEM	3
#define ID_CRASH	4
#define PRIO_DEBUG	3
#define PRIO_INFO	4
#define PRIO_WARN	5
#define PRIO_ERROR	6

#define TEXT_LEN	360
#define ANR_LEN		2000
#define NR_ANR		3
#define NR_TOP		12
#define NR_FIRST	200
#define NR_LAST		800
#define NR_BT		400
#define CRASH_LINES	14
/* Lines that take turns count as repeated too */
#define NR_REPEAT	4

struct entry {
	u32 ms, last_ms;
	u32 times;
	char prio;
	char text[TEXT_LEN];
};

static struct entry first[NR_FIRST], last[NR_LAST];
static unsigned int count, crash_left;
/* Bluetooth, apart from the rest so that nothing pushes it out */
static struct entry bt[NR_BT];
static unsigned int bt_count;
/* Reports of apps that hang, with the CPU usage */
static char anr[NR_ANR][ANR_LEN];
static unsigned int anr_count;
static u16 crash_pid;
static DEFINE_SPINLOCK(lock);

static const struct {
	const char *tag;
	int prio;
} tags[] = {
	{ "vold", PRIO_INFO },
	{ "StorageManagerService", PRIO_INFO },
	{ "TI-SmartPA", PRIO_DEBUG },
	{ "FuseDaemon", PRIO_WARN },
	{ "MediaProvider", PRIO_WARN },
	{ "MediaService", PRIO_WARN },
	/* The status bar, and the crashes and the drawing of all the apps */
	{ "SystemUI", PRIO_WARN },
	{ "SystemUIService", PRIO_WARN },
	{ "StatusBar", PRIO_WARN },
	{ "StatusBarIconController", PRIO_WARN },
	{ "AndroidRuntime", PRIO_ERROR },
	{ "SurfaceFlinger", PRIO_ERROR },
	{ "WindowManager", PRIO_ERROR },
};

/* Video and sound, the start of the tag is enough */
static const char * const media_tags[] = {
	"adsprpc", "vendor.adsprpc", "vendor/qcom/proprietary/adsprpc",
	"ACDB", "ACodec", "APM", "AudioFlinger", "AudioTrack", "C2", "CCodec",
	"Codec2", "DefaultAudioSink", "ExoPlayer", "MediaCodec", "MediaPlayer",
	"NuPlayer", "OMX", "QC2", "Venc", "Vdec", "audio", "c2.", "gralloc",
	"hal_audio", "msm8974", "qdgralloc", "soundtrigger", "tinyalsa", "vdec",
	"vendor.audio", "vendor.qti", "video",
	/* The camera, NFC, the fingerprint reader, infrared and thermal */
	"CAM", "Cam", "CHIUSECASE", "ConsumerIr", "Fingerprint", "NfcService",
	"NxpHal", "NxpNci", "NxpTml", "QCamera", "biometric", "cam", "fingerprint",
	"gf_hal", "goodix", "libnfc", "mi_thermald", "thermal",
};

static bool is_bt_tag(const char *tag, int prio)
{
	static const char * const tags[] = {
		"BluetoothA2dp", "BluetoothActiveDevice", "BluetoothAdapter",
		"BluetoothHeadset", "BluetoothManager", "BluetoothPower",
		"bluetooth", "bt_", "bta", "btif", "BTAudio", "BTAS",
		"android.hardware.bluetooth", "a2dp",
	};
	int i;

	if (!strncmp(tag, "vendor.qti.bluetooth", 20))
		return prio >= PRIO_INFO;
	if (prio < PRIO_WARN)
		return false;
	for (i = 0; i < ARRAY_SIZE(tags); i++)
		if (!strncmp(tag, tags[i], strlen(tags[i])))
			return true;
	return false;
}

static bool wanted(const char *tag, const char *msg, int prio, u16 pid)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tags); i++)
		if (!strcmp(tag, tags[i].tag))
			return prio >= tags[i].prio;
	for (i = 0; i < ARRAY_SIZE(media_tags); i++)
		if (!strncmp(tag, media_tags[i], strlen(media_tags[i])))
			return prio >= PRIO_WARN;

	if (strstr(msg, "providers.media") || strstr(msg, "media.module")) {
		if (!strcmp(tag, "DEBUG")) {
			crash_pid = pid;
			crash_left = CRASH_LINES;
			return true;
		}
		return prio >= PRIO_WARN ||
			(!strcmp(tag, "ActivityManager") && prio >= PRIO_INFO);
	}

	/* The rest of the report of a native crash of the media provider */
	if (crash_left && pid == crash_pid && !strcmp(tag, "DEBUG")) {
		crash_left--;
		return true;
	}
	return false;
}

/* Long numbers identify the phone, the SIM or an account */
static void clean(char *s)
{
	char *p, *end;

	for (p = s; *p; p++) {
		if (*p == '\n')
			*p = '|';
		else if (!isascii(*p) || !isprint(*p))
			*p = ' ';
	}
	for (p = s; *p; p = end + !!*end) {
		for (end = p; isdigit(*end); end++)
			;
		if (end - p >= 10)
			memset(p, 'X', end - p);
	}

	/* So do the addresses of Bluetooth and Wi-Fi, "aa:bb:.." or "0xaa 0xbb .." */
	p = strstr(s, "BD_ADDR");
	if (p)
		p[strlen("BD_ADDR")] = '\0';
	for (p = s; *p; p++) {
		int i;

		for (i = 0; i < 17 && p[i]; i++)
			if (i % 3 == 2 ? p[i] != ':' : !isxdigit(p[i]))
				break;
		if (i == 17)
			memset(p, 'X', 17);
	}
}

/* Keep the first reports and overwrite the last one */
static void save_anr(const struct iov_iter *from)
{
	static char buf[ANR_LEN];	/* under anr_lock */
	static DEFINE_MUTEX(anr_lock);
	struct iov_iter iter = *from;
	size_t len;

	mutex_lock(&anr_lock);
	iov_iter_advance(&iter, OFS_TAG);
	len = copy_from_iter(buf, min(iov_iter_count(&iter), sizeof(buf) - 1),
			     &iter);
	buf[len] = '\0';
	/* The end of the tag */
	if (strlen(buf) < len)
		buf[strlen(buf)] = ' ';
	clean(buf);
	spin_lock_irq(&lock);
	strscpy(anr[min(anr_count, NR_ANR - 1U)], buf, ANR_LEN);
	anr_count++;
	spin_unlock_irq(&lock);
	mutex_unlock(&anr_lock);
}

/* The @i-th line of the ones that are not about Bluetooth */
static struct entry *get_entry(unsigned int i)
{
	return i < NR_FIRST ? &first[i] : &last[(i - NR_FIRST) % NR_LAST];
}

/* A program that repeats itself must not push out the other lines */
static bool is_repeated(const char *text, u32 ms)
{
	struct entry *e;
	unsigned int i;

	for (i = 1; i <= min_t(unsigned int, count, NR_REPEAT); i++) {
		e = get_entry(count - i);
		if (!strcmp(e->text, text)) {
			e->times++;
			e->last_ms = ms;
			return true;
		}
	}
	return false;
}

/* Called for each write to /dev/pmsg0, does not consume @from */
void surya_log_pmsg(const struct iov_iter *from)
{
	struct iov_iter iter = *from;
	static char text[TEXT_LEN];	/* under lock */
	char buf[TEXT_LEN + OFS_TAG], *tag = buf + OFS_TAG, *msg;
	struct entry *e;
	unsigned long flags;
	size_t len;
	u32 ms;
	u16 pid;

	len = copy_from_iter(buf, min(iov_iter_count(&iter), sizeof(buf) - 1),
			     &iter);
	if (len < OFS_TAG + 2 || buf[0] != LOG_MAGIC)
		return;
	if (buf[OFS_ID] != ID_MAIN && buf[OFS_ID] != ID_SYSTEM &&
	    buf[OFS_ID] != ID_CRASH)
		return;
	buf[len] = '\0';
	msg = tag + strlen(tag) + 1;
	if (msg >= buf + len)
		return;
	memcpy(&pid, buf + OFS_PID, sizeof(pid));

	if (!strcmp(tag, "ActivityManager") && !strncmp(msg, "ANR in", 6))
		save_anr(from);

	spin_lock_irqsave(&lock, flags);
	ms = ktime_to_ms(ktime_get_boottime());
	if (is_bt_tag(tag, buf[OFS_PRIO])) {
		e = &bt[bt_count++ % NR_BT];
	} else if (!wanted(tag, msg, buf[OFS_PRIO], pid)) {
		e = NULL;
	} else {
		scnprintf(text, sizeof(text), "%s(%u): %s", tag, pid, msg);
		clean(text);
		e = is_repeated(text, ms) ? NULL : get_entry(count++);
	}
	if (e) {
		e->ms = ms;
		e->times = 1;
		e->prio = buf[OFS_PRIO];
		scnprintf(e->text, sizeof(e->text), "%s(%u): %s", tag, pid,
			  msg);
		clean(e->text);
	}
	spin_unlock_irqrestore(&lock, flags);
}

static void show_entry(struct seq_file *m, const struct entry *src)
{
	static const char prio[] = "??VDIWEF";
	static struct entry e;	/* under show_lock */

	spin_lock_irq(&lock);
	e = *src;
	spin_unlock_irq(&lock);
	seq_printf(m, "%4u.%03u %c %s", e.ms / 1000, e.ms % 1000,
		   prio[e.prio & 7], e.text);
	if (e.times > 1)
		seq_printf(m, " [x%u until %u.%03u]", e.times,
			   e.last_ms / 1000, e.last_ms % 1000);
	seq_putc(m, '\n');
}

/* The codec: few lines, but all of them count when there is no sound card */
static bool is_codec_line(const char *s)
{
	static const char * const words[] = {
		"bolero", "-macro", "_macro", "swr", "wcd937x", "wcd_mbhc",
		"mbhc", "lpi_pinctrl", "cdc_pinctrl", "cdc-pinctrl", "asoc-codec",
		"sm6150-asoc", "q6core", "audio_ext_clk", "clk-rsc",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(words); i++)
		if (strstr(s, words[i]))
			return true;
	return false;
}

static bool is_lag_line(const char *s)
{
	return strstr(s, "surya_lag");
}

static bool is_bt_line(const char *s)
{
	static const char * const words[] = {
		"btfm", "bt_power", "btpower", "bluetooth", "Bluetooth",
		"bt_ioctl", "bt_vreg", "BT_CMD", "88c000", "ngd_msm",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(words); i++)
		if (strstr(s, words[i]))
			return true;
	return false;
}

/* What the DSP needs to load its modules from files */
static bool is_dsp_line(const char *s)
{
	static const char * const words[] = {
		"adsprpc", "ADSPRPC", "fastrpc", "servloc", "service-notifier",
		"audio_notifier", "audio_pdr", "sysmon", "subsys-pil", "pil-q6",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(words); i++)
		if (strstr(s, words[i]))
			return true;
	return false;
}

/* How the ports of the sound start, and the first errors of the DSP */
static bool is_port_line(const char *s)
{
	return strstr(s, "msm-dai-q6") || strstr(s, "DSP returned error") ||
		strstr(s, "custom_topology") || strstr(s, "topology_id") ||
		strstr(s, "lpass_cl") || strstr(s, "backend");
}

/* Why the display driver does not accept a layer */
static bool is_display_line(const char *s)
{
	return strstr(s, "[sde error]") || strstr(s, "msm_drm") ||
		strstr(s, "framebuffer") || strstr(s, "ae00000.qcom,mdss_mdp");
}

static bool is_kernel_line(const char *s)
{
	static const char * const words[] = {
		"vidc", "venus", "vb2", "Unhandled context fault",
		"ASoC", "asoc", "msm-pcm", "msm_pcm", "sound", "snd_", "bolero",
		"-macro", "_macro", "swr", "wcd937x", "wcd_mbhc", "mbhc", "tas25",
		"TI-SmartPA", "smartamp", "q6", "apr_", "msm_audio", "audio_",
		"lpi_pinctrl", "msm-dai", "afe_", "adm_", "adsp", "a8c000.i2c",
		"slim", "uart",
		"aw8624", "drv2624", "haptic", "WARNING: ", "Out of memory", "discard_writes",
	};
	const char *fw = strstr(s, "HostDr:unkn:--------:->");
	int i;

	/* The firmware ends its messages with an empty one */
	if (fw && !*skip_spaces(strstr(fw, "->") + 2))
		return false;
	if (is_codec_line(s) || is_lag_line(s) || is_bt_line(s) ||
	    is_dsp_line(s) || is_port_line(s))
		return false;
	/* One of each for every vibration, or for every video */
	if (strstr(s, "aw8624_haptic") || strstr(s, "aw8624_interrupt_clear") ||
	    strstr(s, "VenusHostDriver_SetSysProperty") ||
	    strstr(s, "Failed to create debugfs"))
		return false;
	for (i = 0; i < ARRAY_SIZE(words); i++)
		if (strstr(s, words[i]))
			return true;
	return false;
}

static bool is_sim_line(const char *s)
{
	return strstr(s, "sim_diag: ") || strstr(s, "surya_sim_detect: ");
}

static bool is_usb_line(const char *s)
{
	static const char * const words[] = {
		"dwc3", "xhci", "usb ", "usb-", "usb_", "usbcore", "hub ",
		"usbpd", "pdphy", "PDPHY", "SMB5", "smb5", "smblib", "typec",
		"OTG", "otg", "eud", "extcon", "qusb", "ssphy", "vbus", "hid-",
		"scsi", " sd ", "exFAT", "exfat", "FAT-fs", "input:",
	};
	int i;

	/* The internal storage is a disk as well */
	if (strstr(s, "ufshcd") || strstr(s, "sd 0:"))
		return false;
	/* The partitions, " sdg: sdg1", sda to sdf are inside the phone */
	s = strstr(s, "] ") ? strstr(s, "] ") + 2 : s;
	if (!strncmp(s, " sd", 3) && s[3] >= 'g' && s[3] <= 'z')
		return true;
	for (i = 0; i < ARRAY_SIZE(words); i++)
		if (strstr(s, words[i]))
			return true;
	return false;
}

static int show_usb_dev(struct usb_device *dev, void *data)
{
	struct seq_file *m = data;

	seq_printf(m, "%s: %04x:%04x class %u, %s, %s\n", dev_name(&dev->dev),
		   le16_to_cpu(dev->descriptor.idVendor),
		   le16_to_cpu(dev->descriptor.idProduct),
		   dev->descriptor.bDeviceClass, usb_speed_string(dev->speed),
		   dev->product ? dev->product : "?");
	return 0;
}

static bool is_camera_line(const char *s)
{
	return strstr(s, "CAM_ERR: ") || strstr(s, "CAM_WARN: ") ||
		strstr(s, "CAM_INFO: ") || strstr(s, "wl2866d") ||
		strstr(s, "cam_smmu") || strstr(s, "camss");
}

static bool is_other_line(const char *s)
{
	static const char * const words[] = {
		"nq-nci", "nq_nci", "nfc", "goodix", "gf_", "fpc1020", "fpc_",
		"ir-spi", "ir_spi", "rc rc", "lirc", "thermal_message",
		"thermal-message", "flash_led", "flash-led", "bcl", "devfreq",
		"bwmon", "memlat", "-lat:", "osm-l3", "llcc", "ipa ", "ipa3", "ipa-",
		"rmnet",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(words); i++)
		if (strstr(s, words[i]))
			return true;
	return false;
}

/* Lines of the kernel log, the first @head and the last @tail that match */
static void show_kernel(struct seq_file *m, bool (*match)(const char *),
			int head, int tail)
{
	static char line[512];	/* under show_lock */
	struct kmsg_dumper dumper = { .active = true };
	int n = 0, total = 0;
	size_t len;

	kmsg_dump_rewind(&dumper);
	while (kmsg_dump_get_line(&dumper, false, line, sizeof(line) - 1, &len)) {
		line[len] = '\0';
		total += match(line);
	}

	dumper.active = true;
	kmsg_dump_rewind(&dumper);
	while (kmsg_dump_get_line(&dumper, false, line, sizeof(line) - 1, &len)) {
		line[len] = '\0';
		if (!match(line))
			continue;
		n++;
		if (n > head && n <= total - tail) {
			if (n == head + 1)
				seq_puts(m, "...\n");
			continue;
		}
		strim(line);
		clean(line);
		seq_printf(m, "%s\n", line);
	}
}

static bool is_battery_line(const char *s)
{
	/* QG-K: is the pr_fmt prefix of the qpnp-qg fuel gauge driver */
	return strstr(s, "surya_chg:") || strstr(s, "QG-K:");
}

/*
 * What the charger, the battery and the gauge say. It goes to the kernel log
 * when it changes and once a minute, so that the log shows when the charging
 * stops and what the charger said then.
 */
#define CHG_PERIOD_S	10
#define CHG_LEN		512

struct chg_field {
	const char *psy;
	enum power_supply_property prop;
	const char *name;
};

static const struct chg_field chg_fields[] = {
	{ "usb", POWER_SUPPLY_PROP_PRESENT, "usb_present" },
	{ "usb", POWER_SUPPLY_PROP_ONLINE, "usb_online" },
	{ "usb", POWER_SUPPLY_PROP_USB_TYPE, "usb_real" },
	{ "usb", POWER_SUPPLY_PROP_CURRENT_MAX, "usb_max_ua" },
	{ "battery", POWER_SUPPLY_PROP_STATUS, "status" },
	{ "battery", POWER_SUPPLY_PROP_CHARGE_TYPE, "chg_type" },
	{ "battery", POWER_SUPPLY_PROP_HEALTH, "health" },
	{ "battery", POWER_SUPPLY_PROP_PRESENT, "bat_present" },
	{ "battery", POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT, "cool_state" },
	{ "battery", POWER_SUPPLY_PROP_CURRENT_NOW, "bat_ua" },
	{ "battery", POWER_SUPPLY_PROP_VOLTAGE_NOW, "bat_uv" },
	{ "battery", POWER_SUPPLY_PROP_TEMP, "bat_temp" },
	{ "battery", POWER_SUPPLY_PROP_CAPACITY, "bat_cap" },
	{ "bms", POWER_SUPPLY_PROP_CAPACITY, "bms_cap" },
};

/* A "-" for what the driver does not give, a missing one is not an error */
static void chg_format(char *buf, size_t len)
{
	union power_supply_propval val;
	size_t i, ofs = 0;

	buf[0] = '\0';
	for (i = 0; i < ARRAY_SIZE(chg_fields); i++) {
		const struct chg_field *f = &chg_fields[i];
		struct power_supply *psy = power_supply_get_by_name(f->psy);
		int rc = -ENODEV;

		if (psy) {
			rc = power_supply_get_property(psy, f->prop, &val);
			power_supply_put(psy);
		}
		if (rc)
			ofs += scnprintf(buf + ofs, len - ofs, " %s=-",
					 f->name);
		else
			ofs += scnprintf(buf + ofs, len - ofs, " %s=%d",
					 f->name, val.intval);
	}
}

static char chg_last[CHG_LEN];	/* only the work touches it */
static unsigned int chg_quiet;
static struct delayed_work chg_work;

static void chg_work_fn(struct work_struct *work)
{
	static char text[CHG_LEN];

	chg_format(text, sizeof(text));
	chg_quiet += CHG_PERIOD_S;
	if (strcmp(text, chg_last) || chg_quiet >= 60) {
		pr_info("surya_chg:%s\n", text);
		strscpy(chg_last, text, sizeof(chg_last));
		chg_quiet = 0;
	}
	queue_delayed_work(system_unbound_wq, &chg_work, CHG_PERIOD_S * HZ);
}

static int __init surya_chg_init(void)
{
	INIT_DELAYED_WORK(&chg_work, chg_work_fn);
	queue_delayed_work(system_unbound_wq, &chg_work, CHG_PERIOD_S * HZ);
	return 0;
}
late_initcall(surya_chg_init);

/* The state now, and the changes */
static void chg_show(struct seq_file *m)
{
	static char text[CHG_LEN];	/* under show_lock */

	chg_format(text, sizeof(text));
	seq_printf(m, "now:%s\n", text);
	show_kernel(m, is_battery_line, 100, 100);
}

/* The threads that are stuck in the kernel */
static void show_threads(struct seq_file *m)
{
	struct task_struct *p, *t;
	int n = 0;

	rcu_read_lock();
	for_each_process_thread(p, t) {
		if (t->state != TASK_UNINTERRUPTIBLE)
			continue;
		if (++n > 40)
			break;
		seq_printf(m, "%s/%s %ps\n", p->comm, t->comm,
			   (void *)get_wchan(t));
	}
	rcu_read_unlock();
	if (!n)
		seq_puts(m, "none\n");
}

static char sound_wait[160];
static unsigned int sound_waits;

void surya_log_sound_wait(const char *link, const char *kind, const char *name,
			  const struct device_node *np)
{
	char text[sizeof(sound_wait)];

	if (np)
		snprintf(text, sizeof(text), "%s: %s %pOF", link, kind, np);
	else
		snprintf(text, sizeof(text), "%s: %s %s", link, kind,
			 name ? name : "?");
	spin_lock_irq(&lock);
	strscpy(sound_wait, text, sizeof(sound_wait));
	sound_waits++;
	spin_unlock_irq(&lock);
}

/* The sound cards, and the devices that still wait for another one */
static void show_devices(struct seq_file *m)
{
	static char text[sizeof(sound_wait)];	/* under show_lock */
	struct snd_card *card;
	unsigned int waits;
	int i;

	for (i = 0; i < SNDRV_CARDS; i++) {
		card = snd_card_ref(i);
		if (!card)
			continue;
		seq_printf(m, "card%d: %s\n", i, card->longname);
		snd_card_unref(card);
	}
	spin_lock_irq(&lock);
	strscpy(text, sound_wait, sizeof(text));
	waits = sound_waits;
	spin_unlock_irq(&lock);
	if (waits)
		seq_printf(m, "sound waited %u times, last for %s\n", waits,
			   text);
	surya_log_deferred(m);
}

/* The clocks of the CPUs, and who has used them most since the boot */
static void show_cpu(struct seq_file *m)
{
	static struct {
		char comm[TASK_COMM_LEN];
		pid_t pid;
		u64 ns;
	} top[NR_TOP];	/* under show_lock */
	static const char * const zones[] = {
		"battery", "nvm-therm-adc", "quiet-therm-adc", "quiet-therm-step", "cpu-1-0-usr",
		"cpu-0-0-usr", "gpuss-0-usr",
	};
	struct thermal_zone_device *tz;
	struct cpufreq_policy *policy;
	int temp;
	struct task_struct *p;
	unsigned long load[3];
	int cpu, i, j;

	get_avenrun(load, FIXED_1 / 200, 0);
	seq_printf(m, "load %lu.%02lu %lu.%02lu, online %*pbl\n",
		   LOAD_INT(load[0]), LOAD_FRAC(load[0]), LOAD_INT(load[1]),
		   LOAD_FRAC(load[1]), cpumask_pr_args(cpu_online_mask));
	for_each_online_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		if (cpu == cpumask_first(policy->cpus))
			seq_printf(m, "cpu%d: %u, limit %u to %u, hardware %u\n",
				   cpu, policy->cur, policy->min, policy->max,
				   policy->cpuinfo.max_freq);
		cpufreq_cpu_put(policy);
	}

	for (i = 0; i < ARRAY_SIZE(zones); i++) {
		tz = thermal_zone_get_zone_by_name(zones[i]);
		if (!IS_ERR(tz) && !thermal_zone_get_temp(tz, &temp))
			seq_printf(m, "%s %d, ", zones[i], temp / 1000);
	}
	seq_putc(m, '\n');

	memset(top, 0, sizeof(top));
	rcu_read_lock();
	for_each_process(p) {
		struct task_cputime t;
		u64 ns;

		thread_group_cputime(p, &t);
		ns = t.utime + t.stime;
		for (i = 0; i < NR_TOP && top[i].ns >= ns; i++)
			;
		if (i == NR_TOP)
			continue;
		for (j = NR_TOP - 1; j > i; j--)
			top[j] = top[j - 1];
		strscpy(top[i].comm, p->comm, TASK_COMM_LEN);
		top[i].pid = p->pid;
		top[i].ns = ns;
	}
	rcu_read_unlock();
	for (i = 0; i < NR_TOP && top[i].ns; i++)
		seq_printf(m, "%s(%d) %llus%s", top[i].comm, top[i].pid,
			   div_u64(top[i].ns, NSEC_PER_SEC),
			   i % 4 == 3 ? "\n" : ", ");
	seq_putc(m, '\n');
}

int surya_log_show(struct seq_file *m, struct pid_namespace *ns,
		   struct pid *pid, struct task_struct *task)
{
	static DEFINE_MUTEX(show_lock);
	unsigned int i, n;

	mutex_lock(&show_lock);
	n = READ_ONCE(count);
	seq_printf(m, "%s up %llds, %u messages\n== android\n",
		   utsname()->version, ktime_get_boottime_seconds(), n);
	for (i = 0; i < min_t(unsigned int, n, NR_FIRST); i++)
		show_entry(m, &first[i]);
	if (n > NR_FIRST + NR_LAST) {
		seq_puts(m, "...\n");
		i = n - NR_LAST;
	}
	for (; i < n; i++)
		show_entry(m, &last[(i - NR_FIRST) % NR_LAST]);

	seq_printf(m, "== %u hangs of apps\n", anr_count);
	for (i = 0; i < min_t(unsigned int, anr_count, NR_ANR); i++) {
		static char text[ANR_LEN];	/* under show_lock */

		spin_lock_irq(&lock);
		strscpy(text, anr[i], sizeof(text));
		spin_unlock_irq(&lock);
		seq_printf(m, "%s\n", text);
	}
	seq_puts(m, "== video frames\n");
	surya_log_video(m);
	seq_puts(m, "== display\n");
	show_kernel(m, is_display_line, 100, 150);
	seq_puts(m, "== cpu\n");
	show_cpu(m);
	seq_puts(m, "== threads\n");
	show_threads(m);
	seq_puts(m, "== devices\n");
	show_devices(m);
	seq_puts(m, "== usb\n");
	surya_log_typec(m);
	usb_for_each_dev(m, show_usb_dev);
	show_kernel(m, is_usb_line, 150, 200);
	seq_puts(m, "== battery\n");
	chg_show(m);
	seq_puts(m, "== bluetooth\n");
	show_kernel(m, is_bt_line, 100, 150);
	n = READ_ONCE(bt_count);
	for (i = n > NR_BT ? n - NR_BT : 0; i < n; i++)
		show_entry(m, &bt[i % NR_BT]);
	seq_puts(m, "== lag\n");
	show_kernel(m, is_lag_line, 60, 80);
	seq_puts(m, "== codec\n");
	show_kernel(m, is_codec_line, 300, 80);
	seq_puts(m, "== dsp\n");
	show_kernel(m, is_dsp_line, 150, 40);
	seq_puts(m, "== sound ports\n");
	show_kernel(m, is_port_line, 150, 60);
	seq_puts(m, "== kernel\n");
	show_kernel(m, is_kernel_line, 400, 150);
	seq_puts(m, "== camera\n");
	show_kernel(m, is_camera_line, 300, 100);
	seq_puts(m, "== nfc, fingerprint, infrared, thermal, scaling\n");
	show_kernel(m, is_other_line, 150, 60);
	seq_puts(m, "== sim\n");
	show_kernel(m, is_sim_line, 6, 4);
	mutex_unlock(&show_lock);
	return 0;
}
