/* SPDX-License-Identifier: MIT */
/*
 * RinOS libc - wchar.h
 * ワイド文字サポート
 */

#ifndef _WCHAR_H
#define _WCHAR_H
#define __STDC_VERSION_WCHAR_H__ 202311L


#include "features.h"
#include "stddef.h"
#include "stdint.h"
#include "limits.h"
#include "stdarg.h"
#include "wctype.h"
#include "errno.h"
/* Allocation for the converted subject text; the libc runtime provides these. */
#ifndef _RIN_WCHAR_ALLOC_DECLS
#define _RIN_WCHAR_ALLOC_DECLS
void* malloc(size_t size);
void free(void* ptr);
#endif
#if defined(RIN_USERSPACE)
#include "locale.h"
#endif
#if defined(__LDBL_MANT_DIG__) && defined(__LDBL_MAX_EXP__) && \
    __LDBL_MANT_DIG__ == 64 && __LDBL_MAX_EXP__ == 16384 && \
    defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define RIN_FP_PARSE_BINARY80 1
#endif
#include "internal/rin_float_parse.h"
#ifdef RIN_FP_PARSE_BINARY80
#undef RIN_FP_PARSE_BINARY80
#endif
#include "../libunicode/rin_unicode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* wchar_t型 - C++ではビルトイン型、Cでのみ定義 */
#if !defined(__cplusplus) && !defined(_WCHAR_T_DEFINED)
#define _WCHAR_T_DEFINED
typedef int wchar_t;
#endif

/* NULL文字 */
#define WCHAR_NULL L'\0'

/* ═══════════════════════════════════════════════════════════════
 * ワイド文字列操作
 * _MSVCRT_COMPAT定義時はmsvcrt.cの実装を使用
 * ═══════════════════════════════════════════════════════════════*/

#ifndef _MSVCRT_COMPAT

static inline size_t wcslen(const wchar_t* s) {
    size_t len = 0;
    while (*s++) len++;
    return len;
}

/* Bounded wide-string APIs are available inline to freestanding consumers;
 * the runtime owner exports the same functions for ABI-linked consumers. */
#if defined(RIN_WCHAR_IMPLEMENTATION)
size_t wcsnlen(const wchar_t* string, size_t maxlen);
wchar_t* wcsdup(const wchar_t* string);
size_t wcslcpy(wchar_t* destination, const wchar_t* source, size_t size);
size_t wcslcat(wchar_t* destination, const wchar_t* source, size_t size);
#else
static inline size_t wcsnlen(const wchar_t* string, size_t maxlen) {
    size_t length = 0u;
    while (length < maxlen && string[length] != L'\0') ++length;
    return length;
}

wchar_t* wcsdup(const wchar_t* string);

#if defined(__RIN_FEATURES_POSIX_2024) || \
    defined(__RIN_FEATURES_GNU) || defined(__RIN_FEATURES_DEFAULT)
static inline size_t wcslcpy(wchar_t* destination, const wchar_t* source,
                             size_t size) {
    size_t source_length = 0u;
    size_t copied = 0u;
    while (source[source_length] != L'\0') ++source_length;
    if (size != 0u) {
        while (copied < size - 1u && source[copied] != L'\0') {
            destination[copied] = source[copied];
            ++copied;
        }
        destination[copied] = L'\0';
    }
    return source_length;
}

static inline size_t wcslcat(wchar_t* destination, const wchar_t* source,
                             size_t size) {
    size_t destination_length = 0u;
    size_t source_length = 0u;
    size_t copied = 0u;
    while (destination_length < size &&
           destination[destination_length] != L'\0')
        ++destination_length;
    while (source[source_length] != L'\0') ++source_length;
    if (destination_length == size) return size + source_length;
    while (copied < size - destination_length - 1u &&
           source[copied] != L'\0') {
        destination[destination_length + copied] = source[copied];
        ++copied;
    }
    destination[destination_length + copied] = L'\0';
    return destination_length + source_length;
}
#endif
#endif

static inline wchar_t* wcscpy(wchar_t* dest, const wchar_t* src) {
    wchar_t* d = dest;
    while ((*d++ = *src++));
    return dest;
}

static inline wchar_t* wcsncpy(wchar_t* dest, const wchar_t* src, size_t n) {
    wchar_t* d = dest;
    while (n && (*d++ = *src++)) n--;
    while (n--) *d++ = L'\0';
    return dest;
}

static inline wchar_t* wcscat(wchar_t* dest, const wchar_t* src) {
    wchar_t* d = dest;
    while (*d) d++;
    while ((*d++ = *src++));
    return dest;
}

static inline int wcscmp(const wchar_t* s1, const wchar_t* s2) {
    while (*s1 && *s1 == *s2) { s1++; s2++; }
    return *s1 < *s2 ? -1 : (*s1 > *s2 ? 1 : 0);
}

static inline int wcsncmp(const wchar_t* s1, const wchar_t* s2, size_t n) {
    while (n && *s1 && *s1 == *s2) { s1++; s2++; n--; }
    return n ? (*s1 < *s2 ? -1 : (*s1 > *s2 ? 1 : 0)) : 0;
}

static inline wchar_t* wcschr(const wchar_t* s, wchar_t c) {
    while (*s) {
        if (*s == c) return (wchar_t*)s;
        s++;
    }
    return (c == L'\0') ? (wchar_t*)s : NULL;
}

/* GNU end-pointer APIs are exported by string_runtime.c. */
#if defined(__RIN_FEATURES_GNU) || defined(RIN_WCHAR_IMPLEMENTATION)
wchar_t* wcschrnul(const wchar_t* string, wchar_t character);
wchar_t* wmempcpy(wchar_t* destination, const wchar_t* source, size_t count);
#endif

