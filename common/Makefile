# SPDX-License-Identifier: GPL-3.0-or-later
# common: small modules shared by the C components (add -I../common; wl_file.c is also a source file of its users). `make test` runs
# their host tests.
CC ?= cc
CFLAGS ?= -O2
SAN ?= -fsanitize=undefined -fno-sanitize-recover=undefined
WARN = -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -pedantic -Wall -Wextra -Werror -Wshadow -Wconversion

.PHONY: test clean
test: test_clock test_file
	./test_clock
	./test_file

test_clock: test/test_clock.c wl_clock.h
	$(CC) $(CFLAGS) $(WARN) $(SAN) -g -I. test/test_clock.c -o $@

test_file: test/test_file.c wl_file.c wl_file.h
	$(CC) $(CFLAGS) $(WARN) $(SAN) -g -I. test/test_file.c -o $@

clean:
	rm -rf test_clock test_file *.dSYM
