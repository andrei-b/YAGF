# Inline math reader

On math pages YAGF scans the intact text reading for unusual glyph positions and operators before splitting the text. It grows and merges windows around likely expressions. Known display equations can start processing while text OCR runs. The standard formula engine handles complete expressions, including long and stacked formulas.

The CPU reader checks up to 128 short crops per pass, including detected inline formulas and suspicious text. It uses the same word groups and masks as the formula pass. It skips existing alternatives, reviewed words, manual text or math regions, tables and pictures. The neural pass keeps longer expressions with the standard engine and never splits an accepted formula into separately editable pieces.

For an isolated plain-text base and one index, automatic correction requires a math score of at least 0.98, top reading confidence of at least 0.95 and a lead of at least 0.10 over competing readings. If a clipped stroke was restored, both views must pass and agree. The ink must show the predicted vertical position. The book must independently match the base, index and role with one confirmed or two corroborating samples and no close competing label. The base and existing numeric indices are preserved. An accepted reading updates the script geometry on the original word, keeping its source links and trailing punctuation. Unreviewed predictions cannot seed the book dictionary.

For a low-confidence word containing parentheses, YAGF also reads the ink between the brackets. It can format an existing pair when the original letters, standard formula reading, neural reading and vertical positions agree. A more extensive repair requires the same operand in a separate word, independent agreement from both readers on that word, matching ink and book support for the function's own index. The whole expression and its parts must agree. A low-confidence guess about the suffix remains available for review.

## Run locally

The standard installation includes the paired ONNX model, the stem verifier, two whole-crop classifiers, the candidate ranker and the subscript classifier. It embeds the Python helper. The paired model combines a sequence reader, a glyph classifier and a joint base and script classifier. Keep inline script refinement enabled. When running from the build directory, set the path explicitly.

```sh
YAGF_INLINE_MATH_MODEL="$PWD/models/inline-book-paired.onnx" ./out/yagf2
```

By default YAGF uses its local math OCR Python. To choose another environment with NumPy, Pillow and ONNX Runtime installed, set `YAGF_INLINE_MATH_PYTHON` to its Python executable. No GPU or PyTorch installation is needed for inference. Set `YAGF_INLINE_MATH_MODEL=''` to disable the reader. Unsetting it restores automatic discovery of the installed model. A missing model, helper failure or timeout leaves the standard OCR results in place.

To inspect the raw predictions on individual crops, run the helper directly.

```sh
python tools/inline_math.py models/inline-book-paired.onnx crop1.png crop2.png
```

Each result includes a math probability and candidate LaTeX readings. A blank or excessively wide crop returns `null`. The current math cutoff is **0.90**. Historical comparisons below use the cutoff specified for each run. A reading's `confidence` is the original model score. An alternative may also have a `book_confidence` score that assumes an independent match for the changed glyph. Only use that score when a matching book reference is available.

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

## Paired reader

The new classifier sees the base and index together. A shared convolutional encoder reads both 24 × 24 ink images. The additional inputs are the widths of both letters, the script height and the signed vertical distance between their centers, all relative to base height. The vertical distance is measured from the middle of the base. This retains information lost when letters are scaled to the same size, especially for similar shapes such as c and C.

The classifier only revisits the letters of an existing two-token reading with a matching script position. It skips competing components at the same script height. A change of alphabet needs extra evidence when both earlier readings agree on the alphabet. The sequence model supplies the initial math score. Older ONNX files continue to use their existing decoders.

### Training the additional classifier

The paired reader adds 1,248,741 bytes to the hybrid file. The hybrid weights stay frozen. The new classifier used 26 epochs of 10,752 synthetic pairs, 279,552 in total. Training varies typeface, optical size, placement, blur, ink spread and clipping. Some printed samples include a bar or hat over the base, or a lost dot on a small i or j. The target alphabet does not encode accents. The reader can recover the base letter without transcribing its accent. The second run scored 529 of 656 development math crops, compared with 525 for the initial 18-epoch run.

Use the hybrid model above with the training dependencies, OpenCV, Computer Modern Type 1 fonts, and the Liberation Serif, DejaVu Serif and FreeSerif font families.

```bash
python tools/train_inline_pairs.py out/paired.onnx \
  --hybrid models/inline-book-hybrid.onnx \
  --tex /usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts
python tools/benchmark_inline_math.py models/inline-book-hybrid.onnx \
  models/inline-book-paired.onnx --repeats 3 \
  --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts --additional-gtdb /path/to/gtdb-mixed-round2
```

