// SPDX-License-Identifier: GPL-2.0
/*
 * hksbreak v4 - 直击 hks-dfd 第二层: 模块通知链
 *
 * ── 结论来源 (v3 实测) ────────────────────────────────────────────
 *   v3 hook cal_info -> 0 之后, DAS 加载依然 errno=1 EPERM, 且日志出现
 *     hks-dfd: kh_in_ret=0, 162          <- 第一层(kprobe)已放行
 *     hks-dfd: phlm num--=1011,28946,das驱动加载  <- 第二层通知链被调用
 *   而 kernel/module/main.c 里 load_module() 对通知链返回值只做一个处理:
 *     if (ret != NOTIFY_OK) ret = -EPERM;
 *   所以 errno=1 的唯一来源就是这条通知链, 与 cal_info / 哈希校验无关。
 *
 * ── 策略 ──────────────────────────────────────────────────────────
 *   只在 load_module() 执行期间, 把 notifier_call_chain 的返回值
 *   强制改成 NOTIFY_OK(1)。不在模块加载时完全不干预, 因此对
 *   netdev/cpu/reboot 等其它通知链零影响。
 *
 * ── 开关 (sysfs, 默认) ────────────────────────────────────────────
 *   nbforce = Y   load_module 期间强制通知链返回 NOTIFY_OK
 *   dbg     = Y   打印命中的链地址 / 被拦截的原始返回值
 *   calinfo = N   (v3 遗留, 已验证无效)
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/moduleparam.h>
#include <linux/sched.h>
#include <linux/sched/task.h>

enum {
	IDX_NBFORCE = 0,
	IDX_DBG,
	IDX_CALINFO,
	N_FEAT,
};

static bool feat_enabled[N_FEAT] = {
	[IDX_NBFORCE] = true,
	[IDX_DBG]     = true,
	[IDX_CALINFO] = false,
};

static bool hb_initialized;
static DEFINE_MUTEX(hb_lock);

/* ── load_module 期间的“门”, 只有门内才动通知链返回值 ── */
static atomic_t g_in_load = ATOMIC_INIT(0);
static pid_t g_loader_pid;

/* ── 通知链 kretprobe 共用上下文 ── */
#define NB_CTX_MAGIC 0x4e424652u
struct nb_ctx {
	u32 magic;
	u32 hit;
	unsigned long nh;
	long orig;
	const char *name;
};

static int lm_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	atomic_set(&g_in_load, 1);
	g_loader_pid = current->pid;
	return 0;
}

static int lm_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	long ret = regs->regs[0];

	atomic_set(&g_in_load, 0);
	if (feat_enabled[IDX_DBG])
		pr_info("load_module() 返回 %ld\n", ret);
	return 0;
}

static struct kretprobe rp_load_module = {
	.kp = { .symbol_name = "load_module" },
	.entry_handler = lm_entry,
	.handler = lm_ret,
	.maxactive = 8,
};

static int nb_entry_common(struct kretprobe_instance *ri, struct pt_regs *regs,
			   const char *name)
{
	struct nb_ctx *c = (struct nb_ctx *)ri->data;

	c->magic = NB_CTX_MAGIC;
	c->hit = 0;
	c->nh = 0;
	c->orig = 0;
	c->name = name;

	if (!atomic_read(&g_in_load))
		return 0;
	if (current->pid != g_loader_pid)
		return 0;

	c->hit = 1;
	c->nh = regs->regs[0];
	if (feat_enabled[IDX_DBG])
		pr_info("%s 命中: nh=%px (模块加载中)\n", name, (void *)c->nh);
	return 0;
}

static int nb_b_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return nb_entry_common(ri, regs, "blocking_notifier_call_chain");
}

static int nb_a_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return nb_entry_common(ri, regs, "atomic_notifier_call_chain");
}

static int nb_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct nb_ctx *c = (struct nb_ctx *)ri->data;

	if (c->magic != NB_CTX_MAGIC || !c->hit)
		return 0;

	c->orig = (long)regs->regs[0];
	if (!feat_enabled[IDX_NBFORCE])
		return 0;

	if (c->orig != 0 && c->orig != 1) {
		regs->regs[0] = 1;	/* NOTIFY_OK */
		pr_info("%s 返回 %ld -> 强制 NOTIFY_OK\n", c->name, c->orig);
	}
	return 0;
}

#define NB_RP_INIT(nm, ef) {			\
	.kp = { .symbol_name = nm },		\
	.entry_handler = ef,			\
	.handler = nb_ret,			\
	.data_size = sizeof(struct nb_ctx),	\
	.maxactive = 64,			\
}

