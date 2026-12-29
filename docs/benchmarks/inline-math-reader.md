# Experimental inline math reader

The reader is an optional CPU model for short, single-line expressions. The standard OCR pipeline gets the first reading. The model then checks up to 128 unresolved crops per pass, including compact identifiers on math pages. It skips existing alternatives, reviewed words, manual text regions, tables and recognized formulas. Recommendations appear in the review queue. They cannot replace text automatically or teach the book dictionary.

## Run locally

Build YAGF normally. The Python helper is embedded in the application. Set the model path when starting the program and keep inline script refinement enabled. The hybrid model includes an independent glyph classifier and requires the updated Python helper. The earlier balanced reader uses `models/inline-book-balanced.onnx`. The original weights remain in `models/inline-book.onnx`. For the additional training experiment, choose `models/inline-book-retrained.onnx` (compact) or `models/inline-book-wide.onnx` (wide).

```sh
YAGF_INLINE_MATH_MODEL="$PWD/models/inline-book-hybrid.onnx" ./out/yagf2
```

By default YAGF uses its local math OCR Python. To choose another environment with NumPy, Pillow and ONNX Runtime installed, set `YAGF_INLINE_MATH_PYTHON` to its Python executable. No GPU or PyTorch installation is needed for inference. Unset the model path to disable the reader. A missing model, helper failure or timeout leaves the existing OCR results in place.

To inspect the raw predictions on individual crops, run the helper directly.

```sh
python tools/inline_math.py models/inline-book-hybrid.onnx crop1.png crop2.png
```

Each result includes a math probability and candidate LaTeX readings. A blank or excessively wide crop returns `null`. These scores are model estimates. They are not calibrated accuracy percentages.

## How the model works

1. A four-stage convolutional network extracts features from a grayscale copy fitted into 32 × 128 pixels. The original scan stays unchanged. The wide model also learns a correction from six neighboring feature columns at a time. This correction starts at zero when expanding a compact checkpoint.
2. A bidirectional LSTM processes the features across the image. Separate heads predict glyphs, vertical roles and whether the crop contains mathematics. The context head sees the full crop. It has no access to the surrounding sentence.
3. Connectionist temporal classification (CTC) trains the glyph and role heads jointly. The decoder preserves repeated letters separated by blanks and distinguishes baseline, lowered and raised instances of the same symbol.
4. YAGF checks the original ink against the current book's subscript examples. It can reject a conflicting reading or promote a runner-up if the subscript image independently matches. For an isolated base and one script, the decoder also offers a competing letter when the second letter has at least 15% of the leading letter's probability. YAGF only promotes it when the base ink matches a compatible book example with strong confidence or two corroborating samples. It checks for competing shapes and keeps the original script. Both raised and lowered examples can support a base letter. The plain OCR and source word links stay intact.

The v2 vocabulary covers Latin letters, digits, the Greek alphabet and common operators. Greek letters which TeX prints as Latin letters, such as uppercase alpha and lowercase omicron, share their Latin labels. The reader also accepts v1 models. Resuming a v1 training checkpoint extends the classifier while keeping the existing token IDs. The model supports a single level of scripts. Fractions, stacked layouts, matrices and long expressions should go to the regular formula engine.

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

### Compare further training with a larger model

The earlier v1 runs started from the same compact training checkpoint. The commands below describe their settings. The current trainer produces v2 weights with a different alphabet and sampling distribution. Each used six epochs with 3,200 fresh synthetic crops per epoch, 174 IBEM formulas sampled four times per epoch, and 1,140 GTDB pairs per epoch. Both used the same learning rate schedule and synthetic seed for the first four epochs. The wide run was interrupted after epoch four. It resumed from the saved weights with fresh optimizer state, seed 439 and a learning rate of 0.000075 for the remaining two epochs. The random transformations also differ between models. The comparison measures two training runs and cannot attribute the entire difference to model size.

Augmentation varies the script height and placement, typeface, ink weight, blur, width and slant. Latin Modern Math is listed twice to increase its sampling frequency.

