/*
 * Copyright (c) Samsung Technologies Co., Ltd. 2001-2017. All rights reserved.
 *
 * File name: freecess.c
 * Description: Use to thaw process from state 'D'
 * Author: chao.gu@samsung.com
 * Version: 0.2
 * Date:  2017/07/17
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netlink.h>
#include <linux/notifier.h>
#include <linux/skbuff.h>
#include <linux/freecess.h>
#include <linux/freezer.h>
#include <net/sock.h>
#include <linux/hrtimer.h>
#include <linux/proc_fs.h>


#define RET_OK   0
#define RET_ERR  1
static struct sock *kfreecess_mod_sock = NULL;
static atomic_t kfreecess_init_suc;
static int last_kill_pid = -1;
static struct proc_dir_entry *freecess_rootdir = NULL;

struct report_stat_s
{
	spinlock_t lock;
	struct {
		u64 report_suc_count;
		u64 report_fail_count;
		u64 total_runtime;

		u64 report_suc_from_windowstart;
		u64 report_fail_from_windowstart;
		u64 runtime_from_windowstart;
	}data;
	char name[32];
};

struct freecess_info_s
{
	struct report_stat_s mod_reportstat[MOD_END];
} freecess_info;

static char* mod_name[MOD_END] =
{
	"NULL",
	"MOD_BINDER",
	"MOD_SIG",
	"MOD_PKG",
	"MOD_CFB"
};

struct priv_data
{
	int caller_pid;
	int target_pid;
	int code;
	const char *rpcname;
	int target_uid;
	int flag;		    //MOD_SIG,MOD_BINDER
	pkg_info_t pkg_info;	//MOD_PKG
};

static freecess_hook mod_recv_handler[MOD_END];

static int check_mod_type(int mod)
{
	return (mod < MOD_END) && (mod > 0);
}

static int thread_group_is_frozen(struct task_struct* task)
{
	struct task_struct *leader = task->group_leader;

	return (freezing(leader) || frozen(leader));
}

/*
 * N975F and G998B OSRC reuse the legacy caller PID word for the
 * protocol version. Version 1 reports the Samsung v1 freezer.
 */
struct freecess_msg_v1 {
	int type;
	int mod;
	int src_portid;
	int dst_portid;
	u32 version;
	int target_uid;
	int flag;
	int code;
	char rpcname[FREECESS_RPC_NAME_SIZE];
	int cmd;
	uid_t uid;
};

struct freecess_peer {
	u32 portid;
	u32 version;
};

static DEFINE_SPINLOCK(peer_lock);
static struct freecess_peer peers[MOD_END];

static struct freecess_peer freecess_peer_get(int mod)
{
	struct freecess_peer peer;
	unsigned long flags;

	spin_lock_irqsave(&peer_lock, flags);
	peer = peers[mod];
	spin_unlock_irqrestore(&peer_lock, flags);
	return peer;
}

/* A restarted system_server must negotiate again before receiving reports. */
static int freecess_release(struct notifier_block *nb, unsigned long event,
			    void *ptr)
{
	const struct netlink_notify *notify = ptr;
	unsigned long flags;
	int mod;

	if (event != NETLINK_URELEASE || notify->protocol != NETLINK_KFREECESS ||
	    notify->net != &init_net)
		return NOTIFY_DONE;

	spin_lock_irqsave(&peer_lock, flags);
	for (mod = 1; mod < MOD_END; mod++)
		if (peers[mod].portid == notify->portid)
			peers[mod] = (struct freecess_peer){};
	spin_unlock_irqrestore(&peer_lock, flags);
	return NOTIFY_DONE;
}

static struct notifier_block freecess_notifier = {
	.notifier_call = freecess_release,
};

static int freecess_decode(const struct nlmsghdr *nlh,
			   struct kfreecess_msg_data *msg, u32 *version)
{
	const struct freecess_msg_v1 *v1 = nlmsg_data(nlh);

	BUILD_BUG_ON(sizeof(*msg) != 36);
	BUILD_BUG_ON(sizeof(*v1) != 140);

