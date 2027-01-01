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

Use FastIMR 0.7.0 in the same Python environment as the inline helper.
The feature is opt-in. The following commands use the YAGF repository
root and a local project with saved FastIMR inline recognition history.
For a user-local install you can also run the installed profile tool.

```sh
data="${XDG_DATA_HOME:-$HOME/.local/share}/yagf2"
"$data/math-ocr/venv/bin/python" "$data/tools/fastimr_book.py" --help
```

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
fitting the classifier. For a merged project, new profiles track the
page in the original document. For older profiles with ambiguous numbering
YAGF excludes both the original and the project page numbers.
With the updated FastIMR model, the profile
supports individual letters, Greek and styled print, primes, subscripts,
superscripts, nested indices, lists and comparisons. Include whole
expressions to demonstrate the script positions. The profile needs at
least two distinct glyph labels and accepts up to 512 labeled glyphs
before resizing. Each inline book reading needs support from multiple ink thresholds
and at least two content glyphs matched to this book. Other spans go
through the ordinary readers. The display reader can check glyphs
within larger equations against the same book. Spelling checks skip
the profile.

To use profiles from the desktop launcher, copy their JSON files to
`${XDG_DATA_HOME:-$HOME/.local/share}/yagf2/fastimr-books/`. YAGF
checks the source fingerprint against individual profiles and image
collections. An explicit `YAGF_FASTIMR_BOOK_DIR`
overrides the installed directory. Run `YAGF_FASTIMR_BOOK_DIR="" yagf2`
to disable all profiles for one session.

### What the profile records

The builder reports normal, subscript and superscript counts. The
fractions describe the reviewed examples. An estimated size of 60%
means that the script glyphs are about 60% as tall as comparable
normal print. The estimate can be absent when there are too few
consistent measurements. Include ordinary text-height letters and
figures beside scripted examples to establish the scale.

With the updated FastIMR, two small layers train separately for each
book. One learns to restore weak ink using clearer examples of the same
symbol. The other learns to correct recurring classification errors.
The shared model stays fixed. The layers need at least 24 distinct
original glyphs and at least two classes with repeated examples.
The input layer also needs usable pairs of weak and clear glyphs.
Small profiles can still provide direct visual matches.

The JSON summaries `proportions` and `adaptation` describe the complete
review set. During recognition the helper recalculates both the size
estimates and the weights in memory using only eligible pages. A layer
may therefore be inactive on a page that contributed many examples.
Only reviewed crops supply training labels.

For comparisons, start YAGF with one of these settings. The layer switch
applies to the session. Each matching volume gets its own fitted weights.

| `YAGF_FASTIMR_BOOK_LAYERS` | Active checks with a matching profile |
|---|---|
| `both` (default) | Visual matches, proportions and both eligible layers |
| `input` | Visual matches, proportions and ink restoration |
| `output` | Visual matches, proportions and class corrections |
| `off` | Visual matches and proportions |

### Check a profile before recognition

Use the same Python environment as YAGF. Pass the original source file
and the folder containing the profile JSON files. For a document, choose
the one-based page number used when building the profile. For a volume of
indexed images, select an individual image. Its contents identify the
page even when it opens as page one of a different project.

```sh
python tools/fastimr_book.py inspect book.djvu build/native-book/profiles --page 30
python tools/fastimr_book.py inspect "/path/to/volume/0030.jp2" build/image-book/profiles
```

The check fits a reader in memory using the same exclusions and
`YAGF_FASTIMR_BOOK_LAYERS` setting as recognition. It prints the
eligible measurements, distinct glyph count and active layers. A usable
profile can report no trained layers and still provide visual matches.
The command leaves the profile unchanged. It exits with status 1 when
the page has no usable profile.

### Use a folder of JP2 pages

Create one image inventory per volume. Use a Python environment with
JPEG 2000 support in Pillow. Indexing hashes the source files and leaves
them untouched.

```sh
python tools/fastimr_book.py index-images "/path/to/volume" build/image-book
```

In `build/image-book/review.json`, keep the generated `images` inventory.
Replace the empty `examples` list with checked regions. Use the exact
file names in the inventory and native pixel coordinates in the order
left, top, width, height. For example, two entries might look like this.

```json
[
  {"image": "page_0010.jp2", "box": [320, 420, 73, 42], "latex": "A_{1}"},
  {"image": "page_0015.jp2", "box": [540, 800, 82, 45], "latex": "B^{2}"}
]
```

Add references from several pages so that examples remain available
when the reader leaves one page out. Build and use the volume profile.

```sh
python tools/fastimr_book.py build-images "/path/to/volume" build/image-book
export YAGF_FASTIMR_BOOK_DIR="$PWD/build/image-book/profiles"
export YAGF_FASTIMR_PYTHON="$(command -v python)"
yagf2
```