The following commands require the PyTorch checkpoint from the initial training step. ONNX files suffice to run the comparison. Adjust the paths to the local datasets and fonts.

```bash
mathfont=/usr/share/texmf/fonts/opentype/public/lm-math/latinmodern-math.otf
datasets=(--manifest /path/to/IBEM/example-candidates.json --gtdb /path/to/gtdb-inline-scripts)
common=(--resume out/inline-book.pt --seed 438 --samples 3200 --epochs 6
        --batch 48 --augment --best "${datasets[@]}" --font "$mathfont"
        --font /usr/share/texmf/fonts/opentype/public/lm/lmroman10-italic.otf
        --font DejaVuSerif.ttf --font DejaVuSerif-Italic.ttf --font "$mathfont")
python tools/train_inline_math.py out/retrained.onnx --threads 1 "${common[@]}"
python tools/train_inline_math.py out/wide.onnx --threads 3 --wide "${common[@]}"
python tools/benchmark_inline_math.py models/inline-book.onnx out/retrained.onnx out/wide.onnx \
  "${datasets[@]}" --repeats 5
```

The v1 trainer used the highest mean of three development rates, weighting IBEM exact matches, GTDB exact matches and GTDB prose rejection equally. Test crops do not enter checkpoint selection. The benchmark reports gains and losses on individual crops relative to the first model. CPU timing includes inference and decoding in batches of 32 after warm-up. It excludes model loading, image preparation and YAGF's book checks.

### Balanced training

With synthetic training enabled, each epoch includes every distinct Latin and Greek letter as a base and as a script for both vertical roles. The generator oversamples confusable shapes such as k, K, q, 8 and d. It counts every raised and lowered character in the combined training set, including real crops and multi-index expressions. It generates extra pairs for the less frequent role until the counts match. Use `--samples 0` for real examples only.

For v2, `--best` gives equal weight to overall formula accuracy, accuracy on formulas with subscripts, accuracy on formulas with superscripts, and prose rejection. Each rate is averaged across development datasets containing that category. A formula containing both roles enters both subsets and must match in full in each. The benchmark also reports position, position with the correct index, and base letter matches separately for the GTDB pairs.

The balanced run started from the previous wide PyTorch checkpoint, using the same datasets and font paths as above.

```bash
python tools/train_inline_math.py out/balanced.onnx --resume out/wide.pt \
  --wide --augment --best --seed 571 --threads 3 --samples 3800 --epochs 6 \
  --batch 48 --learning-rate .0002 "${datasets[@]}" --font "$mathfont" \
  --font /usr/share/texmf/fonts/opentype/public/lm/lmroman10-italic.otf \
  --font DejaVuSerif.ttf --font DejaVuSerif-Italic.ttf --font "$mathfont"
python tools/benchmark_inline_math.py models/inline-book-wide.onnx \
  models/inline-book-balanced.onnx "${datasets[@]}"
```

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

## Held-out results

The compact model has 321,688 parameters and the wide model has 2,474,328. Both training runs selected epoch five on development scores. The test articles were separate from training and development. An exact match requires the correct glyphs and script roles in the top reading, with math probability at least 0.8. These measurements precede YAGF's confidence and book checks.

| Test sample | Original 1.3 MB | Retrained 1.3 MB | Wide 9.9 MB |
| --- | ---: | ---: | ---: |
| IBEM inline formulas | 61 / 97 | 64 / 97 | 65 / 97 |
| GTDB base and subscript | 131 / 264 | 176 / 264 | 191 / 264 |
| GTDB base and superscript | 97 / 115 | 99 / 115 | 90 / 115 |
| All math crops | 289 / 476 (60.7%) | 339 / 476 (71.2%) | 346 / 476 (72.7%) |
| Prose fragments mistaken for math | 22 / 410 | 13 / 410 | 14 / 410 |
| Median CPU time per crop on the test machine | 0.51 ms | 0.52 ms | 1.15 ms |

