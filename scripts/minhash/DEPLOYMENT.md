<!--
Licensed to the Apache Software Foundation (ASF) under one
or more contributor license agreements.  See the NOTICE file
distributed with this work for additional information
regarding copyright ownership.  The ASF licenses this file
to you under the Apache License, Version 2.0 (the
"License"); you may not use this file except in compliance
with the License.  You may obtain a copy of the License at

  http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing,
software distributed under the License is distributed on an
"AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
KIND, either express or implied.  See the License for the
specific language governing permissions and limitations
under the License.
-->

# Deployment packet: deduplication of text corpora with MinHash + LSH

This packet is for an engineer who adds near-duplicate removal to a text pipeline. It tells you why to use the MinHash sketch and the LSH index of this fork, how to set them, what they cost, and what their known limits are. Deduplication is the only use case here. The ticket is MH-37 (CD-425). Each number has its source in brackets or in the text.

## 1. Executive summary

- **What it does.** `minhash_sketch` keeps k slot values for each document. `minhash_lsh_index` finds the pairs of documents with an estimated Jaccard similarity Ĵ ≥ t, and groups them into clusters. You keep one document from each cluster.
- **Why deduplicate.** Near-duplicates in training data change the model. In C4, near-duplicate removal reduced the memorised tokens from 1.926 % to 0.189 % (Lee et al. 2021, [§2](#2-why-deduplicate-and-why-not-theta)).
- **Why not theta.** Theta scores a pair that you name. LSH finds the pairs. A theta sketch has no aligned slots, so it cannot give band keys for small sets ([§2](#2-why-deduplicate-and-why-not-theta), Appendix A §1).
- **The corpus decides k.** At t = 0.5, recall and precision ≥ 0.95 need k = 512 on 20 Newsgroups, but only k = 64 on Reuters-21578. Check your own corpus ([§4](#4-how-to-choose-t-k-b-and-r), [§5](#5-check-your-own-corpus)).
- **Costs.** An update is O(k) for each item. A serialized sketch is 8 + 8k bytes. In smoke runs, the MinHash update is about 20 times (PR #15) or about 56 times (Appendix A) slower than theta at k = 256 ([§8](#8-costs)).
- **Storage warning.** The family ID 24 in the serialized bytes is not final. MH-35 decides it ([§7](#7-store-a-sketch)).
- **Appendix A.** The research document "When to use MinHash rather than theta" was only in Linear. ADR-0003 and `findings_report.html` quote it, so Appendix A copies it in full.

## 2. Why deduplicate, and why not theta

### Real deployments

All numbers below come from sources that the research document "What MinHash + LSH enables, with a benchmark" (§2) read in full. The links were not checked again for this packet.

| System | Setting | Result |
|---|---|---|
| C4 ([Lee et al. 2021](https://arxiv.org/abs/2107.06499)) | Word 5-grams, 450 bands of 20, then a check of J ≥ 0.8 and edit similarity | 3.04 % of C4 flagged. Memorised tokens fell from 1.926 % to 0.189 %. 4.6 % of the C4 validation examples had a near-duplicate in the training data. |
| The Stack ([Kocetkov et al. 2022](https://arxiv.org/abs/2211.15533)) | 256 permutations, LSH, J > 0.85 | 38.6 % of the files removed. HumanEval pass@100 rose from 27.21 to 37.00. |
| FineWeb ([Penedo et al. 2024](https://arxiv.org/abs/2406.17557)) | Word 5-grams, 112 hashes as 14 bands of 8, threshold about 0.75 | About 36T tokens became about 20T. The ablation scores were better. |
| Google web search ([Henzinger 2006](https://infoscience.epfl.ch/record/99373/files/Henzinger06.pdf?version=1)) | 8-word shingles, MinHash with 84 values as 6 bands of 14 | 1.6B pages. Precision 0.38, against 0.50 for SimHash. A combination of the two gave 0.79. |
| GPT-3 ([Brown et al. 2020](https://arxiv.org/abs/2005.14165)) | Spark `MinHashLSH`, 10 hashes | About 10 % of the data removed. |

### The mechanism

- A band of r slots is equal for two documents with probability J^r. So the candidate rate depends only on J, and you set the threshold with b and r (research document "What MinHash + LSH enables", §3).
- A theta sketch keeps the smallest hashes of one hash function. It has no slot i that means the same thing in every sketch. One extra item near the bottom moves every later position, so bands cut from a theta sample collide at only 2 % to 17 % of J^r (Appendix A, §1.2 and §1.3).
- The best theta method is an inverted index of the retained hashes. It makes a pair a candidate when the two sets share one sampled item, so it depends on how common the items are, not on J.

### Benchmark: all pairs with J ≥ 0.5 on 20 Newsgroups

From §1 of the research document "What MinHash + LSH enables": 19,881 posts, about 198M pairs, 2,485 pairs with J ≥ 0.5, one core, k = 256 and theta K = 256. That benchmark used its own text preparation. The MH-14b report indexes 19,925 posts, so its counts differ.

| Method | Time | Recall | Precision |
|---|---:|---:|---:|
| MinHash LSH, b = 64, r = 4 | 0.30 s | 0.945 | 0.927 |
| Theta inverted index | 4.34 s | 0.999 | 0.991 |
| MinHash all pairs | 5.90 s | 0.945 | 0.926 |
| Theta all pairs | about 1,371 s (extrapolated) | not measured | not measured |

Theta has the better recall here: 0.999 against 0.945. Theta is exact for small sets, and the MinHash error at k = 256 misses pairs near J = 0.5. A larger k reduces this ([§4](#4-how-to-choose-t-k-b-and-r)).

### When to use theta, and not MinHash

Use theta in these cases (Appendix A, "Comparison by use case" and "When LSH is not necessary"):

- You need only the Jaccard similarity of pairs that you already know.
- You need fast ingest. The theta update is about O(1) for each item.
- The collection is small. Below about 10⁴ sets, MinHash all pairs takes about 1 s, so LSH gives little.
- You need containment, or the sets have very different sizes.

## 3. How deduplication works

1. LSH finds the candidate pairs, and the index estimates Ĵ for each one.
2. A pair with Ĵ ≥ t becomes a link. A pair below t gets no link.
3. The links form clusters (connected components).
4. Deduplication keeps one document from each cluster, and every document in no cluster.
5. The downstream task gets the kept documents.

The definitions of candidate pair, verified pair, cluster, kept set, data-loss rate and missed-duplicate rate are in [`results/lsh_20news_full.md`, "Definitions"](results/lsh_20news_full.md#definitions). The steps are in ["How deduplication works"](results/lsh_20news_full.md#how-deduplication-works) of the same report.

## 4. How to choose t, k, b and r

### Recommended k on two corpora

For each t, the smallest k with a (b, r) whose pair recall and pair precision are both ≥ 0.95 and whose pair check passes ([20 Newsgroups](results/lsh_20news_full.md#recommended-k), MH-14b; [Reuters-21578](results/lsh_reuters_full.md#recommended-k), MH-14c).

| t | 20 Newsgroups: k | b × r | recall | precision | Reuters-21578: k | b × r | recall | precision |
|---:|---:|---|---:|---:|---:|---|---:|---:|
| 0.3 | 512 | 256 × 2 | 0.9590 | 0.9568 | 512 | 256 × 2 | 0.9537 | 0.9510 |
| 0.4 | 512 | 128 × 4 | 0.9682 | 0.9572 | 256 | 64 × 4 | 0.9699 | 0.9524 |
| 0.5 | 512 | 256 × 2 | 0.9551 | 0.9578 | 64 | 32 × 2 | 0.9623 | 0.9598 |
| 0.6 | 512 | 256 × 2 | 0.9699 | 0.9739 | 64 | 32 × 2 | 0.9763 | 0.9734 |
| 0.7 | 256 | 128 × 2 | 0.9625 | 0.9593 | 128 | 16 × 8 | 0.9789 | 0.9755 |
| 0.8 | 64 | 8 × 8 | 0.9658 | 0.9617 | 64 | 32 × 2 | 0.9759 | 0.9661 |
| 0.9 | 64 | 32 × 2 | 0.9840 | 0.9889 | 64 | 32 × 2 | 0.9667 | 0.9644 |

**The main rule: the corpus decides k.** At t = 0.5, 20 Newsgroups needs k = 512 and Reuters-21578 needs k = 64. The Reuters column also does not fall at every step as t rises: t = 0.7 needs k = 128, but t = 0.6 and t = 0.8 need k = 64. Do not copy a k from this table. Measure it on your corpus ([§5](#5-check-your-own-corpus)).

### The S-curve

A pair with Jaccard similarity J becomes a candidate with probability f(J) = 1 − (1 − J^r)^b. The MH-19 run measured this rate at k = 64, 128 and 256 and found it agrees with the theory ([`results/characterisation/lsh_accuracy.md`](results/characterisation/lsh_accuracy.md)).

Worked example: k = 128 as b = 32 bands of r = 4 slots.

- At J = 0.5: J^4 = 0.0625, and f = 1 − 0.9375^32 = 0.873.
- At J = 0.3: f = 0.229. At J = 0.7: f = 0.99985.
- The verification step then removes the candidates with Ĵ < t. At t = 0.5, `lsh_accuracy.md` gives J50 = 0.499, a false-positive rate of 0.0144 at J = 0.4 and a miss rate of 0.0198 at J = 0.6.

### The sizing helpers (MH-30)

| Helper | What it gives | Call |
|---|---|---|
| `minhash_sketch::suggest_num_hashes(sd)` | The smallest k with √(J(1 − J)/k) ≤ sd at J = 0.5: ⌈0.25 / sd²⌉ | `suggest_num_hashes(0.05)` gives 100 |
| `minhash_lsh_index::get_candidate_probability(J, k, b)` | f(J) for k slots in b bands | `get_candidate_probability(0.5, 128, 32)` gives 0.873 |
| `minhash_lsh_index::suggest_num_bands(k, t, p)` | The smallest b that divides k and gives f(t) ≥ p | `suggest_num_bands(100, 0.5, 0.95)` gives 50 |

The helpers use the theory only. They do not know your corpus. Use them for a first setting, then check it ([§5](#5-check-your-own-corpus)).

## 5. Check your own corpus

Do this check before you set k for production. It needs no new tool.

1. Take a random sample of your documents. Shingle them as your pipeline will.
2. Compute the exact J of all pairs in the sample. Only pairs that share at least one shingle can have J > 0, so a posting list of the shingles gives the pairs to compute.
3. Choose t. Count the true pairs: the pairs with exact J ≥ t.
4. For each k in {64, 128, 256, 512, 1024}, and each r that divides k, build the index and get the verified pairs.
5. Compute the pair recall and the pair precision against the true pairs.
6. Take the smallest k whose recall and precision both reach your target. Take the (b, r) with the largest min(recall, precision) at that k. If two (b, r) tie, take the one with the smaller r. The reports also require a passing pair check. That check tests the index against the theory, not your corpus, so this procedure does not repeat it.

The model is the MH-14b demo: [`src/lsh_20news_full.cpp`](src/lsh_20news_full.cpp) and [`src/full_check.cpp`](src/full_check.cpp).

**Sample size.** A sample of n documents has n(n − 1)/2 pairs. MH-14b computed all pairs of 19,925 posts (198,492,850 pairs, [`lsh_20news_full.md`, "Data"](results/lsh_20news_full.md#data)), so a sample of about 20,000 documents is practical on one machine. The sample must also contain enough true pairs. With 200 true pairs, a recall of 0.95 has a standard error of about 0.015 (√(0.95 × 0.05 / 200), simple arithmetic). If your sample has fewer true pairs, make it larger.

## 6. Example

`dedup_example.cpp` shingles 6 short texts into word 3-shingles. Texts 1 and 4 are near-copies: only the last word differs, so their exact J is 11/13 = 0.85. Build it with the demo project (`cmake --build build --target dedup_example`, see [README](README.md#build-and-test)).

```cpp
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "minhash_lsh.hpp"
#include "minhash_sketch.hpp"

using datasketches::minhash_lsh_index;
using datasketches::minhash_sketch;

// The word 3-shingles of a text: each run of 3 consecutive words.
static std::vector<std::string> shingles(const std::string& text) {
  std::istringstream in(text);
  const std::vector<std::string> w{std::istream_iterator<std::string>(in), std::istream_iterator<std::string>()};
  std::vector<std::string> out;
  for (size_t i = 0; i + 3 <= w.size(); ++i) {
    out.push_back(w[i] + " " + w[i + 1] + " " + w[i + 2]);
  }
  return out;
}

int main() {
  const std::vector<std::string> texts = {
    "the river rose three metres overnight and the old bridge was closed to traffic until noon",
    "please restart the build server before you merge the release branch into main tonight",
    "our cat sleeps on the warm laptop keyboard every afternoon while the rain falls outside",
    "fresh bread needs flour water salt yeast and about four hours of patience in a warm kitchen",
    "please restart the build server before you merge the release branch into main tomorrow",
    "the committee will publish the final budget report on friday after the vote of the board",
  };
  const double t = 0.5;                                                  // Jaccard threshold
  const uint16_t k = minhash_sketch::suggest_num_hashes(0.05);          // SD of the estimate <= 0.05
  const uint16_t b = minhash_lsh_index::suggest_num_bands(k, t, 0.95);  // P(candidate) >= 0.95 at J = t
  std::cout << "k = " << k << ", b = " << b << ", r = " << k / b << "\n";

  minhash_lsh_index index(b, t);
  for (uint64_t id = 0; id < texts.size(); ++id) {
    minhash_sketch sketch = minhash_sketch::builder().set_k(k).build();
    for (const std::string& s : shingles(texts[id])) {
      sketch.update(s);
    }
    index.add(id, sketch);
  }
  std::set<uint64_t> removed;
  for (const auto& cluster : index.get_duplicate_clusters()) {  // each cluster is sorted ascending
    std::cout << "cluster:";
    for (uint64_t id : cluster) {
      std::cout << " " << id;
    }
    std::cout << "\n";
    removed.insert(cluster.begin() + 1, cluster.end());  // keep the smallest id of the cluster
  }
  std::cout << "kept:";
  for (uint64_t id = 0; id < texts.size(); ++id) {
    if (removed.count(id) == 0) {
      std::cout << " " << id;
    }
  }
  std::cout << "\n";
  return 0;
}
```

Output:

```
k = 100, b = 50, r = 2
cluster: 1 4
kept: 0 1 2 3 5
```

The test `dedup_example` in `CMakeLists.txt` checks this output.

## 7. Store a sketch

> **Warning.** The family ID 24 in byte 2 is a placeholder, and it is not final until MH-35. Sketches that you store now can need a conversion later.

- **Format.** [`minhash/SPEC.md`, "Serialized format, version 1"](../../minhash/SPEC.md#serialized-format-version-1) (MH-23): an 8-byte preamble, then the k slot values as little-endian uint64.
- **Size.** 8 + 8k bytes for a sketch that is not empty, and 8 bytes for an empty sketch. At k = 512, that is 4,104 bytes.
- **The seed is not in the bytes.** Only its 16-bit seed hash is. Give the same seed to `deserialize()`. A seed with another seed hash throws.
- **One k and one seed for each index.** The first `add()` fixes the k and the seed of the index. A later sketch with another k or seed throws (`minhash_lsh.hpp`, `add()`). Build every sketch of one corpus with the same k and seed.
- **The serial version names the slot algorithm.** A change to how slot values are made needs a new serial version (`SPEC.md`).

## 8. Costs

All timings here are **smoke** timings on machines that were not quiet. MH-21 replaces them with full runs.

**Memory.** A serialized sketch is 8 + 8k bytes (`SPEC.md`). In the MH-20 smoke run at N = 4,096 and k = 128, the index used 3,242 bytes for each document at (b, r) = (32, 4), and 2,183 bytes at (16, 8) (PR #28). This includes the index's copy of each sketch.

**Update and `jaccard()` (MH-18, smoke).** 64-bit items, n = 16,384, Apple M4.

| k | MinHash update (ns/item) | Theta update (ns/item) | MinHash `jaccard()` (ns) | Theta `jaccard()` (ns) | Source |
|---:|---:|---:|---:|---:|---|
| 256 | 122.8 | 6.2 | 22.95 | 8,321 | PR #15 table |
| 256 | 124.2 | 2.2 | 23.0 | 8,409 | Appendix A, §3 |

- The update ratio at k = 256 is about 20 times (PR #15) or about 56 times (Appendix A). The two smoke tables disagree on the theta update. `findings_report.html` (section 2c) records this. At k = 16 to 256, the ratio is 7 to 56 times.
- The MinHash update costs about 0.47 ns for each slot and each item, so it is O(k). The MinHash `jaccard()` is about 240 to 360 times faster than the theta one (`findings_report.html`, section 2c).

**LSH against brute force (MH-20, smoke).** Find all pairs with J ≥ 0.5 among N planted documents, k = 128, Apple M4 (PR #28):

| LSH (b, r) | Faster than MinHash all pairs from | Speed-up at N = 4,096: MinHash all pairs | Theta all pairs | Recall | Precision |
|---|---:|---:|---:|---:|---:|
| (32, 4) | N = 362 | 1.39 | 126 | 1 | 1 |
| (16, 8) | N ≤ 256 | 1.42 | 128 | 0.826 | 1 |

- A query at N = 4,096 took 1.7 µs for a planted document and 0.9 µs for an unrelated one at (32, 4) (PR #28).
- At N = 4,096, sketch building was most of the total. So the speed-up over MinHash all pairs is small there. It grows with N, because all pairs grows as N².
- The all-pairs times beyond the measured N are fitted as c · N² plus the sketch time (PR #28).

## 9. Known limits

1. **The pair tests assume independent pairs.** Pairs that share a document use the same signature, so their outcomes are correlated, and the p-values of the pair check are too small. The bound is not exact. Source: [`lsh_20news_full.md`, "Pair check"](results/lsh_20news_full.md#pair-check-pass-140-of-140-grid-points-pass), and the same section of `lsh_reuters_full.md`.
2. **Some 20 Newsgroups merges come from email boilerplate.** In the worst merges at k = 128, the weakest links share shingles of email addresses and message IDs, for example `14691229 0062 lafibm lafayette edu`. The demo already removes the header block of each post. Think about removing email addresses, message IDs and signatures too, before you shingle. Source: [`lsh_20news_full.md`, "Clusters at k = 128"](results/lsh_20news_full.md#clusters-at-k--128-32--4-t--05-the-mh-14-setting).
3. **The corpus decides k.** At t = 0.5, 20 Newsgroups needs k = 512 for recall and precision ≥ 0.95, but Reuters-21578 needs only k = 64. Source: "Recommended k" in [`lsh_20news_full.md`](results/lsh_20news_full.md#recommended-k) and [`lsh_reuters_full.md`](results/lsh_reuters_full.md#recommended-k).
4. **Updates are O(k).** Each item updates all k slots: about 0.47 ns for each slot (MH-18 smoke). At k = 512, ingest is slow next to theta. ADR-0003 keeps k-hash slots for format version 1, and MH-31 studies a faster scheme. Source: [`docs/adr/0003-keep-k-hash-slots-and-defer-exact-mode.md`](../../docs/adr/0003-keep-k-hash-slots-and-defer-exact-mode.md), and `findings_report.html` section 2c.

## 10. Sources

Repository (on `minhash/main`):

- [`results/lsh_20news_full.md`](results/lsh_20news_full.md) (MH-14b) and [`results/lsh_reuters_full.md`](results/lsh_reuters_full.md) (MH-14c).
- [`results/characterisation/lsh_accuracy.md`](results/characterisation/lsh_accuracy.md) (MH-19) and [`results/characterisation/findings_report.html`](results/characterisation/findings_report.html).
- [`docs/adr/0003-keep-k-hash-slots-and-defer-exact-mode.md`](../../docs/adr/0003-keep-k-hash-slots-and-defer-exact-mode.md) and [`minhash/SPEC.md`](../../minhash/SPEC.md).
- `minhash/include/minhash_sketch.hpp` and `minhash/include/minhash_lsh.hpp` (MH-30 helpers, MH-23 serialization).
- The MH-18 and MH-20 parts of ["Characterisation"](README.md#characterisation) in the README.
- PR [#15](https://github.com/c-dickens/datasketches-cpp/pull/15) (MH-18, smoke) and PR [#28](https://github.com/c-dickens/datasketches-cpp/pull/28) (MH-20, smoke).

Linear documents:

- [Research: when to use MinHash rather than theta](https://linear.app/cd-tech/document/research-when-to-use-minhash-rather-than-theta-e16ed49a22df) (Appendix A).
- [Research: what MinHash + LSH enables, with a benchmark](https://linear.app/cd-tech/document/research-what-minhash-lsh-enables-with-a-benchmark-5ec48e0ac34d), §1 to §3.

External (read status "Full" in the research document above):

- Lee et al., "Deduplicating Training Data Makes Language Models Better", [arXiv 2107.06499](https://arxiv.org/abs/2107.06499).
- Kocetkov et al., "The Stack", [arXiv 2211.15533](https://arxiv.org/abs/2211.15533).
- Penedo et al., "The FineWeb Datasets", [arXiv 2406.17557](https://arxiv.org/abs/2406.17557).
- Henzinger, "Finding near-duplicate web pages: a large-scale evaluation of algorithms", SIGIR 2006, [PDF](https://infoscience.epfl.ch/record/99373/files/Henzinger06.pdf?version=1).
- Brown et al., "Language Models are Few-Shot Learners" (GPT-3), [arXiv 2005.14165](https://arxiv.org/abs/2005.14165).

---

## Appendix A: Research: when to use MinHash rather than theta

> **Note for this packet.** Source: the Linear document [Research: when to use MinHash rather than theta](https://linear.app/cd-tech/document/research-when-to-use-minhash-rather-than-theta-e16ed49a22df), written 20 Nov 2026 and last updated 22 Nov 2026. It is copied here unchanged. Only its Linear issue and PR tags are now Markdown links, and its headings are one level lower.
>
> - The agent-trajectory work that the document mentions is descoped, and its issues are Canceled. The main text of this packet uses no trajectory result.
> - Open question 1 (accuracy at the same memory) has its answer in [`results/characterisation/accuracy_n_half.md`](results/characterisation/accuracy_n_half.md) (MH-17, PR [c-dickens/datasketches-cpp#17](https://github.com/c-dickens/datasketches-cpp/pull/17)) and in [ADR-0003](../../docs/adr/0003-keep-k-hash-slots-and-defer-exact-mode.md).
> - Open question 4 (the full MH-18 speed run) has no answer yet. MH-21 will answer it.

*2026-11-20. A Claude session wrote this research for the MinHash + LSH milestone. It is research only: no library code changed. The measured numbers come from PRs* [c-dickens/datasketches-cpp#16](https://linear.app/cd-tech/review/mh-16-characterisation-harness-and-minhash-accuracy-against-j-b9c9fff19070) *(MH-16,* [CD-395](https://linear.app/cd-tech/issue/CD-395/mh-16-characterisation-harness-and-minhash-accuracy-against-j)), [c-dickens/datasketches-cpp#17](https://linear.app/cd-tech/review/mh-17-characterise-minhash-accuracy-against-set-size-with-theta-for-cd869c7efd3a) *(MH-17,* [CD-396](https://linear.app/cd-tech/issue/CD-396/mh-17-characterise-minhash-accuracy-against-set-size-with-theta-for)) and [c-dickens/datasketches-cpp#15](https://linear.app/cd-tech/review/mh-18-characterise-minhash-speed-with-theta-for-comparison-65cc105b73af) *(MH-18,* [CD-397](https://linear.app/cd-tech/issue/CD-397/mh-18-characterise-minhash-speed-with-theta-for-comparison)). One new experiment (§1.3) tests banding from a theta sketch. The "Sources" section says which claims rest on the full text, and which rest on abstracts or summaries only.

### Short answer

* **The practical difference: theta measures pairs that you choose, and MinHash with LSH finds the similar pairs.** All pairs of 1M sets take about 49 days with theta `jaccard()` on one core. LSH needs n × b band keys and one group-by. So MinHash allows deduplication, similarity search, clustering and similarity joins at scale, also inside SQL engines. See "What LSH enables in practice".
* **For Jaccard estimation alone, theta is the better sketch.** At the same nominal k, theta is more accurate (MH-17), and it updates 8 to 56 times faster for k = 16 to 256 (MH-18 smoke run). It also gives cardinality, union, intersection and A-not-B. A user who only wants J(A, B) should use theta.
* **MinHash is necessary when the user needs LSH band keys and some sets are small.** Banding needs aligned slots: slot i of A must be comparable with slot i of B. The slots of a band must also be independent. A theta sketch has no aligned slots. A signature derived from theta by one-permutation hashing (OPH) with densification gives correct band collisions only when each set has many more items than the signature has slots. For small sets, the band collision rate was 1.8 to 7 times too high in our experiment. k-hash MinHash gives the correct rate J^r at every set size, also at 10 items (MH-6 test).
* **MinHash is also better when a user compares many pairs, or needs a fixed-length signature.** The MinHash `jaccard()` is a slot-by-slot compare (23 ns at k = 256). Theta builds a union and an intersection (8.4 µs at k = 256, smoke run). LSH verification and all-pairs work do this compare many times.
* **The LSH hypothesis is correct, with one condition.** The reason is not "theta cannot do LSH". A theta sketch can give band keys for large sets (§1.3), but nobody has built that. The reason is: *aligned, independent slots at every set size, a fixed signature length, and an O(k) pairwise compare.*
* **Middle options exist.** Densified OPH and the "Fast Similarity Sketching" of Dahlgaard et al. give aligned slots for an update cost much below O(k) per item. The literature says both have weaker guarantees for small sets than k-hash MinHash. We did not test them (open questions 2 and 3).

### Comparison by use case

| Use case | Choose | Main reason | Evidence |
| -- | -- | -- | -- |
| Estimate J of two sets, at a given nominal k | Theta | Theta error is 0.51 to 0.95 times the MinHash error. Theta is exact while each set is small. | §2, MH-17 |
| Estimate J of two sets, at a given memory | Not measured | Theta should still win, because it samples without replacement. MH-17 did not measure this. | §2, open question 1 |
| Cardinality, intersection, A-not-B, set expressions | Theta | The MinHash sketch has none of these. Its only set operation is union (merge). | §4 |
| Many items per set, fast ingest | Theta | Theta update is about O(1) per item. MinHash is O(k): 124 ns against 2.2 ns per item at k = 256. | §3, MH-18 |
| Many small sets, memory per sketch | Theta | A theta sketch of n < K items keeps only n entries. A MinHash sketch is always 8k bytes. | §3 |
| LSH (near-duplicate search, clustering) on sets of any size | **MinHash** | Only k-hash MinHash gives band collisions of J^r for small sets. | §1, MH-6 |
| LSH on sets that are all large (n ≥ about 4 times the signature length) | Either | Theta → densified OPH gives the correct band rate there. No code for it exists. | §1.3 |
| Many pairwise compares (LSH verification, all-pairs on candidates) | **MinHash** | `jaccard()` is about 360 times faster at k = 256 (smoke run). | §3, MH-18 |
| Fixed-length features (columnar storage, ML features, vector stores) | **MinHash** | A signature always has k values, and slot i has the same meaning in every signature. | §4 |
| Merge of shards | Either | Both merges are exact. MinHash merge is an in-place element-wise minimum. | §3 |
| Containment, or sets of very different sizes | Theta | J is small and both sketches give a large relative error. Theta can also estimate the intersection and each cardinality. | §2.3 |
| k that is not a power of 2 | MinHash | MinHash accepts any k from 1 to 65535. Theta needs a power of 2. | §4 |

### What LSH enables in practice

> **Measured follow-up:** [Research: what MinHash + LSH enables, with a benchmark](<https://linear.app/cd-tech/document/research-what-minhash-lsh-enables-with-a-benchmark-5ec48e0ac34d>) has an all-pairs benchmark on 20 Newsgroups and on the trajectories, real deployments with primary sources, and use cases for DataSketches users. The cost table below is an estimate. The follow-up has the measured numbers.

**Theta measures pairs that you choose. LSH finds the pairs.** Theta answers "how similar are A and B?", so the user must already know which pairs to compare. LSH answers "which pairs in this collection are similar?", and the user does not need to know the pairs. The number of pairs grows as n², so at scale only the second question is hard. LSH puts each set in b buckets and compares only the sets that share a bucket. The work grows as n × b, not as n².

#### Cost of all pairs against LSH

These are single-core times. They use the MH-18 smoke compare times at k = 256: theta `jaccard()` 8.4 µs, MinHash `jaccard()` 23 ns. They are estimates, not measurements of all pairs.

| Sets n | Pairs | All pairs, theta | All pairs, MinHash | LSH |
| -- | -- | -- | -- | -- |
| 67k (the trajectory dataset) | 2.2 × 10⁹ | 5.2 h | 51 s | n × b band keys, plus the candidates: seconds |
| 1M | 5 × 10¹¹ | 49 days | 3.2 h | Seconds to minutes |
| 100M | 5 × 10¹⁵ | 1,300 years | 3.6 years | One distributed group-by |

The LSH cost also depends on the data. Skewed buckets make the clustering step quadratic (Probe B in the status and plan document, MH-13).

The user tunes LSH with b and r. For example, k = 128 as b = 32 bands of r = 4 slots gives these probabilities that a pair becomes a candidate:

* more than 99.99999 % at J = 0.8;
* 87 % at J = 0.5;
* about 5 % at J = 0.2.

A `jaccard()` check then removes the candidates that are below the threshold.

#### Applications

Each example below has a source. The [follow-up document](<https://linear.app/cd-tech/document/research-what-minhash-lsh-enables-with-a-benchmark-5ec48e0ac34d>) (§1 and §2) gives the details and the read status of each source. An earlier version of this list also named plagiarism checks, code clone detection, phishing campaigns and record linkage. Those examples had no source, so they were removed on 2026-11-21.

1. **Deduplication at scale.** GPT-3 (Spark `MinHashLSH`, 10 hashes), C4 (Lee et al., 450 bands of 20), RefinedWeb, FineWeb (14 bands of 8) and The Stack (256 permutations) removed near-duplicates from training data with MinHash LSH. Google's evaluation of near-duplicate web pages used MinHash with 6 bands of 14 on 1.6B pages (Henzinger 2006).
2. **Similarity search.** A query reads b buckets and does not scan all n sets. MHAP finds overlaps between DNA reads with one MinHash lookup table for each slot. Spark `MinHashLSH` offers `approxNearestNeighbors`.
3. **Clustering.** Lee et al. take the connected components of the verified pairs. The fork does the same in `get_duplicate_clusters()`. In our benchmark on 20 Newsgroups, the pairs with J ≥ 0.5 form 1,636 clusters. The trajectory data has no pairs with J ≥ 0.5, so it has no such clusters (follow-up document, §5).
4. **Similarity joins between two collections.** Spark `MinHashLSH` offers `approxSimilarityJoin`. Uber used it to find fraud in trip data, and a job fell from about 55 h to about 4 h. LSH Ensemble searches for joinable tables among 262M column domains (abstract only).
5. **Incremental detection.** LSHBloom checks each new document against one Bloom filter for each band, then inserts its band keys.

#### Why this matters for DataSketches

DataSketches sketches already run inside query engines: Druid, Hive, Spark, BigQuery and PostgreSQL. There, theta gives the J of two segments that the user names. It cannot find the similar pairs in a table. Band keys make this a plain SQL pattern, with no separate index system. The function names below are only examples. No such functions exist.

```sql
SELECT band, key, ARRAY_AGG(id) AS candidates
FROM docs, UNNEST(minhash_band_keys(signature, 32)) AS t(band, key)
GROUP BY band, key
HAVING COUNT(*) > 1
```

The user then checks each candidate pair with MinHash `jaccard()`. This supports the MH-U2 position that `band_keys()` is the library primitive. The LSH index is a convenience for one machine.

#### When LSH is not necessary

* **Small collections.** Below about 10⁴ sets there are about 5 × 10⁷ pairs. MinHash all-pairs takes about 1 s, so LSH gives little.
* **Known pairs.** The trajectory dataset has about 10.6 trajectories for each task instance. All pairs inside each task instance is about 320k pairs, which theta does in about 3 s. LSH is necessary only for questions across task instances. The follow-up benchmark found no such pairs with J ≥ 0.5 (follow-up document, §5).
* **Similar meaning, not overlap.** For semantic similarity, users choose embeddings with approximate nearest-neighbour (ANN) search. MinHash LSH is the better tool when the overlap of exact items matters: deduplication, clones, repeated tool-call sequences. It also needs no model, gives the same result on every run, and merges exactly.

### 1. LSH: does banding need k-hash MinHash?

#### 1.1 What banding needs

LSH splits a signature into b bands of r slots. Each band gives one band key. Two sets become a candidate pair if one band key is equal. For the S-curve 1 − (1 − J^r)^b to hold, three conditions must be true:

1. **Alignment.** Each band key is a function of one set only. It must be comparable with the band key of the same band of any other set.
2. **Collision rate.** One slot is equal for A and B with probability J.
3. **Independence.** The r slots of a band are independent, so that a band collides with probability J^r.

k-hash MinHash meets all three by its definition. Slot i holds the minimum of hash function i. That minimum is equal for A and B when the item with the smallest hash in A ∪ B is in A ∩ B, with probability J. With independent hash functions, the slots are independent. The fork uses a SplitMix64 expansion of one XXH64 hash. It has no proof of independence. The band-independence test is the evidence: at |A ∪ B| = 10, J = 0.2 and bands of 4, the band collision rate is within ±15 % of J^4 over 800,000 band observations (`minhash/test/minhash_sketch_stats_test.cpp`, "band collision rate"). The earlier [slot hashing research](<https://linear.app/cd-tech/document/research-minhash-slot-hashing-for-jaccard-and-lsh-4bb805efa8d6>) showed why condition 3 matters: double hashing passes conditions 1 and 2, but its bands of 8 collide 109 times too often at 10 items.

#### 1.2 Why a theta sketch cannot band directly

A theta sketch (bottom-k, KMV) keeps the hashes below θ of one hash function, at least K of them. It has no slots.

* **Positions are not aligned.** The i-th smallest hash of A and the i-th smallest hash of B are the same item only if the same number of non-shared items lies below it in both sets. One non-shared item near the bottom shifts every later position. Dahlgaard et al. (§1) state this problem: "with t>1, there is no alignment between the t sketch values from different sets." They also state that LSH needs alignment.
* **The whole sample as one band is not tunable.** The full samples of A and B are equal with probability of about J^K for large sets. That is one band with r = K. LSH needs a free choice of r and b.
* **Fixed hash ranges do not work.** Bands could be the retained hashes in fixed ranges of the hash space. But the number of items in a range is random, so the "r" of each band is random. Also θ differs between sets, so a range above the smaller θ is incomplete in one sketch.

#### 1.3 Experiment: band keys from a theta sample

A theta sketch keeps *every* hash below θ. So it can produce an OPH signature. Put each retained hash in one of k′ bins, by independent hash bits, and keep the minimum of each bin. If a bin holds a retained hash, its minimum is exact: it is the minimum of that bin over the whole set. Bins with no retained hash are empty, so they need densification. I found no source that describes this derivation.

**Method.** Python with numpy. The hashes are uniform random values (the fully random model). K = 256. 4000 trials per row. |A ∪ B| = n, and |A| = |B| = n(1 + J)/2. The table gives the band collision rate divided by J^r, where J is the exact J of the trial. 1.00 is correct. With 4000 trials, values within about ±0.05 of 1 agree with 1.

* **P:** bands of r consecutive positions in the sorted bottom-K hashes (direct theta banding).
* **T64:** 64 OPH bins from the theta sample of each set, densified by rotation (Shrivastava and Li). Each set uses only its own sample.
* **O256:** 256 OPH bins from the whole set, densified by rotation. This is plain densified OPH at the same length as MinHash at k = 256.
* **Reference:** k-hash MinHash gives 1.00 by definition. The MH-6 test confirms it for the fork's hashing at 10 items.

| Union size n | J = 0.5, r = 4: P | T64 | O256 | J = 0.8, r = 8: P | T64 | O256 |
| -- | -- | -- | -- | -- | -- | -- |
| 16 | 0.02 | **5.44** | **7.25** | 0.02 | **3.07** | **3.92** |
| 64 | 0.06 | **2.43** | **5.59** | 0.07 | **1.77** | **3.52** |
| 256 | 0.12 | 1.05 | **2.55** | 0.17 | 1.01 | **1.83** |
| 1024 | 0.09 | 1.00 | 1.06 | 0.14 | 0.99 | 1.02 |
| 16384 | 0.09 | 1.02 | 0.99 | 0.14 | 1.01 | 1.00 |

**Result.**

* Direct banding of a theta sketch fails at every n. The band collision rate is 2 % to 17 % of J^r. (For n < K the sample is the whole set, so most positions are missing. This lowers P further.)
* Theta → OPH with 64 bins is correct when each set has at least about 4 items for each bin (n ≥ 256 here). It is too high for smaller sets.
* Plain densified OPH with 256 bins is correct only from about n = 1024, which is 4 times the signature length.
* The cause is densification. A densified bin copies another bin, so the bins of a band are not independent. Each bin still collides with probability J (Shrivastava and Li, Theorem 1), but the band does not collide with probability J^r. LSH needs the band rate.

**Limits.** I tested only rotation densification. "Optimal densification" (Shrivastava 2017) lowers the correlation between bins, but does not remove it. It is not tested here (open question 2). The script is `theta_banding.py` in the side-session notes folder of this research session.

#### 1.4 Middle options in the literature

* **Densified OPH** (Shrivastava and Li 2014, Shrivastava 2017). One hash per item and O(n + k) per set. Each densified bin collides with probability J exactly. The bins are not independent: two empty bins take the same source bin with probability 2/(m + 1) for rotation, 1.5/(m + 1) for improved densification and 1/m for optimal densification, where m is the number of non-empty bins. The variance of the original scheme does not go to 0 as k grows (Shrivastava 2017, Theorem 1). Our experiment shows the effect on bands for sets smaller than about 4k.
* **Fast Similarity Sketching** (Dahlgaard, Knudsen (now Langhede) and Thorup, FOCS 2017). It gives t aligned values per set in O(|A| + t log t) expected time. It has Chernoff-type concentration, and the authors design it for LSH. The proofs assume fully random hashing. With mixed tabulation the bounds are slightly weaker. The authors say that densification schemes do not give good concentration when |A| is small, and that the best densification costs O(t²) when |A| = O(t). This is the strongest candidate to replace the O(k) update of k-hash MinHash. It is not tested here (open question 3).

**Conclusion for question 1.** Banding needs aligned slots, and that rules out a theta sketch used directly. A theta sketch can give aligned slots through OPH, but only for large sets. So the LSH case for MinHash is strongest where sets can be small. Trajectory and document shingle sets often have from tens to a few thousand items, and that is the range where one-hash schemes fail.

### 2. Accuracy

#### 2.1 MinHash

* The estimate is (matching slots) / k. Its SD is √(J(1 − J)/k), and the SD does not depend on the set sizes.
* MH-16 (PR [c-dickens/datasketches-cpp#16](https://linear.app/cd-tech/review/mh-16-characterisation-harness-and-minhash-accuracy-against-j-b9c9fff19070)): the measured SD / theory SD is 0.971 to 1.025 for k = 16 to 4096 and 99 values of J. The 2 SD coverage is at least 0.950.
* MH-17 (PR [c-dickens/datasketches-cpp#17](https://linear.app/cd-tech/review/mh-17-characterise-minhash-accuracy-against-set-size-with-theta-for-cd869c7efd3a)): the measured SD / theory SD is 0.976 to 1.036 at every k and every union size from 2 to 65536 (J = 0.5).
* For sets of fewer than k items, MinHash is still a sample *with* replacement. It does not become exact.

#### 2.2 Theta

* Theta samples *without* replacement. While each set is below the sketch capacity, theta keeps all items and the estimate is exact. MH-17: the error is exactly 0 up to n = 29, 117, 470, 1878 and 7512 for k = 16, 64, 256, 1024 and 4096 (the last grid point below 15K/8).
* In estimation mode, theta is still more accurate at the same nominal k. MH-17, J = 0.5: theta measured SD / MinHash theory SD is 0.51 to 0.95, and 0.81 to 0.86 at n = 65536. The theta 2 SD coverage is 0.949 to 0.979.
* Two reasons explain this:
  1. Each theta sketch keeps K to 15K/8 entries. Also, `jaccard()` builds a union with lg_k from the sum of the two retained counts (`theta/include/theta_jaccard_similarity_base.hpp`, `compute_union`). So its sample of A ∪ B has more than K entries.
  2. Sampling without replacement multiplies the variance by about (n − m)/(n − 1) for a sample of m items from n.
* Thorup (2013, §1) says that, with fully random hashing, bottom-k and k-hash MinHash have about the same relative SD, 1/√(fk) with f = J. He also proves that bottom-k needs only 2-independent hashing for this bound. With constant independence, k-hash MinHash can have a constant bias that more slots do not remove.

#### 2.3 Sets of very different sizes

* If |A| is much smaller than |B|, then J ≤ |A|/|B| is small. For both sketches, the SD of the estimate is about √(J/k), so the relative error is about 1/√(Jk). Both sketches estimate a small J badly in relative terms. This follows from the formulas above. MH-17 did not measure unequal sets.
* MinHash can do nothing more with its signature.
* Theta can estimate |A ∩ B| and each cardinality. So it can estimate containment |A ∩ B| / |A|. The relative error of the intersection estimate is also about 1/√(Jk). But if A is in exact mode, theta knows |A| exactly.
* For containment search with LSH, the literature partitions MinHash LSH by set size (LSH Ensemble, Zhu et al., VLDB 2016). I read only the abstract.

### 3. Cost

**Update and call times.** These are from the MH-18 *smoke* run (PR [c-dickens/datasketches-cpp#15](https://linear.app/cd-tech/review/mh-18-characterise-minhash-speed-with-theta-for-comparison-65cc105b73af)), on a machine with other jobs, Apple M4. The full run was in progress when this was written. Two review findings apply: the theta "construct" time does not include the allocation, so it is left out here, and the merge times are not like-for-like (theta builds a new union and sorts the result).

| k | MinHash update, u64 (ns/item) | Theta update, u64 (ns/item) | MinHash merge (ns) | Theta union (ns) | MinHash `jaccard()` (ns) | Theta `jaccard()` (ns) |
| -- | -- | -- | -- | -- | -- | -- |
| 16 | 11.5 | 1.5 | 3.9 | 359 | 3.8 | 812 |
| 64 | 34.6 | 1.7 | 7.8 | 857 | 6.7 | 1682 |
| 256 | 124.2 | 2.2 | 24.7 | 5281 | 23.0 | 8409 |

* MinHash update costs about 0.47 ns per slot per item, so it is O(k) per item. Theta update is about O(1), and it grows a little with k because of the larger hash table.
* MinHash compare and merge are O(k), with no allocation. Theta `jaccard()` allocates a union and an intersection for each call.

**Memory.**

* MinHash: 8k bytes for the signature, at every set size. The serialized form adds a 16-byte preamble.
* Theta compact sketch, in estimation mode: 1.0 to 1.875 times the 8k bytes of MinHash at the same nominal k. MH-17 measured 1.0007 to 1.8757 at k = 4096. For n below the capacity, theta keeps only n entries.
* Theta update sketch: its hash table grows to 2^(lg_k + 1) entries (`theta/include/theta_update_sketch_base_impl.hpp:209`), which is 2 times the MinHash bytes.

**Merge.** Both merges are exact. The MinHash merge takes the minimum of each slot, and the result is the sketch of the union in any merge order (`minhash/SPEC.md`, "Merge"). The theta union of sketches with equal K is also the theta sketch of the union.

### 4. Capability

| Operation | Theta | MinHash (fork) |
| -- | -- | -- |
| Cardinality estimate, with bounds | Yes | No. A k-mins cardinality estimator exists in the literature, but the fork does not have it. |
| Union | Yes | Yes (merge) |
| Intersection, A-not-B, set expressions | Yes | No |
| Jaccard estimate with bounds | Yes | Yes (approximate Clopper–Pearson) |
| Exact results for small sets | Yes | No |
| Fixed-length aligned signature | No | Yes |
| Band keys and an LSH index | No | Yes (`band_keys()`, `minhash_lsh_index`) |
| Any k | No, a power of 2 | Yes, 1 to 65535 |
| Summaries per item (tuple sketch), and Jaccard on them | Yes | No |
| Serialization, other languages | Yes: Java, C++, Python, Go, Rust | Not yet: serialization is Phase 3, and only C++ exists |

### 5. Prior work

* **DataSketches project.** The DataSketches site names KMV as the base of theta, and does not mention MinHash, bottom-k, Broder or LSH (Theta, Set Operations and References pages). The [lists.apache.org](<http://lists.apache.org>) search API gives 0 results on dev@ for "minhash", "lsh" and "min-hash", and 0 results on user@ for "minhash", over 20 years. The dev@ threads about "Jaccard" are about theta and tuple Jaccard: a 2021 thread on Jaccard for tuple sketches, a 2021 Hive UDF thread, and notices for the BigQuery (2024), Go (2025) and Rust (2026) Jaccard PRs. So the project has no recorded comparison of MinHash and theta. The MH-U2 proposal will be the first.
* **Bottom-k against k-hash MinHash for estimation.** Thorup (2013) compares them directly (see §2.2 above). Cohen and Kaplan studied bottom-k estimators, but I read only one abstract (arXiv 0903.0625). It does not compare with k-mins.
* **Alignment and LSH.** Dahlgaard et al. (2017) state the alignment problem of bottom-k, and they give a fast aligned sketch (see §1.2 and §1.4 above).
* **OPH and densification.** Li, Owen and Zhang (2012), Shrivastava and Li (2014), and Shrivastava (2017) (§1.4).
* **LSH outside sets: ClickHouse.** McDiarmid and Milovidov (ClickHouse blog, 2023-12-05) build LSH with SQL for dense vectors. They use 128 random hyperplanes (SimHash, for cosine similarity) on 2.1M GloVe word embeddings. The 128 bits go into one `UInt128` column. A query keeps the rows with `bitHammingDistance` ≤ 5, then ranks them again by exact cosine distance. The post has no banding, and it does not measure recall. It does not mention MinHash or Jaccard. Two points matter for MH-U2:
  1. **Scope.** dev@ will probably ask about embeddings and vector search. The proposal must say that MinHash estimates the Jaccard similarity of sets (tokens, shingles). It does not estimate the cosine similarity of dense vectors. Theta does not cover cosine similarity either.
  2. **LSH codes as columns.** The post stores LSH codes as an ordinary column and filters them in SQL. This is the same pattern as band keys with a group-by (see "Why this matters for DataSketches" above).
* **ClickHouse MinHash functions.** ClickHouse has `ngramMinHash`, `wordShingleMinHash` and their variants, and `ngramSimHash` and `wordShingleSimHash`. A MinHash function returns a tuple of only two hashes, a minimum and a maximum. The `hashnum` parameter (1 to 25, default 6) sets how many hashes go into each of the two values. It does not change the output length. The docs suggest `tupleHammingDistance` to find near-duplicate strings. So these functions give one coarse fingerprint for each string. They give no k-slot signature, no Jaccard estimate and no band keys that the user can tune. This is the gap that the MinHash sketch fills.
* No source that I found compares theta (with θ and set operations) and MinHash for LSH, or derives band keys from a theta sample.

### Draft motivation for the MH-U2 dev@ proposal

> DataSketches already estimates Jaccard similarity with theta sketches, and for estimation alone theta is the better choice: at the same nominal k it is more accurate and faster to update. MinHash adds a capability that theta does not have: a fixed-length signature whose slots are aligned across sets and independent of each other. That property is what locality-sensitive hashing (LSH) needs to find similar pairs among millions of sets without comparing every pair. Theta can tell a user how similar two named sets are. It cannot find which sets in a table are similar: for one million sets, that is 5 × 10¹¹ pairs. With MinHash band keys, near-duplicate detection, similarity search and clustering become one group-by in the query engines that already run DataSketches. A theta sample has no alignment. A signature derived from it by one-permutation hashing works only when every set is much larger than the signature, and our measurements show band collisions up to 7 times too frequent for small sets. k-hash MinHash gives the correct band collision rate at every set size, and its pairwise compare is a slot-by-slot count that is hundreds of times faster than a theta Jaccard computation. We therefore propose MinHash as a sketch for similarity search, beside theta, and not as a replacement for theta Jaccard.

### Open questions

1. **Accuracy at the same memory.** MH-17 compares at the same nominal k. A comparison at the same bytes would show whether theta still wins per byte. The theory above says it should. MH-17 left this decision to the owner.
2. **Optimal densification.** Does Shrivastava's (2017) optimal densification give band rates near J^r for sets smaller than 4k? A run of the §1.3 script with that scheme would answer this.
3. **Fast Similarity Sketching.** Does it pass the MH-6 band-independence test at 10 items? If it does, it could give the same LSH property for O(n + k log k) per set in place of O(nk). That is a change to the hashing spec, so it needs the `change-hash-or-format` rules and an ADR.
4. **The full MH-18 speed run.** The cost table above uses smoke numbers. Replace them with the full-run numbers when PR [c-dickens/datasketches-cpp#15](https://linear.app/cd-tech/review/mh-18-characterise-minhash-speed-with-theta-for-comparison-65cc105b73af) has them.
5. **Set sizes of the trajectory data.** If almost every trajectory token set is larger than about 4k items, theta → OPH band keys would work for the demo data too. Then the case for MinHash rests on small sets in other users' data, and on the compare cost.
6. **Should the proposal offer theta → OPH band keys?** This would give LSH for large sets with no new sketch family. It is an option for the dev@ discussion, not a recommendation.
7. **Cardinality from MinHash.** Should the sketch offer a k-mins cardinality estimate, so that a MinHash user can estimate containment?

### Sources

Status of each source: **full** means that I (or a fetch agent) read the cited part of the full text. **Abstract** means only the abstract. **Partial** means that the first sections were read verbatim and the later sections only through a model summary. No claim in this document rests on a model summary only.

* Dahlgaard, Knudsen (Langhede) and Thorup, "Fast Similarity Sketching", FOCS 2017, [arXiv 1704.04370](<https://arxiv.org/abs/1704.04370>). **Partial** (arXiv v4 HTML, a revised version: abstract, §1, §2 and Lemmas 1–3 read; §3 on LSH not read).
* Thorup, "Bottom-k and priority sampling, set similarity and subset sums with minimal independence", STOC 2013, [arXiv 1303.5479](<https://arxiv.org/abs/1303.5479>). **Partial** (abstract, §1 and the start of §2 read).
* Shrivastava and Li, "Improved Densification of One Permutation Hashing", UAI 2014, [arXiv 1406.4784](<https://arxiv.org/abs/1406.4784>). **Partial** (§1 to §6 read). The ICML 2014 rotation paper that it cites was not read.
* Shrivastava, "Optimal Densification for Fast and Accurate Minwise Hashing", ICML 2017, [arXiv 1703.04664](<https://arxiv.org/abs/1703.04664>). **Partial** (§1 to §5 read).
* Li, Owen and Zhang, "One Permutation Hashing", NIPS 2012, [arXiv 1208.1259](<https://arxiv.org/abs/1208.1259>). **Partial** (§1 to §3.1 read).
* Cohen and Kaplan, [arXiv 0903.0625](<https://arxiv.org/abs/0903.0625>). **Abstract** only.
* Zhu et al., LSH Ensemble, VLDB 2016, [arXiv 1603.07410](<https://arxiv.org/abs/1603.07410>). **Abstract** only.
* McDiarmid and Milovidov, "Approximate Nearest Neighbour (ANN) with SQL powered Local Sensitive Hashing (LSH) & Random Projections", [ClickHouse blog](<https://clickhouse.com/blog/approximate-nearest-neighbour-ann-with-sql-powered-local-sensitive-hashing-lsh-random-projections>), 2023-12-05. **Partial** (about the first two thirds read; the limitations and later sections only through a summary, and not used).
* ClickHouse docs, [hash functions](<https://clickhouse.com/docs/sql-reference/functions/hash-functions>). **Partial** (the intro and `ngramMinHash` read; the word-shingle and SimHash variants only through a summary).
* DataSketches site: [Theta sketches](<https://datasketches.apache.org/docs/Theta/ThetaSketches.html>), [Theta set operations](<https://datasketches.apache.org/docs/Theta/ThetaSketchSetOps.html>), [Theta references](<https://datasketches.apache.org/docs/Theta/ThetaReferences.html>). **Full.**
* dev@ and user@ archives, through the [lists.apache.org](<https://lists.apache.org/list.html?dev@datasketches.apache.org>) search API. Example thread: [Jaccard similarity for Tuple sketches](<https://lists.apache.org/thread/rbgzwn84owthn1wttlff91ddrx24yot5>) (2021).
* Code on `minhash/main`: `minhash/SPEC.md`, `minhash/include/minhash_lsh.hpp`, `minhash/test/minhash_sketch_stats_test.cpp`, `theta/include/theta_jaccard_similarity_base.hpp`, `theta/include/theta_update_sketch_base_impl.hpp`.
* Measurements: PR [MH-16: Characterisation harness, and MinHash accuracy against J](https://linear.app/cd-tech/review/mh-16-characterisation-harness-and-minhash-accuracy-against-j-b9c9fff19070) (MH-16), PR [MH-17: Characterise MinHash accuracy against set size, with theta for comparison](https://linear.app/cd-tech/review/mh-17-characterise-minhash-accuracy-against-set-size-with-theta-for-cd869c7efd3a) (MH-17, full run), PR [MH-18: Characterise MinHash speed, with theta for comparison](https://linear.app/cd-tech/review/mh-18-characterise-minhash-speed-with-theta-for-comparison-65cc105b73af) (MH-18, smoke run only).
* Earlier research: [Research: MinHash slot hashing for Jaccard and LSH](<https://linear.app/cd-tech/document/research-minhash-slot-hashing-for-jaccard-and-lsh-4bb805efa8d6>), and [MinHash + LSH: status and plan](<https://linear.app/cd-tech/document/minhash-lsh-status-and-plan-b33fb84aec0b>).
