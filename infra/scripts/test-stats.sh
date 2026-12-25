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
echo "stats tests passed"