Relative to the original, the wide model corrected 81 readings and lost 24. Its advantage over the retrained compact model was seven additional exact readings overall. The retrained compact model did better on superscripts and ran more than twice as fast.

## Knots evaluation

The book was excluded from training. The isolated test used 148 manually located base-and-script pairs on scans 99–108. The same boxes were used for all three models. The sample contains 50 distinct labels, with repeated symbols counted separately. Of 175 existing script annotations, 27 were excluded because of unsupported symbols, multiple scripts on one base or multi-character cases. The comparison scores the base, index and vertical role, ignoring typeface and accents.

| Knots sample | Original | Retrained compact | Wide |
| --- | ---: | ---: | ---: |
| Subscript pairs | 79 / 126 | 106 / 126 | 109 / 126 |
| Superscript pairs | 19 / 22 | 16 / 22 | 16 / 22 |
| All pairs | 98 / 148 (66.2%) | 122 / 148 (82.4%) | 125 / 148 (84.5%) |
| Page 103, included above | 15 / 20 | 17 / 20 | 19 / 20 |

On page 103 the wide reader recovered all three occurrences of E with a lowered γ. It misread one π with a lowered 1 as m with a lowered 1. On page 107 it read Λ as K in all three Λⁿ crops. The superscript sample is small and those three errors explain the net decrease.

Separately, a replay of the review pipeline on scans 79 and 99–113 used the saved first-pass OCR, layout and formula crops. A visual check found 2 of 8 original suggestions, 11 of 13 retrained compact suggestions and 13 of 16 wide suggestions matched the printed math, ignoring font style and trailing sentence punctuation. Nine correct wide suggestions were instances of π(L). The models proposed different crops. These counts do not measure missed formulas or whole-page accuracy. No suggestions were applied automatically.

## Balanced reader results

The balanced model has 2,477,223 parameters and occupies 9,911,725 bytes. Epoch five of six had the best development score. The evaluation uses the same fixed crops as the v1 run. Earlier errors on these samples informed the training changes, so this is a regression comparison. No Knots crops or benchmark test images were used for fitting or checkpoint selection.

| Exact top reading | Previous wide | Balanced |
| --- | ---: | ---: |
| IBEM | 65 / 97 | 65 / 97 |
| GTDB subscripts | 191 / 264 | 200 / 264 |
| GTDB superscripts | 90 / 115 | 91 / 115 |
| All benchmark formulas | 346 / 476 (72.7%) | 356 / 476 (74.8%) |
| Knots subscripts | 109 / 126 | 112 / 126 |
| Knots superscripts | 16 / 22 | 20 / 22 |
| All Knots pairs | 125 / 148 (84.5%) | 132 / 148 (89.2%) |

Across the general benchmark, 35 readings improved and 25 regressed. Prose false positives rose from 14 to 15 out of 410. In the GTDB superscript subset the reader put 115 of 115 scripts in the correct position, up from 113. It got the exponent and position right on 99, up from 98. The repeated pᵏ remained difficult, dropping from 12 to 11 exact matches out of 22. In the subscript subset, correct base letters rose from 208 to 238, while correct position and index together fell from 221 to 212. The earlier retrained compact model remains ahead on GTDB superscript pairs at 99 of 115.

On Knots the reader gained nine pairs and lost two. On scan 107 it identified the base Λ in all five Λⁿ and Λᵐ crops. Four matched exactly and one had an extra subscript after Λⁿ. On scan 108 it still read the exponent s as 8. Scan 103 stayed at 19 of 20, correcting π₁ but reading one E with a lowered γ as E with a lowered τ. These counts measure the reader before the book checks. A separate replay of the review pipeline on scans 79 and 99–113 produced 18 neural suggestions and left the source text unchanged.

## Hybrid reader

The hybrid model packages the sequence reader and a second CNN in a single 10.54 MB ONNX file. The second CNN sees individual ink components fitted into 24 × 24 pixels. A layout check uses relative height and vertical offset to distinguish bases and scripts. Aligned glyphs can also correct uncertain letters within an expression. The decimal check requires a visible dot near the baseline between two independently identified digits.

