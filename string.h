/*
 * RinOS libc - string.h
 * 文字列・メモリ操作
 */

/* Hosted Windows: the host C runtime owns the string names it declares.
 * RinOS keeps only its own extras (memccpy, memmem, strerror_r, ...), so a
 * translation unit that includes both never sees two definitions of one
 * name.  Other builds keep the RinOS definitions unchanged. */
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ &&     (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) &&     defined(_WIN32) && (defined(__GNUC__) || defined(__clang__)) &&     !defined(RIN_KERNEL)
#define _RIN_STRING_HOST_OWNS(name) 1
#include_next <string.h>
#else
#define _RIN_STRING_HOST_OWNS(name) 0
#endif

#ifndef _STRING_H
#define _STRING_H
#define __STDC_VERSION_STRING_H__ 202311L

#include "features.h"
#include "stddef.h"
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
#include "locale.h"
#endif
#if defined(__cplusplus) && !defined(RIN_FREESTANDING) && \
    defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <errno.h>
#else
#include "errno.h"
#endif
#include "limits.h"
#ifndef MIDL_PASS
#include "internal/rin_memory_fast.h"
#endif

#ifndef MIDL_PASS

/* A translation unit that exports the libc string symbols defines
 * RIN_STRING_IMPLEMENTATION to use declarations for those functions instead
 * of creating same-named header-local definitions. */