### Results on unchanged crops

All rows use the same boxes, labels and math probability threshold of 0.8 for both readers. Errors from the original benchmark, the four additional articles and Knots informed development. These are regression results. The new classifier used no images from these sets for fitting. The four additional articles contain many repeated instances of the same expression, including G with subscript R and V with subscript C.

| Exact top reading | Hybrid | Paired |
| --- | ---: | ---: |
| IBEM | 82 / 97 | 82 / 97 |
| GTDB subscripts | 239 / 264 | 247 / 264 |
| GTDB superscripts | 108 / 115 | 108 / 115 |
| Original general benchmark | 429 / 476 (90.1%) | 437 / 476 (91.8%) |
| Four additional GTDB articles | 421 / 654 (64.4%) | 530 / 654 (81.0%) |
| Knots subscripts | 118 / 126 | 120 / 126 |
| Knots superscripts | 22 / 22 | 22 / 22 |
| All Knots pairs | 140 / 148 (94.6%) | 142 / 148 (95.9%) |

Eight readings improved on the original benchmark and two on Knots, with no regressions in either set. On Knots scan 105 the two corrected bases were accented u with subscripts 1 and 2. Scan 103 stayed at 20 of 20. The additional articles gained 111 and lost two exact matches. The prose false positive counts stayed at 15 of 410 and 61 of 744 respectively. The paired file occupies 11,786,634 bytes. In a separate CPU timing run alternating models over all 886 original math and prose crops, median inference and decoding time rose from 3.73 to 3.89 ms per crop across three runs. This excludes the cost of processing additional views in the application.

### Recovering clipped strokes in YAGF

When the optional neural reader is enabled, YAGF follows connected ink crossing an OCR box by up to 40% of its height, with a 48-pixel limit. It only adds the foreground runs of the crossing component. It rejects extensions that would take ink from another word or protected region. A stroke cut by the search boundary is left alone. Neither the page image nor the editable word geometry changes.

YAGF reads the original box and the expanded mask in one batch when ink extends outside the box. Both views must pass the math threshold. It ranks accepted readings by support from the book dictionary and then by confidence. Each candidate produces at most one suggestion for review. The previous section's fixed-crop numbers exclude this step.

A separate check used 96 linked pairs and 66 prose controls from JMS 1975, pages 497–506. The article is marked for training in the older mixed verification manifest, but neither inline reader used it for fitting. The hybrid and paired models read 76 and 87 pairs correctly on the original boxes. Comparing the two views from the paired model gave 90 correct pairs and reduced prose false positives from four to three. Cutting 30% of the index box width off the right edge reduced the paired model to 63 correct. Using the source line to recover crossing strokes raised that to 81. This experiment used the stronger top reading when both views passed the math threshold, before the application's confidence, protected-region and dictionary checks. It measures recovery on known boxes. It does not measure how many formulas YAGF locates on a page.

On GTDB lines, the same comparison of original and recovered crops changed the paired reader's score from 355 to 356 of 379 original pairs and from 530 to 548 of 654 additional pairs. Among the latter, 42 improved and 24 regressed. The math threshold rejected more prose, leaving 10 of 410 and 47 of 744 false positives respectively.

Replaying the full review workflow on Knots scans 79 and 99–113 yielded the same 19 neural suggestions as the previous hybrid run. No changes were applied to the source text. The existing equation recognition warnings on scans 108 and 112 remained. Improved recognition of isolated pairs has yet to produce additional suggestions on this replay.

## Reading longer indices and checking ordinary text

The updated decoder uses the same 11.79 MB paired model. It checks whether the letters after a base share a raised or lowered baseline, allowing for the tails of letters such as p. A missing mark can be restored when the joint classifier strongly confirms both letters and their layout. The relative heights of the base and index help distinguish lowercase x from capital X. For ordinary letter pairs, the decoder can lower the math score when both glyphs have compatible x-heights and baselines.

On math pages, YAGF also checks the layout of short words that passed spelling. A new review suggestion for such a word requires evidence of a separate script run, agreement on its position and a reading covering the run. The review queue keeps a detached sentence period or comma. YAGF rejects missing bases such as a script immediately after an opening parenthesis.

### Testing on additional text

The comparison uses the decoder at commit `4788dbc` and the revised decoder with identical weights. Each sample consists of a labeled base and **all** its contiguous alphanumeric indices at one height. A correct reading must match the complete expression with math score at least 0.8. The prose controls are pairs from runs of four nearby lowercase letters on a common line. They are proxies for prose. They are not individually reviewed.

