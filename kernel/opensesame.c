// SPDX-License-Identifier: GPL-2.0
/*
 * hksbreak - 逐点打瘫 hks-dfd 模块加载判定 (kretprobe 方案)
 *
 * 基于 OpenSesame 骨架改造。四个候选判定点各自独立 kretprobe,
 * 可在加载后经 sysfs 单独开关, 便于在设备上逐点/组合定位真正的拦截点。
 *
 *   /sys/module/opensesame/parameters/allow    -> hook lm_allow,              ret = 1
 *   /sys/module/opensesame/parameters/consume  -> hook lm_consume,            ret = 1
 *   /sys/module/opensesame/parameters/nb       -> hook module_notifier_call,  ret = NOTIFY_OK(0)
 *   /sys/module/opensesame/parameters/rh       -> hook rh_load_module,        ret = 1
 *
 * 默认全 0。ev 加载本 ko 时不传参, 加载后按需 echo 1 打开。
 *
 * hks-dfd 是 built-in 模块 ([hooks_defend]), 双层拦截:
 *   1) load_module 上的 kprobe/kretprobe  -> 日志 kh_in_ret=0
 *   2) module_nb 通知链 module_notifier_call -> 日志 phlm num--
 * 本模块用 kretprobe 改写各判定函数返回值使其恒放行。
 *
 * arm64 __kretprobe_trampoline 从 handler 看到的同一份 pt_regs 恢复
 * x0-x30, 因此改写 regs->regs[0] 能让调用方读到放行值。
 *
 * 限制: 仅 arm64 + CONFIG_KPROBES; 目标被内联/地址被占用时注册失败并打印 errno。
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/moduleparam.h>

enum {
	IDX_ALLOW = 0,
	IDX_CONSUME,
	IDX_NB,
	IDX_RH,
	N_FEAT,
};

static bool feat_enabled[N_FEAT];
static bool feat_registered[N_FEAT];
static bool hb_initialized;
static DEFINE_MUTEX(hb_lock);

static const char *feat_name[N_FEAT] = {
	[IDX_ALLOW]   = "allow(lm_allow)",
	[IDX_CONSUME] = "consume(lm_consume)",
	[IDX_NB]      = "nb(module_notifier_call)",
	[IDX_RH]      = "rh(rh_load_module)",
};

/* 四个独立 handler (kretprobe 各自要能看到正确的返回值) */
static int hb_ret_allow(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = 1;
	return 0;
}
static int hb_ret_consume(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = 1;
	return 0;
}
static int hb_ret_nb(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = 0; /* NOTIFY_OK */
	return 0;
}
static int hb_ret_rh(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = 1;
	return 0;
}

static struct kretprobe hb_rp[N_FEAT] = {
	[IDX_ALLOW]   = { .kp = { .symbol_name = "lm_allow" },             .handler = hb_ret_allow,   .maxactive = 8 },
	[IDX_CONSUME] = { .kp = { .symbol_name = "lm_consume" },           .handler = hb_ret_consume, .maxactive = 8 },
	[IDX_NB]      = { .kp = { .symbol_name = "module_notifier_call" }, .handler = hb_ret_nb,      .maxactive = 8 },
	[IDX_RH]      = { .kp = { .symbol_name = "rh_load_module" },       .handler = hb_ret_rh,      .maxactive = 8 },
};

static int hb_apply(int idx, bool enable)
{
	int ret;

	if (enable) {
		if (feat_registered[idx])
			return 0;
		ret = register_kretprobe(&hb_rp[idx]);
		if (ret) {
			pr_err("%s 注册失败 (%d): 符号不存在/已内联/地址被占用\n",
			       feat_name[idx], ret);
			return ret;
		}
		feat_registered[idx] = true;
		pr_info("%s 打瘫已开启\n", feat_name[idx]);
		return 0;
	}

	if (feat_registered[idx]) {
		unregister_kretprobe(&hb_rp[idx]);
		feat_registered[idx] = false;
		pr_info("%s 打瘫已关闭\n", feat_name[idx]);
	}
	return 0;
}

/* kp->arg 必须指向真实的 bool (param_get_bool 会解引用它!), 通过指针比较确定是哪个特征 */
static int hb_set(const char *val, const struct kernel_param *kp)
{
	int idx, i;
	bool want;
	int ret;

	/* 找出 kp->arg 对应 feat_enabled 的哪一项 */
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
	/* init 之前只记录参数, 真正注册在 init 中完成 */
	if (!hb_initialized) {
		feat_enabled[idx] = want;
		mutex_unlock(&hb_lock);
		return 0;
	}
	ret = hb_apply(idx, want);
	if (!ret)
		feat_enabled[idx] = want;
	mutex_unlock(&hb_lock);
	return ret;
}

static const struct kernel_param_ops hb_bool_ops = {
	.set = hb_set,
	.get = param_get_bool,
};

/* 关键: arg 传真实 bool* 地址, 不能传整数! 否则 param_get_bool 解引用非法地址 -> panic */
module_param_cb(allow,   &hb_bool_ops, &feat_enabled[IDX_ALLOW],   0644);
module_param_cb(consume, &hb_bool_ops, &feat_enabled[IDX_CONSUME], 0644);
module_param_cb(nb,      &hb_bool_ops, &feat_enabled[IDX_NB],      0644);
module_param_cb(rh,      &hb_bool_ops, &feat_enabled[IDX_RH],      0644);

static int __init hb_init(void)
{
	int ret, i;

	if (!IS_ENABLED(CONFIG_ARM64)) {
		pr_err("仅支持 arm64\n");
		return -EINVAL;
	}

	mutex_lock(&hb_lock);
	for (i = 0; i < N_FEAT; i++) {
		if (!feat_enabled[i])
			continue;
		ret = hb_apply(i, true);
		if (ret) {
			while (--i >= 0)
				if (feat_registered[i])
					hb_apply(i, false);
			mutex_unlock(&hb_lock);
			return ret;
		}
	}
	hb_initialized = true;
	mutex_unlock(&hb_lock);

	pr_info("hksbreak 已加载: allow=%d consume=%d nb=%d rh=%d\n",
		feat_enabled[IDX_ALLOW], feat_enabled[IDX_CONSUME],
		feat_enabled[IDX_NB], feat_enabled[IDX_RH]);
	pr_info("经 sysfs 动态开关: /sys/module/%s/parameters/{allow,consume,nb,rh}\n",
		KBUILD_MODNAME);
	return 0;
}

static void __exit hb_exit(void)
{
	int i;

	mutex_lock(&hb_lock);
	hb_initialized = false;
	for (i = 0; i < N_FEAT; i++)
		if (feat_registered[i])
			hb_apply(i, false);
	mutex_unlock(&hb_lock);
	pr_info("hksbreak 已卸载, 所有判定恢复原始行为\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("hksbreak");
MODULE_DESCRIPTION("hks-dfd per-point neutralization via kretprobe");
