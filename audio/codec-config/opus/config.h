/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Our own config.h for libopus 1.5.2, used instead of its configure script (fetch-codecs.sh compiles the sources directly).
   Fixed-point build, portable C only (no SSE/NEON/inline asm, no run-time CPU detection), no deep-learning extensions, no float
   API. Stack arrays use C99 variable-length arrays (gcc 8.5 for QNX and clang both have them). */
#ifndef AUDIO_OPUS_CONFIG_H
#define AUDIO_OPUS_CONFIG_H
#define OPUS_BUILD 1
#define FIXED_POINT 1
#define DISABLE_FLOAT_API 1
#define VAR_ARRAYS 1
#define HAVE_LRINT 1
#define HAVE_LRINTF 1
#define PACKAGE_VERSION "1.5.2"
#endif
