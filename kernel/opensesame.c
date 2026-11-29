// SPDX-License-Identifier: GPL-2.0
/*
 * hksbreak v7 - 从内核侧写 hks-dfd 白名单 (khs_num / write_hash)
 *
 * 背景: 用户态 root 写这俩节点一律 EINVAL, 而 ev 能写成功 —— 它是伪造
 * cred 在内核工作线程里写的。我们的模块本来就在内核里, 直接在工作队列
 * 上下文里 filp_open + kernel_write, 应该能过同样的检查。
 *
 * 用法:
 *   echo ffe8747e9392d031 > /proc/opensesame_wl    # 16 位 hex = sha256[0:8]
 *   dmesg | grep opensesame
 *
 * 同时保留镜像捕获 (/proc/opensesame_cap), 便于重跑 DAS 后再取一次。
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>

#define CAP_MAX		(16u << 20)
#define OFF_HDR		0x10
#define OFF_LEN		0x18

#define BSP_DIR		"/sys/kernel/bsp_security/"
#define NODE_NUM	BSP_DIR "khs_num"
#define NODE_HASH	BSP_DIR "write_hash"

/* ── 镜像捕获 ── */
static void *cap_buf;
static unsigned long cap_len;
static atomic_t cap_busy = ATOMIC_INIT(0);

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
	pr_info("captured %lu bytes pid=%d comm=%s\n", len, current->pid, current->comm);
	atomic_set(&cap_busy, 0);
	return 0;
}

static struct kprobe cap_kp = {
	.symbol_name = "load_module",
	.pre_handler = cap_pre,
};

/* ── 白名单写入 ── */
static u8 wl_hash[8];
static bool wl_ready;
static struct work_struct wl_work;

static int kwrite_node(const char *path, const void *buf, size_t len)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	int err = 0;

	f = filp_open(path, O_WRONLY, 0);
	if (IS_ERR(f)) {
		err = PTR_ERR(f);
		pr_err("%s open 失败 %d\n", path, err);
		return err;
	}
	n = kernel_write(f, buf, len, &pos);
	if (n < 0) {
		err = (int)n;
		pr_err("%s write 失败 %d\n", path, err);
	} else {
		pr_info("%s <= %zu bytes write=%zd\n", path, len, n);
	}
	filp_close(f, NULL);
	return err;
}

static void wl_wq(struct work_struct *w)
{
	int r1, r2;

	if (!wl_ready) {
		pr_info("白名单哈希未设置\n");
		return;
	}
	pr_info("EUID=%d uid=%d comm=%s, 开始写白名单\n",
		from_kuid(&init_user_ns, current_euid()),
		from_kuid(&init_user_ns, current_uid()), current->comm);

	r1 = kwrite_node(NODE_NUM, "1\n", 2);
	r2 = kwrite_node(NODE_HASH, wl_hash, 8);

	pr_info("白名单写入结束: khs_num=%d write_hash=%d\n", r1, r2);
}

static ssize_t wl_write(struct file *f, const char __user *ubuf, size_t n, loff_t *ppos)
{
	char tmp[64];
	int i;
	unsigned int v;

	if (n == 0 || n >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, ubuf, n))
		return -EFAULT;
	tmp[n] = '\0';

	if (n < 16)
		return -EINVAL;
	for (i = 0; i < 8; i++) {
		char hi[2] = { tmp[i * 2], tmp[i * 2 + 1] };
		if (sscanf(hi, "%2x", &v) != 1)
			return -EINVAL;
		wl_hash[i] = (u8)v;
		pr_info("hash[%d]=%02x\n", i, wl_hash[i]);
	}
	wl_ready = true;
	schedule_work(&wl_work);
	return n;
}

static const struct proc_ops wl_pops = {
	.proc_write = wl_write,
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

static struct proc_dir_entry *cap_pde, *wl_pde;

static int __init hb_init(void)
{
	int ret;

	cap_buf = vmalloc(CAP_MAX);
	if (!cap_buf)
		return -ENOMEM;

	INIT_WORK(&wl_work, wl_wq);

	cap_pde = proc_create("opensesame_cap", 0400, NULL, &cap_pops);
	wl_pde = proc_create("opensesame_wl", 0200, NULL, &wl_pops);
	if (!cap_pde || !wl_pde) {
		vfree(cap_buf);
		return -ENOMEM;
	}

	ret = register_kprobe(&cap_kp);
	if (ret) {
		pr_err("load_module 探针注册失败 (%d)\n", ret);
		proc_remove(cap_pde);
		proc_remove(wl_pde);
		vfree(cap_buf);
		return ret;
	}

	pr_info("hksbreak v7 已加载, 写入接口 /proc/opensesame_wl\n");
	return 0;
}

static void __exit hb_exit(void)
{
	cancel_work_sync(&wl_work);
	unregister_kprobe(&cap_kp);
	proc_remove(cap_pde);
	proc_remove(wl_pde);
	vfree(cap_buf);
	cap_buf = NULL;
	pr_info("hksbreak v7 已卸载\n");
}

module_init(hb_init);
module_exit(hb_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kernel-side hks-dfd whitelist writer (v7)");