| Sample | Earlier exact | Revised exact | Earlier prose false positives | Revised prose false positives |
| --- | ---: | ---: | ---: | ---: |
| Bergweiler, 20 registered GTDB-2 pages | 244 / 249 | 248 / 249 | 25 / 566 | 14 / 566 |
| Adam and Attention, eight development pages | 146 / 165 | 158 / 165 | 13 / 218 | 3 / 218 |
| Diffusion, four pages | 47 / 83 | 77 / 83 | 6 / 128 | 5 / 128 |
| Later pages of the three PDFs | 138 / 188 (73.4%) | 172 / 188 (91.5%) | 17 / 359 | 6 / 359 |

The first three rows informed development. On the last row, the rules were fixed before scoring. The later pages come from the same papers. Of 39 pages processed, 17 supplied eligible samples. Single subscripts improved from 120 to 148 of 153, multi-character runs from 2 to 8 of 16, and single superscripts stayed at 16 of 19. Page text, font sizes and vertical origins supplied the PDF references, which can miss overlapping scripts or attach an index to the wrong letter. Repeated notation contributes heavily to these results.

On the existing fixed crops the exact totals stayed at 437 of 476, 530 of 654 and 142 of 148 for Knots. Prose false positives fell from 15 to 12 of 410 and from 61 to 56 of 744. The Knots replay again gave the same 19 review suggestions. A separate local experiment used real Tesseract word boxes on the eight development pages, with the other formula provider returning plain text to isolate the neural review step. It added four correct suggestions for `d_{model}` and removed two malformed suggestions. The crop scores do not measure whole-page detection.

### Reproducing the page checks

Use the page manifest from `prepare_inline_script_holdout.py` and the source directory with `adam.pdf`, `attention.pdf` and `diffusion.pdf`. The second command renders later pages at 300 dpi in a temporary directory using Poppler and reads their character positions with MuPDF. Both commands use the training environment. For the earlier comparison run the same benchmark with the earlier `inline_math.py` in a separate checkout.

```sh
python tools/benchmark_inline_pages.py models/inline-book-paired.onnx \
  --manifest /path/to/inline-script-recovery/fresh-candidates.json
python tools/benchmark_inline_pages.py models/inline-book-paired.onnx \
  --more-pdfs /path/to/inline-script-recovery/sources
```

## Combined page detection and neural review

The local Knots replay used the same saved Tesseract words and page layout on pages 79 and 99–113. On pages 99–108, 148 marked locations were checked for the expected base, script character and vertical role in the final page text. This measure accepts equivalent HTML and LaTeX formatting. It does not score the rest of each formula.

| Version | Subscripts | Superscripts | Total |
| --- | ---: | ---: | ---: |
| Page detection (`7a8afce`) | 118/126 | 22/22 | 140/148 (94.6%) |
| Neural reader (`118f21c`) | 112/126 | 22/22 | 134/148 (90.5%) |
| Combined | 118/126 | 22/22 | 140/148 (94.6%) |

Page detection recovered the six additional subscripts, including `K_{r}` on page 103. The combined run matched the page detection branch's extracted text on all 16 pages. The neural reader proposed six alternatives for review. None met the automatic correction criteria. The scores exclude unaccepted suggestions.

## Lost dots and parenthesized indices

The 48,851-byte `inline-script-stem.onnx` verifier runs alongside the paired reader when present in the same directory. It estimates whether a short, lowered component resembles an italic `i` whose dot disappeared. It uses the original ink, the predicted position and the joint classifier's scores. A resized retry cannot introduce this interpretation on its own.

The following command trains the verifier with 184,320 synthetic examples from the same font families as the paired reader. It simulates sampling, blur, contrast, loss of a dot and clipped edges. Knots scans were used for development and evaluation only.

```sh
python tools/train_inline_stems.py models/inline-script-stem.onnx \
  --tex /usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts
```

The comparison with `300af15` used identical Knots crops and the same page replay described above. These checks measure different stages of recognition.

| Knots check | Previous | Revised |
| --- | ---: | ---: |
| Isolated base and script crops | 142/148 (95.9%) | 146/148 (98.6%) |
| Subscripts in final page text | 118/126 | 123/126 |
| Superscripts in final page text | 22/22 | 22/22 |
| All marked scripts in final page text | 140/148 (94.6%) | 145/148 (98.0%) |