static inline wchar_t* wcsrchr(const wchar_t* s, wchar_t c) {
    const wchar_t* last = NULL;
    while (*s) {
        if (*s == c) last = s;
        s++;
    }
    return (c == L'\0') ? (wchar_t*)s : (wchar_t*)last;
}

static inline wchar_t* wcsstr(const wchar_t* haystack, const wchar_t* needle) {
    if (!*needle) return (wchar_t*)haystack;
    for (; *haystack; haystack++) {
        const wchar_t* h = haystack;
        const wchar_t* n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (wchar_t*)haystack;
    }
    return NULL;
}

static inline wchar_t* wcsncat(wchar_t* dest, const wchar_t* src, size_t n) {
    wchar_t* d = dest;
    while (*d) d++;
    while (n && *src) { *d++ = *src++; n--; }
    *d = L'\0';
    return dest;
}

static inline int wcscoll(const wchar_t* s1, const wchar_t* s2) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    return rin_locale_current_wcscoll32((const uint32_t*)s1,
                                        (const uint32_t*)s2);
#else
    return rin_unicode_wcscoll32((const uint32_t*)s1, (const uint32_t*)s2);
#endif
}

static inline size_t wcsxfrm(wchar_t* dest, const wchar_t* src, size_t n) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    return rin_locale_current_wcsxfrm32((uint32_t*)dest,
                                        (const uint32_t*)src, n);
#else
    return rin_unicode_wcsxfrm32((uint32_t*)dest, (const uint32_t*)src, n);
#endif
}

#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
static inline int wcscoll_l(const wchar_t* s1, const wchar_t* s2,
                            locale_t locale) {
    return rin_locale_wcscoll32(locale, (const uint32_t*)s1,
                                (const uint32_t*)s2);
}

static inline size_t wcsxfrm_l(wchar_t* dest, const wchar_t* src, size_t n,
                               locale_t locale) {
    return rin_locale_wcsxfrm32(locale, (uint32_t*)dest,
                                (const uint32_t*)src, n);
}
#endif

#if defined(_WIN32)
/* Hosted Windows: the host CRT owns wcsspn(); a static body would clash with
 * the extern declaration in the host wchar.h. */
size_t wcsspn(const wchar_t* s, const wchar_t* accept);
#else
static inline size_t wcsspn(const wchar_t* s, const wchar_t* accept) {
    size_t count = 0;
    while (*s) {
        const wchar_t* a = accept;
        int found = 0;
        while (*a) { if (*s == *a++) { found = 1; break; } }
        if (!found) break;
        s++; count++;
    }
    return count;
}
#endif

static inline size_t wcscspn(const wchar_t* s, const wchar_t* reject) {
    size_t count = 0;
    while (*s) {
        const wchar_t* r = reject;
        while (*r) { if (*s == *r++) return count; }
        s++; count++;
    }
    return count;
}

static inline wchar_t* wcspbrk(const wchar_t* s, const wchar_t* accept) {
    while (*s) {
        const wchar_t* a = accept;
        while (*a) { if (*s == *a++) return (wchar_t*)s; }
        s++;
    }
    return NULL;
}

static inline wchar_t* wcstok(wchar_t* str, const wchar_t* delim, wchar_t** saveptr) {
    wchar_t* token;
    if (str) *saveptr = str;
    if (!*saveptr) return NULL;

    /* Skip leading delimiters */
    *saveptr += wcsspn(*saveptr, delim);
    if (!**saveptr) { *saveptr = NULL; return NULL; }

    token = *saveptr;
    *saveptr += wcscspn(*saveptr, delim);
    if (**saveptr) { **saveptr = L'\0'; (*saveptr)++; }
    else *saveptr = NULL;
    return token;
}

#endif /* !_MSVCRT_COMPAT */

/* ═══════════════════════════════════════════════════════════════
 * ワイドメモリ操作
 * ═══════════════════════════════════════════════════════════════*/

static inline wchar_t* wmemcpy(wchar_t* dest, const wchar_t* src, size_t n) {
    for (size_t i = 0; i < n; i++) dest[i] = src[i];
    return dest;
}

static inline wchar_t* wmemmove(wchar_t* dest, const wchar_t* src, size_t n) {
    uintptr_t dest_address = (uintptr_t)dest;
    uintptr_t src_address = (uintptr_t)src;
    if (n == 0u || dest == src) return dest;
    if (dest_address < src_address) {
        for (size_t i = 0; i < n; i++) dest[i] = src[i];
    } else {
        for (size_t i = n; i > 0; i--) dest[i-1] = src[i-1];
    }
    return dest;
}

static inline int wmemcmp(const wchar_t* s1, const wchar_t* s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i]) return s1[i] < s2[i] ? -1 : 1;
    }
    return 0;
}

static inline wchar_t* wmemchr(const wchar_t* s, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == c) return (wchar_t*)&s[i];
    }
    return NULL;
}

static inline wchar_t* wmemset(wchar_t* s, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; i++) s[i] = c;
    return s;
}

#ifndef _MSVCRT_COMPAT
/* XSI display-column width helpers.  The locale-aware predicate keeps the
 * C/POSIX locale's printable repertoire ASCII-only; other supported locales
 * use the Unicode classification snapshot. */
static inline int wcwidth(wchar_t wc) {
    uint32_t character = (uint32_t)wc;
    if (character == 0u) return 0;
#if defined(RIN_USERSPACE) && !defined(MIDL_PASS)
    if (!rin_locale_current_wide_print_test(character)) return -1;
#else
    if (!rin_unicode_isprint(character)) return -1;
#endif
    return rin_unicode_cell_width(character);
}

static inline int wcswidth(const wchar_t* string, size_t count) {
    int columns = 0;
    if (!string) return -1;
    while (count != 0u && *string != L'\0') {
        int width = wcwidth(*string++);
        if (width < 0 || width > INT_MAX - columns) return -1;
        columns += width;
        --count;
    }
    return columns;
}
#endif /* !_MSVCRT_COMPAT */

