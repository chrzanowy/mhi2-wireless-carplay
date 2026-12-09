# SPDX-License-Identifier: GPL-3.0-or-later
.PHONY: test libs
test:
	./test.sh

# cross-build the two libraries (needs docker, image qnx65-armv7-toolchain:8.5); OUT must not exist
libs:
	bash bthook/build.sh $(OUT)
