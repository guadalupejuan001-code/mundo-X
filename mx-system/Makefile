CXX ?= g++
CXXFLAGS ?= -O2 -g0
FLAGS = -pthread -std=c++17 -Wall -Wextra -Wpedantic -Isrc -I../native/include
HEADERS = $(wildcard src/*.hpp src/laplace/*.hpp src/arm64/*.hpp) ../native/include/mundo_x/mxlang.hpp
# Different compiler sources never share a serialized MXIR cache.
BUILD_ID = $(shell cat src/main.cpp $(HEADERS) | sha256sum | cut -c1-32)
.PHONY: all test bench clean
all: build/mxc build/mx
build:
	mkdir -p $@
# Native, self-contained startup for standard ARM64 builds. The extended
# driver retains the LLVM and optional persistent cache dependencies.
MX_EXEFLAGS ?= -static-pie
build/mx: src/driver.cpp src/main.cpp $(HEADERS) Makefile | build
	$(CXX) $(CXXFLAGS) $(FLAGS) $(MX_EXEFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections $< -o $@.tmp.$$$$ && mv $@.tmp.$$$$ $@
build/mxc: src/main.cpp src/driver.cpp $(HEADERS) Makefile | build
	$(CXX) $(CXXFLAGS) $(FLAGS) -DMX_BUILD_ID='"$(BUILD_ID)"' $< -lcrypto -o $@.tmp.$$$$ && mv $@.tmp.$$$$ $@
build/%: tests/%.cpp $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(FLAGS) $< -o $@
test: all build/a64_units build/syntax build/reference build/paths build/composer build/sparse build/reader
	build/a64_units
	build/syntax
	build/reference
	build/paths
	build/composer
	build/sparse
	build/reader
	python3 tests/pipeline.py
	python3 tests/native_cache.py
	python3 tests/a64_cli.py
	python3 tests/session.py
	python3 tests/results.py
	bash tests/direct.sh
	bash tests/check.sh
	bash tests/a64_regression.sh
bench: all
	bash tests/cold_ci.sh
	python3 tests/session_bench.py
	bash tests/direct.sh bench
	bash tests/bench.sh
	python3 tests/pipeline_bench.py
	python3 tests/native_cache.py --bench
clean:
	rm -rf build
