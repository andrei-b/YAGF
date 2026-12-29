---
title: "Three math OCR readers, one subscript and a missing hat"
published: false
description: "A CPU benchmark of short inline expressions, what happened when two readers outvoted a third, and why the labels mattered."
tags: ocr, machinelearning, python, benchmarking
---

Two OCR engines read `\hat{u}_{1}`. The third read `u_{1}`. The reference answer was `u_{1}`.

The scan clearly shows a hat over the `u`.

The label captured the letter and its subscript. It left out an accent that can change the meaning of the expression. So which reader should get the point?

## What counts as a correct reading?

I'm working on inline math recognition in YAGF, a desktop OCR application. The problem I wanted to isolate was small enough to fit between two words. Given a crop containing something like `H_1` or `S^3`, can the reader identify the characters and tell which one is raised or lowered?

I compared an unreleased development build of YAGF's specialized reader with [UniMERNet](https://github.com/opendatalab/UniMERNet) small 2503 and [RapidLaTeXOCR 0.0.9](https://pypi.org/project/rapid-latex-ocr/0.0.9/). Each reader got the same grayscale crops and used its own preprocessing. YAGF ran without book-specific hints, with a math probability cutoff of 0.90. UniMERNet used greedy decoding with a 64-token limit.

I scored the first answer from each reader. The base, index, case and vertical position all had to match. A blank answer counted as a miss. I normalized LaTeX spacing, font commands and equivalent symbol spellings. Because some labels omitted accents and trailing punctuation, I excluded those from the main score.

That last choice matters. Under this rule, all three readers passed the example with the hat. Keeping accents in the comparison would have penalized the two readers that captured it.

## Results on short inline expressions

| Sample | Crops | YAGF | UniMERNet | RapidLaTeXOCR |
| --- | ---: | ---: | ---: | ---: |
| Scans from four book projects | 182 | 91.8% | 89.0% | 63.2% |
| Knot theory book | 148 | 100.0% | 96.6% | 93.2% |
| Six articles from [GTDB-1](https://github.com/uchidalab/GTDB-Dataset) | 1,033 | 91.0% | — | 53.4% |
| Additional PDF pages | 172 | 96.5% | — | 51.7% |

A dash means the reader wasn't run on that set. The PDF sample covers single-character indices. The first book sample spans 23 pages and includes four crops showing just the beginning of a longer index and two with an extra leading digit.

**The 100% result means 148 selected pairs matched their labels.** Both book samples informed development, and repeated symbols count each time they appear. The crop locations were supplied in advance. This experiment doesn't measure how often a reader finds a formula in a paragraph or gets a whole equation right.

On GTDB, YAGF matched 809 of 894 subscript pairs (90.5%) and 131 of 139 superscript pairs (94.2%). One book crop illustrates a failure that a position check alone would miss. YAGF read `I_2` as `I_z`. It put the index in the right place and misread the digit.

## Can agreement catch those mistakes?

I replayed the saved predictions with a simple rule. Start with YAGF's answer. Change it only when the other two readers agree on a nonempty alternative. The inputs below are the normalized readings.

```python
def choose_reading(yagf, unimernet, rapid):
    if unimernet and unimernet == rapid:
        return unimernet
    return yagf
```

On the 182 crops from four book projects, the rule changed six readings. Five became correct, including `I_2` and two instances of `2ε_0`. In the sixth, it replaced `V_8` with `V_s`. The reference was `V_3`.

That moved the score from **167/182 (91.8%) to 172/182 (94.5%)**. The 148 knot theory readings stayed unchanged under the same scoring rule. This was an offline simulation.

On seven crops from the first sample, all three readers were wrong. Even a perfect choice among their first answers could only reach 175/182 (96.2%). Improving beyond that would take a new candidate reading or a correction from another source.

## What would a second opinion cost?

I timed the readers separately on an AMD Ryzen 3 4300U. Each processed the same 24 crops, 12 evenly spaced examples from each book sample, one image at a time after a warmup. Timing included preprocessing and decoding and excluded opening files and loading models.

| Reader | Model files | Median time per crop |
| --- | ---: | ---: |
| YAGF inline | 27.6 MB | 22.6 ms |
| RapidLaTeXOCR | 178.9 MB | 118.7 ms |
| UniMERNet small 2503 | 810.0 MB | 1,653.9 ms |

That cost makes me reluctant to run all three readers on every inline expression. The next experiment I'd try is to send only uncertain readings for a second opinion, then count how many of those five corrections survive and how much time that adds per page.

I'd also give accents their own labels. Otherwise the most faithful reading of the scan can still lose a point.

---

*Disclosure: OpenAI Codex, an AI coding assistant, ran the local comparisons, checked the saved predictions and drafted this article. The results describe a development build and the selected samples above. The local book scans and evaluation scripts are not included.*
