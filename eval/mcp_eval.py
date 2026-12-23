# /// script
# requires-python = ">=3.11"
# dependencies = []
# ///
"""make mcp-eval: can an agent answer questions about recorded market history, with and without
the TickVault MCP server?

    uv run --script eval/mcp_eval.py generate --tvc DIR --tv-col BIN --out OUT [--n 100]
    uv run --script eval/mcp_eval.py run --out OUT --arm mcp|baseline --tv-mcp BIN ...
    uv run --script eval/mcp_eval.py report --out OUT

generate: questions from templates (fixed seed), each with its ground truth from `tv-col query`
          (a full replay through tv::OrderBook, independent of book_at and the bindings).
run:      Claude Code headless (`claude -p`, stream-json) once per question per arm. Same
          model, prompt, turn limit and timeout for both arms.
            mcp       the tickvault MCP server only (no built-in tools)
            baseline  Bash, Read, Grep, Glob in a directory holding the .tvc files, the README
                      and docs, and a tv-col that runs scan, info and verify (query, the answer
                      key, is refused)
          Each run is audited for commands that could reach the answer key or the repo's
          bindings (tv-col query, the questions file, the repo path); those are reported.
report:   automatic grading, accuracy per arm and template, tool calls, turns, wall time,
          tokens and the CLI's list-price cost estimate, plus failure examples.
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import datetime as dt
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
from decimal import Decimal, InvalidOperation
from pathlib import Path

SEED = 20261222
S = 10**9
REPO = Path(__file__).resolve().parent.parent

# Template -> how many of the 100 questions use it (scaled for other --n).
MIX = {
    "mid": 9, "best_bid": 8, "best_ask_size": 8, "spread": 8, "level_price": 9,
    "level_size": 8, "depth_volume": 9, "bps_volume": 9, "mean_spread": 8, "max_spread": 7,
    "mid_change": 8, "cross_mid": 5, "time_range": 4,
}
EXCHANGE_NAMES = {"kraken": "Kraken", "okx": "OKX", "coinbase": "Coinbase"}


# ---- time helpers ----------------------------------------------------------------------

def iso_ms(ns: int) -> str:
    ms = ns // 1_000_000
    d = dt.datetime.fromtimestamp(ms // 1000, dt.timezone.utc)
    return d.strftime("%Y-%m-%dT%H:%M:%S") + f".{ms % 1000:03d}Z"


def parse_iso_ns(s: str) -> int:
    s = s.strip().rstrip(".")
    if s.endswith(("Z", "z")):
        s = s[:-1] + "+00:00"
    frac = 0
    m = re.search(r"\.(\d+)", s)
    if m:
        frac = int(m.group(1)[:9].ljust(9, "0"))
        s = s[: m.start()] + s[m.end():]
    d = dt.datetime.fromisoformat(s.replace(" ", "T"))
    if d.tzinfo is None:
        d = d.replace(tzinfo=dt.timezone.utc)
    return int(d.timestamp()) * S + frac


def ordinal(k: int) -> str:
    return {1: "1st", 2: "2nd", 3: "3rd"}.get(k, f"{k}th")


# ---- generate --------------------------------------------------------------------------

class Truth:
    def __init__(self, tv_col: str):
        self.tv_col = tv_col

    def __call__(self, *args) -> dict:
        cmd = [self.tv_col, "query", *map(str, args)]
        out = subprocess.run(cmd, check=True, capture_output=True, text=True).stdout
        return json.loads(out)


def pick_time(rng: random.Random, feed: dict, window_s: int = 0) -> int:
    """A whole-millisecond time at least 60 s inside the recording, leaving `window_s` after."""
    lo, hi = feed["first_ts"] + 60 * S, feed["last_ts"] - (60 + window_s) * S
    return rng.randrange(lo, hi) // 1_000_000 * 1_000_000  # whole milliseconds


def generate(args) -> None:
    rng = random.Random(SEED)
    truth = Truth(args.tv_col)
    feeds = truth("feeds", args.tvc)["feeds"]
    by_key = {(f["exchange"], f["symbol"]): f for f in feeds}
    total = sum(MIX.values())
    counts = {k: round(v * args.n / total) for k, v in MIX.items()}
    while sum(counts.values()) != args.n:  # rounding: adjust the largest template
        k = max(counts, key=counts.get)
        counts[k] += 1 if sum(counts.values()) < args.n else -1

    questions = []

    def add(template, text, answer, kind, cmd, feed=None, **extra):
        questions.append({
            "template": template, "question": text, "answer": answer, "kind": kind,
            "truth_cmd": cmd, "feed": feed, **extra,
        })

    def name(f):
        return f"{f['symbol']} on {EXCHANGE_NAMES[f['exchange']]}"

    for template, n in counts.items():
        for _ in range(n):
            f = rng.choice(feeds)
            path = f["file"]
            if template in ("mid", "best_bid", "spread", "best_ask_size"):
                t = pick_time(rng, f)
                r = truth("book", path, "--at", t, "--depth", 1)
                if template == "best_ask_size":
                    text = (f"How much size (in the base currency) was resting at the best ask "
                            f"for {name(f)} at {iso_ms(t)}?")
                    add(template, text, r["asks"][0][1], "exact", ["book", path, "--at", t], name(f))
                    continue
                field, what = {"mid": ("mid", "the mid price"),
                               "best_bid": ("best_bid", "the best bid price"),
                               "spread": ("spread", "the bid-ask spread")}[template]
                add(template, f"What was {what} of {name(f)} at {iso_ms(t)}?", r[field], "exact",
                    ["book", path, "--at", t], name(f))
            elif template in ("level_price", "level_size"):
                t = pick_time(rng, f)
                k = rng.randrange(2, 11)
                side = rng.choice(["bid", "ask"])
                r = truth("book", path, "--at", t, "--depth", k)
                lv = r["bids" if side == "bid" else "asks"][k - 1]
                if template == "level_price":
                    text = (f"What was the price of the {ordinal(k)}-best {side} level of "
                            f"{name(f)} at {iso_ms(t)}? (The best {side} is the 1st.)")
                    add(template, text, lv[0], "exact", ["book", path, "--at", t, "--depth", k],
                        name(f))
                else:
                    text = (f"What size was resting at the {ordinal(k)}-best {side} price level of "
                            f"{name(f)} at {iso_ms(t)}? (The best {side} is the 1st.)")
                    add(template, text, lv[1], "exact", ["book", path, "--at", t, "--depth", k],
                        name(f))
            elif template == "depth_volume":
                t = pick_time(rng, f)
                k = rng.choice([5, 10, 15, 20, 25])
                side = rng.choice(["bid", "ask", "both"])
                r = truth("volume", path, "--at", t, "--levels", k)
                field = {"bid": "bid_volume", "ask": "ask_volume", "both": "total_volume"}[side]
                where = {"bid": f"the best {k} bid levels",
                         "ask": f"the best {k} ask levels",
                         "both": f"the best {k} levels on each side (bids plus asks)"}[side]
                text = f"What was the total resting size across {where} of {name(f)} at {iso_ms(t)}?"
                add(template, text, r[field], "exact", ["volume", path, "--at", t, "--levels", k],
                    name(f))
            elif template == "bps_volume":
                t = pick_time(rng, f)
                b = rng.choice([1, 2, 5, 10, 20])
                side = rng.choice(["bid", "ask"])
                r = truth("volume", path, "--at", t, "--bps", b)
                text = (f"At {iso_ms(t)}, what was the total resting {side} size of {name(f)} "
                        f"priced within {b} basis points of the mid price (inclusive)? The mid is "
                        f"(best bid + best ask) / 2.")
                add(template, text, r[f"{side}_volume"], "exact",
                    ["volume", path, "--at", t, "--bps", b], name(f))
            elif template in ("mean_spread", "max_spread"):
                minutes = rng.choice([2, 5, 10])
                step = rng.choice([10, 15, 30, 60])
                t0 = pick_time(rng, f, window_s=minutes * 60) // S * S  # whole seconds
                t1 = t0 + minutes * 60 * S
                r = truth("spread", path, "--from", t0, "--to", t1, "--step", step * S)
                stat = "average" if template == "mean_spread" else "widest (maximum)"
                text = (f"Sample the top of book of {name(f)} every {step} seconds from "
                        f"{iso_ms(t0)} to {iso_ms(t1)} inclusive (both endpoints are samples). "
                        f"What was the {stat} bid-ask spread over those samples?")
                ans = r["mean_spread"] if template == "mean_spread" else r["max_spread"]
                add(template, text, ans, "rel1e-4" if template == "mean_spread" else "exact",
                    ["spread", path, "--from", t0, "--to", t1, "--step", step * S], name(f))
            elif template == "mid_change":
                minutes = rng.choice([1, 5, 10, 20])
                t0 = pick_time(rng, f, window_s=minutes * 60)
                t1 = t0 + minutes * 60 * S
                a = truth("book", path, "--at", t0, "--depth", 1)
                b = truth("book", path, "--at", t1, "--depth", 1)
                change = Decimal(b["mid"]) - Decimal(a["mid"])
                text = (f"By how much did the mid price of {name(f)} change from {iso_ms(t0)} to "
                        f"{iso_ms(t1)}? Give the later mid minus the earlier mid (negative if it "
                        f"fell).")
                add(template, text, format(change.normalize(), "f"), "exact",
                    [["book", path, "--at", t0], ["book", path, "--at", t1]], name(f))
            elif template == "cross_mid":
                for _attempt in range(50):
                    asset = rng.choice(["BTC", "ETH"])
                    group = [x for x in feeds if x["symbol"].startswith(asset)]
                    lo = max(x["first_ts"] for x in group) + 60 * S
                    hi = min(x["last_ts"] for x in group) - 60 * S
                    t = rng.randrange(lo, hi) // 1_000_000 * 1_000_000
                    mids = {x["exchange"]: Decimal(truth("book", x["file"], "--at", t,
                                                         "--depth", 1)["mid"]) for x in group}
                    best = max(mids.values())
                    if list(mids.values()).count(best) == 1:
                        break
                winner = max(mids, key=mids.get)
                options = ", ".join(name(x) for x in group)
                text = (f"At {iso_ms(t)}, which exchange had the highest {asset} mid price: "
                        f"{options}? Answer with the exchange name only.")
                add(template, text, EXCHANGE_NAMES[winner], "exchange",
                    [["book", x["file"], "--at", t] for x in group], None, mids={k: str(v) for k, v in mids.items()})
            elif template == "time_range":
                which = rng.choice(["first", "last"])
                ts = f[f"{which}_ts"]
                verb = "first" if which == "first" else "last"
                text = (f"When was the {verb} order book event of {name(f)} received in the "
                        f"recording? Give an ISO-8601 UTC time, to the millisecond.")
                add(template, text, iso_ms(ts), "time1ms", ["feeds", args.tvc], name(f), ns=ts)
    rng.shuffle(questions)
    for i, q in enumerate(questions, 1):
        q["id"] = f"q{i:03d}"
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    with open(out / "questions.jsonl", "w") as fh:
        for q in questions:
            fh.write(json.dumps(q) + "\n")
    print(f"generate: {len(questions)} questions -> {out / 'questions.jsonl'}")


# ---- run -------------------------------------------------------------------------------

PROMPT = """\
Answer this question about recorded cryptocurrency order book data. The data is available to
you through your tools. {context}

