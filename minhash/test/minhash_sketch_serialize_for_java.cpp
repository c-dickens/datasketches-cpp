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

// Writes .sk files of the MinHash sketch for other language implementations
// to read. Built only with the CMake option GENERATE, as in theta. The repo
// does not commit the files that these tests write.

#include <cstdint>
#include <fstream>
#include <string>

#include <catch2/catch.hpp>

#include "minhash_sketch.hpp"

namespace datasketches {

TEST_CASE("minhash sketch generate", "[serialize_for_java]") {
  const uint16_t k = 128;
  const uint64_t n_arr[] = {0, 1, 10, 100, 1000, 10000, 100000, 1000000};
  for (const uint64_t n: n_arr) {
    auto sketch = minhash_sketch::builder().set_k(k).build();
    for (uint64_t i = 0; i < n; ++i) {
      sketch.update(i);
    }
    REQUIRE(sketch.is_empty() == (n == 0));
    const std::string name = "minhash_k128_n" + std::to_string(n) + "_cpp.sk";
    {
      std::ofstream os(name, std::ios::binary);
      sketch.serialize(os);
      REQUIRE(os.good());
    }
    // self check: read the file back
    std::ifstream is(name, std::ios::binary);
    REQUIRE(is.good());
    const auto copy = minhash_sketch::deserialize(is);
    REQUIRE(copy.get_num_hashes() == k);
    REQUIRE(copy.is_empty() == (n == 0));
    REQUIRE(copy.get_signature() == sketch.get_signature());
  }
}

} /* namespace datasketches */
