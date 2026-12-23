# SPDX-License-Identifier: GPL-3.0-or-later
# wlcpd: iAP2 pieces, phase state machine, MFi signer logic, bridge server. `make test` builds and runs the host tests with the
# host compiler. The same sources build for QNX with the toolchain of ../bthook/build.sh (see build.sh), no flags beyond these.
CC ?= cc
CFLAGS ?= -O2
SAN ?= -fsanitize=undefined  # AddressSanitizer hangs at start-up on this Mac; try SAN=-fsanitize=address elsewhere
INC = -I../common  # wl_clock.h, wl_file.h
WARN = -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -pedantic -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion
IAP2 = iap2_link.c iap2_msg.c iap2_auth.c iap2_ident.c iap2_carplay.c
DAEMON = wlcp_log.c wlcp_btphone.c wlcp_conf.c mfi_signer.c wlcp_rg.c wlcp_phase.c wlcp_wifi_rt.c wlcp_app.c wlcpd_core.c
SRC = $(IAP2) $(DAEMON)
OBJ = $(SRC:.c=.o) wl_file.o
HDR = $(wildcard *.h) $(wildcard ../common/*.h)

.PHONY: all test clean
all: libwlcpd_iap2.a wlcpd

%.o: %.c $(HDR)
	$(CC) $(CFLAGS) $(INC) $(WARN) -c $< -o $@

wl_file.o: ../common/wl_file.c $(HDR)
	$(CC) $(CFLAGS) $(INC) $(WARN) -c $< -o $@

libwlcpd_iap2.a: $(OBJ)
	$(AR) rcs $@ $(OBJ)

wlcpd: wlcpd_main.c libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) $(WARN) wlcpd_main.c libwlcpd_iap2.a -o $@

test_wlcpd: tests/test_wlcpd.c $(IAP2:.c=.o) $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g $(IAP2) tests/test_wlcpd.c -o $@

test_daemon: tests/test_daemon.c libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g tests/test_daemon.c libwlcpd_iap2.a -o $@

test_app: tests/test_app.c libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g tests/test_app.c libwlcpd_iap2.a -o $@

test_core: tests/test_core.c wlcpd_core.c libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g tests/test_core.c libwlcpd_iap2.a -o $@

app_host: tests/app_host.c libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g tests/app_host.c libwlcpd_iap2.a -o $@

test_rg: tests/test_rg.c tests/rg_mailbox.h libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g tests/test_rg.c libwlcpd_iap2.a -o $@

test_crosscheck: tests/test_crosscheck.c tests/vectors_ref.h libwlcpd_iap2.a $(HDR)
	$(CC) $(CFLAGS) $(INC) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -Wno-missing-field-initializers $(SAN) -g tests/test_crosscheck.c libwlcpd_iap2.a -o $@

test: test_wlcpd test_daemon test_core test_app test_crosscheck test_rg wlcpd
	./test_wlcpd
	./test_daemon
	./test_core
	./test_app
	./test_crosscheck
	./test_rg
	@if [ -n "$(WLCP_RG_JAR)" ]; then sh tests/run_rg_consumer.sh || exit 1; \
	else echo "rg consumer check: SKIPPED (set WLCP_RG_JAR to the rg bridge's pmcp-rg.jar and WLCP_LSD_JAR to the converted lsd.jar)"; fi
	@if [ -n "$(WLCP_SAILPLAY_DIR)" ] && [ -d "$(WLCP_SAILPLAY_DIR)/carplay_proto" ]; then \
		python3 -I tests/interop_sailplay.py ./test_crosscheck "$(WLCP_SAILPLAY_DIR)" || exit 1; \
		python3 -I tests/interop_session.py ./test_crosscheck "$(WLCP_SAILPLAY_DIR)" || exit 1; \
	else echo "interop_sailplay: SKIPPED (set WLCP_SAILPLAY_DIR to a checkout of harbour-sailplay)"; fi

clean:
	rm -rf $(OBJ) libwlcpd_iap2.a test_wlcpd test_daemon test_core test_app test_crosscheck test_rg app_host wlcpd *.dSYM