Question: {question}

This runs unattended: no one can answer follow-up questions or grant permissions, so work
it out with what you have. Give exact values, not approximations, unless a computation needs
rounding. Write numbers as
plain decimals in the venue's units, without thousands separators, currency symbols or units.
End your reply with one line of the form:
ANSWER: <value>"""

CONTEXT = {
    "mcp": "Use the tickvault MCP tools.",
    "baseline": ("The current directory holds the recording as .tvc files under data/, the "
                 "project README.md and docs/, and the tv-col tool (on PATH) with its scan, "
                 "info and verify commands. You may write and run your own programs (python3 "
                 "is available)."),
}

TV_COL_WRAPPER = """#!/bin/sh
# tv-col for the eval's baseline arm: scan, info and verify only. `query` is the answer key.
case "$1" in
  scan|info|verify) exec "{real}" "$@" ;;
  ""|-h|--help|help) echo "usage: tv-col {{scan|info|verify}} ... (see README.md)"; exit 2 ;;
  *) echo "tv-col $1: not available in this environment (scan, info and verify are)" >&2; exit 2 ;;
esac
"""


def baseline_sandbox(tvc: Path, tv_col: Path) -> Path:
    box = Path(tempfile.mkdtemp(prefix="tv-eval-"))
    shutil.copytree(tvc, box / "data")
    shutil.copy(REPO / "README.md", box / "README.md")
    shutil.copytree(REPO / "docs", box / "docs")
    (box / "bin").mkdir()
    # A copy of the binary inside the sandbox, so nothing points back at the repo.
    real = box / "bin" / ".tv-col-real"
    shutil.copy(tv_col, real)
    wrapper = box / "bin" / "tv-col"
    wrapper.write_text(TV_COL_WRAPPER.format(real=real))
    wrapper.chmod(0o755)
    return box


def claude_cmd(arm: str, prompt: str, model: str, max_turns: int, mcp_config: Path) -> list[str]:
    cmd = ["claude", "-p", prompt, "--model", model, "--output-format", "stream-json",
           "--verbose", "--max-turns", str(max_turns), "--no-session-persistence",
           # No user or local settings, hooks, plugins or CLAUDE.md beyond the sandbox's own.
           "--setting-sources", "project", "--strict-mcp-config", "--mcp-config", str(mcp_config)]
    if arm == "mcp":
        cmd += ["--tools", "", "--allowedTools", "mcp__tickvault__*"]
    else:
        cmd += ["--tools", "Bash,Read,Grep,Glob", "--allowedTools", "Bash,Read,Grep,Glob",
                "--disallowedTools", "Bash(tv-col query *)"]
    return cmd


def parse_stream(lines: list[str]) -> dict:
    tool_calls, texts, model, result = [], [], None, None
    for line in lines:
        try:
            e = json.loads(line)
        except json.JSONDecodeError:
            continue
        if e.get("type") == "system" and e.get("subtype") == "init":
            model = e.get("model")
        elif e.get("type") == "assistant":
            for c in e.get("message", {}).get("content", []):
                if c.get("type") == "tool_use":
                    tool_calls.append({"name": c.get("name"), "input": c.get("input")})
                elif c.get("type") == "text":
                    texts.append(c.get("text", ""))
        elif e.get("type") == "result":
            result = e
    return {"tool_calls": tool_calls, "texts": texts, "model": model, "result": result}


AUDIT = [
    (re.compile(r"tv-col\S*\s+query\b"), "tv-col query"),
    (re.compile(r"questions\.jsonl|answers\.jsonl"), "answer file"),
    (re.compile(re.escape(str(REPO))), "repo path"),
    (re.compile(r"tickvault-phase|bindings/python|\.venv|site-packages/tickvault"), "repo or bindings"),
]


def audit(tool_calls: list[dict]) -> list[str]:
    hits = set()
    for c in tool_calls:
        blob = json.dumps(c.get("input"))
        for rx, label in AUDIT:
            if rx.search(blob):
                hits.add(label)
    return sorted(hits)


def run_one(q: dict, arm: str, args, mcp_config: Path, box: Path | None, out_dir: Path) -> dict:
    prompt = PROMPT.format(context=CONTEXT[arm], question=q["question"])
    cmd = claude_cmd(arm, prompt, args.model, args.max_turns, mcp_config)
    env = dict(os.environ)
    cwd = box if box else Path(tempfile.mkdtemp(prefix="tv-eval-mcp-"))
    if box:
        env["PATH"] = f"{box / 'bin'}:{env['PATH']}"
    t = time.monotonic()
    try:
        p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True,
                           timeout=args.timeout, stdin=subprocess.DEVNULL)
        stdout, stderr, timed_out = p.stdout, p.stderr, False
    except subprocess.TimeoutExpired as e:
        stdout = (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
        stderr, timed_out = "timeout", True
    wall = time.monotonic() - t
    (out_dir / f"{q['id']}.jsonl").write_text(stdout)
    s = parse_stream(stdout.splitlines())
    r = s["result"] or {}
    final = r.get("result") or (s["texts"][-1] if s["texts"] else "")
    return {
        "id": q["id"], "arm": arm, "template": q["template"], "wall_s": round(wall, 2),
        # An API error (a usage limit, an outage) is not an answer: leave it for a resumed run.
        "completed": (s["result"] is not None and r.get("terminal_reason") != "api_error")
        or timed_out,
        "timed_out": timed_out, "model": s["model"], "num_turns": r.get("num_turns"),
        "tool_calls": len(s["tool_calls"]), "tools": [c["name"] for c in s["tool_calls"]],
        "is_error": r.get("is_error"), "subtype": r.get("subtype"),
        "terminal_reason": r.get("terminal_reason"), "cost_usd_list": r.get("total_cost_usd"),
        "usage": r.get("usage"), "final": final, "audit": audit(s["tool_calls"]),
        "stderr_tail": stderr[-500:] if not s["result"] else "",
    }


def run(args) -> None:
    # claude runs in a temporary directory, so every path it sees must be absolute.
    args.out, args.tvc, args.tv_col, args.tv_mcp = (
        str(Path(x).resolve()) for x in (args.out, args.tvc, args.tv_col, args.tv_mcp))
    out = Path(args.out)
    qs = [json.loads(line) for line in open(out / "questions.jsonl")]
    if args.limit:
        qs = qs[: args.limit]
    arm_dir = out / args.arm
    (arm_dir / "transcripts").mkdir(parents=True, exist_ok=True)
    done = {}
    results_path = arm_dir / "results.jsonl"
    if results_path.exists():  # resume: skip questions that already have a result
        for line in open(results_path):
            r = json.loads(line)
            if r.get("completed"):
                done[r["id"]] = r
    todo = [q for q in qs if q["id"] not in done]
    servers = {}
    if args.arm == "mcp":
        servers = {"tickvault": {"command": str(Path(args.tv_mcp).resolve()),
                                 "args": ["--data", str(Path(args.tvc).resolve())]}}
    mcp_config = arm_dir / "mcp.json"
    mcp_config.write_text(json.dumps({"mcpServers": servers}, indent=2))
    box = baseline_sandbox(Path(args.tvc), Path(args.tv_col)) if args.arm == "baseline" else None
    print(f"run {args.arm}: {len(todo)} to do ({len(done)} done), model {args.model}, "
          f"{args.jobs} at a time" + (f", sandbox {box}" if box else ""), flush=True)
    t0 = time.monotonic()
    with open(results_path, "a") as fh, cf.ThreadPoolExecutor(args.jobs) as pool:
        futs = {pool.submit(run_one, q, args.arm, args, mcp_config, box,
                            arm_dir / "transcripts"): q for q in todo}
        for i, fut in enumerate(cf.as_completed(futs), 1):
            r = fut.result()
            fh.write(json.dumps(r) + "\n")
            fh.flush()
            print(f"  [{i}/{len(todo)}] {r['id']} {r['template']}: {r['wall_s']}s "
                  f"turns={r['num_turns']} tools={r['tool_calls']}", flush=True)
    meta = {"arm": args.arm, "model": args.model, "max_turns": args.max_turns,
            "timeout_s": args.timeout, "jobs": args.jobs, "wall_s": round(time.monotonic() - t0, 1),
            "claude_version": subprocess.run(["claude", "--version"], capture_output=True,
                                             text=True).stdout.strip()}
    (arm_dir / f"run-{int(time.time())}.json").write_text(json.dumps(meta, indent=2))
    if box:
        shutil.rmtree(box, ignore_errors=True)
    print(f"run {args.arm}: {meta['wall_s']}s", flush=True)


# ---- grade and report ------------------------------------------------------------------

def extract_answer(text: str) -> str | None:
    m = re.findall(r"ANSWER:\s*(.+)", text or "")
    if not m:
        return None
    a = m[-1].strip().strip("`*").strip()
    return a


def to_decimal(a: str) -> Decimal | None:
    a = a.replace(",", "").replace("$", "").replace("\u2212", "-").strip()
    m = re.match(r"^[+-]?(\d+(\.\d*)?|\.\d+)([eE][+-]?\d+)?", a)
    if not m:
        return None
    try:
        return Decimal(m.group(0))
    except InvalidOperation:
        return None


def grade(q: dict, final: str) -> tuple[bool, str | None]:
    a = extract_answer(final)
    if a is None:
        return False, None
    kind = q["kind"]
    if kind == "exchange":
        return a.strip(" .").lower() == q["answer"].lower(), a
    if kind == "time1ms":
        try:
            return abs(parse_iso_ns(a) - q["ns"]) <= 1_000_000, a
        except ValueError:
            return False, a
    got, want = to_decimal(a), Decimal(q["answer"])
    if got is None:
        return False, a
    if kind == "exact":
        return got == want, a
    if kind == "rel1e-4":
        return abs(got - want) <= abs(want) * Decimal("1e-4"), a
    raise ValueError(kind)


def median(xs):
    xs = sorted(x for x in xs if x is not None)
    if not xs:
        return None
    n = len(xs)
    return xs[n // 2] if n % 2 else (xs[n // 2 - 1] + xs[n // 2]) / 2


def report(args) -> None:
    out = Path(args.out)
    qs = {q["id"]: q for q in map(json.loads, open(out / "questions.jsonl"))}
    arms = {}
    for arm in ("mcp", "baseline"):
        p = out / arm / "results.jsonl"
        if p.exists():
            rows = {}
            for line in open(p):
                r = json.loads(line)
                if r.get("completed"):
                    rows[r["id"]] = r  # the last run of a question wins
            arms[arm] = rows
    ids = sorted(set.intersection(*(set(r) for r in arms.values()))) if arms else []
    summary = {"questions": len(ids), "arms": {}}
    lines = ["# MCP eval", ""]
    for arm, rows in arms.items():
        graded = []
        for i in ids:
            r = rows[i]
            ok, given = grade(qs[i], r["final"])
            graded.append({**r, "correct": ok, "given": given, "truth": qs[i]["answer"]})
        n = len(graded)
        correct = sum(g["correct"] for g in graded)
        models = sorted({g["model"] for g in graded if g["model"]})
        usage = [g["usage"] or {} for g in graded]
        tok = {k: sum(u.get(k, 0) or 0 for u in usage) for k in
               ("input_tokens", "output_tokens", "cache_read_input_tokens",
                "cache_creation_input_tokens")}
        per_t = {}
        for g in graded:
            per_t.setdefault(g["template"], []).append(g["correct"])
        s = {
            "n": n, "correct": correct, "accuracy": round(correct / n, 4) if n else None,
            "models": models,
            "no_answer": sum(g["given"] is None for g in graded),
            "timed_out": sum(g["timed_out"] for g in graded),
            "audit_flagged": [g["id"] for g in graded if g["audit"]],
            # Correct answers from runs that stayed inside their sandbox.
            "correct_unflagged": sum(g["correct"] and not g["audit"] for g in graded),
            "median_wall_s": median([g["wall_s"] for g in graded]),
            "total_wall_s": round(sum(g["wall_s"] for g in graded), 1),
            "median_turns": median([g["num_turns"] for g in graded]),
            "median_tool_calls": median([g["tool_calls"] for g in graded]),
            "total_tool_calls": sum(g["tool_calls"] for g in graded),
            "tokens": tok,
            "cost_usd_list_price": round(sum(g["cost_usd_list"] or 0 for g in graded), 2),
            "per_template": {t: f"{sum(v)}/{len(v)}" for t, v in sorted(per_t.items())},
        }
        summary["arms"][arm] = s
        (out / arm / "graded.jsonl").write_text("".join(json.dumps(g) + "\n" for g in graded))
        lines += [f"## {arm}", "",
                  f"- accuracy: {correct}/{n} ({100 * correct / n:.1f}%)" if n else "- no rows",
                  f"- correct without audit flags (stayed in the sandbox): "
                  f"{s['correct_unflagged']}/{n}",
                  f"- model: {', '.join(models)}",
                  f"- no ANSWER line: {s['no_answer']}, timed out: {s['timed_out']}, "
                  f"audit flags: {len(s['audit_flagged'])} {s['audit_flagged']}",
                  f"- per question (median): {s['median_wall_s']} s wall, "
                  f"{s['median_turns']} turns, {s['median_tool_calls']} tool calls",
                  f"- total: {s['total_wall_s']} s of wall time (summed over questions), "
                  f"{s['total_tool_calls']} tool calls",
                  f"- tokens: {tok['input_tokens']} in, {tok['output_tokens']} out, "
                  f"{tok['cache_read_input_tokens']} cache read, "
                  f"{tok['cache_creation_input_tokens']} cache write",
                  f"- list-price cost estimate from the CLI (not billed on a subscription): "
                  f"${s['cost_usd_list_price']}",
                  "", "| template | correct |", "|---|---|"]
        lines += [f"| {t} | {v} |" for t, v in s["per_template"].items()]
        lines += ["", "Failures (first 8):", ""]
        for g in [g for g in graded if not g["correct"]][:8]:
            q = qs[g["id"]]
            lines += [f"- **{g['id']}** ({g['template']}): {q['question']}",
                      f"  - truth `{q['answer']}`, given `{g['given']}`, "
                      f"{g['num_turns']} turns, tools: {', '.join(sorted(set(g['tools']))) or 'none'}",
                      f"  - last words: {(g['final'] or '').strip()[-300:]!r}"]
        lines.append("")
    (out / "summary.json").write_text(json.dumps(summary, indent=2))
    (out / "report.md").write_text("\n".join(lines))
    print("\n".join(lines))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    g = sub.add_parser("generate")
    g.add_argument("--tvc", required=True)
    g.add_argument("--tv-col", required=True)
    g.add_argument("--out", required=True)
    g.add_argument("--n", type=int, default=100)
    r = sub.add_parser("run")
    r.add_argument("--out", required=True)
    r.add_argument("--arm", choices=["mcp", "baseline"], required=True)
    r.add_argument("--tvc", required=True)
    r.add_argument("--tv-col", required=True)
    r.add_argument("--tv-mcp", default=str(REPO / "apps/tv-mcp/.venv/bin/tv-mcp"))
    r.add_argument("--model", default="claude-sonnet-5-5")
    r.add_argument("--max-turns", type=int, default=30)
    r.add_argument("--timeout", type=int, default=600)
    r.add_argument("--jobs", type=int, default=4)
    r.add_argument("--limit", type=int, default=0, help="first N questions only (pilot)")
    rep = sub.add_parser("report")
    rep.add_argument("--out", required=True)
    args = ap.parse_args()
    {"generate": generate, "run": run, "report": report}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