/* ═══════════════════════════════════════════════════════════════
 * ワイド文字I/O
 * ═══════════════════════════════════════════════════════════════*/

#ifndef _FILE_DECLARED
#define _FILE_DECLARED
struct _FILE;
typedef struct _FILE FILE;
#endif

int fwide(FILE* stream, int mode);
FILE* open_wmemstream(wchar_t** buffer, size_t* size);
wint_t fgetwc(FILE* stream);
wchar_t* fgetws(wchar_t* s, int n, FILE* stream);
wint_t fputwc(wchar_t c, FILE* stream);
int fputws(const wchar_t* s, FILE* stream);
wint_t getwc(FILE* stream);
wint_t getwchar(void);
wint_t putwc(wchar_t c, FILE* stream);
wint_t putwchar(wchar_t c);
wint_t ungetwc(wint_t c, FILE* stream);
#if defined(__RIN_FEATURES_GNU)
wint_t fgetwc_unlocked(FILE* stream);
wchar_t* fgetws_unlocked(wchar_t* s, int n, FILE* stream);
wint_t fputwc_unlocked(wchar_t c, FILE* stream);
int fputws_unlocked(const wchar_t* s, FILE* stream);
wint_t getwc_unlocked(FILE* stream);
wint_t getwchar_unlocked(void);
wint_t putwc_unlocked(wchar_t c, FILE* stream);
wint_t putwchar_unlocked(wchar_t c);
#endif

/* ═══════════════════════════════════════════════════════════════
 * ワイド文字printf/scanf
 * ═══════════════════════════════════════════════════════════════*/

int fwprintf(FILE* stream, const wchar_t* format, ...);
int fwscanf(FILE* stream, const wchar_t* format, ...);
int vfwprintf(FILE* stream, const wchar_t* format, va_list ap);
int vfwscanf(FILE* stream, const wchar_t* format, va_list ap);
int vswprintf(wchar_t* s, size_t n, const wchar_t* format, va_list ap);
int vswscanf(const wchar_t* s, const wchar_t* format, va_list ap);
int vwprintf(const wchar_t* format, va_list ap);
int vwscanf(const wchar_t* format, va_list ap);
int wprintf(const wchar_t* format, ...);
int wscanf(const wchar_t* format, ...);
int swprintf(wchar_t* s, size_t n, const wchar_t* format, ...);
int swscanf(const wchar_t* s, const wchar_t* format, ...);

/* ═══════════════════════════════════════════════════════════════
 * Multibyte / wide conversion
 * ═══════════════════════════════════════════════════════════════*/

typedef rin_unicode_mbstate_t mbstate_t;

#ifndef MB_CUR_MAX
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
#define MB_CUR_MAX rin_locale_current_mb_cur_max()
#else
#define MB_CUR_MAX 4
#endif
#endif

/* これらの関数は stdlib.h でも定義されているので、重複を避ける */
#if !defined(_MSVCRT_COMPAT) && !defined(_STDLIB_WCHAR_FUNCS_DEFINED)
#define _STDLIB_WCHAR_FUNCS_DEFINED

static inline int mbtowc(wchar_t* pwc, const char* s, size_t n) {
#if defined(RIN_USERSPACE)
    return rin_locale_current_mbtowc32((uint32_t*)pwc, s, n);
#else
    return rin_unicode_mbtowc32((uint32_t*)pwc, s, n);
#endif
}

static inline int wctomb(char* s, wchar_t wc) {
#if defined(RIN_USERSPACE)
    return rin_locale_current_wctomb32(s, (uint32_t)wc);
#else
    if (!s) return 0;
    return rin_unicode_wctomb32(s, (uint32_t)wc);
#endif
}

static inline size_t mbstowcs(wchar_t* dest, const char* src, size_t n) {
#if defined(RIN_USERSPACE)
    return rin_locale_current_mbstowcs32((uint32_t*)dest, src, n);
#else
    return rin_unicode_mbstowcs32((uint32_t*)dest, src, n);
#endif
}

static inline size_t wcstombs(char* dest, const wchar_t* src, size_t n) {
#if defined(RIN_USERSPACE)
    return rin_locale_current_wcstombs32(dest, (const uint32_t*)src, n);
#else
    return rin_unicode_wcstombs32(dest, (const uint32_t*)src, n);
#endif
}

#endif /* !_MSVCRT_COMPAT && !_STDLIB_WCHAR_FUNCS_DEFINED */

/* ═══════════════════════════════════════════════════════════════
 * ワイド文字数値変換
 * ═══════════════════════════════════════════════════════════════*/

#ifndef RIN_WC_FLOAT_MAX
#define RIN_WC_FLOAT_MAX 4096u
#endif

typedef struct rin_wc_float_input {
    char* text;
    const wchar_t* start;
    size_t length;
    int too_long;
    int alloc_failed;
    int owned;
} rin_wc_float_input;

/* The ASCII run is measured first and copied into storage of exactly that
 * length, so any subject length is converted with memory proportional to the
 * caller's string.  The float grammar decides the consumed prefix. */
static inline void rin_wc_float_release(rin_wc_float_input* input) {
    if (input->owned) {
        free(input->text);
        input->owned = 0;
    }
}

