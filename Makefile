SHELL := /bin/bash
.PHONY: help all configure build run examples test ctest clean

# Debug or Release (default Release)
MODE ?= Release

# Build directory derived from MODE unless overridden
BUILD_DIR ?= build/$(shell echo $(MODE) | tr '[:upper:]' '[:lower:]')

CMAKE := cmake
CTEST := ctest

CMAKE_FLAGS ?= -DCMAKE_BUILD_TYPE=$(MODE)

help:
	@echo "Targets:"
	@echo "  make help         Print this help message"
	@echo "  make configure    Configure build (Release by default)"
	@echo "  make build        Configure+build (Release by default)"
	@echo "  make examples     Run the built-in example suite"
	@echo "  make test         Build and run unit tests"
	@echo "  make ctest        Alias for 'make test'"
	@echo "  make run ARGS=... Build and run: ./treegen \$$ARGS"
	@echo "  make all          Build and run all targets"
	@echo "  make clean        Remove build directory"

all: test examples

configure:
	$(CMAKE) -S . -B $(BUILD_DIR) $(CMAKE_FLAGS)

build: clean configure
	$(CMAKE) --build $(BUILD_DIR) -j --config $(MODE)

run: 
	./$(BUILD_DIR)/treegen $(ARGS)

ctest: build
	$(CTEST) --test-dir $(BUILD_DIR) -V --output-on-failure

test: ctest

examples:
	./$(BUILD_DIR)/treegen --NodeCount=7 --MaxLeaves=2 --threads=2 --examples

clean:
	rm -rf $(BUILD_DIR) build*