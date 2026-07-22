# Plain-make build (no cmake needed). `make` builds bin/cluster-sim and
# bin/test_basic; `make test` runs the tests.
CXX      ?= clang++
CXXFLAGS ?= -std=c++20 -O3 -Wall -Wextra
LDLIBS   := -lz

SRCS  := src/policy.cc src/metrics.cc src/workload.cc src/sim.cc
OBJS  := $(SRCS:src/%.cc=build/%.o)
HDRS  := $(wildcard src/*.h)

all: bin/cluster-sim bin/test_basic bin/evolve

build bin:
	mkdir -p $@

build/%.o: src/%.cc $(HDRS) | build
	$(CXX) $(CXXFLAGS) -Isrc -c $< -o $@

bin/cluster-sim: src/main.cc $(OBJS) $(HDRS) | bin
	$(CXX) $(CXXFLAGS) -Isrc src/main.cc $(OBJS) $(LDLIBS) -o $@

bin/test_basic: tests/test_basic.cc $(OBJS) $(HDRS) | bin
	$(CXX) $(CXXFLAGS) -Isrc tests/test_basic.cc $(OBJS) $(LDLIBS) -o $@

bin/evolve: src/evolve.cc $(OBJS) $(HDRS) | bin
	$(CXX) $(CXXFLAGS) -Isrc src/evolve.cc $(OBJS) $(LDLIBS) -o $@

test: bin/test_basic
	./bin/test_basic

clean:
	rm -rf build bin

.PHONY: all test clean
