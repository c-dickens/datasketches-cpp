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

// Deduplication example for DEPLOYMENT.md (MH-37): 6 texts, and texts 1 and 4 are near-copies.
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
