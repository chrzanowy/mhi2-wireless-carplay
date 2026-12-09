# SPDX-License-Identifier: GPL-3.0-or-later
# Wireless CarPlay cluster producer: alt-screen stream (type 111) -> the AID video ring of the MOST bridge (README section
# "Cluster producer"). Needs libsodium of pairing/ (../pairing/fetch-libsodium.sh). `make test` runs test/run_tests.sh (also
# needs ffmpeg with libx264). Cross build: the same sources and flags with the QNX compiler, SODIUM=<cross-built libsodium> and
# EXTRA_LIBS=-lsocket (QNX keeps the socket calls in libsocket).
HERE   := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
CC     ?= cc
CFLAGS ?= -O2 -g
SODIUM ?= $(HERE)../pairing/build/sodium
PAIR   := $(HERE)../pairing/src
VEND   := $(HERE)vendor/pmcp-contract
OUT    ?= $(HERE)build
SAN    ?=
WARN   := -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -pedantic -Wall -Wextra -Wshadow -Werror
# vendored and linked-in sources keep their own feature macros and are compiled unchanged with milder warnings
LAX    := -std=c99 -Wall -Wextra -Wno-unused-parameter
INC    := -I$(HERE)src -I$(VEND) -I$(PAIR) -I$(SODIUM)/include
SRC    := src/cluster_rx.c src/cluster_producer.c src/clog.c
HDR    := $(wildcard $(HERE)src/*.h) $(VEND)/pmcp_most_contract.h $(VEND)/pmcp_most_producer.h $(PAIR)/screen.h $(PAIR)/pcrypto.h
EXTRA_LIBS ?=
LIBS   := $(SODIUM)/lib/libsodium.a $(EXTRA_LIBS)
BINS   := $(OUT)/wlcp-cluster $(OUT)/test_cluster $(OUT)/fakephone $(OUT)/fake_consumer

.PHONY: all test clean check-deps
all: $(OUT)/wlcp-cluster

check-deps:
	@test -f $(SODIUM)/lib/libsodium.a || { echo "libsodium missing: run ../pairing/fetch-libsodium.sh"; exit 3; }

$(OUT)/libcluster.a: $(addprefix $(HERE),$(SRC)) $(VEND)/pmcp_most_producer.c $(PAIR)/screen.c $(PAIR)/pcrypto.c $(HDR) | check-deps
	@mkdir -p $(OUT)/obj
	@for f in $(SRC); do $(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -c $(HERE)$$f -o $(OUT)/obj/$$(basename $$f .c).o || exit 1; done
	@$(CC) $(CFLAGS) $(SAN) $(LAX) $(INC) -c $(VEND)/pmcp_most_producer.c -o $(OUT)/obj/pmcp_most_producer.o
	@$(CC) $(CFLAGS) $(SAN) $(LAX) $(INC) -c $(PAIR)/screen.c -o $(OUT)/obj/pair_screen.o
	@$(CC) $(CFLAGS) $(SAN) $(LAX) $(INC) -c $(PAIR)/pcrypto.c -o $(OUT)/obj/pair_pcrypto.o
	@rm -f $@ && $(AR) rcs $@ $(OUT)/obj/*.o

$(OUT)/wlcp-cluster: $(HERE)src/cluster_main.c $(OUT)/libcluster.a
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) $(HERE)src/cluster_main.c $(OUT)/libcluster.a $(LIBS) -o $@

$(OUT)/test_cluster: $(HERE)test/test_cluster.c $(HERE)test/phonelib.c $(HERE)test/phonelib.h $(OUT)/libcluster.a
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -I$(HERE)test $(HERE)test/test_cluster.c $(HERE)test/phonelib.c $(OUT)/libcluster.a $(LIBS) -o $@

$(OUT)/fakephone: $(HERE)test/fakephone.c $(HERE)test/phonelib.c $(HERE)test/phonelib.h $(OUT)/libcluster.a
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -I$(HERE)test $(HERE)test/fakephone.c $(HERE)test/phonelib.c $(OUT)/libcluster.a $(LIBS) -o $@

$(OUT)/fake_consumer: $(HERE)test/fake_consumer.c $(OUT)/libcluster.a
	$(CC) $(CFLAGS) $(SAN) $(LAX) $(INC) $(HERE)test/fake_consumer.c $(OUT)/libcluster.a -o $@

test:
	bash $(HERE)test/run_tests.sh

clean:
	rm -f $(OUT)/obj/*.o $(OUT)/libcluster.a $(BINS)
