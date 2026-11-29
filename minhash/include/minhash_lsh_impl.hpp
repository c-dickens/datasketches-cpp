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

#ifndef MINHASH_LSH_IMPL_HPP_
#define MINHASH_LSH_IMPL_HPP_

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "xxhash64.h"

namespace datasketches {

template<typename A>
minhash_lsh_index_alloc<A>::minhash_lsh_index_alloc(uint16_t num_bands, double jaccard_threshold,
    const A& allocator):
num_bands_(num_bands),
threshold_(jaccard_threshold),
allocator_(allocator),
bands_(num_bands, bucket_map(0, std::hash<uint64_t>(), std::equal_to<uint64_t>(),
    typename bucket_map::allocator_type(allocator)),
    typename std::vector<bucket_map, rebind_alloc<bucket_map>>::allocator_type(allocator)),
sketches_(0, std::hash<uint64_t>(), std::equal_to<uint64_t>(),
    typename sketch_map::allocator_type(allocator))
{
  if (num_bands == 0) { throw std::invalid_argument("num_bands must be at least 1"); }
  // the negated comparison also rejects NaN
  if (!(jaccard_threshold > 0.0) || jaccard_threshold > 1.0) {
    throw std::invalid_argument("jaccard_threshold must be in (0, 1]");
  }
}

template<typename A>
auto minhash_lsh_index_alloc<A>::band_keys(const sketch_type& sketch, uint16_t num_bands) -> vector_u64 {
  const uint32_t k = sketch.get_num_hashes();
  check_num_bands(num_bands, k);
  if (sketch.is_empty()) { throw std::invalid_argument("cannot compute band keys of an empty sketch"); }
  const uint32_t rows = k / num_bands;
  vector_u64 keys(sketch.get_signature().get_allocator());
  keys.reserve(num_bands);
  for (uint16_t band = 0; band < num_bands; ++band) {
    keys.push_back(XXHash64::hash(sketch.get_signature().data() + static_cast<size_t>(band) * rows,
        rows * sizeof(uint64_t), sketch.get_seed() + band));
  }
  return keys;
}

template<typename A>
double minhash_lsh_index_alloc<A>::get_candidate_probability(double jaccard, uint16_t num_hashes,
    uint16_t num_bands) {
  // the negated comparison also rejects NaN
  if (!(jaccard >= 0.0 && jaccard <= 1.0)) { throw std::invalid_argument("jaccard must be in [0, 1]"); }
  if (num_hashes == 0) { throw std::invalid_argument("num_hashes must be at least 1"); }
  check_num_bands(num_bands, num_hashes);
  const auto rows = static_cast<double>(num_hashes / num_bands);
  return 1.0 - std::pow(1.0 - std::pow(jaccard, rows), static_cast<double>(num_bands));
}

template<typename A>
uint16_t minhash_lsh_index_alloc<A>::suggest_num_bands(uint16_t num_hashes, double jaccard_threshold,
    double target_probability) {
  if (num_hashes == 0) { throw std::invalid_argument("num_hashes must be at least 1"); }
  // the negated comparisons also reject NaN
  if (!(jaccard_threshold > 0.0 && jaccard_threshold <= 1.0)) {
    throw std::invalid_argument("jaccard_threshold must be in (0, 1]");
  }
  if (!(target_probability > 0.0 && target_probability < 1.0)) {
    throw std::invalid_argument("target_probability must be in (0, 1)");
  }
  for (uint32_t num_bands = 1; num_bands <= num_hashes; ++num_bands) {
    if (num_hashes % num_bands != 0) { continue; }
    const auto bands = static_cast<uint16_t>(num_bands);
    if (get_candidate_probability(jaccard_threshold, num_hashes, bands) >= target_probability) {
      return bands;
    }
  }
  throw std::invalid_argument("no num_bands that divides k " + std::to_string(num_hashes)
      + " reaches target_probability at jaccard_threshold");
}

template<typename A>
void minhash_lsh_index_alloc<A>::add(uint64_t id, const sketch_type& sketch) {
  check_compatible(sketch);
  if (sketches_.find(id) != sketches_.end()) {
    throw std::invalid_argument("id already in the index: " + std::to_string(id));
  }
  const auto keys = band_keys(sketch, num_bands_); // validates divisibility and non-empty
  sketches_.emplace(id, sketch);
  // if a band insert throws, undo the earlier band inserts and the stored sketch, so a
  // failed add leaves the index unchanged; the undo steps do not allocate or throw
  uint16_t band = 0;
  try {
    for (; band < num_bands_; ++band) {
      auto result = bands_[band].emplace(keys[band], vector_u64(allocator_));
      result.first->second.push_back(id);
    }
  } catch (...) {
    for (uint16_t done = 0; done <= band; ++done) {
      const auto it = bands_[done].find(keys[done]);
      if (it == bands_[done].end()) { continue; } // the failed band's emplace threw
      if (done < band) { it->second.pop_back(); } // the id is the last element of its bucket
      if (it->second.empty()) { bands_[done].erase(it); } // a new bucket of the failed band stays empty
    }
    sketches_.erase(id);
    throw;
  }
}

template<typename A>
auto minhash_lsh_index_alloc<A>::query_candidates(const sketch_type& sketch) const -> vector_u64 {
  check_compatible(sketch);
  const auto keys = band_keys(sketch, num_bands_);
  vector_u64 result(allocator_);
  for (uint16_t band = 0; band < num_bands_; ++band) {
    const auto it = bands_[band].find(keys[band]);
    if (it != bands_[band].end()) {
      result.insert(result.end(), it->second.begin(), it->second.end());
    }
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

template<typename A>
auto minhash_lsh_index_alloc<A>::query_duplicates(const sketch_type& sketch) const -> vector_u64 {
  // query_candidates() validates the sketch and gives sorted, deduplicated ids that use
  // the allocator of the index; remove_if keeps the order
  vector_u64 result = query_candidates(sketch);
  result.erase(std::remove_if(result.begin(), result.end(), [this, &sketch](uint64_t id) {
    return !(sketch.jaccard(sketches_.at(id)) >= threshold_);
  }), result.end());
  return result;
}

template<typename A>
auto minhash_lsh_index_alloc<A>::get_duplicate_clusters() const -> vector_of_clusters {
  // sorted ids give deterministic cluster contents and ordering
  vector_u64 ids(allocator_);
  ids.reserve(sketches_.size());
  for (const auto& entry: sketches_) { ids.push_back(entry.first); }
  std::sort(ids.begin(), ids.end());

  using index_map = std::unordered_map<uint64_t, size_t, std::hash<uint64_t>,
      std::equal_to<uint64_t>, rebind_alloc<std::pair<const uint64_t, size_t>>>;
  index_map index_of(0, std::hash<uint64_t>(), std::equal_to<uint64_t>(),
      typename index_map::allocator_type(allocator_));
  for (size_t i = 0; i < ids.size(); ++i) { index_of.emplace(ids[i], i); }

  // union-find with path halving and union by size
  std::vector<size_t, rebind_alloc<size_t>> parent(ids.size(), 0, rebind_alloc<size_t>(allocator_));
  std::vector<size_t, rebind_alloc<size_t>> set_size(ids.size(), 1, rebind_alloc<size_t>(allocator_));
  for (size_t i = 0; i < parent.size(); ++i) { parent[i] = i; }
  auto find = [&parent](size_t x) {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  };

  auto join = [&find, &parent, &set_size](size_t a, size_t b) {
    size_t root_a = find(a);
    size_t root_b = find(b);
    if (root_a == root_b) { return; }
    if (set_size[root_a] < set_size[root_b]) { std::swap(root_a, root_b); }
    parent[root_b] = root_a;
    set_size[root_a] += set_size[root_b];
  };

  const rebind_alloc<size_t> reps_alloc(allocator_);
  std::vector<size_t, rebind_alloc<size_t>> reps(reps_alloc);
  for (const auto& band: bands_) {
    for (const auto& bucket: band) {
      const auto& members = bucket.second;
      // group the members with identical signatures: their J is 1 (the index stores only
      // non-empty sketches, and the threshold is at most 1), so each group joins one
      // cluster with no jaccard() call, and keeps one representative for the pair loop
      reps.clear();
      for (const uint64_t member: members) {
        const size_t pos = index_of.at(member);
        const auto& signature = sketches_.at(member).get_signature();
        bool grouped = false;
        for (const size_t rep: reps) {
          if (sketches_.at(ids[rep]).get_signature() == signature) {
            join(rep, pos);
            grouped = true;
            break;
          }
        }
        if (!grouped) { reps.push_back(pos); }
      }
      // the pair loop runs over one representative for each group of identical
      // signatures; a large bucket of distinct sketches stays quadratic (out of scope)
      for (size_t i = 0; i + 1 < reps.size(); ++i) {
        for (size_t j = i + 1; j < reps.size(); ++j) {
          if (find(reps[i]) == find(reps[j])) { continue; } // already linked, skip re-verification
          if (sketches_.at(ids[reps[i]]).jaccard(sketches_.at(ids[reps[j]])) >= threshold_) {
            join(reps[i], reps[j]);
          }
        }
      }
    }
  }

  const rebind_alloc<vector_u64> cluster_alloc(allocator_);
  vector_of_clusters clusters(cluster_alloc);
  using root_map = std::unordered_map<size_t, size_t, std::hash<size_t>,
      std::equal_to<size_t>, rebind_alloc<std::pair<const size_t, size_t>>>;
  root_map cluster_of_root(0, std::hash<size_t>(), std::equal_to<size_t>(),
      typename root_map::allocator_type(allocator_));
  for (size_t i = 0; i < ids.size(); ++i) {
    const size_t root = find(i);
    if (set_size[root] < 2) { continue; } // no verified duplicates
    auto result = cluster_of_root.emplace(root, clusters.size());
    if (result.second) { clusters.push_back(vector_u64(allocator_)); }
    clusters[result.first->second].push_back(ids[i]);
  }
  return clusters;
}

template<typename A>
size_t minhash_lsh_index_alloc<A>::get_num_documents() const {
  return sketches_.size();
}

template<typename A>
void minhash_lsh_index_alloc<A>::check_compatible(const sketch_type& sketch) const {
  if (sketches_.empty()) { return; }
  const auto& first = sketches_.begin()->second;
  if (sketch.get_num_hashes() != first.get_num_hashes() || sketch.get_seed() != first.get_seed()) {
    throw std::invalid_argument("sketch is incompatible with the index: k and seed must match earlier adds");
  }
}

template<typename A>
void minhash_lsh_index_alloc<A>::check_num_bands(uint16_t num_bands, uint32_t k) {
  if (num_bands == 0) { throw std::invalid_argument("num_bands must be at least 1"); }
  if (num_bands > k) {
    throw std::invalid_argument("num_bands " + std::to_string(num_bands)
        + " must not exceed k " + std::to_string(k));
  }
  if (k % num_bands != 0) {
    throw std::invalid_argument("num_bands " + std::to_string(num_bands)
        + " must divide k " + std::to_string(k) + " evenly");
  }
}

} /* namespace datasketches */

#endif
