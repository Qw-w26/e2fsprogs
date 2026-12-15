#!/bin/sh
set -eu

repo=${1:-/opt/e2fsprogs}
build="$repo/build"
trial=$(mktemp -d "$build/agent-trial.XXXXXX")
host="$trial/ext4"
mnt="$trial/fuse"
image="$trial/image"
config=${E2FS_AGENT_TRIAL_CONFIG:-"$repo/config/Agent/env.yaml"}
fuse_pid=

cleanup()
{
	if mountpoint -q "$mnt"; then
		fusermount3 -u "$mnt"
	fi
	if [ -n "$fuse_pid" ]; then
		kill "$fuse_pid" 2>/dev/null || :
		wait "$fuse_pid" 2>/dev/null || :
	fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

mkdir "$host" "$mnt"
test "$(findmnt -no FSTYPE -T "$host")" = ext4
printf 'Logs %s\n' "$trial" >&2
printf 'backend,repeat,workload,batches,mb_per_s,p99_ms,fallbacks\n'

run()
{
	backend=$1
	directory=$host
	out="$trial/$repeat-$backend"
	if [ "$backend" != ext4 ]; then
		directory=$mnt
		truncate -s 64M "$image"
		"$build/misc/mke2fs" -q -F -t ext4 -b 4096 -o Linux "$image"
		unset E2FS_AGENT_CONFIG
		if [ "$backend" = agent ]; then
			E2FS_AGENT_CONFIG=$config
			export E2FS_AGENT_CONFIG
		fi
		"$build/fuse4fs/fuse4fs" -f "$image" "$mnt" > "$out.mount" 2>&1 &
		fuse_pid=$!
		for tick in $(seq 1 400); do
			mountpoint -q "$mnt" && break
			kill -0 "$fuse_pid" 2>/dev/null || break
			sleep 0.1
		done
		mountpoint -q "$mnt" || {
			cat "$out.mount" >&2
			return 1
		}
		if [ "$backend" = agent ]; then
			timeout 45 stat "$mnt" >/dev/null
			grep -q 'Allocation Agent policy loaded' "$out.mount" || {
				cat "$out.mount" >&2
				return 1
			}
		fi
	fi

	"$build/e2fs-agent-bench" "$directory" 64 > "$out.csv"
	sed "s/^/$backend,$repeat,/" "$out.csv"
	if [ "$backend" != ext4 ]; then
		fusermount3 -u "$mnt"
		wait "$fuse_pid"
		fuse_pid=
		"$build/e2fsck/e2fsck" -fn "$image" > "$out.fsck" 2>&1
		unlink "$image"
	fi
}

for repeat in 1 2 3; do
	case $repeat in
		1) order='ext4 off agent' ;;
		2) order='off agent ext4' ;;
		3) order='agent ext4 off' ;;
	esac
	for backend in $order; do
		run "$backend"
	done
done
