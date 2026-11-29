# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

add_executable(minhash_test)

target_link_libraries(minhash_test minhash common_test_lib)

set_target_properties(minhash_test PROPERTIES
  CXX_STANDARD_REQUIRED YES
)

add_test(
  NAME minhash_test
  COMMAND minhash_test
)

target_sources(minhash_test
  PRIVATE
    minhash_sketch_test.cpp
    minhash_sketch_vectors_test.cpp
    minhash_sketch_serde_test.cpp
    minhash_sketch_stats_test.cpp
    minhash_lsh_test.cpp
)

if (GENERATE)
target_sources(minhash_test
  PRIVATE
    minhash_sketch_serialize_for_java.cpp
)
endif()
