# Visual adaptation for inline mathematics

The local reader makes a first prediction for each crop. A separate
68-class convolutional model checks small symbols. It was trained on
24,364 examples made from rendered characters, full-size scanned glyphs
and separated printed indices. The training script is
`training/train_detail.py` in FastIMR. YAGF and FastIMR use the same
`inline-detail.onnx` weights.

YAGF also builds a visual dictionary for the current book. It keeps at
most 24 full-size samples and 24 printed indices per character, with a
limit of two per page in each group. It favors reviewed examples when
the dictionary fills. It accepts a dot over an i or j in ordinary text
when the other letters align with the OCR word. It excludes the page
being checked, compares compatible typefaces and keeps the references
fixed during the second pass.

The matcher checks actual small print first. If it finds no close match,
it resamples larger letters to the height of the query before comparison.
It skips this fallback for uppercase marks and for narrow marks at most
six pixels high and three pixels wide. Strong matches from two other
pages can restore formatting when the native text and the confident
decoder choice agree. A close match to one reviewed example at the same
print size can suggest a change. The original remains available for review.

## Scanned formulas

These are development measurements on crops from two GTDB articles
(`ASENS_1997_367_384` and `BSMF_1970_165_192`). Their pages were excluded
from weight training. The thresholds were refined using results on this
collection. Page segmentation and detection of mathematical spans are
outside these tests.

The inline reader matched 693 of 710 short expressions, up from 692.
Of those 710, 366 contain one Latin base and a single alphanumeric index.
The reduced views use the same 366 scans, padded with white and resampled
using Lanczos. The first two numeric columns count exact formula matches.
The last two count independent correct visual matches for the index and
its position only. They measure how often the dictionary can contribute
evidence, including cases already recognized correctly.

| Linear resolution | Earlier reader | With detail classifier | Printed indices only | With scaled fallback |
| --- | ---: | ---: | ---: | ---: |
| Original | 360 | 361 | 243 | 245 |
| One quarter | 357 | 357 | 264 | 272 |
| One sixth | 338 | 340 | 188 | 189 |

This comparison used automatic references from other pages of the same
article. A single glyph required at least 90% confidence. Script examples
required at least 95% confidence, 98% math score and a ten-point lead
over competing readings. The combined matcher abstained on the remaining
crops. Using scaled full-size print alone produced one wrong match at
original resolution and two at quarter resolution.

## Simulated review

For each article, the first three page numbers supplied reviewed
transcriptions. The other pages provided ordinary automatic references.
The test excluded the reviewed pages from scoring, leaving 313 pairs.
The table separates the automatic results from suggested corrections.

| Linear resolution | Automatic exact matches | Correct suggestions | Incorrect suggestions |
| --- | ---: | ---: | ---: |
| Original | 308 | 0 | 0 |
| One quarter | 304 | 1 | 0 |
| One sixth | 291 | 12 | 0 |

At one sixth resolution the model found recurring printed i marks under
several bases. Three weak matches confused 1 with i. None met the
requirements for a suggestion. The simulation used known formula crops
and labels to stand in for human review. The benefit in a book depends
on the number and quality of available references.

## Letter confusions

On 430 isolated x, z, Z and L scans from pages after page three, inline
exact matches went from 399 to 423. All 24 lowercase z examples were
previously read as Z. The updated reader retained 234 of 234 capital Z
and 31 of 31 L readings. Seven x examples were still read as X.

An additional check included 367 capital X controls and used script-mode
predictions for all 797 isolated glyphs. With simulated review of the
first three pages, the book model suggested changing those seven X
readings to x. It made no incorrect suggestions. There were 776 exact
script-mode predictions before review.

The FastIMR verifier was also tested with deliberately switched letters
on rendered images at four sizes, with crisp, blurred and thresholded
variants. It repaired 18 of 24 T(z) readings supplied as T(x), and 22
of 24 Z readings supplied as L. Across 408 deliberate substitutions it
repaired 331 and preserved all 408 corresponding correct controls.
Running the complete inline reader on the 444 rendered inputs raised
exact matches from 410 to 416.

