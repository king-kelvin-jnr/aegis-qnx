# AEGIS-QNX Build System
# Supports QNX SDP 8.0 (x86_64 & aarch64le) and host MOCK_POSIX_MODE sanity builds.

ARCH ?= x86_64
BUILD_DIR := build/$(ARCH)
BIN_DIR := bin

# Detect QNX toolchain vs host compiler
ifeq ($(MOCK_POSIX_MODE),1)
    CC := gcc
    CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -DMOCK_POSIX_MODE -Iinclude
    LDFLAGS := -pthread -lm
else
    ifeq ($(ARCH),aarch64)
        QCC_TARGET := gcc_ntoaarch64le
    else
        QCC_TARGET := gcc_ntox86_64
    endif
    CC := qcc -V$(QCC_TARGET)
    CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude
    LDFLAGS := -lm
endif

RESMGR_SRCS := src/main.c src/safety_arbiter.c
RESMGR_OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(RESMGR_SRCS))

STRESS_SRCS := src/stress_load.c
STRESS_OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(STRESS_SRCS))

RESMGR_BIN := $(BIN_DIR)/aegis_resmgr
STRESS_BIN := $(BIN_DIR)/aegis_stress

.PHONY: all clean check-python dirs

all: dirs $(RESMGR_BIN) $(STRESS_BIN)

dirs:
	@mkdir -p $(BUILD_DIR) $(BIN_DIR)

$(BUILD_DIR)/%.o: src/%.c include/aegis_protocol.h include/safety_arbiter.h
	$(CC) $(CFLAGS) -c $< -o $@

$(RESMGR_BIN): $(RESMGR_OBJS)
	$(CC) $(RESMGR_OBJS) -o $@ $(LDFLAGS)

$(STRESS_BIN): $(STRESS_OBJS)
	$(CC) $(STRESS_OBJS) -o $@ $(LDFLAGS)

check-python:
	python3 -m py_compile ai_worker/policy_engine.py ai_worker/fault_injector.py ai_worker/supervisor.py dashboard/tui_monitor.py

clean:
	rm -rf build $(BIN_DIR)