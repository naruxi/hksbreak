#!/system/bin/sh
# ============================================================================
#  dastoold - 为 dastool 应用提供 root 执行通道
#
#  为什么需要它：这台机器的 KernelSU 是 late-load 加载的，zygote 早就 fork 完了，
#  应用进程的挂载命名空间里根本没有 /system/bin/su，所以 app 无法 exec("su")。
#  改用文件通道：app 写命令 → 本进程以 root 执行 → 结果写回文件。
#
#  启动（每次重启、恢复 root 后跑一次）：
#      su -c "sh /data/adb/dastoold.sh"
#  它会自己转到后台，不占终端。
# ============================================================================

DIR=/data/local/tmp/dastool
APP=com.dastool

# 第一次调用：把自己丢到后台
if [ "$1" != "--foreground" ]; then
	setsid sh "$0" --foreground </dev/null >/dev/null 2>&1 &
	echo "root 服务已在后台启动"
	exit 0
fi

# 已经有一个在跑就不再起第二个
if [ -f "$DIR/pid" ]; then
	OLD=$(cat "$DIR/pid" 2>/dev/null)
	if [ -n "$OLD" ] && [ -d "/proc/$OLD" ]; then
		exit 0
	fi
fi

UID_APP=$(stat -c %u /data/data/$APP 2>/dev/null)
[ -z "$UID_APP" ] && UID_APP=2000

mkdir -p "$DIR"
chown "$UID_APP:$UID_APP" "$DIR" 2>/dev/null
chmod 700 "$DIR"

: > "$DIR/req.tmp"
: > "$DIR/out"
chown "$UID_APP" "$DIR/req.tmp" "$DIR/out" 2>/dev/null
chmod 600 "$DIR/req.tmp" "$DIR/out"

echo $$ > "$DIR/pid"

while true; do
	if [ -f "$DIR/req" ]; then
		mv -f "$DIR/req" "$DIR/.work" 2>/dev/null || { sleep 0.3; continue; }
		TOKEN=$(head -n 1 "$DIR/.work")
		CMD=$(tail -n +2 "$DIR/.work")
		rm -f "$DIR/.work"
		if [ -n "$CMD" ]; then
			{
				echo "$TOKEN"
				sh -c "$CMD" 2>&1
				echo "[exit $?]"
			} > "$DIR/.out" 2>&1
			chown "$UID_APP" "$DIR/.out" 2>/dev/null
			chmod 600 "$DIR/.out"
			mv -f "$DIR/.out" "$DIR/out"
			chown "$UID_APP" "$DIR/out" 2>/dev/null
		fi
	fi
	sleep 0.3
done