static inline rin_wc_float_input rin_wc_float_prepare(const wchar_t* nptr) {
    rin_wc_float_input input;
    const wchar_t* cursor = nptr;
    size_t run = 0u;
    input.start = nptr;
    input.length = 0u;
    input.too_long = 0;
    input.alloc_failed = 0;
    input.owned = 0;
    input.text = (char*)"";
    if (!nptr) return input;
    /* The binary parser owns ASCII C-locale whitespace.  Skip any additional
     * wide whitespace here, while retaining the original pointer for the
     * no-conversion endptr contract. */
    /* U+3000 IDEOGRAPHIC SPACE stays leading whitespace in the C locale: the
     * C-locale ctype rule is ASCII-only, but the wide conversion contract keeps
     * U+3000 handling (see LIBC-WIDE-SCANF-ISWSPACE-01). */
    while (iswspace((wint_t)*cursor) || *cursor == (wchar_t)0x3000) ++cursor;
    input.start = cursor;
    while (cursor[run] && (unsigned int)cursor[run] <= 0x7fu) ++run;
    input.text = (char*)malloc(run + 1u);
    if (!input.text) {
        input.text = (char*)"";
        input.alloc_failed = 1;
        input.too_long = 1;
        return input;
    }
    input.owned = 1;
    for (size_t index = 0u; index < run; ++index)
        input.text[index] = (char)cursor[index];
    input.length = run;
    input.text[run] = '\0';
    return input;
}

static inline double wcstod(const wchar_t* nptr, wchar_t** endptr) {
    rin_wc_float_input input = rin_wc_float_prepare(nptr);
    rin_float_parse_result parsed;
    const wchar_t* original = nptr;
    if (!nptr) {
        if (endptr) *endptr = (wchar_t*)0;
        errno = EINVAL;
        rin_wc_float_release(&input);
        return 0.0;
    }
    if (input.too_long) {
        if (endptr) *endptr = (wchar_t*)(input.start + input.length);
        errno = input.alloc_failed ? ENOMEM : ERANGE;
        rin_wc_float_release(&input);
        return 0.0;
    }
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    parsed = rin_float_parse_binary64_radix(
        input.text, rin_locale_current_decimal_point());
#else
    parsed = rin_float_parse_binary64(input.text);
#endif
    if (endptr) {
        *endptr = parsed.converted
                      ? (wchar_t*)(input.start + (parsed.end - input.text))
                      : (wchar_t*)original;
    }
    if (parsed.invalid_input) errno = EINVAL;
    else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact)) errno = ERANGE;
    rin_wc_float_release(&input);
    return rin_float_parse_binary64_value(parsed.bits);
}

static inline float wcstof(const wchar_t* nptr, wchar_t** endptr) {
    rin_wc_float_input input = rin_wc_float_prepare(nptr);
    rin_float_parse_result parsed;
    const wchar_t* original = nptr;
    if (!nptr) {
        if (endptr) *endptr = (wchar_t*)0;
        errno = EINVAL;
        rin_wc_float_release(&input);
        return 0.0f;
    }
    if (input.too_long) {
        if (endptr) *endptr = (wchar_t*)(input.start + input.length);
        errno = input.alloc_failed ? ENOMEM : ERANGE;
        rin_wc_float_release(&input);
        return 0.0f;
    }
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    parsed = rin_float_parse_binary32_radix(
        input.text, rin_locale_current_decimal_point());
#else
    parsed = rin_float_parse_binary32(input.text);
#endif
    if (endptr) {
        *endptr = parsed.converted
                      ? (wchar_t*)(input.start + (parsed.end - input.text))
                      : (wchar_t*)original;
    }
    if (parsed.invalid_input) errno = EINVAL;
    else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact)) errno = ERANGE;
    rin_wc_float_release(&input);
    return rin_float_parse_binary32_value(parsed.bits);
}

#if !defined(__RINOS__) || defined(RINOS_ABI_HAS_LONG_DOUBLE)
static inline long double wcstold(const wchar_t* nptr, wchar_t** endptr) {
    rin_wc_float_input input = rin_wc_float_prepare(nptr);
    const wchar_t* original = nptr;
    if (!nptr) {
        if (endptr) *endptr = (wchar_t*)0;
        errno = EINVAL;
        rin_wc_float_release(&input);
        return 0.0;
    }
    if (input.too_long) {
        if (endptr) *endptr = (wchar_t*)(input.start + input.length);
        errno = input.alloc_failed ? ENOMEM : ERANGE;
        rin_wc_float_release(&input);
        return 0.0;
    }
#if defined(RIN_FP_HAS_BINARY80)
    {
        rin_long_double_parse_result parsed =
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
            rin_float_parse_binary80_radix(
                input.text, rin_locale_current_decimal_point());
#else
            rin_float_parse_binary80(input.text);
#endif
        if (endptr) {
            *endptr = parsed.converted
                          ? (wchar_t*)(input.start + (parsed.end - input.text))
                          : (wchar_t*)original;
        }
        if (parsed.invalid_input) errno = EINVAL;
        else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact))
            errno = ERANGE;
        rin_wc_float_release(&input);
        return parsed.value;
    }
#else
    {
        rin_float_parse_result parsed =
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
            rin_float_parse_binary64_radix(
                input.text, rin_locale_current_decimal_point());
#else
            rin_float_parse_binary64(input.text);
#endif
        if (endptr) {
            *endptr = parsed.converted
                          ? (wchar_t*)(input.start + (parsed.end - input.text))
                          : (wchar_t*)original;
        }
        if (parsed.invalid_input) errno = EINVAL;
        else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact))
            errno = ERANGE;
        rin_wc_float_release(&input);
        return (long double)rin_float_parse_binary64_value(parsed.bits);
    }
#endif
}
#endif

/* Wide integer conversion uses the same bounded, overflow-safe contract as
 * the narrow libc parser.  The previous implementation accumulated directly
 * in long, so wcstoll/wcstoull truncated on LLP64 and signed overflow was
 * undefined.  Keep the candidate magnitude unsigned until the target range
 * has been checked, and consume all valid digits after an overflow. */
typedef struct rin_wc_integer_result {
    unsigned long long magnitude;
    const wchar_t* end;
    int negative;
    int any;
    int overflow;
} rin_wc_integer_result;

typedef int (*rin_wc_integer_space_test)(wint_t character,
                                         const void* context);

