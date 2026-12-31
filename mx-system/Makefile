CXX ?= g++
CXXFLAGS ?= -O2 -g0
FLAGS = -std=c++17 -Wall -Wextra -Wpedantic -Isrc -I../native/include
HEADERS = $(wildcard src/*.hpp src/laplace/*.hpp) ../native/include/mundo_x/mxlang.hpp
.PHONY: all test bench clean
all: build/mxc
build:
	mkdir -p $@
build/mxc: src/main.cpp $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(FLAGS) $< -o $@
build/%: tests/%.cpp $(HEADERS) | build
	$(CXX) $(CXXFLAGS) $(FLAGS) $< -o $@
test: all build/syntax build/reference build/paths build/composer build/sparse
	build/syntax
	build/reference
	build/paths
	build/composer
	build/sparse
	bash tests/check.sh
bench: all
	bash tests/bench.sh
clean:
	rm -rf build
