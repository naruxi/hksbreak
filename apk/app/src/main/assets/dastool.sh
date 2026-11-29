#!/system/bin/sh
# ============================================================================
#  dastool - ev 装载驱动 + 内核捕获加密加载器的明文 ko
#
#  用法:
#    sh dastool.sh            交互菜单
#    sh dastool.sh check      环境自检
#    sh dastool.sh load <ko>  用 ev 装载一个 ko
#    sh dastool.sh cap on     装载捕获模块
#    sh dastool.sh cap watch  等目标程序跑完, 自动把镜像存盘
#    sh dastool.sh cap save [文件]  立刻把当前缓冲区存盘
#    sh dastool.sh cap off    卸载捕获模块
#
#  必须 root 运行:  su -c "sh /data/adb/dastool.sh"
# ============================================================================

VERSION="1.0"
VERBOSE="${DASTOOL_VERBOSE:-}"

REAL=/data/local/tmp/kernelsu.ko
CAPKO=/data/adb/evcap.ko
CAPPROC=/proc/opensesame_cap
CAPMOD=opensesame
OUTDIR=/data/adb/ko_capture

say()  { echo "$*"; }
warn() { echo "[!] $*"; }
ok()   { echo "[ok] $*"; }
die()  { echo "[x] $*" >&2; exit 1; }
hr()   { echo "------------------------------------------------------------"; }

need_root() {
	[ "$(id -u)" = "0" ] || die "需要 root：su -c \"sh $0 $*\""
}

find_ev() {
	for p in /data/local/tmp/ev /data/adb/ev; do
		[ -f "$p" ] && [ -x "$p" ] && { echo "$p"; return 0; }
	done
	for p in /data/local/tmp/ev[0-9]*; do
		case "$p" in *.log) continue ;; esac
		[ -f "$p" ] && [ -x "$p" ] && { echo "$p"; return 0; }
	done
	return 1
}

md5of() { md5sum "$1" 2>/dev/null | cut -d' ' -f1; }

# 从 ko 里取一个 modinfo 字段（strings 优先，toybox 不一定有就退回 grep -a）
ko_field() {
	if command -v strings >/dev/null 2>&1; then
		strings "$1" 2>/dev/null | grep "^$2=" | head -1
	else
		grep -a -o "$2=[^[:cntrl:]]*" "$1" 2>/dev/null | head -1
	fi
}

# ---------------------------------------------------------------- ev 装载 --
# 用 bind 挂载替换路径，真实 kernelsu.ko 的内容不动；装完必须还原并校验。
ev_load() {
	target="$1"
	[ -f "$target" ] || die "找不到 $target"
	[ -f "$REAL" ]   || die "缺少 bind 目标 $REAL"
	ev=$(find_ev)    || die "找不到 ev 可执行文件"

	before=$(md5of "$REAL")
	say "目标:      $target"
	say "kernelsu:  $before"

	mount --bind "$target" "$REAL" || die "bind 挂载失败"
	evlog=/data/adb/.ev_last.log
	( cd /data/local/tmp && "$ev" whitelist ) >"$evlog" 2>&1
	rc=$?

	# hks-dfd 的放行标志：1=放行, 0=拒绝
	kh=$(dmesg 2>/dev/null | grep -o 'kh_in_ret=[0-9]*' | tail -1)
	[ -n "$kh" ] && say "hks-dfd:  $kh"

	if [ -n "$VERBOSE" ]; then
		cat "$evlog"
	else
		grep -E '^\[al\] (init_module|DIRECT_WHITELIST)' "$evlog" | tail -2
		say "（ev 完整输出: $evlog）"
	fi

	umount "$REAL" 2>/dev/null

	# 驱动可能挂 tmpfs 盖住 /data/local/tmp，先摘掉再校验
	if [ "$(md5of "$REAL")" != "$before" ]; then
		warn "kernelsu.ko 未还原，尝试清理 tmpfs 遮盖"
		umount /data/local/tmp 2>/dev/null
		umount "$REAL" 2>/dev/null
	fi

	after=$(md5of "$REAL")
	if [ "$after" = "$before" ]; then
		ok "kernelsu.ko 已还原 ($after)"
	else
		warn "kernelsu.ko 内容异常！当前 $after（原 $before）"
		warn "副本在 /data/adb/kernelsu_6.6.127.ko.bak，必要时手工拷回"
	fi
	return $rc
}

# ------------------------------------------------------------------ 自检 --
# 给图形界面用的机器可读状态：key=value，一行一个
do_state() {
	echo "root=$(id -u)"
	ev=$(find_ev 2>/dev/null)
	echo "ev=${ev:-none}"
	if [ -f "$REAL" ]; then
		echo "kernelsu=$(md5of "$REAL")"
	else
		echo "kernelsu=none"
	fi
	if [ -f "$CAPKO" ]; then echo "capko=ok"; else echo "capko=none"; fi
	if [ -e "$CAPPROC" ]; then
		echo "capchan=on"
	else
		echo "capchan=off"
	fi
}