The verifier recovered four missing dots on isolated crops. The page-text gains came from checking the contents of parentheses and repeated operands. Page 100 gained two occurrences of `j_{i}`, two of `E_{\infty}` and one of `\pi_{1}`. The characters after the closing parentheses in the two `j_{i}` expressions remain uncertain. A third `j_{i}` in a longer formula was missed. On page 102 the reader suggested `K_{i}` and `A_{i}`, leaving the numerals in the page text for review.

The general crop checks stayed at 437/476 on the original GTDB and IBEM set, 530/654 on the additional GTDB set and 325/332 on the PDF set. Prose false positives stayed at 12/410, 56/744 and 19/694 respectively. This replay measures the selected expressions in one book. It does not establish a general accuracy gain across books.

## Checking local notation and touching characters

For a suspicious subscript `1` in an automatically detected formula, YAGF checks the isolated pair. To change it to `i`, the original crop must pass the stem verifier with a math score of at least 0.99, reading confidence of at least 0.80 and a lead of at least 0.10. There must be a single possible index location. Two full-height examples of `1` must look different from the proposed stem. At least two distinct dotted stems on the same page must match it. The same base must occur with that index twice or have a reviewed example or explicit binding such as `T_{i}(i=1,2)`. The original formula remains available for review. If the evidence is incomplete, a candidate stays a suggestion.

For touching characters, the reader checks disagreements between the original crop and its retries. It tries higher ink thresholds to separate strokes connected by a faint bridge. Both the individual glyph and joint pair classifiers must agree with the original reading and the measured script position to retain it over a competing retry. The check leaves the original confidence unchanged.

| Knots check | Previous | With these checks |
| --- | ---: | ---: |
| Isolated crops | 146/148 | 147/148 (99.32%) |
| Subscripts in final page text | 123/126 | 125/126 (99.21%) |
| Superscripts in final page text | 22/22 | 22/22 (100%) |
| All marked scripts in final page text | 145/148 | 147/148 (99.32%) |

Page 102 gained `K_{i}` and `A_{i}`. Page 100 still has a missed `j_{i}` in a longer expression. The isolated crop check recovered `\partial_{2}` but still added punctuation to `\lambda_{n}`. The two checks therefore have different remaining errors. Only the two page 102 indices changed in the extracted text across the 16 original pages and 12 additional Knots pages (114–125). The extra pages were compared for changes and had no manual accuracy labels. The other crop and prose scores above were unchanged.

The marked Knots examples guided development. The page-text score measures the selected base and index at the expected location, excluding unaccepted suggestions. It does not measure complete formulas, unmarked expressions or overall document accuracy.

Across the broader test sets, the reader matched 1,292 of 1,462 math crops exactly (88.4%) before and after the change. It classified 87 of 1,848 prose crops as math in both runs. These totals count each crop once and exclude the Knots examples. The additional GTDB set accounted for 124 of the 170 math errors.

Of the 170 missed crops, 144 contained a subscript. The reader returned the correct expression among its candidates for only 20 of the misses, even when ignoring the math confidence threshold. Choosing perfectly from those candidates would therefore give at most 1,312/1,462 (89.7%).

## Training and ranking whole-crop candidates

The optional `inline-candidates.onnx` model adds 4,948,239 bytes. The paired reader finds it beside `inline-book-paired.onnx` and runs it locally through ONNX Runtime on the CPU. All three deployed files total 16,783,724 bytes. An installation without the additional candidate model keeps the earlier decoder.

The classifier reads the entire pair, including touching strokes, from a 32 × 40 grayscale copy. A second input supplies the original normalized width. Four convolutional layers feed three predictions for the base, the mark and the position (subscript, superscript or neither). The reader compares these with the sequence reading, the two classifiers for separated glyphs, the measured layout and retries. The math/prose threshold stays at 0.8. The reader keeps at most five distinct readings. An alternative that changes the base requires independent book evidence for that base. A replacement chosen by the new model alone cannot satisfy the 0.95 threshold for automatic edits.

The CPU training run used 30 epochs of 72 batches each. Each batch contained 120 synthetic examples and eight draws from 1,416 eligible real training crops. The 259,200 synthetic pairs varied typeface, ink weight, clipping, script height and nearby fragments. Only the training splits of GTDB and IBEM were used for fitting. This includes the JMS 1975 training article on pages 497–506, which was a separate evaluation in the earlier clipped-stroke experiment. Knots and the regression crops informed the design of the decoding rules. The scores below measure familiar material.