#ifdef __cplusplus
extern "C" {
#define RIN_STRING_INLINE inline
#define RIN_STRING_THREAD_LOCAL thread_local
#else
#define RIN_STRING_INLINE static inline
#define RIN_STRING_THREAD_LOCAL _Thread_local
#endif

/* ═══════════════════════════════════════════════════════════════
 * メモリ操作
 * rin.hでマクロ定義済みの場合はスキップ
 * ═══════════════════════════════════════════════════════════════*/

#ifndef memcpy
#ifdef RIN_STRING_IMPLEMENTATION
void* memcpy(void* dest, const void* src, size_t n);
void* memmove(void* dest, const void* src, size_t n);
void* memset(void* s, int c, size_t n);
int memcmp(const void* s1, const void* s2, size_t n);
#else
#if !_RIN_STRING_HOST_OWNS(memcpy)
RIN_STRING_INLINE void* memcpy(void* dest, const void* src, size_t n) {
    return rin_memory_copy_fast(dest, src, n);
}
#endif /* _RIN_STRING_HOST_OWNS(memcpy) */

#if !_RIN_STRING_HOST_OWNS(memmove)
RIN_STRING_INLINE void* memmove(void* dest, const void* src, size_t n) {
    return rin_memory_move_fast(dest, src, n);
}
#endif /* _RIN_STRING_HOST_OWNS(memmove) */

#if !_RIN_STRING_HOST_OWNS(memset)
RIN_STRING_INLINE void* memset(void* s, int c, size_t n) {
    return rin_memory_set_fast(s, c, n);
}
#endif /* _RIN_STRING_HOST_OWNS(memset) */

#if !_RIN_STRING_HOST_OWNS(memcmp)
RIN_STRING_INLINE int memcmp(const void* s1, const void* s2, size_t n) {
    const unsigned char* p1 = (const unsigned char*)s1;
    const unsigned char* p2 = (const unsigned char*)s2;
    while (n--) {
        if (*p1 != *p2) return *p1 - *p2;
        p1++; p2++;
    }
    return 0;
}
#endif /* _RIN_STRING_HOST_OWNS(memcmp) */
#endif

#if !_RIN_STRING_HOST_OWNS(memchr)
RIN_STRING_INLINE void* memchr(const void* s, int c, size_t n) {
    const unsigned char* p = (const unsigned char*)s;
    while (n--) {
        if (*p == (unsigned char)c) return (void*)(__UINTPTR_TYPE__)p;
        p++;
    }
    return NULL;
}
#endif /* _RIN_STRING_HOST_OWNS(memchr) */
#endif /* memcpy */

/* C23/POSIX copy-through-byte operation. Keep an exported declaration for
 * the runtime owner and a header-local implementation for freestanding users. */
#ifndef memccpy
#ifdef RIN_STRING_IMPLEMENTATION
void* memccpy(void* destination, const void* source, int stop_byte, size_t size);
#else
#if !_RIN_STRING_HOST_OWNS(memccpy)
RIN_STRING_INLINE void* memccpy(void* destination, const void* source,
                                int stop_byte, size_t size) {
    unsigned char* output = (unsigned char*)destination;
    const unsigned char* input = (const unsigned char*)source;
    const unsigned char stop = (unsigned char)stop_byte;
    while (size != 0u) {
        unsigned char value = *input++;
        *output++ = value;
        --size;
        if (value == stop) return output;
    }
    return NULL;
}
#endif /* _RIN_STRING_HOST_OWNS(memccpy) */
#endif
#endif

/* C23 secure wipe: volatile stores remain observable even when the caller
 * does not read the cleared bytes again. */
#ifndef memset_explicit
#ifdef RIN_STRING_IMPLEMENTATION
void* memset_explicit(void* memory, int value, size_t size);
#else
RIN_STRING_INLINE void* memset_explicit(void* memory, int value, size_t size) {
    volatile unsigned char* output = (volatile unsigned char*)memory;
    const unsigned char byte = (unsigned char)value;
    while (size != 0u) {
        *output++ = byte;
        --size;
    }
    return memory;
}
#endif
#endif

/* ═══════════════════════════════════════════════════════════════
 * 文字列操作
 * rin.hでマクロ定義済みの場合はスキップ
 * ═══════════════════════════════════════════════════════════════*/

#ifndef strlen
#ifdef RIN_STRING_IMPLEMENTATION
size_t strlen(const char* s);
char* strcpy(char* dest, const char* src);
char* strncpy(char* dest, const char* src, size_t n);
char* strcat(char* dest, const char* src);
int strcmp(const char* s1, const char* s2);
int strncmp(const char* s1, const char* s2, size_t n);
char* strchr(const char* s, int c);
char* strrchr(const char* s, int c);
char* strstr(const char* haystack, const char* needle);
#else
#if !_RIN_STRING_HOST_OWNS(strlen)
RIN_STRING_INLINE size_t strlen(const char* s) {
    size_t len = 0;
    while (*s++) len++;
    return len;
}
#endif /* _RIN_STRING_HOST_OWNS(strlen) */

#if !_RIN_STRING_HOST_OWNS(strcpy)
RIN_STRING_INLINE char* strcpy(char* dest, const char* src) {
    char* d = dest;
    while ((*d++ = *src++));
    return dest;
}
#endif /* _RIN_STRING_HOST_OWNS(strcpy) */

#if !_RIN_STRING_HOST_OWNS(strncpy)
RIN_STRING_INLINE char* strncpy(char* dest, const char* src, size_t n) {
    char* d = dest;
    while (n && (*d++ = *src++)) n--;
    while (n--) *d++ = '\0';
    return dest;
}
#endif /* _RIN_STRING_HOST_OWNS(strncpy) */

#if !_RIN_STRING_HOST_OWNS(strcat)
RIN_STRING_INLINE char* strcat(char* dest, const char* src) {
    char* d = dest;
    while (*d) d++;
    while ((*d++ = *src++));
    return dest;
}
#endif /* _RIN_STRING_HOST_OWNS(strcat) */

#if !_RIN_STRING_HOST_OWNS(strcmp)
RIN_STRING_INLINE int strcmp(const char* s1, const char* s2) {
    while (*s1 && *s1 == *s2) { s1++; s2++; }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}
#endif /* _RIN_STRING_HOST_OWNS(strcmp) */

#if !_RIN_STRING_HOST_OWNS(strncmp)
RIN_STRING_INLINE int strncmp(const char* s1, const char* s2, size_t n) {
    while (n && *s1 && *s1 == *s2) { s1++; s2++; n--; }
    return n ? *(const unsigned char*)s1 - *(const unsigned char*)s2 : 0;
}
#endif /* _RIN_STRING_HOST_OWNS(strncmp) */

#if !_RIN_STRING_HOST_OWNS(strchr)
RIN_STRING_INLINE char* strchr(const char* s, int c) {
    while (*s) {
        if (*s == (char)c) return (char*)(__UINTPTR_TYPE__)s;
        s++;
    }
    return (c == '\0') ? (char*)(__UINTPTR_TYPE__)s : NULL;
}
#endif /* _RIN_STRING_HOST_OWNS(strchr) */

#if !_RIN_STRING_HOST_OWNS(strrchr)
RIN_STRING_INLINE char* strrchr(const char* s, int c) {
    const char* last = NULL;
    while (*s) {
        if (*s == (char)c) last = s;
        s++;
    }
    return (c == '\0') ? (char*)(__UINTPTR_TYPE__)s : (char*)(__UINTPTR_TYPE__)last;
}
#endif /* _RIN_STRING_HOST_OWNS(strrchr) */

#if !_RIN_STRING_HOST_OWNS(strstr)
RIN_STRING_INLINE char* strstr(const char* haystack, const char* needle) {
    if (!*needle) return (char*)(__UINTPTR_TYPE__)haystack;
    for (; *haystack; haystack++) {
        const char* h = haystack;
        const char* n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char*)(__UINTPTR_TYPE__)haystack;
    }
    return NULL;
}
#endif /* _RIN_STRING_HOST_OWNS(strstr) */
#endif

