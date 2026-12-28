"""Validate synthetic recordings written by recorder_test.c. Run from its output folder."""
import csv
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import profile_report as report


class ProfileTests(unittest.TestCase):
    def setUp(self):
        self.path = Path("fixture.csv")
        self.rows = report.load(self.path)

    def test_known_workload(self):
        result = report.summary(self.path, self.rows)
        self.assertEqual((result["count"], result["late"], result["no_flip"]), (600, 12, 300))
        self.assertEqual(result["fps"] * 2, result["hz"])
        self.assertEqual(result["compile_pcs"], [("80012340", 12)])
        self.assertEqual(result["scopes"]["compile"]["late_extra"], 12)
        self.assertEqual(result["scopes"]["lightrec"]["mean"], 6.5)
        self.assertEqual(result["scopes"]["gp0"]["mean"], 1.5)
        self.assertEqual(result["scopes"]["texture"]["mean"], 1)
        self.assertEqual((result["p95"], result["p99"]), (16.667, 28.667))
        self.assertEqual(result["totals"]["recompiled"], 11)
        self.assertAlmostEqual(sum(d["share"] for d in result["scopes"].values()), 100)

    def test_jit_phases_and_repeated_pc(self):
        p = Path("jit.csv")
        rows = report.load(p)
        self.assertEqual(len(rows), 600)
        s = report.summary(p, rows)
        j = s["jit"]
        self.assertEqual(j["phases_us"], dict(Build=730, Realize=670, Buffer=290, Emit=360, Finish=60))
        self.assertEqual((j["captured"], j["omitted"], j["unique_pcs"]), (4, 0, 2))
        self.assertEqual((j["fresh_us"], j["replacements_us"], j["failures_us"]), (1000, 500, 610))
        self.assertEqual(j["repeated"][0]["hash_changes"], 1)
        self.assertEqual(j["spikes"][0]["next_limiter_us"], 5000)
        self.assertEqual(j["spikes"][0]["next_drops"], 1)
        self.assertEqual(s["totals"]["jit_alloc_retry"], 1)
        self.assertAlmostEqual(sum(d["share"] for d in s["scopes"].values()), 100)
        html = report.render([(s,rows)])
        self.assertIn("Repeated addresses", html)
        self.assertIn('href="#recording-0"', html)
        self.assertIn('id="recording-0"', html)
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "blocks.csv"
            report.jit_report.write_events(output, [(report.summary(self.path,self.rows), self.rows), (s,rows)])
            with output.open() as f:
                events = list(csv.DictReader(f))
            self.assertEqual([e["previous_hash"] for e in events], ["unseen","same","changed","unseen"])
            self.assertEqual(events[1]["replaced"], "1")
            self.assertEqual(events[3]["failed"], "1")

    def test_jit_capacity_and_restart(self):
        p = Path("jit_many.csv")
        rows = report.load(p)
        s = report.summary(p, rows)
        self.assertEqual(s["metadata"]["pal"], 1)
        self.assertEqual(s["jit"]["captured"], 2048)
        self.assertEqual(s["jit"]["omitted"], 4)
        self.assertEqual(s["totals"]["blocks"], 2052)
        self.assertIn("Detail buffer full", report.render([(s,rows)]))
        self.assertFalse(report.load(Path("jit_reset.csv"))[0]["jit_trace"])
        row = report.load(Path("jit_again.csv"))[0]
        self.assertTrue(row["jit_trace"].startswith("FEED0000:FFFFFFFF:"))

    def test_reject_jit_corruption(self):
        row = report.load(Path("jit.csv"))[0]
        trace = row["jit_trace"]
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "bad.csv"
            for changes in (dict(jit_trace=trace[:-1]), dict(jit_trace=trace.split("|")[0]),
                            dict(jit_trace=trace[:-2]+"FF"), dict(jit_emit_us=1001),
                            dict(jit_omitted=1), dict(recompiled=0), dict(max_compile_pc=123),
                            dict(code_bytes=101), dict(schema=3)):
                with p.open("w", newline="") as f:
                    out = csv.DictWriter(f, fieldnames=row.keys())
                    out.writeheader()
                    out.writerow(dict(row, window=1, **changes))
                with self.assertRaisesRegex(ValueError, "JIT trace|unsupported schema"):
                    report.load(p)

    def test_wait(self):
        path = Path("wait.csv")
        rows = report.load(path)
        result = report.summary(path, rows)
        self.assertEqual(len(rows), 600)
        self.assertEqual(result["totals"]["wait_loops"], 60000)
        self.assertEqual(result["totals"]["wait_batches"], 600)
        self.assertIn("60,000 loops advanced", report.render([(result, rows)]))
        with tempfile.TemporaryDirectory() as temp:
            p = Path(temp) / "wait.csv"
            for changes in ({"disc": "SCUS94467"}, {"wait_loops": 257},
                            {"wait_batches": 0}, {"schema": 2}, {"hle": 1}):
                with p.open("w", newline="") as f:
                    out = csv.DictWriter(f, fieldnames=rows[0].keys())
                    out.writeheader()
                    out.writerow(dict(rows[0], window=1, **changes))
                with self.assertRaisesRegex(ValueError, "wait measurements|unsupported schema"):
                    report.load(p)

    def test_partial_and_failed(self):
        self.assertEqual(len(report.load(Path("short.csv"))), 2)
        self.assertEqual(len(report.load(Path("reset.csv"))), 1)
        with self.assertRaises(ValueError):
            report.load(Path("failed.csv"))

    def test_reject_bad_traces(self):
        lines = self.path.read_text().splitlines()
        with tempfile.TemporaryDirectory() as temp:
            p = Path(temp) / "bad.csv"
            for broken in [lines[:-1], [*lines[:2], lines[1], *lines[3:]],
                           [lines[0], lines[1].replace("28667", "28666"), *lines[2:]],
                           [lines[0], lines[1].replace("fixture", "other"), *lines[2:]]]:
                p.write_text("\n".join(broken))
                with self.assertRaises(ValueError):
                    report.load(p)

    def test_cache_breakdown(self):
        path = Path("cache.csv")
        rows = report.load(path)
        result = report.summary(path, rows)
        c = result["cache"]
        # The write at word 64 reaches only the 8-bit page. The 4-bit
        # page stays live. Switching blend modes also saves a 33 us swizzle.
        self.assertEqual((c["capacity"], c["peak"], c["free_fills"], c["untracked"]), (8, 3, 8, 7))
        self.assertEqual(result["totals"]["idx_after_broad"], 0)
        self.assertEqual(result["totals"]["idx_after_write"], 2)
        self.assertEqual(result["totals"]["idx_evict"], 2)
        self.assertEqual(c["times_us"]["idx_swizzle_us"], 330)
        self.assertEqual(sum(c["times_us"].values()), sum(r["texture_us"] for r in rows))
        self.assertAlmostEqual(sum(d["share"] for d in result["scopes"].values()), 100)
        self.assertIn("After broad invalidation only", report.render([(result, rows)]))
        # V4/V5 traces can still carry legitimate broad refills.
        legacy = [dict(r) for r in rows]
        legacy[0].update(idx_after_broad=1)
        report.check_probe(legacy[0], 2)
        old = report.summary(path, legacy)
        self.assertEqual(old["totals"]["idx_after_broad"], 1)
        self.assertEqual(old["cache"]["untracked"], 6)
        for bad in (dict(idx_after_broad=50), dict(idx_peak=33), dict(idx_lock_us=999999),
                    dict(idx_invalid=9999), dict(cache_probe_us=999999)):
            with self.assertRaises(ValueError):
                report.check_probe(dict(rows[0], **bad), 2)

    def test_legacy(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "v3.csv"
            fields = sorted(report.FIELDS)
            with path.open("w", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=fields, extrasaction="ignore")
                writer.writeheader()
                for r in self.rows:
                    writer.writerow(dict(r, schema=1, build="oldv3_", ram_mb=128,
                                         index_miss=16, tex_invalid=16, pal_miss=3, pal_invalid=3))
            rows = report.load(path)
            result = report.summary(path, rows)
            self.assertEqual(result["cache"], dict(index_ceiling=224, palette_ceiling=3))
            self.assertIn("V3 estimate", report.render([(result, rows)]))
            # Explicitly corrupt the schema marker in a valid V1 header.
            text = path.read_text().splitlines()
            line = text[1].split(",")
            line[fields.index("schema")] = "2"
            text[1] = ",".join(line)
            path.write_text("\n".join(text))
            with self.assertRaises(ValueError):
                report.load(path)

    def test_report(self):
        self.rows[50].update(reg_temp_fail=1, reg_fail_pc=0x80001234)
        a = report.summary(Path("<test>.csv"), self.rows)
        self.rows[0]["pgxp"] = 3
        b = report.summary(self.path, self.rows)
        html = report.render([(a, self.rows), (b, self.rows)])
        self.assertIn("settings differ", html)
        self.assertIn("&lt;test&gt;", html)
        self.assertIn("80001234", html)
        self.assertIn("Synthetic test data", html)


if __name__ == "__main__":
    unittest.main()
