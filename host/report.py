"""Builds the signable HTML FAT report from results.json (+ flight-recorder blame)."""
import datetime
import html
import json
import os

import blame as blame_mod

CSS = """
:root{--ink:#14202e;--mute:#5b6b7c;--line:#d9e0e8;--ok:#1b7f4b;--bad:#c0392b;--warn:#b7791f;--bg:#f4f6f9;--brand:#0b3a63}
*{box-sizing:border-box}body{margin:0;font:15px/1.5 -apple-system,Segoe UI,Roboto,Helvetica,Arial,sans-serif;color:var(--ink);background:var(--bg)}
header{background:var(--brand);color:#fff;padding:26px 40px}header h1{margin:0;font-size:22px;letter-spacing:.2px}
header p{margin:4px 0 0;opacity:.8;font-size:13px}
main{max-width:980px;margin:0 auto;padding:24px 20px 60px}
.card{background:#fff;border:1px solid var(--line);border-radius:10px;padding:20px 24px;margin:0 0 18px}
.card h2{margin:0 0 12px;font-size:16px}
.verdict{display:flex;align-items:center;gap:18px}
.badge{font-weight:700;font-size:28px;padding:6px 22px;border-radius:8px;color:#fff}
.PASS{background:var(--ok)}.FAIL{background:var(--bad)}.ERROR{background:var(--warn)}.SKIPPED{background:#7a8794}
.meta{display:grid;grid-template-columns:repeat(auto-fit,minmax(230px,1fr));gap:6px 24px;font-size:13px;margin-top:14px}
.meta b{color:var(--mute);font-weight:600;display:block;font-size:11px;text-transform:uppercase;letter-spacing:.5px}
table{border-collapse:collapse;width:100%;font-size:13.5px}th,td{padding:8px 10px;border-bottom:1px solid var(--line);text-align:left;vertical-align:top}
th{font-size:11px;text-transform:uppercase;letter-spacing:.5px;color:var(--mute)}
td.num{text-align:right;font-variant-numeric:tabular-nums}
.pill{display:inline-block;padding:1px 9px;border-radius:99px;color:#fff;font-size:12px;font-weight:600}
.note{color:var(--bad);font-size:12.5px}
.blame{border-left:4px solid var(--bad);background:#fff5f4;padding:12px 16px;border-radius:0 8px 8px 0}
.mute{color:var(--mute);font-size:12.5px}
.sig{display:grid;grid-template-columns:1fr 1fr;gap:28px;margin-top:20px}
.sig div{border-top:1px solid var(--ink);padding-top:6px;font-size:12px;color:var(--mute);height:64px}
code{background:#eef2f6;padding:1px 5px;border-radius:4px;font-size:12.5px}
"""


def esc(x):
    return html.escape(str(x))


def _bar_chart(rows):
    """Inline SVG: one bar per row against its limit."""
    scale_max = 1.0
    for r in rows:
        scale_max = max(scale_max, r["max_ms"] * 1.4, (r["latency_ms"] or 0) * 1.1)
    w, label_w, h = 500, 230, 26
    height = h * len(rows) + 28
    parts = ['<svg viewBox="0 0 %d %d" width="100%%" role="img" aria-label="latency vs limit per row">' % (label_w + w + 60, height)]
    for i, r in enumerate(rows):
        y = 10 + i * h
        d = r["desc"] if len(r["desc"]) <= 26 else r["desc"][:25] + "…"
        label = "Row %s  %s" % (r["id"], d)
        parts.append('<text x="0" y="%d" font-size="11.5" fill="#14202e">%s</text>' % (y + 12, esc(label)))
        lim_x = label_w + r["max_ms"] / scale_max * w
        lat = r["latency_ms"]
        if lat is None:
            parts.append('<rect x="%d" y="%d" width="%d" height="14" fill="#c0392b" opacity=".25"/>' % (label_w, y, w))
            parts.append('<text x="%d" y="%d" font-size="11" fill="#c0392b">no response</text>' % (label_w + 8, y + 11))
        else:
            bw = max(2, lat / scale_max * w)
            colour = "#1b7f4b" if r["verdict"] == "PASS" else "#c0392b"
            parts.append('<rect x="%d" y="%d" width="%.1f" height="14" fill="%s" rx="2"/>' % (label_w, y, bw, colour))
            parts.append('<text x="%.1f" y="%d" font-size="11" fill="#14202e">%.1f ms</text>' % (label_w + bw + 6, y + 11, lat))
        parts.append('<line x1="%.1f" x2="%.1f" y1="%d" y2="%d" stroke="#14202e" stroke-width="1.5" stroke-dasharray="3 2"/>'
                     % (lim_x, lim_x, y - 3, y + 17))
    parts.append('<text x="%d" y="%d" font-size="10.5" fill="#5b6b7c">dashed line = response limit from the matrix</text>' % (label_w, height - 4))
    parts.append("</svg>")
    return "".join(parts)


