/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Our own config.h for FAAD2 2.11.4, used instead of its CMake build (fetch-codecs.sh copies it to the source root, where
   libfaad/common.h includes "../config.h"). Fixed-point, AAC-LC only (LC_ONLY_DECODER: no Main/LTP/LD/SSR/ER, no SBR/PS, no
   DRM), no dynamic range control. */
#ifndef AUDIO_FAAD_CONFIG_H
#define AUDIO_FAAD_CONFIG_H
#define HAVE_INTTYPES_H 1
#define HAVE_MEMCPY 1
#define HAVE_STRING_H 1
#define HAVE_STRINGS_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_LRINTF 1
#define PACKAGE_VERSION "2.11.4"
#define FIXED_POINT 1
#define LC_ONLY_DECODER 1
#define DISABLE_SBR 1
#endif
