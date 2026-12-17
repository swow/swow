#!/bin/sh

case "$(uname -s 2>/dev/null)" in
  Darwin)
    cpu_count="$(sysctl -n machdep.cpu.core_count 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null)"
    ;;
  FreeBSD|OpenBSD|NetBSD|DragonFly)
    cpu_count="$(sysctl -n hw.ncpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null)"
    ;;
  *)
    cpu_count="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || psrinfo 2>/dev/null | wc -l | tr -d ' ')"
    ;;
esac

case "$cpu_count" in
  ''|*[!0-9]*|0)
    cpu_count=4
    ;;
esac

echo "$cpu_count"
