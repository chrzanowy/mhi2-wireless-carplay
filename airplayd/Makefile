# SPDX-License-Identifier: GPL-3.0-or-later
# airplayd: own wireless CarPlay receiver (route B), milestones 1 and 2. Needs libsodium of pairing/ (../pairing/fetch-libsodium.sh)
# and the codecs of audio/ (../audio/fetch-codecs.sh). `make test` runs test/run_tests.sh (unit tests, plistlib fixtures, media
# tests against stand-in libraries, end-to-end session against a simulated phone).
# Uses ../common (wl_clock.h: clock and deadlines, wl_file.c: small files replaced as a whole). Links, unchanged unless noted: ../pairing/src (pairing, frames, /auth-setup, screen records, audio packets), ../wlcpd/wlcp_log.c
# (log), ../cluster/src (cluster_rx, cluster_producer) with ../cluster/vendor/pmcp-contract (the ring producer library), and
# ../audio/src (relay, jitter buffer, codecs, sinks incl. sink_nvaudio, microphone), each module as its own archive.
# Cross build for the unit: `bash build.sh OUT` (docker, two identical builds) runs this Makefile with the QNX compiler, SAN=,
# SODIUM=<cross-built libsodium>, CODECS=<cross-built codecs>, EXTRA_LIBS="mfi_signer.o mfi_i2c_qnx.o -lsocket" (the MFi signer
# of ../wlcpd for auth_signer = mfi; dlopen is in libc on QNX).
HERE   := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
CC     ?= cc
CFLAGS ?= -O2 -g
SODIUM ?= $(HERE)../pairing/build/sodium
CODECS ?= $(HERE)../audio/build/host
PAIR   := $(HERE)../pairing/src
WLCPD  := $(HERE)../wlcpd
COMMON := $(HERE)../common
CLU    := $(HERE)../cluster
AUD    := $(HERE)../audio
VEND   := $(CLU)/vendor/pmcp-contract
OUT    ?= $(HERE)build
SAN    ?= -fsanitize=undefined -fno-sanitize-recover=undefined  # AddressSanitizer hangs at start-up on this Mac (SAN=-fsanitize=address elsewhere)
WARN   := -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -pedantic -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -Werror
# the linked modules keep their own warning flags (as in their Makefiles)
MWARN  := -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -pedantic -Wall -Wextra -Wshadow -Werror
LAX    := -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Wno-unused-parameter
VLAX   := -std=c99 -Wall -Wextra -Wno-unused-parameter
INC    := -I$(HERE)src -I$(PAIR) -I$(WLCPD) -I$(COMMON) -I$(SODIUM)/include -I$(CLU)/src -I$(VEND) -I$(AUD)/src -I$(CODECS)/include/opus \
          -I$(CODECS)/include/faad
SRC    := bplist rtsp timing ap_conf ap_net ap_ident appfiles guard presence info events iaps setup ctrl_conn hid modes h264 video video_file video_nvss \
          hmi_ipc hmi_audio softduck aidscale media ctl prio tlog mworker statlog
