/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SURYA_LOG_H
#define _LINUX_SURYA_LOG_H

struct iov_iter;
struct pid;
struct pid_namespace;
struct seq_file;
struct task_struct;
struct device_node;

#ifdef CONFIG_SURYA_LOG
void surya_log_pmsg(const struct iov_iter *from);
/* The devices whose probe waits for another device */
void surya_log_deferred(struct seq_file *s);
/* The USB connector */
void surya_log_typec(struct seq_file *m);
/* What the sound card waits for */
void surya_log_sound_wait(const char *link, const char *kind, const char *name,
			  const struct device_node *np);
int surya_log_show(struct seq_file *m, struct pid_namespace *ns,
		   struct pid *pid, struct task_struct *task);
#else
static inline void surya_log_pmsg(const struct iov_iter *from) { }
static inline void surya_log_sound_wait(const char *link, const char *kind,
					const char *name,
					const struct device_node *np) { }
#endif

#endif
