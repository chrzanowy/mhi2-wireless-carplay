# SPDX-License-Identifier: GPL-3.0-or-later
# Audio relay of wireless CarPlay (see the README section "Audio relay"). Needs the codecs (./fetch-codecs.sh, into build/host) and
# libsodium of pairing/ (../pairing/fetch-libsodium.sh). `make test` builds and runs the host tests (test/run_tests.sh).
# Cross build: the same sources and flags with the QNX compiler, CODECS=build/qnx-armv7, SODIUM=<cross-built libsodium> and
# EXTRA_LIBS=-lsocket (QNX keeps the socket calls in libsocket).
HERE   := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
CC     ?= cc
CFLAGS ?= -O2 -g
CODECS ?= $(HERE)build/host
SODIUM ?= $(HERE)../pairing/build/sodium
PAIR   := $(HERE)../pairing/src
OUT    ?= $(HERE)build
SAN    ?=
WARN   := -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -pedantic -Wall -Wextra -Wshadow -Werror
INC    := -I$(HERE)src -I$(PAIR) -I$(CODECS)/include/opus -I$(CODECS)/include/faad -I$(SODIUM)/include
LIBSRC := src/relay.c src/jitter.c src/codec.c src/codec_faad.c src/codec_opus.c src/codec_nvmedia.c src/sink.c src/sink_udp.c \
          src/resample.c src/mic.c src/wav.c src/alog.c src/sink_nvaudio.c src/stretch.c
PAIRSRC:= $(PAIR)/audio.c $(PAIR)/pcrypto.c
HDR    := $(wildcard src/*.h) $(PAIR)/audio.h $(PAIR)/pcrypto.h
EXTRA_LIBS ?=
LIBS   := $(CODECS)/libopus.a $(CODECS)/libfaad.a $(SODIUM)/lib/libsodium.a -lm $(EXTRA_LIBS)
TESTH  := test/testlib.h

.PHONY: all test clean check-deps
all: $(OUT)/audio_relay

check-deps:
	@test -f $(CODECS)/libopus.a -a -f $(CODECS)/libfaad.a || { echo "codecs missing: run ./fetch-codecs.sh"; exit 3; }
	@test -f $(SODIUM)/lib/libsodium.a || { echo "libsodium missing: run ../pairing/fetch-libsodium.sh"; exit 3; }

$(OUT)/libaudiorelay.a: $(LIBSRC) $(PAIRSRC) $(HDR) | check-deps
	@mkdir -p $(OUT)/obj
	@for f in $(LIBSRC); do $(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -c $$f -o $(OUT)/obj/$$(basename $$f .c).o || exit 1; done
	@for f in $(PAIRSRC); do $(CC) $(CFLAGS) $(SAN) -std=c99 -Wall -Wextra -Wno-unused-parameter $(INC) -c $$f -o $(OUT)/obj/pair_$$(basename $$f .c).o || exit 1; done
	@rm -f $@ && $(AR) rcs $@ $(OUT)/obj/*.o

$(OUT)/audio_relay: src/audio_relay_main.c $(OUT)/libaudiorelay.a
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) src/audio_relay_main.c $(OUT)/libaudiorelay.a $(LIBS) -o $@

$(OUT)/test_audio: test/test_audio.c test/testlib.c $(TESTH) $(OUT)/libaudiorelay.a
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -Itest test/test_audio.c test/testlib.c $(OUT)/libaudiorelay.a $(LIBS) -o $@

# loop fuse / error cap / bounded close of the nvaudio threads against a test-only stand-in library (test/fake_nva.c, dlopen'ed)
$(OUT)/fake_nva.so: test/fake_nva.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(SAN) -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -shared -fPIC test/fake_nva.c -o $@

$(OUT)/test_nvaudio: test/test_nvaudio.c $(OUT)/libaudiorelay.a $(OUT)/fake_nva.so
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) test/test_nvaudio.c $(OUT)/libaudiorelay.a $(LIBS) -o $@

$(OUT)/test_alog: test/test_alog.c src/alog.c src/alog.h src/rtp.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) test/test_alog.c -o $@

$(OUT)/fakephone: test/fakephone.c test/testlib.c $(TESTH) $(OUT)/libaudiorelay.a
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -Itest test/fakephone.c test/testlib.c $(OUT)/libaudiorelay.a $(LIBS) -o $@

test:
	bash $(HERE)test/run_tests.sh

clean:
	rm -f $(OUT)/obj/*.o $(OUT)/libaudiorelay.a $(OUT)/audio_relay $(OUT)/test_audio $(OUT)/fakephone $(OUT)/test_nvaudio $(OUT)/test_alog $(OUT)/fake_nva.so
