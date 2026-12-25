#!/bin/bash
# Pull the recorder's compressed events segments from the VM into a local rolling window.
#
#   TV_SYNC_HOST=ubuntu@<vm-ip> infra/scripts/sync-from-vm.sh [--dry-run]
#
# Read-only on the VM: one `find` over ssh, then rsync from the VM (no --delete, no
# --remove-source-files). Only events/<exchange>/<symbol>/<YYYY-MM-DD>/<HH>.seg.zst of the last
# TV_SYNC_DAYS UTC days are copied, and they stay compressed. The current UTC day is skipped: the
# VM compresses a day only after it ends (retention, 00:30 UTC), so today's files are still open
# plain .seg. Local day directories older than the window are removed, only under <dest>/events.
#
# Refuses (exit 3) if free space after the transfer would be under TV_SYNC_MIN_FREE_GB (20), or
# (exit 4) if this calendar month's downloads would pass TV_SYNC_MONTH_CAP_GB (80).
# Settings may also live in ~/.config/tickvault/sync.env (sourced if present), so the VM address
# stays out of the repo and out of the launchd plist.
set -euo pipefail

cfg=${TV_SYNC_CONFIG:-$HOME/.config/tickvault/sync.env}
# shellcheck disable=SC1090
[[ -f $cfg ]] && . "$cfg"

host=${TV_SYNC_HOST:?set TV_SYNC_HOST=ubuntu@<vm-ip> (or put it in $cfg)}
dest=${TV_SYNC_DEST:-$HOME/tickvault-data}
remote=${TV_SYNC_REMOTE_EVENTS:-/var/lib/tickvault/data/events}
days=${TV_SYNC_DAYS:-7}
min_free=${TV_SYNC_MIN_FREE_GB:-20}
month_cap=${TV_SYNC_MONTH_CAP_GB:-80}
today=${TV_TODAY:-$(date -u +%F)}
dry=0 tag=
[[ ${1:-} == --dry-run ]] && dry=1 tag="dry-run "

gb=1073741824
state=$dest/.sync-state
mkdir -p "$dest/events" "$state"
month=${today:0:7}
log() { printf '%s %s\n' "$(date -u +%FT%TZ)" "$*" | tee -a "$state/sync.log" >&2; }

# Window: today-days .. today-1 (the current day has no compressed files yet).
oldest=$(python3 -c 'import datetime,sys; d=datetime.date.fromisoformat(sys.argv[1]); print(d-datetime.timedelta(days=int(sys.argv[2])))' "$today" "$days")

list=$(mktemp) want=$(mktemp)
trap 'rm -f "$list" "$want"' EXIT

ssh -o BatchMode=yes "$host" "find '$remote' -type f -name '*.seg.zst' -printf '%s\t%P\n'" >"$list"

# Keep ex/sym/date/HH.seg.zst inside the window; then keep what is missing or differs in size.
awk -F'\t' -v old="$oldest" -v today="$today" '
  { n = split($2, p, "/");
    if (n == 4 && p[3] ~ /^[0-9]{4}-[0-9]{2}-[0-9]{2}$/ && p[4] ~ /^[0-9][0-9]\.seg\.zst$/ \
        && p[3] >= old && p[3] < today) print }' "$list" |
  while IFS=$'\t' read -r size rel; do
    local_size=-1
    [[ -f $dest/events/$rel ]] && local_size=$(wc -c <"$dest/events/$rel" | tr -d ' ')
    [[ $local_size == "$size" ]] || printf '%s\t%s\n' "$size" "$rel"
  done >"$want"

files=$(wc -l <"$want" | tr -d ' ')
need=$(awk -F'\t' '{ s += $1 } END { printf "%d", s }' "$want")

free=$(df -k "$dest" | awk 'NR == 2 { print $4 * 1024 }')
month_file=$state/downloaded-$month
used=0
[[ -f $month_file ]] && used=$(cat "$month_file")

if ((free - need < min_free * gb)); then
  log "REFUSED: need $need B, free $free B; would leave under ${min_free} GB"
  exit 3
fi
if ((used + need > month_cap * gb)); then
  log "REFUSED: $month downloads $used B + $need B would pass ${month_cap} GB"
  exit 4
fi

if ((files > 0 && dry == 0)); then
  cut -f2 "$want" |
    rsync -a --partial --files-from=- -e 'ssh -o BatchMode=yes' "$host:$remote/" "$dest/events/"
  echo $((used + need)) >"$month_file"
fi

# Prune whole day directories older than the window, only inside <dest>/events.
pruned=0
if ((dry == 0)); then
  while IFS= read -r d; do
    day=$(basename "$d")
    if [[ $day =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}$ && $day < $oldest && $d == "$dest/events/"*/*/"$day" ]]; then
      rm -rf -- "$d" && pruned=$((pruned + 1))
    fi
  done < <(find "$dest/events" -mindepth 3 -maxdepth 3 -type d)
fi

log "${tag}files=$files bytes=$need pruned_days=$pruned window=$oldest..$today month_total=$((used + (dry == 0 ? need : 0)))"
