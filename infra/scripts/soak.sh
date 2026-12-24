#!/bin/bash
# Soak run: scrape the recorder's metrics every 10 s for DURATION seconds into
# runs/<UTC>/metrics.csv (timestamp,metric,labels,value), verify every segment sealed during
# the run with tv-inspect, and print per-feed checksum checks and failures, gaps, resyncs,
# reconnects and peak RSS against the 1 GB budget.
#
#   infra/scripts/soak.sh DURATION_SECONDS            # attach to a running recorder (the VM)
#   TV_SOAK_START=1 infra/scripts/soak.sh 1800        # start a local recorder first (make soak)
#
# Environment:
#   TV_METRICS_URL  default http://127.0.0.1:9100/metrics
#   TV_DATA_DIR     default /var/lib/tickvault/data (VM). With TV_SOAK_START the recorder
#                   writes into runs/<UTC>/data instead.
#   TV_INSPECT      command that runs tv-inspect, default "tv-inspect". On the VM:
#                   TV_INSPECT="docker run --rm -v /var/lib/tickvault/data:/var/lib/tickvault/data:ro \
#                     -v $TV_RUN_DIR:$TV_RUN_DIR --entrypoint tv-inspect <image>"   # run dir holds the decompressed copy
#   TV_ZSTD         zstd command used to decompress .seg.zst before tv-inspect, default "zstd"
#   TV_RUN_DIR      output directory, default runs/<UTC timestamp>
#   TV_SOAK_INTERVAL scrape interval in seconds, default 10
# The exit status is 1 if there was a checksum failure, a dropped item, a failed segment or
# the recorder went over the memory budget.
set -uo pipefail

duration=${1:?usage: soak.sh DURATION_SECONDS}
here=$(cd "$(dirname "$0")" && pwd)
url=${TV_METRICS_URL:-http://127.0.0.1:9100/metrics}
interval=${TV_SOAK_INTERVAL:-10}
run=${TV_RUN_DIR:-runs/$(date -u +%Y%m%dT%H%M%SZ)}
inspect=${TV_INSPECT:-tv-inspect}
zstd=${TV_ZSTD:-zstd}
budget=$((1 << 30))
mkdir -p "$run"
run=$(cd "$run" && pwd)   # absolute: a docker TV_INSPECT must mount it
csv=$run/metrics.csv
printf 'timestamp,metric,labels,value\n' >"$csv"

rec_pid=
if [[ -n ${TV_SOAK_START:-} ]]; then
  data=$PWD/$run/data
  mkdir -p "$data"
  sed "s#^data_dir = .*#data_dir = \"$data\"#" "$here/../vm/tickvault.toml" >"$run/config.toml"
  ./build/release/apps/tv-recorder/tv-recorder --config "$run/config.toml" >"$run/recorder.log" 2>&1 &
  rec_pid=$!
  trap '[[ -n $rec_pid ]] && kill -TERM "$rec_pid" 2>/dev/null && wait "$rec_pid" 2>/dev/null' EXIT
  sleep 3
else
  data=${TV_DATA_DIR:-/var/lib/tickvault/data}
fi

scrape() {
  local ts body
  ts=$(date -u +%Y-%m-%dT%H:%M:%SZ)
  body=$(curl -fsS --max-time 5 "$url") || { echo "$ts scrape failed" >>"$run/scrape-errors.log"; return; }
  # "name{a="x",b="y"} value" -> ts,name,"a=""x"",b=""y""",value ; comments are skipped.
  printf '%s\n' "$body" | awk -v ts="$ts" '
    /^#/ || NF < 2 { next }
    {
      name = $1; labels = ""
      i = index(name, "{")
      if (i) { labels = substr(name, i + 1, length(name) - i - 1); name = substr(name, 1, i - 1) }
      gsub(/"/, "\"\"", labels)
      printf "%s,%s,\"%s\",%s\n", ts, name, labels, $NF
    }' | grep -E ',(tv_|tickvault_)' >>"$csv"
}

date -u +%s >"$run/start.epoch"
start_marker=$run/start.marker
touch "$start_marker"
echo "soak: ${duration}s, every ${interval}s, into $run"
end=$((SECONDS + duration))
while ((SECONDS < end)); do
  scrape
  sleep "$interval"
done
scrape

# Verify every segment sealed during the run (older than the current UTC hour, newer than the start).
cur=$(date -u +%FT%H)
fails=0
checked=0
: >"$run/inspect.log"
while IFS= read -r -d '' f; do
  day=$(basename "$(dirname "$f")")
  hour=$(basename "$f" | cut -c1-2)
  [[ "${day}T${hour}" < "$cur" ]] || continue
  checked=$((checked + 1))
  # tv-inspect reads .seg only: decompress a .seg.zst (retention's output) first, as tv-retention does.
  target=$f
  if [[ $f == *.seg.zst ]]; then
    target=$run/check.seg
    if ! "$zstd" -q -d -f "$f" -o "$target" 2>>"$run/inspect.log"; then
      rm -f "$target"
      echo "FAIL: $f (zstd)" | tee -a "$run/inspect.log"
      fails=$((fails + 1))
      continue
    fi
  fi
  # shellcheck disable=SC2086
  if $inspect "$target" >>"$run/inspect.log" 2>&1; then
    :
  else
    echo "FAIL: $f" | tee -a "$run/inspect.log"
    fails=$((fails + 1))
  fi
  [[ $target != "$f" ]] && rm -f "$target"
done < <(find "$data" -type f \( -name '*.seg' -o -name '*.seg.zst' \) -newer "$start_marker" -print0 2>/dev/null)
echo "tv-inspect: $checked segments sealed during the run, $fails failed" | tee "$run/summary.txt"

python3 -I "$here/soak-report.py" "$csv" "$budget" | tee -a "$run/summary.txt"
rc=${PIPESTATUS[0]}
((fails > 0)) && rc=1
exit "$rc"
