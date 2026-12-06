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

# Fork-only project for the MinHash demos. It is separate from the root
# CMakeLists.txt, and it builds against the in-tree library. Upstream PRs leave
# scripts/ out. The demos may use C++17.
#
#   cmake -S scripts/minhash -B scripts/minhash/build -DCMAKE_BUILD_TYPE=Release
#   cmake --build scripts/minhash/build -j
#   ctest --test-dir scripts/minhash/build --no-tests=error --output-on-failure

cmake_minimum_required(VERSION 3.16.0)
project(minhash_demos LANGUAGES CXX)

# The in-tree library. Its own tests are not needed here.
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../.. ${CMAKE_CURRENT_BINARY_DIR}/datasketches EXCLUDE_FROM_ALL)

if (MSVC)
  set(DEMO_WARNINGS /W4)
else()
  set(DEMO_WARNINGS -Wall -Wextra -pedantic)
endif()

add_library(news20 STATIC src/loader.cpp)
target_include_directories(news20 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(news20 PUBLIC cxx_std_17)
target_compile_options(news20 PRIVATE ${DEMO_WARNINGS})
target_link_libraries(news20 PUBLIC datasketches common)

add_executable(news20_stats src/news20_stats.cpp)
target_link_libraries(news20_stats PRIVATE news20)
target_compile_options(news20_stats PRIVATE ${DEMO_WARNINGS})

add_library(demo STATIC src/demo.cpp src/full_check.cpp)
target_include_directories(demo PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(demo PUBLIC cxx_std_17)
target_compile_options(demo PRIVATE ${DEMO_WARNINGS})
target_link_libraries(demo PUBLIC datasketches common news20)

add_executable(minhash_20news src/minhash_20news.cpp)
target_link_libraries(minhash_20news PRIVATE demo)
target_compile_options(minhash_20news PRIVATE ${DEMO_WARNINGS})

add_executable(lsh_20news src/lsh_20news.cpp)
target_link_libraries(lsh_20news PRIVATE demo)
target_compile_options(lsh_20news PRIVATE ${DEMO_WARNINGS})

add_executable(lsh_20news_full src/lsh_20news_full.cpp)
target_link_libraries(lsh_20news_full PRIVATE demo)
target_compile_options(lsh_20news_full PRIVATE ${DEMO_WARNINGS})

add_executable(lsh_reuters_full src/lsh_reuters_full.cpp)
target_link_libraries(lsh_reuters_full PRIVATE demo)
target_compile_options(lsh_reuters_full PRIVATE ${DEMO_WARNINGS})

# The deduplication example of DEPLOYMENT.md (MH-37).
add_executable(dedup_example dedup_example.cpp)
target_compile_features(dedup_example PRIVATE cxx_std_17)
target_compile_options(dedup_example PRIVATE ${DEMO_WARNINGS})
target_link_libraries(dedup_example PRIVATE datasketches common)

# The characterisation harness (MH-16). The TSV metadata records the commit, the compiler and
# the flags. The commit is read at configure time, so reconfigure before a run.
execute_process(COMMAND git rev-parse HEAD
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
  OUTPUT_VARIABLE CHARACTERISE_GIT_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if (NOT CHARACTERISE_GIT_COMMIT)
  set(CHARACTERISE_GIT_COMMIT unknown)
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" CHARACTERISE_BUILD_TYPE)
string(STRIP "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${CHARACTERISE_BUILD_TYPE}}" CHARACTERISE_BUILD_FLAGS)

add_library(characterise STATIC src/common.cpp src/accuracy_j.cpp src/accuracy_n.cpp src/lsh_accuracy.cpp src/speed.cpp
  src/lsh_performance.cpp)
target_include_directories(characterise PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(characterise PUBLIC cxx_std_17)
target_compile_options(characterise PRIVATE ${DEMO_WARNINGS})
target_compile_definitions(characterise PRIVATE
  CHARACTERISE_GIT_COMMIT="${CHARACTERISE_GIT_COMMIT}"
  CHARACTERISE_COMPILER="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}"
  CHARACTERISE_BUILD_FLAGS="${CHARACTERISE_BUILD_FLAGS}")
target_link_libraries(characterise PUBLIC datasketches common)

add_executable(minhash_characterise src/characterise.cpp)
target_link_libraries(minhash_characterise PRIVATE characterise)
target_compile_options(minhash_characterise PRIVATE ${DEMO_WARNINGS})

include(CTest)
if (BUILD_TESTING)
  include(FetchContent)
  FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2
    GIT_TAG        v2.13.9
  )
  FetchContent_MakeAvailable(Catch2)

  add_executable(news20_test test/loader_test.cpp)
  target_link_libraries(news20_test PRIVATE news20 Catch2::Catch2)
  target_compile_options(news20_test PRIVATE ${DEMO_WARNINGS})
  add_test(NAME news20_test COMMAND news20_test)

  add_executable(demo_test test/demo_test.cpp)
  target_link_libraries(demo_test PRIVATE demo Catch2::Catch2)
  target_compile_options(demo_test PRIVATE ${DEMO_WARNINGS})
  add_test(NAME demo_test COMMAND demo_test)

  add_executable(characterise_test test/characterise_test.cpp)
  target_link_libraries(characterise_test PRIVATE characterise Catch2::Catch2)
  target_compile_options(characterise_test PRIVATE ${DEMO_WARNINGS})
  add_test(NAME characterise_test COMMAND characterise_test)

  # The example must keep every text except the near-copy 4 of text 1.
  add_test(NAME dedup_example COMMAND dedup_example)
  set_tests_properties(dedup_example PROPERTIES PASS_REGULAR_EXPRESSION "cluster: 1 4\nkept: 0 1 2 3 5\n")
endif()
