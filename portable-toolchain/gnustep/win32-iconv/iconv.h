/*===-- iconv.h - iconv() for gnustep-base on Windows -------------*- C -*-===*\
|*
|* Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
|* See https://llvm.org/LICENSE.txt for license information.
|* SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
|*
|* The part of POSIX iconv() that gnustep-base's Unicode.m uses, between
|* UTF-16LE and the code pages that Windows has.  The names are private, so
|* that a program with a real libiconv keeps using that.
|*
\*===----------------------------------------------------------------------===*/

#ifndef GNUSTEP_WIN32_ICONV_H
#define GNUSTEP_WIN32_ICONV_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gs_iconv_state *iconv_t;

#define iconv_open gs_iconv_open
#define iconv gs_iconv
#define iconv_close gs_iconv_close

iconv_t iconv_open(const char *to, const char *from);
size_t iconv(iconv_t cd, char **in, size_t *inleft, char **out,
             size_t *outleft);
int iconv_close(iconv_t cd);

#ifdef __cplusplus
}
#endif

#endif