/* GNU end-pointer APIs used by imported POSIX tools such as dash. */
#if defined(__RIN_FEATURES_GNU) || defined(RIN_STRING_IMPLEMENTATION)
#ifdef RIN_STRING_IMPLEMENTATION
void* mempcpy(void* destination, const void* source, size_t size);
char* strchrnul(const char* string, int character);
#else
void* mempcpy(void* destination, const void* source, size_t size);
char* strchrnul(const char* string, int character);
#endif
#endif

/* POSIX.1-2024 bounded byte-subsequence search. */
#if defined(__RIN_FEATURES_POSIX_2024) || defined(__RIN_FEATURES_GNU) || \
    defined(RIN_STRING_IMPLEMENTATION)
#ifdef RIN_STRING_IMPLEMENTATION
void* memmem(const void* haystack, size_t haystack_length,
             const void* needle, size_t needle_length);
#else
RIN_STRING_INLINE void* memmem(const void* haystack, size_t haystack_length,
                               const void* needle, size_t needle_length) {
    const unsigned char* bytes = (const unsigned char*)haystack;
    const unsigned char* pattern = (const unsigned char*)needle;
    size_t offset;
    if (needle_length == 0u) return (void*)(__UINTPTR_TYPE__)haystack;
    if (haystack_length < needle_length) return NULL;
    for (offset = 0u; offset <= haystack_length - needle_length; ++offset) {
        size_t index = 0u;
        while (index < needle_length &&
               bytes[offset + index] == pattern[index])
            ++index;
        if (index == needle_length)
            return (void*)(__UINTPTR_TYPE__)(bytes + offset);
    }
    return NULL;
}
#endif
#endif

#if !_RIN_STRING_HOST_OWNS(strnlen)
RIN_STRING_INLINE size_t strnlen(const char* s, size_t maxlen) {
    size_t len = 0;
    while (len < maxlen && s[len] != '\0') len++;
    return len;
}
#endif /* _RIN_STRING_HOST_OWNS(strnlen) */

#if defined(__RIN_FEATURES_POSIX_2024) || \
    defined(__RIN_FEATURES_GNU) || defined(__RIN_FEATURES_DEFAULT) || \
    defined(RIN_STRING_IMPLEMENTATION)
/* POSIX.1-2024 bounded string copy interfaces.  A size of zero does not
 * access the destination; both functions return the full source length even
 * when the destination is truncated. */
