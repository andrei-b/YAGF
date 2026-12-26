import base64
import hashlib
from io import BytesIO
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET

import cv2
import numpy as np
from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import book_script_reread as book
from book_script_context import BookContext
from book_stroke_restore import StrokeRestorer, scanner_view
from formula_tool import page_image


def script(base, label, role="sub", outside="0"):
    script_tag = "msub" if role == "sub" else "msup"
    kind = "mn" if label.isdigit() else "mi"
    return ET.fromstring(f"<mrow><{script_tag}><mi>{base}</mi><{kind}>{label}</{kind}>"
                         f"</{script_tag}><mo>=</mo><mn>{outside}</mn></mrow>")


def glyph(letter):
    canvas = np.zeros((24, 24), np.uint8)
    cv2.putText(canvas, letter, (1, 21), cv2.FONT_HERSHEY_SIMPLEX, .85, 255, 2)
    x, y, w, h = cv2.boundingRect(canvas)
    return canvas[y:y+h, x:x+w]


def formula(ink, role="sub"):
    image = Image.new("RGB", (72, 55), "white")
    draw = ImageDraw.Draw(image)
    draw.rectangle((4, 16, 22, 42), fill="black")
    xy = (25, 33 if role == "sub" else 5)
    image.paste((0, 0, 0), (*xy, xy[0]+ink.shape[1], xy[1]+ink.shape[0]), Image.fromarray(ink))
    draw.rectangle((55, 20, 66, 40), fill="black")
    return image