static struct kretprobe rp_nb[] = {
	NB_RP_INIT("blocking_notifier_call_chain", nb_b_entry),
	NB_RP_INIT("atomic_notifier_call_chain",   nb_a_entry),
};

/* ── v3 遗留: cal_info -> 0 ── */
static int hb_ret_zero(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = 0;
	return 0;
}

static struct kretprobe rp_cal_info = {
	.kp = { .symbol_name = "cal_info" },
	.handler = hb_ret_zero,
	.maxactive = 8,
};

/* ── 注册/卸载 ── */
static bool reg_load, reg_nb[ARRAY_SIZE(rp_nb)], reg_cal;

static void hb_register_all(void)
{
	int i, ret;

	ret = register_kretprobe(&rp_load_module);
	if (ret) {
		pr_err("load_module 注册失败 (%d)\n", ret);
	} else {
		reg_load = true;
		pr_info("load_module 已挂钩\n");
	}

	for (i = 0; i < ARRAY_SIZE(rp_nb); i++) {
		ret = register_kretprobe(&rp_nb[i]);
		if (ret) {
			pr_err("%s 注册失败 (%d)\n", rp_nb[i].kp.symbol_name, ret);
			continue;
		}
		reg_nb[i] = true;
		pr_info("%s 已挂钩\n", rp_nb[i].kp.symbol_name);
	}
}

static void hb_unregister_all(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rp_nb); i++)
		if (reg_nb[i]) {
			unregister_kretprobe(&rp_nb[i]);
			reg_nb[i] = false;
		}
	if (reg_load) {
		unregister_kretprobe(&rp_load_module);
		reg_load = false;
	}
}

static int hb_set(const char *val, const struct kernel_param *kp)
{
	int idx, i, ret = 0;
	bool want;

	for (i = 0; i < N_FEAT; i++)
		if (kp->arg == &feat_enabled[i])
			break;
	if (i >= N_FEAT)
		return -EINVAL;
	idx = i;

	ret = kstrtobool(val, &want);
	if (ret)
		return ret;

	mutex_lock(&hb_lock);
	if (feat_enabled[idx] == want) {
		mutex_unlock(&hb_lock);
		return 0;
	}
	feat_enabled[idx] = want;

	/* calinfo 是独立 hook, 需要即时注册/注销 */
	if (idx == IDX_CALINFO && hb_initialized) {
		if (want) {
			ret = register_kretprobe(&rp_cal_info);
			if (ret) {
				pr_err("cal_info 注册失败 (%d)\n", ret);
				feat_enabled[idx] = false;
			} else {
				reg_cal = true;
				pr_info("cal_info 已挂钩 (ret=0)\n");
			}
		} else if (reg_cal) {
			unregister_kretprobe(&rp_cal_info);
			reg_cal = false;
			pr_info("cal_info 已关闭\n");
		}
	}
	mutex_unlock(&hb_lock);
	return ret;
}

static const struct kernel_param_ops hb_bool_ops = {
	.set = hb_set,
	.get = param_get_bool,
};

module_param_cb(nbforce, &hb_bool_ops, &feat_enabled[IDX_NBFORCE], 0644);
module_param_cb(dbg,     &hb_bool_ops, &feat_enabled[IDX_DBG],     0644);
module_param_cb(calinfo, &hb_bool_ops, &feat_enabled[IDX_CALINFO], 0644);

static int __init hb_init(void)
{
	mutex_lock(&hb_lock);
	hb_register_all();
	if (feat_enabled[IDX_CALINFO]) {
		if (register_kretprobe(&rp_cal_info) == 0)
			reg_cal = true;
	}
	hb_initialized = true;
	mutex_unlock(&hb_lock);

	pr_info("hksbreak v4 已加载: nbforce=%d dbg=%d (load_module=%d, nb=%d/%d)\n",
		feat_enabled[IDX_NBFORCE], feat_enabled[IDX_DBG],
		reg_load, reg_nb[0], reg_nb[1]);
	return 0;
}

static void __exit hb_exit(void)
{
	mutex_lock(&hb_lock);
	hb_initialized = false;
	if (reg_cal) {
		unregister_kretprobe(&rp_cal_info);
		reg_cal = false;
	}
	hb_unregister_all();
	mutex_unlock(&hb_lock);
	pr_info("hksbreak v4 已卸载\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("hks-dfd layer2 module-notifier neutralizer (v4)");