On uncertain math crops the reader tries up to four additional variations of width, horizontal alignment and ink weight. A replacement needs agreement from at least two passes. The original crop controls the math probability. Earlier models still use a single pass. The original page and the book dictionary stay unchanged.

### Training

The sequence reader started from the balanced checkpoint. Six more epochs used 4,600 synthetic samples per epoch before balancing, with a 60% probability of sampling Computer Modern print, including smaller optical designs for scripts. Epoch two had the highest development score. The separate glyph classifier used 18 epochs of randomized training, including rendered glyphs, 500 IBEM training glyphs and 174 visually checked project crops from MacMahon (95) and Klein (79). The project crops and their local manifest stay private. The Knots scans were excluded from training.

Use the datasets and fonts defined above. The glyph trainer also requires OpenCV and Liberation Serif. Supply a local manifest of reviewed single-glyph crops, or omit that manifest to train without the private examples. For multi-glyph images, each reference needs a pixel box in left, top, right, bottom order.

```bash
tex=/usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts
python tools/train_inline_math.py out/sequence.onnx --resume out/balanced.pt \
  --wide --augment --best --seed 971 --threads 3 --samples 4600 --epochs 6 \
  --batch 48 --learning-rate .00016 --tex "$tex" "${datasets[@]}" \
  --font "$mathfont" --font /usr/share/texmf/fonts/opentype/public/lm/lmroman10-italic.otf \
  --font DejaVuSerif.ttf --font DejaVuSerif-Italic.ttf --font "$mathfont"
python tools/train_inline_glyphs.py out/hybrid.onnx --sequence out/sequence.onnx \
  --tex "$tex" --manifest /path/to/IBEM/example-candidates.json --manifest /path/to/reviewed.json
python tools/benchmark_inline_math.py models/inline-book-balanced.onnx \
  models/inline-book-hybrid.onnx "${datasets[@]}" --additional-gtdb /path/to/gtdb-mixed-round2
```

The optional additional evaluation uses the registered test articles from `prepare_mixed_inline_verification.py` and the original GTDB archive. Its scores stay separate from the 476-crop regression set.

### Hybrid evaluation

An exact match requires the entire top reading, including script position and punctuation, with math probability of at least 0.8. The general benchmark counts each example once. Its original 356 successes equal 65 IBEM formulas, 200 GTDB subscript pairs and 91 GTDB superscript pairs. The separate Knots sample contains only simple pairs and does not enter that average.

| Sample | Balanced | Hybrid |
| --- | ---: | ---: |
| IBEM | 65 / 97 | 82 / 97 |
| GTDB subscripts | 200 / 264 | 239 / 264 |
| GTDB superscripts | 91 / 115 | 108 / 115 |
| Original general benchmark | 356 / 476 (74.8%) | 429 / 476 (90.1%) |
| Knots subscripts | 112 / 126 | 118 / 126 |
| Knots superscripts | 20 / 22 | 22 / 22 |
| All Knots pairs | 132 / 148 (89.2%) | 140 / 148 (94.6%) |
| Four additional GTDB articles | 300 / 654 (45.9%) | 421 / 654 (64.4%) |

The hybrid reader fixed 76 original benchmark crops and regressed on three. Both models classified 15 of 410 prose samples as math. Median CPU time per crop on the original set rose from 1.07 ms to 3.35 ms. The hybrid reader gained ten Knots pairs and lost two. It read all sampled pairs on scans 103 and 107 correctly, but still read one partial derivative as a delta on scan 105.

Observed errors on the original benchmark and Knots informed development. Those figures measure regression performance on familiar material. The four additional articles had no role in training or selecting the weights. The first run and the rerun after fixing a Knots derivative disagreement produced the same total. This check covers 630 subscript pairs and 24 superscript pairs. Many samples have clipped indices or extra ink from an adjacent script. Both models misclassified 61 of 744 additional prose crops. None of these isolated-crop figures measures the fraction of all formulas found on a page.
