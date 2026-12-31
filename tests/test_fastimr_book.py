import base64
import hashlib
from io import BytesIO
import json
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
