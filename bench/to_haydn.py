#!/usr/bin/env python3
"""Convert one bench/measure.sh JSON into a Haydn measurement set (agent-executed).

  to_haydn.py MEASURE.json --id ID --variant NAME --role baseline|candidate \
      --protocol-version N --subject TREE [--phase exploratory|confirmation] \
      [--round R] [--attempt A] [--verified EVIDENCE] > set.json

latencies.succeeded = per-window CPU time of the whole stack in microseconds
(one value per 1 s window; matches protocols panel-cpu-us / lights-cpu-us).
Correctness stays "unverified" unless --verified gives the owner-confirmed evidence.
"""
import argparse
import json
import sys


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("measure")
    ap.add_argument("--id", required=True)
    ap.add_argument("--variant", required=True)
    ap.add_argument("--role", choices=["baseline", "candidate"], required=True)
    ap.add_argument("--phase", choices=["exploratory", "confirmation"], default="exploratory")
    ap.add_argument("--protocol-version", type=int, required=True)
    ap.add_argument("--subject", required=True, help="git tree id of the measured side")
    ap.add_argument("--round", type=int, default=1)
    ap.add_argument("--attempt", default="a1")
    ap.add_argument("--verified", help="evidence that the stack output was correct")
    a = ap.parse_args()

    with open(a.measure) as f:
        m = json.load(f)
    cpu = [int(v) for v in m["cpu_us"]]
    if any(v < 0 for v in cpu):
        print("negative window: cgroup was replaced mid-run", file=sys.stderr)
        return 1
    c = m["counters"]
    ok = c.get("errors", 0) == 0
    out = {
        "id": a.id,
        "variant": a.variant,
        "role": a.role,
        "phase": a.phase,
        "protocol_version": a.protocol_version,
        "subject": a.subject,
        "started_ms": int(m["started_ms"]),
        "finished_ms": int(m["finished_ms"]),
        "conditions": {
            "host": m["host"],
            "cores": str(m["cores"]),
            "command": m["command"],
            "warmup_s": str(m["warmup_s"]),
            "window_s": str(m["window_s"]),
            "load_start": m["load_start"],
            "load_end": m["load_end"],
        },
        "counts": {
            "intended": len(cpu),
            "submitted": len(cpu),
            "succeeded": len(cpu) if ok else 0,
            "failed": 0 if ok else len(cpu),
            "timed_out": 0,
        },
        "counters": {k: int(v) for k, v in c.items()},
        "latencies": {"succeeded": cpu if ok else [], "failed": [] if ok else cpu},
        "series": {"cpu_us": cpu},
        "correctness": (
            {"status": "verified", "evidence": a.verified}
            if a.verified
            else {"status": "unverified", "evidence": "owner has not confirmed panel/lights output for this run"}
        ),
        "obligations": [],
        "estimates": [],
        "tuned_on": [],
        "executed_by": "agent",
        "execution": {
            "round": a.round,
            "attempt_id": a.attempt,
            "machine": {"start": m["host"], "end": m["host"]},
            "runner": "bench/measure.sh",
            "container": "none",
        },
    }
    json.dump(out, sys.stdout, indent=1)
    print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
