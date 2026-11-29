// SPDX-License-Identifier: GPL-2.0
/*
 * hksdump - 用 kprobe 泄漏 hks-dfd 判定链符号的真实地址 + dump 机器码
 *
 * 原理: register_kprobe() 成功后, kp.addr 就是该符号的真实内核地址
 * (即使 /proc/kallsyms 因 kptr_restrict=2 显示为 0)。借此在 dmesg 打印
 * 各判定函数的地址和前 N 字节机器码, 供离线反汇编分析真正的判定逻辑。
 * 纯只读, 不改任何返回值, 加载即 dump, 不做 hook。
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/uaccess.h>
#include <linux/kallsyms.h>

static const char *targets[] = {
	"ph_load_module",
	"lm_entry_handler",
	"rh_load_module",
	"_kr_sv_set",
	"_kr_sv_get",
	"lm_allow",
	"lm_consume",
	"do_block",
	"check_canary",
	"check_pds",
	"check_fids",
	"cal_info",
	"cal_dg",
	"alreadyin",
};

static struct kprobe kps[ARRAY_SIZE(targets)];

static void dump_code(const char *name, unsigned long addr)
{
	u8 buf[256];
	int i, n = 256;
	int got;

	if (!addr) {
		pr_info("[dump] %-20s addr=NULL\n", name);
		return;
	}
	got = copy_from_kernel_nofault(buf, (void __force *)addr, n);
	if (got) {
		pr_info("[dump] %-20s addr=%px read_fail=%d\n", name, (void *)addr, got);
		return;
	}
	pr_info("[dump] %-20s addr=%px\n", name, (void *)addr);
	for (i = 0; i < n; i += 16) {
		pr_info("[code] %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
			buf[i], buf[i+1], buf[i+2], buf[i+3],
			buf[i+4], buf[i+5], buf[i+6], buf[i+7],
			buf[i+8], buf[i+9], buf[i+10], buf[i+11],
			buf[i+12], buf[i+13], buf[i+14], buf[i+15]);
	}
}

static int __init hd_init(void)
{
	int i, ret;

	pr_info("hksdump 开始, 目标符号 %zu 个\n", ARRAY_SIZE(targets));

	for (i = 0; i < ARRAY_SIZE(targets); i++) {
		kps[i].symbol_name = targets[i];
		ret = register_kprobe(&kps[i]);
		if (ret) {
			pr_info("[dump] %-20s register_fail=%d\n", targets[i], ret);
			continue;
		}
		dump_code(targets[i], (unsigned long)kps[i].addr);
		unregister_kprobe(&kps[i]);
	}

	pr_info("hksdump 完成\n");
	/* 加载后自动卸载, 不留痕迹 */
	return -EINVAL;
}

module_init(hd_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("hks-dfd symbol address + code dumper");
