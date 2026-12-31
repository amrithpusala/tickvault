# Uptime and incident report, 2026-12-23 to 2026-12-30

Source: the VM's Prometheus (scrape every 15 s), read over ssh with `infra/scripts/tv-stats.py --daily`;
the per-day, per-feed numbers are in [uptime-daily-2026-12-23_to_12-30.csv](uptime-daily-2026-12-23_to_12-30.csv).
Counters use `increase()` over each UTC day, which extrapolates at the edges and handles the recorder
restart on 12-25, so counts are approximate (about 1%). Uptime is the mean of `tv_feed_connected` over the
samples that exist. 2026-12-23 is a partial day (895 samples, from 20:18 UTC, when the recorder was deployed);
every later day has the full 5,760.

## Totals, 8 days (7.2 days of recording)

- Book updates recorded: about 961 million across the six feeds.
- Feed uptime: 99.995% (sample-weighted mean over all feeds). The lowest day for any feed was 99.983%, which is one missed 15 s sample.
- Kraken CRC32 checks: about 215 million, 0 failures.
- Sequence gaps, resyncs, dropped items: 0, 0, 0.
- Reconnects: 103 across the six feeds, none followed by a gap or resync.

## Per feed

| feed | updates (M) | reconnects | gaps | resyncs | dropped | Kraken checks (M) | failures |
|---|---:|---:|---:|---:|---:|---:|---:|
| coinbase BTC-USD | 210.6 | 15 | 0 | 0 | 0 | 0.0 | 0 |
| coinbase ETH-USD | 134.7 | 14 | 0 | 0 | 0 | 0.0 | 0 |
| kraken BTC/USD | 195.5 | 14 | 0 | 0 | 0 | 111.6 | 0 |
| kraken ETH/USD | 171.5 | 12 | 0 | 0 | 0 | 103.4 | 0 |
| okx BTC-USDT | 145.0 | 25 | 0 | 0 | 0 | 0.0 | 0 |
| okx ETH-USDT | 104.0 | 23 | 0 | 0 | 0 | 0.0 | 0 |

## Per day, all feeds

| day (UTC) | updates (M) | reconnects | gaps | mean uptime % |
|---|---:|---:|---:|---:|
| 2026-12-23 | 19.1 | 4 | 0 | 100.000 |
| 2026-12-24 | 158.8 | 17 | 0 | 99.994 |
| 2026-12-25 | 134.4 | 20 | 0 | 99.989 |
| 2026-12-26 | 101.9 | 6 | 0 | 100.000 |
| 2026-12-27 | 107.5 | 9 | 0 | 100.000 |
| 2026-12-28 | 145.2 | 10 | 0 | 99.997 |
| 2026-12-29 | 145.6 | 21 | 0 | 99.989 |
| 2026-12-30 | 149.0 | 16 | 0 | 99.994 |

## Incidents

**2026-12-25 06:19 UTC, recorder restarted by an OS upgrade (about 6 s of no recording).**
`unattended-upgrades` upgraded `libc6`, `libc-bin` and `locales` at 06:18:55; the daemon restarts that
follow killed the Docker/containerd event stream, Docker stopped the recorder container (exit 137,
SIGKILL after 2 s) and systemd restarted it 5 s later (`Restart=always`, `RestartSec=5`). All six feeds
reconnected within 2 s of the start; no checksum failure, gap or resync followed. Every counter reset at
that restart, which is why the recorder's own counters only start on 12-25. Found by reading the journal
(read-only) on 12-31; it was first noticed as an unexplained `ActiveEnterTimestamp` in the daily check and
wrongly assumed to be a manual restart. It has not recurred: the 12-31 06:19 UTC run upgraded `libsqlite3` and `rsyslog` without touching the
recorder.
Risk: any upgrade that restarts Docker restarts the recorder with a few seconds of missing data. A real fix
(`needrestart` set to list-only, or a maintenance window) is a VM change and was not made.

**Reconnects (103 in 8 days, 6-21 a day on full days).** The exchanges close long-lived sockets; each reconnect resubscribes
and takes a fresh snapshot. None produced a gap, resync, checksum failure or dropped item.

**Not covered.** Prometheus only sees the VM's own view: a day when the VM or Prometheus is down shows fewer
samples, not lower uptime. There was no such day. Prometheus keeps 15 days, so this export is the durable record
of 12-23 to 12-30; later days are exported by re-running the command.
