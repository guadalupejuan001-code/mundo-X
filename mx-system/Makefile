CXX ?= g++
CXXFLAGS ?= -O2 -g0
FLAGS = -pthread -std=c++17 -Wall -Wextra -Wpedantic -Isrc -I../native/include
HEADERS = $(wildcard src/*.hpp src/laplace/*.hpp) ../native/include/mundo_x/mxlang.hpp
# Different compiler sources never share a serialized MXIR cache.
BUILD_ID = $(shell cat src/main.cpp $(HEADERS) | sha256sum | cut -c1-32)
.PHONY: all test bench clean
all: build/mxc
build:
	mkdir -p $@
build/mxc: src/main.cpp $(HEADERS) Makefile | build
	$(CXX) $(CXXFLAGS) $(FLAGS) -DMX_BUILD_ID='"$(BUILD_ID)"' $< -lcrypto -o $@.tmp.$$$$ && mv $@.tmp.$$$$ $@
build/%: tests/%.cpp $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(FLAGS) $< -o $@
test: all build/syntax build/reference build/paths build/composer build/sparse build/reader
	build/syntax
	build/reference
	build/paths
	build/composer
	build/sparse
	build/reader
	python3 tests/pipeline.py
	python3 tests/native_cache.py
	bash tests/check.sh
bench: all
	bash tests/bench.sh
	python3 tests/pipeline_bench.py
	python3 tests/native_cache.py --bench
clean:
	rm -rf build
