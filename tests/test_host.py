"""Host-side tests with fabricated trace/pidin text (no QNX needed).
Run: python3 -m unittest discover -s tests"""
import json, os, sys, tempfile, unittest
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "host"))
import blame, report

TRACE = """\
t:0x00000100 CPU:00 THREAD :THRUNNING   pid:100 tid:1
t:0x00000200 CPU:00 USREVENT:EVENT:FAT_ROW_START id=3 cause=X1=1 effect=Y0=0 limit_ms=30.0
t:0x00000300 CPU:00 USREVENT:EVENT:FAT_ROW_CAUSE id=3
t:0x00000310 CPU:00 THREAD :THREADY     pid:200 tid:2
t:0x00000320 CPU:00 THREAD :THRUNNING   pid:300 tid:1
t:0x00000900 CPU:00 USREVENT:EVENT:FAT_ROW_MISS id=3 elapsed_ms=8.00 limit_ms=30.0 lat_ms=-1.00
t:0x00000a00 CPU:00 THREAD :THRUNNING   pid:200 tid:2
"""
PIDIN = """     pid tid name               prio STATE       Blocked
       1   1 procnto-smp-instr    0f READY
     200   2 logicd              40r RECEIVE
     300   1 loadgen             50r RUNNING
"""
WRAP = """\
t:0xfffff000 CPU:00 USREVENT:EVENT:FAT_ROW_START id=1 cause=X1=1 effect=Y0=0 limit_ms=30.0
t:0xfffff100 CPU:00 USREVENT:EVENT:FAT_ROW_CAUSE id=1
t:0xfffff200 CPU:01 THREAD :THREADY     pid:200 tid:2
t:0xfffff300 CPU:01 THREAD :THRUNNING   pid:300 tid:1
t:0x00000f00 CPU:00 USREVENT:EVENT:FAT_ROW_MISS id=1 elapsed_ms=2.00 limit_ms=30.0 lat_ms=-1.00
t:0x00001000 CPU:01 THREAD :THRUNNING   pid:200 tid:2
"""
DRILL = """\
t:0x100 CPU:00 USREVENT:EVENT:FAT_DRILL_KILL pid=200 wall_ns=1000000000
t:0x180 CPU:00 THREAD :THRUNNING   pid:50 tid:1
t:0x200 CPU:00 USREVENT:EVENT:FAT_SAFE_STATE_TRIPPED trips=1 wall_ns=1000400000
"""
class T(unittest.TestCase):
    def test_wraparound_and_calibration(self):
        ev, names = blame.parse_trace(WRAP.splitlines())
        names.update({200: "logicd", 300: "loadgen"})
        r = blame.analyse_misses(ev, names, 200)
        self.assertTrue(r["calibrated"])
        self.assertEqual(r["culprit"][0], "loadgen")
        # START..MISS = 0x1f00 ticks = 2.00 ms; CAUSE..MISS = 0x1e00 ticks
        self.assertAlmostEqual(r["window_ms"], 2.0 * 0x1e00 / 0x1f00, places=3)
    def test_row_id_exact(self):
        txt = TRACE.replace("FAT_ROW_START id=3", "FAT_ROW_START id=33")
        ev, names = blame.parse_trace(txt.splitlines())
        r = blame.analyse_misses(ev, {300: "loadgen"}, 200)
        self.assertFalse(r["calibrated"])     # START for id=3 missing -> falls back to CAUSE window
    def test_drill_timeline(self):
        import unittest.mock as m
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, "fat_flight_drill.kev"), "w").close()
            with m.patch.object(blame, "decode_kev", return_value=(DRILL.splitlines(), None)):
                t = blame.drill_timeline(d)
        self.assertAlmostEqual(t["wall_ms"], 0.4)
        self.assertEqual(t["sched_events"], 1)
    def test_trace_blame(self):
        ev, names = blame.parse_trace(TRACE.splitlines())
        names.update({200: "logicd", 300: "loadgen"})
        r = blame.analyse_misses(ev, names, 200)
        self.assertEqual(r["row"], 3)
        self.assertEqual(r["culprit"][0], "loadgen")
        self.assertGreater(r["logic_wait_ms"], 0)
    def test_pidin(self):
        b = blame.pidin_blame(PIDIN)
        self.assertEqual(b["hogs"][0]["name"], "loadgen")
        self.assertEqual(b["logic_prio"], 40)
    def test_report(self):
        res = {"tool":"qnx-fat","label":"bad","timestamp_utc":"x","config":"c","uname":"QNX",
          "rows":[{"id":1,"desc":"ESTOP stops pump","preset":"X4=1","cause":"X1=1","effect":"Y0=0",
                   "max_ms":30,"latency_ms":None,"verdict":"FAIL","note":"no response"},
                  {"id":2,"desc":"ok","preset":"-","cause":"X0=1","effect":"Y1=0","max_ms":40,
                   "latency_ms":12.5,"verdict":"PASS","note":""}],
          "summary":{"total":2,"pass":1,"fail":1},
          "logic":{"pid":5,"scans":10,"overruns":1,"late":0,"max_gap_ms":3.0},
          "drill":{"ran":True,"killed_pid":5,"safe_ms":1.2,"limit_ms":100,"outputs_safe":True,"restarted":True,
                   "recovery_ms":40,"post_restart_row_ok":True,"verdict":"PASS","note":""},
          "flight":{"requested":True,"first_miss_row":1,"reason":""},"verdict":"FAIL"}
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d,"results.json"),"w") as fh: json.dump(res, fh)
            with open(os.path.join(d,"fat_pidin.txt"),"w") as fh: fh.write(PIDIN)
            p = report.make_report(d)
            with open(p) as fh: h = fh.read()
            self.assertIn("loadgen", h); self.assertIn("FAIL", h); self.assertIn("<svg", h)
if __name__ == "__main__": unittest.main()
