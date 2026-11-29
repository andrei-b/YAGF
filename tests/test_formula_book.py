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

    def test_book_collects_agreed_superscripts_and_rereads_test_subscript(self):
        sample = TemporaryDirectory()
        self.addCleanup(sample.cleanup)
        root = Path(sample.name)
        pages, agreement = [], {}
        readings = {"x^2=0": script("x", "2", "sup"), "x^4=0": script("x", "4", "sup"),
                    "x_z=0": script("x", "z"), "x_2=0": script("x", "2"), "x_{2}=0": script("x", "2")}
        reader = Mock(model="first")
        reader.read.side_effect = ["x^2=0", "x^2=0", "x^4=0", "x_z=0", "x_2=0"]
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
                                "first_latex": f"x^{label}=0" if index != 3 else "", "page": ident, "box": area}
        manifest, output, other = [root / f"{name}.json" for name in ("manifest", "result", "other")]
        manifest.write_text(json.dumps({"book": "example", "pages": pages}))
        other.write_text(json.dumps({"book": "example", "model": "second", "formulas": agreement}))
        args = SimpleNamespace(manifest=manifest, output=output, first_pass=None, agreement=other, katex=None,
                               first_pass_only=False, compare_glyph_sources=False)
        with patch.object(book, "roots", side_effect=lambda values, _: {item: readings.get(item) for item in values}):
            book.run_book(args, reader)
        self.assertEqual(reader.read.call_count, 5)
        self.assertEqual(reader.read.call_args.args[0].size, (144, 110))
        data = json.loads(output.read_text())
        self.assertEqual([(e["role"], e["label"], e["origin"]) for e in data["examples"]],
                         [("sup", "2", "reader agreement"), ("sup", "2", "reader agreement"),
                          ("sup", "4", "reader agreement")])
        result = data["formulas"]["3"]
        self.assertEqual((result["first_latex"], result["latex"]), ("x_z=0", "x_2=0"))
        self.assertEqual(result["glyph_latex"], "x_{2}=0")
        self.assertEqual(result["suggestions"][0]["example_role"], "sup")
        self.assertTrue(result["suggestions"][0]["confirmed"])
        crop = base64.b64decode(result["glyphs"][0]["crop_png_base64"])
        with Image.open(BytesIO(crop)) as image:
            self.assertEqual(image.size, glyph("2").shape[::-1])


if __name__ == "__main__":
    unittest.main()