```sh
python tools/train_inline_candidates.py models/inline-candidates.onnx \
  --tex /usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts \
  --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts --additional-gtdb /path/to/gtdb-mixed-round2 \
  --seed 887 --threads 3 --epochs 30
```

The trainer writes a local PyTorch checkpoint alongside the ONNX export every five epochs. To continue an interrupted run, pass `--resume` with that checkpoint and keep the original training arguments. Only the ONNX export is needed at runtime.

### Exact recognition on the same crops

| Sample | Previous top reading | New top reading | Correct among up to five |
| --- | ---: | ---: | ---: |
| Original GTDB | 355/379 | 365/379 | 371/379 |
| IBEM | 82/97 | 82/97 | 82/97 |
| Additional GTDB | 530/654 | 562/654 | 591/654 |
| PDF test pages | 325/332 | 325/332 | 327/332 |
| All four sets | 1,292/1,462 (88.37%) | 1,334/1,462 (91.24%) | 1,371/1,462 (93.78%) |

Both top-reading accuracy and candidate coverage require the math threshold. The earlier reader covered 1,310 of 1,462 under this rule. The new reader gained 42 correct first choices and lost none. Prose false positives stayed at 87/1,848. Exact matches on crops containing subscripts rose from 1,032 to 1,071 of 1,176. Superscript matches rose from 233 to 236 of 253. A separate comparison on later PDF pages gained one correct reading (172 to 173 of 188) with the same six false positives among 359 controls.

Reaching 99.5% on the full crop set requires 1,455 exact matches. Of the 128 remaining errors, 37 have the correct reading among the candidates above threshold. Another two have it below threshold. The other 89 lack the correct candidate, including 70 with subscripts. Some crops cut through the index or contain a second script. Reading more of the original line can supply evidence missing from the crop.

### Knots replay

On the 148 marked pairs from pages 99–108, both isolated recognition and the final page text went from 147 to 148 correct. The isolated reader stopped appending a comma to `\lambda_{n}` after a second reading without a narrow fragment at the right edge. For page text, the reader isolated a parenthesized pair at the beginning of a longer formula. The leading bracket touched the letter at the usual threshold. Darker strokes separated them. Two other printed examples matched in appearance, text OCR, formula OCR and the inner neural reading. Only the subscript changed, from `j_{+}` to `j_{i}` on page 100. The previous formula remains available for review.

The page replay reused the saved text OCR, layout and formula inputs on pages 79 and 99–125. This was the only change to extracted text on those 28 pages. The 126 subscripts and 22 superscripts are selected locations. Their scores exclude other characters in each formula, unmarked expressions and errors in prose.

## Book context and focused recognition

The reader compares the base and script with examples from this document. It checks typeface, size, vertical displacement and the two normalized images. A new hint requires one human-reviewed match or two nonoverlapping printed examples. The target cannot count itself. A close competing label suppresses the hint. The dictionary retains up to 512 examples of each script position. The application passes the matching labels to the local reader for this invocation only.

The crop search can add a detached dot or one uniquely positioned index beside an isolated base. Only the foreground of the recovered component is added. The original scan stays at its existing resolution. Neighboring word boxes, manual regions and protected words block growth. The reader retains the original crop as a check on the expanded view.

The small ranking network has two hidden layers of 48 and 24 units. It scores the candidate's visual evidence, measured layout, agreement across retries, character classes and book support. Its output can reorder the readings but cannot authorize a text edit by itself. A separate position check can recover a missing script or correct the direction of a script when two retries agree with both whole-crop classifiers. Changing the mark and its position together also requires strong agreement from the two segmented classifiers.

During batch review the application uses the completed dictionary without adding inferred repairs. It saves up to five choices per eligible unresolved word and checks the scan hash, word identity, source text, bounds and previous suggestion before applying a result. A supported runner-up can become a review suggestion. Only an unambiguous original first reading can update text automatically. Batch review makes no further OCR calls.

### Training and deployment

The focused classifier starts from the 30-epoch checkpoint above. Eight additional epochs used 69,120 synthetic pairs plus 4,608 draws from the real training pool. The generator emphasizes confusions such as `C/c`, `R/1`, `W/V`, `n/a` and `L/Λ` while retaining general examples. The ranker used 7,575 eligible training crops, 28,616 candidate rows and 11,251 positive labels. Training included simulated matching and conflicting book hints. The runtime keeps the original classifier because replacing it with the fine-tuned classifier caused regressions.

