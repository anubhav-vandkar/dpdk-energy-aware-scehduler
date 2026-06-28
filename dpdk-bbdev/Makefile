# Makefile for bbdev_profiler
# Place in ~/ran-energy-project/dpdk-bbdev/
#
# Usage:
#   make          -> builds ./build/bbdev_profiler
#   make clean    -> removes build/
#   make run      -> builds and runs (needs sudo for hugepages)
#
# Requires DPDK >= 21.11 with baseband_turbo_sw PMD enabled.
# Check: pkg-config --modversion libdpdk

CC      = gcc
TARGET  = build/bbdev_profiler
SRC     = bbdev_profiler.c

# DPDK flags via pkg-config — works for both dnf install and source build
DPDK_CFLAGS := $(shell pkg-config --cflags libdpdk 2>/dev/null)
DPDK_LIBS   := $(shell pkg-config --libs   libdpdk 2>/dev/null)

ifeq ($(DPDK_CFLAGS),)
$(error "libdpdk not found via pkg-config. \
Install with: sudo dnf install dpdk-devel \
or build from source and run: sudo ninja -C dpdk/build install")
endif

CFLAGS  = -O2 -g -march=native -Wall -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L $(DPDK_CFLAGS)
LDFLAGS = $(DPDK_LIBS) -lm

.PHONY: all clean run check

all: build $(TARGET)

build:
	mkdir -p build

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)
	@echo "Built: $@"

run: all
	@echo "Running with sudo (needed for hugepages + DPDK EAL)..."
	sudo ./$(TARGET)

check:
	@echo "DPDK version: $$(pkg-config --modversion libdpdk)"
	@echo "DPDK cflags: $(DPDK_CFLAGS)"
	@echo "Hugepages available:"
	@cat /proc/meminfo | grep Huge

clean:
	rm -rf build/