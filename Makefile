CXX      ?= clang++
CXXFLAGS ?= -O3 -std=c++20 -Wall -Wextra -DNDEBUG

all: itchlob pipeline backtest udp_replay bench_ring genitch

itchlob: src/main.cpp src/engine.hpp src/book.hpp src/flat_hash.hpp src/itch.hpp src/cli.hpp
	$(CXX) $(CXXFLAGS) -o $@ src/main.cpp

pipeline: src/pipeline_main.cpp src/pipeline.hpp src/engine.hpp src/book.hpp \
          src/flat_hash.hpp src/itch.hpp src/ring.hpp src/signal.hpp src/exec.hpp src/hist.hpp src/cli.hpp
	$(CXX) $(CXXFLAGS) -o $@ src/pipeline_main.cpp

backtest: src/backtest_main.cpp src/sim.hpp src/maker.hpp src/engine.hpp src/book.hpp \
          src/flat_hash.hpp src/itch.hpp src/cli.hpp
	$(CXX) $(CXXFLAGS) -o $@ src/backtest_main.cpp

udp_replay: tools/udp_replay.cpp $(wildcard src/*.hpp)
	$(CXX) $(CXXFLAGS) -o $@ tools/udp_replay.cpp -pthread

bench_ring: tools/bench_ring.cpp src/ring.hpp src/engine.hpp
	$(CXX) $(CXXFLAGS) -o $@ tools/bench_ring.cpp

genitch: tools/gen_synth.cpp
	$(CXX) $(CXXFLAGS) -o $@ tools/gen_synth.cpp

# Unit tests under ASan + UBSan.
HDRS = src/engine.hpp src/book.hpp src/flat_hash.hpp src/itch.hpp src/ring.hpp \
       src/signal.hpp src/exec.hpp src/hist.hpp src/pipeline.hpp src/cli.hpp src/sim.hpp src/maker.hpp \
       src/mold.hpp src/ouch.hpp src/oms.hpp src/gateway.hpp
test: tests/test_book.cpp tests/test_ring.cpp tests/test_pipeline.cpp tests/test_robust.cpp \
      tests/test_sim.cpp tests/test_mold.cpp tests/test_oms.cpp $(HDRS)
	@mkdir -p build
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/tests tests/test_book.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/test_ring tests/test_ring.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/test_pipeline tests/test_pipeline.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/test_robust tests/test_robust.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/test_sim tests/test_sim.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/test_mold tests/test_mold.cpp
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc -o build/test_oms tests/test_oms.cpp
	./build/tests
	./build/test_ring
	./build/test_pipeline
	./build/test_robust
	./build/test_sim
	./build/test_mold
	./build/test_oms

# Ring stress under ThreadSanitizer (mutually exclusive with ASan, so it gets
# its own target). This is what certifies the acquire/release annotations.
tsan: tests/test_ring.cpp src/ring.hpp
	@mkdir -p build
	$(CXX) -std=c++20 -O1 -g -fsanitize=thread -Isrc -o build/test_ring_tsan tests/test_ring.cpp
	./build/test_ring_tsan

clean:
	rm -f itchlob pipeline backtest udp_replay bench_ring genitch
	rm -rf build

.PHONY: all test tsan clean