PSRC   := tlv8 bn srp pcrypto pair frame authsetup screen audio
CSRC   := cluster_rx cluster_producer
ASRC   := relay jitter codec codec_faad codec_opus codec_nvmedia sink resample stretch mic wav sink_nvaudio
HDR    := $(wildcard $(HERE)src/*.h) $(wildcard $(PAIR)/*.h) $(WLCPD)/wlcp_log.h $(wildcard $(COMMON)/*.h) $(wildcard $(CLU)/src/*.h) $(wildcard $(AUD)/src/*.h) \
          $(VEND)/pmcp_most_producer.h $(VEND)/pmcp_most_contract.h
EXTRA_LIBS ?=
ARCH   := $(OUT)/libairplayd.a $(OUT)/libap_cluster.a $(OUT)/libap_audio.a $(OUT)/libap_pair.a
LIBS   := $(ARCH) $(CODECS)/libopus.a $(CODECS)/libfaad.a $(SODIUM)/lib/libsodium.a -lm $(EXTRA_LIBS)
TOOLS  := $(OUT)/fake_consumer $(OUT)/cl_fakephone $(OUT)/au_fakephone $(OUT)/ap_testtool
STUBS  := $(OUT)/stub/libKD.so $(OUT)/stub/libnvss_video.so $(OUT)/stub/libnvaudio.so

.PHONY: all test test-bins clean check-deps
all: $(OUT)/airplayd

check-deps:
	@test -f $(SODIUM)/lib/libsodium.a || { echo "libsodium missing: run ../pairing/fetch-libsodium.sh"; exit 3; }
	@test -f $(CODECS)/libopus.a -a -f $(CODECS)/libfaad.a || { echo "codecs missing: run ../audio/fetch-codecs.sh"; exit 3; }

$(OUT)/libairplayd.a: $(addprefix $(HERE)src/,$(addsuffix .c,$(SRC))) $(WLCPD)/wlcp_log.c $(COMMON)/wl_file.c $(HDR) | check-deps
	@mkdir -p $(OUT)/obj/ap
	@rm -f $(OUT)/obj/ap/*.o
	@for f in $(SRC); do $(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -c $(HERE)src/$$f.c -o $(OUT)/obj/ap/$$f.o || exit 1; done
	@$(CC) $(CFLAGS) $(SAN) $(LAX) $(INC) -c $(WLCPD)/wlcp_log.c -o $(OUT)/obj/ap/wlcp_log.o
	@$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) -c $(COMMON)/wl_file.c -o $(OUT)/obj/ap/wl_file.o
	@rm -f $@ && $(AR) rcs $@ $(OUT)/obj/ap/*.o

$(OUT)/libap_pair.a: $(addprefix $(PAIR)/,$(addsuffix .c,$(PSRC))) $(HDR) | check-deps
	@mkdir -p $(OUT)/obj/pair
	@rm -f $(OUT)/obj/pair/*.o
	@for f in $(PSRC); do $(CC) $(CFLAGS) $(SAN) $(LAX) $(INC) -c $(PAIR)/$$f.c -o $(OUT)/obj/pair/$$f.o || exit 1; done
	@rm -f $@ && $(AR) rcs $@ $(OUT)/obj/pair/*.o

$(OUT)/libap_cluster.a: $(addprefix $(CLU)/src/,$(addsuffix .c,$(CSRC))) $(VEND)/pmcp_most_producer.c $(HDR) | check-deps
	@mkdir -p $(OUT)/obj/cluster
	@rm -f $(OUT)/obj/cluster/*.o
	@for f in $(CSRC); do $(CC) $(CFLAGS) $(SAN) $(MWARN) $(INC) -c $(CLU)/src/$$f.c -o $(OUT)/obj/cluster/$$f.o || exit 1; done
	@$(CC) $(CFLAGS) $(SAN) $(VLAX) $(INC) -c $(VEND)/pmcp_most_producer.c -o $(OUT)/obj/cluster/pmcp_most_producer.o
	@rm -f $@ && $(AR) rcs $@ $(OUT)/obj/cluster/*.o

$(OUT)/libap_audio.a: $(addprefix $(AUD)/src/,$(addsuffix .c,$(ASRC))) $(HDR) | check-deps
	@mkdir -p $(OUT)/obj/audio
	@rm -f $(OUT)/obj/audio/*.o
	@for f in $(ASRC); do $(CC) $(CFLAGS) $(SAN) $(MWARN) $(INC) -c $(AUD)/src/$$f.c -o $(OUT)/obj/audio/$$f.o || exit 1; done
	@rm -f $@ && $(AR) rcs $@ $(OUT)/obj/audio/*.o

$(OUT)/airplayd: $(HERE)src/airplayd_main.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(WARN) $(INC) $(HERE)src/airplayd_main.c $(LIBS) -o $@

$(OUT)/test_media: $(HERE)test/test_media.c $(HERE)test/tcheck.h $(CLU)/test/phonelib.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(WARN) -Wno-conversion $(INC) -I$(CLU)/test $< $(CLU)/test/phonelib.c $(LIBS) -o $@

$(OUT)/test_%: $(HERE)test/test_%.c $(HERE)test/tcheck.h $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(WARN) -Wno-conversion $(INC) $< $(LIBS) -o $@

$(OUT)/bplist_tool: $(HERE)test/bplist_tool.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(WARN) -Wno-conversion $(INC) $< $(LIBS) -o $@

# test helpers of the media path, built from the other modules' test code (unchanged)
$(OUT)/fake_consumer: $(CLU)/test/fake_consumer.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(VLAX) $(INC) $< $(LIBS) -o $@
$(OUT)/cl_fakephone: $(CLU)/test/fakephone.c $(CLU)/test/phonelib.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(MWARN) $(INC) -I$(CLU)/test $(CLU)/test/fakephone.c $(CLU)/test/phonelib.c $(LIBS) -o $@
$(OUT)/au_fakephone: $(AUD)/test/fakephone.c $(AUD)/test/testlib.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(MWARN) $(INC) -I$(AUD)/test $(AUD)/test/fakephone.c $(AUD)/test/testlib.c $(LIBS) -o $@
$(OUT)/ap_testtool: $(HERE)test/ap_testtool.c $(CLU)/test/phonelib.c $(AUD)/test/testlib.c $(ARCH)
	$(CC) $(CFLAGS) $(SAN) $(MWARN) $(INC) -I$(CLU)/test -I$(AUD)/test $< $(CLU)/test/phonelib.c $(AUD)/test/testlib.c $(LIBS) -o $@
# stand-ins for the unit's libKD.so / libnvss_video.so (unit/nvsstest's recorder) and libnvaudio.so, loaded by dlopen
$(OUT)/stub/libKD.so: $(HERE)../unit/nvsstest/test/fake_nv.c
	@mkdir -p $(OUT)/stub
	$(CC) -shared -fPIC -O1 -o $@ $<
$(OUT)/stub/libnvss_video.so: $(OUT)/stub/libKD.so
	cp $< $@
$(OUT)/stub/libnvaudio.so: $(HERE)test/fake_nvaudio.c
	@mkdir -p $(OUT)/stub
	$(CC) -shared -fPIC -O1 -o $@ $<

test-bins: check-deps $(OUT)/airplayd $(OUT)/test_bplist $(OUT)/test_rtsp $(OUT)/test_timing $(OUT)/test_units $(OUT)/test_media \
           $(OUT)/bplist_tool $(TOOLS) $(STUBS)

# run_tests.sh builds test-bins itself (exit 77 = SKIPPED without libsodium or the codecs)
test:
	@bash $(HERE)test/run_tests.sh

clean:
	rm -rf $(OUT)
