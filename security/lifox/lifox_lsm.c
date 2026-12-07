/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_lsm.c - Lifox kernel security module
 *
 * Three jobs, all in kernel space and none of them reachable from user space
 * except through debugfs:
 *
 *   1. boot parameters (lifox.volume=, lifox.password=, lifox.cipher=,
 *      lifox.enforce=) that decide whether a volume is encrypted and which
 *      credentials unlock it;
 *   2. a fork ledger: every task_alloc hook appends an event to an rbtree, so
 *      the kernel keeps a query structure of who forked whom, independent of
 *      the order in which the pid is assigned;
 *   3. an integrity gate on exec: content hashes of executed files are kept
 *      in the kernel-private table and a changed binary is refused when
 *      enforce is set.
 */
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/lifox_math.h>
#include <linux/lifox_param.h>
#include <linux/lsm_hooks.h>
#include <linux/module.h>
#include <linux/rbtree.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "lifox_integrity.h"

static char		lifox_volume[128];
static char		lifox_password[128];
static char		lifox_cipher[16] = "none";
static bool		lifox_enforce;
static u64		fork_events;
static u64		exec_checks;
static u64		exec_denied;

static int __init lifox_volume_setup(char *s)
{
	strscpy(lifox_volume, s, sizeof(lifox_volume));
	return 1;
}
__setup("lifox.volume=", lifox_volume_setup);

static int __init lifox_password_setup(char *s)
{
	if (strlen(s) >= sizeof(lifox_password)) {
		pr_err("lifox: password boot parameter is too long\n");
		lifox_password[0] = 0;
		return 1;
	}
	strscpy(lifox_password, s, sizeof(lifox_password));
	return 1;
}
__setup("lifox.password=", lifox_password_setup);

static int __init lifox_cipher_setup(char *s)
{
	if (strcmp(s, "none") && strcmp(s, "lifox")) {
		pr_err("lifox: unsupported cipher '%s'\n", s);
		strscpy(lifox_cipher, "invalid", sizeof(lifox_cipher));
		return 1;
	}
	strscpy(lifox_cipher, s, sizeof(lifox_cipher));
	return 1;
}
__setup("lifox.cipher=", lifox_cipher_setup);

static int __init lifox_enforce_setup(char *s)
{
	if (kstrtobool(s, &lifox_enforce))
		pr_warn("lifox: bad enforce value '%s'\n", s);
	return 1;
}
__setup("lifox.enforce=", lifox_enforce_setup);

/* ------------------------------------------------------------- fork ledger */
struct lifox_fork_rec {
	struct rb_node		node;
	u64			id;
	pid_t			parent;
	u64			clone_flags;
	u64			seen_ns;
};

static struct rb_root	fork_root = RB_ROOT;
static DEFINE_SPINLOCK(fork_lock);
static u64		fork_next_id = 1;

/* caller holds fork_lock */
static void fork_insert(struct lifox_fork_rec *rec)
{
	struct rb_node **p = &fork_root.rb_node, *parent = NULL;

	while (*p) {
		struct lifox_fork_rec *r = rb_entry(*p, struct lifox_fork_rec, node);

		parent = *p;
		if (rec->id < r->id)
			p = &(*p)->rb_left;
		else
			p = &(*p)->rb_right;
	}
	rb_link_node(&rec->node, parent, p);
	rb_insert_color(&rec->node, &fork_root);
}

static int lifox_task_alloc(struct task_struct *task, u64 clone_flags)
{
	struct lifox_fork_rec *rec;

	if (!fork_next_id)
		return 0;

	rec = kmalloc(sizeof(*rec), GFP_ATOMIC);
	if (!rec)
		return 0;			/* tracing must never fail a fork */

	rec->parent = task_tgid_nr(current);
	rec->clone_flags = clone_flags;
	rec->seen_ns = ktime_get_ns();
	spin_lock(&fork_lock);
	rec->id = fork_next_id++;
	fork_insert(rec);
	fork_events++;
	if (fork_events > 4096) {		/* keep the ledger bounded */
		struct rb_node *first = rb_first(&fork_root);
		struct lifox_fork_rec *old = rb_entry(first, struct lifox_fork_rec, node);

		rb_erase(&old->node, &fork_root);
		kfree(old);
		fork_events--;
	}
	spin_unlock(&fork_lock);
	return 0;
}

static void lifox_task_free(struct task_struct *task)
{
	/* the ledger is an event log, not a task list: nothing to remove */
}

/* -------------------------------------------------------------- exec gate */
static int lifox_file_open(struct file *file)
{
	u64 bad = 0;
	int err;

	if (!(file->f_mode & FMODE_EXEC) || !file->f_inode)
		return 0;
	if (!S_ISREG(file_inode(file)->i_mode))
		return 0;

	exec_checks++;

	err = lifox_integrity_verify(file, &bad);
	if (err == -ENOENT) {
		/* first sight of this binary: remember it */
		lifox_integrity_record(file);
		return 0;
	}
	if (err == -EBADE) {
		exec_denied++;
		pr_warn("lifox: integrity mismatch on %pd at offset %llu%s\n",
			file->f_path.dentry, bad,
			lifox_enforce ? " (denied)" : " (audit only)");
		return lifox_enforce ? -EACCES : 0;
	}
	return 0;
}

