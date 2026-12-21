# Thin wrappers over CMake + Ninja. All authored code is C17; no other toolchain is required.
BUILD ?= build-release
DEV   ?= build
SAN   ?= build-san
JOBS  ?= $(shell sysctl -n hw.ncpu 2>/dev/null || nproc)
REV   := $(shell git rev-parse --short HEAD 2>/dev/null || echo unknown)

.PHONY: all release test sanitize bench verify package clean evidence

all: release

release:
	cmake -S . -B $(BUILD) -G Ninja -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD) -j $(JOBS)

test:
	cmake -S . -B $(DEV) -G Ninja -DCMAKE_BUILD_TYPE=Debug
	cmake --build $(DEV) -j $(JOBS)
	cd $(DEV) && ctest --output-on-failure

sanitize:
	cmake -S . -B $(SAN) -G Ninja -DCMAKE_BUILD_TYPE=Debug -DAA_SANITIZE=ON
	cmake --build $(SAN) -j $(JOBS)
	cd $(SAN) && ctest --output-on-failure

verify: release
	$(BUILD)/verify_explore --depth 12
	@for m in no-fence no-use-check double-use; do $(BUILD)/verify_explore --depth 12 --mutant $$m | grep -E "VIOLATION|NOT detected"; $(BUILD)/verify_explore --depth 12 --mutant $$m >/dev/null || exit 1; done

bench: release
	mkdir -p bench/raw
	@for b in $(BUILD)/bench_*; do echo "== $$b"; $$b --out bench/raw --build $(REV) || exit 1; done

package: release
	cmake --install $(BUILD) --prefix dist/aer-ai-$(REV)
	cd dist && tar czf aer-ai-$(REV)-$$(uname -s)-$$(uname -m).tar.gz aer-ai-$(REV)
	@echo "dist/aer-ai-$(REV)-$$(uname -s)-$$(uname -m).tar.gz (unsigned; see docs/packaging.md)"

clean:
	rm -rf $(BUILD) $(SAN) dist
