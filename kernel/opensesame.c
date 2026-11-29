// SPDX-License-Identifier: GPL-2.0
/*
 * hksbreak v5 - 捕获 DAS 解密后的明文 ko
 *
 * ── 为什么这样做 ───────────────────────────────────────────────
 *   ev 实测证明 hks-dfd 的放行开关就是 kh_in_ret:
 *     白名单内 -> kh_in_ret=1 -> 加载成功
 *     白名单外 -> kh_in_ret=0 -> EPERM
 *   而白名单的输入只有一样东西: 模块镜像的 sha256[0:8]。
 *   所以只要能拿到 DAS 那份 ko 的明文, 就能自己加白名单。
 *
 *   用户态抢不到 (secretmem 按页解密, 200ms 窗口), 但内核里一定拿得到:
 *   load_module(struct load_info *info, ...) 入口处 info->hdr 就是
 *   已经过完 usercopy 的完整镜像, 且此时 vermagic 已由 DAS 改好。
 *   → 在 kprobe pre_handler 里 memcpy 到预分配的 vmalloc 缓冲,
 *     用户态再从 /proc/opensesame_cap 读出来。
 *
 * ── 用法 ──────────────────────────────────────────────────────
 *   cat /proc/opensesame_cap > /data/local/tmp/captured.ko
 *   dmesg | grep opensesame   # 确认 captured N bytes pid=... comm=...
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

#define CAP_MAX		(16u << 20)	/* 16MB 上限, 一般 ko 只有几百 KB */
#define OFF_HDR		0x10		/* struct load_info: Elf_Ehdr *hdr */
#define OFF_LEN		0x18		/* struct load_info: unsigned long len */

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
	/* 双重校验: hdr 必须是内核地址且是 ELF 头, 防止 struct 布局变化读飞 */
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
	int ret;

	cap_buf = vmalloc(CAP_MAX);
	if (!cap_buf) {
		pr_err("vmalloc %u 失败\n", CAP_MAX);
		return -ENOMEM;
	}

	cap_pde = proc_create("opensesame_cap", 0400, NULL, &cap_pops);
	if (!cap_pde) {
		pr_err("proc_create 失败\n");
		vfree(cap_buf);
		cap_buf = NULL;
		return -ENOMEM;
	}

	ret = register_kprobe(&cap_kp);
	if (ret) {
		pr_err("load_module 注册失败 (%d)\n", ret);
		proc_remove(cap_pde);
		vfree(cap_buf);
		cap_buf = NULL;
		return ret;
	}

	pr_info("hksbreak v5 已加载, 缓冲 %u bytes, 等 load_module 触发\n", CAP_MAX);
	return 0;
}

static void __exit hb_exit(void)
{
	unregister_kprobe(&cap_kp);
	proc_remove(cap_pde);
	vfree(cap_buf);
	cap_buf = NULL;
	pr_info("hksbreak v5 已卸载\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("capture plaintext module image at load_module() (v5)");