The builder verifies the indexed files before writing the profile.
YAGF can match a page opened by itself or appended to a project in any
order. Copies with identical file contents share an identity and are
excluded together. A single-source profile takes priority. If two image
collections claim the same page, YAGF skips the ambiguous match.

### Use other pages of a DjVu book

You can also supply reviewed regions directly from the source DjVu
when the project contains few recognized pages. Use a separate directory
for this form of `review.json`. Render a reference page at its native size
and compute the source fingerprint with the following commands.

```sh
mkdir -p build/native-book
ddjvu -format=pnm -page=3 book.djvu build/native-book/page3.pnm
sha256sum book.djvu
```

Record the lowercase digest and the checked labels in
`build/native-book/review.json`. Page numbers start at one. Each box
contains the left and top offsets, width and height in pixels of the
native page, measured from its top left. Replace the illustrative values
below with your own. Use a different region for each example.

```json
{
  "source_sha256": "REPLACE_WITH_THE_64_HEX_DIGITS",
  "examples": [
    {"page": 3, "box": [320, 420, 73, 42], "latex": "A_{1}"},
    {"page": 5, "box": [540, 800, 82, 45], "latex": "B_{2}"},
    {"page": 7, "box": [615, 270, 39, 43], "latex": "\\alpha"}
  ]
}
```

Build the profile using the original file and a Python environment
containing the updated FastIMR package. This requires `ddjvu` on the path.

```sh
python tools/fastimr_book.py build-djvu book.djvu build/native-book
export YAGF_FASTIMR_BOOK_DIR="$PWD/build/native-book/profiles"
export YAGF_FASTIMR_PYTHON="$(command -v python)"
yagf2
```

The builder verifies the fingerprint, renders each selected page once
and checks the region boundaries and glyph alignment. A failed build
leaves an existing profile intact. Profiles for different books can
share one directory because the file name is the source fingerprint.
The JSON contains readable labels and the original cropped pixels.

### Three books with separate input and output layers

One DjVu and two JP2 volumes supplied 11,382 checked glyphs on 331
pages for refining the shared classifier. The three profiles used 513
reviewed crops on 88 different pages. The shared weights stayed fixed
while fitting each book. No evaluation page supplied training glyphs
or profile examples.

The public FastIMR inline reader was given 867 marked crops from 40
source pages and 22 saved project crops. The half-size comparison
resized the source pages before cropping and excluded the saved crops.
The score counts exact matches after normalizing spacing, equivalent
commands and script braces. Punctuation counts. The sample includes
short fragments as well as complete expressions.

| Reader | Original and saved, out of 889 | Half size, out of 867 |
| --- | ---: | ---: |
| Previous shared FastIMR (`50a3b15`) | 459 | 418 |
| Updated shared FastIMR | 676 | 627 |
| With visual examples alone | 706 | 662 |
| With examples and measured proportions | 708 | 663 |
| Same profile plus input layer | 707 | 665 |
| Same profile plus output layer | 707 | 664 |
| Same profile plus both layers | 708 | 665 |

At original size, the two layers together fixed one reading and lost
another compared with the same profile with layers disabled. At half
size they recovered two more readings. The shared reader and the
reviewed examples accounted for most of the gains. For crops with
scripts, exact matches rose from 236 to 357 out of 419 across the
complete update.

Automatic page recognition has the additional task of finding the
expression. With the same text OCR input, YAGF matched 226 of 614
complete inline regions, up from 145, and 49 of 107 displayed
equations, up from 11. The baseline was YAGF `09027ef` with the
previous shared reader. A match required correct LaTeX, at least
86% coverage of the reference ink and at least 86% of the selected
ink inside the reference. The first run includes timeouts. We repeated
the ten pages where either build hit a time limit, running one
benchmark at a time. The previous inline total rose to 150. The
updated build still matched 226, and both display scores stayed the
same. Both builds absorbed one of 861 sampled ordinary words into a
formula.

When given the same 614 inline regions as manual selections, YAGF
matched 521, up from 327. If a formula remains in ordinary text,
selecting the full expression is worth trying before collecting more
training examples. These results cover selected expressions in three
books and do not estimate accuracy across whole books.

### Four books with separate training and test pages

The four local projects contained inline FastIMR requests and spelling
checks. Their DjVu sources supplied more pages for training, profile
fitting and evaluation. The original project files were left unchanged.
The new FastIMR print model learned from 3,634 distinct glyph images on
55 pages alongside other scanned symbols and rendered fonts. The four
optional profiles used 689 references on 82 other pages.

