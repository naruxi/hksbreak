// SPDX-License-Identifier: GPL-2.0
/*
 * hksbreak v3 - 基于反汇编, hook hks-dfd 哈希校验函数 cal_info
 *
 * 反汇编发现 (register_kprobe 泄漏地址 + capstone):
 *   cal_info(): 默认 mov w0,#-0x16 (EINVAL) 表示校验失败, 成功返回 0。
 *     逻辑: ldr x8,[x0,#0x10]; bl cal_dg; csel w0,wzr,w8,eq -> 成功 0 / 失败 -22
 *   这是"模块哈希是否在白名单 kh_arr"的判定核心。
 *   lm_allow 只是白名单链表辅助函数, 不走判定路径 (所以之前 hook 它无效)。
 *
 * 策略: 让 cal_info 恒返回 0 (哈希校验永远"通过"), 使任意 ko 都被视作已登记。
 *
 * 开关 (sysfs, 默认全 0):
 *   calinfo -> cal_info  ret=0 (成功)
 *   caldg   -> cal_dg    ret=0 (哈希计算成功)
 *   fids    -> check_fids ret=0
 *   pds     -> check_pds  ret=0
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/moduleparam.h>

enum {
	IDX_CALINFO = 0,
	IDX_CALDG,
	IDX_FIDS,
	IDX_PDS,
	N_FEAT,
};

static bool feat_enabled[N_FEAT];
static bool feat_registered[N_FEAT];
static bool hb_initialized;
static DEFINE_MUTEX(hb_lock);

static const char *feat_name[N_FEAT] = {
	[IDX_CALINFO] = "calinfo(cal_info)",
	[IDX_CALDG]   = "caldg(cal_dg)",
	[IDX_FIDS]    = "fids(check_fids)",
	[IDX_PDS]     = "pds(check_pds)",
};

/* cal_info 成功=0; 其它校验函数也按 0=成功处理 */
static int hb_ret_zero(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	regs->regs[0] = 0;
	return 0;
}

static struct kretprobe hb_rp[N_FEAT] = {
	[IDX_CALINFO] = { .kp = { .symbol_name = "cal_info" },   .handler = hb_ret_zero, .maxactive = 8 },
	[IDX_CALDG]   = { .kp = { .symbol_name = "cal_dg" },     .handler = hb_ret_zero, .maxactive = 8 },
	[IDX_FIDS]    = { .kp = { .symbol_name = "check_fids" }, .handler = hb_ret_zero, .maxactive = 8 },
	[IDX_PDS]     = { .kp = { .symbol_name = "check_pds" },  .handler = hb_ret_zero, .maxactive = 8 },
};

static int hb_apply(int idx, bool enable)
{
	int ret;

	if (enable) {
		if (feat_registered[idx])
			return 0;
		ret = register_kretprobe(&hb_rp[idx]);
		if (ret) {
			pr_err("%s 注册失败 (%d)\n", feat_name[idx], ret);
			return ret;
		}
		feat_registered[idx] = true;
		pr_info("%s 已 hook (ret=0)\n", feat_name[idx]);
		return 0;
	}

	if (feat_registered[idx]) {
		unregister_kretprobe(&hb_rp[idx]);
		feat_registered[idx] = false;
		pr_info("%s 已关闭\n", feat_name[idx]);
	}
	return 0;
}

static int hb_set(const char *val, const struct kernel_param *kp)
{
	int idx, i;
	bool want;
	int ret;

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

module_param_cb(calinfo, &hb_bool_ops, &feat_enabled[IDX_CALINFO], 0644);
module_param_cb(caldg,   &hb_bool_ops, &feat_enabled[IDX_CALDG],   0644);
module_param_cb(fids,    &hb_bool_ops, &feat_enabled[IDX_FIDS],    0644);
module_param_cb(pds,     &hb_bool_ops, &feat_enabled[IDX_PDS],     0644);

static int __init hb_init(void)
{
	int ret, i;

	if (!IS_ENABLED(CONFIG_ARM64)) {
		pr_err("仅 arm64\n");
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
	pr_info("hksbreak v3 已加载: calinfo=%d caldg=%d fids=%d pds=%d\n",
		feat_enabled[IDX_CALINFO], feat_enabled[IDX_CALDG],
		feat_enabled[IDX_FIDS], feat_enabled[IDX_PDS]);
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
	pr_info("hksbreak v3 已卸载\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("hks-dfd cal_info hash-check neutralizer (v3)");