def make_report(results_dir, out_name="report.html"):
    with open(os.path.join(results_dir, "results.json")) as fh:
        res = json.load(fh)
    rows = res["rows"]
    blame = None
    if any(r["verdict"] != "PASS" for r in rows):
        blame = blame_mod.blame_for_results(results_dir, res)
    timeline = blame_mod.drill_timeline(results_dir) if res.get("drill", {}).get("ran") else None
    dr = res.get("drill", {})
    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")

    h = ["<!doctype html><html lang='en'><meta charset='utf-8'>",
         "<title>QNX-FAT report - %s</title><style>%s</style>" % (esc(res["label"]), CSS),
         "<header><h1>QNX-FAT &mdash; Factory Acceptance Test report</h1>",
         "<p>Real-time cause-and-effect verification on QNX Neutrino 8.0</p></header><main>"]
    if not str(res.get("uname", "")).startswith("QNX"):
        h.append("<div class='card' style='border-color:#b7791f;background:#fffaf0'><b>Not a QNX run.</b> "
                 "These results come from the Linux emulation harness (development testing only). "
                 "Kernel tracing is unavailable and timings are not real-time evidence.</div>")

    h.append("<div class='card'><div class='verdict'><span class='badge %s'>%s</span><div>"
             "<b>Scenario: %s</b><br><span class='mute'>%d of %d matrix rows met their response limit</span></div></div>"
             % (res["verdict"], res["verdict"], esc(res["label"]), res["summary"]["pass"], res["summary"]["total"]))
    h.append("<div class='meta'>"
             "<div><b>Target OS</b>%s</div><div><b>Configuration</b>%s</div>"
             "<div><b>Run (UTC)</b>%s</div><div><b>Report built</b>%s</div>"
             "<div><b>Scan statistics (logicd)</b>%s scans, %s overruns, %s late, max gap %s ms</div></div></div>"
             % (esc(res.get("uname", "?")), esc(res.get("config", "")), esc(res["timestamp_utc"]), now,
                res["logic"]["scans"], res["logic"]["overruns"], res["logic"]["late"],
                "%.2f" % res["logic"]["max_gap_ms"]))

    h.append("<div class='card'><h2>1. Cause-and-effect matrix</h2><table><tr><th>#</th><th>Requirement</th>"
             "<th>Preset</th><th>Cause &rarr; Effect</th><th>Limit</th><th>Measured</th><th>Result</th></tr>")
    for r in rows:
        lat = "&ndash;" if r["latency_ms"] is None else "%.2f ms" % r["latency_ms"]
        note = "<div class='note'>%s</div>" % esc(r["note"]) if r["note"] else ""
        h.append("<tr><td>%s</td><td>%s%s</td><td><code>%s</code></td><td><code>%s</code> &rarr; <code>%s</code></td>"
                 "<td class='num'>%.0f ms</td><td class='num'>%s</td><td><span class='pill %s'>%s</span></td></tr>"
                 % (r["id"], esc(r["desc"]), note, esc(r["preset"] or "-"), esc(r["cause"]), esc(r["effect"]),
                    r["max_ms"], lat, r["verdict"], r["verdict"]))
    h.append("</table><p class='mute'>Response time = timestamp of the output change minus timestamp of the input change, "
             "both taken inside the <code>fatio</code> resource manager with <code>ClockCycles()</code>.</p>")
    h.append(_bar_chart(rows) + "</div>")

    h.append("<div class='card'><h2>2. Fault drill: <code>kill -9</code> on the logic process</h2>")
    if dr.get("ran"):
        sm = "&ndash;" if dr["safe_ms"] is None else "%.2f ms" % dr["safe_ms"]
        rc = "&ndash;" if dr["recovery_ms"] is None else "%.1f ms" % dr["recovery_ms"]
        h.append("<p><span class='pill %s'>%s</span> &nbsp;Killed pid %s. Outputs forced to safe state in <b>%s</b> "
                 "(limit %.0f ms), outputs safe: <b>%s</b>. Logic restarted by the supervisor after <b>%s</b>; "
                 "first matrix row re-tested: <b>%s</b>.</p>"
                 % (dr["verdict"], dr["verdict"], dr["killed_pid"], sm, dr["limit_ms"],
                    "yes" if dr["outputs_safe"] else "NO", rc, "PASS" if dr["post_restart_row_ok"] else "FAIL"))
        if dr.get("note"):
            h.append("<p class='note'>%s</p>" % esc(dr["note"]))
        if timeline and "wall_ms" in timeline:
            h.append("<p class='mute'>Kernel trace confirms the sequence: <code>FAT_DRILL_KILL</code> (fatrun) &rarr; "
                     "<code>FAT_SAFE_STATE_TRIPPED</code> (fatio), %.2f ms apart, %d scheduling events in between "
                     "(<code>fat_flight_drill.kev</code>).</p>" % (timeline["wall_ms"], timeline["sched_events"]))
        elif timeline and "error" in timeline:
            h.append("<p class='mute'>Trace cross-check unavailable: %s</p>" % esc(timeline["error"]))
        h.append("<p class='mute'>Why this works on QNX: the I/O driver is a separate user-space process. The kernel closes "
                 "the dead process's file descriptor and the driver's <code>close_ocb()</code> handler forces the safe state; "
                 "no other process is affected.</p>")
    else:
        h.append("<p class='mute'>Drill not run.</p>")
    h.append("</div>")

    if blame:
        h.append("<div class='card'><h2>3. Flight recorder: automated root-cause</h2>")
        fl = res.get("flight", {})
        if fl.get("requested") and not fl.get("available"):
            h.append("<p class='mute'>Kernel flight recorder unavailable in this run: %s</p>" % esc(fl.get("reason", "")))
        if blame["text"]:
            h.append("<div class='blame'>%s</div><p class='mute'>Method: %s</p>" % (esc(blame["text"]), esc(blame["method"])))
            det = blame.get("detail") or {}
            if det.get("cpu_table"):
                h.append("<table><tr><th>Process</th><th>pid</th><th>CPU time in window</th></tr>")
                for n, p, ms in det["cpu_table"]:
                    h.append("<tr><td>%s</td><td>%s</td><td class='num'>%.1f ms</td></tr>" % (esc(n), p, ms))
                h.append("</table>")
        else:
            h.append("<p class='mute'>No kernel trace or pidin evidence was collected for this run.</p>")
        for n in blame["notes"]:
            h.append("<p class='mute'>Note: %s</p>" % esc(n))
        h.append("</div>")

    h.append("<div class='card'><h2>Sign-off</h2><div class='sig'><div>Tested by (name / signature / date)</div>"
             "<div>Witnessed by (name / signature / date)</div></div>"
             "<p class='mute' style='margin-top:14px'>Limitations: this run executed on the target shown above. "
             "If the target is a QEMU virtual machine, absolute timings include host scheduling noise and are not representative "
             "of real hardware; re-run on the production target for formal acceptance. A PASS means the defined matrix rows met "
             "their limits in this run, not that the system is free of timing faults.</p></div>")
    h.append("</main></html>")
    out = os.path.join(results_dir, out_name)
    with open(out, "w") as fh:
        fh.write("".join(h))
    return out