#ifndef strlcpy
#ifdef RIN_STRING_IMPLEMENTATION
size_t strlcpy(char* destination, const char* source, size_t size);
#else
static inline size_t strlcpy(char* destination, const char* source,
                             size_t size) {
    size_t source_length = 0u;
    size_t copied = 0u;
    while (source[source_length] != '\0') ++source_length;
    if (size != 0u) {
        while (copied < size - 1u && source[copied] != '\0') {
            destination[copied] = source[copied];
            ++copied;
        }
        destination[copied] = '\0';
    }
    return source_length;
}
#endif
#endif

#ifndef strlcat
#ifdef RIN_STRING_IMPLEMENTATION
size_t strlcat(char* destination, const char* source, size_t size);
#else
static inline size_t strlcat(char* destination, const char* source,
                             size_t size) {
    size_t destination_length = 0u;
    size_t source_length = 0u;
    size_t copied = 0u;
    while (destination_length < size && destination[destination_length] != '\0')
        ++destination_length;
    while (source[source_length] != '\0') ++source_length;
    if (destination_length == size) return size + source_length;
    while (copied < size - destination_length - 1u &&
           source[copied] != '\0') {
        destination[destination_length + copied] = source[copied];
        ++copied;
    }
    destination[destination_length + copied] = '\0';
    return destination_length + source_length;
}
#endif
#endif
#endif

#if !_RIN_STRING_HOST_OWNS(strncat)
RIN_STRING_INLINE char* strncat(char* dest, const char* src, size_t n) {
    char* d = dest;
    while (*d) d++;
    while (n-- && (*d++ = *src++));
    *d = '\0';
    return dest;
}
#endif /* _RIN_STRING_HOST_OWNS(strncat) */

#if !_RIN_STRING_HOST_OWNS(strspn)
RIN_STRING_INLINE size_t strspn(const char* s, const char* accept) {
    size_t count = 0;
    while (*s) {
        const char* a = accept;
        int found = 0;
        while (*a) { if (*s == *a++) { found = 1; break; } }
        if (!found) break;
        s++; count++;
    }
    return count;
}
#endif /* _RIN_STRING_HOST_OWNS(strspn) */

#if !_RIN_STRING_HOST_OWNS(strcspn)
RIN_STRING_INLINE size_t strcspn(const char* s, const char* reject) {
    size_t count = 0;
    while (*s) {
        const char* r = reject;
        while (*r) { if (*s == *r++) return count; }
        s++; count++;
    }
    return count;
}
#endif /* _RIN_STRING_HOST_OWNS(strcspn) */

#if !_RIN_STRING_HOST_OWNS(strpbrk)
RIN_STRING_INLINE char* strpbrk(const char* s, const char* accept) {
    while (*s) {
        const char* a = accept;
        while (*a) { if (*s == *a++) return (char*)(__UINTPTR_TYPE__)s; }
        s++;
    }
    return NULL;
}
#endif /* _RIN_STRING_HOST_OWNS(strpbrk) */

char* strtok(char* str, const char* delim);

/* Caller-owned reentrant tokenizer.  The save pointer is the only mutable
 * state, so two parsers can be interleaved without touching the process-wide
 * compatibility cursor used by strtok(). */
#if !_RIN_STRING_HOST_OWNS(strtok_r)
RIN_STRING_INLINE char* strtok_r(char* str, const char* delim,
                                char** saveptr) {
    char* cursor;
    char* start;

    if (!delim || !saveptr) {
        errno = EINVAL;
        return NULL;
    }
    cursor = str ? str : *saveptr;
    if (!cursor) return NULL;

    while (*cursor) {
        const char* d = delim;
        int is_delim = 0;
        while (*d) {
            if (*cursor == *d++) { is_delim = 1; break; }
        }
        if (!is_delim) break;
        cursor++;
    }
    if (!*cursor) {
        *saveptr = NULL;
        return NULL;
    }

    start = cursor;
    while (*cursor) {
        const char* d = delim;
        while (*d) {
            if (*cursor == *d++) {
                *cursor++ = '\0';
                *saveptr = cursor;
                return start;
            }
        }
        cursor++;
    }
    *saveptr = NULL;
    return start;
}
#endif /* _RIN_STRING_HOST_OWNS(strtok_r) */
#endif /* strlen */

