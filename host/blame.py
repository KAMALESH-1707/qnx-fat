"""Root-cause 'blame' for a failed FAT row, from the kernel flight recorder.

Input : /dev/shmem/fat_flight.kev (decoded here with the SDK's `traceprinter`)
        fat_pidin.txt             (pidin snapshot taken at the moment of the miss)
Output: dict with the blamed process, its priority, and how long the logic
        process sat READY but not RUNNING.

IMPORTANT: traceprinter's exact text format differs between releases. The
parser below only relies on a few tokens (t:, CPU:, THRUNNING, THREADY,
pid:/tid:, name:, and our own FAT_* marker strings) and degrades gracefully:
if no usable scheduling events are found it falls back to the pidin snapshot.
"""
import os
import re
import shutil
import subprocess

RE_T = re.compile(r"\bt:\s*(0x[0-9a-fA-F]+|\d+)")
RE_CPU = re.compile(r"\bCPU:\s*(\d+)")
RE_PIDTID = re.compile(r"pid:\s*(\d+)\s+tid:\s*(\d+)")
RE_PID = re.compile(r"\bpid:\s*(\d+)")
RE_NAME = re.compile(r'name:\s*"?([^"\s]+)"?')
RE_ELAPSED = re.compile(r"elapsed_ms=([0-9.]+)")
RE_ROWID = re.compile(r"\bid=(\d+)")
RE_PIDIN = re.compile(r"^\s*(\d+)\s+(\d+)\s+(\S+)\s+(\d+)([a-zA-Z]?)\s+(\S+)")

IGNORE = {"logicd", "fatio", "fatrun", "tracelogger", "supervisor", "procnto",
          "procnto-smp", "procnto-smp-instr", "sh", "ksh", "sshd", "pidin"}


def decode_kev(kev_path):
    """Return (lines, error). Tries the common traceprinter invocations."""
    tp = shutil.which("traceprinter")
    if not tp:
        return None, "traceprinter not found (run: source ~/qnx800/qnxsdp-env.sh)"
    attempts = [[tp, "-f", kev_path], [tp, kev_path]]
    for cmd in attempts:
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
        except Exception as exc:                      # noqa: BLE001
            return None, "traceprinter failed: %s" % exc
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.splitlines(), None
    try:
        with open(kev_path, "rb") as fh:
            r = subprocess.run([tp], stdin=fh, capture_output=True, text=True, timeout=180)
        if r.stdout.strip():
            return r.stdout.splitlines(), None
    except Exception as exc:                          # noqa: BLE001
        return None, "traceprinter failed: %s" % exc
    return None, "traceprinter produced no output for %s" % kev_path


def _int(s):
    return int(s, 16) if s.lower().startswith("0x") else int(s)


def parse_trace(lines):
    """Turn traceprinter text into a list of event dicts."""
    events = []
    names = {}
    prev, offset = None, 0
    for ln in lines:
        m = RE_T.search(ln)
        if not m:
            continue
        raw = _int(m.group(1))
        # traceprinter often prints the low 32 bits of the cycle counter: unwrap
        if prev is not None and raw < prev and (prev - raw) > (1 << 31) and raw < (1 << 32):
            offset += 1 << 32
        prev = raw
        ev = {"t": raw + offset, "cpu": 0, "kind": None, "pid": None,
              "tid": None, "text": ln}
        c = RE_CPU.search(ln)
        if c:
            ev["cpu"] = int(c.group(1))
        pt = RE_PIDTID.search(ln)
        if pt:
            ev["pid"], ev["tid"] = int(pt.group(1)), int(pt.group(2))
        if "THRUNNING" in ln:
            ev["kind"] = "run"
        elif "THREADY" in ln:
            ev["kind"] = "ready"
        elif "PROCCREATE_NAME" in ln or ("PROCESS" in ln and "name:" in ln):
            p, n = RE_PID.search(ln), RE_NAME.search(ln)
            if p and n:
                names[int(p.group(1))] = os.path.basename(n.group(1))
        if "FAT_" in ln:
            ev["kind"] = "marker"
        events.append(ev)
    return events, names


def _markers(events, tag, row_id=None):
    out = [e for e in events if e["kind"] == "marker" and tag in e["text"]]
    if row_id is not None:
        out = [e for e in out if re.search(r"\bid=%d\b" % row_id, e["text"])]
    return out