| Book | Shared training glyphs | Profile references | Reserved pages | Reserved formulas |
| --- | ---: | ---: | ---: | ---: |
| s01 | 675 | 177 | 7 | 40 |
| s02 | 1,267 | 146 | 5 | 40 |
| s03 | 1,444 | 240 | 3 | 40 |
| s04 | 248 | 126 | 6 | 40 |
| Total | 3,634 | 689 | 21 | 160 |

The 160 hand-transcribed, multi-glyph formulas include 151 distinct
readings. The test pages contributed no training or profile examples.
The labels were fixed before testing the updated reader. The same 160
spans were checked at native resolution (300 or 400 dpi) and at 150 dpi.
At each resolution all 160 cropped ink masks were distinct. None exactly
matched a four-book training glyph, a profile crop or a development
example. Seven formulas shared a transcription with a profile example.
The measurements are paired. Each tests selected inline expressions
with known boundaries on other pages of the same four books.

The baseline uses YAGF `bfce29b` and FastIMR `418e546` without profiles.
All three columns at each resolution use the same local fallback setup.
The updated YAGF helper can inspect the immediate edge of a cropped
stroke. The following comparison keeps the optional 2× render disabled
for every reader. The last column in each group enables the new book
profiles on top of the updated YAGF reader.

| Book | Before 150 | Updated 150 | Profile 150 | Before native | Updated native | Profile native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| s01 | 15 | 19 | 25 | 9 | 19 | 24 |
| s02 | 5 | 21 | 27 | 10 | 27 | 33 |
| s03 | 16 | 25 | 29 | 20 | 27 | 32 |
| s04 | 20 | 28 | 29 | 16 | 26 | 30 |
| Total out of 160 | 56 | 93 | 110 | 55 | 99 | 119 |

A match requires the whole expression with punctuation. The comparison
ignores whitespace, spacing and delimiter sizing commands, braces around
single alphanumeric indices and common aliases for primes, ellipses,
inequalities, arrows and stars. A blank counts as a miss. The profiles
corrected 20 misses and introduced three errors at 150 dpi. At native
resolution they corrected 22 misses and introduced two errors. Letter
case in small indices, lowercase l versus capital I and nested scripts
are still difficult. Compare several separate pages before enabling a
profile for a whole book.

FastIMR's own inline API uses a math classifier and different retry
rules. On these same crops its baseline, updated and profile-assisted
scores were 37, 101 and 109 at 150 dpi, and 39, 110 and 119 at native
resolution. Its profiles gained most on s02 and s03 and cost one match
each on s01 and s04 at both resolutions.

Of the 160 spans, 101 contained indices or exponents. The direct reader
matched 27 of these at native resolution before the update, 62 after it
and 67 with profiles. At 150 dpi the counts were 19, 53 and 59.

In a separate replay, YAGF could request a freshly rendered 2× crop
for 152 eligible spans at 150 dpi. The baseline, updated and profile
scores were 57, 93 and 111 out of 160. Using the full native scan helped
more than retrying small crops alone.

### Development checks and regressions

The four project histories supplied 200 distinct primary requests
across 11 pages. A visual review retained 150 complete, non-overlapping
inline formulas. With the saved input pixels, direct FastIMR inline
recognition rose from 41 to 147. The other three were left blank.
YAGF with local fallbacks went from 56 to 149. With a 2× render of
eligible crops and the book profiles, YAGF matched 150. The compiled
reader and the Python helper returned identical text on all 200 boxes
in both profile-assisted replays. The historical masks cannot all be
reconstructed for a new source render.

The score excludes 14 overlapping requests, 28 partial or mixed spans
and eight prose crops. Two mixed spans changed and remained incorrect.
One included a word after a formula. The other included a closing
parenthesis from the surrounding sentence. All eight prose crops
and 121 separate spelling checks retained their
previous readings. On 2,459 boxes the text OCR had labeled as words,
FastIMR selected the same 15 before and after the change. Two changed
readings were verified formulas. The profiles matched four actual
formulas in that set.

A further 190 formulas on 13 separate pages were inspected during
development. The updated YAGF reader matched 171 at 150 dpi and 169 at
native size. With book profiles it matched 186 and 188. These and the
saved-page replay helped refine the reader. Use the reserved-page
table above to judge how well the changes carry over.

The previous 36-example s01 profile also loaded successfully. Keeping
the previous fallback readings and excluding the target page before
fitting raised the four-page result from 42/52 to 48/52.

Older regression checks used no profiles. Exact matches on 211
difficult book crops went from 106 to 157 for FastIMR and from
134 to 153 for YAGF with local fallbacks. On 710 GTDB expressions
FastIMR went from 693 to 698. On another 3,729 regression examples
it went from 3,129 to 3,261. It retained every previously correct
FastIMR reading on these checks, but also made 34 incorrect predictions
on previously blank crops in the last set. The older checks were used
during development and are reported separately.

### Earlier four-page DjVu replay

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
