#!/bin/bash
# Test sync-from-vm.sh with ssh and rsync replaced by stubs on PATH. The fake "VM" is a directory.
#   infra/scripts/test-sync.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
vm=$t/vm/events dest=$t/dest bin=$t/bin
mkdir -p "$bin" "$dest"

# Fake VM: 10 days of one feed, a still-open .seg today, and a non-segment file.
for day in 2026-12-14 2026-12-17 2026-12-18 2026-12-24; do
  mkdir -p "$vm/kraken/BTC-USD/$day"
  printf 'zstd bytes %s' "$day" >"$vm/kraken/BTC-USD/$day/05.seg.zst"
done
mkdir -p "$vm/kraken/BTC-USD/2026-12-25"
printf 'open' >"$vm/kraken/BTC-USD/2026-12-25/10.seg"
printf 'compressed-early' >"$vm/kraken/BTC-USD/2026-12-25/09.seg.zst"   # today: must be skipped
printf 'x' >"$vm/kraken/BTC-USD/2026-12-24/notes.txt"

# ssh stub: records the command and answers the find; fails on anything that is not a find.
cat >"$bin/ssh" <<S
#!/bin/bash
echo "ssh \$*" >>"$t/calls"
cmd="\${@: -1}"
[[ \$cmd == find* ]] || { echo "unexpected remote command: \$cmd" >&2; exit 9; }
cd "$vm" && find . -type f -name '*.seg.zst' -printf '%s\t%P\n' 2>/dev/null || \
  find . -type f -name '*.seg.zst' | while read -r f; do printf '%s\t%s\n' "\$(wc -c <"\$f" | tr -d ' ')" "\${f#./}"; done
S
# rsync stub: copies the files named on stdin (--files-from=-) and refuses deleting options.
cat >"$bin/rsync" <<S
#!/bin/bash
echo "rsync \$*" >>"$t/calls"
for a in "\$@"; do case \$a in --delete*|--remove-source-files) exit 8;; esac; done
dst="\${@: -1}"
while read -r f; do mkdir -p "\$dst\$(dirname "\$f")"; cp "$vm/\$f" "\$dst\$f"; done
S
chmod +x "$bin/ssh" "$bin/rsync"

export PATH="$bin:$PATH" TV_SYNC_CONFIG=/nonexistent TV_SYNC_HOST=ubuntu@fake TV_SYNC_DEST=$dest TV_TODAY=2026-12-25
fail() { echo "FAIL: $*" >&2; exit 1; }

# An old local day, and a file outside events, to check pruning stays inside the window and tree.
mkdir -p "$dest/events/kraken/BTC-USD/2026-12-01" && echo old >"$dest/events/kraken/BTC-USD/2026-12-01/05.seg.zst"
echo keep >"$dest/other.txt"

# 1. dry run changes nothing.
"$here/sync-from-vm.sh" --dry-run 2>/dev/null
[[ ! -e $dest/events/kraken/BTC-USD/2026-12-24 ]] || fail "dry run copied files"
[[ -d $dest/events/kraken/BTC-USD/2026-12-01 ]] || fail "dry run pruned"

# 2. real run: window is 12-18..12-24 (7 days), so 12-14, 12-17 and today's files are not copied.
"$here/sync-from-vm.sh" 2>/dev/null
for d in 2026-12-18 2026-12-24; do
  [[ -f $dest/events/kraken/BTC-USD/$d/05.seg.zst ]] || fail "missing $d"
done
[[ ! -e $dest/events/kraken/BTC-USD/2026-12-17 && ! -e $dest/events/kraken/BTC-USD/2026-12-14 ]] || fail "copied a day older than the window"
[[ ! -e $dest/events/kraken/BTC-USD/2026-12-25 ]] || fail "copied today"
[[ ! -e $dest/events/kraken/BTC-USD/2026-12-24/notes.txt ]] || fail "copied a non-segment"
[[ ! -e $dest/events/kraken/BTC-USD/2026-12-01 ]] || fail "old local day not pruned"
[[ $(cat "$dest/other.txt") == keep ]] || fail "touched a file outside events"
grep -q 'zstd bytes' "$dest/events/kraken/BTC-USD/2026-12-24/05.seg.zst" || fail "content changed"
[[ $(cat "$dest/.sync-state/downloaded-2026-12") -gt 0 ]] || fail "no bytes logged"

# 3. second run transfers nothing and counts nothing.
before=$(cat "$dest/.sync-state/downloaded-2026-12")
"$here/sync-from-vm.sh" 2>"$t/err"
grep -q 'files=0 bytes=0' "$t/err" || fail "second run was not a no-op: $(cat "$t/err")"
[[ $(cat "$dest/.sync-state/downloaded-2026-12") == "$before" ]] || fail "counted twice"

# 4. refuses when the free-space floor cannot hold (floor set above any real disk).
rm -rf "$dest/events/kraken/BTC-USD/2026-12-24"
rc=0; TV_SYNC_MIN_FREE_GB=100000000 "$here/sync-from-vm.sh" 2>/dev/null || rc=$?
[[ $rc == 3 ]] || fail "free-space floor: rc=$rc"
[[ ! -e $dest/events/kraken/BTC-USD/2026-12-24 ]] || fail "copied despite floor"

# 5. refuses at the monthly cap.
rc=0; TV_SYNC_MONTH_CAP_GB=0 "$here/sync-from-vm.sh" 2>/dev/null || rc=$?
[[ $rc == 4 ]] || fail "month cap: rc=$rc"

# 6. only read-only commands reached the VM.
grep -E '^ssh' "$t/calls" | grep -v ' find ' && fail "non-find ssh call"
grep -E -- '--delete|--remove-source' "$t/calls" && fail "rsync with a deleting option"
echo "sync tests passed"