/* ═══════════════════════════════════════════════════════════════
 * 文字列複製 (POSIX)
 * POSIX string duplication is declared here and implemented by the shared runtime.
 */

/* A freestanding stdlib.h included first provides its inline fallback. */
#if defined(RIN_STRING_IMPLEMENTATION) || \
    defined(RIN_STRING_RUNTIME_IMPLEMENTATION) || \
    (defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)) || \
    (!defined(_MSVCRT_COMPAT) && \
     !defined(RIN_STRING_DUP_INLINE_AVAILABLE))
char* strdup(const char* string);
char* strndup(const char* string, size_t size);
#define RIN_STRING_DUP_EXTERNAL_DECLARED 1
#endif

/* ═══════════════════════════════════════════════════════════════
 * ロケール依存文字列比較 (カーネルlocale.c連携)
 * ═══════════════════════════════════════════════════════════════*/

/* RinUnicode-backed collation functions are owned by libc's shared runtime. */
int strcoll(const char* s1, const char* s2);
size_t strxfrm(char* dest, const char* src, size_t n);
#if defined(RIN_USERSPACE) && !defined(_MSVCRT_COMPAT)
int strcoll_l(const char* s1, const char* s2, locale_t locale);
size_t strxfrm_l(char* dest, const char* src, size_t n, locale_t locale);
/* strerror_l: messages for the locale's LC_MESSAGES category; a message
 * with no translation in that locale falls back to the C-locale text.
 * Returned pointers to translated messages are static; untranslated
 * messages follow strerror()'s per-thread lifetime. */
const char* strerror_l(int errnum, locale_t locale);
#endif

/* ═══════════════════════════════════════════════════════════════
 * エラーメッセージ
 * ═══════════════════════════════════════════════════════════════*/

