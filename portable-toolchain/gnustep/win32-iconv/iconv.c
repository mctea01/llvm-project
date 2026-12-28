/*===-- iconv.c - iconv() for gnustep-base on Windows -------------*- C -*-===*\
|*
|* Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
|* See https://llvm.org/LICENSE.txt for license information.
|* SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
|*
|* Without iconv gnustep-base knows only the encodings that have tables in
|* Unicode.m; Big5, GBK, Shift-JIS, Windows-1252 and so on need it.  This one
|* is MultiByteToWideChar and WideCharToMultiByte, one character at a time so
|* that it can stop where iconv() stops.
|*
\*===----------------------------------------------------------------------===*/

#include "iconv.h"

#include <windows.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
  CP_JOHAB = 1361,
  CP_DOS_ARABIC = 864,
  CP_EUCJP = 20932,
  CP_ISO2022JP = 50220,
  CP_GB18030 = 54936
};

struct gs_iconv_state {
  UINT cp;       /* the encoding that is not UTF-16LE; 0: both are */
  BOOL decode;   /* from cp to UTF-16LE */
  BOOL translit; /* //TRANSLIT: allow similar characters */
};

static const struct {
  const char *name;
  UINT cp;
} names[] = {
    {"ASCII", 20127},     {"BIG5", 950},       {"EUC-CN", 20936},
    {"EUC-JP", CP_EUCJP}, {"EUC-KR", 20949},   {"GB18030", CP_GB18030},
    {"GBK", 936},         {"KOI8-R", 20866},   {"KOI8-U", 21866},
    {"MACINTOSH", 10000}, {"SHIFT-JIS", 932},  {"UTF-7", CP_UTF7},
    {"UTF-8", CP_UTF8},   {"ISO-2022-JP", CP_ISO2022JP}};

/* The code page of a name without its // suffix; 0 if there is none. */
static UINT code_page(const char *name, size_t len) {
  UINT cp = 0;
  size_t i;

  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    if (strlen(names[i].name) == len && !_strnicmp(name, names[i].name, len))
      cp = names[i].cp;
  if (!cp && len > 2 && !_strnicmp(name, "CP", 2))
    cp = (UINT)strtoul(name + 2, NULL, 10);
  if (!cp && len > 9 && !_strnicmp(name, "ISO-8859-", 9))
    cp = 28590 + (UINT)strtoul(name + 9, NULL, 10);
  /* GB 2312 alone is not on every system; GBK contains it. */
  if (cp == 20936 && !IsValidCodePage(cp))
    cp = 936;
  return cp && IsValidCodePage(cp) ? cp : 0;
}

static BOOL is_utf16(const char *name, size_t len) {
  return len == 8 && !_strnicmp(name, "UTF-16LE", 8);
}

iconv_t iconv_open(const char *to, const char *from) {
  const char *slash = strstr(to, "//");
  size_t tolen = slash ? (size_t)(slash - to) : strlen(to);
  size_t fromlen = strcspn(from, "/");
  struct gs_iconv_state s = {0, FALSE, FALSE};
  iconv_t cd;

  s.translit = slash && !_stricmp(slash, "//TRANSLIT");
  if (is_utf16(to, tolen)) {
    s.decode = TRUE;
    if (!is_utf16(from, fromlen) && !(s.cp = code_page(from, fromlen)))
      goto invalid;
  } else if (!is_utf16(from, fromlen) || !(s.cp = code_page(to, tolen)))
    goto invalid;
  if (!(cd = malloc(sizeof(*cd)))) {
    errno = ENOMEM;
    return (iconv_t)-1;
  }
  *cd = s;
  return cd;

invalid:
  errno = EINVAL;
  return (iconv_t)-1;
}

int iconv_close(iconv_t cd) {
  free(cd);
  return 0;
}

static size_t fail(int e) {
  errno = e;
  return (size_t)-1;
}

/* ASCII bytes stand for themselves, also after other characters. */
static BOOL ascii_compatible(UINT cp) {
  return cp != CP_JOHAB && cp != CP_DOS_ARABIC;
}

/* Windows converts these only as a whole: they have shift states. */
static BOOL stateful(UINT cp) { return cp == CP_UTF7 || cp == CP_ISO2022JP; }

