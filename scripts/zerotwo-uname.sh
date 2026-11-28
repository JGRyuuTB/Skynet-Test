#!/system/bin/sh
# Usage (root): sh zerotwo-uname.sh [list | off | <n|name> | custom <rel> | version <str>]
N=/proc/zerotwo_uname
[ -e "$N" ] || { echo "Kernel without ZeroTwo uname spoof"; exit 1; }
case "$1" in
  ""|list) cat "$N";;
  *) echo "$*" > "$N" && echo "uname -r: $(uname -r)";;
esac