def analyse_misses(events, names, logic_pid):
    """Blame for the FIRST ROW_MISS in the stream."""
    misses = _markers(events, "FAT_ROW_MISS")
    if not misses:
        return None
    miss = misses[0]
    row_m = RE_ROWID.search(miss["text"])
    row_id = int(row_m.group(1)) if row_m else None
    starts = [e for e in _markers(events, "FAT_ROW_START", row_id) if e["t"] <= miss["t"]]
    causes = [e for e in _markers(events, "FAT_ROW_CAUSE", row_id) if e["t"] <= miss["t"]]
    if not starts and not causes:
        return None
    start_ev = starts[-1] if starts else None
    w0 = (causes[-1] if causes else start_ev)["t"]
    w1 = miss["t"]
    if w1 <= w0:
        return None
    # trace time units are unknown (cycles) -> calibrate with fatrun's own clock:
    # the MISS marker carries elapsed_ms measured from ROW_START.
    el = RE_ELAPSED.search(miss["text"])
    scale, calibrated = 1.0, False
    if el and start_ev is not None and w1 > start_ev["t"] and float(el.group(1)) > 0:
        scale = float(el.group(1)) / (w1 - start_ev["t"])
        calibrated = True
    window_ms = (w1 - w0) * scale

    run_ms = {}                 # pid -> ms on CPU inside the window
    cur = {}                    # cpu -> (pid, tid, t_start)
    for e in events:
        if e["kind"] != "run" or e["pid"] is None:
            continue
        cpu = e["cpu"]
        if cpu in cur:
            pid, _tid, ts = cur[cpu]
            a, b = max(ts, w0), min(e["t"], w1)
            if b > a:
                run_ms[pid] = run_ms.get(pid, 0.0) + (b - a) * scale
        cur[cpu] = (e["pid"], e["tid"], e["t"])
    for cpu, (pid, _tid, ts) in cur.items():
        a, b = max(ts, w0), w1
        if b > a:
            run_ms[pid] = run_ms.get(pid, 0.0) + (b - a) * scale

    ready_since = {}            # (pid,tid) -> t
    wait_ms = 0.0
    for e in events:
        if e["pid"] != logic_pid:
            continue
        key = (e["pid"], e["tid"])
        if e["kind"] == "ready":
            ready_since[key] = e["t"]
        elif e["kind"] == "run" and key in ready_since:
            a, b = max(ready_since.pop(key), w0), min(e["t"], w1)
            if b > a:
                wait_ms += (b - a) * scale
    for key, t in ready_since.items():
        a = max(t, w0)
        if w1 > a:
            wait_ms += (w1 - a) * scale

    table = sorted(((names.get(p, "pid %d" % p), p, ms) for p, ms in run_ms.items()),
                   key=lambda x: -x[2])
    culprit = next(((n, p, ms) for n, p, ms in table
                    if n not in IGNORE and not n.startswith("procnto")), None)
    return {"row": row_id, "window_ms": window_ms, "logic_wait_ms": wait_ms,
            "cpu_table": table[:6], "culprit": culprit, "calibrated": calibrated}


def parse_pidin(text):
    threads = []
    for ln in text.splitlines():
        m = RE_PIDIN.match(ln)
        if m:
            threads.append({"pid": int(m.group(1)), "tid": int(m.group(2)),
                            "name": os.path.basename(m.group(3)),
                            "prio": int(m.group(4)), "state": m.group(6)})
    return threads


def pidin_blame(text, logic_name="logicd"):
    """Fallback: who was RUNNING/READY at >= the logic priority?"""
    th = parse_pidin(text)
    logic = [t for t in th if t["name"] == logic_name]
    if not logic:
        return None
    lprio = max(t["prio"] for t in logic)
    hogs = {}
    for t in th:
        if t["name"] in IGNORE or t["name"].startswith("procnto") or t["name"] == logic_name:
            continue
        if t["prio"] >= lprio and t["state"].upper() in ("RUNNING", "READY", "RUN"):
            h = hogs.setdefault(t["name"], {"prio": t["prio"], "threads": 0, "pid": t["pid"]})
            h["threads"] += 1
    if not hogs:
        return {"logic_prio": lprio, "hogs": []}
    return {"logic_prio": lprio,
            "hogs": sorted(({"name": k, **v} for k, v in hogs.items()), key=lambda x: -x["prio"])}


