#!/usr/bin/env python3
"""TDS logging proxy: client -> proxy -> SQL Server.

Logs every client request (PRELOGIN, LOGIN7 without the password, SQL batch text, RPC name and
parameters) and a summary of every server response (column metadata, the first rows, DONE, errors,
ENVCHANGE). PRELOGIN encryption is rewritten to ENCRYPT_NOT_SUP on both sides so that the session is
plain TDS (lab use only: the client must allow an unencrypted connection, e.g. Encrypt=Optional).

The current scenario name is read from <logdir>/scenario on every message.
Touching <logdir>/kill closes every open client and server connection (FIN), as a front closing idle
connections would; the file is removed once done.
Output: <logdir>/capture.jsonl (structured) and <logdir>/capture.log (readable).
"""
import asyncio
import base64
import datetime
import decimal
import itertools
import json
import os
import re
import ssl
import struct
import sys
import uuid

LISTEN_PORT = int(os.environ.get("LISTEN_PORT", "14330"))
UPSTREAM_HOST = os.environ.get("UPSTREAM_HOST", "tdscap-mssql")
UPSTREAM_PORT = int(os.environ.get("UPSTREAM_PORT", "1433"))
LOGDIR = os.environ.get("LOGDIR", "/cap/logs")
MAX_ROWS = int(os.environ.get("MAX_ROWS", "40"))
LOG_STDOUT = os.environ.get("LOG_STDOUT", "0") == "1"
# TLS toward the client (TDS 7.x: the handshake rides PRELOGIN packets); the upstream stays plain
TLS_CERT = os.environ.get("TLS_CERT", "")
TLS_KEY = os.environ.get("TLS_KEY", "")
# FEDAUTH termination: the proxy completes the client's Entra login itself (as a front would), logs the token's
# claims (never the token) and logs in upstream with its own SQL login
FEDAUTH_STS = os.environ.get("FEDAUTH_STS", "")
FEDAUTH_SPN = os.environ.get("FEDAUTH_SPN", "")
UPSTREAM_USER = os.environ.get("UPSTREAM_USER", "")
UPSTREAM_PASSWORD = os.environ.get("UPSTREAM_PASSWORD", "")
SECRET_RE = re.compile(r"(?i)\b(PASSWORD|SECRET)(\s*=\s*)N?'(?:[^']|'')*'")


def redact(text):
    return SECRET_RE.sub(lambda m: f"{m.group(1)}{m.group(2)}'<redacted>'", text)

PKT_NAMES = {0x01: "SQL_BATCH", 0x03: "RPC", 0x04: "RESPONSE", 0x06: "ATTENTION", 0x07: "BULK_LOAD",
             0x0E: "TRANS_MGR", 0x10: "LOGIN7", 0x11: "SSPI/FEDAUTH", 0x12: "PRELOGIN"}
PROC_IDS = {1: "sp_cursor", 2: "sp_cursoropen", 3: "sp_cursorprepare", 4: "sp_cursorexecute",
            5: "sp_cursorprepexec", 6: "sp_cursorunprepare", 7: "sp_cursorfetch", 8: "sp_cursoroption",
            9: "sp_cursorclose", 10: "sp_executesql", 11: "sp_prepare", 12: "sp_execute",
            13: "sp_prepexec", 14: "sp_prepexecrpc", 15: "sp_unprepare"}
TOKEN_NAMES = {0x81: "COLMETADATA", 0xD1: "ROW", 0xD2: "NBCROW", 0xFD: "DONE", 0xFE: "DONEPROC",
               0xFF: "DONEINPROC", 0xAA: "ERROR", 0xAB: "INFO", 0xAD: "LOGINACK", 0xE3: "ENVCHANGE",
               0x79: "RETURNSTATUS", 0xAC: "RETURNVALUE", 0xA9: "ORDER", 0xA4: "TABNAME", 0xA5: "COLINFO",
               0xAE: "FEATUREEXTACK", 0xED: "SSPI", 0xEE: "FEDAUTHINFO", 0xE4: "SESSIONSTATE",
               0x88: "ALTMETADATA", 0xD3: "ALTROW", 0xA3: "DATACLASSIFICATION"}
FIXED = {0x1F: ("NULL", 0), 0x30: ("tinyint", 1), 0x32: ("bit", 1), 0x34: ("smallint", 2),
         0x38: ("int", 4), 0x3A: ("smalldatetime", 4), 0x3B: ("real", 4), 0x3C: ("money", 8),
         0x3D: ("datetime", 8), 0x3E: ("float", 8), 0x7A: ("smallmoney", 4), 0x7F: ("bigint", 8)}
BYTELEN = {0x24: "uniqueidentifier", 0x26: "intN", 0x37: "decimal_legacy", 0x3F: "numeric_legacy",
           0x68: "bitN", 0x6A: "decimal", 0x6C: "numeric", 0x6D: "floatN", 0x6E: "moneyN",
           0x6F: "datetimeN", 0x2F: "char_legacy", 0x27: "varchar_legacy", 0x2D: "binary_legacy",
           0x25: "varbinary_legacy"}
USHORTLEN = {0xA5: "varbinary", 0xA7: "varchar", 0xAD: "binary", 0xAF: "char", 0xE7: "nvarchar",
             0xEF: "nchar"}
SCALED = {0x29: "time", 0x2A: "datetime2", 0x2B: "datetimeoffset"}
LONGLEN = {0x23: "text", 0x63: "ntext", 0x22: "image"}

conn_ids = itertools.count(1)


def scenario():
    try:
        with open(os.path.join(LOGDIR, "scenario")) as f:
            return f.read().strip()
    except OSError:
        return ""


class ParseError(Exception):
    pass


