import sys
import time
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import unimernet_ocr as reader


class DisplayRowRetryTests(unittest.TestCase):
    def setUp(self):
        self.image = Image.new("L", (180, 120), "white")
        draw = ImageDraw.Draw(self.image)
        for top, bottom in ((30, 48), (62, 80)):
            draw.rectangle((30, top, 123, bottom), fill="black")
        self.parent = (17, 20, 150, 96)

    def test_separate_display_rows_preserves_source_coordinates(self):
        self.assertEqual(reader.separate_display_rows(self.image, self.parent),
                         [(28, 20, 126, 55), (28, 55, 126, 96)])
        # A delimiter or radical spanning the rows means they are connected.
        ImageDraw.Draw(self.image).line((25, 30, 25, 80), fill="black")
        self.assertEqual(reader.separate_display_rows(self.image, self.parent), [])

    def test_requires_a_balanced_relation_on_the_row(self):
        self.assertTrue(reader.has_complete_relation(r"{\frac{x}{2}}=y"))
        self.assertTrue(reader.has_complete_relation(r"=\frac{x}{2}"))
        self.assertTrue(reader.has_complete_relation(r"x\leq y"))
        for text in (r"\text{x = y}", r"\frac{x=y}{2}", r"x=\frac{1}{2", "x=,", ""):
            with self.subTest(text=text):
                self.assertFalse(reader.has_complete_relation(text))

    def test_retry_uses_only_failed_display_crops_and_keeps_existing_readings(self):
        previous = dict(box=[28, 20, 98, 35], label="embedding", text="x=y")
        failed = dict(box=[17, 20, 133, 76], label="isolated", error=reader.INCOMPLETE_FORMULA)
        missed_inline = dict(failed, label="embedding")
        deferred = dict(failed, error="Formula time budget exhausted")
        model = Mock()
        deadline = time.monotonic() + 1
        with patch.object(reader, "decode", return_value=[r"=\frac{x}{2}"]) as decode:
            self.assertEqual(reader.retry_display_rows(
                self.image, model, [previous, missed_inline, deferred], deadline, 1), [])
            recovered = reader.retry_display_rows(self.image, model, [previous, failed], deadline, 1)

        decode.assert_called_once()
        model.transform.assert_called_once()
        self.assertEqual(previous["text"], "x=y")
        self.assertEqual(recovered, [
            dict(box=[28, 55, 98, 41], text=r"=\frac{x}{2}", label="isolated",
                 retry_parent=failed["box"]),
        ])

    def test_spent_page_budget_skips_retry(self):
        with patch.object(reader, "decode") as decode:
            recovered = reader.retry_display_rows(self.image, None, [], time.monotonic() - 1, 1)
        self.assertEqual(recovered, [])
        decode.assert_not_called()


if __name__ == "__main__":
    unittest.main()
