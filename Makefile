CXX      ?= clang++
CXXFLAGS ?= -O3 -std=c++20 -Wall -Wextra -DNDEBUG

all: itchlob genitch

itchlob: src/main.cpp src/engine.hpp src/book.hpp src/flat_hash.hpp src/itch.hpp
	$(CXX) $(CXXFLAGS) -o $@ src/main.cpp

genitch: tools/gen_synth.cpp
	$(CXX) $(CXXFLAGS) -o $@ tools/gen_synth.cpp

# Unit tests under ASan + UBSan.
HDRS = src/engine.hpp src/book.hpp src/flat_hash.hpp src/itch.hpp src/ring.hpp \
       src/signal.hpp src/exec.hpp
test: tests/test_book.cpp tests/test_ring.cpp tests/test_pipeline.cpp $(HDRS)
	@mkdir -p build
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -Isrc -o build/tests tests/test_book.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -Isrc -o build/test_ring tests/test_ring.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -Isrc -o build/test_pipeline tests/test_pipeline.cpp
	./build/tests
	./build/test_ring
	./build/test_pipeline

# Ring stress under ThreadSanitizer (mutually exclusive with ASan, so it gets
# its own target). This is what certifies the acquire/release annotations.
tsan: tests/test_ring.cpp src/ring.hpp
	@mkdir -p build
	$(CXX) -std=c++20 -O1 -g -fsanitize=thread -Isrc -o build/test_ring_tsan tests/test_ring.cpp
	./build/test_ring_tsan

clean:
	rm -f itchlob genitch
	rm -rf build

.PHONY: all test tsan clean