class FormulaBookTests(unittest.TestCase):
    def test_geometry_keeps_small_glyph_attached_to_its_original_base(self):
        for role in book.ROLES:
            image = formula(glyph("2"), role)
            regions = book.script_regions(image)
            self.assertEqual(len(regions), 1)
            region = regions[0]
            self.assertEqual((region.role, region.anchor), (role, (4, 16, 23, 43)))
            self.assertEqual(book.align(script("x", "2", role), regions)[(0, 1)][1], "2")
            self.assertEqual(book.align(script("x", "2", "sup" if role == "sub" else "sub"), regions), {})

    def test_cross_role_match_excludes_own_page_and_overlapping_examples(self):
        ink, rival = glyph("2"), glyph("4")
        first = book.Example("p1", "sup", "2", (0, 0, 24, 24), ink, "reviewed")
        duplicate = book.Example("p1", "sup", "2", (1, 1, 24, 24), ink, "agreement")
        second = book.Example("p2", "sup", "2", (0, 0, 24, 24), ink, "reviewed")
        other = book.Example("p2", "sub", "4", (24, 0, 48, 24), rival, "reviewed")
        query = book.Region("sub", (0, 0, 20, 20), (0, 0, 0, 0), ink)
        self.assertIsNone(book.GlyphBank([first, duplicate, other]).match(query, "p3", book.ROLES))
        bank = book.GlyphBank([first, duplicate, second, other])
        self.assertIsNone(bank.match(query, "p2", book.ROLES))
        self.assertIsNone(bank.match(query, "p3", ("sub",)))
        self.assertEqual(bank.match(query, "p3", book.ROLES)[0], "2")

    def test_confirmation_requires_only_supported_changes_in_original_structure(self):
        expected = {(0, 1): ("sub", "2")}
        original = script("x", "z")
        self.assertEqual(book.confirmed_paths(original, script("x", "2"), expected), {(0, 1)})
        for alternative in (script("y", "2"), script("x", "2", "sup"), script("x", "4"),
                            script("x", "2", outside="1"), None):
            self.assertEqual(book.confirmed_paths(original, alternative, expected), set())

    def test_localized_reread_keeps_surrounding_latex_and_checks_anchor(self):
        original = script("x", "z")
        expected = {(0, 1): ("sub", "2")}
        with patch.object(book, "roots", return_value={"x_{2}=0": script("x", "2")}):
            self.assertEqual(book.localized_reading("x_z=0", original, "x_{2}=1", script("x", "2", outside="1"),
                                                    expected, None), ("x_{2}=0", {(0, 1)}))
            self.assertEqual(book.localized_reading("x_z=0", original, "a_{2}=1", script("a", "2", outside="1"),
                                                    expected, None), ("x_z=0", set()))

    def test_original_readers_corroborate_only_the_same_base_and_ink(self):
        original = ET.fromstring("<mrow><msub><mi>x</mi><mi>z</mi></msub>"
                                 "<msub><mi>y</mi><mi>z</mi></msub></mrow>")
        second = ET.fromstring("<mrow><mi>c</mi><msub><mi>x</mi><mn>2</mn></msub>"
                               "<msub><mi>u</mi><mn>3</mn></msub></mrow>")
        regions = [book.Region("sub", (x+9, 10, x+15, 17), (x, 1, x+8, 12), glyph("2"))
                   for x in (0, 30)]
        aligned = book.align(original, regions)
        self.assertEqual(book.corroborated_slots(original, second, aligned, regions), {(0, 1): "2"})

    def test_stroke_model_learns_and_keeps_surrounding_pixels(self):
        examples = [book.Example(str(i), book.ROLES[i % 2], char, (0, 0, 24, 24), glyph(char), "reviewed")
                    for i, char in enumerate("1234")]
        model = StrokeRestorer.fit(examples)
        clean = glyph("8").astype(np.float32) / 255
        noisy = scanner_view(clean, np.random.default_rng(9))
        restored = model.predict(noisy)
        self.assertEqual(restored.shape, clean.shape)
        self.assertTrue(np.all((restored >= 0) & (restored <= 1)))
        self.assertGreater(np.abs(restored-noisy).mean(), .005)
        self.assertEqual(model.predict(np.zeros_like(clean)).sum(), 0)
        image = formula(glyph("2"))
        region, = book.script_regions(image)
        enlarged = image.resize((image.width*2, image.height*2), Image.Resampling.BICUBIC)
        before = np.array(enlarged)
        self.assertTrue(model.paint(image, enlarged, region, 2))
        x, y, r, b = (v*2 for v in region.box)
        mask = np.ones(before.shape[:2], dtype=bool)
        mask[y:b, x:r] = False
        np.testing.assert_array_equal(np.array(enlarged)[mask], before[mask])
        self.assertIsNone(StrokeRestorer.fit(examples[:3]))

    def test_learned_patch_is_reread_as_a_full_formula(self):
        image = formula(glyph("2"))
        original = script("x", "z")
        aligned = book.align(original, book.script_regions(image))
        examples = [book.Example(str(i), book.ROLES[i % 2], char, (0, 0, 24, 24), glyph(char), "reviewed")
                    for i, char in enumerate("2244")]
        restorer = StrokeRestorer.fit(examples)
        case = {"image": image, "latex": "x_z=0", "page": "target", "agreed": {}, "reread_cache": {}}
        reader = Mock()
        reader.read.side_effect = ["x_z=0", "x_2=0"]
        readings = {"x_z=0": original, "x_{2}=0": script("x", "2"), "x_2=0": script("x", "2")}
        with patch.object(book, "roots", side_effect=lambda values, _: {item: readings[item] for item in values}):
            report = book.review_case(case, original, aligned, book.GlyphBank(examples), book.ROLES, reader, None,
                                      restore_for=lambda _: restorer)
        self.assertEqual(report["stroke_latex"], "x_2=0")
        self.assertEqual(report["suggestions"][0]["evidence"], ["learned strokes"])
        self.assertEqual([call.args[0].size for call in reader.read.call_args_list], [(144, 110), (144, 110)])

    def test_context_prefers_a_visually_supported_glyph_and_keeps_undecided_cases(self):
        original = script("x", "1")
        case = {"id": "target", "page": "2", "box": (0, 50, 72, 105), "latex": "x_1=0", "second": "",
                "image": formula(glyph("1")), "context": []}
        neighbor = {"id": "other", "page": "2", "box": (0, 0, 72, 48), "latex": "a_i=0", "second": ""}
        region, = book.script_regions(case["image"])
        candidates = [book.GlyphEvidence(char, score, .90, 0, None)
                      for char, score in (("1", .94), ("i", .92))]
        aligned = {(0, 1): (region, "1")}
        parsed = {"x_1=0": original, "a_i=0": script("a", "i"), "": None}
        with patch.object(book, "roots", return_value={"x_{1}=0": original, "x_{i}=0": script("x", "i")}):
            rank = BookContext({}, {"target": case, "other": neighbor}, parsed).rank
            rankings = rank(case, original, aligned, {(0, 1): candidates}, None)
            self.assertEqual(rankings[0]["status"], "unresolved")
            case["context"] = ["The sequence xᵢ continues."]
            rankings = rank(case, original, aligned, {(0, 1): candidates}, None)
            self.assertEqual((rankings[0]["label"], rankings[0]["latex"]), ("i", "x_{i}=0"))
            case["context"] = []
            neighbor["latex"] = "x_i=1"
            parsed["x_i=1"] = script("x", "i", outside="1")
            assistant = Mock()
            assistant.choose.return_value = {"candidate": 1, "latex": "x_{i}=0"}
            rank = BookContext({}, {"target": case, "other": neighbor}, parsed, assistant=assistant).rank
            rankings = rank(case, original, aligned, {(0, 1): candidates}, None)
            self.assertEqual(rankings[0]["label"], "i")
            self.assertEqual(rankings[0]["ai_review"]["latex"], "x_{i}=0")
            self.assertEqual(set(assistant.choose.call_args.args[1]), {"x_1=0", "x_{i}=0"})

    def test_book_collects_agreed_superscripts_and_rereads_test_subscript(self):
        sample = TemporaryDirectory()
        self.addCleanup(sample.cleanup)
        root = Path(sample.name)
        pages, agreement = [], {}
        readings = {"x^2=0": script("x", "2", "sup"), "x^4=0": script("x", "4", "sup"),
                    "x_z=0": script("x", "z"), "x_{2}=0": script("x", "2"), "x_{2}=1": script("x", "2", outside="1")}
        reader = Mock(model="first")
        reader.read.side_effect = ["x^2=0", "x^2=0", "x^4=0", "x_z=0", "x_z=0"]
        for index, label in enumerate(("2", "2", "4", "2")):
            ident = str(index)
            path = root / f"{ident}.png"
            image = formula(glyph(label), "sub" if index == 3 else "sup")
            ImageDraw.Draw(image).point((index, 0), fill="black")
            image.save(path)
            area = [0, 0, *image.size]
            pages.append({"id": ident, "source": path.name, "split": "test" if index == 3 else "examples",
                          "formulas": [{"id": ident, "box": area}]})
            agreement[ident] = {"crop_sha256": hashlib.sha256(page_image(path, 1, 300).tobytes()).hexdigest(),
                                "first_latex": f"x^{label}=0" if index != 3 else "x_{2}=1",
                                "page": ident, "box": area}
        manifest, output, other = [root / f"{name}.json" for name in ("manifest", "result", "other")]
        manifest.write_text(json.dumps({"book": "example", "pages": pages}))
        other.write_text(json.dumps({"book": "example", "model": "second", "formulas": agreement}))
        args = SimpleNamespace(manifest=manifest, output=output, first_pass=None, agreement=other, katex=None,
                               first_pass_only=False, compare_glyph_sources=False, restore_strokes=False,
                               rank_context=False, context_language=None, ai_endpoint=None)
        with patch.object(book, "roots", side_effect=lambda values, _: {item: readings.get(item) for item in values}):
            book.run_book(args, reader)
        self.assertEqual(reader.read.call_count, 5)
        self.assertEqual(reader.read.call_args.args[0].size, (144, 110))
        data = json.loads(output.read_text())
        self.assertEqual([(e["role"], e["label"], e["origin"]) for e in data["examples"]],
                         [("sup", "2", "reader agreement"), ("sup", "2", "reader agreement"),
                          ("sup", "4", "reader agreement")])
        result = data["formulas"]["3"]
        self.assertEqual((result["first_latex"], result["latex"]), ("x_z=0", "x_{2}=0"))
        self.assertEqual(result["glyph_latex"], "x_{2}=0")
        self.assertEqual(result["suggestions"][0]["example_role"], "sup")
        self.assertTrue(result["suggestions"][0]["confirmed"])
        self.assertEqual(result["suggestions"][0]["evidence"], ["second reader"])
        crop = base64.b64decode(result["glyphs"][0]["crop_png_base64"])
        with Image.open(BytesIO(crop)) as image:
            self.assertEqual(image.size, glyph("2").shape[::-1])


if __name__ == "__main__":
    unittest.main()
