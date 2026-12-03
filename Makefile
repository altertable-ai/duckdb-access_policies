PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=access_policies
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

GEN ?= ninja

# Merge the vcpkg manifests of every extension that extension_config.cmake loads (DuckLake depends on `roaring`)
USE_MERGED_VCPKG_MANIFEST:=1

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# The upstream tidy target does not pass the merged vcpkg manifest, which DuckLake needs to configure, and its file
# filter only matches files in subdirectories of src/: this one checks every file of the extension.
# On macOS, give clang-tidy the SDK: make tidy-check TIDY_EXTRA_ARGS="-extra-arg=-isysroot<output of xcrun --show-sdk-path>"
TIDY_EXTRA_ARGS ?=
tidy-check: $(EXTENSION_CONFIG_STEP)
	mkdir -p ./build/tidy
	cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_DEBUG_FLAGS) $(VCPKG_MANIFEST_FLAGS) -DDISABLE_UNITY=1 -DCLANG_TIDY=1 -S $(DUCKDB_SRCDIR) -B build/tidy
	cp duckdb/.clang-tidy build/tidy/.clang-tidy
	cd build/tidy && python3 ../../duckdb/scripts/run-clang-tidy.py '$(PROJ_DIR)src/' -header-filter '$(PROJ_DIR)src/' -quiet ${TIDY_THREAD_PARAMETER} ${TIDY_BINARY_PARAMETER} ${TIDY_PERFORM_CHECKS} $(TIDY_EXTRA_ARGS)

# `make test` runs the whole suite twice: as is, then with the optimizer turned off on every connection
OPTIMIZER_OFF_CONFIG := $(PROJ_DIR)test/configs/optimizer_off.json

test_release: test_release_optimizer_off
test_debug: test_debug_optimizer_off

.PHONY: test_release_optimizer_off test_debug_optimizer_off
test_release_optimizer_off:
	./build/release/$(TEST_PATH) --test-config $(OPTIMIZER_OFF_CONFIG) $(T)

test_debug_optimizer_off:
	./build/debug/$(TEST_PATH) --test-config $(OPTIMIZER_OFF_CONFIG) $(T)