	switch (nlmsg_len(nlh)) {
	case sizeof(*msg):
		memcpy(msg, nlmsg_data(nlh), sizeof(*msg));
		*version = 0;
		break;
	case sizeof(*v1):
		*version = v1->version >> 28;
		if (*version != 1 && *version != 2)
			return -EINVAL;
		msg->type = v1->type;
		msg->mod = v1->mod;
		msg->src_portid = v1->src_portid;
		msg->dst_portid = v1->dst_portid;
		msg->caller_pid = 0;
		msg->target_uid = v1->target_uid;
		msg->flag = v1->flag;
		msg->pkg_info.cmd = v1->cmd;
		msg->pkg_info.uid = v1->uid;
		break;
	default:
		return -EINVAL;
	}

	if (!check_mod_type(msg->mod) || msg->src_portid <= 0 ||
	    msg->dst_portid != KERNEL_ID_NETLINK ||
	    (msg->type != LOOPBACK_MSG && msg->type != MSG_TO_KERN))
		return -EINVAL;
	return 0;
}

static void freecess_encode(void *payload, const struct freecess_peer *peer,
			    int type, int mod, const struct priv_data *data)
{
	if (peer->version) {
		struct freecess_msg_v1 *msg = payload;

		memset(msg, 0, sizeof(*msg));
		msg->type = type;
		msg->mod = mod;
		msg->src_portid = KERNEL_ID_NETLINK;
		msg->dst_portid = peer->portid;
		msg->version = 1U << 28;
		if (!data)
			return;
		msg->target_uid = data->target_uid;
		msg->flag = mod == MOD_SIG ? data->target_pid : data->flag;
		if (mod == MOD_BINDER) {
			msg->cmd = data->target_pid;
			msg->code = data->code;
			strlcpy(msg->rpcname, data->rpcname, sizeof(msg->rpcname));
		} else if (mod == MOD_PKG) {
			msg->cmd = data->pkg_info.cmd;
			msg->uid = data->pkg_info.uid;
		}
	} else {
		struct kfreecess_msg_data *msg = payload;

		memset(msg, 0, sizeof(*msg));
		msg->type = type;
		msg->mod = mod;
		msg->src_portid = KERNEL_ID_NETLINK;
		msg->dst_portid = peer->portid;
		if (!data)
			return;
		msg->caller_pid = data->caller_pid;
		msg->target_uid = data->target_uid;
		msg->flag = data->flag;
		if (mod == MOD_PKG)
			msg->pkg_info = data->pkg_info;
	}
}

static int freecess_sendmsg(struct freecess_peer peer, int type, int mod,
			    const struct priv_data *data)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	int len;

	if (!atomic_read(&kfreecess_init_suc) || !peer.portid)
		return -ENOTCONN;

	len = peer.version ? sizeof(struct freecess_msg_v1) :
			     sizeof(struct kfreecess_msg_data);
	skb = nlmsg_new(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	nlh = nlmsg_put(skb, 0, 0, 0, len, 0);
	if (!nlh) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}
	freecess_encode(nlmsg_data(nlh), &peer, type, mod, data);
	return nlmsg_unicast(kfreecess_mod_sock, skb, peer.portid);
}

static int mod_sendmsg(int mod, const struct priv_data *data)
{
	return freecess_sendmsg(freecess_peer_get(mod), MSG_TO_USER, mod, data);
}

