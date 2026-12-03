PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=access_policies
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

GEN ?= ninja

# Merge the vcpkg manifests of every extension that extension_config.cmake loads (DuckLake depends on `roaring`)
USE_MERGED_VCPKG_MANIFEST:=1

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# The tidy build configures DuckLake too, which needs the merged vcpkg manifest (for `roaring`). The manifest is made
# by a make of its own: a target-specific variable is inherited by prerequisites, and the step that makes the manifest
# must not look for it.
# On macOS, give clang-tidy the SDK: SDKROOT=$(xcrun --show-sdk-path) make tidy-check
tidy-check: tidy-manifest
tidy-check: BUILD_FLAGS += $(VCPKG_MANIFEST_FLAGS)

.PHONY: tidy-manifest
tidy-manifest:
	$(MAKE) $(EXTENSION_CONFIG_STEP)

# `make test` runs the whole suite twice: as is, then with the optimizer turned off on every connection
OPTIMIZER_OFF_CONFIG := $(PROJ_DIR)test/configs/optimizer_off.json

test_release: test_release_optimizer_off
test_debug: test_debug_optimizer_off

.PHONY: test_release_optimizer_off test_debug_optimizer_off
test_release_optimizer_off:
	./build/release/$(TEST_PATH) --test-config $(OPTIMIZER_OFF_CONFIG) $(T)

test_debug_optimizer_off:
	./build/debug/$(TEST_PATH) --test-config $(OPTIMIZER_OFF_CONFIG) $(T)
