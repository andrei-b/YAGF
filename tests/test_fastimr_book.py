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
