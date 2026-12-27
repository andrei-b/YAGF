from collections import Counter
import hashlib
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import formula_pilot


class FormulaPilotTests(unittest.TestCase):
    def test_counterbalance_is_deterministic_and_uses_each_crop_once(self):
        cases = {str(i): {"book": "H" if i < 15 else "T", "kind": ("inline", "display", "multiline")[i % 3]}
                 for i in range(30)}
        groups = formula_pilot.assignments(cases)
        self.assertEqual(groups, formula_pilot.assignments(dict(reversed(list(cases.items())))))
        self.assertEqual({row["id"] for row in groups["A"]}, set(cases))
        for group in groups.values():
            self.assertEqual(Counter(row["mode"] for row in group), {"assisted": 15, "manual": 15})
        for left, right in zip(*groups.values(), strict=True):
            self.assertEqual(left["id"], right["id"])
            self.assertNotEqual(left["mode"], right["mode"])

    def test_matching_readers_are_verified_against_crop_and_reference(self):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary)
            images = directory / "images"
            images.mkdir()
            crop = b"crop fixture"
            (images / "x.png").write_bytes(crop)
            rule = dict(id="x", kind="inline", math="x=1", book="H", source_page=15)
            (directory / "rules.jsonl").write_text(json.dumps(rule) + "\n")
            files = []
            for engine in ("unimernet", "paddle"):
                path = directory / (engine + ".json")
                data = dict(engine=engine, samples={"x": {"image_sha256": hashlib.sha256(crop).hexdigest(),
                            "reference": "x=1", "book": "H"}}, predictions={"x": {"latex": "x=1", "seconds": 1}})
                path.write_text(json.dumps(data))
                files.append(path)
            self.assertEqual(formula_pilot.read_cases(directory, *files)["x"]["page"], 15)
            (images / "x.png").write_bytes(b"wrong image")
            with self.assertRaisesRegex(ValueError, "Crops or references differ"):
                formula_pilot.read_cases(directory, *files)

    def test_report_separates_active_time_from_draft_latency(self):
        cases = {
            key: {"id": key, "book": "H", "kind": "display", "reference": "x=1",
                  "first": {"latex": "x=2", "seconds": 3}, "second": {"latex": "x=1", "seconds": 10}}
            for key in ("one", "two")
        }
        with TemporaryDirectory() as temporary:
            directory = Path(temporary)
            submission = directory / "submission.json"
            fingerprint, groups = formula_pilot.protocol(cases)
            rows = [{**task, "latex": "x=1", "active_ms": 5000,
                     "requested_paddle": task["mode"] == "assisted", "used_paddle": task["mode"] == "assisted"}
                    for task in groups["A"]]
            submission.write_text(json.dumps({"pilot": fingerprint, "session": "test-session", "group": "A",
                                              "trials": rows}))
            args = SimpleNamespace(output=directory / "report.json", renderer=None, chrome=None, results=[submission])
            renderer = Mock()
            renderer.render_equation.return_value = SimpleNamespace(error=False)
            renderer.compare_rendered_equations.return_value = False
            with patch.object(formula_pilot, "official_renderer", return_value=renderer), patch("builtins.print"):
                formula_pilot.report(cases, args)
            summary = json.loads(args.output.read_text())
            self.assertEqual(summary["automatic"]["unimernet_edits"], 2)
            self.assertEqual(summary["human"]["manual"]["median_with_model_seconds"], 5)
            self.assertEqual(summary["human"]["assisted"]["median_active_seconds"], 5)
            self.assertEqual(summary["human"]["assisted"]["median_with_model_seconds"], 18)
            self.assertEqual(summary["human"]["assisted"]["paddle_drafts_used"], 1)
            self.assertEqual(summary["paired"], {"crops": 0})

    def test_paired_times_compare_only_crops_submitted_in_both_modes(self):
        manual = dict(id="x", submitted=True, active_seconds=13, total_seconds=13)
        assisted = dict(id="x", submitted=True, active_seconds=5, total_seconds=14)
        skipped = dict(id="y", submitted=False, active_seconds=100, total_seconds=100)
        result = formula_pilot.paired_times({"manual": [manual, dict(manual, id="y")],
                                           "assisted": [assisted, skipped]})
        self.assertEqual(result, {"crops": 1, "median_seconds_saved": {"active_seconds": 8, "total_seconds": -1}})


if __name__ == "__main__":
    unittest.main()
