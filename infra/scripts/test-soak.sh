#!/bin/bash
# Test soak.sh against a fake metrics endpoint and fake segments, with a fake tv-inspect that
# (like the real one) rejects anything that is not a plain segment. Needs python3 and zstd.
#   infra/scripts/test-soak.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d)
trap 'kill "${srv:-}" 2>/dev/null || true; rm -rf "$t"' EXIT
port=$((20000 + RANDOM % 20000))

cat >"$t/metrics" <<'M'
tv_checksum_checks_total{exchange="kraken",symbol="BTC/USD"} 50
tv_checksum_failures_total{exchange="kraken",symbol="BTC/USD"} 0
tv_feed_connected{exchange="kraken",symbol="BTC/USD"} 1
tv_process_resident_memory_bytes 314572800
M
mkdir -p "$t/www" && cp "$t/metrics" "$t/www/metrics"
(cd "$t/www" && exec python3 -m http.server "$port" >/dev/null 2>&1) &
srv=$!
sleep 1

# Fake tv-inspect: succeeds only on a file starting with "SEG1" (a decompressed segment).
cat >"$t/inspect" <<'I'
#!/bin/bash
for f in "$@"; do [[ $(head -c 4 "$f") == SEG1 ]] || { echo "bad magic: $f" >&2; exit 1; }; done
echo "ok $*"
I
chmod +x "$t/inspect"

d=$t/data/events/kraken/BTC-USD/2026-01-01
mkdir -p "$d"
printf 'SEG1 plain' >"$d/00.seg"
printf 'SEG1 compressed' | zstd -q -o "$d/01.seg.zst"
printf 'SEG1 compressed' | zstd -q -o "$d/02.seg.zst"
printf 'not zstd data' >"$d/03.seg.zst"          # corrupt: must be counted as a failure

run_soak() {
  (sleep 2; touch "$d"/0*.seg "$d"/0*.seg.zst) &
  TV_METRICS_URL=http://127.0.0.1:$port/metrics TV_DATA_DIR=$t/data TV_INSPECT=$t/inspect \
    TV_RUN_DIR=$1 TV_SOAK_INTERVAL=1 "$here/soak.sh" 4 >"$1.out" 2>&1
}

rc=0
run_soak "$t/run1" || rc=$?
grep -q 'tv-inspect: 4 segments sealed during the run, 1 failed' "$t/run1.out" ||
  { echo "FAIL: expected 4 segments, 1 failed"; cat "$t/run1.out"; exit 1; }
grep -q "FAIL: $d/03.seg.zst (zstd)" "$t/run1/inspect.log" ||
  { echo "FAIL: the corrupt .seg.zst was not reported"; exit 1; }
[[ $(grep -c '^ok' "$t/run1/inspect.log") -eq 3 ]] ||
  { echo "FAIL: plain and compressed segments should each pass"; cat "$t/run1/inspect.log"; exit 1; }
[[ $rc -eq 1 ]] || { echo "FAIL: a failed segment must give exit status 1, got $rc"; exit 1; }
[[ ! -e $t/run1/check.seg ]] || { echo "FAIL: temp copy left behind"; exit 1; }

rm "$d/03.seg.zst"
rc=0
run_soak "$t/run2" || rc=$?
[[ $rc -eq 0 ]] || { echo "FAIL: clean run should exit 0, got $rc"; cat "$t/run2.out"; exit 1; }
grep -q 'tv-inspect: 3 segments sealed during the run, 0 failed' "$t/run2.out" ||
  { echo "FAIL: expected 3 segments, 0 failed"; cat "$t/run2.out"; exit 1; }
echo "test-soak: ok"
