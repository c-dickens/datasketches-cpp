/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <new>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>

#include <test_allocator.hpp>

#include "minhash_lsh.hpp"
#include "xxhash64.h"

namespace datasketches {

static minhash_sketch make_sketch(uint64_t from, uint64_t to, uint16_t k = 112,
    uint64_t seed = DEFAULT_SEED) {
  auto sketch = minhash_sketch::builder().set_k(k).set_seed(seed).build();
  for (uint64_t i = from; i < to; ++i) { sketch.update(i); }
  return sketch;
}

namespace {

// brute-force reference for get_duplicate_clusters(): the id of sketches[i] is i,
// candidate pairs share the key of one band, verified pairs reach the threshold,
// and the clusters are the connected components of the verified pairs
std::vector<std::vector<uint64_t>> reference_clusters(const std::vector<minhash_sketch>& sketches,
    uint16_t num_bands, double threshold) {
  std::vector<minhash_lsh_index::vector_u64> keys;
  keys.reserve(sketches.size());
  for (const auto& sketch: sketches) { keys.push_back(minhash_lsh_index::band_keys(sketch, num_bands)); }

  std::vector<size_t> parent(sketches.size());
  for (size_t i = 0; i < parent.size(); ++i) { parent[i] = i; }
  auto find = [&parent](size_t x) {
    while (parent[x] != x) { x = parent[x]; }
    return x;
  };

  for (size_t i = 0; i < sketches.size(); ++i) {
    for (size_t j = i + 1; j < sketches.size(); ++j) {
      bool candidate = false;
      for (uint16_t band = 0; band < num_bands; ++band) {
        if (keys[i][band] == keys[j][band]) { candidate = true; break; }
      }
      if (candidate && sketches[i].jaccard(sketches[j]) >= threshold) {
        const size_t root_i = find(i);
        const size_t root_j = find(j);
        if (root_i != root_j) { parent[std::max(root_i, root_j)] = std::min(root_i, root_j); }
      }
    }
  }

  // each root is the smallest id of its component, so ascending roots order the
  // clusters by their smallest id, and ascending ids keep each cluster sorted
  std::vector<std::vector<uint64_t>> components(sketches.size());
  for (size_t i = 0; i < sketches.size(); ++i) { components[find(i)].push_back(i); }
  std::vector<std::vector<uint64_t>> clusters;
  for (auto& component: components) {
    if (component.size() >= 2) { clusters.push_back(std::move(component)); }
  }
  return clusters;
}

// a sketch of the items in the half-open ranges [first, second)
minhash_sketch make_sketch_from_ranges(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, uint16_t k) {
  auto sketch = minhash_sketch::builder().set_k(k).set_seed(DEFAULT_SEED).build();
  for (const auto& range: ranges) {
    for (uint64_t item = range.first; item < range.second; ++item) { sketch.update(item); }
  }
  return sketch;
}

// allocations that throwing_allocator makes before it throws std::bad_alloc; negative means no limit
int64_t allocations_left = -1;
// allocations of throwing_allocator that are not yet deallocated
int64_t live_allocations = 0;

template<typename T>
class throwing_allocator {
public:
  using value_type = T;
  throwing_allocator() = default;
  template<typename U>
  throwing_allocator(const throwing_allocator<U>&) {} // NOLINT(google-explicit-constructor): containers rebind allocators implicitly
  T* allocate(size_t n) {
    if (allocations_left == 0) { throw std::bad_alloc(); }
    if (allocations_left > 0) { --allocations_left; }
    T* p = static_cast<T*>(::operator new(n * sizeof(T)));
    ++live_allocations;
    return p;
  }
  void deallocate(T* p, size_t) {
    ::operator delete(p);
    --live_allocations;
  }
};

template<typename T, typename U>
bool operator==(const throwing_allocator<T>&, const throwing_allocator<U>&) { return true; }
template<typename T, typename U>
bool operator!=(const throwing_allocator<T>&, const throwing_allocator<U>&) { return false; }

} /* anonymous namespace */

TEST_CASE("minhash lsh: band keys", "[minhash_lsh]") {
  const auto sketch_a = make_sketch(0, 1000);
  const auto sketch_b = make_sketch(0, 1000);
  const auto sketch_c = make_sketch(0, 1000, 112, 123); // different seed

  // deterministic, identical sketches produce identical keys, one key per band
  const auto keys_a = minhash_lsh_index::band_keys(sketch_a, 14);
  REQUIRE(keys_a.size() == 14);
  REQUIRE(minhash_lsh_index::band_keys(sketch_a, 14) == keys_a);
  REQUIRE(minhash_lsh_index::band_keys(sketch_b, 14) == keys_a);
  REQUIRE(minhash_lsh_index::band_keys(sketch_c, 14) != keys_a);

  // num_bands validation: 0, non-divisor of k = 112, larger than k
  REQUIRE_THROWS_AS(minhash_lsh_index::band_keys(sketch_a, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::band_keys(sketch_a, 5), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::band_keys(sketch_a, 224), std::invalid_argument);

  // empty sketch
  const auto empty = minhash_sketch::builder().set_k(112).build();
  REQUIRE_THROWS_AS(minhash_lsh_index::band_keys(empty, 14), std::invalid_argument);
}

TEST_CASE("minhash lsh: band covers exactly its slot range", "[minhash_lsh]") {
  // reproduce the keys independently, pinning both the slice bounds and the seed + band
  // derivation: a consistent off-by-one in the slicing would survive the determinism tests
  const auto sketch = make_sketch(0, 200, 16);
  const auto& signature = sketch.get_signature();

  for (const uint16_t num_bands: {1, 2, 4, 16}) {
    const uint32_t rows = 16 / num_bands;
    const auto keys = minhash_lsh_index::band_keys(sketch, num_bands);
    REQUIRE(keys.size() == num_bands);
    for (uint16_t band = 0; band < num_bands; ++band) {
      REQUIRE(keys[band] == XXHash64::hash(signature.data() + band * rows, rows * sizeof(uint64_t),
          sketch.get_seed() + band));
    }
  }
}

TEST_CASE("minhash lsh: index validation", "[minhash_lsh]") {
  REQUIRE_THROWS_AS(minhash_lsh_index(0, 0.5), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index(14, 0.0), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index(14, -0.1), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index(14, 1.5), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index(14, std::numeric_limits<double>::quiet_NaN()),
      std::invalid_argument);
  minhash_lsh_index ok(14, 1.0); // threshold 1.0 is valid
  REQUIRE(ok.get_num_documents() == 0);
  REQUIRE(ok.get_duplicate_clusters().empty());

  minhash_lsh_index index(14, 0.8);
  index.add(1, make_sketch(0, 1000));
  // duplicate id
  REQUIRE_THROWS_AS(index.add(1, make_sketch(0, 1000)), std::invalid_argument);
  // mismatched k and seed on a later add
  REQUIRE_THROWS_AS(index.add(2, make_sketch(0, 1000, 224)), std::invalid_argument);
  REQUIRE_THROWS_AS(index.add(2, make_sketch(0, 1000, 112, 123)), std::invalid_argument);
  // empty sketch
  const auto empty = minhash_sketch::builder().set_k(112).build();
  REQUIRE_THROWS_AS(index.add(2, empty), std::invalid_argument);
  // k not divisible by num_bands
  minhash_lsh_index index6(6, 0.8);
  REQUIRE_THROWS_AS(index6.add(1, make_sketch(0, 1000)), std::invalid_argument);
  // query with mismatched k after adds
  REQUIRE_THROWS_AS(index.query_candidates(make_sketch(0, 1000, 224)), std::invalid_argument);
}

TEST_CASE("minhash lsh: exact duplicates cluster", "[minhash_lsh]") {
  minhash_lsh_index index(14, 0.9);
  index.add(1, make_sketch(0, 500));
  index.add(2, make_sketch(0, 500));      // identical content
  index.add(3, make_sketch(10000, 10500)); // unrelated
  REQUIRE(index.get_num_documents() == 3);

  const auto candidates = index.query_candidates(make_sketch(0, 500));
  REQUIRE(candidates == minhash_lsh_index::vector_u64{1, 2});

  const auto clusters = index.get_duplicate_clusters();
  REQUIRE(clusters.size() == 1);
  REQUIRE(clusters[0] == minhash_lsh_index::vector_u64{1, 2});
}

TEST_CASE("minhash lsh: s-curve statistics at 14 bands x 8 rows", "[minhash_lsh][minhash][stats]") {
  // P(candidate | J) = 1 - (1 - J^8)^14: ~0.9996 at J = 0.9, ~4e-5 at J = 0.2
  // exact binomial tails over 40 trials: P(high < 36) ~ 5e-12 and P(low > 3) ~ 2e-13,
  // both below the 5 SD rate (~6e-7), so the thresholds stay as they are
  const int num_trials = 40;
  int high_candidates = 0;
  int low_candidates = 0;
  for (int trial = 0; trial < num_trials; ++trial) {
    const uint64_t base = static_cast<uint64_t>(trial) * 1000000;
    const uint64_t seed = DEFAULT_SEED + trial;
    auto make = [&](uint64_t from, uint64_t to, uint64_t shared_to) {
      auto sketch = minhash_sketch::builder().set_k(112).set_seed(seed).build();
      for (uint64_t i = base; i < base + shared_to; ++i) { sketch.update(i); }
      for (uint64_t i = base + from; i < base + to; ++i) { sketch.update(i); }
      return sketch;
    };
    // J = 900 / 1000 = 0.9: 900 shared, 50 exclusive each
    const auto high_a = make(10000, 10050, 900);
    const auto high_b = make(20000, 20050, 900);
    const auto keys_high_a = minhash_lsh_index::band_keys(high_a, 14);
    const auto keys_high_b = minhash_lsh_index::band_keys(high_b, 14);
    for (int band = 0; band < 14; ++band) {
      if (keys_high_a[band] == keys_high_b[band]) { ++high_candidates; break; }
    }
    // J = 200 / 1000 = 0.2: 200 shared, 400 exclusive each
    const auto low_a = make(10000, 10400, 200);
    const auto low_b = make(20000, 20400, 200);
    const auto keys_low_a = minhash_lsh_index::band_keys(low_a, 14);
    const auto keys_low_b = minhash_lsh_index::band_keys(low_b, 14);
    for (int band = 0; band < 14; ++band) {
      if (keys_low_a[band] == keys_low_b[band]) { ++low_candidates; break; }
    }
  }
  REQUIRE(high_candidates >= 36); // expected ~40
  REQUIRE(low_candidates <= 3);   // expected ~0
}

TEST_CASE("minhash lsh: verification filters chance band collisions", "[minhash_lsh]") {
  // r = 1 rows per band makes band collisions common at moderate similarity,
  // so candidates appear that verification must then reject
  minhash_lsh_index index(8, 0.99);
  index.add(1, make_sketch(0, 1000, 8));
  index.add(2, make_sketch(500, 1500, 8)); // true J = 1/3

  const auto candidates = index.query_candidates(make_sketch(500, 1500, 8));
  REQUIRE(candidates.size() == 2); // both docs share a band with the query
  REQUIRE(index.get_duplicate_clusters().empty()); // but neither pair verifies at 0.99
}

TEST_CASE("minhash lsh: chain clustering is a transitive closure", "[minhash_lsh]") {
  // A ~ B and B ~ C above the threshold, A ~ C below it: one cluster {A, B, C}
  const auto sketch_a = make_sketch(0, 1000);
  const auto sketch_b = make_sketch(143, 1143);
  const auto sketch_c = make_sketch(286, 1286);
  const auto sketch_d = make_sketch(5000, 6000); // unrelated
  const double threshold = 0.65;
  // true J(A,B) = J(B,C) = 857/1143 ~ 0.75, true J(A,C) = 714/1286 ~ 0.56
  REQUIRE(sketch_a.jaccard(sketch_b) >= threshold);
  REQUIRE(sketch_b.jaccard(sketch_c) >= threshold);
  REQUIRE(sketch_a.jaccard(sketch_c) < threshold);

  minhash_lsh_index index(28, threshold); // 28 bands x 4 rows: P(candidate | 0.75) ~ 1
  index.add(10, sketch_a);
  index.add(11, sketch_b);
  index.add(12, sketch_c);
  index.add(13, sketch_d);

  const auto clusters = index.get_duplicate_clusters();
  REQUIRE(clusters.size() == 1);
  REQUIRE(clusters[0] == minhash_lsh_index::vector_u64{10, 11, 12});
}

TEST_CASE("minhash lsh: allocator", "[minhash_lsh]") {
  using index_test_alloc = minhash_lsh_index_alloc<test_allocator<uint64_t>>;
  using sketch_test_alloc = minhash_sketch_alloc<test_allocator<uint64_t>>;
  test_allocator_total_bytes = 0;
  test_allocator_net_allocations = 0;
  {
    index_test_alloc index(4, 0.8, test_allocator<uint64_t>(0));
    auto index_query_sketch = sketch_test_alloc::builder(test_allocator<uint64_t>(0)).set_k(16).build();
    for (uint64_t doc = 0; doc < 5; ++doc) {
      auto sketch = sketch_test_alloc::builder(test_allocator<uint64_t>(0)).set_k(16).build();
      for (uint64_t i = doc * 10; i < doc * 10 + 100; ++i) { sketch.update(i); }
      index.add(doc, sketch);
      if (doc == 0) { index_query_sketch = sketch; }
    }
    REQUIRE(index.get_num_documents() == 5);
    const auto clusters = index.get_duplicate_clusters();
    REQUIRE(!clusters.empty());
    const auto duplicates = index.query_duplicates(index_query_sketch);
    REQUIRE(std::count(duplicates.begin(), duplicates.end(), 0) == 1); // the self match
  }
  REQUIRE(test_allocator_total_bytes == 0);
  REQUIRE(test_allocator_net_allocations == 0);
}

TEST_CASE("minhash lsh: query duplicates filters the candidates by the threshold", "[minhash_lsh]") {
  // shifted ranges of 1000 items: neighbours have true J ~ 0.75, and the 4-row bands
  // make pairs two apart (true J ~ 0.56) candidates that do not verify at 0.65
  const double threshold = 0.65;
  minhash_lsh_index index(28, threshold);
  std::vector<minhash_sketch> stored;
  for (uint64_t id = 0; id < 10; ++id) {
    stored.push_back(make_sketch(143 * id, 143 * id + 1000));
    index.add(id, stored.back());
  }
  std::vector<minhash_sketch> queries(stored);
  queries.push_back(make_sketch(500, 1500)); // a query that is not in the index

  size_t num_rejected = 0;
  for (const auto& query: queries) {
    const auto candidates = index.query_candidates(query);
    minhash_lsh_index::vector_u64 expected;
    for (const uint64_t id: candidates) {
      if (query.jaccard(stored[id]) >= threshold) { expected.push_back(id); }
    }
    num_rejected += candidates.size() - expected.size();
    const auto duplicates = index.query_duplicates(query);
    REQUIRE(duplicates == expected);
    REQUIRE(std::is_sorted(duplicates.begin(), duplicates.end()));
    REQUIRE(std::adjacent_find(duplicates.begin(), duplicates.end()) == duplicates.end());
  }
  REQUIRE(num_rejected > 0); // the filter rejected some candidates
}

TEST_CASE("minhash lsh: query duplicates agrees with the clusters", "[minhash_lsh]") {
  const double threshold = 0.65;
  minhash_lsh_index index(28, threshold);
  for (uint64_t id = 0; id < 10; ++id) { index.add(id, make_sketch(143 * id, 143 * id + 1000)); }
  index.add(10, make_sketch(100000, 101000)); // unrelated
  const auto clusters = index.get_duplicate_clusters();
  REQUIRE(!clusters.empty());

  for (uint64_t id = 0; id <= 10; ++id) {
    const auto query = id < 10 ? make_sketch(143 * id, 143 * id + 1000) : make_sketch(100000, 101000);
    const auto duplicates = index.query_duplicates(query);
    REQUIRE(std::count(duplicates.begin(), duplicates.end(), id) == 1); // the self match
    if (duplicates.size() == 1) { continue; } // only the self match, the id may be in no cluster
    const auto cluster = std::find_if(clusters.begin(), clusters.end(),
        [id](const minhash_lsh_index::vector_u64& c) { return std::binary_search(c.begin(), c.end(), id); });
    REQUIRE(cluster != clusters.end());
    for (const uint64_t other: duplicates) {
      REQUIRE(std::binary_search(cluster->begin(), cluster->end(), other));
    }
  }
}

TEST_CASE("minhash lsh: query duplicates on an empty index", "[minhash_lsh]") {
  minhash_lsh_index index(14, 0.8);
  REQUIRE(index.query_duplicates(make_sketch(0, 1000)).empty());
}

TEST_CASE("minhash lsh: query duplicates self match", "[minhash_lsh]") {
  // threshold 1.0: only an estimate of exactly 1.0 verifies
  minhash_lsh_index index(14, 1.0);
  const auto sketch = make_sketch(0, 1000);
  index.add(7, sketch);
  index.add(8, make_sketch(5000, 6000));
  REQUIRE(index.query_duplicates(sketch) == minhash_lsh_index::vector_u64{7});
}

TEST_CASE("minhash lsh: query duplicates keeps an estimate equal to the threshold", "[minhash_lsh]") {
  // k = 128 and 128 bands of 1 row: one matching slot makes a candidate, so verification
  // alone decides. Find shifts whose estimates are exactly 64/128 and 63/128.
  const uint16_t k = 128;
  const double threshold = 0.5;
  const auto base = make_sketch(0, 1000, k);
  uint64_t shift_at = 0;
  uint64_t shift_below = 0;
  for (uint64_t shift = 1; shift < 1000 && (shift_at == 0 || shift_below == 0); ++shift) {
    const double estimate = base.jaccard(make_sketch(shift, shift + 1000, k));
    if (shift_at == 0 && estimate == 64.0 / 128) { shift_at = shift; }
    if (shift_below == 0 && estimate == 63.0 / 128) { shift_below = shift; }
  }
  REQUIRE(shift_at != 0);
  REQUIRE(shift_below != 0);

  minhash_lsh_index index(128, threshold);
  index.add(1, make_sketch(shift_at, shift_at + 1000, k));
  index.add(2, make_sketch(shift_below, shift_below + 1000, k));
  REQUIRE(index.query_candidates(base) == minhash_lsh_index::vector_u64{1, 2});
  REQUIRE(index.query_duplicates(base) == minhash_lsh_index::vector_u64{1});
}

TEST_CASE("minhash lsh: query duplicates validation", "[minhash_lsh]") {
  const auto empty = minhash_sketch::builder().set_k(112).build();
  // k not divisible by num_bands, on an empty index
  minhash_lsh_index index6(6, 0.8);
  REQUIRE_THROWS_AS(index6.query_candidates(make_sketch(0, 1000)), std::invalid_argument);
  REQUIRE_THROWS_AS(index6.query_duplicates(make_sketch(0, 1000)), std::invalid_argument);
  // empty sketch, on an empty index and after an add
  minhash_lsh_index index(14, 0.8);
  REQUIRE_THROWS_AS(index.query_candidates(empty), std::invalid_argument);
  REQUIRE_THROWS_AS(index.query_duplicates(empty), std::invalid_argument);
  index.add(1, make_sketch(0, 1000));
  REQUIRE_THROWS_AS(index.query_candidates(empty), std::invalid_argument);
  REQUIRE_THROWS_AS(index.query_duplicates(empty), std::invalid_argument);
  // mismatched k and seed after adds
  REQUIRE_THROWS_AS(index.query_candidates(make_sketch(0, 1000, 224)), std::invalid_argument);
  REQUIRE_THROWS_AS(index.query_duplicates(make_sketch(0, 1000, 224)), std::invalid_argument);
  REQUIRE_THROWS_AS(index.query_candidates(make_sketch(0, 1000, 112, 123)), std::invalid_argument);
  REQUIRE_THROWS_AS(index.query_duplicates(make_sketch(0, 1000, 112, 123)), std::invalid_argument);
}

TEST_CASE("minhash lsh: a failed add leaves the index unchanged", "[minhash_lsh]") {
  using index_type = minhash_lsh_index_alloc<throwing_allocator<uint64_t>>;
  using sketch_type = minhash_sketch_alloc<throwing_allocator<uint64_t>>;
  auto build = [](uint64_t from, uint64_t to) -> sketch_type {
    auto sketch = sketch_type::builder().set_k(16).build();
    for (uint64_t i = from; i < to; ++i) { sketch.update(i); }
    return sketch;
  };
  const uint16_t num_bands = 8;
  const uint64_t new_id = 10;
  // the copy of document 0 reuses its buckets; the distinct sketch makes new buckets
  for (const auto& added: {build(0, 100), build(1000, 1100)}) {
    // each budget fails one allocation later, until add() has all the allocations it needs
    int64_t num_failures = 0;
    for (int64_t budget = 0; ; ++budget) {
      index_type index(num_bands, 0.8);
      for (uint64_t doc = 0; doc < 3; ++doc) { index.add(doc, build(doc * 200, doc * 200 + 100)); }
      const auto candidates_before = index.query_candidates(added);

      const int64_t live_before = live_allocations;
      allocations_left = budget;
      bool failed = false;
      try {
        index.add(new_id, added);
      } catch (const std::bad_alloc&) {
        failed = true;
      }
      allocations_left = -1;
      if (!failed) { break; }
      ++num_failures;
      REQUIRE(live_allocations == live_before); // no bucket or stored sketch is left behind
      REQUIRE(index.get_num_documents() == 3);
      REQUIRE(index.query_candidates(added) == candidates_before);

      index.add(new_id, added);
      REQUIRE(index.get_num_documents() == 4);
      const auto candidates = index.query_candidates(added);
      REQUIRE(std::count(candidates.begin(), candidates.end(), new_id) == 1);
    }
    // each band insert allocates at least once, so some budgets fail part of the way through the bands
    REQUIRE(num_failures > num_bands);
  }
}

TEST_CASE("minhash lsh: identical sketches cluster in linear time", "[minhash_lsh]") {
  const uint64_t num_copies = 100000;
  const auto sketch = make_sketch(0, 100, 16);
  minhash_lsh_index index(4, 0.9);
  for (uint64_t id = 0; id < num_copies; ++id) { index.add(id, sketch); }

  const auto start = std::chrono::steady_clock::now();
  const auto clusters = index.get_duplicate_clusters();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  REQUIRE(clusters.size() == 1);
  REQUIRE(clusters[0].size() == num_copies);
  for (uint64_t id = 0; id < num_copies; ++id) { REQUIRE(clusters[0][id] == id); }
#ifdef NDEBUG
  REQUIRE(elapsed < std::chrono::seconds(1));
#else
  (void) elapsed; // the time is checked only in an optimised build
#endif
}

TEST_CASE("minhash lsh: clusters match the reference on planted near-duplicates", "[minhash_lsh]") {
  const uint16_t k = 112;
  const uint16_t num_bands = 14;
  const double threshold = 0.8;
  const uint64_t num_unrelated = 1500;
  const uint64_t num_planted_bases = 100;

  auto build = [&](const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
    return make_sketch_from_ranges(ranges, k);
  };

  std::vector<minhash_sketch> sketches;
  sketches.reserve(num_unrelated + 5 * num_planted_bases);
  for (uint64_t i = 0; i < num_unrelated; ++i) { sketches.push_back(build({{1000 * i, 1000 * i + 100}})); }
  for (uint64_t c = 0; c < num_planted_bases; ++c) {
    const uint64_t base = 1000 * c;
    // two copies identical to id c (J = 1)
    sketches.push_back(build({{base, base + 100}}));
    sketches.push_back(build({{base, base + 100}}));
    // two copies identical to each other, J = 99/101 with id c. Matches with id c ~ Binomial(k, J):
    // mean 109.8, SD sqrt(k J (1 - J)) = 1.47, and verification needs 90, about 13 SD below the mean.
    // P(no candidate) = (1 - J^8)^14 = 2.4e-12.
    sketches.push_back(build({{base + 1, base + 100}, {10000000 + base, 10000000 + base + 1}}));
    sketches.push_back(build({{base + 1, base + 100}, {10000000 + base, 10000000 + base + 1}}));
    // J = 75/125 = 0.6 with id c, below the threshold
    sketches.push_back(build({{base + 25, base + 100}, {20000000 + base, 20000000 + base + 25}}));
  }
  REQUIRE(sketches.size() == 2000);

  minhash_lsh_index index(num_bands, threshold);
  for (size_t i = 0; i < sketches.size(); ++i) { index.add(i, sketches[i]); }

  const auto expected = reference_clusters(sketches, num_bands, threshold);
  // ids c, 1500 + 5c and 1501 + 5c are identical, and disjoint item sets have J = 0
  REQUIRE(expected.size() == num_planted_bases);
  for (const auto& cluster: expected) { REQUIRE(cluster.size() >= 3); }

  const auto clusters = index.get_duplicate_clusters();
  REQUIRE(clusters.size() == expected.size());
  for (size_t i = 0; i < clusters.size(); ++i) {
    REQUIRE(std::vector<uint64_t>(clusters[i].begin(), clusters[i].end()) == expected[i]);
  }
}

TEST_CASE("minhash lsh: get_candidate_probability", "[minhash_lsh]") {
  const uint16_t configs[][2] = {{1, 1}, {2, 1}, {2, 2}, {128, 1}, {128, 16}, {128, 32}, {128, 128}, {112, 14}};
  for (const auto& config: configs) {
    REQUIRE(minhash_lsh_index::get_candidate_probability(0.0, config[0], config[1]) == 0.0);
    REQUIRE(minhash_lsh_index::get_candidate_probability(1.0, config[0], config[1]) == 1.0);
  }
  // values that are exact in binary
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.5, 2, 1) == 0.25);
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.5, 2, 2) == 0.75);
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.5, 4, 2) == 0.4375);
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.25, 1, 1) == 0.25);
  // 1 - (1 - J^r)^b, computed separately in double precision
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.5, 128, 32) == Approx(0.8732112136229997).epsilon(1e-12));
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.7, 128, 16) == Approx(0.6132677123375208).epsilon(1e-12));
  REQUIRE(minhash_lsh_index::get_candidate_probability(0.3, 32, 8) == Approx(0.06299238131366247).epsilon(1e-12));
}