```sh
python tools/train_inline_candidates.py models/inline-focus.onnx \
  --focus-from models/inline-candidates.pt --epochs 8 --seed 4701 --threads 3 \
  --tex /usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts \
  --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts --additional-gtdb /path/to/gtdb-mixed-round2
python tools/train_inline_ranker.py models/inline-ranker.onnx \
  --model models/inline-book-paired.onnx \
  --tex /usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts \
  --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts --additional-gtdb /path/to/gtdb-mixed-round2
```

The focused ONNX file adds 4,948,239 bytes and the ranker adds 16,043 bytes. The five deployed models total 21,748,006 bytes. If either additional file is absent, inference uses the previous candidate decoder.

### Regression comparison with `21afe71`

| Sample | Earlier exact | New exact | New top five |
| --- | ---: | ---: | ---: |
| Original GTDB | 365/379 | 366/379 | 371/379 |
| IBEM | 82/97 | 82/97 | 82/97 |
| Additional GTDB | 562/654 | 569/654 | 593/654 |
| PDF test pages | 325/332 | 327/332 | 329/332 |
| Total | 1,334/1,462 (91.24%) | 1,344/1,462 (91.93%) | 1,375/1,462 (94.05%) |

These are exact readings above the 0.8 math threshold. The reader gained ten first choices and lost none. Subscript cases improved from 1,071 to 1,079 of 1,176. Superscript cases improved from 236 to 238 of 253. Prose false positives stayed at 87 of 1,848. The separate later PDF set improved from 173 to 174 of 188, with six false positives among 359 controls. Development crops improved from 715 to 727 of 821.

The fixed crops lack neighboring scan pixels and book hints, so these numbers measure the local reader. These examples informed the decoding safeguards. They measure regression performance on familiar material. An independent set of unseen books would be needed to estimate generalization. The 99.5% target requires 1,455 exact readings here. Of the 118 remaining misses, 31 contain the correct candidate in the first five.

The Knots comparison kept all 148 marked pairs correct in isolation and in the page text. Across 28 replayed scans (79 and 99–125), the extracted text was unchanged. The additional book review considered five unresolved words and made no changes. Six equation retries on scans 108, 112, 114 and 119 still had no valid reading in either version. The replay used cached OCR, layout and formula inputs. It does not measure full-book or whole-page accuracy.

### Crop recovery on known GTDB locations

This experiment holds the new reader fixed. It uses the two GTDB sets above and the original line images. For the damaged view, move the right edge of each pair box left by 30% of its index width, rounded to the nearest pixel. Compare the raw reading with the reading from each recovered crop. Keep the higher confidence when both views pass the 0.8 math gate and have a reading, with ties going to the recovered view. Otherwise keep the raw result.

| Pair boxes | Raw | Crossing strokes only | Extended search |
| --- | ---: | ---: | ---: |
| Original | 935/1,033 | 952/1,033 | 953/1,033 |
| Artificially clipped | 760/1,033 | 873/1,033 | 881/1,033 |

The extended search gained one original and eight clipped pairs over the previous search, with no losses in either comparison. This probe assumes the position of each pair is known. It does not apply the application's word ownership, protected region, dictionary or automatic editing checks.

## Wider search, subscript classifier and individual book glyphs

The ranker now considers up to 24 hypotheses for a single pair. It keeps the original prediction, collects alternatives from retries and interleaves changes to the base and to the mark. Each alternative retains the script position and at least one original glyph. YAGF still receives at most five readings. The second through fifth readings need book evidence before YAGF can use them. The 0.8 math threshold and automatic correction requirements are unchanged.

The optional `inline-subscript.onnx` classifier runs locally on likely lowered marks. It uses the whole pair and a separate convolutional path for the lower-right 24 × 24 portion of the normalized 32 × 40 input. These are working copies of the scan. The model predicts only the index. It can help restore a touching subscript when the other readers agree, and it checks the isolated ink before changing an existing mark. New proposals stay below the automatic editing threshold. The classifier adds 5,822,823 bytes, bringing the installed six models to 27,570,829 bytes.

The book lookup compares the base and the mark separately when a whole-pair match is unavailable. A base can appear with either script position. A mark needs the same position, similar relative height and displacement, and compatible font information. The match needs one reviewed reference or two distinct printed examples. The target pixels cannot serve as a reference. A partial match can support a suggestion only. For example, a subscript in `K_{i}` can support `H_{i}` while the reader checks the base on the current scan. Batch review can use a newly matched mark on a later page without another OCR call.