static inline const char* _rin_strerror_known_message(int errnum) {
    switch (errnum) {
        case 0:  return "Success";
        case 1:  return "Operation not permitted";
        case 2:  return "No such file or directory";
        case 3:  return "No such process";
        case 4:  return "Interrupted system call";
        case 5:  return "I/O error";
        case 6:  return "No such device or address";
        case 7:  return "Argument list too long";
        case 8:  return "Exec format error";
        case 9:  return "Bad file descriptor";
        case 10: return "No child processes";
        case 11: return "Resource temporarily unavailable";
        case 12: return "Out of memory";
        case 13: return "Permission denied";
        case 14: return "Bad address";
        case 15: return "Block device required";
        case 16: return "Device or resource busy";
        case 17: return "File exists";
        case 18: return "Cross-device link";
        case 19: return "No such device";
        case 20: return "Not a directory";
        case 21: return "Is a directory";
        case 22: return "Invalid argument";
        case 23: return "File table overflow";
        case 24: return "Too many open files";
        case 25: return "Inappropriate ioctl for device";
        case 26: return "Text file busy";
        case 27: return "File too large";
        case 28: return "No space left on device";
        case 29: return "Illegal seek";
        case 30: return "Read-only file system";
        case 31: return "Too many links";
        case 32: return "Broken pipe";
        case 33: return "Mathematics argument out of domain of function";
        case 34: return "Numerical result out of range";
        case 35: return "Resource deadlock would occur";
        case 36: return "File name too long";
        case 37: return "No locks available";
        case 38: return "Function not implemented";
        case 39: return "Directory not empty";
        case 40: return "Too many levels of symbolic links";
        case 42: return "No message of desired type";
        case 43: return "Identifier removed";
        case 44: return "Channel number out of range";
        case 45: return "Level 2 not synchronized";
        case 46: return "Level 3 halted";
        case 47: return "Level 3 reset";
        case 48: return "Link number out of range";
        case 49: return "Protocol driver not attached";
        case 50: return "No CSI structure available";
        case 51: return "Level 2 halted";
        case 52: return "Invalid exchange";
        case 53: return "Invalid request descriptor";
        case 54: return "Exchange full";
        case 55: return "No anode";
        case 56: return "Invalid request code";
        case 57: return "Invalid slot";
        case 59: return "Bad font file format";
        case 60: return "Device not a stream";
        case 61: return "No data available";
        case 62: return "Timer expired";
        case 63: return "Out of streams resources";
        case 64: return "Machine is not on the network";
        case 65: return "Package not installed";
        case 66: return "Object is remote";
        case 67: return "Link has been severed";
        case 68: return "Advertise error";
        case 69: return "Srmount error";
        case 70: return "Communication error on send";
        case 71: return "Protocol error";
        case 74: return "Multihop attempted";
        case 76: return "RFS specific error";
        case 77: return "Bad message";
        case 78: return "Value too large for defined data type";
        case 80: return "Name not unique on network";
        case 81: return "File descriptor in bad state";
        case 82: return "Remote address changed";
        case 83: return "Can not access a needed shared library";
        case 84: return "Accessing a corrupted shared library";
        case 85: return ".lib section in a.out corrupted";
        case 86: return "Attempting to link in too many shared libraries";
        case 87: return "Cannot exec a shared library directly";
        case 88: return "Illegal byte sequence";
        case 89: return "Interrupted system call should be restarted";
        case 90: return "Streams pipe error";
        case 91: return "Too many users";
        case 116: return "Stale file handle";
        case 117: return "Structure needs cleaning";
        case 118: return "Not a XENIX named type file";
        case 119: return "No XENIX semaphores available";
        case 120: return "Is a named type file";
        case 121: return "Remote I/O error";
        case 122: return "Quota exceeded";
        case 123: return "No medium found";
        case 124: return "Wrong medium type";
        case 125: return "Operation canceled";
        case 126: return "Required key not available";
        case 127: return "Key has expired";
        case 128: return "Key has been revoked";
        case 129: return "Key was rejected by service";
        case 130: return "Owner died";
        case 131: return "State not recoverable";
        case 200: return "Socket operation on non-socket";
        case 201: return "Destination address required";
        case 202: return "Message too long";
        case 203: return "Protocol wrong type for socket";
        case 204: return "Protocol not available";
        case 205: return "Protocol not supported";
        case 206: return "Socket type not supported";
        case 207: return "Operation not supported";
        case 208: return "Protocol family not supported";
        case 209: return "Address family not supported by protocol";
        case 210: return "Address already in use";
        case 211: return "Cannot assign requested address";
        case 212: return "Network is down";
        case 213: return "Network is unreachable";
        case 214: return "Network dropped connection on reset";
        case 215: return "Software caused connection abort";
        case 216: return "Connection reset by peer";
        case 217: return "No buffer space available";
        case 218: return "Transport endpoint is already connected";
        case 219: return "Transport endpoint is not connected";
        case 220: return "Cannot send after transport endpoint shutdown";
        case 221: return "Too many references";
        case 222: return "Connection timed out";
        case 223: return "Connection refused";
        case 224: return "Host is down";
        case 225: return "No route to host";
        case 226: return "Operation already in progress";
        case 227: return "Operation now in progress";
        default:
            return NULL;
    }
}

#define _RIN_STRERROR_UNKNOWN_MESSAGE_CAPACITY \
    (sizeof("Error ") + 1u + sizeof(unsigned int) * CHAR_BIT)

static inline size_t _rin_strerror_unknown_message(int errnum, char* buffer) {
    static const char prefix[] = "Error ";
    char reverse_digits[sizeof(unsigned int) * CHAR_BIT];
    unsigned int magnitude;
    size_t output = 0u;
    size_t digits = 0u;
    size_t index;

    for (index = 0u; index < sizeof(prefix) - 1u; ++index)
        buffer[output++] = prefix[index];
    if (errnum < 0) {
        buffer[output++] = '-';
        magnitude = 0u - (unsigned int)errnum;
    } else {
        magnitude = (unsigned int)errnum;
    }
    do {
        reverse_digits[digits++] = (char)('0' + magnitude % 10u);
        magnitude /= 10u;
    } while (magnitude != 0u);
    while (digits != 0u)
        buffer[output++] = reverse_digits[--digits];
    buffer[output] = '\0';
    return output;
}