/* The flag that makes an invalid character an error. */
static DWORD wide_flags(UINT cp) {
  return stateful(cp) ? 0 : MB_ERR_INVALID_CHARS;
}

/* The length of the character at p, by its first bytes. */
static size_t char_length(UINT cp, const unsigned char *p, size_t left) {
  switch (cp) {
  case CP_UTF8:
    return p[0] < 0x80 ? 1 : p[0] < 0xE0 ? 2 : p[0] < 0xF0 ? 3 : 4;
  case CP_EUCJP:
    return p[0] == 0x8F ? 3 : p[0] == 0x8E || p[0] >= 0xA1 ? 2 : 1;
  case CP_GB18030:
    if (p[0] < 0x81 || p[0] == 0xFF)
      return 1;
    return left > 1 && p[1] >= 0x30 && p[1] <= 0x39 ? 4 : 2;
  default:
    return IsDBCSLeadByteEx(cp, p[0]) ? 2 : 1;
  }
}

static size_t decode(iconv_t cd, char **in, size_t *inleft, char **out,
                     size_t *outleft) {
  while (*inleft) {
    const unsigned char *p = (const unsigned char *)*in;
    size_t len = char_length(cd->cp, p, *inleft);
    char buf[4];
    WCHAR w[4];
    int n;

    if (len > *inleft)
      return fail(EINVAL); /* an incomplete character */
    if (p[0] < 0x80 && ascii_compatible(cd->cp)) {
      w[0] = p[0];
      n = 1;
    } else {
      memcpy(buf, p, len);
      if (cd->cp == CP_EUCJP && len > 1 && p[len - 1] < 0xA1)
        /* The code page takes the bytes of JIS X 0212 below for it. */
        return fail(EILSEQ);
      if (cd->cp == CP_EUCJP && len == 3) {
        /* JIS X 0212: the code page has two bytes for it. */
        buf[0] = p[1];
        buf[1] = p[2] & 0x7F;
      }
      n = MultiByteToWideChar(cd->cp, wide_flags(cd->cp), buf,
                              len == 3 && cd->cp == CP_EUCJP ? 2 : (int)len, w,
                              4);
      if (n <= 0)
        return fail(EILSEQ);
      /* Some code pages answer what they do not know with a NUL, two
         characters or (EUC-JP) a katakana dot instead of an error. */
      if (!w[0] || (n == 2 && !IS_SURROGATE_PAIR(w[0], w[1])) ||
          (cd->cp == CP_EUCJP && w[0] == 0x30FB && p[0] != 0xA1))
        return fail(EILSEQ);
    }
    if (*outleft < n * sizeof(WCHAR))
      return fail(E2BIG);
    memcpy(*out, w, n * sizeof(WCHAR));
    *out += n * sizeof(WCHAR);
    *outleft -= n * sizeof(WCHAR);
    *in += len;
    *inleft -= len;
  }
  return 0;
}

/* One character (n is 2 for a surrogate pair) to buf; 0 if cp has none. */
static int encode_char(UINT cp, DWORD flags, const WCHAR *w, int n, char *buf) {
  BOOL used = FALSE;
  int len;

  if (cp == CP_UTF8 || cp == CP_GB18030)
    /* These have every character, and take no default character. */
    return WideCharToMultiByte(cp, WC_ERR_INVALID_CHARS, w, n, buf, 8, NULL,
                               NULL);
  len = WideCharToMultiByte(cp, flags, w, n, buf, 8, NULL, &used);
  return used ? 0 : len;
}