static inline int rin_wc_integer_current_space(wint_t character,
                                                const void* context) {
    (void)context;
    return iswspace(character);
}

#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
/* The _l floating converters apply the supplied locale to leading wide
 * whitespace and the decimal separator. The ASCII staging buffer preserves
 * a one-to-one offset so parser end pointers map back to wchar_t. */
static inline rin_wc_float_input rin_wc_float_prepare_locale(
    const wchar_t* nptr, locale_t locale) {
    rin_wc_float_input input;
    const wchar_t* cursor = nptr;
    size_t run = 0u;
    input.start = nptr;
    input.length = 0u;
    input.too_long = 0;
    input.alloc_failed = 0;
    input.owned = 0;
    input.text = (char*)"";
    if (!nptr) return input;
    while (rin_locale_wide_ctype_test(
        locale, (uint32_t)*cursor, RIN_LOCALE_CTYPE_SPACE))
        ++cursor;
    input.start = cursor;
    while (cursor[run] && (uint32_t)cursor[run] <= 0x7fu) ++run;
    input.text = (char*)malloc(run + 1u);
    if (!input.text) {
        input.text = (char*)"";
        input.alloc_failed = 1;
        input.too_long = 1;
        return input;
    }
    input.owned = 1;
    for (size_t index = 0u; index < run; ++index)
        input.text[index] = (char)cursor[index];
    input.length = run;
    input.text[run] = '\0';
    return input;
}

static inline double wcstod_l(const wchar_t* nptr, wchar_t** endptr,
                              locale_t locale) {
    rin_wc_float_input input = rin_wc_float_prepare_locale(nptr, locale);
    rin_float_parse_result parsed;
    if (!nptr) {
        if (endptr) *endptr = (wchar_t*)0;
        errno = EINVAL;
        rin_wc_float_release(&input);
        return 0.0;
    }
    if (input.too_long) {
        if (endptr) *endptr = (wchar_t*)(input.start + input.length);
        errno = input.alloc_failed ? ENOMEM : ERANGE;
        rin_wc_float_release(&input);
        return 0.0;
    }
    parsed = rin_float_parse_binary64_radix(
        input.text, rin_locale_decimal_point_l(locale));
    if (endptr)
        *endptr = parsed.converted
                      ? (wchar_t*)(input.start + (parsed.end - input.text))
                      : (wchar_t*)nptr;
    if (parsed.invalid_input) errno = EINVAL;
    else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact)) errno = ERANGE;
    rin_wc_float_release(&input);
    return rin_float_parse_binary64_value(parsed.bits);
}

static inline float wcstof_l(const wchar_t* nptr, wchar_t** endptr,
                             locale_t locale) {
    rin_wc_float_input input = rin_wc_float_prepare_locale(nptr, locale);
    rin_float_parse_result parsed;
    if (!nptr) {
        if (endptr) *endptr = (wchar_t*)0;
        errno = EINVAL;
        rin_wc_float_release(&input);
        return 0.0f;
    }
    if (input.too_long) {
        if (endptr) *endptr = (wchar_t*)(input.start + input.length);
        errno = input.alloc_failed ? ENOMEM : ERANGE;
        rin_wc_float_release(&input);
        return 0.0f;
    }
    parsed = rin_float_parse_binary32_radix(
        input.text, rin_locale_decimal_point_l(locale));
    if (endptr)
        *endptr = parsed.converted
                      ? (wchar_t*)(input.start + (parsed.end - input.text))
                      : (wchar_t*)nptr;
    if (parsed.invalid_input) errno = EINVAL;
    else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact)) errno = ERANGE;
    rin_wc_float_release(&input);
    return rin_float_parse_binary32_value(parsed.bits);
}

#if !defined(__RINOS__) || defined(RINOS_ABI_HAS_LONG_DOUBLE)
static inline long double wcstold_l(const wchar_t* nptr, wchar_t** endptr,
                                    locale_t locale) {
    rin_wc_float_input input = rin_wc_float_prepare_locale(nptr, locale);
    if (!nptr) {
        if (endptr) *endptr = (wchar_t*)0;
        errno = EINVAL;
        rin_wc_float_release(&input);
        return 0.0;
    }
    if (input.too_long) {
        if (endptr) *endptr = (wchar_t*)(input.start + input.length);
        errno = input.alloc_failed ? ENOMEM : ERANGE;
        rin_wc_float_release(&input);
        return 0.0;
    }
#if defined(RIN_FP_HAS_BINARY80)
    {
        rin_long_double_parse_result parsed = rin_float_parse_binary80_radix(
            input.text, rin_locale_decimal_point_l(locale));
        if (endptr)
            *endptr = parsed.converted
                          ? (wchar_t*)(input.start + (parsed.end - input.text))
                          : (wchar_t*)nptr;
        if (parsed.invalid_input) errno = EINVAL;
        else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact))
            errno = ERANGE;
        rin_wc_float_release(&input);
        return parsed.value;
    }
#else
    {
        rin_float_parse_result parsed = rin_float_parse_binary64_radix(
            input.text, rin_locale_decimal_point_l(locale));
        if (endptr)
            *endptr = parsed.converted
                          ? (wchar_t*)(input.start + (parsed.end - input.text))
                          : (wchar_t*)nptr;
        if (parsed.invalid_input) errno = EINVAL;
        else if (parsed.range_direction != 0 || (parsed.subnormal && parsed.inexact))
            errno = ERANGE;
        rin_wc_float_release(&input);
        return (long double)rin_float_parse_binary64_value(parsed.bits);
    }
#endif
}
#endif

