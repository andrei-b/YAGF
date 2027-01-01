import base64
import hashlib
from io import BytesIO
import json
import os
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
try:
    import fastimr_book
    import fastimr_ocr
finally:
    sys.path.pop(0)


class FastImrBookTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.source = "f"*64
        self.reader = Mock()
        self.reader.return_value = SimpleNamespace(samples=[1, 2, 3, 4], labels=["A", "B", "1", "2"])
        replacement = SimpleNamespace(BookReader=self.reader)
        modules = patch.dict(sys.modules, fastimr=replacement)
        modules.start()
        self.addCleanup(modules.stop)

    def test_extract_and_fit_other_pages_only(self):
        buf = BytesIO()
        Image.new("L", (44, 18), 60).save(buf, "PNG")
        key = hashlib.sha256(buf.getvalue()).hexdigest()
        run = dict(engine="fastimr", model="FastIMR (inline)", source_sha256=self.source,
                   input_sha256=key, role="primary", output={"requested_crops": [[2, 1, 30, 14]]})
        history = dict(inputs={key: base64.b64encode(buf.getvalue()).decode()},
                       runs=[run, run, dict(run, role="spelling-formula")])
        project = dict(document=dict(pages=[dict(number=n, recognition_history=history)
                                            for n in (1, 2, 3)]))
        fastimr_book.extract(project, self.directory)
        manifest = self.directory / "review.json"
        rows = json.loads(manifest.read_text())
        self.assertEqual(len(rows), 3)
        rows[0]["latex"] = "A_{1}"
        rows[1]["latex"] = "B_{2}"
        manifest.write_text(json.dumps(rows))
        with self.assertRaises(FileExistsError):
            fastimr_book.extract(project, self.directory)
        fastimr_book.build(project, self.directory)
        directory = self.directory / "profiles"
        self.assertIsNone(fastimr_ocr.load_book(directory, "e"*64, 1))
        self.assertIsNone(fastimr_ocr.load_book(directory, self.source, None))
        loaded = fastimr_ocr.load_book(directory, self.source, 1)
        self.assertIs(loaded, self.reader.return_value)
        samples, = self.reader.call_args.args
        (image, text), = samples
        self.assertEqual((text, image.size, image.getextrema()), ("B_{2}", (30, 14), (60, 60)))

        # A combined project can be in a different order than the book.
        project["document"]["page_sources"] = [{"page": n} for n in (12, 1, 4)]
        fastimr_book.build(project, self.directory)
        fastimr_ocr.load_book(directory, self.source, 1, source_page=12)
        samples, = self.reader.call_args.args
        self.assertEqual([text for _, text in samples], ["B_{2}"])
        fastimr_ocr.load_book(directory, self.source, 3, source_page=1)
        samples, = self.reader.call_args.args
        self.assertEqual([text for _, text in samples], ["A_{1}"])
        legacy = directory / (self.source + ".json")
        data = json.loads(legacy.read_text())
        del data["page_basis"]
        legacy.write_text(json.dumps(data))
        self.assertIsNone(fastimr_ocr.load_book(directory, self.source, 1, source_page=12))
        project["document"]["page_sources"][0]["page"] = 0
        with self.assertRaises(ValueError):
            fastimr_book.build(project, self.directory)

    def test_invalid_profiles_cannot_replace_the_reader(self):
        path = self.directory / (self.source + ".json")
        for data in ("not json", "{}", '{"version": 1, "source_sha256": "wrong"}',
                     json.dumps(dict(source_sha256=self.source, version=1, examples=[{}]))):
            path.write_text(data)
            self.assertIsNone(fastimr_ocr.load_book(self.directory, self.source, 2))
        self.reader.assert_not_called()

    def test_native_regions_use_the_correct_book_page_and_pixels(self):
        source = self.directory / "scan.djvu"
        source.write_bytes(b"the original document")
        key = hashlib.sha256(source.read_bytes()).hexdigest()
        rows = [dict(page=n, box=[1, 2, 20, 14], latex=text)
                for n, text in [(3, "A_{1}"), (5, "B_{2}"), (4, "")]]
        rows.append(dict(page=3, box=[22, 2, 20, 14], latex="B_{1}"))
        manifest = self.directory / "review.json"
        manifest.write_text(json.dumps(dict(source_sha256=key, examples=rows)))
        with patch.object(fastimr_book, "_page",
                          side_effect=lambda path, n: Image.new("L", (44, 18), n)) as render:
            fastimr_book.build_djvu(source, self.directory)
            self.assertEqual(render.call_count, 2)
        profile = self.directory / "profiles" / (key + ".json")
        before = profile.read_bytes()
        fastimr_ocr.load_book(profile.parent, key, 3)
        samples, = self.reader.call_args.args
        (crop, text), = samples
        self.assertEqual((text, crop.size, crop.getextrema()), ("B_{2}", (20, 14), (5, 5)))

        source.write_bytes(b"different document")
        with patch.object(fastimr_book, "_page") as render, self.assertRaises(ValueError):
            fastimr_book.build_djvu(source, self.directory)
        render.assert_not_called()
        self.assertEqual(profile.read_bytes(), before)

    def test_bad_native_regions_do_not_produce_a_profile(self):
        path = self.directory / "scan.djvu"
        path.write_bytes(b"scan")
        key = hashlib.sha256(path.read_bytes()).hexdigest()
        sample = dict(page=1, box=[0, 0, 20, 14], latex="X_{1}")
        for rows in ([sample, sample], [dict(sample, page=0)], [dict(sample, page=True)],
                     [dict(sample, box=[1, 1, 50, 14])], [dict(sample, box=[0, 0, -3, 10])],
                     [dict(sample, box=[0, 0, 2, 2])], [dict(sample, latex="  ")]):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                (self.directory / "review.json").write_text(json.dumps(
                    dict(source_sha256=key, examples=rows)))
                with patch.object(fastimr_book, "_page", return_value=Image.new("L", (40, 20))):
                    fastimr_book.build_djvu(path, self.directory)
        self.assertFalse((self.directory / "profiles").exists())
        self.reader.assert_not_called()

    def test_book_measures_are_saved_but_not_reused_for_an_excluded_image(self):
        scans = self.directory / "scans"
        scans.mkdir()
        for name, value in (("one.png", 13), ("copy.png", 13), ("two.PNG", 90), ("three.png", 53)):
            Image.new("L", (45, 28), value).save(scans / name)
        fastimr_book.index_images(scans, self.directory)
        with self.assertRaises(FileExistsError):
            fastimr_book.index_images(scans, self.directory)
        manifest = self.directory / "review.json"
        data = json.loads(manifest.read_text())
        data["examples"] = [dict(image=name, box=[1, 2, 20, 15], latex=latex)
                            for name, latex in (("one.png", "X_{1}"), ("two.PNG", "Y^{2}"))]
        manifest.write_text(json.dumps(data))
        measures = {"normal": {"glyph_count": 40, "glyph_fraction": .8},
                    "subscript": {"glyph_count": 10, "glyph_fraction": .2, "script_scale": .63}}
        self.reader.return_value.proportions = measures
        fit = dict(input=True, output=True, glyph_count=44, class_count=6)
        self.reader.return_value.adaptation = fit
        with patch("builtins.print") as output:
            fastimr_book.build_images(scans, self.directory)
        output.assert_any_call("  Normal  40 symbols (80.0%)")
        output.assert_any_call("  Subscript  10 symbols (20.0%), estimated size 63.0% of normal")
        output.assert_any_call("  Per-book layers  input and output (44 distinct glyphs, 6 classes)")
        folder = self.directory / "profiles"
        profile, = folder.iterdir()
        saved = json.loads(profile.read_text())
        self.assertEqual(saved["proportions"], measures)
        self.assertEqual(saved["adaptation"], fit)
        self.assertEqual(len(saved["images"]), 3)
        for name, page, expected in (("copy.png", 88, [90]), ("two.PNG", 1, [13]),
                                     ("three.png", 1, [13, 90])):
            source = data["images"][name]
            self.assertIs(fastimr_ocr.load_book(folder, source, page), self.reader.return_value)
            samples, = self.reader.call_args.args
            self.assertEqual([crop.getpixel((1, 2)) for crop, _ in samples], expected)
            self.assertEqual(self.reader.call_args.kwargs, {})

        self.reader.reset_mock()
        self.assertIsNone(fastimr_ocr.load_book(folder, self.source, 1))
        saved["images"] = sorted([*saved["images"], self.source])
        profile.write_text(json.dumps(saved))
        self.assertIsNone(fastimr_ocr.load_book(folder, self.source, 1))
        self.reader.assert_not_called()

    def test_inspect_reports_only_the_fitted_layers_after_page_exclusion(self):
        source = self.directory / "volume.djvu"
        source.write_bytes(b"sample document")
        reviewed = [(page, Image.new("L", (20, 15), page), label)
                    for page, label in ((8, "A"), (12, "B"), (5, "C"))]
        self.reader.return_value.adaptation = dict(input=True, output=True, glyph_count=44, class_count=6)
        fastimr_book._save(self.directory, fastimr_book._digest(source), reviewed)
        folder = self.directory / "profiles"
        profile, = folder.iterdir()
        original = profile.read_bytes()
        self.reader.return_value.adaptation = dict(input=False, output=True, glyph_count=32, class_count=4)
        self.reader.return_value.proportions = {"subscript": dict(glyph_count=3, glyph_fraction=.125)}
        with patch("builtins.print") as output:
            self.assertTrue(fastimr_book.inspect_profile(source, folder, 12))
        examples, = self.reader.call_args.args
        self.assertEqual([s for _, s in examples], ["A", "C"])
        output.assert_any_call("  Per-book layers  output (32 distinct glyphs, 4 classes)")
        output.assert_any_call("  Subscript  3 symbols (12.5%)")
        self.assertEqual(profile.read_bytes(), original)
        self.assertEqual(list(folder.iterdir()), [profile])

    def test_inspect_handles_a_missing_profile_or_invalid_source(self):
        source = self.directory / "page.jp2"
        with self.assertRaises(ValueError):
            fastimr_book.inspect_profile(source, self.directory, 1)
        source.write_bytes(b"unindexed page")
        with self.assertRaises(ValueError):
            fastimr_book.inspect_profile(source, self.directory, 0)
        with patch("builtins.print") as output:
            self.assertFalse(fastimr_book.inspect_profile(source, self.directory, 1))
        output.assert_called_once_with("No usable profile for this page. YAGF will use the shared reader.")
        self.reader.assert_not_called()

    def test_optional_layer_selection_only_trains_on_other_source_pages(self):
        reviewed = [(page, Image.new("L", (20, 15), page), label)
                    for page, label in ((8, "A"), (12, "B"), (5, "C"))]
        fastimr_book._save(self.directory, self.source, reviewed)
        folder = self.directory / "profiles"

        def capture(examples, *, layers):
            return layers, [c for _, c in examples]

        with patch.dict(os.environ, YAGF_FASTIMR_BOOK_LAYERS=" Input "):
            with patch.object(sys.modules["fastimr"], "BookReader", capture):
                result = fastimr_ocr.load_book(folder, self.source, 1, source_page=12)
                self.assertEqual(result, ("input", ["A", "C"]))
            # Older FastIMR releases still get the filtered visual profile.
            with patch.object(sys.modules["fastimr"], "BookReader", lambda items: len(items)):
                self.assertEqual(fastimr_ocr.load_book(folder, self.source, 1, source_page=12), 2)

    def test_image_reviews_require_recorded_files_and_valid_regions(self):
        scans = self.directory / "scans"
        scans.mkdir()
        path = scans / "scan.png"
        Image.new("L", (40, 20), 11).save(path)
        (scans / "link.png").symlink_to(path)
        fastimr_book.index_images(scans, self.directory)
        manifest = self.directory / "review.json"
        data = json.loads(manifest.read_text())
        self.assertEqual(list(data["images"]), ["scan.png"])
        row = dict(image="scan.png", box=[0, 0, 20, 14], latex="X_{1}")
        for rows in ([row, row], [dict(row, image="../scan.png")], [dict(row, image="link.png")],
                     [dict(row, box=[30, 0, 20, 14])], [dict(row, box=[True, 1, 20, 14])], []):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                manifest.write_text(json.dumps(dict(data, examples=rows)))
                fastimr_book.build_images(scans, self.directory)
        manifest.write_text(json.dumps(dict(data, examples=[row])))
        Image.new("L", (40, 20), 12).save(path)
        with self.assertRaises(ValueError):
            fastimr_book.build_images(scans, self.directory)
        self.reader.assert_not_called()
        self.assertFalse((self.directory / "profiles").exists())

    def test_overlapping_image_collections_abstain(self):
        scans = self.directory / "scans"
        scans.mkdir()
        for i in (1, 2):
            Image.new("L", (40, 20), i).save(scans / f"{i}.png")
        for i in (2, 3):
            Image.new("L", (40, 20), i).save(scans / f"{i}.png")
            directory = self.directory / str(i)
            fastimr_book.index_images(scans, directory)
            manifest = directory / "review.json"
            review = json.loads(manifest.read_text())
            review["examples"] = [dict(image="2.png", box=[0, 0, 20, 14], latex="X_{1}")]
            manifest.write_text(json.dumps(review))
            fastimr_book.build_images(scans, directory)
            profile, = (directory / "profiles").iterdir()
            profile.rename(self.directory / profile.name)
        self.reader.reset_mock()
        self.assertIsNone(fastimr_ocr.load_book(self.directory, review["images"]["1.png"], 4))
        self.reader.assert_not_called()

    def test_fallback_keeps_the_correct_crop_and_display_skips_profile(self):
        scan = Image.new("L", (40, 16), 0)
        boxes = [(0, 0, 20, 16), (20, 0, 40, 16)]
        generic = Mock()
        generic.recognize_many.side_effect = lambda images: [
            SimpleNamespace(latex="x_{1}", confidence=.95, math_score=.99) for _ in images]
        self.reader.recognize.side_effect = [(r"\alpha>\beta", .97), None]
        answers = fastimr_ocr.recognize({"inline": generic}, scan, boxes, time.monotonic()+10,
                                          book=self.reader)
        self.assertEqual(answers[0]["verification"], "book-glyphs")
        self.assertEqual(answers[0]["text"], r"\alpha>\beta")
        self.assertEqual(answers[1]["text"], "x_{1}")
        self.assertEqual(answers[1]["box"], [20, 0, 20, 16])
        for mode in ("expression", "display"):
            fastimr_ocr.recognize({mode: generic}, scan, boxes, time.monotonic()+10,
                                  book=self.reader)
        self.assertEqual(self.reader.recognize.call_count, 2)

    def test_failed_replace_leaves_only_the_previous_profile(self):
        folder = self.directory / "profiles"
        folder.mkdir()
        profile = folder / (self.source + ".json")
        profile.write_text("previous")
        reviewed = [(1, Image.new("L", (24, 14), 180), "x_{2}")]
        with patch.object(Path, "replace", side_effect=OSError("cannot write")), self.assertRaises(OSError):
            fastimr_book._save(self.directory, self.source, reviewed)
        self.assertEqual(profile.read_text(), "previous")
        self.assertEqual(list(folder.iterdir()), [profile])
