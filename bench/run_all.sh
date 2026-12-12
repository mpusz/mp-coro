#!/usr/bin/env bash
# Runs every benchmark of docs/coroutine-context.md, from the tarball made by bench/package.sh, and packs the raw
# outputs with a description of the machine. Each benchmark already reports the best of several timed loops; the
# script runs every executable REPEAT times, interleaved, so that a slow period shows as one outlier run.
#
# Usage: ./run_all.sh [--tune]
#   --tune  (needs sudo) sets the cpufreq governor to `performance` and turns turbo boost off for the run, and
#           restores both on exit. Without it the current settings are only recorded.
#
# Environment: REPEAT (default 5); CPU, the core the benchmarks are pinned to (default 2; empty: no pinning).
# For the quietest results: close everything else, stay on AC power, and do not touch the machine during the run.

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repeat=${REPEAT:-5}
cpu=${CPU-2}
tune=false
[[ ${1:-} == --tune ]] && tune=true

results=$here/results-$(hostname)-$(date +%Y%m%d-%H%M%S)
mkdir -p "$results"

# ---- optional tuning, restored on exit ----
governors=()
no_turbo_file=/sys/devices/system/cpu/intel_pstate/no_turbo
boost_file=/sys/devices/system/cpu/cpufreq/boost
no_turbo_old=
boost_old=
restore() {
  if $tune; then
    local i=0
    for g in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do
      if [[ -n ${governors[$i]:-} ]]; then echo "${governors[$i]}" | sudo tee "$g" > /dev/null; fi
      i=$((i + 1))
    done
    if [[ -n $no_turbo_old ]]; then echo "$no_turbo_old" | sudo tee "$no_turbo_file" > /dev/null; fi
    if [[ -n $boost_old ]]; then echo "$boost_old" | sudo tee "$boost_file" > /dev/null; fi
    echo "settings restored"
  fi
}
trap restore EXIT
if $tune; then
  sudo -v
  for g in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do
    governors+=("$(cat "$g")")
    echo performance | sudo tee "$g" > /dev/null
  done
  if [[ -e $no_turbo_file ]]; then
    no_turbo_old=$(cat "$no_turbo_file"); echo 1 | sudo tee "$no_turbo_file" > /dev/null
  elif [[ -e $boost_file ]]; then
    boost_old=$(cat "$boost_file"); echo 0 | sudo tee "$boost_file" > /dev/null
  fi
fi

# ---- the machine ----
{
  echo "date:     $(date -Iseconds)"
  echo "host:     $(hostname)"
  echo "os:       $(. /etc/os-release && echo "$PRETTY_NAME"), $(uname -r)"
  echo "wsl:      $(grep -qi microsoft /proc/version && echo yes || echo no)"
  echo "repeat:   $repeat"
  echo "pinned:   ${cpu:-no}"
  echo "tuned:    $tune"
  governor=$(cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null | sort | uniq -c | xargs || true)
  echo "governor: ${governor:-unknown}"
  echo "no_turbo: $(cat $no_turbo_file 2>/dev/null || echo n/a)   boost: $(cat $boost_file 2>/dev/null || echo n/a)"
  echo "power:    $(cat /sys/class/power_supply/A*/online 2>/dev/null | head -1 | sed 's/1/AC/;s/0/battery/' || echo unknown)"
  echo "load:     $(cat /proc/loadavg)"
  echo
  lscpu
  echo
  cat "$here/MANIFEST.txt"
} > "$results/system.txt"
head -12 "$results/system.txt"

run() {
  if [[ -n $cpu ]]; then taskset -c "$cpu" "$@"; else "$@"; fi
}

# ---- a sanity check: no heap frame where HALO is expected ----
echo "halo_check"
if run "$here/bin/halo_check" > "$results/halo_check.txt" 2>&1; then echo "  ok"; else
  echo "  FAILED (exit $?), see $results/halo_check.txt"; fi

# ---- the benchmarks, interleaved ----
benches=(context_bench context_bench_emulated cancel_bench cancel_bench_emulated group_bench group_bench_emulated
         interface_bench interface_bench_emulated)
for r in $(seq 1 "$repeat"); do
  for b in "${benches[@]}"; do
    printf 'run %d/%d  %-24s' "$r" "$repeat" "$b"
    SECONDS=0
    run "$here/bin/$b" > "$results/$b.$r.txt" 2>&1 || echo -n " FAILED (exit $?)"
    printf ' %4d s\n' "$SECONDS"
  done
done

echo "load after: $(cat /proc/loadavg)" >> "$results/system.txt"
tar -C "$here" -czf "$results.tar.gz" "$(basename "$results")"
echo "results: $results.tar.gz"