def blame_for_results(results_dir, results):
    """Combine kev analysis + pidin fallback into one dict for the report."""
    out = {"method": None, "text": None, "detail": None, "notes": []}
    logic_pid = (results.get("logic") or {}).get("pid") or 0
    kev = os.path.join(results_dir, "fat_flight.kev")
    pidin_path = os.path.join(results_dir, "fat_pidin.txt")
    pidin_text = ""
    if os.path.exists(pidin_path):
        with open(pidin_path, errors="replace") as fh:
            pidin_text = fh.read()
    pb = pidin_blame(pidin_text) if pidin_text else None

    if os.path.exists(kev):
        lines, err = decode_kev(kev)
        if err:
            out["notes"].append(err)
        else:
            events, names = parse_trace(lines)
            for t in parse_pidin(pidin_text):
                names.setdefault(t["pid"], t["name"])
            res = analyse_misses(events, names, logic_pid)
            if res and res["culprit"]:
                n, p, ms = res["culprit"]
                prio = next((h["prio"] for h in (pb or {}).get("hogs", []) if h["name"] == n), None)
                out.update(method="kernel trace (tracelogger ring buffer, frozen on miss)",
                           detail=res)
                out["text"] = ("Row %s missed. In the %.1f ms window, logicd was READY but not running for %.1f ms. "
                               "The CPU was held by %s (pid %d%s) for %.1f CPU-ms."
                               % (res["row"], res["window_ms"], res["logic_wait_ms"], n, p,
                                  ", priority %d" % prio if prio is not None else "", ms))
                return out
            if res:
                out.update(method="kernel trace (tracelogger ring buffer, frozen on miss)", detail=res)
                out["text"] = ("Row %s missed, but no higher-priority process took the CPU in the %.1f ms window "
                               "(logicd waited %.1f ms): the response was limited by the scan cycle itself, "
                               "not by preemption." % (res["row"], res["window_ms"], res["logic_wait_ms"]))
                return out
            out["notes"].append("trace decoded but no FAT_ROW_MISS window found; falling back to pidin")
    if pb:
        out["method"] = "pidin snapshot at the moment of the miss (fallback)"
        out["detail"] = pb
        if pb["hogs"]:
            h = pb["hogs"][0]
            out["text"] = ("logicd runs at priority %d, but %s (pid %d, %d thread(s)) was RUNNING at priority %d "
                           "and starved it." % (pb["logic_prio"], h["name"], h["pid"], h["threads"], h["prio"]))
        else:
            out["text"] = ("No process at or above logicd's priority (%d) was runnable in the pidin snapshot." % pb["logic_prio"])
    return out


def drill_timeline(results_dir):
    """Kernel-timeline confirmation of the kill drill (kill marker -> safe-state marker)."""
    kev = os.path.join(results_dir, "fat_flight_drill.kev")
    if not os.path.exists(kev):
        return None
    lines, err = decode_kev(kev)
    if err:
        return {"error": err}
    events, _ = parse_trace(lines)
    kills = _markers(events, "FAT_DRILL_KILL")
    trips = _markers(events, "FAT_SAFE_STATE_TRIPPED")
    if not kills or not trips:
        return {"error": "drill markers not found in trace"}
    k = kills[-1]
    after = [e for e in trips if e["t"] >= k["t"]]
    if not after:
        return {"error": "no safe-state marker after the kill marker in the trace"}
    t = after[0]
    w_k = re.search(r"wall_ns=(\d+)", k["text"])
    w_t = re.search(r"wall_ns=(\d+)", t["text"])
    if w_k and w_t and t["t"] > k["t"]:
        wall = (int(w_t.group(1)) - int(w_k.group(1))) / 1e6
        between = sum(1 for e in events if k["t"] < e["t"] < t["t"] and e["kind"] in ("run", "ready"))
        return {"wall_ms": wall, "trace_ticks": t["t"] - k["t"], "sched_events": between}
    return {"error": "could not calibrate drill timeline"}