### Training from scans

The CPU run started from the 30-epoch general candidate checkpoint. Twelve epochs used 82,944 rendered pairs and 15,360 draws from 951 real training pairs. The real pool includes 298 visually labeled crops from 19 scanned pages in two local collections, plus training examples from GTDB and IBEM. Some crops contain the first index character of a longer run. The training label describes only the visible pair. Augmentations include clipping, thickening strokes and blurring the crop.

```sh
python tools/train_inline_subscripts.py models/inline-subscript.onnx \
  --from-pairs models/inline-candidates.pt \
  --tex /usr/share/texlive/texmf-dist/fonts/type1/public/amsfonts \
  --manifest /path/to/reviewed-subscripts.json \
  --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts --additional-gtdb /path/to/gtdb-mixed-round2 \
  --epochs 12 --threads 3 --seed 4287
```

For local scans, supply a JSON array with image paths relative to the manifest. Each labeled crop should show one base and one lowered glyph. Only reviewed training entries are eligible. Keep evaluation pages in a separate split. An example entry follows.

```json
[
  {
    "image": "pairs/001.png",
    "split": "train",
    "reviewed": true,
    "references": [
      {"role": "base", "text": "H"},
      {"role": "sub", "text": "i"}
    ]
  }
]
```

### Comparison with 581df1a

| Sample | Earlier first choice | New first choice | Earlier top five | New top five |
| --- | ---: | ---: | ---: | ---: |
| Fixed general crops | 1,344 / 1,462 | 1,348 / 1,462 | 1,375 / 1,462 | 1,383 / 1,462 |
| Development crops | 727 / 821 | 732 / 821 | 770 / 821 | 774 / 821 |
| First local scan check, 11 pages | 68 / 74 | 73 / 74 | 73 / 74 | 74 / 74 |
| Additional local scan check, 12 pages | 94 / 108 | 94 / 108 | 102 / 108 | 102 / 108 |
| Knots marked pairs | 148 / 148 | 148 / 148 | 148 / 148 | 148 / 148 |

These counts measure exact crop readings above the math threshold. Top five counts include low-confidence candidates that can fall below the application's review threshold. General accuracy increased from 91.93% to 92.20%. The four gains were subscript crops, from 1,079 to 1,083 of 1,176. Superscripts remained at 238 of 253. The false positive count stayed at 87 of 1,848 prose crops. The separate PDF check stayed at 174 of 188, with six false positives among 359 controls.

Neither local check supplied training pairs to the new classifier. The first check informed the decision rules. Excluding four cropped prefixes of longer indices leaves 66 of 70 before and 69 of 70 after. All three gains in that subset were `a_{x}` previously read as `a_{\chi}`. The additional check used later scans from three of the same books. Its first readings were unchanged. It informed a fix to retain two competing base letters in the top five. These samples measure regression performance, and the gain on the first scan check may not transfer to unseen books.

Replaying cached OCR and layout on Knots scans 79 and 99–125 preserved the page text and all 148 marked pairs on scans 99–108. Six equation retries on scans 108, 112, 114 and 119 still had no valid reading. The replay covers the selected pages only.

## Confidence calibration and the 0.90 math cutoff

YAGF, the training evaluator and the crop benchmarks require a math score of at least 0.90. A distorted retry scoring between 0.80 and 0.90 may corroborate the original text of an already accepted crop. It cannot introduce a different reading or turn a rejected crop into math.

The original confidence can underestimate an alternative when another page independently confirms the glyph that differs. The reader now supplies a separate conditional score for single-glyph alternatives. It uses the two strongest visual votes for the changed glyph, the second strongest vote for the other glyph, agreement across retries and the original scores for the two readings. Both whole-pair classifiers must agree on the script position with at least 0.90 confidence. The conditional score leaves candidate order, original confidences and automatic-edit margins unchanged.

For an alternative below the 0.55 review cutoff, the application requires both a conditional score of at least 0.55 and a unique book match for the disputed glyph or the full pair. A match on the unchanged glyph is insufficient. Batch review can retain a possible mark for later confirmation while preserving the original base. The conditional score alone cannot change page text.

### Reproducing the calibration

The logistic fit uses 1,619 alternatives from the IBEM and GTDB development splits, of which 40 were correct. It uses the ranker's simulated book hints, assigning 94% of the weight to the correct reading and distributing the remaining 6% uniformly among the returned candidates. This is a training assumption. The actual reliability of book references varies with scan quality. Run the following in the training environment to print the coefficients used in `tools/inline_math.py`.

