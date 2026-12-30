BUILD := build

.PHONY: all build clean test rebuild format format-check bench

all: build

build:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD)

debug:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=Debug
	cmake --build $(BUILD)

test: build
	cd $(BUILD) && ctest --output-on-failure

# Alder vs C++ vs Python (see bench/RESULTS.md); BENCH_ARGS=--no-python skips the slow part.
bench: build
	python3 bench/run.py $(BENCH_ARGS)

clean:
	rm -rf $(BUILD)

rebuild: clean build

# C++ and C sources formatted by clang-format (see .clang-format and style.md).
CLANG_FORMAT ?= $(shell command -v clang-format 2>/dev/null || echo /opt/homebrew/opt/llvm/bin/clang-format)
FORMAT_FILES := $(wildcard src/*/*.cpp src/*/*.h tests/unit/*.cpp runtime/*.c)

format:
	$(CLANG_FORMAT) -i $(FORMAT_FILES)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_FILES)