class Reader:
    def __init__(self, data, pos=0):
        self.d = data
        self.p = pos

    def need(self, n):
        if self.p + n > len(self.d):
            raise ParseError(f"need {n} bytes at {self.p}, have {len(self.d) - self.p}")

    def take(self, n):
        self.need(n)
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def u8(self):
        return self.take(1)[0]

    def u16(self):
        return struct.unpack("<H", self.take(2))[0]

    def u32(self):
        return struct.unpack("<I", self.take(4))[0]

    def i32(self):
        return struct.unpack("<i", self.take(4))[0]

    def u64(self):
        return struct.unpack("<Q", self.take(8))[0]

    def bvarchar(self):
        return self.take(self.u8() * 2).decode("utf-16-le", "replace")

    def usvarchar(self):
        return self.take(self.u16() * 2).decode("utf-16-le", "replace")

    def left(self):
        return len(self.d) - self.p


def collation(r):
    c = r.take(5)
    lcid = c[0] | (c[1] << 8) | ((c[2] & 0x0F) << 16)
    return {"lcid": lcid, "flags": c[2] >> 4 | (c[3] << 4), "sortid": c[4]}


def type_info(r):
    t = r.u8()
    if t in FIXED:
        return {"t": t, "name": FIXED[t][0], "kind": "fixed", "len": FIXED[t][1]}
    if t in BYTELEN:
        ti = {"t": t, "name": BYTELEN[t], "kind": "byte", "max": r.u8()}
        if t in (0x6A, 0x6C, 0x37, 0x3F):
            ti["precision"] = r.u8()
            ti["scale"] = r.u8()
        return ti
    if t == 0x28:
        return {"t": t, "name": "date", "kind": "byte"}
    if t in SCALED:
        return {"t": t, "name": SCALED[t], "kind": "byte", "scale": r.u8()}
    if t in USHORTLEN:
        mx = r.u16()
        ti = {"t": t, "name": USHORTLEN[t], "kind": "plp" if mx == 0xFFFF else "ushort",
              "max": "max" if mx == 0xFFFF else mx}
        if t in (0xA7, 0xAF, 0xE7, 0xEF):
            ti["collation"] = collation(r)
        return ti
    if t in LONGLEN:
        ti = {"t": t, "name": LONGLEN[t], "kind": "long", "max": r.u32()}
        if t in (0x23, 0x63):
            ti["collation"] = collation(r)
        return ti
    if t == 0x62:
        return {"t": t, "name": "sql_variant", "kind": "variant", "max": r.u32()}
    if t == 0xF1:
        ti = {"t": t, "name": "xml", "kind": "plp"}
        if r.u8():
            ti["schema"] = [r.bvarchar(), r.bvarchar(), r.usvarchar()]
        return ti
    if t == 0xF0:
        ti = {"t": t, "name": "udt", "kind": "plp", "max": r.u16()}
        ti["udt"] = [r.bvarchar(), r.bvarchar(), r.bvarchar(), r.usvarchar()]
        return ti
    raise ParseError(f"unknown TYPE_INFO 0x{t:02X}")


def fmt_type(ti):
    n = ti["name"]
    if "precision" in ti:
        return f"{n}({ti['precision']},{ti['scale']})"
    if "scale" in ti:
        return f"{n}({ti['scale']})"
    if ti["kind"] in ("ushort", "plp") and "max" in ti:
        return f"{n}({ti['max']})"
    if ti["kind"] == "byte" and "max" in ti:
        return f"{n}[{ti['max']}]"
    return n