static struct security_hook_list lifox_hooks[] __ro_after_init = {
	LSM_HOOK_INIT(task_alloc, lifox_task_alloc),
	LSM_HOOK_INIT(task_free, lifox_task_free),
	LSM_HOOK_INIT(file_open, lifox_file_open),
};
static const struct lsm_id lifox_lsmid = {
	.name = "lifox",
};

/* ---------------------------------------------------------------- debugfs */
static int params_show(struct seq_file *m, void *v)
{
	seq_printf(m, "volume=%s\ncipher=%s\nenforce=%d\n",
		   lifox_volume, lifox_cipher, lifox_enforce);
	seq_printf(m, "password=%s\nrecords=%u\nforks=%llu\n",
		   lifox_password[0] ? "<set>" : "<empty>",
		   lifox_integrity_count(), fork_events);
	seq_printf(m, "exec_checks=%llu\nexec_denied=%llu\n",
		   exec_checks, exec_denied);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(params);

static int forkdepth(struct task_struct *p)
{
	int d = 1;

	rcu_read_lock();
	while (p->real_parent != p && d < 64) {
		p = p->real_parent;
		d++;
	}
	rcu_read_unlock();
	return d;
}

static int proctree_show(struct seq_file *m, void *v)
{
	struct task_struct *p;

	rcu_read_lock();
	for_each_process(p)
		seq_printf(m, "%6d %6d %3d %s\n", task_pid_nr(p),
			   task_tgid_nr(p), forkdepth(p), p->comm);
	rcu_read_unlock();
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(proctree);

static int forks_show(struct seq_file *m, void *v)
{
	struct rb_node *n;

	spin_lock(&fork_lock);
	for (n = rb_first(&fork_root); n; n = rb_next(n)) {
		struct lifox_fork_rec *r = rb_entry(n, struct lifox_fork_rec, node);

		seq_printf(m, "%llu %d 0x%llx %llu\n",
			   r->id, r->parent, r->clone_flags, r->seen_ns);
	}
	spin_unlock(&fork_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(forks);

static ssize_t control_write(struct file *f, const char __user *ubuf,
			     size_t len, loff_t *ppos)
{
	char kbuf[192];
	char *key, *val;

	if (!len || len >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	val = strchr(kbuf, '=');
	if (!val)
		return -EINVAL;
	*val++ = '\0';
	key = strim(kbuf);
	val = strim(val);

	if (!strcmp(key, "volume"))
		strscpy(lifox_volume, val, sizeof(lifox_volume));
	else if (!strcmp(key, "password"))
		strscpy(lifox_password, val, sizeof(lifox_password));
	else if (!strcmp(key, "cipher"))
		strscpy(lifox_cipher, val, sizeof(lifox_cipher));
	else if (!strcmp(key, "enforce"))
		return kstrtobool(val, &lifox_enforce) ? -EINVAL : len;
	else
		return -EINVAL;

	return len;
}

static const struct file_operations control_fops = {
	.owner = THIS_MODULE,
	.write = control_write,
	.llseek = default_llseek,
};

static struct dentry *dbg_dir;

static int __init lifox_lsm_init(void)
{
	struct dentry *dir;

	security_add_hooks(lifox_hooks, ARRAY_SIZE(lifox_hooks), &lifox_lsmid);

	dir = debugfs_create_dir("lifox", NULL);
	if (IS_ERR(dir))
		return PTR_ERR(dir);
	dbg_dir = dir;

	debugfs_create_file("params", 0400, dir, NULL, &params_fops);
	debugfs_create_file("proctree", 0400, dir, NULL, &proctree_fops);
	debugfs_create_file("forks", 0400, dir, NULL, &forks_fops);
	debugfs_create_file("control", 0200, dir, NULL, &control_fops);

	pr_info("lifox: security module ready (cipher=%s volume=%s enforce=%d)\n",
		lifox_cipher, lifox_volume[0] ? lifox_volume : "<none>", lifox_enforce);
	return 0;
}
late_initcall(lifox_lsm_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lifox kernel security: boot parameters, fork ledger, exec integrity");

const char *lifox_get_volume(void)
{
	return lifox_volume;
}
EXPORT_SYMBOL(lifox_get_volume);

const char *lifox_get_password(void)
{
	return lifox_password;
}
EXPORT_SYMBOL(lifox_get_password);

const char *lifox_get_cipher(void)
{
	return lifox_cipher;
}
EXPORT_SYMBOL(lifox_get_cipher);

bool lifox_get_enforce(void)
{
	return lifox_enforce;
}
EXPORT_SYMBOL(lifox_get_enforce);