int sig_report(struct task_struct *caller, struct task_struct *p, bool report_pid)
{
	int ret = RET_OK;
	struct priv_data data;
	int target_pid = task_tgid_nr(p);
	u64 walltime, timecost;
	unsigned long flags;
	struct report_stat_s *stat;

	walltime = ktime_to_us(ktime_get());
	memset(&data, 0, sizeof(struct priv_data));
	data.caller_pid = task_tgid_nr(caller);
	data.target_uid = task_uid(p).val;
	if (report_pid && !READ_ONCE(p->group_leader->ptrace))
		data.target_pid = target_pid;

	if (thread_group_is_frozen(p) && (target_pid != last_kill_pid)) {
		last_kill_pid = target_pid;
		stat = &freecess_info.mod_reportstat[MOD_SIG];
		ret = mod_sendmsg(MOD_SIG, &data);

		spin_lock_irqsave(&stat->lock, flags);
		if (ret < 0) {
			stat->data.report_fail_count++;
			stat->data.report_fail_from_windowstart++;
			pr_err("sig_report error\n");
		} else {
			stat->data.report_suc_count++;
			stat->data.report_suc_from_windowstart++;
		}

		timecost = ktime_to_us(ktime_get()) - walltime;
		stat->data.total_runtime += timecost;
		stat->data.runtime_from_windowstart += timecost;
		spin_unlock_irqrestore(&stat->lock, flags);
	}

	return ret;
}

/* The String16 data follows the Android Q or R+ Parcel header. */
unsigned int freecess_token_offset(struct task_struct *target)
{
	struct freecess_peer peer;

	if (!thread_group_is_frozen(target))
		return 0;
	peer = freecess_peer_get(MOD_BINDER);
	if (!peer.version)
		return 0;
	return peer.version == 1 ? 12 : 16;
}

int binder_report(struct task_struct *caller, struct task_struct *p, int flag,
		  int code, const char *rpcname)
{
	int ret = RET_OK;
	struct priv_data data;
	u64 walltime, timecost;
	unsigned long flags;
	struct report_stat_s *stat;

	memset(&data, 0, sizeof(struct priv_data));
	data.target_uid = -1;
	data.caller_pid = -1;
	data.flag = flag;
	data.code = code;
	data.rpcname = rpcname;

	if (p) {
		data.target_uid = task_uid(p).val;
		data.target_pid = p->pid;
	}
	if (caller)
		data.caller_pid = task_tgid_nr(caller);

	walltime = ktime_to_us(ktime_get());
	if (p && thread_group_is_frozen(p)) {
		ret = mod_sendmsg(MOD_BINDER, &data);
		stat = &freecess_info.mod_reportstat[MOD_BINDER];
		spin_lock_irqsave(&stat->lock, flags);
		if (ret < 0) {
			stat->data.report_fail_count++;
			stat->data.report_fail_from_windowstart++;
			pr_err("binder_report error\n");
		} else {
			stat->data.report_suc_count++;
			stat->data.report_suc_from_windowstart++;
		}

		timecost = ktime_to_us(ktime_get()) - walltime;
		stat->data.total_runtime += timecost;
		stat->data.runtime_from_windowstart += timecost;
		spin_unlock_irqrestore(&stat->lock, flags);
	}

	return ret;
}

int pkg_report(int target_uid)
{
	int ret = RET_OK;
	struct priv_data data;
	u64 walltime, timecost;
	unsigned long flags;
	struct report_stat_s *stat;

	memset(&data, 0, sizeof(struct priv_data));
	data.target_uid = target_uid;
	data.pkg_info.uid = (uid_t)target_uid;
	walltime = ktime_to_us(ktime_get());
	ret = mod_sendmsg(MOD_PKG, &data);
	stat = &freecess_info.mod_reportstat[MOD_PKG];
	spin_lock_irqsave(&stat->lock, flags);
	if (ret < 0) {
		stat->data.report_fail_count++;
		stat->data.report_fail_from_windowstart++;
	} else {
		stat->data.report_suc_count++;
		stat->data.report_suc_from_windowstart++;
	}

	timecost = ktime_to_us(ktime_get()) - walltime;
	stat->data.total_runtime += timecost;
	stat->data.runtime_from_windowstart += timecost;
	spin_unlock_irqrestore(&stat->lock, flags);

	return ret;
}

int cfb_report(int target_uid, const char *reason)
{
	int ret = RET_OK;
	struct priv_data data;

	printk(KERN_INFO "cfb_report: uid %d frozen, reason: %s\n", target_uid, reason);
	memset(&data, 0, sizeof(struct priv_data));
	data.target_uid = target_uid;
	ret = mod_sendmsg(MOD_CFB, &data);

	return ret;
}

