# MediPulse RT — build rules
#
# Host (logic verification, no QNX SDP needed):
#   make host        build the host demo + unit tests
#   make test        build and run the unit tests and the demo script
#
# QNX 8.0 target (requires QNX SDP 8.0, see README):
#   source <sdp>/qnxsdp-env.sh
#   make qnx                 x86_64 QEMU target (default)
#   make qnx ARCH=aarch64le  Raspberry Pi 4/5 target
#   make qnx SLOG2=1         also log to slog2 (MEDIPULSE_SLOG2)

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -O2 -Iinclude
LDLIBS  := -lm

ARCH    ?= x86_64
ifeq ($(ARCH),aarch64le)
QCC_VARIANT := gcc_ntoaarch64le
else
QCC_VARIANT := gcc_ntox86_64
endif
QCC     ?= qcc
QCFLAGS := -V$(QCC_VARIANT) -std=c11 -Wall -Wextra -O2 -Iinclude
QLDLIBS := $(LDLIBS)
ifeq ($(SLOG2),1)
QCFLAGS += -DMEDIPULSE_SLOG2
QLDLIBS += -lslog2
endif

CORE := src/medipulse.c

.PHONY: all host test qnx clean
all: host

host: build/medipulse_host build/test_medipulse

build/medipulse_host: $(CORE) src/main_host.c include/medipulse.h
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(CORE) src/main_host.c $(LDLIBS)

build/test_medipulse: $(CORE) tests/test_medipulse.c include/medipulse.h
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(CORE) tests/test_medipulse.c $(LDLIBS)

test: host
	./build/test_medipulse
	./build/medipulse_host --quiet

qnx: build/medipulse
	@echo "Built build/medipulse for QNX 8.0 ($(ARCH))."
	@echo "Copy to the target, e.g.: scp build/medipulse root@<qemu-ip>:/tmp/"
	@echo "Then on target: /tmp/medipulse   (resource manager: /dev/medipulse)"

build/medipulse: $(CORE) src/main_qnx.c include/medipulse.h
	mkdir -p build
	$(QCC) $(QCFLAGS) -o $@ $(CORE) src/main_qnx.c $(QLDLIBS)

clean:
	rm -rf build
