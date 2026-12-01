#!/system/bin/sh
# cleanup cgroup, cpuset, and staged code_cache helper files created by zygisk_throttler

for base in /sys/fs/cgroup/zygisk_throttler /dev/cpuctl/zygisk_throttler /dev/cpuset/zygisk_throttler; do
  if [ -d "$base" ]; then
    for sub in "$base"/*; do
      [ -d "$sub" ] && rmdir "$sub" 2>/dev/null
    done
    rmdir "$base" 2>/dev/null
  fi
done

for helper in /data/user/*/*/code_cache/libshadowhook_nothing.so /data/data/*/code_cache/libshadowhook_nothing.so; do
  [ -f "$helper" ] && rm -f "$helper" 2>/dev/null
done