TEST_CASE("minhash lsh: suggest_num_bands", "[minhash_lsh]") {
  const uint16_t k = 128;
  const double p = 0.85;
  REQUIRE(minhash_lsh_index::suggest_num_bands(k, 0.5, p) == 32);
  REQUIRE(minhash_lsh_index::suggest_num_bands(k, 0.7, p) == 32);
  REQUIRE(minhash_lsh_index::suggest_num_bands(k, 0.9, p) == 16);

  // the returned b reaches p, and each smaller divisor of k does not
  const double thresholds[] = {0.5, 0.7, 0.9};
  for (const double t: thresholds) {
    const uint16_t b = minhash_lsh_index::suggest_num_bands(k, t, p);
    REQUIRE(k % b == 0);
    REQUIRE(minhash_lsh_index::get_candidate_probability(t, k, b) >= p);
    for (uint16_t smaller = 1; smaller < b; ++smaller) {
      if (k % smaller != 0) { continue; }
      REQUIRE(minhash_lsh_index::get_candidate_probability(t, k, smaller) < p);
    }
  }

  // t = 1 gives a candidate probability of 1 at b = 1
  REQUIRE(minhash_lsh_index::suggest_num_bands(k, 1.0, p) == 1);
  REQUIRE(minhash_lsh_index::suggest_num_bands(1, 1.0, p) == 1);

  // no b reaches p: 1 - (1 - t)^k = 1 - 0.9^4 = 0.3439 < 0.85 at b = k
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(4, 0.1, p), std::invalid_argument);
  // b = k reaches p: 1 - 0.5^4 = 0.9375, and b = 2 gives 0.4375
  REQUIRE(minhash_lsh_index::suggest_num_bands(4, 0.5, p) == 4);
}