```sh
python tools/calibrate_inline_math.py --model models/inline-book-paired.onnx \
  --manifest /path/to/IBEM/example-candidates.json \
  --gtdb /path/to/gtdb-inline-scripts --additional-gtdb /path/to/gtdb-mixed-round2
```

### Comparison with the wider search and subscript classifier

| Measure | Before | After |
| --- | ---: | ---: |
| General exact first readings | 1,348 / 1,462 | 1,348 / 1,462 |
| General exact readings in the first five | 1,383 / 1,462 | 1,383 / 1,462 |
| Prose misclassified as math | 87 / 1,848 | 68 / 1,848 |
| Correct alternatives meeting the review cutoff given matching references | 9 / 35 | 25 / 35 |
| Later PDF exact first readings | 174 / 188 | 174 / 188 |
| Later PDF prose misclassified as math | 6 / 359 | 4 / 359 |
| Local scan checks, exact first readings | 167 / 182 | 167 / 182 |

The benchmark's `review_coverage` reports potential coverage with a matching book reference. The 16 additional eligible answers are not automatic corrections. Under the same simulated hint distribution, mean squared probability error on 2,561 scored test alternatives fell from 0.249 to 0.151. This measures calibration under the simulation only.

A separate check built a dictionary for each crop from labeled pairs on other pages of the same article or book. Comparing those matches against the saved alternatives from the first pass identified two additional correct candidates in 1,033 GTDB crops (`G_{R}` and `V_{C}`) and none in 182 local scan crops. Supplying the references before ranking kept first-choice counts unchanged in both versions. These checks do not measure how often a full OCR run will collect suitable references.

The Knots replay retained all 148 marked pairs and identical extracted text across 28 pages. Six words qualified for later review, up from five. Six pre-existing equation retries on four pages still returned no valid reading.

## Checking uncertain pairs against the original layout

The comparison with UniMERNet and RapidLaTeXOCR exposed disagreements about small digits, Greek letters and the position of the final character in a short expression. The follow-up uses the existing local models. It adds no weights or external calls.

If the ranker keeps an uncertain first choice, the reader can reconsider one glyph when measured placement agrees with both whole-crop classifiers. For a disputed index it also checks the separately segmented pair and, for subscripts, the specialist. A change to a capital base needs a matching retry and a plausible height ratio. A change from a small letter to a similarly shaped capital index needs two matching retries and relative height evidence. A book hint takes priority.

The reader retries an uncertain relation between two digits only when the original ink shows three components and the final digit sits below the baseline. At least two distinct contrast views must agree on a scripted letter between the same digits. Binary crops that do not change under contrast adjustment supply no extra votes.

These new first choices carry a `corroborated` flag. They can qualify as review suggestions at 0.55 confidence. The desktop limits their effective confidence to 0.74 and excludes them from automatic pair edits, including deferred edits during batch recognition. The candidate list retains the original reading. A standard formula suggestion containing an accent takes precedence over an undecorated reading of the same word.

| Fixed check | Previous first choices | Updated first choices |
| --- | ---: | ---: |
| General crops | 1,348 / 1,462 | 1,352 / 1,462 |
| General crops with subscripts | 1,083 / 1,176 | 1,086 / 1,176 |
| General crops with superscripts | 238 / 253 | 239 / 253 |
| Local scans, first 11 pages | 73 / 74 | 73 / 74 |
| Local scans, additional 12 pages | 94 / 108 | 100 / 108 |
| Knots marked pairs | 148 / 148 | 148 / 148 |
| Later PDF crops | 174 / 188 | 174 / 188 |

The first five candidates contained the reference for 1,384 general crops, up from 1,383. Prose false positives stayed at 68 / 1,848 on the general set and 4 / 359 on the later PDF pages. The development set stayed at 732 / 821. These counts use the exact first reading at the 0.90 math cutoff. The cross-engine comparison separately normalized accents and punctuation.

The six changed local readings were two instances of `2ε₀`, two digits misread as z, and two uppercase Gamma symbols misread as r. The general set gained three capital indices and one exponent. These errors informed development, so the results measure regression behavior on known crops. They do not estimate formula detection accuracy on a new book.

Replaying the cached inputs for Knots scans 79 and 99–125 preserved the extracted text on all 28 pages. Six earlier equation retries on scans 108, 112, 114 and 119 still returned no valid reading.