do_check() {
	hr
	say "dastool $VERSION  设备自检"
	hr

	say "root:      $(id -u) / $(id -un 2>/dev/null)"
	[ "$(id -u)" = "0" ] && ok "root 正常" || warn "不是 root，很多操作做不了"

	ev=$(find_ev) && ok "ev:        $ev" || warn "没找到 ev（/data/local/tmp/ev*）"

	if [ -f "$REAL" ]; then
		m=$(md5of "$REAL")
		say "kernelsu:  $m"
		[ "$m" = "e4f19e632207142ed60231c0183f91f1" ] && ok "md5 正确" || warn "md5 与已知值不符"
	else
		warn "缺少 $REAL（ev 的 bind 目标 + 还原基准）"
	fi

	[ -f "$CAPKO" ] && ok "捕获模块:  $CAPKO" || warn "缺少捕获模块 $CAPKO"

	if [ -e "$CAPPROC" ]; then
		n=$(cat "$CAPPROC" | wc -c)
		ok "捕获通道:  已就绪，当前缓冲区 $n 字节"
	else
		say "捕获通道:  未开启（运行 cap on）"
	fi

	say "hks-dfd:   $(ls /sys/module | grep -c hooks_defend) 个模块"
	hr
	say "提示: 这类驱动装完会自我注销，lsmod 看不到属于正常，"
	say "      不要用 lsmod 判断装载结果。"
}

# ------------------------------------------------------------------ 捕获 --
cap_on() {
	need_root
	[ -f "$CAPKO" ] || die "缺少捕获模块 $CAPKO（先 adb push evcap.ko /data/adb/）"
	if [ -e "$CAPPROC" ]; then
		ok "捕获模块已在运行"
		return 0
	fi
	say "正在装载捕获模块…"
	ev_load "$CAPKO"
	if [ -e "$CAPPROC" ]; then
		ok "捕获已就绪"
		say "现在去跑目标程序（那个加密的 .sh），完事回来执行:"
		say "    sh $0 cap save"
	else
		die "捕获模块没能起来，检查 dmesg | grep opensesame"
	fi
}

cap_off() {
	need_root
	rmmod "$CAPMOD" 2>/dev/null
	if [ -e "$CAPPROC" ]; then
		warn "卸载失败（可能被占用）"
	else
		ok "捕获模块已卸载"
	fi
}

cap_save() {
	need_root
	[ -e "$CAPPROC" ] || die "捕获通道没开，先执行 cap on"
	n=$(cat "$CAPPROC" | wc -c)
	n=$((n + 0))
	[ "$n" -gt 0 ] || die "缓冲区是空的——目标程序还没跑，或者没走到 init_module"

	out="${1:-}"
	if [ -z "$out" ]; then
		mkdir -p "$OUTDIR"
		sum=$(cat "$CAPPROC" | sha256sum | cut -c1-8)
		out="$OUTDIR/cap_${sum}_${n}.ko"
	fi

	cat "$CAPPROC" > "$out" || die "写出失败: $out"
	ok "已保存 $out（$n 字节）"
	say "  sha256:   $(sha256sum "$out" | cut -d' ' -f1)"
	say "  name:     $(ko_field "$out" name)"
	say "  vermagic: $(ko_field "$out" vermagic)"
	hr
	say "下一步可以直接用 ev 装载它:"
	say "    sh $0 load $out"
}

cap_watch() {
	need_root
	[ -e "$CAPPROC" ] || die "捕获通道没开，先执行 cap on"
	say "等待目标程序触发 load_module（最多 300 秒，Ctrl-C 退出）…"
	i=0
	while [ "$i" -lt 150 ]; do
		n=$(cat "$CAPPROC" | wc -c)
		n=$((n + 0))
		if [ "$n" -gt 0 ]; then
			say "捕获到 $n 字节"
			cap_save
			return 0
		fi
		sleep 2
		i=$((i + 1))
	done
	die "超时，缓冲区仍为空"
}

# ------------------------------------------------------------------ 菜单 --
pick_ko() {
	hr
	say "可装载的 ko："
	k=0
	list=""
	for f in /data/adb/*.ko /data/local/tmp/*.ko /data/adb/ko_capture/*.ko; do
		[ -f "$f" ] || continue
		k=$((k + 1))
		printf '  %2d) %s\n' "$k" "$f"
		list="$list $f"
	done
	[ "$k" -gt 0 ] || { warn "一个都没找到"; return 1; }
	printf '选择编号（或直接输入完整路径）: '
	read -r sel
	case "$sel" in
		*/*) echo "$sel" ;;
		''|*[!0-9]*) warn "输入无效"; return 1 ;;
	esac
	i=0
	for f in $list; do
		i=$((i + 1))
		[ "$i" = "$sel" ] && { echo "$f"; return 0; }
	done
	warn "编号超出范围"
	return 1
}

menu() {
	while :; do
		hr
		say " dastool $VERSION"
		hr
		say "  1) 环境自检"
		say "  2) 用 ev 装载驱动"
		say "  3) 开启捕获"
		say "  4) 等待并保存捕获结果"
		say "  5) 立刻保存当前缓冲区"
		say "  6) 关闭捕获"
		say "  0) 退出"
		printf ' 请选择: '
		read -r c
		case "$c" in
			1) do_check ;;
			2) f=$(pick_ko) && ev_load "$f" ;;
			3) cap_on ;;
			4) cap_watch ;;
			5) cap_save ;;
			6) cap_off ;;
			0) exit 0 ;;
			*) warn "无效选择" ;;
		esac
		echo
	done
}

# ------------------------------------------------------------------ 入口 --
[ "$1" = "-v" ] && { VERBOSE=1; shift; }

case "$1" in
	check) do_check ;;
	state) do_state ;;
	load)  need_root; [ -n "$2" ] || die "用法: load <ko 路径>"; ev_load "$2" ;;
	cap)
		case "$2" in
			on)    cap_on ;;
			off)   cap_off ;;
			save)  cap_save "$3" ;;
			watch) cap_watch ;;
			*)     die "用法: cap on|off|save|watch" ;;
		esac
		;;
	''|menu) menu ;;
	*) die "未知命令: $1（check|load|cap|menu）" ;;
esac