static void recv_handler(struct sk_buff *skb)
{
	struct kfreecess_msg_data msg;
	struct freecess_peer peer;
	struct nlmsghdr *nlh;
	unsigned long flags;
	u32 version;

	if (!skb || NETLINK_CREDS(skb)->uid.val != 1000 ||
	    skb_headlen(skb) < NLMSG_HDRLEN)
		return;

	nlh = nlmsg_hdr(skb);
	if (!nlmsg_ok(nlh, skb_headlen(skb)) ||
	    freecess_decode(nlh, &msg, &version))
		return;

	/*
	 * The framework writes myPid(), which can differ from the autobound
	 * netlink port. Never use the payload to select a reply socket.
	 */
	peer.portid = NETLINK_CB(skb).portid;
	peer.version = version;
	if (!peer.portid || (msg.src_portid != NETLINK_CREDS(skb)->pid &&
			     msg.src_portid != peer.portid))
		return;

	if (msg.type == LOOPBACK_MSG) {
		spin_lock_irqsave(&peer_lock, flags);
		peers[msg.mod] = peer;
		spin_unlock_irqrestore(&peer_lock, flags);
		freecess_sendmsg(peer, LOOPBACK_MSG, msg.mod, NULL);
	} else if (mod_recv_handler[msg.mod]) {
		mod_recv_handler[msg.mod](&msg, sizeof(msg));
	}
}

/*proc and sysctl interface*/
static int freecess_window_stat_show(struct seq_file *m, void *v)
{
	int i;
	unsigned long flags;
	struct report_stat_s *stat;
	struct freecess_info_s tmp_freecess_info;
	struct report_stat_s total_stat;

	memset(&tmp_freecess_info, 0, sizeof(struct freecess_info_s));
	memset(&total_stat, 0, sizeof(struct report_stat_s));
	for(i = 1; i < MOD_END; i++) {
		stat = &freecess_info.mod_reportstat[i];
		spin_lock_irqsave(&stat->lock, flags);
		tmp_freecess_info.mod_reportstat[i].data = stat->data;
		spin_unlock_irqrestore(&stat->lock, flags);
		strlcpy(tmp_freecess_info.mod_reportstat[i].name, stat->name, 32);
	}

	seq_printf(m, "freecess window stat show\n");
	seq_printf(m, "-----------------------------\n\n");
	for(i = 1; i < MOD_END; i++) {
		stat = &tmp_freecess_info.mod_reportstat[i];
		total_stat.data.report_suc_from_windowstart  += stat->data.report_suc_from_windowstart;
		total_stat.data.report_fail_from_windowstart += stat->data.report_fail_from_windowstart;
		total_stat.data.runtime_from_windowstart     += stat->data.runtime_from_windowstart;

		seq_printf(m, "mod name: %s mod number %d:\n", stat->name, i);
		seq_printf(m, "suc_count: %llu\n", stat->data.report_suc_from_windowstart);
		seq_printf(m, "fail_count: %llu\n", stat->data.report_fail_from_windowstart);
		seq_printf(m, "total_runtime: %llu us\n\n", stat->data.runtime_from_windowstart);

	}

	stat = &total_stat;
	seq_printf(m, "info of all mod\n");
	seq_printf(m, "-----------------------------\n");
	seq_printf(m, "suc_count: %llu\n", stat->data.report_suc_from_windowstart);
	seq_printf(m, "fail_count: %llu\n", stat->data.report_fail_from_windowstart);
	seq_printf(m, "total_runtime: %llu us\n", stat->data.runtime_from_windowstart);
	return 0;
}

static int freecess_window_stat_open(struct inode *inode, struct file *file)
{
	 return single_open(file, freecess_window_stat_show, NULL);
}

