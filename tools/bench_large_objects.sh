#!/usr/bin/env bash
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
#
# Run the large-object streaming benchmark. The default matrix is short.
# Set LARGE=1 to add the 4 GiB and 8 GiB rows; those are opt-in because they
# move real data and should not run in ordinary CI.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

out="${MPMC_LARGE_OUT:-$root/.bench/results/large-$(date -u +%Y%m%dT%H%M%SZ)}"
mkdir -p "$out"

if ! bazel build -c opt //bench:large_object_bench >"$out/build.log" 2>&1; then
  cat "$out/build.log" >&2
  exit 1
fi
bench="$root/bazel-bin/bench/large_object_bench"

sizes="${SIZES:-64M 256M 1G}"
chunks="${CHUNKS:-1M 4M 16M}"
reps="${REPS:-3}"
warmup="${WARMUP:-1}"
slots="${SLOTS:-2}"
kind="${KIND:-document}"
api="${API:-zero}"
verify="${VERIFY:-checksum}"

if [[ "${LARGE:-0}" == "1" ]]; then
  sizes="$sizes 4G 8G"
fi

printf 'bytes\tchunk\tslots\treps\twarmup\tapi\tverify\tkind\tmedian_gib_s\tmin_gib_s\tmax_gib_s\tp50_ns\tp95_ns\tp99_ns\tlatency_samples\tpeak_rss_bytes\n' \
  > "$out/summary.tsv"
{
  date -u
  printf 'git=%s\n' "$(git rev-parse HEAD 2>/dev/null || echo unknown)"
  uname -a
  printf 'sizes=%s\nchunks=%s\nreps=%s\nwarmup=%s\nslots=%s\nkind=%s\napi=%s\nverify=%s\n' \
    "$sizes" "$chunks" "$reps" "$warmup" "$slots" "$kind" "$api" "$verify"
} > "$out/manifest.txt"

run_one() {
  local bytes="$1" chunk="$2"
  local tag="size-${bytes}-chunk-${chunk}-${api}-${verify}-${kind}"
  local json="$out/$tag.json"
  echo "==> bytes=$bytes chunk=$chunk api=$api verify=$verify kind=$kind" | tee -a "$out/run.log"
  "$bench" --bytes "$bytes" --chunk "$chunk" --slots "$slots" \
    --reps "$reps" --warmup "$warmup" \
    --api "$api" --verify "$verify" --kind "$kind" --json "$json" \
    2>&1 | tee -a "$out/run.log"
  python3 - "$json" "$bytes" "$chunk" "$slots" "$reps" "$warmup" "$api" "$verify" "$kind" "$out/summary.tsv" <<'PY'
import json
import sys

(
    path,
    size,
    chunk,
    slots,
    reps,
    warmup,
    api,
    verify,
    kind,
    summary,
) = sys.argv[1:]
with open(path, encoding="utf-8") as handle:
    result = json.load(handle)


def latency(field):
    value = result[field]
    return "N/A" if value is None else f"{value:.0f}"


with open(summary, "a", encoding="utf-8") as handle:
    handle.write(
        "\t".join(
            str(value)
            for value in (
                size,
                chunk,
                slots,
                reps,
                warmup,
                api,
                verify,
                kind,
                f"{result['median_gib_s']:.3f}",
                f"{result['min_gib_s']:.3f}",
                f"{result['max_gib_s']:.3f}",
                latency("latency_p50_ns"),
                latency("latency_p95_ns"),
                latency("latency_p99_ns"),
                result["latency_samples"],
                result["peak_rss_bytes"],
            )
        )
        + "\n"
    )
PY
}

for size in $sizes; do
  for chunk in $chunks; do
    run_one "$size" "$chunk"
  done
done

echo "results under $out"
column -t -s $'\t' "$out/summary.tsv" 2>/dev/null || cat "$out/summary.tsv"
