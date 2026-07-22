cmake_minimum_required(VERSION 3.16)
project(cluster_sim CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3")

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

add_library(simcore STATIC
  src/policy.cc
  src/metrics.cc
  src/workload.cc
  src/sim.cc)
target_include_directories(simcore PUBLIC src)
target_link_libraries(simcore PUBLIC ZLIB::ZLIB Threads::Threads)

add_executable(cluster-sim src/main.cc)
target_link_libraries(cluster-sim PRIVATE simcore)

add_executable(evolve src/evolve.cc)
target_link_libraries(evolve PRIVATE simcore)

enable_testing()
add_executable(test_basic tests/test_basic.cc)
target_link_libraries(test_basic PRIVATE simcore)
add_test(NAME basic COMMAND test_basic)