static void reset_window(void)
{
	int i;
	unsigned long flags;
	struct report_stat_s *stat;

	for(i = 1; i < MOD_END; i++) {
		stat = &freecess_info.mod_reportstat[i];
		spin_lock_irqsave(&stat->lock, flags);
		stat->data.report_suc_from_windowstart = 0;
		stat->data.report_fail_from_windowstart = 0;
		stat->data.runtime_from_windowstart = 0;
		spin_unlock_irqrestore(&stat->lock, flags);
	}
}

static ssize_t freecess_window_stat_write(struct file *filp, const char __user *buf, size_t count, loff_t *f_ops)
{
	unsigned char tmp = 0;
	int value = 0;

	get_user(tmp, buf);
	value = simple_strtol(&tmp, NULL, 10);
	printk(KERN_WARNING "input value number: %d, if value == 1: window will reset ....\n", value);
	if (value == 1)
		reset_window();

	printk(KERN_WARNING "window reset now\n");
	return count;

}

static const struct file_operations window_stat_proc_fops = {
	.open   = freecess_window_stat_open,
	.read   = seq_read,
	.write   = freecess_window_stat_write,
	.llseek   = seq_lseek,
	.release   = single_release,
	.owner   = THIS_MODULE,
};

static int pkg_stat_open(struct inode *inode, struct file *file)
{
	 return single_open(file, pkg_stat_show, NULL);
}

static const struct file_operations pkg_stat_proc_fops = {
	.open     = pkg_stat_open,
	.read     = seq_read,
	.llseek   = seq_lseek,
	.release  = single_release,
};

static int freecess_modstat_show(struct seq_file *m, void *v)
{
	int i;
	unsigned long flags;
	struct report_stat_s *stat;
	static struct freecess_info_s tmp_freecess_info;
	struct report_stat_s total_stat;

	memset(&tmp_freecess_info, 0, sizeof(struct freecess_info_s));
	memset(&total_stat, 0, sizeof(struct report_stat_s));
	for(i = 1; i < MOD_END; i++) {
		stat = &freecess_info.mod_reportstat[i];
		spin_lock_irqsave(&stat->lock, flags);
		tmp_freecess_info.mod_reportstat[i].data = stat->data;
		spin_unlock_irqrestore(&stat->lock, flags);
		strlcpy(tmp_freecess_info.mod_reportstat[i].name, stat->name, 32);
	}

	seq_printf(m, "freecess mod stat show\n");
	seq_printf(m, "-----------------------------\n\n");
	for(i = 1; i < MOD_END; i++) {
		stat = &tmp_freecess_info.mod_reportstat[i];
		total_stat.data.report_suc_count    += stat->data.report_suc_count;
		total_stat.data.report_fail_count   += stat->data.report_fail_count;
		total_stat.data.total_runtime       += stat->data.total_runtime;

		seq_printf(m, "mod name: %s mod number %d:\n", stat->name, i);
		seq_printf(m, "suc_count: %llu\n", stat->data.report_suc_count);
		seq_printf(m, "fail_count: %llu\n", stat->data.report_fail_count);
		seq_printf(m, "total_runtime: %llu us\n\n", stat->data.total_runtime);
	}

	stat = &total_stat;
	seq_printf(m, "info of all mod:\n");
	seq_printf(m, "suc_count: %llu\n", stat->data.report_suc_count);
	seq_printf(m, "fail_count: %llu\n", stat->data.report_fail_count);
	seq_printf(m, "total_runtime: %llu us\n", stat->data.total_runtime);
	return 0;
}

static int freecess_mod_stat_open(struct inode *inode, struct file *file)
{
	 return single_open(file, freecess_modstat_show, NULL);
}

static const struct file_operations mod_stat_proc_fops = {
	.open     = freecess_mod_stat_open,
	.read     = seq_read,
	.llseek   = seq_lseek,
	.release  = single_release,
};