static inline int wcsncasecmp_l(const wchar_t* left, const wchar_t* right,
                                size_t count, locale_t locale) {
    size_t index;
    for (index = 0u; index < count; ++index) {
        uint32_t left_folded = rin_locale_wide_ctype_map(
            locale, (uint32_t)left[index], RIN_LOCALE_CTYPE_TOLOWER);
        uint32_t right_folded = rin_locale_wide_ctype_map(
            locale, (uint32_t)right[index], RIN_LOCALE_CTYPE_TOLOWER);
        if (left_folded != right_folded)
            return left_folded < right_folded ? -1 : 1;
        if (left[index] == L'\0' || right[index] == L'\0') return 0;
    }
    return 0;
}

static inline int wcscasecmp_l(const wchar_t* left, const wchar_t* right,
                               locale_t locale) {
    return wcsncasecmp_l(left, right, SIZE_MAX, locale);
}
#endif

static inline int rin_wc_integer_locale_space(wint_t character,
                                               const void* context) {
    return rin_locale_wide_ctype_test(
        (locale_t)context, (uint32_t)character, RIN_LOCALE_CTYPE_SPACE);
}
#endif

static inline int rin_wc_integer_digit(wchar_t value) {
    if (value >= L'0' && value <= L'9') return (int)(value - L'0');
    if (value >= L'a' && value <= L'z') return (int)(value - L'a') + 10;
    if (value >= L'A' && value <= L'Z') return (int)(value - L'A') + 10;
    return -1;
}