TEST_CASE("minhash lsh: sizing helpers reject invalid arguments", "[minhash_lsh]") {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  // jaccard in [0, 1]
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(-0.01, 128, 16), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(1.01, 128, 16), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(inf, 128, 16), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(nan, 128, 16), std::invalid_argument);

  // num_hashes at least 1
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(0.5, 0, 1), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(0, 0.5, 0.85), std::invalid_argument);

  // num_bands at least 1, not more than k, and divides k
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(0.5, 128, 0), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(0.5, 128, 256), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::get_candidate_probability(0.5, 128, 3), std::invalid_argument);
  // the same messages as band_keys()
  REQUIRE_THROWS_WITH(minhash_lsh_index::get_candidate_probability(0.5, 128, 0),
      "num_bands must be at least 1");
  REQUIRE_THROWS_WITH(minhash_lsh_index::get_candidate_probability(0.5, 128, 256),
      "num_bands 256 must not exceed k 128");
  REQUIRE_THROWS_WITH(minhash_lsh_index::get_candidate_probability(0.5, 128, 3),
      "num_bands 3 must divide k 128 evenly");

  // jaccard_threshold in (0, 1]
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, 0.0, 0.85), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, -0.5, 0.85), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, 1.01, 0.85), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, nan, 0.85), std::invalid_argument);

  // target_probability in (0, 1)
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, 0.5, 0.0), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, 0.5, 1.0), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, 0.5, -0.1), std::invalid_argument);
  REQUIRE_THROWS_AS(minhash_lsh_index::suggest_num_bands(128, 0.5, nan), std::invalid_argument);
}

} /* namespace datasketches */