static void freecess_runinfo_init(struct freecess_info_s *f)
{
	int i;
	struct report_stat_s *stat;

	for(i = 1; i < MOD_END; i++) {
		stat = &f->mod_reportstat[i];
		spin_lock_init(&stat->lock);
		stat->data.report_suc_count = 0;
		stat->data.report_fail_count = 0;
		stat->data.total_runtime = 0;
		stat->data.report_suc_from_windowstart = 0;
		stat->data.report_fail_from_windowstart = 0;
		stat->data.runtime_from_windowstart = 0;
		strlcpy(f->mod_reportstat[i].name, mod_name[i], 32);
	}

}

int register_kfreecess_hook(int mod, freecess_hook hook)
{

	if (!check_mod_type(mod)) {
		pr_err("%s: mod type is invalid! %d\n", __func__, mod);
		return RET_ERR;
	}

	if (hook)
		mod_recv_handler[mod] = hook;
	return RET_OK;
}

int unregister_kfreecess_hook(int mod)
{
	if (!check_mod_type(mod)) {
		pr_err("%s: mod type is invalid! %d\n", __func__, mod);
		return RET_ERR;
	}
	mod_recv_handler[mod] = NULL;
	return RET_OK;
}

static int __init kfreecess_init(void)
{
	int ret;
	struct proc_dir_entry *freecess_modstat_entry = NULL;
	struct proc_dir_entry *freecess_window_stat_entry = NULL;
	struct proc_dir_entry *pkg_modstat_entry = NULL;

	struct netlink_kernel_cfg cfg = {
		.input = recv_handler,
	};

	ret = netlink_register_notifier(&freecess_notifier);
	if (ret)
		return ret;

	kfreecess_mod_sock = netlink_kernel_create(&init_net, NETLINK_KFREECESS, &cfg);
	if (!kfreecess_mod_sock) {
		pr_err("%s: create kfreecess_mod_sock socket error!\n", __func__);
		netlink_unregister_notifier(&freecess_notifier);
		return -ENOMEM;
	}

	freecess_rootdir = proc_mkdir("freecess", NULL);
	if (!freecess_rootdir)
		pr_err("create /proc/freecess failed\n");
	else {
		freecess_window_stat_entry = proc_create("windowstat", 0644, freecess_rootdir, &window_stat_proc_fops);
		if (!freecess_window_stat_entry) {
			pr_err("create /proc/freecess/windowstat failed, remove /proc/freecess dir\n");
			remove_proc_entry("freecess", NULL);
			freecess_rootdir = NULL;
		} else {
			freecess_modstat_entry = proc_create("modstat", 0, freecess_rootdir, &mod_stat_proc_fops);
			if (!freecess_modstat_entry) {
				pr_err("create /proc/freecess/modstat failed, remove /proc/freecess	dir\n");
				remove_proc_entry("freecess/windowstat", NULL);
				remove_proc_entry("freecess", NULL);
				freecess_rootdir = NULL;
			} else {
				pkg_modstat_entry = proc_create("pkgstat", 0, freecess_rootdir, &pkg_stat_proc_fops);
				if (!pkg_modstat_entry) {
					pr_err("create /proc/freecess/pkgstat failed, remove /proc/freecess	dir\n");
					remove_proc_entry("freecess/windowstat", NULL);
					remove_proc_entry("freecess/modstat", NULL);
					remove_proc_entry("freecess", NULL);
					freecess_rootdir = NULL;
				}
			}
		}
	}

	freecess_runinfo_init(&freecess_info);
	atomic_set(&kfreecess_init_suc, 1);
	return RET_OK;
}

static void __exit kfreecess_exit(void)
{
	atomic_set(&kfreecess_init_suc, 0);
	if (kfreecess_mod_sock)
		netlink_kernel_release(kfreecess_mod_sock);
	netlink_unregister_notifier(&freecess_notifier);

	if (freecess_rootdir) {
		remove_proc_entry("windowstat", freecess_rootdir);
		remove_proc_entry("modstat", freecess_rootdir);
		remove_proc_entry("pkgstat", freecess_rootdir);
		remove_proc_entry("freecess", NULL);
	}
}

module_init(kfreecess_init);
module_exit(kfreecess_exit);

MODULE_LICENSE("GPL");
