#!/bin/bash
# Test tv-stats.py with an ssh stub that answers Prometheus queries from canned values.
#   infra/scripts/test-stats.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/bin"
cat >"$t/bin/ssh" <<'S'
#!/bin/bash
cmd="${@: -1}"
[[ $cmd == curl* ]] || { echo "unexpected remote command: $cmd" >&2; exit 9; }
if [[ $cmd == *"&time="* ]]; then   # daily mode: two labeled feeds, evaluation times logged
  t=${cmd##*&time=}; t=${t%%[^0-9]*}; echo "$t" >>"$TIMES"
  case $cmd in
    count_over_time*|*count_over_time*) v=8640 ;;
    *avg_over_time*)                    v=99.5 ;;
    *tv_book_events_total*)             v=1000.4 ;;
    *tv_reconnects_total*)              v=2 ;;
    *) v=0 ;;
  esac
  printf '{"status":"success","data":{"resultType":"vector","result":['
  printf '{"metric":{"exchange":"okx","symbol":"BTC-USDT"},"value":[1,"%s"]},' "$v"
  printf '{"metric":{"exchange":"kraken","symbol":"BTC/USD"},"value":[1,"%s"]}]}}\n' "$v"
  exit 0
fi
case $cmd in
  *tv_book_events_total*)       v=274250151 ;;
  *tv_feed_connected*)          v=99.9904 ;;
  *tv_checksum_checks_total*)   v=33100000 ;;
  *tv_checksum_failures_total*) v=0 ;;
  *tv_sequence_gaps_total*)     v=0 ;;
  *tv_storage_dropped_total*)   v=0 ;;
  *) echo "{\"status\":\"error\"}"; exit 0 ;;
esac
echo "{\"status\":\"success\",\"data\":{\"resultType\":\"vector\",\"result\":[{\"metric\":{},\"value\":[1,\"$v\"]}]}}"
S
chmod +x "$t/bin/ssh"
export PATH="$t/bin:$PATH" TV_SYNC_HOST=ubuntu@fake
out=$(python3 "$here/tv-stats.py" --window 2d)
grep -q '274,250,151' <<<"$out" || { echo "FAIL updates: $out" >&2; exit 1; }
grep -q '99.990 %' <<<"$out" || { echo "FAIL uptime: $out" >&2; exit 1; }
grep -q '33,100,000 checked, 0 failed' <<<"$out" || { echo "FAIL checksums: $out" >&2; exit 1; }
python3 "$here/tv-stats.py" --json | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["updates"]==274250151 and d["checksum_failures"]==0'
rc=0; TV_SYNC_HOST= python3 "$here/tv-stats.py" 2>/dev/null || rc=$?
[[ $rc == 2 ]] || { echo "FAIL: no host should exit 2, got $rc" >&2; exit 1; }
# Daily mode: complete days only, midnight-aligned evaluation times, one row per feed per day.
export TIMES=$t/times
from=$(python3 -c 'import datetime as d; print(d.datetime.now(d.timezone.utc).date() - d.timedelta(days=2))')
python3 "$here/tv-stats.py" --daily --from "$from" --csv "$t/daily.csv"
[[ $(($(wc -l <"$t/daily.csv"))) == 5 ]] || { echo "FAIL: daily rows: $(cat "$t/daily.csv")" >&2; exit 1; }
head -1 "$t/daily.csv" | grep -q '^day,exchange,symbol,samples,uptime_pct,updates,reconnects,' || { echo "FAIL: header" >&2; exit 1; }
grep -q ',kraken,BTC/USD,8640,99.500,1000,2,' "$t/daily.csv" || { echo "FAIL: row values: $(cat "$t/daily.csv")" >&2; exit 1; }
while read -r x; do [[ $((x % 86400)) == 0 ]] || { echo "FAIL: eval time $x not at midnight" >&2; exit 1; }; done <"$TIMES"
today=$(python3 -c 'import datetime as d; print(d.datetime.now(d.timezone.utc).date())')
grep -q "^$today" "$t/daily.csv" && { echo "FAIL: today is incomplete and must not be listed" >&2; exit 1; }
echo "stats tests passed"
