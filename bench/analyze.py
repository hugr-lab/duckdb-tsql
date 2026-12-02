#!/usr/bin/env python3
"""Pairs requests with responses in logs/capture.jsonl and writes logs/summary.md:
the surface a TDS server must answer for SQL Server's MSOLEDBSQL linked-server provider."""
import collections
import json
import re
import sys

TM = {0: "TM_GET_DTC_ADDRESS", 1: "TM_PROPAGATE_XACT", 5: "TM_BEGIN_XACT", 6: "TM_PROMOTE_XACT",
      7: "TM_COMMIT_XACT", 8: "TM_ROLLBACK_XACT", 9: "TM_SAVE_XACT"}

path = sys.argv[1] if len(sys.argv) > 1 else "logs/capture.jsonl"
events = [json.loads(l) for l in open(path)]

# pair: per (conn, sid) a FIFO of requests; a response closes the oldest open request
pending = collections.defaultdict(collections.deque)
pairs = []
for e in events:
    m = re.match(r"(\w+)(?:\[sid (\d+)\])?", e["kind"])
    kind, sid = m.group(1), m.group(2)
    key = (e["conn"], sid)
    if e["dir"] == "C>S" and kind in ("SQL_BATCH", "RPC", "TRANS_MGR", "LOGIN7"):
        pending[key].append(e)
    elif e["dir"] == "S>C" and kind == "RESPONSE":
        req = pending[key].popleft() if pending[key] else None
        if req is None and pending[(e["conn"], None)]:
            req = pending[(e["conn"], None)].popleft()
        pairs.append((req, e))


def req_key(req):
    k = req["kind"].split("[")[0]
    if k == "RPC":
        c = req["payload"]["calls"][0]
        name = re.sub(r"^\[\w+\]\.", "[<db>].", c["proc"])
        return "RPC " + name
    if k == "SQL_BATCH":
        sql = req["payload"]["sql"].strip()
        sql = re.sub(r"\"PK__\w+\"|\"ix_\w+\"", "<stat>", sql)
        return "BATCH " + re.sub(r"\s+", " ", sql)[:120]
    if k == "TRANS_MGR":
        return "TRANS_MGR " + TM.get(req["payload"].get("request"), str(req["payload"].get("request")))
    return k


shapes = collections.OrderedDict()
for req, resp in pairs:
    if req is None:
        continue
    key = req_key(req)
    toks = resp["payload"]["tokens"]
    sets, cur = [], None
    for t in toks:
        if t["tok"] == "COLMETADATA":
            cur = {"cols": t["cols"], "rows": []}
            sets.append(cur)
        elif t["tok"] == "ROW" and cur is not None and len(cur["rows"]) < 3:
            cur["rows"].append(t["values"])
    other = sorted({t["tok"] for t in toks if t["tok"] not in ("COLMETADATA", "ROW")})
    errs = [f"{t['number']}: {t['msg']}" for t in toks if t["tok"] == "ERROR"]
    retvals = [f"{t['param']} {t['type']}={t['value']}" for t in toks if t["tok"] == "RETURNVALUE"]
    entry = shapes.setdefault(key, {"count": 0, "scenarios": set(), "example": req, "sets": sets,
                                    "other": other, "errors": errs, "retvals": retvals})
    entry["count"] += 1
    entry["scenarios"].add(req["scenario"])
    if not entry["sets"] and sets:
        entry["sets"] = sets

out = ["# MSOLEDBSQL linked server: what the remote server is asked", "",
       f"Source: `{path}`, {len(pairs)} request/response pairs.", ""]
for key, s in shapes.items():
    out.append(f"## {key}")
    out.append(f"- seen {s['count']}× in: {', '.join(sorted(s['scenarios']))}")
    req = s["example"]
    if req["kind"].startswith("RPC"):
        for c in req["payload"]["calls"]:
            ps = ", ".join(f"{p['name'] or '?'} {p['type']}{' OUT' if p['status'] & 1 else ''}={str(p['value'])[:60]!r}"
                           for p in c["params"])
            out.append(f"- call: `{c['proc']}({ps})` flags={c['flags']}")
    elif req["kind"].startswith("TRANS_MGR"):
        out.append(f"- payload: `{json.dumps(req['payload'])[:200]}`")
    if s["retvals"]:
        out.append(f"- return values: {'; '.join(s['retvals'])}")
    for i, rs in enumerate(s["sets"]):
        out.append(f"- result set {i + 1}: " + " | ".join(f"`{c}`" for c in rs["cols"]))
        for r in rs["rows"]:
            out.append("    - " + json.dumps(r, ensure_ascii=False, default=str)[:400])
    out.append(f"- other tokens: {', '.join(s['other'])}")
    if s["errors"]:
        out.append(f"- errors: {'; '.join(s['errors'])}")
    out.append("")

open("logs/summary.md", "w").write("\n".join(out))
print(f"{len(shapes)} distinct requests -> logs/summary.md")