static inline rin_wc_integer_result rin_wc_integer_parse_with_space(
    const wchar_t* nptr, int base, unsigned long long positive_limit,
    unsigned long long negative_limit,
    rin_wc_integer_space_test space_test, const void* space_context) {
    rin_wc_integer_result result;
    const wchar_t* original = nptr;
    const wchar_t* cursor;
    unsigned long long limit;
    int digit;

    result.magnitude = 0ULL;
    result.end = nptr;
    result.negative = 0;
    result.any = 0;
    result.overflow = 0;
    if (!nptr) {
        errno = EINVAL;
        return result;
    }
    if (base != 0 && (base < 2 || base > 36)) {
        errno = EINVAL;
        return result;
    }
    cursor = nptr;
    while (space_test((wint_t)*cursor, space_context)) ++cursor;
    if (*cursor == L'-') {
        result.negative = 1;
        ++cursor;
    } else if (*cursor == L'+') {
        ++cursor;
    }
    limit = result.negative ? negative_limit : positive_limit;

    if (base == 0) {
        if (cursor[0] == L'0') {
            if ((cursor[1] == L'x' || cursor[1] == L'X') &&
                rin_wc_integer_digit(cursor[2]) >= 0 &&
                rin_wc_integer_digit(cursor[2]) < 16) {
                base = 16;
                cursor += 2;
            } else if ((cursor[1] == L'b' || cursor[1] == L'B') &&
                       (rin_wc_integer_digit(cursor[2]) == 0 ||
                        rin_wc_integer_digit(cursor[2]) == 1)) {
                base = 2;
                cursor += 2;
            } else {
                base = 8;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && cursor[0] == L'0' &&
               (cursor[1] == L'x' || cursor[1] == L'X') &&
               rin_wc_integer_digit(cursor[2]) >= 0 &&
               rin_wc_integer_digit(cursor[2]) < 16) {
        cursor += 2;
    } else if (base == 2 && cursor[0] == L'0' &&
               (cursor[1] == L'b' || cursor[1] == L'B') &&
               (rin_wc_integer_digit(cursor[2]) == 0 ||
                rin_wc_integer_digit(cursor[2]) == 1)) {
        cursor += 2;
    }
    while ((digit = rin_wc_integer_digit(*cursor)) >= 0 && digit < base) {
        result.any = 1;
        if (!result.overflow) {
            const unsigned long long value = (unsigned long long)digit;
            const unsigned long long radix = (unsigned long long)base;
            if (result.magnitude > (limit - value) / radix) {
                result.magnitude = limit;
                result.overflow = 1;
            } else {
                result.magnitude = result.magnitude * radix + value;
            }
        }
        ++cursor;
    }
    if (!result.any) {
        result.end = original;
        return result;
    }
    result.end = cursor;
    if (result.overflow) errno = ERANGE;
    return result;
}

static inline rin_wc_integer_result rin_wc_integer_parse(
    const wchar_t* nptr, int base, unsigned long long positive_limit,
    unsigned long long negative_limit) {
    return rin_wc_integer_parse_with_space(
        nptr, base, positive_limit, negative_limit,
        rin_wc_integer_current_space, (const void*)0);
}

#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
static inline rin_wc_integer_result rin_wc_integer_parse_locale(
    const wchar_t* nptr, int base, unsigned long long positive_limit,
    unsigned long long negative_limit, locale_t locale) {
    return rin_wc_integer_parse_with_space(
        nptr, base, positive_limit, negative_limit,
        rin_wc_integer_locale_space, (const void*)locale);
}
#endif

static inline long rin_wc_integer_result_long(rin_wc_integer_result parsed,
                                               wchar_t** endptr) {
    const unsigned long long negative_limit =
        (unsigned long long)LONG_MAX + 1ULL;
    if (endptr) *endptr = (wchar_t*)parsed.end;
    if (!parsed.any) return 0L;
    if (parsed.overflow) return parsed.negative ? LONG_MIN : LONG_MAX;
    if (parsed.negative) {
        if (parsed.magnitude == negative_limit) return LONG_MIN;
        return -(long)parsed.magnitude;
    }
    return (long)parsed.magnitude;
}

static inline long long rin_wc_integer_result_long_long(
    rin_wc_integer_result parsed, wchar_t** endptr) {
    const unsigned long long negative_limit =
        (unsigned long long)LLONG_MAX + 1ULL;
    if (endptr) *endptr = (wchar_t*)parsed.end;
    if (!parsed.any) return 0LL;
    if (parsed.overflow) return parsed.negative ? LLONG_MIN : LLONG_MAX;
    if (parsed.negative) {
        if (parsed.magnitude == negative_limit) return LLONG_MIN;
        return -(long long)parsed.magnitude;
    }
    return (long long)parsed.magnitude;
}

static inline unsigned long rin_wc_integer_result_ulong(
    rin_wc_integer_result parsed, wchar_t** endptr) {
    if (endptr) *endptr = (wchar_t*)parsed.end;
    if (!parsed.any) return 0UL;
    if (parsed.overflow) return ULONG_MAX;
    return parsed.negative
        ? 0UL - (unsigned long)parsed.magnitude
        : (unsigned long)parsed.magnitude;
}

static inline unsigned long long rin_wc_integer_result_ulong_long(
    rin_wc_integer_result parsed, wchar_t** endptr) {
    if (endptr) *endptr = (wchar_t*)parsed.end;
    if (!parsed.any) return 0ULL;
    if (parsed.overflow) return ULLONG_MAX;
    return parsed.negative ? 0ULL - parsed.magnitude : parsed.magnitude;
}

static inline long wcstol(const wchar_t* nptr, wchar_t** endptr, int base) {
    const unsigned long long positive_limit = (unsigned long long)LONG_MAX;
    const unsigned long long negative_limit = positive_limit + 1ULL;
    rin_wc_integer_result parsed = rin_wc_integer_parse(
        nptr, base, positive_limit, negative_limit);
    return rin_wc_integer_result_long(parsed, endptr);
}

static inline long long wcstoll(const wchar_t* nptr, wchar_t** endptr, int base) {
    const unsigned long long positive_limit = (unsigned long long)LLONG_MAX;
    const unsigned long long negative_limit = positive_limit + 1ULL;
    rin_wc_integer_result parsed = rin_wc_integer_parse(
        nptr, base, positive_limit, negative_limit);
    return rin_wc_integer_result_long_long(parsed, endptr);
}

static inline unsigned long wcstoul(const wchar_t* nptr, wchar_t** endptr, int base) {
    rin_wc_integer_result parsed = rin_wc_integer_parse(
        nptr, base, (unsigned long long)ULONG_MAX,
        (unsigned long long)ULONG_MAX);
    return rin_wc_integer_result_ulong(parsed, endptr);
}

static inline unsigned long long wcstoull(const wchar_t* nptr, wchar_t** endptr,
                                          int base) {
    rin_wc_integer_result parsed = rin_wc_integer_parse(
        nptr, base, ULLONG_MAX, ULLONG_MAX);
    return rin_wc_integer_result_ulong_long(parsed, endptr);
}

#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
static inline long wcstol_l(const wchar_t* nptr, wchar_t** endptr, int base,
                            locale_t locale) {
    const unsigned long long positive_limit = (unsigned long long)LONG_MAX;
    const unsigned long long negative_limit = positive_limit + 1ULL;
    rin_wc_integer_result parsed = rin_wc_integer_parse_locale(
        nptr, base, positive_limit, negative_limit, locale);
    return rin_wc_integer_result_long(parsed, endptr);
}

static inline unsigned long wcstoul_l(const wchar_t* nptr, wchar_t** endptr,
                                      int base, locale_t locale) {
    rin_wc_integer_result parsed = rin_wc_integer_parse_locale(
        nptr, base, (unsigned long long)ULONG_MAX,
        (unsigned long long)ULONG_MAX, locale);
    return rin_wc_integer_result_ulong(parsed, endptr);
}

static inline long long wcstoll_l(const wchar_t* nptr, wchar_t** endptr,
                                  int base, locale_t locale) {
    const unsigned long long positive_limit = (unsigned long long)LLONG_MAX;
    const unsigned long long negative_limit = positive_limit + 1ULL;
    rin_wc_integer_result parsed = rin_wc_integer_parse_locale(
        nptr, base, positive_limit, negative_limit, locale);
    return rin_wc_integer_result_long_long(parsed, endptr);
}

static inline unsigned long long wcstoull_l(const wchar_t* nptr,
                                            wchar_t** endptr, int base,
                                            locale_t locale) {
    rin_wc_integer_result parsed = rin_wc_integer_parse_locale(
        nptr, base, ULLONG_MAX, ULLONG_MAX, locale);
    return rin_wc_integer_result_ulong_long(parsed, endptr);
}
#endif

/* ═══════════════════════════════════════════════════════════════
 * マルチバイト/ワイド文字変換 (追加関数)
 * ═══════════════════════════════════════════════════════════════*/

#ifndef EOF
#define EOF (-1)
#endif

static inline wint_t btowc(int c) {
    if (c == EOF) return WEOF;
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    if (c < 0 || c > 255) return WEOF;
    {
        char byte = (char)(unsigned char)c;
        uint32_t character = 0u;
        rin_unicode_mbstate_t state = {0u, 0u};
        size_t converted = rin_locale_current_mbrtowc32(
            &character, &byte, 1u, &state);
        if (converted != 1u) return WEOF;
        return (wint_t)character;
    }
#else
    return (wint_t)(uint32_t)(unsigned char)c;
#endif
}

static inline int wctob(wint_t c) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    char encoded[4];
    rin_unicode_mbstate_t state = {0u, 0u};
    size_t converted;
    if (c == WEOF) return EOF;
    converted = rin_locale_current_wcrtomb32(
        encoded, (uint32_t)c, &state);
    if (converted != 1u) return EOF;
    return (int)(unsigned char)encoded[0];
#else
    if (c == WEOF || !rin_unicode_is_valid_scalar((uint32_t)c) || c > 0xFF) return EOF;
    return (int)(unsigned char)c;
#endif
}

static inline int mbsinit(const mbstate_t* ps) {
    return rin_unicode_mbsinit((const rin_unicode_mbstate_t*)ps);
}

static inline size_t mbrlen(const char* s, size_t n, mbstate_t* ps) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    return rin_locale_current_mbrlen(
        s, n, (struct rin_unicode_mbstate*)ps);
#else
    return rin_unicode_mbrlen(s, n, (rin_unicode_mbstate_t*)ps);
#endif
}

