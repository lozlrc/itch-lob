CXX      ?= clang++
CXXFLAGS ?= -O3 -std=c++20 -Wall -Wextra -DNDEBUG

all: itchlob genitch

itchlob: src/main.cpp src/engine.hpp src/book.hpp src/flat_hash.hpp src/itch.hpp
	$(CXX) $(CXXFLAGS) -o $@ src/main.cpp

genitch: tools/gen_synth.cpp
	$(CXX) $(CXXFLAGS) -o $@ tools/gen_synth.cpp

test: tests/test_book.cpp src/engine.hpp src/book.hpp src/flat_hash.hpp src/itch.hpp
	@mkdir -p build
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -Isrc -o build/tests tests/test_book.cpp
	./build/tests

clean:
	rm -f itchlob genitch
	rm -rf build

.PHONY: all test clean