/* Thread-locale translation, provided by string_runtime.c when it is linked.  A weak
 * reference keeps programs that do not link the runtime on the C-locale text. */
#if defined(__GNUC__) || defined(__clang__)
const char* rin_strerror_thread_locale(int errnum) __attribute__((weak));
#define _RIN_STRERROR_HAS_THREAD_LOCALE_HOOK 1
#endif

#if !_RIN_STRING_HOST_OWNS(strerror)
RIN_STRING_INLINE const char* strerror(int errnum) {
#ifdef _RIN_STRERROR_HAS_THREAD_LOCALE_HOOK
    if (rin_strerror_thread_locale) {
        const char* translated = rin_strerror_thread_locale(errnum);
        if (translated) return translated;
    }
#endif
    const char* known = _rin_strerror_known_message(errnum);
    /* The returned pointer remains valid until this thread's next strerror
     * call.  A process-global buffer would let a concurrent lookup rewrite a
     * caller's still-live diagnostic. */
#if defined(__cplusplus)
#define RIN_STRING_THREAD_LOCAL thread_local
#else
#define RIN_STRING_THREAD_LOCAL _Thread_local
#endif
    static RIN_STRING_THREAD_LOCAL char
        unknown[_RIN_STRERROR_UNKNOWN_MESSAGE_CAPACITY];
#undef RIN_STRING_THREAD_LOCAL

    if (known) return known;
    (void)_rin_strerror_unknown_message(errnum, unknown);
    return unknown;
}
#endif /* _RIN_STRING_HOST_OWNS(strerror) */

/* POSIX/XSI strerror_r: caller-owned output and an explicit ERANGE result. */
#if !defined(__RIN_FEATURES_GNU) && !defined(_GNU_SOURCE)
RIN_STRING_INLINE int strerror_r(int errnum, char* buf, size_t buflen) {
    const char* message = _rin_strerror_known_message(errnum);
    char unknown[_RIN_STRERROR_UNKNOWN_MESSAGE_CAPACITY];
    size_t length;
    size_t copied;

    if (!buf) return EINVAL;
    if (message) {
        length = 0u;
        while (message[length]) ++length;
    } else {
        length = _rin_strerror_unknown_message(errnum, unknown);
        message = unknown;
    }
    if (buflen == 0u) return ERANGE;
    copied = length;
    if (copied >= buflen) copied = buflen - 1u;
    for (size_t index = 0u; index < copied; ++index) buf[index] = message[index];
    buf[copied] = '\0';
    return copied == length ? 0 : ERANGE;
}

#endif

/* GNU strerror_r returns a message pointer when the caller buffer is too
 * small. Keep the single out-of-line runtime symbol in the XSI form, and
 * provide GNU's distinct return type through this feature-gated inline. */
#if (defined(__RIN_FEATURES_GNU) || defined(_GNU_SOURCE)) && \
    !defined(RIN_STRING_IMPLEMENTATION)
RIN_STRING_INLINE char* strerror_r(int errnum, char* buf, size_t buflen) {
    const char* message = strerror(errnum);
    size_t length = 0u;

    while (message[length] != '\0') ++length;
    if (!buf || buflen <= length) return (char*)message;
    if (buf != message) memmove(buf, message, length + 1u);
    return buf;
}
#endif

#if defined(_GNU_SOURCE) || defined(_RIN_USE_GNU_STRVERSCMP)
int strverscmp(const char* left, const char* right);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !MIDL_PASS */

#ifndef MIDL_PASS
#include "fortify.h"
#endif

#undef RIN_STRING_INLINE
#undef RIN_STRING_THREAD_LOCAL

#endif /* _STRING_H */