static inline size_t mbrtowc(wchar_t* pwc, const char* s, size_t n, mbstate_t* ps) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    return rin_locale_current_mbrtowc32(
        (uint32_t*)pwc, s, n, (struct rin_unicode_mbstate*)ps);
#else
    return rin_unicode_mbrtowc32((uint32_t*)pwc, s, n, (rin_unicode_mbstate_t*)ps);
#endif
}

static inline size_t wcrtomb(char* s, wchar_t wc, mbstate_t* ps) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    return rin_locale_current_wcrtomb32(
        s, (uint32_t)wc, (struct rin_unicode_mbstate*)ps);
#else
    return rin_unicode_wcrtomb32(s, (uint32_t)wc, (rin_unicode_mbstate_t*)ps);
#endif
}

static inline size_t mbsrtowcs(wchar_t* dest, const char** src, size_t len, mbstate_t* ps) {
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    return rin_locale_current_mbsrtowcs32(
        (uint32_t*)dest, src, len, (struct rin_unicode_mbstate*)ps);
#else
    return rin_unicode_mbsrtowcs32((uint32_t*)dest, src, len, (rin_unicode_mbstate_t*)ps);
#endif
}

static inline size_t wcsrtombs(char* dest, const wchar_t** src, size_t len, mbstate_t* ps) {
    const uint32_t* source32;
    size_t result;
    if (!src) {
        errno = EINVAL;
        return (size_t)-1;
    }
    source32 = (const uint32_t*)*src;
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
    result = rin_locale_current_wcsrtombs32(
        dest, &source32, len, (struct rin_unicode_mbstate*)ps);
#else
    result = rin_unicode_wcsrtombs32(
        dest, &source32, len, (rin_unicode_mbstate_t*)ps);
#endif
    if (dest) *src = (const wchar_t*)source32;
    return result;
}

static inline size_t wcsnrtombs(char* dest, const wchar_t** src, size_t nwc,
                                size_t len, mbstate_t* ps) {
    const wchar_t* cursor;
    size_t converted = 0u;
    rin_unicode_mbstate_t local_state = {0u, 0u};
    rin_unicode_mbstate_t* active_state = ps
        ? (rin_unicode_mbstate_t*)ps : &local_state;
    if (!src || !(cursor = *src)) return 0u;
    while (nwc != 0u && *cursor != L'\0') {
        char encoded[4];
        rin_unicode_mbstate_t candidate_state = *active_state;
        size_t written =
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
            rin_locale_current_wcrtomb32(
                encoded, (uint32_t)*cursor,
                (struct rin_unicode_mbstate*)&candidate_state);
#else
            rin_unicode_wcrtomb32(
                encoded, (uint32_t)*cursor, &candidate_state);
#endif
        if (written == (size_t)-1) {
            if (dest) *src = cursor;
#if !defined(RIN_USERSPACE) || defined(_MSVCRT_COMPAT)
            errno = EILSEQ;
#endif
            return (size_t)-1;
        }
        if (dest && (converted > len || written > len - converted)) break;
        if (dest) {
            for (size_t index = 0u; index < written; ++index)
                dest[converted + index] = encoded[index];
        }
        *active_state = candidate_state;
        converted += written;
        ++cursor;
        --nwc;
    }
    if (dest) {
        if (nwc != 0u && *cursor == L'\0' && converted < len) {
            dest[converted] = '\0';
            *src = (const wchar_t*)0;
        } else {
            *src = cursor;
        }
    }
    return converted;
}

static inline size_t mbsnrtowcs(wchar_t* dest, const char** src, size_t nms,
                                size_t len, mbstate_t* ps) {
    const char* cursor;
    size_t converted = 0u;
    rin_unicode_mbstate_t local_state = {0u, 0u};
    rin_unicode_mbstate_t* active_state = ps
        ? (rin_unicode_mbstate_t*)ps : &local_state;
    if (!src || !(cursor = *src)) return 0u;
    while (nms != 0u && *cursor != '\0' &&
           (!dest || converted < len)) {
        uint32_t codepoint = 0u;
        rin_unicode_mbstate_t previous_state = *active_state;
        size_t remaining = nms;
        size_t read =
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
            rin_locale_current_mbrtowc32(
                &codepoint, cursor, remaining,
                (struct rin_unicode_mbstate*)active_state);
#else
            rin_unicode_mbrtowc32(
                &codepoint, cursor, remaining, active_state);
#endif
        if (read == (size_t)-1) {
            if (dest) *src = cursor;
#if !defined(RIN_USERSPACE) || defined(_MSVCRT_COMPAT)
            errno = EILSEQ;
#endif
            return (size_t)-1;
        }
        if (read == (size_t)-2) {
            *active_state = previous_state;
            break;
        }
        if (dest) dest[converted] = (wchar_t)codepoint;
        ++converted;
        cursor += read;
        nms -= read;
    }
    if (dest) {
        if (nms != 0u && *cursor == '\0' && converted < len) {
            dest[converted] = L'\0';
            *src = (const char*)0;
        } else {
            *src = cursor;
        }
    }
    return converted;
}

/* ═══════════════════════════════════════════════════════════════
 * 時刻関数
 * ═══════════════════════════════════════════════════════════════*/

struct tm;  /* Forward declaration */

size_t wcsftime(wchar_t* s, size_t maxsize, const wchar_t* format,
                const struct tm* timeptr);
#if defined(RIN_USERSPACE)
/* POSIX locale-specific wide formatter.  The locale object is immutable for
 * the duration of the call; LC_GLOBAL_LOCALE selects the process locale. */
size_t wcsftime_l(wchar_t* s, size_t maxsize, const wchar_t* format,
                  const struct tm* timeptr, locale_t locale);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _WCHAR_H */
