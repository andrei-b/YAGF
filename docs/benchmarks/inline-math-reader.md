# Experimental inline math reader

The reader is an optional CPU model for short, single-line expressions. The standard OCR pipeline gets the first reading. The model then checks up to 128 unresolved crops per pass, including compact identifiers on math pages. It skips existing alternatives, reviewed words, manual text regions, tables and recognized formulas. Recommendations appear in the review queue. They cannot replace text automatically or teach the book dictionary.

## Run locally

Build YAGF normally. The Python helper is embedded in the application. This branch includes the trained weights in `models/inline-book.onnx`. Set the model path when starting the program and keep inline script refinement enabled.

```sh
YAGF_INLINE_MATH_MODEL="$PWD/models/inline-book.onnx" ./out/yagf2
```

By default YAGF uses its local math OCR Python. To choose another environment with NumPy, Pillow and ONNX Runtime installed, set `YAGF_INLINE_MATH_PYTHON` to its Python executable. No GPU or PyTorch installation is needed for inference. Unset the model path to disable the reader. A missing model, helper failure or timeout leaves the existing OCR results in place.

To inspect the raw predictions on individual crops, run the helper directly.

```sh
python tools/inline_math.py models/inline-book.onnx crop1.png crop2.png
```

Each result includes a math probability and candidate LaTeX readings. A blank or excessively wide crop returns `null`. These scores are model estimates. They are not calibrated accuracy percentages.

## How the model works

1. A four-stage convolutional network extracts features from a grayscale copy fitted into 32 × 128 pixels. The original scan stays unchanged.
2. A bidirectional LSTM processes the features across the image. Separate heads predict glyphs, vertical roles and whether the crop contains mathematics. The context head sees the full crop. It has no access to the surrounding sentence.
3. Connectionist temporal classification (CTC) trains the glyph and role heads jointly. The decoder preserves repeated letters separated by blanks and distinguishes baseline, lowered and raised instances of the same symbol.
4. YAGF checks the original ink against the current book's subscript examples. It can reject a conflicting reading or promote a runner-up if the subscript image independently matches. The plain OCR and source word links stay intact.

The vocabulary covers Latin letters, digits, selected Greek letters and common operators. The model supports a single level of scripts. Fractions, stacked layouts, matrices and long expressions should go to the regular formula engine.

## Train and evaluate

Use a separate training environment. The pilot used Python 3.12, CPU PyTorch 2.6, ONNX 1.17, ONNX Runtime, NumPy and Pillow. The optional GTDB loader also needs SciPy and OpenCV. The synthetic generator uses DejaVu fonts by default. Supply repeated `--font` arguments for other faces.

```sh
python tools/train_inline_math.py out/inline.onnx --samples 5000 --epochs 14 \
  --manifest /path/to/IBEM/example-candidates.json
python tools/train_inline_math.py out/inline-book.onnx --resume out/inline.pt \
  --samples 3600 --epochs 5 --seed 252 --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts \
  --font /usr/share/texmf/fonts/opentype/public/lm/lmroman10-italic.otf \
  --font DejaVuSerif.ttf --font DejaVuSerif-Italic.ttf
python tools/train_inline_math.py out/inline-book.onnx --evaluate test \
  --manifest /path/to/IBEM/example-candidates.json --gtdb /path/to/gtdb-inline-scripts
python tests/test_inline_math.py
```

The IBEM manifest comes from `prepare_inline_script_verifier_examples.py`. GTDB needs the registered line images, `line-manifest.json` and `GTDB-1.zip` used by `gtdb_inline_scripts.py`. Both data sources are optional. Assign complete documents to separate splits before training. Only the training split updates weights. The development split is evaluated during training, and the test split is reserved for explicit evaluation.

### Learn from corrections

Pass additional `--manifest` files to include reviewed crops. Each file contains a JSON array with image paths relative to that file. Supply one reference per glyph in reading order. An empty list marks prose. Unreviewed custom examples are ignored. Corrections enter the weights during an explicit training run with `--resume`. Editing a project alone does not retrain the network.

```json
[
  {"image":"crops/H2.png","reviewed":true,"split":"train","references":[
    {"text":"H","role":"base"},{"text":"2","role":"sub"}
  ]},
  {"image":"crops/x2.png","reviewed":true,"split":"train","references":[
    {"text":"x","role":"base"},{"text":"2","role":"sup"}
  ]},
  {"image":"crops/In.png","reviewed":true,"split":"train","references":[]}
]
```

## Initial held-out results

The pilot has 321,688 parameters. It used 174 labeled IBEM formulas, 1,140 GTDB pairs and synthetic examples. Exact matches require the correct glyphs and script roles in the top reading, with math probability at least 0.8. These measurements precede YAGF's confidence and book checks.

| Test sample | Result |
| --- | ---: |
| IBEM inline formulas read exactly | 61 / 97 |
| GTDB base and script pairs read exactly | 228 / 379 |
| GTDB two-letter prose fragments classified as math | 22 / 410 |

On 16 Knots pages (79 and 99–113), the dev-based integration offered eight neural suggestions. It correctly read **3E** as **∂E**, but mistook **π(L)** for **≠(L)**. These examples show why the reader requires review. The run did not establish an end-to-end accuracy gain.
