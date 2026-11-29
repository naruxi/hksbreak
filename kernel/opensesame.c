// SPDX-License-Identifier: GPL-2.0
/*
 * hksbreak v6 - 捕获明文镜像 + 揭示模块加载的真实返回值
 *
 * v5 已成功截获 DAS 的驱动镜像 (122112 字节, name=hack)。
 * 但用 ev 装载时报 init_module rc=0, 模块却不在 /proc/modules 里 ——
 * 说明 hks-dfd 的返回钩子(rh_load_module)把返回值改写了, 真实错误被吞。
 *
 * v6 在整条链路上挂返回钩子, 把每层的真实返回值打出来:
 *   init_module/finit_module syscall -> load_module -> do_init_module
 * (kretprobe 返回处理器按注册逆序执行, 我们比 hks-dfd 晚注册 -> 先跑,
 *  因此拿到的是被改写之前的原始返回值)
 *
 * /proc/opensesame_cap 仍然输出最近一次 load_module 的明文镜像。
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/atomic.h>

#define CAP_MAX		(16u << 20)
#define OFF_HDR		0x10
#define OFF_LEN		0x18

static void *cap_buf;
static unsigned long cap_len;
static int cap_pid;
static char cap_comm[TASK_COMM_LEN];
static atomic_t cap_busy = ATOMIC_INIT(0);
static struct proc_dir_entry *cap_pde;

static int elf_magic_ok(const void *p)
{
	u8 m[4];

	if (copy_from_kernel_nofault(m, p, 4))
		return 0;
	return m[0] == 0x7f && m[1] == 'E' && m[2] == 'L' && m[3] == 'F';
}

static int cap_pre(struct kprobe *p, struct pt_regs *regs)
{
	void *info = (void *)regs->regs[0];
	void *hdr = NULL;
	unsigned long len = 0;

	if (!cap_buf || !info)
		return 0;
	if (copy_from_kernel_nofault(&hdr, (char *)info + OFF_HDR, sizeof(hdr)))
		return 0;
	if (copy_from_kernel_nofault(&len, (char *)info + OFF_LEN, sizeof(len)))
		return 0;
	if (!hdr || len < 4096 || len > CAP_MAX)
		return 0;
	if ((unsigned long)hdr < 0xffff000000000000UL)
		return 0;
	if (!elf_magic_ok(hdr))
		return 0;
	if (atomic_cmpxchg(&cap_busy, 0, 1) != 0)
		return 0;

	memcpy(cap_buf, hdr, len);
	cap_len = len;
	cap_pid = current->pid;
	memcpy(cap_comm, current->comm, TASK_COMM_LEN);
	cap_comm[TASK_COMM_LEN - 1] = '\0';

	pr_info("captured %lu bytes pid=%d comm=%s\n", len, cap_pid, cap_comm);
	atomic_set(&cap_busy, 0);
	return 0;
}

static struct kprobe cap_kp = {
	.symbol_name = "load_module",
	.pre_handler = cap_pre,
};

/* ── 返回值探针 ── */
static int ret_log_load_module(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	pr_info("RET load_module = %ld\n", (long)regs->regs[0]);
	return 0;
}

static int ret_log_do_init(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	pr_info("RET do_init_module = %ld\n", (long)regs->regs[0]);
	return 0;
}

static int ret_log_sys_init(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	pr_info("RET __arm64_sys_init_module = %ld\n", (long)regs->regs[0]);
	return 0;
}

static int ret_log_sys_finit(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	pr_info("RET __arm64_sys_finit_module = %ld\n", (long)regs->regs[0]);
	return 0;
}

static struct kretprobe rps[] = {
	{ .kp = { .symbol_name = "load_module" },              .handler = ret_log_load_module, .maxactive = 8 },
	{ .kp = { .symbol_name = "do_init_module" },           .handler = ret_log_do_init,     .maxactive = 8 },
	{ .kp = { .symbol_name = "__arm64_sys_init_module" },  .handler = ret_log_sys_init,    .maxactive = 8 },
	{ .kp = { .symbol_name = "__arm64_sys_finit_module" }, .handler = ret_log_sys_finit,   .maxactive = 8 },
};

static bool reg_rps[ARRAY_SIZE(rps)];

static ssize_t cap_read(struct file *f, char __user *ubuf, size_t n, loff_t *ppos)
{
	if (!cap_len)
		return 0;
	return simple_read_from_buffer(ubuf, n, ppos, cap_buf, cap_len);
}

static const struct proc_ops cap_pops = {
	.proc_read = cap_read,
};

static int __init hb_init(void)
{
	int i, ret;

	cap_buf = vmalloc(CAP_MAX);
	if (!cap_buf)
		return -ENOMEM;

	cap_pde = proc_create("opensesame_cap", 0400, NULL, &cap_pops);
	if (!cap_pde) {
		vfree(cap_buf);
		return -ENOMEM;
	}

	ret = register_kprobe(&cap_kp);
	if (ret) {
		pr_err("load_module 探针注册失败 (%d)\n", ret);
		proc_remove(cap_pde);
		vfree(cap_buf);
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(rps); i++) {
		ret = register_kretprobe(&rps[i]);
		if (ret)
			pr_err("%s 返回探针注册失败 (%d)\n", rps[i].kp.symbol_name, ret);
		else
			reg_rps[i] = true;
	}

	pr_info("hksbreak v6 已加载, 探针 load=%d doinit=%d sys=%d/%d\n",
		reg_rps[0], reg_rps[1], reg_rps[2], reg_rps[3]);
	return 0;
}

static void __exit hb_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rps); i++)
		if (reg_rps[i])
			unregister_kretprobe(&rps[i]);
	unregister_kprobe(&cap_kp);
	proc_remove(cap_pde);
	vfree(cap_buf);
	cap_buf = NULL;
	pr_info("hksbreak v6 已卸载\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("capture module image + reveal real load return codes (v6)");