def decode_scalar(ti, b):
    t = ti["t"]
    try:
        if t in (0x30,):
            return b[0]
        if t in (0x32, 0x68):
            return bool(b[0]) if b else None
        if t in (0x34, 0x38, 0x7F, 0x26):
            return int.from_bytes(b, "little", signed=True)
        if t in (0x3B, 0x3E, 0x6D):
            return struct.unpack("<f" if len(b) == 4 else "<d", b)[0]
        if t in (0x6A, 0x6C, 0x37, 0x3F):
            sign = 1 if b[0] else -1
            v = int.from_bytes(b[1:], "little")
            return str(decimal.Decimal(sign * v).scaleb(-ti["scale"]))
        if t == 0x24:
            return str(uuid.UUID(bytes_le=bytes(b)))
        if t in (0xE7, 0xEF, 0x63):
            return b.decode("utf-16-le", "replace")
        if t in (0xA7, 0xAF, 0x23, 0x27, 0x2F):
            return b.decode("cp1252", "replace")
        if t == 0x28:
            return str(datetime.date(1, 1, 1) + datetime.timedelta(days=int.from_bytes(b, "little")))
        if t in (0x3D, 0x6F) and len(b) == 8:
            days, ticks = struct.unpack("<iI", b)
            return str(datetime.datetime(1900, 1, 1) + datetime.timedelta(days=days, milliseconds=ticks * 10 / 3))
        if t == 0x2A:
            sc = ti["scale"]
            tlen = len(b) - 3
            ticks = int.from_bytes(b[:tlen], "little")
            days = int.from_bytes(b[tlen:], "little")
            return str(datetime.datetime(1, 1, 1) + datetime.timedelta(days=days, microseconds=ticks * 10 ** (6 - sc) if sc <= 6 else ticks // 10 ** (sc - 6)))
    except Exception:
        pass
    h = bytes(b).hex()
    return "0x" + (h[:64] + "…" if len(h) > 64 else h)


def read_value(r, ti, rpc=False):
    k = ti["kind"]
    if k == "fixed":
        return decode_scalar(ti, r.take(ti["len"])) if ti["len"] else None
    if k == "byte":
        n = r.u8()
        return None if n == 0 and ti["t"] not in (0x2F, 0x27, 0x2D, 0x25) else decode_scalar(ti, r.take(n))
    if k == "ushort":
        n = r.u16()
        return None if n == 0xFFFF else decode_scalar(ti, r.take(n))
    if k == "plp":
        total = r.u64()
        if total == 0xFFFFFFFFFFFFFFFF:
            return None
        parts = []
        while True:
            n = r.u32()
            if n == 0:
                break
            parts.append(r.take(n))
        return decode_scalar(ti, b"".join(parts))
    if k == "long" and rpc:  # RPC parameters carry no text pointer
        n = r.u32()
        return None if n == 0xFFFFFFFF else decode_scalar(ti, r.take(n))
    if k == "long":
        n = r.u8()
        if n == 0:
            return None
        r.take(n + 8)
        return decode_scalar(ti, r.take(r.u32()))
    if k == "variant":
        n = r.u32()
        return None if n == 0 else "variant:0x" + r.take(n).hex()[:64]
    raise ParseError("bad kind")


def parse_prelogin(data):
    opts, r = {}, Reader(data)
    names = {0: "VERSION", 1: "ENCRYPTION", 2: "INSTOPT", 3: "THREADID", 4: "MARS", 5: "TRACEID",
             6: "FEDAUTHREQUIRED", 7: "NONCEOPT"}
    while True:
        tok = r.u8()
        if tok == 0xFF:
            break
        off = struct.unpack(">H", r.take(2))[0]
        ln = struct.unpack(">H", r.take(2))[0]
        opts[names.get(tok, f"opt{tok}")] = (off, ln, data[off:off + ln].hex())
    return opts


MARS_OFF = os.environ.get("MARS_OFF", "0") == "1"


def rewrite_prelogin(data):
    out = bytearray(data)
    for name, (off, ln, _) in parse_prelogin(data).items():
        if name == "ENCRYPTION" and ln == 1:
            out[off] = 0x02  # ENCRYPT_NOT_SUP
        if name == "MARS" and ln == 1 and MARS_OFF:
            out[off] = 0x00
    return bytes(out)


def parse_login7(data):
    r = Reader(data)
    length, tdsver, pktsize, progver, pid, connid = struct.unpack("<IIIIII", r.take(24))
    f1, f2, tf, f3 = r.take(4)
    tz, lcid = struct.unpack("<iI", r.take(8))
    fields = ["HostName", "UserName", "Password", "AppName", "ServerName", "Extension", "CltIntName",
              "Language", "Database"]
    ol = {}
    for f in fields:
        ol[f] = struct.unpack("<HH", r.take(4))
    r.take(6)  # ClientID
    out = {"tds_version": f"0x{tdsver:08X}", "packet_size": pktsize, "client_prog_ver": f"0x{progver:08X}",
           "option_flags": [f1, f2, tf, f3], "lcid": lcid}
    for f in fields:
        off, ln = ol[f]
        if f in ("Password",):
            out[f] = f"<{ln} chars>"
        elif f == "Extension":
            if f3 & 0x10 and ln:
                fe_off = struct.unpack("<I", data[off:off + 4])[0]
                feats, fr = [], Reader(data, fe_off)
                while fr.left():
                    fid = fr.u8()
                    if fid == 0xFF:
                        break
                    fl = fr.u32()
                    fd = fr.take(fl)
                    if fid == 0x02:  # FEDAUTH: options and workflow only, never the token
                        feats.append({"id": "0x02", "len": fl, "library": fd[0] >> 1 if fd else None,
                                      "echo": fd[0] & 1 if fd else None,
                                      "workflow": fd[1] if len(fd) > 1 and fd[0] >> 1 == 2 else None})
                    else:
                        feats.append({"id": f"0x{fid:02X}", "len": fl, "data": fd.hex()[:80]})
                out["features"] = feats
        else:
            out[f] = data[off:off + ln * 2].decode("utf-16-le", "replace")
    return out


def skip_all_headers(r):
    total = r.u32()
    r.take(total - 4)


def parse_rpc(data):
    r = Reader(data)
    skip_all_headers(r)
    calls = []
    while r.left():
        nl = r.u16()
        if nl == 0xFFFF:
            pid = r.u16()
            name = PROC_IDS.get(pid, f"procid:{pid}")
        else:
            name = r.take(nl * 2).decode("utf-16-le", "replace")
        flags = r.u16()
        params = []
        while r.left():
            peek = r.d[r.p]
            if peek in (0x80, 0xFF, 0xFE):  # batch separators between RPCs
                r.u8()
                break
            pname = r.bvarchar()
            status = r.u8()
            ti = type_info(r)
            val = read_value(r, ti, rpc=True)
            params.append({"name": pname, "status": status, "type": fmt_type(ti), "value": val})
        calls.append({"proc": name, "flags": flags, "params": params})
    return calls


def parse_tokens(data):
    r, out, cols, rows_shown, rowcount = Reader(data), [], None, 0, 0
    try:
        while r.left():
            tok = r.u8()
            name = TOKEN_NAMES.get(tok, f"0x{tok:02X}")
            if tok == 0x81:
                n = r.u16()
                cols = []
                if n != 0xFFFF:
                    for _ in range(n):
                        utype, flags = r.u32(), r.u16()
                        ti = type_info(r)
                        if ti["kind"] == "long":
                            parts = r.u8()
                            for _ in range(parts):
                                r.usvarchar()
                        cname = r.bvarchar()
                        cols.append({"name": cname, "type": fmt_type(ti), "flags": flags, "ti": ti})
                out.append({"tok": name, "cols": [f"{c['name']} {c['type']}{'' if c['flags'] & 1 else ' NOT NULL'}" for c in cols]})
                rows_shown = 0
            elif tok in (0xD1, 0xD2):
                if cols is None:
                    raise ParseError("row without metadata")
                nulls = set()
                if tok == 0xD2:
                    bm = r.take((len(cols) + 7) // 8)
                    nulls = {i for i in range(len(cols)) if bm[i // 8] >> (i % 8) & 1}
                vals = [None if i in nulls else read_value(r, c["ti"]) for i, c in enumerate(cols)]
                rowcount += 1
                if rows_shown < MAX_ROWS:
                    out.append({"tok": "ROW", "values": vals})
                    rows_shown += 1
                elif rows_shown == MAX_ROWS:
                    out.append({"tok": "ROW", "values": ["…more rows…"]})
                    rows_shown += 1
            elif tok in (0xFD, 0xFE, 0xFF):
                st, cmd, cnt = r.u16(), r.u16(), r.u64()
                out.append({"tok": name, "status": f"0x{st:04X}", "cmd": cmd, "rows": cnt})
            elif tok in (0xAA, 0xAB):
                ln = r.u16()
                e = Reader(r.take(ln))
                num, state, cls = e.i32(), e.u8(), e.u8()
                msg = e.usvarchar()
                srv, proc, line = e.bvarchar(), e.bvarchar(), e.i32()
                out.append({"tok": name, "number": num, "class": cls, "msg": msg, "proc": proc, "line": line})
            elif tok == 0xE3:
                ln = r.u16()
                e = Reader(r.take(ln))
                et = e.u8()
                rest = e.d[e.p:]
                desc = rest.hex()[:80]
                if et in (1, 2, 3, 4, 5, 6, 13, 19):
                    try:
                        desc = [e.bvarchar(), e.bvarchar()]
                    except ParseError:
                        pass
                out.append({"tok": name, "type": et, "data": desc})
            elif tok == 0xAD:
                ln = r.u16()
                e = Reader(r.take(ln))
                iface, ver = e.u8(), e.take(4).hex()
                prog = e.bvarchar()
                out.append({"tok": name, "tds": ver, "prog": prog})
            elif tok == 0x79:
                out.append({"tok": name, "value": r.i32()})
            elif tok == 0xAC:
                ordinal = r.u16()
                pname = r.bvarchar()
                status, utype, flags = r.u8(), r.u32(), r.u16()
                ti = type_info(r)
                out.append({"tok": name, "param": pname, "type": fmt_type(ti), "value": read_value(r, ti)})
            elif tok == 0xAE:
                feats = []
                while True:
                    fid = r.u8()
                    if fid == 0xFF:
                        break
                    feats.append((f"0x{fid:02X}", r.take(r.u32()).hex()[:40]))
                out.append({"tok": name, "features": feats})
            elif tok in (0xE4, 0xEE):
                r.take(r.u32())
                out.append({"tok": name})
            elif tok in (0xA9, 0xA4, 0xA5, 0xED, 0x88) or (tok & 0x30) == 0x20:
                ln = r.u16()
                out.append({"tok": name, "data": r.take(ln).hex()[:120]})
            elif (tok & 0x30) == 0x30:
                r.take({0x00: 1, 0x04: 2, 0x08: 4, 0x0C: 8}[tok & 0x0C])
                out.append({"tok": name})
            elif (tok & 0x30) == 0x10:
                out.append({"tok": name})
            else:
                raise ParseError(f"unknown token 0x{tok:02X}")
    except (ParseError, Exception) as e:  # noqa: BLE001 - keep proxying whatever happens
        out.append({"tok": "PARSE_ERROR", "error": str(e), "at": r.p, "rest": data[r.p:r.p + 64].hex()})
    return out, rowcount


class Logger:
    def __init__(self):
        os.makedirs(LOGDIR, exist_ok=True)
        self.j = open(os.path.join(LOGDIR, "capture.jsonl"), "a", buffering=1)
        self.t = open(os.path.join(LOGDIR, "capture.log"), "a", buffering=1)

    def write(self, conn, direction, kind, payload, text):
        sc = scenario()
        ts = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
        self.j.write(redact(json.dumps({"ts": ts, "scenario": sc, "conn": conn, "dir": direction, "kind": kind,
                                        "payload": payload}, default=str, ensure_ascii=False)) + "\n")
        line = redact(f"[{ts}] [{sc}] #{conn} {direction} {kind}: {text}\n")
        self.t.write(line)
        if LOG_STDOUT:
            sys.stdout.write(line)
            sys.stdout.flush()


LOG = Logger()


def describe_request(ptype, data):
    if ptype == 0x12:
        return {k: v[2] for k, v in parse_prelogin(data).items()}, None
    if ptype == 0x10:
        info = parse_login7(data)
        return info, json.dumps(info, ensure_ascii=False)
    if ptype == 0x01:
        r = Reader(data)
        skip_all_headers(r)
        sql = r.d[r.p:].decode("utf-16-le", "replace")
        return {"sql": sql}, sql.replace("\n", "\n        ")
    if ptype == 0x03:
        calls = parse_rpc(data)
        lines = []
        for c in calls:
            ps = ", ".join(f"{p['name'] or '?'} {p['type']}{' OUT' if p['status'] & 1 else ''}={p['value']!r}" for p in c["params"])
            lines.append(f"{c['proc']}({ps})")
        return {"calls": calls}, "\n        ".join(lines)
    if ptype == 0x08:
        return {"len": len(data)}, f"FEDAUTH_TOKEN <{len(data)} bytes>"
    if ptype == 0x0E:
        r = Reader(data)
        skip_all_headers(r)
        return {"request": r.u16(), "rest": data[r.p:].hex()}, None
    return {"hex": data[:64].hex(), "len": len(data)}, None


class Session:
    def __init__(self):
        self.id = next(conn_ids)
        self.awaiting_prelogin_response = False
        self.writers = []


SESSIONS = {}


class StreamParser:
    """Frames a raw byte stream into TDS messages, unwrapping SMP (MARS) when present."""

    def __init__(self, sess, direction):
        self.sess, self.direction = sess, direction
        self.buf = bytearray()
        self.msgs = {}  # sid -> [type, bytearray]

    def feed(self, data):
        self.buf += data
        while True:
            if len(self.buf) >= 16 and self.buf[0] == 0x53:
                flags, sid = self.buf[1], struct.unpack("<H", self.buf[2:4])[0]
                length = struct.unpack("<I", self.buf[4:8])[0]
                if len(self.buf) < length:
                    return
                payload = bytes(self.buf[16:length])
                del self.buf[:length]
                if flags & 0x01:
                    LOG.write(self.sess.id, self.direction, "SMP_SYN", {"sid": sid}, f"sid={sid}")
                if flags & 0x04:
                    LOG.write(self.sess.id, self.direction, "SMP_FIN", {"sid": sid}, f"sid={sid}")
                if flags & 0x08:
                    self.tds(payload, sid)
            elif len(self.buf) >= 8 and self.buf[0] != 0x53:
                length = struct.unpack(">H", self.buf[2:4])[0]
                if len(self.buf) < length:
                    return
                pkt = bytes(self.buf[:length])
                del self.buf[:length]
                self.tds(pkt, None)
            else:
                return

    def tds(self, data, sid):
        # an SMP DATA payload carries whole TDS packets
        pos = 0
        while pos + 8 <= len(data):
            ptype, status = data[pos], data[pos + 1]
            length = struct.unpack(">H", data[pos + 2:pos + 4])[0]
            body = data[pos + 8:pos + length]
            pos += length
            cur = self.msgs.setdefault(sid, [ptype, bytearray()])
            cur[1] += body
            if status & 0x01:
                del self.msgs[sid]
                log_message(self.sess, self.direction, cur[0], bytes(cur[1]), sid)


async def pump(sess, reader, writer, direction):
    parser = StreamParser(sess, direction)
    try:
        # PRELOGIN (and its response) goes packet by packet so it can be rewritten; then raw bytes.
        prelogin_done = False
        while not prelogin_done:
            hdr = await reader.readexactly(8)
            ptype, status, length = hdr[0], hdr[1], struct.unpack(">H", hdr[2:4])[0]
            body = await reader.readexactly(length - 8)
            if direction == "C>S" and ptype == 0x12:
                body = rewrite_prelogin(body)
                sess.awaiting_prelogin_response = True
                prelogin_done = True
            elif direction == "S>C" and sess.awaiting_prelogin_response and ptype == 0x04:
                body = rewrite_prelogin(body)
                prelogin_done = True
            pkt = hdr[:2] + struct.pack(">H", 8 + len(body)) + hdr[4:] + body
            writer.write(pkt)
            await writer.drain()
            parser.feed(pkt)
        while True:
            data = await reader.read(65536)
            if not data:
                break
            writer.write(data)
            await writer.drain()
            parser.feed(data)
    except (asyncio.IncompleteReadError, ConnectionResetError, BrokenPipeError):
        pass
    finally:
        try:
            writer.close()
        except Exception:  # noqa: BLE001
            pass


async def pump_raw(sess, reader, writer, direction):
    """After a PRELOGIN handled elsewhere: plain bytes, framed for the log."""
    parser = StreamParser(sess, direction)
    try:
        while True:
            data = await reader.read(65536)
            if not data:
                break
            writer.write(data)
            await writer.drain()
            parser.feed(data)
    except (asyncio.IncompleteReadError, ConnectionResetError, BrokenPipeError):
        pass
    finally:
        writer.close()


def log_message(sess, direction, mt, data, sid=None):
    try:
        if direction == "C>S":
            payload, text = describe_request(mt, data)
            kind = PKT_NAMES.get(mt, f"0x{mt:02X}") + (f"[sid {sid}]" if sid is not None else "")
            LOG.write(sess.id, direction, kind, payload, text or json.dumps(payload)[:300])
        else:
            if sess.awaiting_prelogin_response:
                sess.awaiting_prelogin_response = False
                opts = {k: v[2] for k, v in parse_prelogin(data).items()}
                LOG.write(sess.id, direction, "PRELOGIN_RESPONSE", opts, json.dumps(opts))
                return
            toks, rowcount = parse_tokens(data)
            lines = []
            for t in toks:
                if t["tok"] == "COLMETADATA":
                    lines.append("COLMETADATA " + " | ".join(t["cols"]))
                elif t["tok"] == "ROW":
                    lines.append("  ROW " + json.dumps(t["values"], default=str, ensure_ascii=False))
                else:
                    lines.append(json.dumps(t, default=str, ensure_ascii=False))
            LOG.write(sess.id, direction, "RESPONSE" + (f"[sid {sid}]" if sid is not None else ""),
                      {"tokens": toks, "rowcount": rowcount},
                      "\n        ".join(lines))
    except Exception as e:  # noqa: BLE001
        LOG.write(sess.id, direction, "LOG_ERROR", {"error": str(e), "hex": data[:128].hex()}, str(e))


def tls_context():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.maximum_version = ssl.TLSVersion.TLSv1_2  # TDS 7.x clients do not speak TLS 1.3 in PRELOGIN
    ctx.load_cert_chain(TLS_CERT, TLS_KEY)
    return ctx


async def read_message(reader):
    """One TDS message (packets up to EOM) as (type, header of the first packet, body)."""
    body, first = bytearray(), None
    while True:
        hdr = await reader.readexactly(8)
        length = struct.unpack(">H", hdr[2:4])[0]
        body += await reader.readexactly(length - 8)
        first = first or hdr
        if hdr[1] & 0x01:
            return first[0], first, bytes(body)


def packets(ptype, body, size=4096):
    out = bytearray()
    chunks = [body[i:i + size - 8] for i in range(0, len(body), size - 8)] or [b""]
    for i, c in enumerate(chunks):
        status = 0x01 if i == len(chunks) - 1 else 0x00
        out += bytes([ptype, status]) + struct.pack(">HHBB", 8 + len(c), 0, i + 1, 0) + c
    return bytes(out)


async def handle_tls(sess, creader, cwriter, sreader, swriter):
    """PRELOGIN in the clear, then a TLS handshake inside PRELOGIN packets, then a TLS stream."""
    ptype, _, body = await read_message(creader)
    opts = parse_prelogin(body)
    client_enc = opts.get("ENCRYPTION", (0, 0, ""))[2]
    LOG.write(sess.id, "C>S", "PRELOGIN", {k: v[2] for k, v in opts.items()}, f"client ENCRYPTION={client_enc}")
    swriter.write(packets(0x12, rewrite_prelogin(body)))
    await swriter.drain()
    _, _, resp = await read_message(sreader)
    want_tls = client_enc not in ("02", "")
    out = bytearray(rewrite_prelogin(resp))
    for name, (off, ln, _) in parse_prelogin(resp).items():
        if name == "ENCRYPTION" and ln == 1 and want_tls:
            out[off] = 0x01  # ENCRYPT_ON: the whole connection
    LOG.write(sess.id, "S>C", "PRELOGIN_RESPONSE", {"encryption": out[parse_prelogin(resp)["ENCRYPTION"][0]]},
              f"to client ENCRYPTION={'01' if want_tls else '02'}")
    cwriter.write(packets(0x04, bytes(out)))
    await cwriter.drain()
    if not want_tls:
        return None
    inc, outg = ssl.MemoryBIO(), ssl.MemoryBIO()
    tls = tls_context().wrap_bio(inc, outg, server_side=True)
    while True:
        try:
            tls.do_handshake()
            done = True
        except ssl.SSLWantReadError:
            done = False
        data = outg.read()
        if data:
            cwriter.write(packets(0x12, data))
            await cwriter.drain()
        if done:
            break
        _, _, chunk = await read_message(creader)
        inc.write(chunk)
    LOG.write(sess.id, "--", "TLS", {"version": tls.version(), "cipher": tls.cipher()[0]},
              f"{tls.version()} {tls.cipher()[0]}")
    return tls, inc, outg


async def pump_tls_in(sess, creader, swriter, tls, inc, outg, cwriter):
    parser = StreamParser(sess, "C>S")
    try:
        while True:
            raw = await creader.read(65536)
            if not raw:
                break
            inc.write(raw)
            while True:
                try:
                    plain = tls.read(65536)
                except ssl.SSLWantReadError:
                    break
                if not plain:
                    break
                swriter.write(plain)
                parser.feed(plain)
            pending = outg.read()
            if pending:
                cwriter.write(pending)
            await swriter.drain()
    except (asyncio.IncompleteReadError, ConnectionResetError, BrokenPipeError, ssl.SSLError):
        pass
    finally:
        swriter.close()


async def pump_tls_out(sess, sreader, cwriter, tls, outg):
    parser = StreamParser(sess, "S>C")
    try:
        while True:
            data = await sreader.read(65536)
            if not data:
                break
            tls.write(data)
            cwriter.write(outg.read())
            await cwriter.drain()
            parser.feed(data)
    except (asyncio.IncompleteReadError, ConnectionResetError, BrokenPipeError, ssl.SSLError):
        pass
    finally:
        cwriter.close()


def build_prelogin(opts):
    """opts: [(token, bytes)] -> PRELOGIN payload."""
    head, data = bytearray(), bytearray()
    base = len(opts) * 5 + 1
    for tok, val in opts:
        head += bytes([tok]) + struct.pack(">HH", base + len(data), len(val))
        data += val
    return bytes(head) + b"\xff" + bytes(data)


LOGIN7_FIELDS = ["HostName", "UserName", "Password", "AppName", "ServerName", "Extension", "CltIntName",
                 "Language", "Database"]


def obfuscate(pw):
    return bytes((((b << 4) & 0xF0) | (b >> 4)) ^ 0xA5 for b in pw.encode("utf-16-le"))


def split_login7(data):
    """LOGIN7 -> (fixed 36 bytes, {field: raw bytes}, client_id, tail fields, features [(id, data)])."""
    fixed = bytearray(data[:36])
    pos, raw = 36, {}
    for f in LOGIN7_FIELDS:
        off, ln = struct.unpack("<HH", data[pos:pos + 4])
        pos += 4
        if f == "Extension":
            raw[f] = data[off:off + ln]
        else:
            raw[f] = data[off:off + ln * 2]
    client_id = data[pos:pos + 6]
    pos += 6
    tail = {}
    for f in ("SSPI", "AtchDBFile", "ChangePassword"):
        off, ln = struct.unpack("<HH", data[pos:pos + 4])
        pos += 4
        tail[f] = data[off:off + (ln if f == "SSPI" else ln * 2)]
    feats = []
    if fixed[27] & 0x10 and len(raw["Extension"]) == 4:  # OptionFlags3.fExtension
        r = Reader(data, struct.unpack("<I", raw["Extension"])[0])
        while r.left():
            fid = r.u8()
            if fid == 0xFF:
                break
            feats.append((fid, r.take(r.u32())))
    return fixed, raw, client_id, tail, feats


def join_login7(fixed, raw, client_id, tail, feats):
    """Rebuilds a LOGIN7 from split_login7's parts (features after every string)."""
    fixed = bytearray(fixed)
    header_len = 36 + 9 * 4 + 6 + 3 * 4 + 4
    body, table = bytearray(), bytearray()
    ext_slot = None
    for f in LOGIN7_FIELDS:
        off = header_len + len(body)
        if f == "Extension":
            ext_slot = off if feats else None
            table += struct.pack("<HH", off, 4 if feats else 0)
            if feats:
                body += b"\0\0\0\0"
            continue
        table += struct.pack("<HH", off, len(raw[f]) // 2)
        body += raw[f]
    table += client_id
    for f in ("SSPI", "AtchDBFile", "ChangePassword"):
        off = header_len + len(body)
        table += struct.pack("<HH", off, len(tail[f]) if f == "SSPI" else len(tail[f]) // 2)
        body += tail[f]
    table += struct.pack("<I", 0)  # cbSSPILong
    if feats:
        fe_off = header_len + len(body)
        body[ext_slot - header_len:ext_slot - header_len + 4] = struct.pack("<I", fe_off)
        for fid, fd in feats:
            body += bytes([fid]) + struct.pack("<I", len(fd)) + fd
        body += b"\xff"
        fixed[27] |= 0x10
    else:
        fixed[27] &= ~0x10 & 0xFF
    out = fixed + table + body
    out[0:4] = struct.pack("<I", len(out))
    return bytes(out)


def jwt_claims(token):
    try:
        part = token.split(".")[1]
        part += "=" * (-len(part) % 4)
        c = json.loads(base64.urlsafe_b64decode(part))
    except Exception as e:  # noqa: BLE001
        return {"error": f"not a JWT: {e}"}
    keep = ("aud", "iss", "ver", "tid", "azp", "appid", "oid", "idtyp", "roles", "scp", "upn", "app_displayname")
    out = {k: c[k] for k in keep if k in c}
    if "exp" in c and "iat" in c:
        out["lifetime_s"] = c["exp"] - c["iat"]
    return out


def fedauthinfo(sts, spn):
    datas = [(0x01, sts.encode("utf-16-le")), (0x02, spn.encode("utf-16-le"))]
    head = struct.pack("<I", len(datas))
    off = 4 + 9 * len(datas)
    table, blob = bytearray(), bytearray()
    for i, d in datas:
        table += bytes([i]) + struct.pack("<II", len(d), off + len(blob))
        blob += d
    payload = head + table + blob
    return b"\xee" + struct.pack("<I", len(payload)) + payload


def add_fedauth_ack(resp):
    """Login response tokens: insert a FEDAUTH (0x02) ack into FEATUREEXTACK, or add one before the last DONE."""
    p, last_done = 0, None
    try:
        while p < len(resp):
            t = resp[p]
            if t in (0xAD, 0xE3, 0xAB, 0xAA):
                p += 3 + struct.unpack("<H", resp[p + 1:p + 3])[0]
            elif t in (0xE4, 0xEE):
                p += 5 + struct.unpack("<I", resp[p + 1:p + 5])[0]
            elif t in (0xFD, 0xFE, 0xFF):
                last_done = p
                p += 13
            elif t == 0xAE:
                q = p + 1
                while resp[q] != 0xFF:
                    q += 5 + struct.unpack("<I", resp[q + 1:q + 5])[0]
                return resp[:q] + b"\x02\0\0\0\0" + resp[q:], "inserted"
            else:
                return resp, f"unknown token 0x{t:02X}"
    except (IndexError, struct.error):
        return resp, "truncated"
    if last_done is None:
        return resp, "no DONE"
    return resp[:last_done] + b"\xae\x02\0\0\0\0\xff" + resp[last_done:], "added"


class TlsClient:
    """The client side of a TLS connection whose handshake rode PRELOGIN packets."""

    def __init__(self, reader, writer, tls, inc, outg):
        self.reader, self.writer, self.tls, self.inc, self.outg = reader, writer, tls, inc, outg
        self.plain = bytearray()

    async def fill(self):
        raw = await self.reader.read(65536)
        if not raw:
            raise ConnectionResetError("client closed")
        self.inc.write(raw)
        while True:
            try:
                chunk = self.tls.read(65536)
            except ssl.SSLWantReadError:
                break
            if not chunk:
                break
            self.plain += chunk
        pending = self.outg.read()
        if pending:
            self.writer.write(pending)

    async def read_message(self):
        body, first = bytearray(), None
        while True:
            while len(self.plain) < 8:
                await self.fill()
            length = struct.unpack(">H", self.plain[2:4])[0]
            while len(self.plain) < length:
                await self.fill()
            pkt = bytes(self.plain[:length])
            del self.plain[:length]
            first = first if first is not None else pkt[0]
            body += pkt[8:]
            if pkt[1] & 0x01:
                return first, bytes(body)

    async def send(self, data):
        self.tls.write(data)
        self.writer.write(self.outg.read())
        await self.writer.drain()


async def tls_handshake(creader, cwriter):
    inc, outg = ssl.MemoryBIO(), ssl.MemoryBIO()
    tls = tls_context().wrap_bio(inc, outg, server_side=True)
    while True:
        try:
            tls.do_handshake()
            done = True
        except ssl.SSLWantReadError:
            done = False
        data = outg.read()
        if data:
            cwriter.write(packets(0x12, data))
            await cwriter.drain()
        if done:
            return tls, inc, outg
        _, _, chunk = await read_message(creader)
        inc.write(chunk)


async def handle_fedauth(sess, creader, cwriter, sreader, swriter):
    """The client's login ends here: PRELOGIN, TLS, LOGIN7 and Entra; upstream gets the proxy's SQL login."""
    _, _, body = await read_message(creader)
    copts = parse_prelogin(body)
    LOG.write(sess.id, "C>S", "PRELOGIN", {k: v[2] for k, v in copts.items()},
              json.dumps({k: v[2] for k, v in copts.items()}))
    mars = b"\x01" if copts.get("MARS", (0, 0, ""))[2] == "01" else b"\x00"  # SMP starts after login: echo it
    reply = [(0x00, bytes([17, 0, 0x13, 0xAB, 0, 0])), (0x01, b"\x01"), (0x02, b"\x00"), (0x03, b""), (0x04, mars)]
    if "FEDAUTHREQUIRED" in copts:
        reply.append((0x06, b"\x01"))
    cwriter.write(packets(0x04, build_prelogin(reply)))
    await cwriter.drain()
    tls, inc, outg = await tls_handshake(creader, cwriter)
    client = TlsClient(creader, cwriter, tls, inc, outg)
    LOG.write(sess.id, "--", "TLS", {"version": tls.version()}, f"{tls.version()} {tls.cipher()[0]}")
    mt, login = await client.read_message()
    payload, text = describe_request(0x10, login)
    LOG.write(sess.id, "C>S", "LOGIN7", payload, text)
    fixed, raw, client_id, tail, feats = split_login7(login)
    fed = dict(feats).get(0x02)
    if fed is not None:
        library, echo = fed[0] >> 1, fed[0] & 1
        if library == 0x02:  # ADAL/MSAL: the client asks the STS the server names
            workflow = fed[1] if len(fed) > 1 else None
            await client.send(packets(0x04, fedauthinfo(FEDAUTH_STS, FEDAUTH_SPN)))
            LOG.write(sess.id, "S>C", "FEDAUTHINFO", {"sts": FEDAUTH_STS, "spn": FEDAUTH_SPN, "workflow": workflow},
                      f"sts={FEDAUTH_STS} spn={FEDAUTH_SPN} (client workflow {workflow})")
            mt, tok = await client.read_message()
            n = struct.unpack("<I", tok[4:8])[0] if len(tok) >= 8 else 0
            token = tok[8:8 + n].decode("utf-16-le", "replace")
        elif library == 0x01:  # SecurityToken: the token rides LOGIN7
            n = struct.unpack("<I", fed[1:5])[0]
            token = fed[5:5 + n].decode("utf-16-le", "replace")
        else:
            token = ""
        claims = jwt_claims(token)
        LOG.write(sess.id, "C>S", "FEDAUTH_CLAIMS", {"library": library, "echo": echo, "claims": claims},
                  f"library={library} (claims, signature NOT verified here) " + json.dumps(claims))
        del token
    # upstream: the proxy's own SQL login, the client's other fields and features kept
    swriter.write(packets(0x12, build_prelogin([(0x00, bytes(6)), (0x01, b"\x02"), (0x02, b"\x00"),
                                                (0x03, bytes(4)), (0x04, mars)])))
    await swriter.drain()
    await read_message(sreader)
    fixed = bytearray(fixed)
    fixed[25] &= ~0x80 & 0xFF  # OptionFlags2.fIntSecurity
    raw["UserName"] = UPSTREAM_USER.encode("utf-16-le")
    raw["Password"] = obfuscate(UPSTREAM_PASSWORD)
    raw["Extension"] = b""
    up_login = join_login7(fixed, raw, client_id, tail, [(i, d) for i, d in feats if i != 0x02])
    swriter.write(packets(0x10, up_login))
    await swriter.drain()
    _, _, resp = await read_message(sreader)
    if fed is not None:
        resp, how = add_fedauth_ack(resp)
        LOG.write(sess.id, "--", "FEDAUTH_ACK", {"how": how}, how)
    toks, _ = parse_tokens(resp)
    LOG.write(sess.id, "S>C", "LOGIN_RESPONSE", {"tokens": toks},
              "\n        ".join(json.dumps(t, default=str, ensure_ascii=False) for t in toks))
    await client.send(packets(0x04, resp))
    return client


async def pump_client_tls_in(sess, client, swriter):
    parser = StreamParser(sess, "C>S")
    try:
        if client.plain:
            swriter.write(bytes(client.plain))
            parser.feed(bytes(client.plain))
            client.plain.clear()
        while True:
            await client.fill()
            if client.plain:
                data = bytes(client.plain)
                client.plain.clear()
                swriter.write(data)
                await swriter.drain()
                parser.feed(data)
    except (asyncio.IncompleteReadError, ConnectionResetError, BrokenPipeError, ssl.SSLError):
        pass
    finally:
        swriter.close()


async def handle(creader, cwriter):
    sess = Session()
    peer = cwriter.get_extra_info("peername")
    LOG.write(sess.id, "--", "CONNECT", {"peer": str(peer)}, str(peer))
    try:
        sreader, swriter = await asyncio.open_connection(UPSTREAM_HOST, UPSTREAM_PORT)
    except OSError as e:
        LOG.write(sess.id, "--", "UPSTREAM_ERROR", {"error": str(e)}, str(e))
        cwriter.close()
        return
    sess.writers = [cwriter, swriter]
    SESSIONS[sess.id] = sess
    try:
        tls = None
        if TLS_CERT and FEDAUTH_SPN:
            try:
                client = await handle_fedauth(sess, creader, cwriter, sreader, swriter)
            except Exception as e:  # noqa: BLE001
                LOG.write(sess.id, "--", "LOGIN_ERROR", {"error": str(e)}, str(e))
                for w in sess.writers:
                    w.close()
                return
            await asyncio.gather(pump_client_tls_in(sess, client, swriter),
                                 pump_tls_out(sess, sreader, cwriter, client.tls, client.outg))
            return
        if TLS_CERT:
            try:
                tls = await handle_tls(sess, creader, cwriter, sreader, swriter)
            except Exception as e:  # noqa: BLE001 - a missing certificate as well as a broken handshake
                LOG.write(sess.id, "--", "TLS_ERROR", {"error": str(e)}, str(e))
                for w in sess.writers:
                    w.close()
                return
        if tls:
            await asyncio.gather(pump_tls_in(sess, creader, swriter, *tls, cwriter),
                                 pump_tls_out(sess, sreader, cwriter, tls[0], tls[2]))
        elif TLS_CERT:
            await asyncio.gather(pump_raw(sess, creader, swriter, "C>S"), pump_raw(sess, sreader, cwriter, "S>C"))
        else:
            await asyncio.gather(pump(sess, creader, swriter, "C>S"), pump(sess, sreader, cwriter, "S>C"))
    finally:
        SESSIONS.pop(sess.id, None)
    LOG.write(sess.id, "--", "CLOSE", {}, "")


async def kill_watcher():
    path = os.path.join(LOGDIR, "kill")
    while True:
        await asyncio.sleep(0.2)
        if not os.path.exists(path):
            continue
        for sess in list(SESSIONS.values()):
            LOG.write(sess.id, "--", "KILL", {}, "closing client and server sides")
            for w in sess.writers:
                try:
                    w.close()
                except Exception:  # noqa: BLE001
                    pass
        try:
            os.remove(path)
        except OSError:
            pass


async def main():
    server = await asyncio.start_server(handle, "0.0.0.0", LISTEN_PORT)
    print(f"tds proxy :{LISTEN_PORT} -> {UPSTREAM_HOST}:{UPSTREAM_PORT}, logs in {LOGDIR}", flush=True)
    asyncio.create_task(kill_watcher())
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    asyncio.run(main())
