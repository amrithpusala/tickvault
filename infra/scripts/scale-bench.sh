#!/usr/bin/env bash
# Scale benchmark on synced multi-day Azure data: decompress N whole days of .seg.zst into a
# scratch dir, run `make eval` and `make bench` on it, then delete the scratch dir.
#
#   infra/scripts/scale-bench.sh [--days "2026-12-28 2026-12-29"] [--dry-run]
#
# Env: TV_SYNC_DEST (default ~/tickvault-data), TV_SCRATCH (default ~/tickvault-scale-scratch),
#      TV_SYNC_MIN_FREE_GB (default 20, the free-space floor), TV_OUT_FACTOR (default 0.35:
#      eval/bench outputs as a fraction of the decompressed size, used for the space check).
# The source dir is only read. The scratch dir must be outside the source dir and is removed on
# exit, including on error or Ctrl-C. Refuses if free space minus the estimate is under the floor.
set -euo pipefail

SRC=${TV_SYNC_DEST:-$HOME/tickvault-data}
SCRATCH=${TV_SCRATCH:-$HOME/tickvault-scale-scratch}
FLOOR_GB=${TV_SYNC_MIN_FREE_GB:-20}
OUT_FACTOR=${TV_OUT_FACTOR:-0.35}
DAYS=""
DRY=0
while [[ $# -gt 0 ]]; do
  case $1 in
    --days) DAYS=$2; shift 2 ;;
    --dry-run) DRY=1; shift ;;
    *) echo "usage: $0 [--days \"D1 D2\"] [--dry-run]" >&2; exit 2 ;;
  esac
done

case "$(cd "$(dirname "$SCRATCH")" && pwd)/$(basename "$SCRATCH")" in
  "$SRC"|"$SRC"/*) echo "scratch must be outside $SRC" >&2; exit 2 ;;
esac
[[ -d $SRC/events ]] || { echo "no $SRC/events" >&2; exit 2; }

if [[ -z $DAYS ]]; then   # the two newest complete days that have all six feeds
  DAYS=$(ls "$SRC"/events/*/*/ | grep -E '^[0-9]{4}-' | sort | uniq -c | awk '$1>=6{print $2}' | tail -2 | tr '\n' ' ')
fi
[[ -n $DAYS ]] || { echo "no complete days under $SRC/events" >&2; exit 2; }

FILES=()
for d in $DAYS; do
  while IFS= read -r f; do FILES+=("$f"); done < <(find "$SRC/events" -path "*/$d/*" -name '*.seg.zst' | sort)
done
[[ ${#FILES[@]} -gt 0 ]] || { echo "no .seg.zst files for: $DAYS" >&2; exit 2; }

# Uncompressed size from the zstd frame headers (no decompression).
RAW=$(zstd -l -q "${FILES[@]}" 2>/dev/null | awk '{u=$5; m=$6; if (m=="KiB") u*=1024; else if (m=="MiB") u*=1048576; else if (m=="GiB") u*=1073741824; s+=u} END{printf "%d", s}')
if [[ -z $RAW || $RAW -eq 0 ]]; then RAW=$(( $(du -sk "${FILES[@]}" | awk '{s+=$1} END{print s*1024}') * 8 )); fi
NEED=$(awk -v r="$RAW" -v f="$OUT_FACTOR" 'BEGIN{printf "%d", r*(1+f)}')
FREE=$(df -k "$(dirname "$SCRATCH")" | awk 'NR==2{print $4*1024}')
FLOOR=$(( FLOOR_GB * 1073741824 ))
gb() { awk -v b="$1" 'BEGIN{printf "%.1f", b/1073741824}'; }
echo "days: $DAYS| files: ${#FILES[@]} | decompressed: $(gb "$RAW") GB | need with outputs: $(gb "$NEED") GB | free: $(gb "$FREE") GB | floor: $FLOOR_GB GB"
if (( FREE - NEED < FLOOR )); then echo "refusing: free space minus the need is under the floor" >&2; exit 3; fi
(( DRY )) && { echo "dry run: nothing written"; exit 0; }

cleanup() { rm -rf "$SCRATCH"; echo "scratch removed"; }
trap cleanup EXIT
trap 'exit 130' INT TERM
rm -rf "$SCRATCH"; mkdir -p "$SCRATCH/events"

for f in "${FILES[@]}"; do
  rel=${f#"$SRC"/events/}
  mkdir -p "$SCRATCH/events/$(dirname "$rel")"
  zstd -d -q -o "$SCRATCH/events/${rel%.zst}" "$f"
  # Re-check the floor as we go: the decompressed tree grows by gigabytes.
  cur=$(df -k "$(dirname "$SCRATCH")" | awk 'NR==2{print $4*1024}')
  (( cur > FLOOR )) || { echo "free space hit the floor while staging; aborting" >&2; exit 3; }
done

cd "$(dirname "$0")/../.."
export VCPKG_ROOT=${VCPKG_ROOT:-$HOME/vcpkg}
make eval DATA="$SCRATCH"
make bench DATA="$SCRATCH"
