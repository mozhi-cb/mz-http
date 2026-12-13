# mz_http — native HTTP client core + MZX binary module.
#
# Targets:
#   make            build the module shared library (build/mz-http.so)
#   make test       run the full native test suite (core + ABI adapter)
#   make sanitize   run the test suite under ASan/UBSan
#   make package    wrap the library into a per-platform MZXL/1 container
#   make verify     verify and inspect the container (no code execution)
#   make clean
#
# Packaging needs a Go toolchain for tools/mzxpkg; nothing else here needs
# the Go toolchain, and no Mozhi runtime is required to build or test the
# module itself (tests/module_test.c drives the ABI directly).

CC      ?= cc
GO      ?= go
BUILD   ?= build
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Wpedantic -Werror
INCLUDES := -Iinclude -Isdk/include

VERSION  := $(shell sed -n 's/^version = "\(.*\)"/\1/p' mozhi.toml | head -1)
TRIPLE   ?= $(shell uname -s | tr '[:upper:]' '[:lower:]')-$(shell uname -m | sed 's/^amd64$$/x86_64/')
# Artifact name for this machine, from [release.platforms]; falls back to the
# default artifact for an unsupported triple so `make package` still explains
# itself.
ARTIFACT := $(shell python3 -c 'import re,sys;t=open("mozhi.toml").read();m=re.search(r"(?ms)^\[release\.platforms\]\s*$$(.*?)(?=^\[|\Z)",t);d=dict(re.findall(r"^\s*([\w.+-]+)\s*=\s*\"([^\"]+)\"",m.group(1) if m else "",re.M));print(d.get("$(TRIPLE)",""))')
ifeq ($(ARTIFACT),)
ARTIFACT := mz-http.mzx
endif
MZX_OUT  := $(BUILD)/$(ARTIFACT)

CORE_SRC := src/mz_http_util.c src/mz_http_transport.c src/mz_http_json.c
MOD_SRC  := src/mz_http_module.c $(CORE_SRC) sdk/mzx_value_helpers.c

.PHONY: all test sanitize sanitize-thread package verify clean fmt

all: $(BUILD)/mz-http.so

$(BUILD):
	mkdir -p $(BUILD)

# The futures engine is compiled into the module: get_async and friends are
# exports, not an optional add-on. pthread is required by the worker pool.
$(BUILD)/mz-http.so: $(MOD_SRC) src/mz_future.c src/mz_future.h \
		include/mz_http.h sdk/include/mzx_abi.h | $(BUILD)
	$(CC) $(CFLAGS) -fPIC -Isrc $(INCLUDES) -shared $(MOD_SRC) src/mz_future.c \
		-ldl -lpthread -o $@

test:
	bash tests/run_core_test.sh
	bash tests/run_future_test.sh
	bash tests/run_h2_test.sh

sanitize:
	CC="$(CC)" \
		CFLAGS="-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="-fsanitize=address,undefined" \
		BUILD_DIR="$(BUILD)/sanitize" bash tests/run_core_test.sh
	CC="$(CC)" SANITIZE=address,undefined BUILD_DIR="$(BUILD)/sanitize" \
		bash tests/run_future_test.sh
	CC="$(CC)" SANITIZE=address,undefined BUILD_DIR="$(BUILD)/sanitize" \
		bash tests/run_h2_test.sh

# Data races are invisible to ASan; the futures engine needs TSan as well.
sanitize-thread:
	CC="$(CC)" SANITIZE=thread BUILD_DIR="$(BUILD)/tsan" \
		bash tests/run_future_test.sh
	CC="$(CC)" SANITIZE=thread BUILD_DIR="$(BUILD)/tsan" \
		bash tests/run_h2_test.sh

package: $(BUILD)/mz-http.so
	cd tools/mzxpkg && $(GO) build -trimpath -o ../../$(BUILD)/mzxpkg .
	./$(BUILD)/mzxpkg build \
		--lib $(BUILD)/mz-http.so \
		--meta module/metadata.json \
		--platform $(TRIPLE) \
		--abi 1 \
		--out $(MZX_OUT)

verify: $(MZX_OUT)
	./$(BUILD)/mzxpkg verify $(MZX_OUT)
	./$(BUILD)/mzxpkg inspect $(MZX_OUT)

clean:
	rm -rf $(BUILD)
	rm -f tools/mzxpkg/mzxpkg

fmt:
	clang-format -i include/*.h src/*.c sdk/*.c tests/*.c 2>/dev/null || true