static size_t encode(iconv_t cd, char **in, size_t *inleft, char **out,
                     size_t *outleft) {
  size_t similar = 0;

  while (*inleft) {
    WCHAR w[2] = {0, 0};
    int n = 1, len;
    char buf[8];

    if (*inleft < sizeof(WCHAR))
      return fail(EINVAL);
    memcpy(w, *in, sizeof(WCHAR));
    if (IS_LOW_SURROGATE(w[0]))
      return fail(EILSEQ);
    if (IS_HIGH_SURROGATE(w[0])) {
      if (*inleft < 2 * sizeof(WCHAR))
        return fail(EINVAL);
      memcpy(w, *in, 2 * sizeof(WCHAR));
      if (!IS_LOW_SURROGATE(w[1]))
        return fail(EILSEQ);
      n = 2;
    }
    if (w[0] < 0x80 && ascii_compatible(cd->cp)) {
      buf[0] = (char)w[0];
      len = 1;
    } else {
      len = encode_char(cd->cp, WC_NO_BEST_FIT_CHARS, w, n, buf);
      if (len <= 0 && cd->translit) {
        len = encode_char(cd->cp, 0, w, n, buf);
        similar += len > 0;
      }
      if (len <= 0)
        return fail(EILSEQ);
      if (cd->cp == CP_EUCJP && len == 2 && !(buf[1] & 0x80)) {
        buf[2] = buf[1] | 0x80;
        buf[1] = buf[0];
        buf[0] = (char)0x8F;
        len = 3;
      }
    }
    if (*outleft < (size_t)len)
      return fail(E2BIG);
    memcpy(*out, buf, len);
    *out += len;
    *outleft -= len;
    *in += n * sizeof(WCHAR);
    *inleft -= n * sizeof(WCHAR);
  }
  return similar;
}

/* UTF-7 and ISO-2022-JP: the whole input at once.  Windows does not report
 * characters that these do not have, so the encoded text is read back. */
static size_t convert_all(iconv_t cd, char **in, size_t *inleft, char **out,
                          size_t *outleft) {
  size_t unit = cd->decode ? 1 : sizeof(WCHAR);
  int n = (int)(*inleft / unit), len, good = n;
  WCHAR *check;

  if (*inleft / unit > INT_MAX / 8 || *inleft % unit)
    return fail(EINVAL);
  if (cd->decode) {
    len = MultiByteToWideChar(cd->cp, 0, *in, n, NULL, 0);
    if (len <= 0)
      return fail(EILSEQ);
    if (*outleft / sizeof(WCHAR) < (size_t)len)
      return fail(E2BIG);
    MultiByteToWideChar(cd->cp, 0, *in, n, (WCHAR *)*out, len);
    *out += len * sizeof(WCHAR);
    *outleft -= len * sizeof(WCHAR);
    *in += n;
    *inleft = 0;
    return 0;
  }
  len = WideCharToMultiByte(cd->cp, 0, (WCHAR *)*in, n, NULL, 0, NULL, NULL);
  if (len <= 0)
    return fail(EILSEQ);
  {
    char *bytes = malloc(len);
    int back, i;

    check = malloc((n + 1) * sizeof(WCHAR));
    if (!bytes || !check) {
      free(bytes);
      free(check);
      return fail(ENOMEM);
    }
    WideCharToMultiByte(cd->cp, 0, (WCHAR *)*in, n, bytes, len, NULL, NULL);
    back = MultiByteToWideChar(cd->cp, 0, bytes, len, check, n + 1);
    for (i = 0; i < n && i < back; i++)
      if (check[i] != ((WCHAR *)*in)[i])
        break;
    good = i;
    if (good < n) {
      /* Up to the character that did not survive. */
      len = good ? WideCharToMultiByte(cd->cp, 0, (WCHAR *)*in, good, bytes,
                                       len, NULL, NULL)
                 : 0;
    }
    free(check);
    if (*outleft < (size_t)len) {
      free(bytes);
      return fail(E2BIG);
    }
    memcpy(*out, bytes, len);
    free(bytes);
  }
  *out += len;
  *outleft -= len;
  *in += good * sizeof(WCHAR);
  *inleft -= good * sizeof(WCHAR);
  return *inleft ? fail(EILSEQ) : 0;
}

size_t iconv(iconv_t cd, char **in, size_t *inleft, char **out,
             size_t *outleft) {
  if (!in || !*in)
    return 0; /* no state between calls */
  if (!cd->cp) {
    size_t n = *inleft < *outleft ? *inleft : *outleft;
    n -= n % sizeof(WCHAR);
    memcpy(*out, *in, n);
    *in += n;
    *inleft -= n;
    *out += n;
    *outleft -= n;
    return !*inleft ? 0 : fail(*inleft < sizeof(WCHAR) ? EINVAL : E2BIG);
  }
  if (stateful(cd->cp))
    return convert_all(cd, in, inleft, out, outleft);
  return cd->decode ? decode(cd, in, inleft, out, outleft)
                    : encode(cd, in, inleft, out, outleft);
}
