# SPDX-License-Identifier: GPL-3.0-or-later
# wlcp-bonjour: _airplay._tcp advertisement + CarPlay Control connect. `make test` builds and runs the host tests (macOS, real
# mDNSResponder). The same sources build for QNX 6.5 ARMv7 (gcc 8.5) with the toolchain of ../bthook/build.sh; the DNS-SD
# library is loaded with dlopen at run time, so no -l flag is needed there (QNX has dlopen in libc).
CC ?= cc
CFLAGS ?= -O2
WARN = -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -D_QNX_SOURCE -pedantic -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion
LIB = wb_conf.c wb_log.c wb_util.c wb_ctrl.c wb_dl.c
HDR = wb.h dnssd_api.h

.PHONY: all test clean
all: wlcp-bonjour

wlcp-bonjour: wlcp_bonjour.c $(LIB) $(HDR)
	$(CC) $(CFLAGS) $(WARN) wlcp_bonjour.c $(LIB) -o $@

test_units: tests/test_units.c $(LIB) $(HDR)
	$(CC) $(CFLAGS) $(WARN) -Wno-conversion -g -I. tests/test_units.c $(LIB) -o $@

test: wlcp-bonjour test_units
	./test_units
	bash tests/run_tests.sh ./wlcp-bonjour

clean:
	rm -rf wlcp-bonjour test_units *.dSYM
