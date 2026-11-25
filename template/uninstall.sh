#!/system/bin/sh
# cleanup cgroup and cpuset directories created by zygisk_throttler

for base in /sys/fs/cgroup/zygisk_throttler /dev/cpuctl/zygisk_throttler /dev/cpuset/zygisk_throttler; do
  if [ -d "$base" ]; then
    for sub in "$base"/*; do
      [ -d "$sub" ] && rmdir "$sub" 2>/dev/null
    done
    rmdir "$base" 2>/dev/null
  fi
done
