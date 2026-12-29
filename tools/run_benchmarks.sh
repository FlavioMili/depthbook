#!/usr/bin/env bash
# Reproducible benchmark session: records the machine state, then runs every
# comparison back to back in ONE session (absolute numbers on a laptop drift
# with temperature/power by up to 2x between sessions; only same-session
# comparisons are meaningful).
#
#   [PASSES=20] [BUILD=build] tools/run_benchmarks.sh [CPU] [OUTDIR]
set -euo pipefail
CPU=${1:-2}
OUT=${2:-benchmarks/results/$(date +%Y%m%d-%H%M%S)}
BUILD=${BUILD:-build}
PASSES=${PASSES:-20}
mkdir -p "$OUT"

{
  echo "date: $(date -Is)"
  echo "host cpu: $(lscpu | sed -n 's/^Model name: *//p')"
  echo "pinned cpu: $CPU (max $(cat /sys/devices/system/cpu/cpu$CPU/cpufreq/cpuinfo_max_freq) kHz)"
  echo "governor: $(cat /sys/devices/system/cpu/cpu$CPU/cpufreq/scaling_governor)"
  echo "platform profile: $(cat /sys/firmware/acpi/platform_profile 2>/dev/null || echo n/a)"
  echo "ac online: $(cat /sys/class/power_supply/AC*/online 2>/dev/null || echo n/a)"
  echo "thermal (mC): $(cat /sys/class/thermal/thermal_zone*/temp 2>/dev/null | tr '\n' ' ')"
  echo "compiler: $(${CXX:-c++} --version | head -1)"
  echo "kernel: $(uname -r)"
  echo "capture sha256: $(sha256sum data/captures/btcusdt.events.jsonl 2>/dev/null | cut -c1-16 || echo none)"
} | tee "$OUT/machine.txt"

run() { taskset -c "$CPU" "$@"; }

if [[ -f data/captures/btcusdt.events.jsonl ]]; then
  for mode in apply full; do
    run "$BUILD/depthbook_replay" --mode "$mode" --passes "$PASSES" --csv "$OUT/replay.csv" | tee "$OUT/capture_$mode.txt"
  done
fi
for n in 100 1000 5000 20000 100000; do
  ev=20000; [[ $n == 100000 ]] && ev=5000
  run "$BUILD/depthbook_replay" --synthetic "$n" --events "$ev" --mode apply --passes "$PASSES" --csv "$OUT/replay.csv" \
    | tee "$OUT/synthetic_$n.txt"
done
run "$BUILD/depthbook_bench" --benchmark_filter='Decimal|Parse|BM_Snapshot.*/5000|BM_Iterate.*/5000' \
  --benchmark_repetitions=3 --benchmark_report_aggregates_only=true | tee "$OUT/components.txt"
echo "results in $OUT"
