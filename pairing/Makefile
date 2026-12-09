# SPDX-License-Identifier: GPL-3.0-or-later
# Host build of the pairing code. Needs libsodium: run ./fetch-libsodium.sh once (builds into build/sodium), or set SODIUM=<prefix>.
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
SODIUM ?= $(HERE)build/sodium
CC ?= cc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter
SRC := src/tlv8.c src/bn.c src/srp.c src/pcrypto.c src/pair.c src/frame.c src/authsetup.c src/audio.c src/screen.c
build/test_pairing: $(SRC) test/test_pairing.c test/vectors.h test/vectors2.h src/*.h
	@test -f $(SODIUM)/lib/libsodium.a || { echo "libsodium missing: run ./fetch-libsodium.sh"; exit 3; }
	@mkdir -p build
	$(CC) $(CFLAGS) -I$(SODIUM)/include -o $@ $(SRC) test/test_pairing.c $(SODIUM)/lib/libsodium.a
test: build/test_pairing
	build/test_pairing
clean:
	rm -rf build/test_pairing
.PHONY: test clean

build/pair_cli: $(SRC) test/pair_cli.c src/*.h
	@test -f $(SODIUM)/lib/libsodium.a || { echo "libsodium missing: run ./fetch-libsodium.sh"; exit 3; }
	@mkdir -p build
	$(CC) $(CFLAGS) -I$(SODIUM)/include -o $@ $(SRC) test/pair_cli.c $(SODIUM)/lib/libsodium.a

build/authsetup_probe: $(SRC) test/authsetup_probe.c src/*.h
	@test -f $(SODIUM)/lib/libsodium.a || { echo "libsodium missing: run ./fetch-libsodium.sh"; exit 3; }
	@mkdir -p build
	$(CC) $(CFLAGS) -I$(SODIUM)/include -o $@ $(SRC) test/authsetup_probe.c $(SODIUM)/lib/libsodium.a
