SHELL := /bin/bash
.PHONY: all configure build run tests ctest clean

BUILD_DIR := build
CMAKE := cmake
CTEST := ctest

CMAKE_FLAGS ?=

help:
	@echo "Targets:"
	@echo "  make build        Configure+build (Release by default)"
	@echo "  make run ARGS=... Build and run: ./treegen \$$ARGS"
	@echo "  make tests        Build and run unit tests"
	@echo "  make clean        Remove build directory"

all: test examples

configure:
	$(CMAKE) -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release $(CMAKE_FLAGS)

build: clean configure
	$(CMAKE) --build $(BUILD_DIR) -j

run: 
	./$(BUILD_DIR)/treegen $(ARGS)

ctest: build
	$(CTEST) --test-dir $(BUILD_DIR) -V --output-on-failure

test: ctest

examples:
	./$(BUILD_DIR)/treegen --NodeCount=7 --MaxLeaves=2 --threads=2 --examples

clean:
	rm -rf $(BUILD_DIR)