## Book checks

On the existing 211 difficult book crops, FastIMR retained 106 exact
matches. YAGF with local fallbacks retained 134. These isolated crops do
not exercise book adaptation.

An initial replay used all 426 saved Knots pages as references and
rechecked the 64 pages with previously pending script candidates. The
visual model restored the superscript on y² on page 30. The source scan
confirmed that reading. The replay used saved word boxes and kept the
other readers fixed. A separate check of the final visual model on the
same project reproduced the page 30 match and produced no symbol
suggestions on 960 eligible crops. Whole-book accuracy remains unmeasured.

## Reviewed formula profiles

Use a FastIMR checkout or wheel that provides `BookReader` in the same
Python environment as the inline helper. The feature is opt-in. The
following commands use the YAGF repository root and a local project with
saved FastIMR inline recognition history.

```sh
python tools/fastimr_book.py extract my-book.yagf.json build/my-book
```

Compare the exported images with the original page. In
`build/my-book/review.json`, fill in only the `latex` fields of clear,
separated formulas. Leave other fields intact. Leave uncertain readings
empty. Enter literal LaTeX with JSON escaping, for example
`"\\alpha>\\beta"`, `"a'_{1}=b'_{2}"` and `"(A_{1},A_{2})"`. Include
printed punctuation. Pick examples from multiple pages. Then run

```sh
python tools/fastimr_book.py build my-book.yagf.json build/my-book
export YAGF_FASTIMR_BOOK_DIR="$PWD/build/my-book/profiles"
export YAGF_FASTIMR_PYTHON="$(command -v python)"
yagf2
```

Select FastIMR for inline recognition and rerun recognition on the
target page. The build tool reads the original pixels from the saved
history, checks the input checksum and checks that every labeled crop
can be split into the expected glyphs. Remove labels on touching print
if alignment fails. The profile contains grayscale crops and labels.
Keep it private along with the project.

At recognition time the helper selects a profile using the source file's
SHA-256 fingerprint. It excludes all examples from the current page before
fitting the classifier. The profile supports single-digit subscripts,
primes, comparisons, addition, lists and parentheses. The reader needs
at least two distinct glyph labels. A match needs agreement across
several ink thresholds. Unrecognized spans go through the ordinary
readers. Spelling checks and standalone formulas keep their original
paths. Unset `YAGF_FASTIMR_BOOK_DIR` to disable the profile.

### Four-page DjVu replay

The s01 project contained four pages at 150 and 400 dpi. The saved
history had 56 distinct primary inline requests after removing repeated
runs. Four included prose and were left out of the formula score. All
four retained their previous readings. Another 32 spelling checks were
kept separate. A visual transcription supplied the labels because the
project had no reviewed words.

The local baseline reproduced the saved primary readings. The profile
used 36 checked formulas across the four pages. Each row below excludes
that page's own examples before fitting. The comparison uses the same
crop boundaries and local fallback readers. It ignores spacing commands,
whitespace and equivalent prime notation, and counts alphabet, case,
index and punctuation differences as errors.

| Source page | Correct before | Correct with profile |
| --- | ---: | ---: |
| 22 | 4/18 | 16/18 |
| 23 | 3/9 | 9/9 |
| 24 | 1/5 | 3/5 |
| 26 | 7/20 | 14/20 |
| Total | 15/52 | 42/52 |

In a second comparison, 18 references on pages 22 and 24 supplied
52 glyphs from 10 classes. On pages 23 and 26, exact readings rose
from 10/29 to 23/29. The recovered spans included primed equalities,
Greek comparisons and numbered Fraktur letters. The set was inspected
during development. Both comparisons measure a single book with known
formula boundaries. They provide no estimate of full-page detection
or general FastIMR accuracy.
