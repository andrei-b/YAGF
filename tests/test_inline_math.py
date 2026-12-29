import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
try:
    import numpy as np
    from PIL import Image, ImageDraw
    import inline_math as reader
except ImportError as exc:
    raise unittest.SkipTest(str(exc)) from exc

try:
    import torch
    import onnx
    import onnxruntime
    import train_inline_math as training
except ImportError:
    training = None


class DecoderTests(unittest.TestCase):
    def test_ctc_merge_and_distinct_script_positions(self):
        rows = [("H", 0), ("H", 0), ("2", 1), ("", 0), ("2", 1), ("2", 2),
                ("(", 0), ("E", 0), ("γ", 1), (")", 0)]
        glyphs = np.full((len(rows), len(reader.GLYPHS)+1), -20.)
        roles = np.full((len(rows), 3), -20.)
        for t, (char, role) in enumerate(rows):
            glyphs[t, reader.GLYPHS.index(char)+1 if char else 0] = 0
            roles[t, role] = 0
        glyphs[8, reader.GLYPHS.index("y")+1] = -1
        results = reader.decode(glyphs, roles)
        self.assertEqual([r["text"] for r in results], [r"H_{22}^{2}(E_{\gamma})", "H_{22}^{2}(E_{y})"])
        self.assertGreater(results[0]["confidence"], results[1]["confidence"])

    def test_blank_or_orphan_is_not_math(self):
        self.assertEqual(reader.latex([reader.token("2", "sub")]), "")
        self.assertEqual(reader.decode(np.zeros((3, len(reader.GLYPHS)+1)), np.zeros((3, 3))), [])
        image = Image.new("L", (40, 20), 255)
        with self.assertRaises(ValueError):
            reader.prepare(image)
        ImageDraw.Draw(image).rectangle((2, 5, 37, 17), fill=0)
        before = image.tobytes()
        self.assertEqual(reader.prepare(image).shape, (1, 32, 128))
        self.assertEqual(image.tobytes(), before)


@unittest.skipUnless(training, "requires training dependencies")
class NetworkTests(unittest.TestCase):
    def test_backprop_and_dynamic_onnx_batch(self):
        torch.manual_seed(17)
        torch.set_num_threads(1)
        net = training.InlineMath()
        batch = torch.rand(3, 1, 32, 128)
        loss = training.objective(net(batch), [[reader.token("x"), reader.token("2", "sup")],
                                                [reader.token("H"), reader.token("i", "sub")], []])
        loss.backward()
        for layer in (net.features, net.sequence, net.glyph, net.role, net.context):
            for param in layer.parameters():
                self.assertTrue(torch.isfinite(param.grad).all())
                self.assertGreater(param.grad.abs().sum(), 0)
        with tempfile.TemporaryDirectory() as folder:
            model = Path(folder) / "model.onnx"
            training.export(net, model)
            deployed = reader.Reader(model)
            for size in (1, 3):
                actual = deployed.session.run(None, {"image": batch[:size].numpy()})
                for source, output in zip(net(batch[:size]), actual, strict=True):
                    np.testing.assert_allclose(source.detach().numpy(), output, atol=1e-5)

    def test_corrections_require_review_and_respect_split(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            image = Image.new("L", (50, 20), 255)
            ImageDraw.Draw(image).rectangle((3, 5, 44, 18), fill=0)
            image.save(path / "word.png")
            item = {"image": "word.png", "split": "train", "reviewed": True,
                    "references": [{"role": "base", "text": "x"}, {"role": "sub", "text": "i"}]}
            manifest = path / "samples.json"
            manifest.write_text(json.dumps([item, dict(item, reviewed=False), dict(item, split="test"),
                                            dict(item, references=[])]))
            rows = list(training.examples(manifest, "train"))
            self.assertEqual([reader.latex(labels) for _, labels in rows], ["x_{i}", ""])


if __name__ == "__main__":
    unittest.main()
