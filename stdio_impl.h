/* SPDX-License-Identifier: MIT */
/*
 * RinOS libc - stdio.h
 * 標準入出力
 */

#ifndef _RIN_STDIO_IMPL_H
#define _RIN_STDIO_IMPL_H

#if !defined(RIN_STDIO_OWNER_BUILD) && !defined(RIN_STDIO_LOCAL_FALLBACK)
#error "stdio_impl.h may only be included by the stdio runtime owner or compatibility fallback"
#endif

#include "stdio.h"
#include "stdio_internal.h"

#include "stddef.h"
#include "stdint.h"
#include "stdarg.h"
#include "stdio_width_specifier.h"
#include "sys/types.h"
#include "errno.h"
#include "limits.h"
#include "sys/syscall.h"
#include "fcntl_flags.h"
#include "termios.h"
#include "stdlib.h"
#include "string.h"
#include "wchar.h"
#if defined(RIN_USERSPACE)
#include "rin_atomic_wait.h"
#endif

#ifndef RIN_STDIO_STREAM_OWNER_MALLOC
#define RIN_STDIO_STREAM_OWNER_MALLOC(size) malloc(size)
#endif
#ifndef RIN_STDIO_STREAM_OWNER_FREE
#define RIN_STDIO_STREAM_OWNER_FREE(pointer) free(pointer)
#endif

/* Keep this primitive local: RinCompiler's freestanding profile does not
 * provide compiler-specific signbit builtins. */
static inline int _rin_stdio_double_signbit(double value) {
    union {
        double floating;
        uint64_t bits;
    } representation;
    representation.floating = value;
    return (int)(representation.bits >> 63);
}

static inline int _rin_stdio_candidate_put(char* output, size_t capacity,
                                           size_t* length, char value) {
    if (!output || !length || *length >= capacity ||
        *length + 1u >= capacity) {
        errno = EOVERFLOW;
        return -1;
    }
    output[(*length)++] = value;
    return 0;
}

/* Convert a large, already-integral binary floating value without an
 * out-of-range floating-to-integer cast.  The decimal limbs preserve the
 * exact significand while repeated doubling applies the binary exponent. */
static inline int _rin_stdio_append_large_fixed_integer(
    char* output, size_t capacity, size_t* length, long double value,
    unsigned int mantissa_bits) {
    uint32_t decimal_limb[600];
    uint32_t limb_count = 0u;
    uint64_t significand = 1u;
    long double normalized = value;
    long double fraction;
    int binary_exponent = 0;
    uint32_t digit;

    if (!output || !length || mantissa_bits < 2u || mantissa_bits > 64u ||
        value < 18446744073709551616.0L) {
        errno = EINVAL;
        return -1;
    }
    while (normalized >= 2.0L) {
        normalized *= 0.5L;
        ++binary_exponent;
    }
    while (normalized < 1.0L) {
        normalized *= 2.0L;
        --binary_exponent;
    }
    if (binary_exponent < (int)mantissa_bits - 1) {
        errno = EINVAL;
        return -1;
    }
    fraction = normalized - 1.0L;
    for (digit = 1u; digit < mantissa_bits; ++digit) {
        fraction *= 2.0L;
        significand <<= 1u;
        if (fraction >= 1.0L) {
            significand |= 1u;
            fraction -= 1.0L;
        }
    }
    do {
        decimal_limb[limb_count++] =
            (uint32_t)(significand % UINT64_C(1000000000));
        significand /= UINT64_C(1000000000);
    } while (significand != 0u);
    for (int shift = binary_exponent - ((int)mantissa_bits - 1);
         shift > 0; --shift) {
        uint64_t carry = 0u;
        for (uint32_t index = 0u; index < limb_count; ++index) {
            uint64_t doubled = (uint64_t)decimal_limb[index] * 2u + carry;
            decimal_limb[index] =
                (uint32_t)(doubled % UINT64_C(1000000000));
            carry = doubled / UINT64_C(1000000000);
        }
        if (carry != 0u) {
            if (limb_count == sizeof(decimal_limb) / sizeof(decimal_limb[0])) {
                errno = EOVERFLOW;
                return -1;
            }
            decimal_limb[limb_count++] = (uint32_t)carry;
        }
    }

    {
        char reversed[10];
        uint32_t count = 0u;
        uint32_t highest = decimal_limb[limb_count - 1u];
        do {
            reversed[count++] = (char)('0' + highest % 10u);
            highest /= 10u;
        } while (highest != 0u);
        while (count != 0u)
            if (_rin_stdio_candidate_put(output, capacity, length,
                                         reversed[--count]) != 0)
                return -1;
    }
    /* The highest limb was emitted above; skip it before walking down. */
    --limb_count;
    while (limb_count > 0u) {
        char reversed[9];
        uint32_t value = decimal_limb[--limb_count];
        for (uint32_t index = 0u; index < 9u; ++index) {
            reversed[index] = (char)('0' + value % 10u);
            value /= 10u;
        }
        for (uint32_t index = 9u; index != 0u; --index)
            if (_rin_stdio_candidate_put(output, capacity, length,
                                         reversed[index - 1u]) != 0)
                return -1;
    }
    return 0;
}

/* Exact decimal support for %f/%e/%g.
 *
 * Binary floating values convert to decimal through fixed-point base-1e9
 * limbs built with integer arithmetic only.  The significand/exponent
 * split uses exact power-of-two scaling, so every limb -- and therefore
 * every emitted digit, guard digit, and rounding remainder -- is exact.
 * Full-range finite values (1e100, DBL_MAX, ...), subnormals, and high
 * precisions all match the standard library, and no finite magnitude is
 * ever mistaken for infinity because classification never inspects the
 * magnitude at all.
 */
#define _RIN_STDIO_DECIMAL_LIMB_BASE UINT64_C(1000000000)

static const uint32_t _rin_stdio_decimal_pow10[10] = {
    1u, 10u, 100u, 1000u, 10000u, 100000u, 1000000u, 10000000u,
    100000000u, 1000000000u
};

/* Split value > 0 (or zero) into significand * 2^exponent with a 64-bit
 * significand.  Exact whenever the source mantissa fits in 64 bits. */
static inline void _rin_stdio_decimal_decompose(long double value,
                                                uint64_t* significand,
                                                int* binary_exponent) {
    long double normalized = value;
    long double fraction;
    uint64_t sig;
    int exponent = 0;
    unsigned int bit;
    if (value == 0.0L) {
        *significand = 0u;
        *binary_exponent = 0;
        return;
    }
    while (normalized >= 2.0L) {
        normalized *= 0.5L;
        ++exponent;
    }
    while (normalized < 1.0L) {
        normalized *= 2.0L;
        --exponent;
    }
    sig = 1u;
    fraction = normalized - 1.0L;
    for (bit = 0u; bit < 63u; ++bit) {
        fraction *= 2.0L;
        sig <<= 1u;
        if (fraction >= 1.0L) {
            sig |= 1u;
            fraction -= 1.0L;
        }
    }
    *significand = sig;
    *binary_exponent = exponent - 63;
}

static inline unsigned int _rin_stdio_decimal_digits_u32(uint32_t v) {
    unsigned int n = 1u;
    while (v >= 10u) {
        v /= 10u;
        ++n;
    }
    return n;
}

static inline int _rin_stdio_decimal_mul_small(uint32_t* limbs,
                                               uint32_t* limb_count,
                                               uint32_t limb_capacity,
                                               uint64_t multiplier) {
    uint64_t carry = 0u;
    uint32_t index;
    for (index = 0u; index < *limb_count; ++index) {
        uint64_t cur = (uint64_t)limbs[index] * multiplier + carry;
        limbs[index] = (uint32_t)(cur % _RIN_STDIO_DECIMAL_LIMB_BASE);
        carry = cur / _RIN_STDIO_DECIMAL_LIMB_BASE;
    }
    while (carry != 0u) {
        if (*limb_count >= limb_capacity) {
            errno = EOVERFLOW;
            return -1;
        }
        limbs[(*limb_count)++] =
            (uint32_t)(carry % _RIN_STDIO_DECIMAL_LIMB_BASE);
        carry /= _RIN_STDIO_DECIMAL_LIMB_BASE;
    }
    return 0;
}

/* Build the exact fixed-point expansion value = N / 10^frac_digits with N
 * held in base-1e9 little-endian limbs.  Uses the caller stack buffer when
 * it suffices and mallocs otherwise (*owned_out is NULL or must be freed
 * by the caller).  Cleans up after itself on failure. */
static inline int _rin_stdio_decimal_build(uint64_t significand,
                                           int binary_exponent,
                                           uint32_t* stack_limbs,
                                           uint32_t stack_capacity,
                                           uint32_t** limbs_out,
                                           uint32_t* limb_count_out,
                                           long long* frac_digits_out,
                                           uint32_t** owned_out) {
    long long magnitude = binary_exponent >= 0
        ? (long long)binary_exponent : -(long long)binary_exponent;
    uint32_t estimate;
    uint32_t* limbs;
    uint32_t count = 0u;
    uint64_t word = significand;
    *limbs_out = stack_limbs;
    *limb_count_out = 0u;
    *frac_digits_out = 0;
    *owned_out = (uint32_t*)0;
    if (binary_exponent >= 0)
        estimate = (uint32_t)(24 + magnitude / 3) / 9u + 3u;
    else
        estimate = (uint32_t)(24 + magnitude * 7 / 10) / 9u + 3u;
    if (estimate > stack_capacity) {
        limbs = (uint32_t*)malloc((size_t)estimate * sizeof(uint32_t));
        if (!limbs) {
            errno = ENOMEM;
            return -1;
        }
        *owned_out = limbs;
    } else {
        limbs = stack_limbs;
    }
    if (word == 0u) {
        limbs[count++] = 0u;
    } else {
        while (word != 0u) {
            limbs[count++] =
                (uint32_t)(word % _RIN_STDIO_DECIMAL_LIMB_BASE);
            word /= _RIN_STDIO_DECIMAL_LIMB_BASE;
        }
    }
    if (binary_exponent >= 0) {
        long long shift = (long long)binary_exponent;
        while (shift >= 32) {
            if (_rin_stdio_decimal_mul_small(limbs, &count, estimate,
                                             UINT64_C(0x100000000)) != 0)
                goto build_fail;
            shift -= 32;
        }
        if (shift > 0 &&
            _rin_stdio_decimal_mul_small(
                limbs, &count, estimate,
                (uint64_t)1u << (unsigned int)shift) != 0)
            goto build_fail;
        *frac_digits_out = 0;
    } else {
        long long k = -(long long)binary_exponent;
        while (k >= 9) {
            if (_rin_stdio_decimal_mul_small(limbs, &count, estimate,
                                             UINT64_C(1953125)) != 0)
                goto build_fail;
            k -= 9;
        }
        while (k-- > 0) {
            if (_rin_stdio_decimal_mul_small(limbs, &count, estimate, 5u) !=
                0)
                goto build_fail;
        }
        *frac_digits_out = -(long long)binary_exponent;
    }
    *limbs_out = limbs;
    *limb_count_out = count;
    return 0;
build_fail:
    if (*owned_out) {
        free(*owned_out);
        *owned_out = (uint32_t*)0;
    }
    return -1;
}

static inline long long _rin_stdio_decimal_total_digits(const uint32_t* limbs,
                                                        uint32_t limb_count) {
    return (long long)(limb_count - 1u) * 9 +
        (long long)_rin_stdio_decimal_digits_u32(limbs[limb_count - 1u]);
}

/* Decimal digit at 10^place.  Places above the most significant digit and
 * below the exact expansion read back as zero. */
static inline unsigned int _rin_stdio_decimal_digit_at(const uint32_t* limbs,
                                                       long long frac_digits,
                                                       long long total_digits,
                                                       long long place) {
    long long j = place + frac_digits;
    if (j < 0 || j >= total_digits)
        return 0u;
    return (limbs[(uint32_t)(j / 9)] /
            _rin_stdio_decimal_pow10[(unsigned int)(j % 9)]) % 10u;
}

/* Whether any nonzero digit sits strictly below 10^cut. */
static inline int _rin_stdio_decimal_below_nonzero(const uint32_t* limbs,
                                                   uint32_t limb_count,
                                                   long long frac_digits,
                                                   long long total_digits,
                                                   long long cut) {
    long long jlim = cut + frac_digits;
    uint32_t full;
    unsigned int part;
    uint32_t i;
    if (jlim <= 0)
        return 0;
    if (jlim > total_digits)
        jlim = total_digits;
    full = (uint32_t)(jlim / 9);
    part = (unsigned int)(jlim % 9);
    if (full > limb_count)
        full = limb_count;
    for (i = 0u; i < full; ++i)
        if (limbs[i] != 0u)
            return 1;
    if (part != 0u && full < limb_count &&
        limbs[full] % _rin_stdio_decimal_pow10[part] != 0u)
        return 1;
    return 0;
}

/* Round-half-even decision at a kept digit. */
static inline int _rin_stdio_decimal_round_up(unsigned int guard,
                                              unsigned int last_kept,
                                              int remainder_nonzero) {
    return guard > 5u ||
        (guard == 5u && (remainder_nonzero || (last_kept & 1u) != 0u));
}

static inline int _rin_stdio_format_hex_float_candidate(
    char* output, size_t capacity, size_t* length, long double value,
    int uppercase, int precision, int alternate,
    unsigned int mantissa_bits) {
    const char* digits = uppercase ? "0123456789ABCDEF" :
                                      "0123456789abcdef";
    size_t fraction_start;
    unsigned int shown;
    unsigned int available;
    unsigned int index;
    size_t mantissa_start;
    int exponent = 0;
    int exponent_magnitude;
    int leading_index;
    int rounding_up = 0;
    long double normalized;
    long double fraction;
    char exponent_digits[8];
    unsigned int exponent_length = 0u;

    if (!output || !length || mantissa_bits < 2u || mantissa_bits > 64u ||
        precision < -1) {
        errno = EINVAL;
        return -1;
    }
    available = (mantissa_bits - 1u + 3u) / 4u;
    shown = precision < 0 ? available : (unsigned int)precision;
    if (precision < 0 && value == 0.0L) shown = 0u;
    if ((size_t)shown > capacity || *length > capacity - (size_t)shown ||
        *length + (size_t)shown + 16u >= capacity) {
        errno = EOVERFLOW;
        return -1;
    }
    mantissa_start = *length;
    if (_rin_stdio_candidate_put(output, capacity, length, '0') != 0 ||
        _rin_stdio_candidate_put(output, capacity, length,
                                 uppercase ? 'X' : 'x') != 0)
        return -1;
    if (value == 0.0L) {
        if (_rin_stdio_candidate_put(output, capacity, length, '0') != 0)
            return -1;
        if (shown != 0u || alternate) {
            if (_rin_stdio_candidate_put(output, capacity, length, '.') != 0)
                return -1;
            for (index = 0u; index < shown; ++index)
                if (_rin_stdio_candidate_put(output, capacity, length, '0') != 0)
                    return -1;
        }
    } else if (mantissa_bits == 64u) {
        /* 80-bit extended form: the standard library prints the raw 64-bit
         * mantissa (explicit integer bit) as one leading nibble plus
         * fifteen fraction nibbles, with exponent = unbiased - 3. */
        long double scan = value;
        uint64_t mantissa;
        int unbiased;
        unsigned int nib[16];
        unsigned int ni;
#if defined(__LDBL_MAX_EXP__) && __LDBL_MAX_EXP__ > 16382
        if (scan < 0x1p-16382L) {
            /* Denormal: scale straight to the hardware mantissa
             * (value * 2^16445).  Every step is an exact power of two
             * inside the long double range. */
            int j;
            for (j = 0; j < 16445; ++j)
                scan *= 2.0L;
            mantissa = (uint64_t)scan;
            unbiased = -16382;
        } else {
#else
        {
#endif
            long double fracbit;
            unsigned int bit;
            unbiased = 0;
            while (scan >= 2.0L) {
                scan *= 0.5L;
                ++unbiased;
            }
            while (scan < 1.0L) {
                scan *= 2.0L;
                --unbiased;
            }
            mantissa = 1u;
            fracbit = scan - 1.0L;
            for (bit = 0u; bit < 63u; ++bit) {
                fracbit *= 2.0L;
                mantissa <<= 1u;
                if (fracbit >= 1.0L) {
                    mantissa |= 1u;
                    fracbit -= 1.0L;
                }
            }
        }
        exponent = unbiased - 3;
        nib[0] = (unsigned int)(mantissa >> 60u);
        for (ni = 0u; ni < 15u; ++ni)
            nib[1u + ni] =
                (unsigned int)((mantissa >> (4u * (14u - ni))) & 0xFu);
        if (precision >= 0 && (unsigned int)precision < 15u) {
            unsigned int prec = (unsigned int)precision;
            unsigned int guard = nib[1u + prec];
            uint64_t rem = prec >= 14u
                ? UINT64_C(0)
                : mantissa &
                  ((UINT64_C(1) << (4u * (14u - prec))) - UINT64_C(1));
            unsigned int last = prec == 0u ? nib[0] : nib[prec];
            if (guard > 8u ||
                (guard == 8u && (rem != UINT64_C(0) ||
                                 (last & 1u) != 0u))) {
                unsigned int pos = prec;
                while (pos > 0u && nib[pos] == 15u) {
                    nib[pos] = 0u;
                    --pos;
                }
                if (nib[pos] == 15u) {
                    /* 0xf.ff... rounds to 0x1p+4. */
                    nib[0] = 1u;
                    for (ni = 1u; ni < 16u; ++ni)
                        nib[ni] = 0u;
                    exponent += 4;
                } else {
                    ++nib[pos];
                }
            }
        }
        if (_rin_stdio_candidate_put(output, capacity, length,
                                     digits[nib[0]]) != 0)
            return -1;
        if (shown != 0u || alternate)
            if (_rin_stdio_candidate_put(output, capacity, length, '.') != 0)
                return -1;
        fraction_start = *length;
        {
            /* Bare form prints the fifteen significant nibbles; an
             * explicit precision pads past them with zeros. */
            unsigned int count = precision < 0 ? 15u : shown;
            for (ni = 0u; ni < count; ++ni) {
                unsigned int v = ni < 15u ? nib[1u + ni] : 0u;
                if (_rin_stdio_candidate_put(output, capacity, length,
                                             digits[v]) != 0)
                    return -1;
            }
        }
        if (precision < 0) {
            while (*length > fraction_start && output[*length - 1u] == '0')
                --*length;
            if (output[*length - 1u] == '.')
                --*length;
        }
    } else if (mantissa_bits == 53u && value < 0x1p-1022L) {
        /* Denormal double: 0x0.<13 nibbles>p-1022.  Both scalings are
         * exact powers of two within the double range. */
        uint64_t frac52 =
            (uint64_t)((value * 0x1p52L) * 0x1p1022L);
        unsigned int nib[14];
        unsigned int ni;
        exponent = -1022;
        nib[0] = 0u;
        for (ni = 0u; ni < 13u; ++ni)
            nib[1u + ni] =
                (unsigned int)((frac52 >> (4u * (12u - ni))) & 0xFu);
        if (precision >= 0 && (unsigned int)precision < 13u) {
            unsigned int prec = (unsigned int)precision;
            unsigned int guard = nib[1u + prec];
            uint64_t rem = prec >= 12u
                ? UINT64_C(0)
                : frac52 &
                  ((UINT64_C(1) << (4u * (12u - prec))) - UINT64_C(1));
            unsigned int last = prec == 0u ? 0u : nib[prec];
            if (guard > 8u ||
                (guard == 8u && (rem != UINT64_C(0) ||
                                 (last & 1u) != 0u))) {
                unsigned int pos = prec;
                while (pos > 0u && nib[pos] == 15u) {
                    nib[pos] = 0u;
                    --pos;
                }
                ++nib[pos];
            }
        }
        if (_rin_stdio_candidate_put(output, capacity, length,
                                     digits[nib[0]]) != 0)
            return -1;
        if (shown != 0u || alternate)
            if (_rin_stdio_candidate_put(output, capacity, length, '.') != 0)
                return -1;
        fraction_start = *length;
        for (ni = 0u; ni < shown; ++ni) {
            unsigned int v = ni < 13u ? nib[1u + ni] : 0u;
            if (_rin_stdio_candidate_put(output, capacity, length,
                                         digits[v]) != 0)
                return -1;
        }
        if (precision < 0) {
            while (*length > fraction_start && output[*length - 1u] == '0')
                --*length;
            if (output[*length - 1u] == '.')
                --*length;
        }
    } else {
        normalized = value;
        while (normalized >= 2.0L) {
            normalized *= 0.5L;
            ++exponent;
        }
        while (normalized < 1.0L) {
            normalized *= 2.0L;
            --exponent;
        }
        leading_index = (int)*length;
        if (_rin_stdio_candidate_put(output, capacity, length, '1') != 0)
            return -1;
        if (shown != 0u || alternate)
            if (_rin_stdio_candidate_put(output, capacity, length, '.') != 0)
                return -1;
        fraction_start = *length;
        fraction = normalized - 1.0L;
        for (index = 0u; index < shown; ++index) {
            unsigned int nibble = 0u;
            if (index < available) {
                fraction *= 16.0L;
                nibble = (unsigned int)fraction;
                if (nibble > 15u) nibble = 15u;
                fraction -= (long double)nibble;
            }
            if (_rin_stdio_candidate_put(output, capacity, length,
                                         digits[nibble]) != 0)
                return -1;
        }
        if (precision >= 0 && shown < available) {
            long double guard_value = fraction * 16.0L;
            unsigned int guard = (unsigned int)guard_value;
            long double remainder = guard_value - (long double)guard;
            unsigned int last = shown == 0u ? 1u : 0u;
            if (shown != 0u) {
                for (index = 0u; index < 16u; ++index)
                    if (digits[index] == output[*length - 1u]) {
                        last = index;
                        break;
                    }
            }
            rounding_up = guard > 8u ||
                (guard == 8u &&
                 (remainder != 0.0L || (last & 1u) != 0u));
        }
        if (precision >= 0 && rounding_up) {
            size_t cursor = *length;
            int carried = 1;
            while (cursor > fraction_start && carried) {
                unsigned int nibble;
                --cursor;
                for (nibble = 0u; nibble < 16u; ++nibble)
                    if (digits[nibble] == output[cursor]) break;
                if (nibble >= 15u) output[cursor] = digits[0];
                else {
                    output[cursor] = digits[nibble + 1u];
                    carried = 0;
                }
            }
            if (carried) {
                for (cursor = fraction_start; cursor < *length; ++cursor)
                    output[cursor] = digits[0];
                /* 0x1.ff... rounds to 0x2p+e, keeping the */
                /* exponent: the leading digit widens. */
                output[leading_index] = '2';
            }
        }
        if (precision < 0) {
            while (*length > fraction_start && output[*length - 1u] == '0')
                --*length;
            if (output[*length - 1u] == '.')
                --*length;
        }
    }
    if (alternate) {
        int has_point = 0;
        for (size_t scan = mantissa_start; scan < *length; ++scan)
            if (output[scan] == '.') has_point = 1;
        if (!has_point &&
            _rin_stdio_candidate_put(output, capacity, length, '.') != 0)
            return -1;
    }
    if (_rin_stdio_candidate_put(output, capacity, length,
                                 uppercase ? 'P' : 'p') != 0)
        return -1;
    if (exponent < 0) {
        if (_rin_stdio_candidate_put(output, capacity, length, '-') != 0)
            return -1;
        exponent_magnitude = -exponent;
    } else {
        if (_rin_stdio_candidate_put(output, capacity, length, '+') != 0)
            return -1;
        exponent_magnitude = exponent;
    }
    do {
        exponent_digits[exponent_length++] =
            (char)('0' + exponent_magnitude % 10);
        exponent_magnitude /= 10;
    } while (exponent_magnitude != 0 && exponent_length <
             sizeof(exponent_digits));
    while (exponent_length != 0u)
        if (_rin_stdio_candidate_put(output, capacity, length,
                                     exponent_digits[--exponent_length]) != 0)
            return -1;
    return 0;
}

#ifndef F_GETFL
#define F_GETFL 3
#endif
#ifndef F_SETFL
#define F_SETFL 4
#endif

#define _RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES 16777216u

/* Hosted Windows routes the descriptor syscalls to the host C runtime's
 * file provider; other builds keep the RinOS syscall defaults below. */
#include "internal/stdio_win_host_backend.h"

/* BATCH41: the zero-arg form was missing its default. */
#ifndef _RIN_STDIO_SYSCALL0
#define _RIN_STDIO_SYSCALL0(number) \
    _syscall0((uintptr_t)(number))
#endif
#ifndef _RIN_STDIO_SYSCALL1
#define _RIN_STDIO_SYSCALL1(number, arg1) \
    _syscall1((uintptr_t)(number), (uintptr_t)(arg1))
#endif
#ifndef _RIN_STDIO_SYSCALL2
#define _RIN_STDIO_SYSCALL2(number, arg1, arg2) \
    _syscall2((uintptr_t)(number), (uintptr_t)(arg1), (uintptr_t)(arg2))
#endif
#ifndef _RIN_STDIO_SYSCALL3
#define _RIN_STDIO_SYSCALL3(number, arg1, arg2, arg3) \
    _syscall3((uintptr_t)(number), (uintptr_t)(arg1), \
              (uintptr_t)(arg2), (uintptr_t)(arg3))
#endif
#ifndef _RIN_STDIO_SYSCALL5
#define _RIN_STDIO_SYSCALL5(number, arg1, arg2, arg3, arg4, arg5) \
    _syscall5((uintptr_t)(number), (uintptr_t)(arg1), \
              (uintptr_t)(arg2), (uintptr_t)(arg3), \
              (uintptr_t)(arg4), (uintptr_t)(arg5))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════
 * 定数
 * ═══════════════════════════════════════════════════════════════*/

#define EOF (-1)
#define BUFSIZ 512
/* Bound the allocation and arithmetic surface of setvbuf().  The legacy
 * name is retained because internal consumers use it as the maximum valid
 * byte position, rather than as an encoding mask. */
#define _RIN_STDIO_BUFFER_POSITION_MASK ((size_t)-1 / 2u)

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* バッファリングモード */
#define _IOFBF 0  /* Full buffering */
#define _IOLBF 1  /* Line buffering */
#define _IONBF 2  /* No buffering */

/* ファイル名/パス最大長 */
#define FILENAME_MAX 256
#define FOPEN_MAX    STREAM_MAX
#define TMP_MAX      238328
#define L_tmpnam     20

/* ═══════════════════════════════════════════════════════════════
 * FILE構造体
 * ═══════════════════════════════════════════════════════════════*/

/* Forward declaration for other headers */
#ifndef _FILE_DECLARED
#define _FILE_DECLARED
struct _FILE;
typedef struct _FILE FILE;
#endif

/* Full definition - only in stdio.h */
#ifndef _FILE_DEFINED
#define _FILE_DEFINED
struct _FILE {
    int fd;
    int eof;
    int error;
    int mode;
    unsigned char* buf;
    size_t buf_size;
    size_t buf_pos;
    size_t buf_end;
    int buf_mode;
    int orientation;
    uint32_t wide_pushback;
    int wide_pushback_valid;
    uint32_t wide_pushback_second;
    int wide_pushback_second_valid;
    /* Nonzero only when setvbuf() allocated buf and must release it. */
    int buf_owned;
};
#endif

/* Standard streams keep their public FILE objects at stable addresses. */
#if defined(RIN_STDIO_OWNER_BUILD)
FILE _stdin_file  = { 0, 0, 0, O_RDONLY, NULL, 0, 0, 0, _IONBF, 0, 0u, 0, 0u, 0, 0 };
FILE _stdout_file = { 1, 0, 0, O_WRONLY, NULL, 0, 0, 0, _IONBF, 0, 0u, 0, 0u, 0, 0 };
FILE _stderr_file = { 2, 0, 0, O_WRONLY, NULL, 0, 0, 0, _IONBF, 0, 0u, 0, 0u, 0, 0 };
#else
static FILE _stdin_file  = { 0, 0, 0, O_RDONLY, NULL, 0, 0, 0, _IONBF, 0, 0u, 0, 0u, 0, 0 };
static FILE _stdout_file = { 1, 0, 0, O_WRONLY, NULL, 0, 0, 0, _IONBF, 0, 0u, 0, 0u, 0, 0 };
static FILE _stderr_file = { 2, 0, 0, O_WRONLY, NULL, 0, 0, 0, _IONBF, 0, 0u, 0, 0u, 0, 0 };
#endif

typedef struct _RinStdioStreamOwner {
    FILE file;
    FILE* stream;
    uint64_t generation;
    uint32_t active;
    unsigned char io_direction;
    unsigned char ungetc_byte[5];
    unsigned char ungetc_valid[5];
    unsigned char* ungetc_spill;
    size_t ungetc_spill_count;
    /* Wide input conversion state belongs to the stream owner, not FILE's
     * public ABI. It survives short reads and EAGAIN between fgetwc calls. */
    uint32_t wide_decode_state;
    uint32_t wide_decode_codepoint;
    uintptr_t lock_owner;
    uint32_t lock_depth;
    volatile uint32_t lock_wait_seq;
    uint32_t lock_waiters;
    uint32_t lock_closing;
    struct _RinStdioStreamOwner* next;
    struct _RinStdioStreamOwner* index_next;
    struct _RinStdioStreamOwner* free_next;
} _RinStdioStreamOwner;

#define _RIN_STDIO_STREAM_INDEX_BUCKET_COUNT ((size_t)STREAM_MAX * 2u)

#if defined(RIN_STDIO_OWNER_BUILD)
_RinStdioStreamOwner _rin_stdio_standard_owners[3];
_RinStdioStreamOwner* _rin_stdio_stream_owners;
_RinStdioStreamOwner* _rin_stdio_stream_owners_tail;
_RinStdioStreamOwner* _rin_stdio_free_stream_owners;
size_t _rin_stdio_active_stream_count;
_RinStdioStreamOwner* _rin_stdio_stream_index_buckets[
    _RIN_STDIO_STREAM_INDEX_BUCKET_COUNT];
uint64_t _rin_stdio_next_stream_generation;
volatile uint32_t _rin_stdio_stream_registry_state;
#elif defined(RIN_USERSPACE)
extern _RinStdioStreamOwner _rin_stdio_standard_owners[3];
extern _RinStdioStreamOwner* _rin_stdio_stream_owners;
extern _RinStdioStreamOwner* _rin_stdio_stream_owners_tail;
extern _RinStdioStreamOwner* _rin_stdio_free_stream_owners;
extern size_t _rin_stdio_active_stream_count;
extern _RinStdioStreamOwner* _rin_stdio_stream_index_buckets[
    _RIN_STDIO_STREAM_INDEX_BUCKET_COUNT];
extern uint64_t _rin_stdio_next_stream_generation;
extern volatile uint32_t _rin_stdio_stream_registry_state;
#else
static _RinStdioStreamOwner _rin_stdio_standard_owners[3];
static _RinStdioStreamOwner* _rin_stdio_stream_owners;
static _RinStdioStreamOwner* _rin_stdio_stream_owners_tail;
static _RinStdioStreamOwner* _rin_stdio_free_stream_owners;
static size_t _rin_stdio_active_stream_count;
static _RinStdioStreamOwner* _rin_stdio_stream_index_buckets[
    _RIN_STDIO_STREAM_INDEX_BUCKET_COUNT];
static uint64_t _rin_stdio_next_stream_generation;
static volatile uint32_t _rin_stdio_stream_registry_state;
#endif

/* Test-gated (RIN_STDIO_REGISTRY_INSTRUMENT) registry measurements:
 * lookup chain lengths and global
 * guard traffic for the few-to-max scaling legs. Zero cost and zero
 * surface when undefined. IDs: 0 owner_calls, 1 owner_steps,
 * 2 owner_max_chain, 3 mfind_calls, 4 mfind_steps, 5 mfind_max_chain,
 * 6 guard_acquires, 7 guard_spins. */
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
#if defined(RIN_STDIO_OWNER_BUILD)
uint64_t _rin_stdio_reg_owner_calls;
uint64_t _rin_stdio_reg_owner_steps;
uint64_t _rin_stdio_reg_owner_max_chain;
uint64_t _rin_stdio_reg_mfind_calls;
uint64_t _rin_stdio_reg_mfind_steps;
uint64_t _rin_stdio_reg_mfind_max_chain;
uint64_t _rin_stdio_reg_guard_acquires;
uint64_t _rin_stdio_reg_guard_spins;
#elif defined(RIN_USERSPACE)
extern uint64_t _rin_stdio_reg_owner_calls;
extern uint64_t _rin_stdio_reg_owner_steps;
extern uint64_t _rin_stdio_reg_owner_max_chain;
extern uint64_t _rin_stdio_reg_mfind_calls;
extern uint64_t _rin_stdio_reg_mfind_steps;
extern uint64_t _rin_stdio_reg_mfind_max_chain;
extern uint64_t _rin_stdio_reg_guard_acquires;
extern uint64_t _rin_stdio_reg_guard_spins;
#else
static uint64_t _rin_stdio_reg_owner_calls;
static uint64_t _rin_stdio_reg_owner_steps;
static uint64_t _rin_stdio_reg_owner_max_chain;
static uint64_t _rin_stdio_reg_mfind_calls;
static uint64_t _rin_stdio_reg_mfind_steps;
static uint64_t _rin_stdio_reg_mfind_max_chain;
static uint64_t _rin_stdio_reg_guard_acquires;
static uint64_t _rin_stdio_reg_guard_spins;
#endif
#endif

#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
static inline void _rin_stdio_registry_update_max(uint64_t* maximum,
                                                 uint64_t value) {
    uint64_t observed = __atomic_load_n(maximum, __ATOMIC_RELAXED);
    while (observed < value &&
           !__atomic_compare_exchange_n(maximum, &observed, value, 0,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
}
#endif

#ifndef MIDL_PASS
typedef struct _RinStdioStreamSnapshot {
    FILE* stream;
    uint64_t generation;
} _RinStdioStreamSnapshot;

#if defined(RIN_STDIO_OWNER_BUILD)
#define _RIN_STDIO_API
#define _RIN_STDIO_INTERNAL
#else
#define _RIN_STDIO_API static inline
#define _RIN_STDIO_INTERNAL static inline
#endif

/* Local kernel fallbacks include stdio_impl.h before the user-facing stdio
 * declarations, so declare the implementation before helper calls. */
_RIN_STDIO_API int fseek(FILE* stream, long offset, int whence);

/* The product stdio owner supplies one process-wide counter.  SDK split
 * objects only need a local fallback: they must not pull the product stdio
 * owner into rincrt merely by including a header with inline fallbacks. */
#if defined(RINSDK_SPLIT_BUILD) && !defined(RIN_STDIO_OWNER_BUILD)
static inline uint32_t _rin_stdio_tmpnam_next_sequence(void) {
    static volatile uint32_t sequence;
    const uint32_t limit = (uint32_t)TMP_MAX;
    uint32_t current = __atomic_load_n(&sequence, __ATOMIC_RELAXED);
    for (;;) {
        if (current >= limit) return UINT32_MAX;
        if (__atomic_compare_exchange_n(&sequence, &current, current + 1u, 0,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return current;
    }
}
#else
uint32_t _rin_stdio_tmpnam_next_sequence(void);
#endif

/* Lock and sidecar state are owned by stable, dynamically allocated stream
 * records. Records stay linked until process teardown and inactive records
 * are reused, so waiters and flush snapshots never observe moved storage. */
#if defined(RIN_STDIO_OWNER_BUILD)
volatile uint32_t _rin_stdio_lock_table_guard;
volatile uint32_t _rin_stdio_lock_table_seq;
#elif defined(RIN_USERSPACE)
extern volatile uint32_t _rin_stdio_lock_table_guard;
extern volatile uint32_t _rin_stdio_lock_table_seq;
#else
static volatile uint32_t _rin_stdio_lock_table_guard;
static volatile uint32_t _rin_stdio_lock_table_seq;
#endif

static inline void _rin_stdio_lock_table_enter(void);
static inline void _rin_stdio_lock_table_leave(void);

static inline size_t _rin_stdio_stream_index_bucket(const FILE* stream) {
    uintptr_t value = (uintptr_t)stream >> 4u;
    value ^= value >> 11u;
    value ^= value >> 21u;
    return (size_t)(value % _RIN_STDIO_STREAM_INDEX_BUCKET_COUNT);
}

/* Owner records stay allocated and their FILE address is stable across reuse. */
static inline void _rin_stdio_stream_index_insert_locked(
    _RinStdioStreamOwner* owner) {
    size_t bucket;
    if (!owner || !owner->stream) return;
    bucket = _rin_stdio_stream_index_bucket(owner->stream);
    owner->index_next = __atomic_load_n(
        &_rin_stdio_stream_index_buckets[bucket], __ATOMIC_RELAXED);
    __atomic_store_n(&_rin_stdio_stream_index_buckets[bucket], owner,
                     __ATOMIC_RELEASE);
}

static inline void _rin_stdio_stream_registry_initialize(void) {
    uint32_t state = __atomic_load_n(&_rin_stdio_stream_registry_state,
                                     __ATOMIC_ACQUIRE);
    if (state == 2u) return;
    if (state == 0u && __atomic_compare_exchange_n(
            &_rin_stdio_stream_registry_state, &state, 1u, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        memset(_rin_stdio_standard_owners, 0,
               sizeof(_rin_stdio_standard_owners));
        _rin_stdio_standard_owners[0].stream = &_stdin_file;
        _rin_stdio_standard_owners[0].generation = 1u;
        _rin_stdio_standard_owners[0].active = 1u;
        _rin_stdio_standard_owners[0].next =
            &_rin_stdio_standard_owners[1];
        _rin_stdio_standard_owners[1].stream = &_stdout_file;
        _rin_stdio_standard_owners[1].generation = 2u;
        _rin_stdio_standard_owners[1].active = 1u;
        _rin_stdio_standard_owners[1].next =
            &_rin_stdio_standard_owners[2];
        _rin_stdio_standard_owners[2].stream = &_stderr_file;
        _rin_stdio_standard_owners[2].generation = 3u;
        _rin_stdio_standard_owners[2].active = 1u;
        _rin_stdio_stream_index_insert_locked(
            &_rin_stdio_standard_owners[0]);
        _rin_stdio_stream_index_insert_locked(
            &_rin_stdio_standard_owners[1]);
        _rin_stdio_stream_index_insert_locked(
            &_rin_stdio_standard_owners[2]);
        _rin_stdio_stream_owners = &_rin_stdio_standard_owners[0];
        _rin_stdio_stream_owners_tail = &_rin_stdio_standard_owners[2];
        _rin_stdio_free_stream_owners = NULL;
        _rin_stdio_active_stream_count = 3u;
        _rin_stdio_next_stream_generation = 4u;
        __atomic_store_n(&_rin_stdio_stream_registry_state, 2u,
                         __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&_rin_stdio_stream_registry_state,
                           __ATOMIC_ACQUIRE) != 2u) {
    }
}

static inline _RinStdioStreamOwner* _rin_stdio_stream_owner(FILE* stream) {
    _RinStdioStreamOwner* owner;
    size_t bucket;
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
    uint64_t chain = 0u;
#endif
    if (!stream) return NULL;
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
    __atomic_add_fetch(&_rin_stdio_reg_owner_calls, 1u, __ATOMIC_RELAXED);
#endif
    _rin_stdio_stream_registry_initialize();
    bucket = _rin_stdio_stream_index_bucket(stream);
    owner = __atomic_load_n(
        &_rin_stdio_stream_index_buckets[bucket], __ATOMIC_ACQUIRE);
    while (owner != NULL) {
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
        __atomic_add_fetch(&_rin_stdio_reg_owner_steps, 1u, __ATOMIC_RELAXED);
        ++chain;
#endif
        if (owner->stream == stream) {
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
            _rin_stdio_registry_update_max(
                &_rin_stdio_reg_owner_max_chain, chain);
#endif
            return owner;
        }
        owner = __atomic_load_n(&owner->index_next, __ATOMIC_ACQUIRE);
    }
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
    _rin_stdio_registry_update_max(&_rin_stdio_reg_owner_max_chain, chain);
#endif
    return NULL;
}

_RIN_STDIO_INTERNAL void _rin_stdio_wide_decode_state_get(
    FILE* stream, uint32_t* state_out, uint32_t* codepoint_out) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    if (state_out != NULL)
        *state_out = owner != NULL ? owner->wide_decode_state : 0u;
    if (codepoint_out != NULL)
        *codepoint_out = owner != NULL ? owner->wide_decode_codepoint : 0u;
}

_RIN_STDIO_INTERNAL void _rin_stdio_wide_decode_state_set(
    FILE* stream, uint32_t state, uint32_t codepoint) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    if (owner == NULL) return;
    owner->wide_decode_state = state;
    owner->wide_decode_codepoint = codepoint;
}

static inline int _rin_stdio_stream_index(FILE* stream) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    int active;
    if (!owner) return -1;
    _rin_stdio_lock_table_enter();
    active = owner->active != 0u;
    _rin_stdio_lock_table_leave();
    return active ? 0 : -1;
}

/* The caller holds _rin_stdio_lock_table_guard. */
static inline int _rin_stdio_stream_generation_advance_locked(
    _RinStdioStreamOwner* owner) {
    if (!owner || _rin_stdio_next_stream_generation == 0u ||
        _rin_stdio_next_stream_generation == UINT64_MAX)
        return 0;
    owner->generation = _rin_stdio_next_stream_generation++;
    return 1;
}

#if defined(RIN_USERSPACE)
#ifndef _RIN_STDIO_FUTEX_WAIT
#define _RIN_STDIO_FUTEX_WAIT(address, expected) \
    rin_atomic_wait_u32((address), (expected), NULL)
#endif
#ifndef _RIN_STDIO_FUTEX_WAKE
#define _RIN_STDIO_FUTEX_WAKE(address, count) \
    rin_atomic_notify_all_u32((address))
#endif
#endif

static inline void _rin_stdio_lock_table_enter(void) {
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
    __atomic_add_fetch(&_rin_stdio_reg_guard_acquires, 1u, __ATOMIC_RELAXED);
#endif
    while (__atomic_exchange_n(&_rin_stdio_lock_table_guard, 1u,
                               __ATOMIC_ACQUIRE) != 0u) {
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
        __atomic_add_fetch(&_rin_stdio_reg_guard_spins, 1u, __ATOMIC_RELAXED);
#endif
        while (__atomic_load_n(&_rin_stdio_lock_table_guard,
                               __ATOMIC_RELAXED) != 0u) {
#if defined(RIN_STDIO_REGISTRY_INSTRUMENT)
            __atomic_add_fetch(&_rin_stdio_reg_guard_spins, 1u,
                               __ATOMIC_RELAXED);
#endif
        }
    }
}

static inline void _rin_stdio_lock_table_leave(void) {
    __atomic_store_n(&_rin_stdio_lock_table_guard, 0u, __ATOMIC_RELEASE);
}

static inline int _rin_stdio_lock_table_try_enter(void) {
    return __atomic_exchange_n(&_rin_stdio_lock_table_guard, 1u,
                               __ATOMIC_ACQUIRE) == 0u;
}

static inline void _rin_stdio_wait_word(volatile uint32_t* address,
                                        uint32_t expected) {
#if defined(RIN_USERSPACE)
    (void)_RIN_STDIO_FUTEX_WAIT(address, expected);
#else
    while (__atomic_load_n(address, __ATOMIC_ACQUIRE) == expected) {
    }
#endif
}

static inline void _rin_stdio_wake_word(volatile uint32_t* address,
                                        int count) {
#if defined(RIN_USERSPACE)
    (void)count;
    (void)_RIN_STDIO_FUTEX_WAKE(address, count);
#else
    (void)address;
    (void)count;
#endif
}

static inline uintptr_t _rin_stdio_lock_owner_token(void) {
#if defined(__cplusplus)
    static thread_local unsigned char token;
#else
    static _Thread_local unsigned char token;
#endif
    return (uintptr_t)&token;
}

static inline int _rin_stdio_stream_owned_by_current(FILE* stream) {
    _RinStdioStreamOwner* entry;
    uintptr_t owner;
    int owned = 0;
    if (!stream) return 0;
    entry = _rin_stdio_stream_owner(stream);
    if (!entry) return 0;
    owner = _rin_stdio_lock_owner_token();
    _rin_stdio_lock_table_enter();
    owned = entry->active != 0u && entry->lock_owner == owner &&
            entry->lock_depth != 0u;
    _rin_stdio_lock_table_leave();
    return owned;
}

static inline int _rin_stdio_stream_lock_try(FILE* stream) {
    _RinStdioStreamOwner* entry;
    uintptr_t owner;
    if (!stream) return 1;
    entry = _rin_stdio_stream_owner(stream);
    if (!entry) return 1;
    owner = _rin_stdio_lock_owner_token();
    if (!_rin_stdio_lock_table_try_enter()) return 1;
    if (entry->active != 0u && entry->lock_owner == owner &&
        entry->lock_depth != UINT32_MAX) {
        ++entry->lock_depth;
        _rin_stdio_lock_table_leave();
        return 0;
    }
    if (entry->active != 0u && entry->lock_closing == 0u &&
        entry->lock_owner == 0u && entry->lock_waiters == 0u) {
        entry->lock_owner = owner;
        entry->lock_depth = 1u;
        _rin_stdio_lock_table_leave();
        return 0;
    }
    _rin_stdio_lock_table_leave();
    return 1;
}

/* Return 0 to retry, 1 when the stream is closing, or 2 if this thread
 * acquired a recursive level while the first try was contending on the table
 * guard. */
static inline int _rin_stdio_stream_lock_wait(FILE* stream) {
    _RinStdioStreamOwner* entry;
    uintptr_t owner;
    volatile uint32_t* wait_word = NULL;
    uint32_t expected = 0u;

    if (!stream) return 1;
    entry = _rin_stdio_stream_owner(stream);
    if (!entry) return 1;
    owner = _rin_stdio_lock_owner_token();
    _rin_stdio_lock_table_enter();
    if (entry->active == 0u) {
        _rin_stdio_lock_table_leave();
        return 1;
    }
    if (entry->lock_owner == owner && entry->lock_depth != UINT32_MAX) {
        ++entry->lock_depth;
        _rin_stdio_lock_table_leave();
        return 2;
    }
    if (entry->lock_closing != 0u) {
        _rin_stdio_lock_table_leave();
        return 1;
    }
    if (entry->lock_owner == 0u && entry->lock_waiters == 0u) {
        entry->lock_owner = owner;
        entry->lock_depth = 1u;
        _rin_stdio_lock_table_leave();
        return 2;
    }
    if (entry->lock_waiters == UINT32_MAX) {
        wait_word = &_rin_stdio_lock_table_seq;
    } else {
        ++entry->lock_waiters;
        wait_word = &entry->lock_wait_seq;
    }
    expected = __atomic_load_n(wait_word, __ATOMIC_RELAXED);
    _rin_stdio_lock_table_leave();
    _rin_stdio_wait_word(wait_word, expected);
    if (wait_word == &_rin_stdio_lock_table_seq) return 0;

    _rin_stdio_lock_table_enter();
    {
        int closing = entry->active == 0u || entry->lock_closing != 0u;
        int acquired = 0;
        int notify_table = 0;
        if (!closing && entry->lock_owner == 0u) {
            entry->lock_owner = owner;
            entry->lock_depth = 1u;
            acquired = 1;
        }
        if (entry->lock_waiters > 0u) --entry->lock_waiters;
        if (entry->lock_waiters == 0u) {
            __atomic_add_fetch(&_rin_stdio_lock_table_seq, 1u,
                               __ATOMIC_RELEASE);
            notify_table = 1;
        }
        _rin_stdio_lock_table_leave();
        if (notify_table)
            _rin_stdio_wake_word(&_rin_stdio_lock_table_seq, 0x7fffffff);
        return closing ? 1 : (acquired ? 2 : 0);
    }
}

_RIN_STDIO_API void flockfile(FILE* stream) {
    if (!stream || !_rin_stdio_stream_owner(stream)) return;
    while (_rin_stdio_stream_lock_try(stream) != 0) {
        int wait_result = _rin_stdio_stream_lock_wait(stream);
        if (wait_result == 1 || wait_result == 2) return;
    }
}

_RIN_STDIO_API int ftrylockfile(FILE* stream) {
    return _rin_stdio_stream_lock_try(stream);
}

_RIN_STDIO_API void funlockfile(FILE* stream) {
    _RinStdioStreamOwner* entry;
    uintptr_t owner;
    int saved_errno;
    if (!stream) return;
    entry = _rin_stdio_stream_owner(stream);
    if (!entry) return;
    saved_errno = errno;
    owner = _rin_stdio_lock_owner_token();
    _rin_stdio_lock_table_enter();
    if (entry->active != 0u && entry->lock_owner == owner) {
        if (entry->lock_depth > 1u) {
            --entry->lock_depth;
        } else {
            entry->lock_owner = 0u;
            entry->lock_depth = 0u;
            __atomic_add_fetch(&entry->lock_wait_seq, 1u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&_rin_stdio_lock_table_seq, 1u,
                               __ATOMIC_RELEASE);
            _rin_stdio_lock_table_leave();
            _rin_stdio_wake_word(&entry->lock_wait_seq, 0x7fffffff);
            _rin_stdio_wake_word(&_rin_stdio_lock_table_seq, 0x7fffffff);
            errno = saved_errno;
            return;
        }
    }
    _rin_stdio_lock_table_leave();
    errno = saved_errno;
}

static inline void _rin_stdio_stream_lock_reset_closed(FILE* stream) {
    _RinStdioStreamOwner* entry = _rin_stdio_stream_owner(stream);
    if (!entry) return;
    _rin_stdio_lock_table_enter();
    if (entry->lock_closing != 0u && entry->lock_owner == 0u &&
        entry->lock_waiters == 0u) {
        entry->active = 0u;
        entry->lock_closing = 0u;
        entry->lock_depth = 0u;
        if (_rin_stdio_active_stream_count != 0u)
            --_rin_stdio_active_stream_count;
        if (entry != &_rin_stdio_standard_owners[0] &&
            entry != &_rin_stdio_standard_owners[1] &&
            entry != &_rin_stdio_standard_owners[2]) {
            entry->free_next = _rin_stdio_free_stream_owners;
            _rin_stdio_free_stream_owners = entry;
        }
    }
    _rin_stdio_lock_table_leave();
}

static inline int _rin_stdio_stream_lock_close_begin(FILE* stream) {
    _RinStdioStreamOwner* closing_entry;
    uintptr_t owner = _rin_stdio_lock_owner_token();
    int saved_errno;

    if (!stream) return 0;
    closing_entry = _rin_stdio_stream_owner(stream);
    if (!closing_entry) return 0;
    saved_errno = errno;
    _rin_stdio_lock_table_enter();
    if (closing_entry->stream != stream || closing_entry->active == 0u ||
        closing_entry->lock_owner != owner ||
        closing_entry->lock_closing != 0u) {
        _rin_stdio_lock_table_leave();
        errno = saved_errno;
        return 0;
    }
    closing_entry->lock_closing = 1u;
    __atomic_add_fetch(&closing_entry->lock_wait_seq, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&_rin_stdio_lock_table_seq, 1u, __ATOMIC_RELEASE);
    _rin_stdio_lock_table_leave();

    /* Best-effort wake/wait: the close result is decided by the I/O
     * outcome, so the lock dance must not clobber errno (same idiom
     * as funlockfile). Otherwise every successful fclose reports the
     * wake failure (ENOSYS where futex is unimplemented). */
    _rin_stdio_wake_word(&closing_entry->lock_wait_seq, 0x7fffffff);
    _rin_stdio_wake_word(&_rin_stdio_lock_table_seq, 0x7fffffff);
    for (;;) {
        uint32_t expected;
        _rin_stdio_lock_table_enter();
        if (closing_entry->lock_waiters == 0u) {
            _rin_stdio_lock_table_leave();
            errno = saved_errno;
            return 1;
        }
        expected = __atomic_load_n(&_rin_stdio_lock_table_seq,
                                  __ATOMIC_RELAXED);
        _rin_stdio_lock_table_leave();
        _rin_stdio_wait_word(&_rin_stdio_lock_table_seq, expected);
    }
}

/* Called by the pthread runtime after TLS destructors. A thread that exits
 * while holding FILE locks must release each owner record and wake waiters. */
_RIN_STDIO_API void rin_stdio_thread_exit_cleanup(void) {
    uintptr_t owner = _rin_stdio_lock_owner_token();
    _RinStdioStreamOwner* entry = __atomic_load_n(
        &_rin_stdio_stream_owners, __ATOMIC_ACQUIRE);
    while (entry) {
        int wake = 0;
        _RinStdioStreamOwner* next = __atomic_load_n(
            &entry->next, __ATOMIC_ACQUIRE);
        _rin_stdio_lock_table_enter();
        if (entry->active != 0u && entry->lock_owner == owner) {
            entry->lock_owner = 0u;
            entry->lock_depth = 0u;
            __atomic_add_fetch(&entry->lock_wait_seq, 1u,
                               __ATOMIC_RELEASE);
            __atomic_add_fetch(&_rin_stdio_lock_table_seq, 1u,
                               __ATOMIC_RELEASE);
            wake = 1;
        }
        _rin_stdio_lock_table_leave();
        if (wake) {
            _rin_stdio_wake_word(&entry->lock_wait_seq, 0x7fffffff);
            _rin_stdio_wake_word(&_rin_stdio_lock_table_seq, 0x7fffffff);
        }
        entry = next;
    }
}

/* Standard streams select their default buffer on first I/O, when terminal
 * status can be queried without changing the public FILE layout. */
static unsigned char _rin_stdio_standard_buffer_pending[3] = {1u, 1u, 0u};

/* Update streams reuse FILE.buf for input and output. Keep the active
 * direction out of FILE so its public ABI remains unchanged. */
#define _RIN_STDIO_IO_DIRECTION_NONE 0u
#define _RIN_STDIO_IO_DIRECTION_READ 1u
#define _RIN_STDIO_IO_DIRECTION_WRITE 2u

#ifdef stdin
#undef stdin
#endif
#ifdef stdout
#undef stdout
#endif
#ifdef stderr
#undef stderr
#endif
#define stdin  (&_stdin_file)
#define stdout (&_stdout_file)
#define stderr (&_stderr_file)

_RIN_STDIO_API FILE* rin_stdio_get_stdin(void) {
    return &_stdin_file;
}

_RIN_STDIO_API FILE* rin_stdio_get_stdout(void) {
    return &_stdout_file;
}

_RIN_STDIO_API FILE* rin_stdio_get_stderr(void) {
    return &_stderr_file;
}

/* C guarantees at least one byte of pushback per open stream.  Keep the first
 * five bytes inline for normal cursor work, then allocate a bounded spill only
 * when a scanner must restore a longer rejected token. */
#define _RIN_STDIO_UNGETC_INLINE_CAPACITY 5u
#define _RIN_STDIO_UNGETC_CAPACITY 4096u
/* Wide scanners need to restore a complete rejected numeric token, not just
 * the two scalars required by the basic ungetwc contract.  Keep the common
 * case inline in FILE and spill to the heap on demand, growing
 * geometrically past the legacy 4096 so unbounded fields restore fully
 * (B58: fwscanf float paths unread whole rejected runs). Growth failure
 * fails the push exactly like the old capacity cap did. */
#define _RIN_STDIO_WIDE_UNGETWC_CAPACITY 4096u
struct _RinStdioWideUngetwcOwner {
    FILE* stream;
    uint32_t* spill;
    size_t count;
    size_t capacity;
    struct _RinStdioWideUngetwcOwner* next;
};
static struct _RinStdioWideUngetwcOwner*
    _rin_stdio_wide_ungetwc_owners;

static inline void _rin_stdio_ungetc_clear_inline(
    _RinStdioStreamOwner* owner) {
    if (!owner) return;
    memset(owner->ungetc_byte, 0, sizeof(owner->ungetc_byte));
    memset(owner->ungetc_valid, 0, sizeof(owner->ungetc_valid));
}

static inline size_t _rin_stdio_ungetc_count(
    FILE* stream) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    if (!owner) return 0u;
    if (owner->ungetc_spill) return owner->ungetc_spill_count;
    return (size_t)(owner->ungetc_valid[0] != 0u) +
           (size_t)(owner->ungetc_valid[1] != 0u) +
           (size_t)(owner->ungetc_valid[2] != 0u) +
           (size_t)(owner->ungetc_valid[3] != 0u) +
           (size_t)(owner->ungetc_valid[4] != 0u);
}

static inline void _rin_stdio_ungetc_clear(
    FILE* stream) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    if (!owner) return;
    if (owner->ungetc_spill) {
        free(owner->ungetc_spill);
        owner->ungetc_spill = NULL;
        owner->ungetc_spill_count = 0u;
    }
    _rin_stdio_ungetc_clear_inline(owner);
}

static inline int _rin_stdio_ungetc_pop(FILE* stream,
                                        unsigned char* value_out) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    unsigned char* spill;
    size_t count;
    size_t index;

    if (!owner || !value_out) return 0;
    spill = owner->ungetc_spill;
    if (spill) {
        count = owner->ungetc_spill_count;
        if (count == 0u) return 0;
        *value_out = spill[0];
        if (count == 1u) {
            free(spill);
            owner->ungetc_spill = NULL;
            owner->ungetc_spill_count = 0u;
            return 1;
        }
        for (index = 1u; index < count; ++index) spill[index - 1u] = spill[index];
        owner->ungetc_spill_count = count - 1u;
        return 1;
    }
    if (!owner->ungetc_valid[0]) return 0;
    *value_out = owner->ungetc_byte[0];
    for (index = 1u; index < _RIN_STDIO_UNGETC_INLINE_CAPACITY; ++index) {
        owner->ungetc_byte[index - 1u] = owner->ungetc_byte[index];
        owner->ungetc_valid[index - 1u] = owner->ungetc_valid[index];
    }
    owner->ungetc_byte[4] = 0u;
    owner->ungetc_valid[4] = 0u;
    return 1;
}

static inline int _rin_stdio_ungetc_push(FILE* stream,
                                         unsigned char value) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    unsigned char* spill;
    size_t count;
    size_t index;

    if (!owner) return 0;
    spill = owner->ungetc_spill;
    count = _rin_stdio_ungetc_count(stream);
    if (count == _RIN_STDIO_UNGETC_CAPACITY) return 0;
    if (!spill && count == _RIN_STDIO_UNGETC_INLINE_CAPACITY) {
        spill = (unsigned char*)malloc(_RIN_STDIO_UNGETC_CAPACITY);
        if (!spill) return 0;
        memcpy(spill, owner->ungetc_byte, _RIN_STDIO_UNGETC_INLINE_CAPACITY);
        owner->ungetc_spill = spill;
        owner->ungetc_spill_count = count;
        _rin_stdio_ungetc_clear_inline(owner);
    }
    if (spill) {
        for (index = count; index != 0u; --index) spill[index] = spill[index - 1u];
        spill[0] = value;
        owner->ungetc_spill_count = count + 1u;
        return 1;
    }
    if (owner->ungetc_valid[0]) {
        for (index = _RIN_STDIO_UNGETC_INLINE_CAPACITY - 1u;
             index != 0u; --index) {
            owner->ungetc_byte[index] = owner->ungetc_byte[index - 1u];
            owner->ungetc_valid[index] = owner->ungetc_valid[index - 1u];
        }
        owner->ungetc_valid[1] = 1u;
    }
    owner->ungetc_byte[0] = value;
    owner->ungetc_valid[0] = 1u;
    return 1;
}

/* The caller holds _rin_stdio_lock_table_guard and the stream lock. */
static inline int _rin_stdio_stream_snapshot_matches_locked(
    FILE* stream, uint64_t generation) {
    _RinStdioStreamOwner* owner;
    if (!stream || generation == 0u) return 0;
    owner = _rin_stdio_stream_owner(stream);
    return owner != NULL && owner->active != 0u &&
           owner->generation == generation;
}

_RIN_STDIO_INTERNAL void _rin_stdio_wide_pushback_clear(FILE* stream) {
    struct _RinStdioWideUngetwcOwner* previous = NULL;
    struct _RinStdioWideUngetwcOwner* owner =
        _rin_stdio_wide_ungetwc_owners;
    while (owner && owner->stream != stream) {
        previous = owner;
        owner = owner->next;
    }
    if (owner) {
        if (owner->spill) free(owner->spill);
        if (previous) previous->next = owner->next;
        else _rin_stdio_wide_ungetwc_owners = owner->next;
        free(owner);
    }
    if (stream) {
        stream->wide_pushback = 0u;
        stream->wide_pushback_valid = 0;
        stream->wide_pushback_second = 0u;
        stream->wide_pushback_second_valid = 0;
    }
}

_RIN_STDIO_INTERNAL int _rin_stdio_wide_pushback_pop(FILE* stream,
                                               uint32_t* value_out) {
    struct _RinStdioWideUngetwcOwner* owner;
    size_t count;
    if (!stream || !value_out) return 0;
    owner = _rin_stdio_wide_ungetwc_owners;
    while (owner && owner->stream != stream) owner = owner->next;
    if (owner && owner->spill) {
        count = owner->count;
        if (count == 0u) return 0;
        *value_out = owner->spill[count - 1u];
        owner->count = count - 1u;
        if (count == 1u) {
            free(owner->spill);
            owner->spill = (uint32_t*)0;
            _rin_stdio_wide_pushback_clear(stream);
        }
        return 1;
    }
    if (!stream->wide_pushback_valid) return 0;
    *value_out = stream->wide_pushback;
    if (stream->wide_pushback_second_valid) {
        stream->wide_pushback = stream->wide_pushback_second;
        stream->wide_pushback_second = 0u;
        stream->wide_pushback_second_valid = 0;
    } else {
        stream->wide_pushback = 0u;
        stream->wide_pushback_valid = 0;
    }
    return 1;
}

_RIN_STDIO_INTERNAL int _rin_stdio_wide_pushback_push(FILE* stream,
                                                uint32_t value) {
    struct _RinStdioWideUngetwcOwner* owner;
    uint32_t* spill;
    size_t count;
    if (!stream) return 0;
    owner = _rin_stdio_wide_ungetwc_owners;
    while (owner && owner->stream != stream) owner = owner->next;
    if (owner && owner->spill) {
        count = owner->count;
        if (count >= owner->capacity) {
            size_t grown;
            uint32_t* replacement;
            if (owner->capacity > (SIZE_MAX - 1u) / 2u) return 0;
            grown = owner->capacity * 2u;
            if (grown == 0u) grown = _RIN_STDIO_WIDE_UNGETWC_CAPACITY;
            if (grown > SIZE_MAX / sizeof(uint32_t)) return 0;
            replacement = (uint32_t*)malloc(grown * sizeof(uint32_t));
            if (!replacement) return 0;
            memcpy(replacement, owner->spill, count * sizeof(uint32_t));
            free(owner->spill);
            owner->spill = replacement;
            owner->capacity = grown;
        }
        owner->spill[count] = value;
        owner->count = count + 1u;
        return 1;
    }
    if (!stream->wide_pushback_valid) {
        stream->wide_pushback = value;
        stream->wide_pushback_valid = 1;
        return 1;
    }
    if (!stream->wide_pushback_second_valid) {
        stream->wide_pushback_second = stream->wide_pushback;
        stream->wide_pushback_second_valid = 1;
        stream->wide_pushback = value;
        return 1;
    }
    spill = (uint32_t*)malloc(_RIN_STDIO_WIDE_UNGETWC_CAPACITY *
                              sizeof(uint32_t));
    if (!spill) return 0;
    /* The inline representation is top-first; the spill is bottom-first so
     * pop() remains LIFO after the transition. */
    spill[0] = stream->wide_pushback_second;
    spill[1] = stream->wide_pushback;
    spill[2] = value;
    owner = (struct _RinStdioWideUngetwcOwner*)malloc(sizeof(*owner));
    if (!owner) {
        free(spill);
        return 0;
    }
    owner->stream = stream;
    owner->spill = spill;
    owner->count = 3u;
    owner->capacity = _RIN_STDIO_WIDE_UNGETWC_CAPACITY;
    owner->next = _rin_stdio_wide_ungetwc_owners;
    _rin_stdio_wide_ungetwc_owners = owner;
    stream->wide_pushback = 0u;
    stream->wide_pushback_valid = 0;
    stream->wide_pushback_second = 0u;
    stream->wide_pushback_second_valid = 0;
    return 1;
}

/* Encoded width of a pushed-back scalar (B48: ungetwc only stores valid
 * scalars, so the UTF-8 width is total and matches the bytes the scalar
 * was read from when fwscanf restores a rejected token). */
static inline size_t _rin_stdio_wide_scalar_width(uint32_t value) {
    if (value < 0x80u) return 1u;
    if (value < 0x800u) return 2u;
    if (value < 0x10000u) return 3u;
    return 4u;
}

static inline size_t _rin_stdio_wide_pushback_count(FILE* stream) {
    struct _RinStdioWideUngetwcOwner* owner;
    size_t count;
    if (!stream) return 0u;
    owner = _rin_stdio_wide_ungetwc_owners;
    while (owner && owner->stream != stream) owner = owner->next;
    if (owner && owner->spill) return owner->count;
    count = 0u;
    if (stream->wide_pushback_valid) ++count;
    if (stream->wide_pushback_second_valid) ++count;
    return count;
}

static inline size_t _rin_stdio_wide_pushback_bytes(FILE* stream) {
    struct _RinStdioWideUngetwcOwner* owner;
    size_t bytes;
    size_t index;
    if (!stream) return 0u;
    owner = _rin_stdio_wide_ungetwc_owners;
    while (owner && owner->stream != stream) owner = owner->next;
    if (owner && owner->spill) {
        bytes = 0u;
        for (index = 0u; index < owner->count; ++index)
            bytes += _rin_stdio_wide_scalar_width(owner->spill[index]);
        return bytes;
    }
    bytes = 0u;
    if (stream->wide_pushback_valid)
        bytes += _rin_stdio_wide_scalar_width(stream->wide_pushback);
    if (stream->wide_pushback_second_valid)
        bytes += _rin_stdio_wide_scalar_width(stream->wide_pushback_second);
    return bytes;
}

/* Position correction for pushed-back wide scalars (B48: mirrors the
 * narrow ungetc correction; wide memstreams count wide units, byte
 * streams count encoded bytes). */
static inline size_t _rin_stdio_wide_pushback_correction(FILE* stream) {
#if defined(RIN_USERSPACE)
    if (rin_stdio_memstream_kind(stream) == RIN_STDIO_MEMSTREAM_WIDE)
        return _rin_stdio_wide_pushback_count(stream);
#endif
    return _rin_stdio_wide_pushback_bytes(stream);
}

/* Bytes consumed for a still-incomplete wide character (EAGAIN mid-sequence).
 * The UTF-8 machine packs the consumed count in the low byte of the packed
 * state; single-byte codesets never leave a pending state. */
static inline size_t _rin_stdio_wide_decode_pending_bytes(FILE* stream) {
    uint32_t state;
    uint32_t codepoint;
    if (!stream) return 0u;
    _rin_stdio_wide_decode_state_get(stream, &state, &codepoint);
    (void)codepoint;
    return (size_t)(state & 0xFFu);
}

/* The syscall ABI returns a signed target word, whereas FILE retains an int
 * descriptor and ftell has a long public result.  Never narrow either result
 * before its representability has been established. */
static inline int _rin_stdio_fd_from_result(intptr_t result, int* output) {
    if (!output) {
        errno = EINVAL;
        return -1;
    }
    if (result < 0) {
        if (result != -1) errno = EIO;
        return -1;
    }
    if ((uintptr_t)result > (uintptr_t)INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    *output = (int)result;
    return 0;
}

static inline int _rin_stdio_long_from_result(intptr_t result, long* output) {
    if (!output) {
        errno = EINVAL;
        return -1;
    }
    if (result < 0) {
        if (result != -1) errno = EIO;
        return -1;
    }
    if ((uintptr_t)result > (uintptr_t)LONG_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    *output = (long)result;
    return 0;
}

/* Normalize raw stdio syscall words once at the shared result boundary.  The
 * generic POSIXizer only recognizes the documented errno range; a backend
 * word outside it must not leak as a stale-errno failure through I/O/status
 * callers. */
static inline intptr_t _rin_stdio_syscall_result(intptr_t result) {
    result = __rin_syscall_posixize(result);
    if (result < 0 && result != -1) {
        errno = EIO;
        return -1;
    }
    return result;
}

static inline intptr_t _rin_stdio_read_backend(FILE* stream,
                                                unsigned char* output,
                                                size_t length) {
#if defined(RIN_USERSPACE)
    intptr_t result = 0;
    if (rin_stdio_cookie_read(stream, output, length, &result))
        return result;
    if (rin_stdio_memstream_read(stream, output, length, &result))
        return result;
#endif
    if (length > (size_t)_RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES)
        length = (size_t)_RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES;
    return _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL3(
        SYS_READ, (uintptr_t)stream->fd, (uintptr_t)output,
        (uintptr_t)length));
}

static inline intptr_t _rin_stdio_write_backend(FILE* stream,
                                                 const unsigned char* input,
                                                 size_t length) {
#if defined(RIN_USERSPACE)
    intptr_t result = 0;
    if (rin_stdio_cookie_write(stream, input, length, &result))
        return result;
    if (rin_stdio_memstream_write(stream, input, length, &result))
        return result;
#endif
    if (length > (size_t)_RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES)
        length = (size_t)_RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES;
    return _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL3(
        SYS_WRITE, (uintptr_t)stream->fd, (uintptr_t)input,
        (uintptr_t)length));
}

static inline int _rin_stdio_claim_byte_orientation(FILE* stream) {
    if (!stream) return 0;
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return 0;
#endif
    if (stream->orientation > 0) {
        errno = EINVAL;
        stream->error = 1;
        return 0;
    }
    if (stream->orientation == 0) stream->orientation = -1;
    return 1;
}

_RIN_STDIO_INTERNAL int _rin_stdio_claim_wide_orientation(FILE* stream) {
    if (!stream) return 0;
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return 0;
#endif
    if (stream->orientation < 0) {
        errno = EINVAL;
        stream->error = 1;
        return 0;
    }
    if (stream->orientation == 0) {
        _rin_stdio_wide_pushback_clear(stream);
        stream->orientation = 1;
    }
    return 1;
}

/* ═══════════════════════════════════════════════════════════════
 * 文字出力
 * ═══════════════════════════════════════════════════════════════*/

static inline int _rin_stdio_write_all_raw(FILE* stream, const char* data,
                                           size_t length) {
    size_t written = 0;
    if (!stream || (!data && length != 0)) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return -1;
    }
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return -1;
#endif
    while (written < length) {
        intptr_t result = _rin_stdio_write_backend(
            stream, (const unsigned char*)(data + written),
            length - written);
        if (result < 0) {
            stream->error = 1;
            return -1;
        }
        if (result == 0) {
            errno = EIO;
            stream->error = 1;
            return -1;
        }
        if ((uintptr_t)result > (uintptr_t)(length - written)) {
            errno = EIO;
            stream->error = 1;
            return -1;
        }
        written += (size_t)(uintptr_t)result;
    }
    return 0;
}

static inline int _rin_stdio_output_buffer_enabled(const FILE* stream) {
    return stream && (stream->mode & O_ACCMODE) != O_RDONLY &&
        stream->buf && stream->buf_size != 0u &&
        (stream->buf_mode == _IOFBF || stream->buf_mode == _IOLBF);
}

static inline int _rin_stdio_output_is_buffered(const FILE* stream) {
    return _rin_stdio_output_buffer_enabled(stream);
}

static inline int _rin_stdio_stream_is_readable(FILE* stream) {
    if (!stream) {
        errno = EINVAL;
        return 0;
    }
    if ((stream->mode & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        stream->error = 1;
        return 0;
    }
    return 1;
}

static inline size_t _rin_stdio_buffer_position(const FILE* stream) {
    return stream ? stream->buf_pos : 0u;
}

static inline unsigned char _rin_stdio_get_io_direction(FILE* stream) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    return owner ? owner->io_direction : _RIN_STDIO_IO_DIRECTION_NONE;
}

static inline void _rin_stdio_set_io_direction(FILE* stream,
                                                unsigned char direction) {
    _RinStdioStreamOwner* owner = _rin_stdio_stream_owner(stream);
    if (owner) owner->io_direction = direction;
}

static inline int _rin_stdio_input_buffer_enabled(const FILE* stream) {
    return stream && (stream->mode & O_ACCMODE) != O_WRONLY &&
        stream->buf && stream->buf_size != 0u &&
        (stream->buf_mode == _IOFBF || stream->buf_mode == _IOLBF);
}

static inline int _rin_stdio_input_buffer_valid(FILE* stream) {
    if (!_rin_stdio_input_buffer_enabled(stream)) return 1;
    if (stream->buf_pos <= stream->buf_end &&
        stream->buf_end <= stream->buf_size)
        return 1;
    errno = EIO;
    stream->error = 1;
    return 0;
}

static inline size_t _rin_stdio_input_buffer_unread(FILE* stream) {
    if (_rin_stdio_get_io_direction(stream) != _RIN_STDIO_IO_DIRECTION_READ)
        return 0u;
    if (!_rin_stdio_input_buffer_enabled(stream)) return 0u;
    if (!_rin_stdio_input_buffer_valid(stream)) return (size_t)-1;
    return stream->buf_end - stream->buf_pos;
}

static inline int _rin_stdio_standard_stream_index(FILE* stream) {
    if (stream == &_stdin_file) return 0;
    if (stream == &_stdout_file) return 1;
    if (stream == &_stderr_file) return 2;
    return -1;
}

static inline int _rin_stdio_stream_is_terminal(FILE* stream) {
    struct termios attributes;
    int saved_errno = errno;
    int result = stream ? tcgetattr(stream->fd, &attributes) : -1;
    errno = saved_errno;
    return result == 0;
}

static inline void _rin_stdio_replace_buffer(FILE* stream,
                                             unsigned char* buffer,
                                             size_t size, int mode,
                                             int owned) {
    unsigned char* previous_buffer = stream->buf;
    int previous_owned = stream->buf_owned;

    stream->buf = buffer;
    stream->buf_size = size;
    stream->buf_pos = 0u;
    stream->buf_end = 0u;
    stream->buf_mode = mode;
    stream->buf_owned = owned;

    if (previous_owned && previous_buffer) free(previous_buffer);
}

/* stdio buffering is an optimization: allocation failure leaves a valid
 * unbuffered stream and does not turn fopen/fdopen into an allocation API. */
static inline void _rin_stdio_install_default_buffer(FILE* stream, int mode) {
    int saved_errno = errno;
    unsigned char* buffer;
    if (!stream) return;
    if (mode == _IONBF) {
        _rin_stdio_replace_buffer(stream, NULL, 0u, _IONBF, 0);
        errno = saved_errno;
        return;
    }
    buffer = (unsigned char*)malloc(BUFSIZ);
    if (!buffer) {
        _rin_stdio_replace_buffer(stream, NULL, 0u, _IONBF, 0);
        errno = saved_errno;
        return;
    }
    _rin_stdio_replace_buffer(stream, buffer, BUFSIZ, mode, 1);
    errno = saved_errno;
}

/* Stream storage has a stable address until process teardown. A closed owner
 * can be reused only after fclose() has drained its waiters. */
static inline FILE* _rin_stdio_stream_allocate(int fd, unsigned int flags,
                                                int orientation,
                                                int install_buffer) {
    _RinStdioStreamOwner* owner;
    _RinStdioStreamOwner* fresh = NULL;
    int is_new_owner;
    _rin_stdio_stream_registry_initialize();
    for (;;) {
        owner = NULL;
        is_new_owner = 0;
        _rin_stdio_lock_table_enter();
        if (_rin_stdio_free_stream_owners != NULL) {
            owner = _rin_stdio_free_stream_owners;
            _rin_stdio_free_stream_owners = owner->free_next;
            owner->free_next = NULL;
            if (!_rin_stdio_stream_generation_advance_locked(owner)) {
                owner->free_next = _rin_stdio_free_stream_owners;
                _rin_stdio_free_stream_owners = owner;
                _rin_stdio_lock_table_leave();
                if (fresh) RIN_STDIO_STREAM_OWNER_FREE(fresh);
                errno = EOVERFLOW;
                return NULL;
            }
            owner->active = 1u;
            ++_rin_stdio_active_stream_count;
        } else if (_rin_stdio_active_stream_count >=
                   (size_t)STREAM_MAX) {
            _rin_stdio_lock_table_leave();
            if (fresh) RIN_STDIO_STREAM_OWNER_FREE(fresh);
            errno = EMFILE;
            return NULL;
        } else if (fresh) {
            owner = fresh;
            fresh = NULL;
            is_new_owner = 1;
            owner->stream = &owner->file;
            if (!_rin_stdio_stream_generation_advance_locked(owner)) {
                _rin_stdio_lock_table_leave();
                RIN_STDIO_STREAM_OWNER_FREE(owner);
                errno = EOVERFLOW;
                return NULL;
            }
            owner->active = 1u;
            ++_rin_stdio_active_stream_count;
            __atomic_store_n(&_rin_stdio_stream_owners_tail->next, owner,
                             __ATOMIC_RELEASE);
            _rin_stdio_stream_owners_tail = owner;
        } else {
            _rin_stdio_lock_table_leave();
            fresh = (_RinStdioStreamOwner*)
                RIN_STDIO_STREAM_OWNER_MALLOC(sizeof(*fresh));
            if (!fresh) {
                errno = ENOMEM;
                return NULL;
            }
            memset(fresh, 0, sizeof(*fresh));
            continue;
        }

        owner->io_direction = _RIN_STDIO_IO_DIRECTION_NONE;
        owner->lock_owner = 0u;
        owner->lock_depth = 0u;
        owner->lock_waiters = 0u;
        owner->lock_closing = 0u;
        owner->file.fd = fd;
        owner->file.eof = 0;
        owner->file.error = 0;
        owner->file.mode = (int)flags;
        owner->file.buf = NULL;
        owner->file.buf_size = 0u;
        owner->file.buf_pos = 0u;
        owner->file.buf_end = 0u;
        owner->file.buf_mode = _IONBF;
        owner->file.orientation = orientation;
        owner->file.wide_pushback = 0u;
        owner->file.wide_pushback_valid = 0;
        owner->file.wide_pushback_second = 0u;
        owner->file.wide_pushback_second_valid = 0;
        owner->file.buf_owned = 0;
        owner->wide_decode_state = 0u;
        owner->wide_decode_codepoint = 0u;
        if (is_new_owner)
            _rin_stdio_stream_index_insert_locked(owner);
        _rin_stdio_lock_table_leave();
        if (fresh) {
            free(fresh);
            fresh = NULL;
        }
        _rin_stdio_ungetc_clear(owner->stream);
        if (install_buffer)
            _rin_stdio_install_default_buffer(owner->stream, _IOFBF);
        return owner->stream;
    }
}

static inline int _rin_stdio_stream_snapshot_capture(
    _RinStdioStreamSnapshot** streams_out, size_t* count_out) {
    _RinStdioStreamSnapshot* streams;
    size_t capacity;
    if (!streams_out || !count_out) {
        errno = EINVAL;
        return -1;
    }
    *streams_out = NULL;
    *count_out = 0u;
    _rin_stdio_stream_registry_initialize();
    for (;;) {
        capacity = 0u;
        _rin_stdio_lock_table_enter();
        for (_RinStdioStreamOwner* owner = _rin_stdio_stream_owners;
             owner; owner = __atomic_load_n(&owner->next, __ATOMIC_ACQUIRE)) {
            if (owner->active != 0u) {
                if (capacity == (size_t)-1) {
                    _rin_stdio_lock_table_leave();
                    errno = EOVERFLOW;
                    return -1;
                }
                ++capacity;
            }
        }
        _rin_stdio_lock_table_leave();
        if (capacity == 0u) return 0;
        if (capacity > (size_t)-1 / sizeof(*streams)) {
            errno = EOVERFLOW;
            return -1;
        }
        streams = (_RinStdioStreamSnapshot*)malloc(
            capacity * sizeof(*streams));
        if (!streams) {
            errno = ENOMEM;
            return -1;
        }
        size_t count = 0u;
        int retry = 0;
        _rin_stdio_lock_table_enter();
        for (_RinStdioStreamOwner* owner = _rin_stdio_stream_owners;
             owner; owner = __atomic_load_n(&owner->next, __ATOMIC_ACQUIRE)) {
            if (owner->active == 0u) continue;
            if (count == capacity) {
                retry = 1;
                break;
            }
            streams[count].stream = owner->stream;
            streams[count].generation = owner->generation;
            ++count;
        }
        _rin_stdio_lock_table_leave();
        if (retry) {
            free(streams);
            continue;
        }
        *streams_out = streams;
        *count_out = count;
        return 0;
    }
}

static inline int _rin_stdio_default_buffer_mode(FILE* stream) {
    if (stream == &_stderr_file) return _IONBF;
    if (stream == &_stdin_file && _rin_stdio_stream_is_terminal(stream))
        return _IOLBF;
    if (stream == &_stdout_file && _rin_stdio_stream_is_terminal(stream))
        return _IOLBF;
    return _IOFBF;
}

static inline void _rin_stdio_initialize_standard_buffer(FILE* stream) {
    int index = _rin_stdio_standard_stream_index(stream);
    if (index < 0 || !_rin_stdio_standard_buffer_pending[index]) return;
    _rin_stdio_standard_buffer_pending[index] = 0u;
    _rin_stdio_install_default_buffer(
        stream, _rin_stdio_default_buffer_mode(stream));
}

/* A buffered update stream can have its descriptor beyond the next byte the
 * caller will read. Rewind only when unread input or pushback exists, so
 * non-seekable streams remain usable after a completely consumed read. */
_RIN_STDIO_API int fseek(FILE* stream, long offset, int whence);

static inline int _rin_stdio_sync_input_before_write(FILE* stream) {
    size_t unread;
    int stream_index;
    unsigned char direction;
    if (!stream) return 0;
    if ((stream->mode & O_ACCMODE) == O_RDONLY) return 0;
    direction = _rin_stdio_get_io_direction(stream);
    if ((stream->mode & O_ACCMODE) == O_RDWR &&
        direction == _RIN_STDIO_IO_DIRECTION_READ) {
        unread = _rin_stdio_input_buffer_unread(stream);
        if (unread == (size_t)-1) return -1;
        stream_index = _rin_stdio_stream_index(stream);
        if (unread != 0u ||
            (stream_index >= 0 &&
             _rin_stdio_ungetc_count(stream) != 0u)) {
            if (fseek(stream, 0L, SEEK_CUR) != 0) return -1;
        } else {
            /* All prefetched bytes were consumed; discard the exhausted
             * input window before reusing the storage for output. */
            stream->buf_pos = 0u;
            stream->buf_end = 0u;
        }
    }
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_WRITE);
    return 0;
}

static inline int _rin_stdio_flush_output_buffer(FILE* stream) {
    size_t consumed = 0u;
    size_t pending;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    if (!_rin_stdio_output_buffer_enabled(stream) ||
        _rin_stdio_get_io_direction(stream) == _RIN_STDIO_IO_DIRECTION_READ)
        return 0;
    if (stream->buf_pos > stream->buf_size) {
        errno = EIO;
        stream->error = 1;
        return -1;
    }

    pending = stream->buf_pos;
    while (consumed < pending) {
        intptr_t result = _rin_stdio_write_backend(
            stream, stream->buf + consumed, pending - consumed);
        if (result < 0 || result == 0 ||
            (uintptr_t)result > (uintptr_t)(pending - consumed)) {
            if (result == 0 || (result > 0 &&
                                (uintptr_t)result >
                                    (uintptr_t)(pending - consumed))) {
                errno = EIO;
            }
            if (consumed != 0u) {
                size_t remaining = pending - consumed;
                for (size_t index = 0u; index < remaining; ++index)
                    stream->buf[index] = stream->buf[consumed + index];
                stream->buf_pos = remaining;
            }
            stream->error = 1;
            return -1;
        }
        consumed += (size_t)(uintptr_t)result;
    }
    stream->buf_pos = 0u;
    return 0;
}

/* Flush stdout before a fill on a line-buffered/unbuffered input stream.
 * glibc parity (_IO_new_file_underflow): only stdout is flushed, and only
 * when it is line-buffered, writable, and not in read direction. Memstream
 * inputs never trigger (separate jumps upstream). Failures are ignored on
 * the read path (stdout keeps its error indicator; errno leaks like
 * glibc's ignored _IO_OVERFLOW result). Takes stdout's lock
 * (recursive) under the input lock; no library path locks in the reverse
 * order, so the edge cannot cycle. */
static inline int _rin_stdio_flush_line_output_stream(FILE* output) {
    int owned;
    int status = 0;
    if (!output) return 0;
    owned = _rin_stdio_stream_owned_by_current(output);
    if (!owned) flockfile(output);
    if (output->buf_mode == _IOLBF &&
        _rin_stdio_output_buffer_enabled(output) &&
        _rin_stdio_get_io_direction(output) != _RIN_STDIO_IO_DIRECTION_READ &&
        (output->mode & O_ACCMODE) != O_RDONLY)
        status = _rin_stdio_flush_output_buffer(output);
    if (!owned) funlockfile(output);
    return status;
}

/* A blocking read from an unbuffered or line-buffered input first flushes
 * every line-buffered output stream, as glibc's _IO_flush_all_linebuffered
 * does, so prompts without a trailing newline are visible before the wait. */
static inline int _rin_stdio_flush_stdout_before_input(FILE* input) {
    size_t bucket;
    if (!input || input->eof) return 0;
    if (input->buf_mode != _IOLBF && input->buf_mode != _IONBF) return 0;
#if defined(RIN_USERSPACE)
    if (rin_stdio_memstream_kind(input) != RIN_STDIO_MEMSTREAM_NONE) return 0;
#endif
    /* stdout leads so prompts appear in the order the program wrote them.  A
     * failed prompt flush keeps its bytes and fails the read, so the caller
     * can retry; other streams are flushed on a best-effort basis. */
    if (_rin_stdio_flush_line_output_stream(&_stdout_file) != 0) return -1;
    for (bucket = 0u; bucket < _RIN_STDIO_STREAM_INDEX_BUCKET_COUNT; ++bucket) {
        _RinStdioStreamOwner* owner = __atomic_load_n(
            &_rin_stdio_stream_index_buckets[bucket], __ATOMIC_ACQUIRE);
        while (owner != NULL) {
            if (owner->stream != input && owner->stream != NULL &&
                owner->stream != &_stdout_file)
                (void)_rin_stdio_flush_line_output_stream(owner->stream);
            owner = __atomic_load_n(&owner->index_next, __ATOMIC_ACQUIRE);
        }
    }
    return 0;
}

/* Returns the number of source bytes copied into the stream or handed to the
 * raw backend.  A flush error can occur after bytes have entered the caller's
 * buffer, so callers receive both that count and the failure state. */
/* O_APPEND coherence for buffered writes: glibc repositions to the
 * end at the start of every write call, so ftell() between the write
 * and the flush already reports end+pending. Backend-only: pending
 * buffer bytes stay queued (flushing here would defeat buffering and
 * observably differs from glibc, which keeps the bytes buffered).
 * Unseekable append streams (pipes) ignore ESPIPE: their writes are
 * inherently ordered and ftell fails on them regardless. */
static inline int _rin_stdio_seek_backend_to_end(FILE* stream) {
#if defined(RIN_USERSPACE)
    int entry_errno = errno;
    int entry_error = stream->error;
    int cookie_status = rin_stdio_cookie_seek(stream, 0, SEEK_END, NULL);
    if (cookie_status != 0) {
        if (cookie_status > 0) return 0;
        if (errno == ESPIPE) {
            stream->error = entry_error;
            errno = entry_errno;
            return 0;
        }
        stream->error = 1;
        return -1;
    }
    if (rin_stdio_memstream_kind(stream) != RIN_STDIO_MEMSTREAM_NONE) {
        if (rin_stdio_memstream_seek(stream, 0, SEEK_END) != 0) {
            stream->error = 1;
            return -1;
        }
        return 0;
    }
#endif
    {
        int64_t position = 0;
        int entry_errno = errno;
        int seek_errno;
        intptr_t ret = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
            SYS_LSEEK64, (uintptr_t)stream->fd, 0u, 0u,
            (uintptr_t)SEEK_END, (uintptr_t)&position));
        if (ret == 0 && position < 0) {
            errno = EIO;
            ret = -1;
        }
        if (ret == 0) return 0;
        seek_errno = errno;
        if (seek_errno == ESPIPE) {
            errno = entry_errno;
            return 0;
        }
        if (ret > 0) errno = EIO;
        else errno = seek_errno;
        stream->error = 1;
        return -1;
    }
}

_RIN_STDIO_INTERNAL size_t _rin_stdio_write_buffered(FILE* stream,
                                               const char* data,
                                               size_t length,
                                               int* failed) {
    size_t copied = 0u;
    if (failed) *failed = 0;
    if (!stream || (!data && length != 0u)) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        if (failed) *failed = 1;
        return 0u;
    }
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) {
        if (failed) *failed = 1;
        return 0u;
    }
#endif
    if ((stream->mode & O_ACCMODE) == O_RDONLY) {
        errno = EBADF;
        stream->error = 1;
        if (failed) *failed = 1;
        return 0u;
    }
    _rin_stdio_initialize_standard_buffer(stream);
    if (_rin_stdio_sync_input_before_write(stream) != 0) {
        stream->error = 1;
        if (failed) *failed = 1;
        return 0u;
    }
    if (!_rin_stdio_output_buffer_enabled(stream)) {
        if (_rin_stdio_write_all_raw(stream, data, length) != 0) {
            if (failed) *failed = 1;
            return 0u;
        }
        return length;
    }

    if ((stream->mode & O_APPEND) != 0u &&
        _rin_stdio_seek_backend_to_end(stream) != 0) {
        if (failed) *failed = 1;
        return 0u;
    }

    if (stream->buf_pos > stream->buf_size) {
        errno = EIO;
        stream->error = 1;
        if (failed) *failed = 1;
        return 0u;
    }

    while (copied < length) {
        size_t available;
        size_t chunk;
        int flush_line = 0;
        if (stream->buf_pos == stream->buf_size &&
            _rin_stdio_flush_output_buffer(stream) != 0) {
            if (failed) *failed = 1;
            return copied;
        }
        available = stream->buf_size - stream->buf_pos;
        chunk = length - copied;
        if (chunk > available) chunk = available;
        if (stream->buf_mode == _IOLBF) {
            for (size_t index = 0u; index < chunk; ++index) {
                if ((unsigned char)data[copied + index] == (unsigned char)'\n') {
                    chunk = index + 1u;
                    flush_line = 1;
                    break;
                }
            }
        }
        memcpy(stream->buf + stream->buf_pos, data + copied, chunk);
        stream->buf_pos += chunk;
        copied += chunk;
        if (stream->buf_pos == stream->buf_size || flush_line) {
            if (_rin_stdio_flush_output_buffer(stream) != 0) {
                if (failed) *failed = 1;
                return copied;
            }
        }
    }
    return copied;
}

static inline int _rin_stdio_write_all_buffered(FILE* stream,
                                                 const char* data,
                                                 size_t length) {
    int failed = 0;
    size_t copied = _rin_stdio_write_buffered(stream, data, length, &failed);
    return (failed || copied != length) ? -1 : 0;
}

static inline int _rin_stdio_write_all(FILE* stream, const char* data,
                                       size_t length) {
    int result;
    if (!stream) return -1;
    flockfile(stream);
    if (!_rin_stdio_claim_byte_orientation(stream)) {
        funlockfile(stream);
        return -1;
    }
    result = _rin_stdio_write_all_buffered(stream, data, length);
    funlockfile(stream);
    return result;
}

static inline int _rin_fputc_unlocked(int c, FILE* stream) {
    char ch = (char)c;
    if (!stream) {
        errno = EINVAL;
        return EOF;
    }
    if (!_rin_stdio_claim_byte_orientation(stream)) return EOF;
    return _rin_stdio_write_all_buffered(stream, &ch, 1u) == 0
        ? (unsigned char)c : EOF;
}

_RIN_STDIO_API int putchar(int c) {
    char ch = (char)c;
    return _rin_stdio_write_all(stdout, &ch, 1) == 0
        ? (unsigned char)c : EOF;
}

_RIN_STDIO_API int putchar_unlocked(int c) {
    return _rin_fputc_unlocked(c, stdout);
}

/* BATCH41: owner builds always emit puts (a foreign puts macro must not
 * suppress the canonical definition). */
#if !defined(puts) || defined(RIN_STDIO_OWNER_BUILD)
_RIN_STDIO_API int puts(const char* s) {
    size_t length = 0;
    int result;
    if (!s) {
        errno = EINVAL;
        return EOF;
    }
    while (s[length]) ++length;
    flockfile(stdout);
    if (!_rin_stdio_claim_byte_orientation(stdout)) {
        funlockfile(stdout);
        return EOF;
    }
    result = _rin_stdio_write_all_buffered(stdout, s, length);
    if (result == 0) result = _rin_stdio_write_all_buffered(stdout, "\n", 1);
    funlockfile(stdout);
    return result == 0 ? 0 : EOF;
}
#endif /* puts */

_RIN_STDIO_API int fputc(int c, FILE* stream) {
    char ch = (char)c;
    return _rin_stdio_write_all(stream, &ch, 1) == 0
        ? (unsigned char)c : EOF;
}

_RIN_STDIO_API int putc_unlocked(int c, FILE* stream) {
    return _rin_fputc_unlocked(c, stream);
}

_RIN_STDIO_API int fputc_unlocked(int c, FILE* stream) {
    return _rin_fputc_unlocked(c, stream);
}

_RIN_STDIO_API int fputs(const char* s, FILE* stream) {
    size_t length = 0;
    /* GCC knows fputs as a builtin with nonnull args; the checks
     * below intentionally tolerate nulls defensively. */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnonnull-compare"
#endif
    if (!s) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return EOF;
    }
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
    while (s[length]) ++length;
    return _rin_stdio_write_all(stream, s, length) == 0 ? 0 : EOF;
}

_RIN_STDIO_API int fputs_unlocked(const char* s, FILE* stream) {
    size_t length = 0u;
    if (!s || !stream) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return EOF;
    }
    while (s[length] != '\0') ++length;
    if (!_rin_stdio_claim_byte_orientation(stream) ||
        _rin_stdio_write_all_buffered(stream, s, length) != 0)
        return EOF;
    return 0;
}

/* ═══════════════════════════════════════════════════════════════
 * 文字入力
 * ═══════════════════════════════════════════════════════════════*/

/* Read at most one backend block.  For caller-provided input buffers, keep
 * the unread suffix in FILE and report only bytes actually copied to output.
 * The caller owns eof/error indicator transitions. */
_RIN_STDIO_INTERNAL intptr_t _rin_stdio_read_block(FILE* stream,
                                             unsigned char* output,
                                             size_t length) {
    size_t available;
    size_t copied;
    intptr_t result;
    if (!stream || (!output && length != 0u)) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return -1;
    }
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return -1;
#endif
    if (length == 0u) return 0;
    if (!_rin_stdio_stream_is_readable(stream)) return -1;
    _rin_stdio_initialize_standard_buffer(stream);
    if (!_rin_stdio_input_buffer_enabled(stream)) {
        if (_rin_stdio_flush_stdout_before_input(stream) != 0) return -1;
        _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_READ);
        return _rin_stdio_read_backend(stream, output, length);
    }
    if (!_rin_stdio_input_buffer_valid(stream)) return -1;
    available = stream->buf_end - stream->buf_pos;
    if (available == 0u) {
        size_t filled = 0u;
        /* Refill in blocks for line-buffered input as well.  Bytes beyond a
         * newline remain in FILE for later calls, avoiding one syscall per
         * byte while preserving the caller-visible line boundary. */
        if (_rin_stdio_flush_stdout_before_input(stream) != 0) return -1;
        result = _rin_stdio_read_backend(stream, stream->buf,
                                         stream->buf_size);
        if (result < 0) return result;
        if ((uintptr_t)result > (uintptr_t)stream->buf_size) {
            errno = EIO;
            return -1;
        }
        filled = (size_t)(uintptr_t)result;
        _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_READ);
        stream->buf_pos = 0u;
        stream->buf_end = filled;
        available = stream->buf_end;
    }
    if (available == 0u) return 0;
    copied = length < available ? length : available;
    if (copied > (size_t)INTPTR_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    for (size_t index = 0u; index < copied; ++index)
        output[index] = stream->buf[stream->buf_pos + index];
    stream->buf_pos += copied;
    return (intptr_t)copied;
}

_RIN_STDIO_API int fgetc(FILE* stream);

_RIN_STDIO_API int getchar(void) {
    return fgetc(stdin);
}

static inline int _rin_fgetc_unlocked(FILE* stream) {
    unsigned char c = 0u;
    intptr_t n;
    int stream_index;
    if (!stream) {
        errno = EINVAL;
        return EOF;
    }
    if (!_rin_stdio_stream_is_readable(stream)) return EOF;
    if (!_rin_stdio_claim_byte_orientation(stream)) return EOF;
    _rin_stdio_initialize_standard_buffer(stream);
    stream_index = _rin_stdio_stream_index(stream);
    if (_rin_stdio_flush_output_buffer(stream) != 0) return EOF;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_READ);
    if (stream_index >= 0 &&
        _rin_stdio_ungetc_pop(stream, &c)) {
        stream->eof = 0;
        return (int)c;
    }
    n = _rin_stdio_read_block(stream, &c, 1u);
    if (n < 0) {
        stream->error = 1;
        return EOF;
    }
    if (n == 0) {
        stream->eof = 1;
        return EOF;
    }
    if (n != 1) {
        errno = EIO;
        stream->error = 1;
        return EOF;
    }
    return (int)c;
}

_RIN_STDIO_API int getchar_unlocked(void) {
    return _rin_fgetc_unlocked(stdin);
}

_RIN_STDIO_API int fgetc(FILE* stream) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return EOF;
    }
    flockfile(stream);
    result = _rin_fgetc_unlocked(stream);
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API int fgetc_unlocked(FILE* stream) {
    return _rin_fgetc_unlocked(stream);
}

_RIN_STDIO_API int getc_unlocked(FILE* stream) {
    return _rin_fgetc_unlocked(stream);
}

/* getc/putc - fgetc/fputc と同等 */
_RIN_STDIO_API int getc(FILE* stream) {
    return fgetc(stream);
}

_RIN_STDIO_API int putc(int c, FILE* stream) {
    return fputc(c, stream);
}

static inline char* _rin_fgets_unlocked(char* s, int size, FILE* stream) {
    char* p = s;
    int c;
    if (!s || !stream) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return NULL;
    }
    if (size <= 0) {
        errno = EINVAL;
        stream->error = 1;
        return NULL;
    }
    if (size == 1) {
        s[0] = '\0';
        return s;
    }
    while (--size > 0 && (c = _rin_fgetc_unlocked(stream)) != EOF) {
        *p++ = (char)c;
        if (c == '\n') break;
    }
    if (p == s) {
        if (stream->error) s[0] = '\0';
        return NULL;
    }
    *p = '\0';
    return s;
}

_RIN_STDIO_API char* fgets(char* s, int size, FILE* stream) {
    char* result;
    if (!stream) {
        errno = EINVAL;
        return NULL;
    }
    flockfile(stream);
    result = _rin_fgets_unlocked(s, size, stream);
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API char* fgets_unlocked(char* s, int size, FILE* stream) {
    return _rin_fgets_unlocked(s, size, stream);
}

static inline void _rin_stdio_mark_stream_error(FILE* stream) {
    if (!stream) return;
    flockfile(stream);
    stream->error = 1;
    funlockfile(stream);
}

/* POSIX getline()/getdelim() share one bounded FILE/fgetc implementation.
 * The buffer is caller-owned and grows geometrically; no host stdio is used.
 */
static inline ssize_t _rin_stdio_getdelim(char** lineptr, size_t* n,
                                          int delimiter, FILE* stream) {
    size_t capacity;
    size_t length = 0u;
    char* replacement;

    if (!lineptr || !n || !stream) {
        _rin_stdio_mark_stream_error(stream);
        errno = EINVAL;
        return (ssize_t)-1;
    }

    capacity = *n;
    if (!*lineptr || capacity < 2u) {
        capacity = capacity < 128u ? 128u : capacity;
        replacement = *lineptr ? (char*)realloc(*lineptr, capacity)
                               : (char*)malloc(capacity);
        if (!replacement) {
            _rin_stdio_mark_stream_error(stream);
            errno = ENOMEM;
            return (ssize_t)-1;
        }
        *lineptr = replacement;
        *n = capacity;
    }

    flockfile(stream);
    for (;;) {
        int c = _rin_fgetc_unlocked(stream);
        if (c == EOF) {
            if (stream->error) {
                (*lineptr)[length] = '\0';
                funlockfile(stream);
                return (ssize_t)-1;
            }
            if (length == 0u) {
                funlockfile(stream);
                return (ssize_t)-1;
            }
            break;
        }
        /* A record may be exactly SSIZE_MAX bytes (its delimiter included).
         * The byte after that is consumed but refused, and the partial line
         * keeps its terminator inside the buffer grown for it. */
        if (length >= (size_t)SSIZE_MAX) {
            /* GCC's array-bounds analysis cannot bound the grown buffer here
             * (its size is only known as [0, PTRDIFF_MAX]); the store is in
             * range because the growth rule keeps length + 1 <= capacity. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
            (*lineptr)[length] = '\0';
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
            stream->error = 1;
            errno = EOVERFLOW;
            funlockfile(stream);
            return (ssize_t)-1;
        }
        if (length + 1u >= capacity) {
            size_t next_capacity = capacity <= ((size_t)-1 / 2u)
                ? capacity * 2u
                : (size_t)-1;
            if (next_capacity <= capacity || next_capacity < length + 2u) {
                (*lineptr)[length] = '\0';
                stream->error = 1;
                errno = ENOMEM;
                funlockfile(stream);
                return (ssize_t)-1;
            }
            replacement = (char*)realloc(*lineptr, next_capacity);
            if (!replacement) {
                (*lineptr)[length] = '\0';
                stream->error = 1;
                errno = ENOMEM;
                funlockfile(stream);
                return (ssize_t)-1;
            }
            *lineptr = replacement;
            *n = capacity = next_capacity;
        }
        (*lineptr)[length++] = (char)c;
        if (c == delimiter)
            break;
    }
    (*lineptr)[length] = '\0';
    funlockfile(stream);
    return (ssize_t)length;
}

_RIN_STDIO_API ssize_t getline(char** lineptr, size_t* n, FILE* stream) {
    return _rin_stdio_getdelim(lineptr, n, '\n', stream);
}

/* The delimiter is an int so every unsigned-byte value remains representable. */
_RIN_STDIO_API ssize_t getdelim(char** lineptr, size_t* n, int delimiter,
                                FILE* stream) {
    return _rin_stdio_getdelim(lineptr, n, delimiter, stream);
}

/* ungetc - C17 guarantees one byte; this bounded owner accepts 4 KiB. */
static inline int _rin_ungetc_unlocked(int c, FILE* stream) {
    int idx;
    if (c == EOF || !stream) return EOF;
    if ((stream->mode & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        return EOF;
    }
    idx = _rin_stdio_stream_index(stream);
    if (idx < 0 || !_rin_stdio_claim_byte_orientation(stream) ||
        !_rin_stdio_ungetc_push(stream, (unsigned char)c)) return EOF;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_READ);
    stream->eof = 0;
    return (int)(unsigned char)c;
}

_RIN_STDIO_API int ungetc(int c, FILE* stream) {
    int result;
    if (!stream) return EOF;
    flockfile(stream);
    result = _rin_ungetc_unlocked(c, stream);
    funlockfile(stream);
    return result;
}

/* ═══════════════════════════════════════════════════════════════
 * ファイル操作
 * ═══════════════════════════════════════════════════════════════*/

static inline int _rin_stdio_parse_mode(const char* mode, unsigned int* flags) {
    int update = 0;
    int binary = 0;
    int exclusive = 0;
    size_t index;
    if (!mode || !mode[0] || !flags) {
        errno = EINVAL;
        return -1;
    }
    for (index = 1u; mode[index]; ++index) {
        if (mode[index] == '+') {
            if (update) {
                errno = EINVAL;
                return -1;
            }
            update = 1;
        } else if (mode[index] == 'b') {
            if (binary) {
                errno = EINVAL;
                return -1;
            }
            binary = 1;
        } else if (mode[index] == 'x') {
            if (exclusive) {
                errno = EINVAL;
                return -1;
            }
            exclusive = 1;
        } else {
            errno = EINVAL;
            return -1;
        }
    }
    if (mode[0] == 'r') {
        *flags = update ? O_RDWR : O_RDONLY;
    } else if (mode[0] == 'w') {
        *flags = (update ? O_RDWR : O_WRONLY) | O_CREATE | O_TRUNC;
    } else if (mode[0] == 'a') {
        *flags = (update ? O_RDWR : O_WRONLY) | O_APPEND | O_CREATE;
    } else {
        errno = EINVAL;
        return -1;
    }
    if (exclusive) {
        if (mode[0] != 'w') {
            errno = EINVAL;
            return -1;
        }
        *flags |= O_EXCL;
    }
    return 0;
}

_RIN_STDIO_API FILE* fopen(const char* path, const char* mode) {
    unsigned int flags = 0;

    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    if (_rin_stdio_parse_mode(mode, &flags) != 0) return NULL;

    intptr_t raw_fd = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL3(SYS_OPEN, (uintptr_t)path,
                            (uintptr_t)flags, (uintptr_t)0666u));
    int fd;
    if (_rin_stdio_fd_from_result(raw_fd, &fd) != 0) {
        if (raw_fd >= 0)
            (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)raw_fd);
        return NULL;
    }

    FILE* stream = _rin_stdio_stream_allocate(fd, flags, 0, 1);
    if (!stream) {
        int saved_errno = errno;
        (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)fd);
        errno = saved_errno;
    }
    /* Pure-append ("a") starts at end-of-file (glibc parity;
     * pipes ignore ESPIPE inside the helper). Update-append ("a+")
     * starts at 0 like glibc; its writes still append per call. A
     * genuine seek failure only marks the stream: fopen still
     * succeeds. */
    if (stream && (flags & O_APPEND) != 0u &&
        (flags & O_ACCMODE) != O_RDWR)
        (void)_rin_stdio_seek_backend_to_end(stream);
    return stream;
}

static inline int _rin_fclose_unlocked(FILE* stream) {
    intptr_t ret;
    int stream_index;
    int flush_failed;
#if defined(RIN_USERSPACE)
    int memstream_handled = 0;
    int cookie_handled = 0;
#endif
    unsigned char* previous_buffer;
    int previous_owned;
    if (!stream) {
        errno = EINVAL;
        return EOF;
    }

    stream_index = _rin_stdio_stream_index(stream);
    if (stream_index < 0) {
        errno = EINVAL;
        return EOF;
    }
    flush_failed = _rin_stdio_flush_output_buffer(stream) != 0;

#if defined(RIN_USERSPACE)
    ret = rin_stdio_memstream_close(stream, &memstream_handled);
    if (!memstream_handled) {
        ret = rin_stdio_cookie_close(stream, &cookie_handled);
    }
    if (!memstream_handled && !cookie_handled)
#endif
    {
        ret = _rin_stdio_syscall_result(
            _RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)stream->fd));
    }
    if (ret != 0) {
        if (ret > 0) errno = EIO;
        stream->error = 1;
    }
    _rin_stdio_ungetc_clear(stream);
    _rin_stdio_wide_pushback_clear(stream);
    _rin_stdio_wide_decode_state_set(stream, 0u, 0u);
    previous_buffer = stream->buf;
    previous_owned = stream->buf_owned;
    stream->buf = NULL;
    stream->buf_size = 0u;
    stream->buf_pos = 0u;
    stream->buf_end = 0u;
    stream->buf_mode = _IONBF;
    stream->buf_owned = 0;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_NONE);
    if (previous_owned && previous_buffer) free(previous_buffer);

    return (ret != 0 || flush_failed) ? EOF : 0;
}

_RIN_STDIO_API int fclose(FILE* stream) {
    int result;
    int stream_index;
    if (!stream) {
        errno = EINVAL;
        return EOF;
    }
    stream_index = _rin_stdio_stream_index(stream);
    if (stream_index < 0) {
        errno = EINVAL;
        return EOF;
    }
    flockfile(stream);
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) {
        funlockfile(stream);
        errno = EBUSY;
        return EOF;
    }
#endif
    if (!_rin_stdio_stream_lock_close_begin(stream)) {
        funlockfile(stream);
        errno = EBADF;
        return EOF;
    }
    result = _rin_fclose_unlocked(stream);
    funlockfile(stream);
    _rin_stdio_stream_lock_reset_closed(stream);
    return result;
}

static inline void _rin_freopen_discard_stream(FILE* stream) {
    unsigned char* previous_buffer = stream->buf;
    int previous_owned = stream->buf_owned;

    _rin_stdio_lock_table_enter();
    (void)_rin_stdio_stream_generation_advance_locked(
        _rin_stdio_stream_owner(stream));
    _rin_stdio_lock_table_leave();
    stream->fd = -1;
    stream->eof = 0;
    stream->error = 1;
    stream->mode = 0;
    stream->buf = NULL;
    stream->buf_size = 0u;
    stream->buf_pos = 0u;
    stream->buf_end = 0u;
    stream->buf_mode = _IONBF;
    stream->orientation = 0;
    (void)_rin_stdio_stream_lock_close_begin(stream);
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_NONE);
    _rin_stdio_wide_pushback_clear(stream);
    _rin_stdio_wide_decode_state_set(stream, 0u, 0u);
    stream->buf_owned = 0;
    _rin_stdio_ungetc_clear(stream);
    if (previous_owned && previous_buffer) free(previous_buffer);
}

static inline FILE* _rin_freopen_unlocked(const char* path, const char* mode, FILE* stream) {
    unsigned int flags;
    intptr_t new_fd;
    int stream_index;
#if defined(RIN_USERSPACE)
    int memstream_handled = 0;
    int cookie_handled = 0;
#endif
    unsigned char* previous_buffer;
    int previous_owned;
    if (!stream || !path) {
        errno = EINVAL;
        return NULL;
    }
    /* Validate the mode before any side effect: an invalid mode leaves the
     * stream open and unchanged, as glibc does. */
    if (_rin_stdio_parse_mode(mode, &flags) != 0) return NULL;
    stream_index = _rin_stdio_stream_index(stream);
    if (stream_index < 0) {
        errno = EINVAL;
        return NULL;
    }
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) {
        errno = EBUSY;
        return NULL;
    }
#endif
    /* POSIX requires freopen() to attempt a flush, but to ignore a flush
     * failure and continue closing/reopening the stream. */
    (void)_rin_stdio_flush_output_buffer(stream);
#if defined(RIN_USERSPACE)
    /* Detach memory-stream ownership after publishing its final buffer/size.
     * This also releases fmemopen-owned storage before any later error path. */
    (void)rin_stdio_memstream_close(stream, &memstream_handled);
    if (!memstream_handled)
        (void)rin_stdio_cookie_close(stream, &cookie_handled);
#endif
    /* POSIX freopen() closes the old descriptor before opening the new path.
     * This also lets the replacement reuse its descriptor-table slot. */
#if defined(RIN_USERSPACE)
    if (!memstream_handled && !cookie_handled)
#endif
    (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)stream->fd);
    stream->fd = -1;
    new_fd = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL3(
        SYS_OPEN, (uintptr_t)path, (uintptr_t)flags, (uintptr_t)0666u));
    if (new_fd < 0) {
        int saved_errno = errno;
        _rin_freopen_discard_stream(stream);
        errno = saved_errno;
        return NULL;
    }
    if ((uintptr_t)new_fd > (uintptr_t)INT_MAX) {
        int saved_errno = EOVERFLOW;
        (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)new_fd);
        _rin_freopen_discard_stream(stream);
        errno = saved_errno;
        return NULL;
    }
    _rin_stdio_lock_table_enter();
    {
        int generation_advanced =
            _rin_stdio_stream_generation_advance_locked(
                _rin_stdio_stream_owner(stream));
        _rin_stdio_lock_table_leave();
        if (!generation_advanced) {
            (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)new_fd);
            _rin_freopen_discard_stream(stream);
            errno = EOVERFLOW;
            return NULL;
        }
    }
    previous_buffer = stream->buf;
    previous_owned = stream->buf_owned;
    stream->fd = (int)new_fd;
    stream->eof = 0;
    stream->error = 0;
    stream->mode = (int)flags;
    stream->buf = NULL;
    stream->buf_size = 0u;
    stream->buf_pos = 0u;
    stream->buf_end = 0u;
    stream->buf_mode = _IONBF;
    stream->orientation = 0;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_NONE);
    _rin_stdio_wide_pushback_clear(stream);
    _rin_stdio_wide_decode_state_set(stream, 0u, 0u);
    stream->buf_owned = 0;
    _rin_stdio_ungetc_clear(stream);
    if (previous_owned && previous_buffer) free(previous_buffer);
    {
        int standard_index = _rin_stdio_standard_stream_index(stream);
        if (standard_index >= 0)
            _rin_stdio_standard_buffer_pending[standard_index] = 0u;
    }
    _rin_stdio_install_default_buffer(
        stream, _rin_stdio_default_buffer_mode(stream));
    /* Pure-append ("a") starts at end-of-file (see fopen). */
    if ((stream->mode & O_APPEND) != 0u &&
        (stream->mode & O_ACCMODE) != O_RDWR)
        (void)_rin_stdio_seek_backend_to_end(stream);
    return stream;
}

_RIN_STDIO_API FILE* freopen(const char* path, const char* mode, FILE* stream) {
    FILE* result;
    if (!stream) {
        errno = EINVAL;
        return NULL;
    }
    flockfile(stream);
    result = _rin_freopen_unlocked(path, mode, stream);
    funlockfile(stream);
    _rin_stdio_stream_lock_reset_closed(stream);
    return result;
}

/* fdopen - open file stream from file descriptor */
_RIN_STDIO_API FILE* fdopen(int fd, const char* mode) {
    unsigned int flags = 0;
    intptr_t descriptor_flags;
    int descriptor_mode;
    if (fd < 0) {
        errno = EBADF;
        return NULL;
    }
    if (!mode || !mode[0]) {
        errno = EINVAL;
        return NULL;
    }
    if (_rin_stdio_parse_mode(mode, &flags) != 0) return NULL;
    flags &= ~(O_CREATE | O_TRUNC);
    descriptor_flags = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL3(
        SYS_FCNTL, (uintptr_t)fd, (uintptr_t)F_GETFL, (uintptr_t)0u));
    if (descriptor_flags < 0) return NULL;
    if ((uintptr_t)descriptor_flags > (uintptr_t)INT_MAX) {
        errno = EOVERFLOW;
        return NULL;
    }
    descriptor_mode = (int)descriptor_flags & O_ACCMODE;
    if (descriptor_mode != O_RDWR && descriptor_mode != (int)(flags & O_ACCMODE)) {
        errno = EINVAL;
        return NULL;
    }
    if ((flags & O_APPEND) != 0u && ((unsigned int)descriptor_flags & O_APPEND) == 0u) {
        intptr_t set_flags_result = _rin_stdio_syscall_result(
            _RIN_STDIO_SYSCALL3(
                SYS_FCNTL, (uintptr_t)fd, (uintptr_t)F_SETFL,
                (uintptr_t)((unsigned int)descriptor_flags | O_APPEND)));
        if (set_flags_result != 0) {
            if (set_flags_result > 0) errno = EIO;
            return NULL;
        }
    }

    /* Pure-append ("a") starts at end-of-file (see fopen). */
    FILE* stream = _rin_stdio_stream_allocate(fd, flags, 0, 1);
    if (stream && (flags & O_APPEND) != 0u &&
        (flags & O_ACCMODE) != O_RDWR)
        (void)_rin_stdio_seek_backend_to_end(stream);
    return stream;
}

_RIN_STDIO_API int fseek(FILE* stream, long offset, int whence);

static inline int _rin_setvbuf_unlocked(FILE* stream, char* buf, int mode, size_t size) {
    size_t unread_input;
    int standard_index;
    unsigned char* replacement;
    int replacement_owned = 0;
    if (!stream || (mode != _IOFBF && mode != _IOLBF && mode != _IONBF)) {
        errno = EINVAL;
        return -1;
    }
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return -1;
#endif
    if (mode != _IONBF && size == 0u) {
        if (buf) {
            errno = EINVAL;
            return -1;
        }
        /* A zero size with no caller buffer requests the implementation's
         * default buffer, as in the hosted libc contract. */
        size = BUFSIZ;
    }
    if (mode != _IONBF && size > _RIN_STDIO_BUFFER_POSITION_MASK) {
        errno = EOVERFLOW;
        return -1;
    }
    unread_input = _rin_stdio_input_buffer_unread(stream);
    if (unread_input == (size_t)-1) return -1;
    if (unread_input != 0u) {
        /* Reconfiguration must first return prefetched bytes to the
         * descriptor position; otherwise it would silently discard input. */
        if (fseek(stream, 0L, SEEK_CUR) != 0) return -1;
    }
    replacement = (unsigned char*)buf;
    if (mode != _IONBF && !replacement) {
        replacement = (unsigned char*)malloc(size);
        if (!replacement) {
            errno = ENOMEM;
            return -1;
        }
        replacement_owned = 1;
    }
    if (_rin_stdio_flush_output_buffer(stream) != 0) {
        if (replacement_owned) free(replacement);
        return -1;
    }
    if (mode == _IONBF) {
        _rin_stdio_replace_buffer(stream, NULL, 0u, _IONBF, 0);
        standard_index = _rin_stdio_standard_stream_index(stream);
        if (standard_index >= 0)
            _rin_stdio_standard_buffer_pending[standard_index] = 0u;
        return 0;
    }
    _rin_stdio_replace_buffer(stream, replacement, size, mode,
                              replacement_owned);
    standard_index = _rin_stdio_standard_stream_index(stream);
    if (standard_index >= 0)
        _rin_stdio_standard_buffer_pending[standard_index] = 0u;
    return 0;
}

_RIN_STDIO_API int setvbuf(FILE* stream, char* buf, int mode, size_t size) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
    result = _rin_setvbuf_unlocked(stream, buf, mode, size);
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API void setbuf(FILE* stream, char* buf) {
    if (!stream) {
        errno = EINVAL;
        return;
    }
    if (buf) {
        (void)setvbuf(stream, buf, _IOFBF, BUFSIZ);
    } else {
        (void)setvbuf(stream, NULL, _IONBF, 0u);
    }
}

static inline size_t _rin_fread_unlocked(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    size_t total;
    size_t prefix = 0;
    intptr_t n;
    int buffered_input;
    int stream_index;
    unsigned char* output = (unsigned char*)ptr;
    if (!stream || (!ptr && size != 0 && nmemb != 0)) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return 0;
    }
    if (size == 0 || nmemb == 0) return 0;
    if (!_rin_stdio_stream_is_readable(stream)) return 0;
    if (!_rin_stdio_claim_byte_orientation(stream)) return 0;
    if (nmemb > (size_t)-1 / size) {
        errno = EOVERFLOW;
        stream->error = 1;
        return 0;
    }
    total = size * nmemb;
    _rin_stdio_initialize_standard_buffer(stream);
    stream_index = _rin_stdio_stream_index(stream);
    if (_rin_stdio_flush_output_buffer(stream) != 0) return 0;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_READ);
    buffered_input = _rin_stdio_input_buffer_enabled(stream);
    if (buffered_input && !_rin_stdio_input_buffer_valid(stream)) return 0;
    while (stream_index >= 0 && prefix < total &&
           _rin_stdio_ungetc_pop(stream, output + prefix)) {
        stream->eof = 0;
        ++prefix;
    }
    if (prefix == total) return nmemb;
    do {
        n = _rin_stdio_read_block(stream, output + prefix, total - prefix);
        if (n < 0) { stream->error = 1; return prefix / size; }
        if ((uintptr_t)n > (uintptr_t)(total - prefix)) {
            errno = EIO;
            stream->error = 1;
            return prefix / size;
        }
        if (n == 0) {
            stream->eof = 1;
            break;
        }
        prefix += (size_t)(uintptr_t)n;
    } while (prefix < total);
    return prefix / size;
}

_RIN_STDIO_API size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    size_t result;
    if (!stream) {
        errno = EINVAL;
        return 0u;
    }
    flockfile(stream);
    result = _rin_fread_unlocked(ptr, size, nmemb, stream);
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API size_t fread_unlocked(void* ptr, size_t size, size_t nmemb,
                                     FILE* stream) {
    return _rin_fread_unlocked(ptr, size, nmemb, stream);
}

static inline size_t _rin_fwrite_unlocked(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    size_t total;
    size_t copied;
    intptr_t n;
    if (!stream || (!ptr && size != 0 && nmemb != 0)) {
        errno = EINVAL;
        if (stream) stream->error = 1;
        return 0;
    }
    if (size == 0 || nmemb == 0) return 0;
    if (!_rin_stdio_claim_byte_orientation(stream)) return 0;
    if (nmemb > (size_t)-1 / size) {
        errno = EOVERFLOW;
        stream->error = 1;
        return 0;
    }
    total = size * nmemb;
    _rin_stdio_initialize_standard_buffer(stream);
    if (_rin_stdio_sync_input_before_write(stream) != 0) {
        stream->error = 1;
        return 0;
    }
    if (_rin_stdio_output_buffer_enabled(stream)) {
        copied = _rin_stdio_write_buffered(stream, (const char*)ptr, total,
                                           NULL);
        return copied / size;
    }
    copied = 0u;
    while (copied < total) {
        size_t remaining = total - copied;
        n = _rin_stdio_write_backend(
            stream, (const unsigned char*)ptr + copied, remaining);
        if (n < 0) {
            stream->error = 1;
            return copied / size;
        }
        if (n == 0 || (uintptr_t)n > (uintptr_t)remaining) {
            errno = EIO;
            stream->error = 1;
            return copied / size;
        }
        copied += (size_t)(uintptr_t)n;
    }
    return nmemb;
}

_RIN_STDIO_API size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    size_t result;
    if (!stream) {
        errno = EINVAL;
        return 0u;
    }
    flockfile(stream);
    result = _rin_fwrite_unlocked(ptr, size, nmemb, stream);
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API size_t fwrite_unlocked(const void* ptr, size_t size,
                                      size_t nmemb, FILE* stream) {
    return _rin_fwrite_unlocked(ptr, size, nmemb, stream);
}

static inline int _rin_fseek_unlocked(FILE* stream, long offset, int whence) {
    intptr_t ret;
    int64_t position = 0;
    size_t unread;
    int stream_index;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    if (_rin_stdio_flush_output_buffer(stream) != 0) return -1;
    unread = _rin_stdio_input_buffer_unread(stream);
    if (unread == (size_t)-1) return -1;
    stream_index = _rin_stdio_stream_index(stream);
    if (whence == SEEK_CUR) {
        if (unread > (size_t)__LONG_MAX__ ||
            offset < (-__LONG_MAX__ - 1L) + (long)unread) {
            errno = EOVERFLOW;
            return -1;
        }
        offset -= (long)unread;
        if (stream_index >= 0) {
            size_t pushback = _rin_stdio_ungetc_count(stream);
            if (pushback > (size_t)__LONG_MAX__ ||
                offset < (-__LONG_MAX__ - 1L) + (long)pushback) {
                errno = EOVERFLOW;
                return -1;
            }
            offset -= (long)pushback;
        }
        if (stream_index >= 0) {
            /* B48: wide pushback shifts SEEK_CUR like narrow bytes. */
            size_t wide_pushback =
                _rin_stdio_wide_pushback_correction(stream);
            if (wide_pushback > (size_t)__LONG_MAX__ ||
                offset < (-__LONG_MAX__ - 1L) + (long)wide_pushback) {
                errno = EOVERFLOW;
                return -1;
            }
            offset -= (long)wide_pushback;
        }
        if (stream_index >= 0) {
            /* B49: bytes of a still-incomplete wide character rewind
             * like buffered input so a resumed read restarts the
             * sequence from the descriptor. */
            size_t partial =
                _rin_stdio_wide_decode_pending_bytes(stream);
            if (partial > (size_t)__LONG_MAX__ ||
                offset < (-__LONG_MAX__ - 1L) + (long)partial) {
                errno = EOVERFLOW;
                return -1;
            }
            offset -= (long)partial;
        }
    }
#if defined(RIN_USERSPACE)
    {
        int cookie_status = rin_stdio_cookie_seek(
            stream, (int64_t)offset, whence, NULL);
        if (cookie_status > 0) {
            ret = 0;
        } else if (cookie_status < 0) {
            ret = -1;
        } else if (rin_stdio_memstream_kind(stream) !=
                   RIN_STDIO_MEMSTREAM_NONE) {
            ret = rin_stdio_memstream_seek(
                stream, (int64_t)offset, whence) == 0 ? 0 : -1;
        } else {
            uint64_t offset_bits = (uint64_t)(int64_t)offset;
            ret = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
                SYS_LSEEK64, (uintptr_t)stream->fd,
                (uintptr_t)(uint32_t)offset_bits,
                (uintptr_t)(uint32_t)(offset_bits >> 32),
                (uintptr_t)whence, (uintptr_t)&position));
            if (ret == 0 && position < 0) {
                errno = EIO;
                ret = -1;
            }
        }
    }
#else
    {
        uint64_t offset_bits = (uint64_t)(int64_t)offset;
        ret = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
            SYS_LSEEK64, (uintptr_t)stream->fd,
            (uintptr_t)(uint32_t)offset_bits,
            (uintptr_t)(uint32_t)(offset_bits >> 32),
            (uintptr_t)whence, (uintptr_t)&position));
        if (ret == 0 && position < 0) {
            errno = EIO;
            ret = -1;
        }
    }
#endif
    if (ret < 0) {
        stream->error = 1;
        return -1;
    }
    if (stream_index >= 0) _rin_stdio_ungetc_clear(stream);
    _rin_stdio_wide_pushback_clear(stream);
    _rin_stdio_wide_decode_state_set(stream, 0u, 0u);
    stream->buf_pos = 0u;
    stream->buf_end = 0u;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_NONE);
    stream->eof = 0;
    return 0;
}

_RIN_STDIO_API int fseek(FILE* stream, long offset, int whence) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
    result = _rin_fseek_unlocked(stream, offset, whence);
    funlockfile(stream);
    return result;
}

static inline long _rin_ftell_unlocked(FILE* stream) {
    long position;
    intptr_t raw_position;
    int64_t wide_position = 0;
    size_t unread;
    int stream_index;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
#if defined(RIN_USERSPACE)
    {
        int cookie_status = rin_stdio_cookie_seek(
            stream, 0, SEEK_CUR, &wide_position);
        if (cookie_status > 0) {
            if (wide_position > (int64_t)LONG_MAX) {
                errno = EOVERFLOW;
                return -1;
            }
            position = (long)wide_position;
        } else if (cookie_status < 0) {
            return -1;
        } else if (rin_stdio_memstream_kind(stream) !=
                   RIN_STDIO_MEMSTREAM_NONE) {
            int64_t memory_position;
            if (rin_stdio_memstream_tell(stream, &memory_position) != 0)
                return -1;
            if (memory_position < 0 || memory_position > (int64_t)LONG_MAX) {
                errno = EOVERFLOW;
                return -1;
            }
            position = (long)memory_position;
        } else {
        raw_position = _rin_stdio_syscall_result(
            _RIN_STDIO_SYSCALL5(SYS_LSEEK64, (uintptr_t)stream->fd,
                                0u, 0u, (uintptr_t)SEEK_CUR,
                                (uintptr_t)&wide_position));
        if (raw_position < 0) return -1;
        if (raw_position != 0 || wide_position < 0) {
            errno = EIO;
            return -1;
        }
        if ((uint64_t)wide_position > (uint64_t)LONG_MAX) {
            errno = EOVERFLOW;
            return -1;
        }
        position = (long)wide_position;
        }
    }
#else
    {
        raw_position = _rin_stdio_syscall_result(
            _RIN_STDIO_SYSCALL5(SYS_LSEEK64, (uintptr_t)stream->fd,
                                0u, 0u, (uintptr_t)SEEK_CUR,
                                (uintptr_t)&wide_position));
        if (raw_position < 0) return -1;
        if (raw_position != 0 || wide_position < 0) {
            errno = EIO;
            return -1;
        }
        if ((uint64_t)wide_position > (uint64_t)LONG_MAX) {
            errno = EOVERFLOW;
            return -1;
        }
        position = (long)wide_position;
    }
#endif
    if (_rin_stdio_output_buffer_enabled(stream) &&
        _rin_stdio_get_io_direction(stream) ==
            _RIN_STDIO_IO_DIRECTION_WRITE) {
        if (stream->buf_pos > (size_t)__LONG_MAX__ ||
            position > __LONG_MAX__ - (long)stream->buf_pos) {
            errno = EOVERFLOW;
            return -1;
        }
        position += (long)stream->buf_pos;
    }
    unread = _rin_stdio_input_buffer_unread(stream);
    if (unread == (size_t)-1) return -1;
    if (unread != 0u) {
        if (unread > (size_t)__LONG_MAX__ || position < (long)unread) {
            errno = EIO;
            stream->error = 1;
            return -1;
        }
        position -= (long)unread;
    }
    stream_index = _rin_stdio_stream_index(stream);
    if (stream_index >= 0) {
        size_t pushback = _rin_stdio_ungetc_count(stream);
        if (pushback > (size_t)__LONG_MAX__) {
            errno = EIO;
            stream->error = 1;
            return -1;
        }
        if ((long)pushback <= position) position -= (long)pushback;
    }
    if (stream_index >= 0) {
        /* B48: pushed-back wide scalars shift ftell by their encoded
         * width (scalar count on wide memstreams), clamped like the
         * narrow correction when pushback exceeds the position. */
        size_t wide_pushback =
            _rin_stdio_wide_pushback_correction(stream);
        if (wide_pushback > (size_t)__LONG_MAX__) {
            errno = EIO;
            stream->error = 1;
            return -1;
        }
        if ((long)wide_pushback <= position)
            position -= (long)wide_pushback;
    }
    if (stream_index >= 0) {
        /* B49: same correction for a still-incomplete wide character. */
        size_t partial =
            _rin_stdio_wide_decode_pending_bytes(stream);
        if (partial > (size_t)__LONG_MAX__) {
            errno = EIO;
            stream->error = 1;
            return -1;
        }
        if ((long)partial <= position) position -= (long)partial;
    }
    return position;
}

_RIN_STDIO_API long ftell(FILE* stream) {
    long result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
    result = _rin_ftell_unlocked(stream);
    funlockfile(stream);
    return result;
}

/* POSIX large-file spellings used by libc++'s fstream implementation.  RinOS
 * exposes long/off_t with the same width on the x86_64 target, so preserve the
 * existing checked buffering and syscall path instead of introducing a second
 * seek implementation. */
_RIN_STDIO_API int fseeko(FILE* stream, off_t offset, int whence) {
    if (offset > (off_t)__LONG_MAX__ || offset < (off_t)(-__LONG_MAX__ - 1L)) {
        errno = EOVERFLOW;
        return -1;
    }
    return fseek(stream, (long)offset, whence);
}

_RIN_STDIO_API off_t ftello(FILE* stream) {
    long result = ftell(stream);
    if (result < 0) return (off_t)-1;
    return (off_t)result;
}

static inline int _rin_fseeko64_unlocked(FILE* stream, off64_t offset,
                                         int whence) {
    int64_t adjusted = (int64_t)offset;
    int64_t position = 0;
    intptr_t status;
    size_t unread;
    int stream_index;

    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    if (_rin_stdio_flush_output_buffer(stream) != 0) return -1;
    unread = _rin_stdio_input_buffer_unread(stream);
    if (unread == (size_t)-1) return -1;
    stream_index = _rin_stdio_stream_index(stream);
    if (whence == SEEK_CUR) {
        if (unread > (size_t)INT64_MAX ||
            adjusted < INT64_MIN + (int64_t)unread) {
            errno = EOVERFLOW;
            return -1;
        }
        adjusted -= (int64_t)unread;
        if (stream_index >= 0) {
            size_t pushback = _rin_stdio_ungetc_count(stream);
            if (pushback > (size_t)INT64_MAX ||
                adjusted < INT64_MIN + (int64_t)pushback) {
                errno = EOVERFLOW;
                return -1;
            }
            adjusted -= (int64_t)pushback;
        }
        if (stream_index >= 0) {
            /* B48: wide pushback shifts SEEK_CUR like narrow bytes. */
            size_t wide_pushback =
                _rin_stdio_wide_pushback_correction(stream);
            if (wide_pushback > (size_t)INT64_MAX ||
                adjusted < INT64_MIN + (int64_t)wide_pushback) {
                errno = EOVERFLOW;
                return -1;
            }
            adjusted -= (int64_t)wide_pushback;
        }
        if (stream_index >= 0) {
            /* B49: bytes of a still-incomplete wide character rewind
             * like buffered input so a resumed read restarts the
             * sequence from the descriptor. */
            size_t partial =
                _rin_stdio_wide_decode_pending_bytes(stream);
            if (partial > (size_t)INT64_MAX ||
                adjusted < INT64_MIN + (int64_t)partial) {
                errno = EOVERFLOW;
                return -1;
            }
            adjusted -= (int64_t)partial;
        }
    }
#if defined(RIN_USERSPACE)
    {
        int cookie_status = rin_stdio_cookie_seek(
            stream, (int64_t)adjusted, whence, NULL);
        if (cookie_status > 0) {
            status = 0;
        } else if (cookie_status < 0) {
            status = -1;
        } else if (rin_stdio_memstream_kind(stream) !=
                   RIN_STDIO_MEMSTREAM_NONE) {
            status = rin_stdio_memstream_seek(stream, adjusted, whence) == 0
                ? 0 : -1;
        } else {
            status = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
                SYS_LSEEK64, (uintptr_t)stream->fd,
                (uintptr_t)(uint32_t)(uint64_t)adjusted,
                (uintptr_t)(uint32_t)((uint64_t)adjusted >> 32),
                (uintptr_t)whence, (uintptr_t)&position));
        }
    }
#else
    {
        status = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
            SYS_LSEEK64, (uintptr_t)stream->fd,
            (uintptr_t)(uint32_t)(uint64_t)adjusted,
            (uintptr_t)(uint32_t)((uint64_t)adjusted >> 32),
            (uintptr_t)whence, (uintptr_t)&position));
    }
#endif
    if (status < 0) {
        stream->error = 1;
        return -1;
    }
    if (status != 0) {
        errno = EIO;
        stream->error = 1;
        return -1;
    }
    if (stream_index >= 0) _rin_stdio_ungetc_clear(stream);
    _rin_stdio_wide_pushback_clear(stream);
    _rin_stdio_wide_decode_state_set(stream, 0u, 0u);
    stream->buf_pos = 0u;
    stream->buf_end = 0u;
    _rin_stdio_set_io_direction(stream, _RIN_STDIO_IO_DIRECTION_NONE);
    stream->eof = 0;
    return 0;
}

_RIN_STDIO_API int fseeko64(FILE* stream, off64_t offset, int whence) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
    result = _rin_fseeko64_unlocked(stream, offset, whence);
    funlockfile(stream);
    return result;
}

static inline off64_t _rin_ftello64_unlocked(FILE* stream) {
    int64_t position = 0;
    intptr_t status;
    size_t unread;
    int stream_index;

    if (!stream) {
        errno = EINVAL;
        return (off64_t)-1;
    }
#if defined(RIN_USERSPACE)
    {
        int cookie_status = rin_stdio_cookie_seek(
            stream, 0, SEEK_CUR, &position);
        if (cookie_status < 0) return (off64_t)-1;
        if (cookie_status == 0 &&
            rin_stdio_memstream_kind(stream) != RIN_STDIO_MEMSTREAM_NONE) {
            if (rin_stdio_memstream_tell(stream, &position) != 0)
                return (off64_t)-1;
        } else if (cookie_status == 0) {
            status = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
                SYS_LSEEK64, (uintptr_t)stream->fd, 0u, 0u,
                (uintptr_t)SEEK_CUR, (uintptr_t)&position));
            if (status < 0) return (off64_t)-1;
            if (status != 0 || position < 0) {
                errno = EIO;
                return (off64_t)-1;
            }
        }
    }
#else
    {
        status = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL5(
            SYS_LSEEK64, (uintptr_t)stream->fd, 0u, 0u,
            (uintptr_t)SEEK_CUR, (uintptr_t)&position));
        if (status < 0) return (off64_t)-1;
        if (status != 0 || position < 0) {
            errno = EIO;
            return (off64_t)-1;
        }
    }
#endif
    if (_rin_stdio_output_buffer_enabled(stream) &&
        _rin_stdio_get_io_direction(stream) ==
            _RIN_STDIO_IO_DIRECTION_WRITE) {
        if (stream->buf_pos > (size_t)INT64_MAX ||
            position > INT64_MAX - (int64_t)stream->buf_pos) {
            errno = EOVERFLOW;
            return (off64_t)-1;
        }
        position += (int64_t)stream->buf_pos;
    }
    unread = _rin_stdio_input_buffer_unread(stream);
    if (unread == (size_t)-1) return (off64_t)-1;
    if (unread != 0u) {
        if (unread > (size_t)INT64_MAX || position < (int64_t)unread) {
            errno = EIO;
            stream->error = 1;
            return (off64_t)-1;
        }
        position -= (int64_t)unread;
    }
    stream_index = _rin_stdio_stream_index(stream);
    if (stream_index >= 0) {
        size_t pushback = _rin_stdio_ungetc_count(stream);
        if (pushback > (size_t)INT64_MAX) {
            errno = EIO;
            stream->error = 1;
            return (off64_t)-1;
        }
        if ((int64_t)pushback <= position) position -= (int64_t)pushback;
    }
    if (stream_index >= 0) {
        /* B48: pushed-back wide scalars shift ftell by their encoded
         * width (scalar count on wide memstreams), clamped like the
         * narrow correction when pushback exceeds the position. */
        size_t wide_pushback =
            _rin_stdio_wide_pushback_correction(stream);
        if (wide_pushback > (size_t)INT64_MAX) {
            errno = EIO;
            stream->error = 1;
            return (off64_t)-1;
        }
        if ((int64_t)wide_pushback <= position)
            position -= (int64_t)wide_pushback;
    }
    if (stream_index >= 0) {
        /* B49: same correction for a still-incomplete wide character. */
        size_t partial =
            _rin_stdio_wide_decode_pending_bytes(stream);
        if (partial > (size_t)INT64_MAX) {
            errno = EIO;
            stream->error = 1;
            return (off64_t)-1;
        }
        if ((int64_t)partial <= position) position -= (int64_t)partial;
    }
    return (off64_t)position;
}

_RIN_STDIO_API off64_t ftello64(FILE* stream) {
    off64_t result;
    if (!stream) {
        errno = EINVAL;
        return (off64_t)-1;
    }
    flockfile(stream);
    result = _rin_ftello64_unlocked(stream);
    funlockfile(stream);
    return result;
}

static inline void _rin_rewind_unlocked(FILE* stream) {
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return;
#endif
    fseek(stream, 0, SEEK_SET);
    stream->eof = 0;
    stream->error = 0;
}

_RIN_STDIO_API void rewind(FILE* stream) {
    if (!stream) return;
    flockfile(stream);
    _rin_rewind_unlocked(stream);
    funlockfile(stream);
}

static inline int _rin_fgetpos_unlocked(FILE* stream, fpos_t* pos) {
#if defined(__RIN_FILE_OFFSET_BITS64)
    off64_t p = ftello64(stream);
#else
    long p = ftell(stream);
#endif
    if (p < 0) return -1;
    *pos = (fpos_t)p;
    return 0;
}

_RIN_STDIO_API int fgetpos(FILE* stream, fpos_t* pos) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
    result = _rin_fgetpos_unlocked(stream, pos);
    funlockfile(stream);
    return result;
}

static inline int _rin_fsetpos_unlocked(FILE* stream, const fpos_t* pos) {
#if defined(__RIN_FILE_OFFSET_BITS64)
    return _rin_fseeko64_unlocked(stream, (off64_t)*pos, SEEK_SET);
#else
    return fseek(stream, (long)*pos, SEEK_SET);
#endif
}

_RIN_STDIO_API int fsetpos(FILE* stream, const fpos_t* pos) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
    result = _rin_fsetpos_unlocked(stream, pos);
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API int feof(FILE* stream) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return 0;
    }
    flockfile(stream);
    result = stream->eof;
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API int feof_unlocked(FILE* stream) {
    if (!stream) {
        errno = EINVAL;
        return 0;
    }
    return stream->eof;
}

_RIN_STDIO_API int ferror(FILE* stream) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return 0;
    }
    flockfile(stream);
    result = stream->error;
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API int ferror_unlocked(FILE* stream) {
    if (!stream) {
        errno = EINVAL;
        return 0;
    }
    return stream->error;
}

_RIN_STDIO_API void clearerr(FILE* stream) {
    if (!stream) return;
    flockfile(stream);
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) {
        funlockfile(stream);
        return;
    }
#endif
    stream->eof = 0;
    stream->error = 0;
    funlockfile(stream);
}

_RIN_STDIO_API void clearerr_unlocked(FILE* stream) {
    if (!stream) return;
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return;
#endif
    stream->eof = 0;
    stream->error = 0;
}

static inline int _rin_stdio_flush_output_only_unlocked(FILE* stream) {
#if defined(RIN_USERSPACE)
    if (rin_stdio_cookie_active(stream)) return EOF;
#endif
    if (_rin_stdio_flush_output_buffer(stream) != 0) return EOF;
#if defined(RIN_USERSPACE)
    if (rin_stdio_memstream_flush(stream) < 0) return EOF;
#endif
    return 0;
}

static inline int _rin_fflush_all(void);

static inline int _rin_fflush_unlocked(FILE* stream) {
    if (stream) {
        int stream_index;
        if (_rin_stdio_flush_output_only_unlocked(stream) != 0) return EOF;
        stream_index = _rin_stdio_stream_index(stream);
        {
            size_t unread = _rin_stdio_input_buffer_unread(stream);
            if (unread == (size_t)-1) return EOF;
            if (unread != 0u ||
                (stream_index >= 0 &&
                 _rin_stdio_ungetc_count(stream) != 0u))
                return _rin_fseek_unlocked(stream, 0L, SEEK_CUR) == 0
                    ? 0 : EOF;
        }
        return 0;
    }
    return _rin_fflush_all();
}

static inline int _rin_fflush_all(void) {
    _RinStdioStreamSnapshot* streams = NULL;
    size_t count = 0u;
    int failed = 0;
    int first_errno = 0;
    int saved_errno = errno;

    /* Pool addresses are reused. Snapshot each publication generation, then
     * validate it after taking that stream's lock. Never hold two FILE locks
     * at once, which avoids inversions with callers using flockfile(). */
    if (_rin_stdio_stream_snapshot_capture(&streams, &count) != 0)
        return EOF;

    for (size_t slot = 0u; slot < count; ++slot) {
        FILE* stream = streams[slot].stream;
        int current;
        int flush_result = 0;
        flockfile(stream);
        if (!_rin_stdio_stream_owned_by_current(stream)) continue;
        _rin_stdio_lock_table_enter();
        current = _rin_stdio_stream_snapshot_matches_locked(
            stream, streams[slot].generation);
        _rin_stdio_lock_table_leave();
        if (current && (stream->mode & O_ACCMODE) != O_RDONLY &&
            _rin_stdio_get_io_direction(stream) !=
                _RIN_STDIO_IO_DIRECTION_READ)
            flush_result = _rin_stdio_flush_output_only_unlocked(stream);
        funlockfile(stream);
        if (flush_result != 0) {
            if (!failed) first_errno = errno != 0 ? errno : EIO;
            failed = 1;
        }
    }
    free(streams);
    if (failed) {
        errno = first_errno;
        return EOF;
    }
    errno = saved_errno;
    return 0;
}

_RIN_STDIO_API int fflush(FILE* stream) {
    int result;
    if (stream) {
        flockfile(stream);
        result = _rin_fflush_unlocked(stream);
        funlockfile(stream);
        return result;
    }
    return _rin_fflush_all();
}

_RIN_STDIO_API int fflush_unlocked(FILE* stream) {
    return _rin_fflush_unlocked(stream);
}

_RIN_STDIO_API int fileno(FILE* stream) {
    int result;
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    flockfile(stream);
#if defined(RIN_USERSPACE)
    if (rin_stdio_memstream_kind(stream) != RIN_STDIO_MEMSTREAM_NONE) {
        funlockfile(stream);
        errno = EBADF;
        return -1;
    }
#endif
    result = stream->fd;
    funlockfile(stream);
    return result;
}

_RIN_STDIO_API int fileno_unlocked(FILE* stream) {
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
#if defined(RIN_USERSPACE)
    if (rin_stdio_memstream_kind(stream) != RIN_STDIO_MEMSTREAM_NONE) {
        errno = EBADF;
        return -1;
    }
#endif
    return stream->fd;
}

/* ═══════════════════════════════════════════════════════════════
 * フォーマット出力
 * _STDIO_GLOBAL_IMPL定義時はグローバルシンボルとして出力
 * ═══════════════════════════════════════════════════════════════*/

/* フォーマット関数のリンケージ制御 */
#ifdef _STDIO_GLOBAL_IMPL
  #define _STDIO_PRINTF_FN  /* グローバル（外部リンケージ） */
#else
  #define _STDIO_PRINTF_FN  static inline
#endif

/* フォーマット関数のコンパイル条件:
 * sprintfがマクロ未定義 または _STDIO_GLOBAL_IMPL定義時に有効。
 * カーネルコンポーネント(rin.h/msvcrt.c)ではsprintfがマクロ定義済みのためスキップ。 */
#if !defined(sprintf) || defined(_STDIO_GLOBAL_IMPL)
typedef struct _RinStdioFormatSink {
    char* buffer;
    size_t capacity;
    size_t length;
} _RinStdioFormatSink;

static inline int _rin_stdio_format_emit(_RinStdioFormatSink* sink,
                                         char value) {
    if (!sink || sink->length >= (size_t)INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    if (sink->buffer && sink->capacity > 0u &&
        sink->length < sink->capacity - 1u)
        sink->buffer[sink->length] = value;
    ++sink->length;
    return 0;
}

static inline int _rin_stdio_format_repeat(_RinStdioFormatSink* sink,
                                          char value, size_t count) {
    size_t original_count = count;
    size_t writable = 0u;
    if (!sink || count > (size_t)INT_MAX - sink->length) {
        errno = EOVERFLOW;
        return -1;
    }
    if (sink->buffer && sink->capacity > 0u &&
        sink->length < sink->capacity - 1u) {
        writable = sink->capacity - 1u - sink->length;
        if (writable > count) writable = count;
        for (size_t index = 0u; index < writable; ++index)
            sink->buffer[sink->length + index] = value;
    }
    sink->length += original_count;
    return 0;
}

static inline int _rin_stdio_format_append(_RinStdioFormatSink* sink,
                                           const char* text, size_t length) {
    if (!sink || (!text && length != 0u)) {
        errno = EINVAL;
        return -1;
    }
    if (length > (size_t)INT_MAX - sink->length) {
        errno = EOVERFLOW;
        return -1;
    }
    if (sink->buffer && sink->capacity > 0u &&
        sink->length < sink->capacity - 1u) {
        size_t writable = sink->capacity - 1u - sink->length;
        if (writable > length) writable = length;
        for (size_t index = 0u; index < writable; ++index)
            sink->buffer[sink->length + index] = text[index];
    }
    sink->length += length;
    return 0;
}

static inline int _rin_stdio_format_wide_string(
        _RinStdioFormatSink* sink, const wchar_t* wide, int width,
        int precision, int left_align) {
    size_t length = 0u;
    if (!wide) {
        const char fallback[] = "(null)";
        length = sizeof(fallback) - 1u;
        if (precision >= 0 && length > (size_t)precision)
            length = (size_t)precision;
        if (!left_align && _rin_stdio_format_repeat(
                sink, ' ', (size_t)width > length
                    ? (size_t)width - length : 0u) != 0)
            return -1;
        if (_rin_stdio_format_append(sink, fallback, length) != 0)
            return -1;
        if (left_align && _rin_stdio_format_repeat(
                sink, ' ', (size_t)width > length
                    ? (size_t)width - length : 0u) != 0)
            return -1;
        return 0;
    }

    /* Precision is a byte limit.  Count only complete locale encodings so
     * the output never ends in the middle of a multibyte character. */
    if (precision != 0) {
        mbstate_t measure_state = {0u, 0u};
        const wchar_t* cursor;
        for (cursor = wide; *cursor != L'\0'; ++cursor) {
            char encoded[MB_LEN_MAX];
            size_t encoded_length;
            /* Exhausted precision stops the scan: the next wide
             * character must not even be attempted (glibc %.1S of
             * "A<bad>" yields "[A]", not EILSEQ). */
            if (precision >= 0 && length >= (size_t)precision)
                break;
            encoded_length = wcrtomb(
                encoded, *cursor, &measure_state);
            if (encoded_length == (size_t)-1) return -1;
            if (precision >= 0 &&
                (length > (size_t)precision ||
                 encoded_length > (size_t)precision - length))
                break;
            if (encoded_length > (size_t)INT_MAX - length) {
                errno = EOVERFLOW;
                return -1;
            }
            length += encoded_length;
        }
    }

    if (!left_align && _rin_stdio_format_repeat(
            sink, ' ', (size_t)width > length
                ? (size_t)width - length : 0u) != 0)
        return -1;
    if (length != 0u) {
        mbstate_t output_state = {0u, 0u};
        const wchar_t* cursor;
        size_t emitted = 0u;
        for (cursor = wide; *cursor != L'\0' && emitted < length; ++cursor) {
            char encoded[MB_LEN_MAX];
            size_t encoded_length = wcrtomb(
                encoded, *cursor, &output_state);
            if (encoded_length == (size_t)-1) return -1;
            if (encoded_length > length - emitted) {
                errno = EILSEQ;
                return -1;
            }
            if (_rin_stdio_format_append(sink, encoded, encoded_length) != 0)
                return -1;
            emitted += encoded_length;
        }
        if (emitted != length) {
            errno = EILSEQ;
            return -1;
        }
    }
    if (left_align && _rin_stdio_format_repeat(
            sink, ' ', (size_t)width > length
                ? (size_t)width - length : 0u) != 0)
        return -1;
    return 0;
}

static inline int _rin_stdio_format_integer(
        _RinStdioFormatSink* sink, uintmax_t magnitude, int is_signed,
        int negative, unsigned int base, int uppercase, int width,
        int left_align, int zero, int plus, int space, int alternate,
        int precision) {
    const char* alphabet = uppercase
        ? "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        : "0123456789abcdefghijklmnopqrstuvwxyz";
    char reversed[sizeof(uintmax_t) * CHAR_BIT];
    size_t digit_count = 0u;
    size_t precision_zeroes = 0u;
    size_t prefix_length = 0u;
    size_t content_length;
    size_t field_padding;
    int zero_width_pad = zero && !left_align && precision < 0;
    int suppress_zero = magnitude == 0u && precision == 0;
    int magnitude_is_zero = magnitude == 0u;
    char sign = '\0';
    char prefix[2];

    if (base < 2u || base > 36u) {
        errno = EINVAL;
        return -1;
    }
    /* BATCH41: the sign is not part of the digit run, so a zero value
     * with zero precision still emits it ("%+.0d" of 0 is "+", matching
     * glibc/musl/UCRT). Only the digits are suppressed. */
    if (is_signed) {
        if (negative) sign = '-';
        else if (plus) sign = '+';
        else if (space) sign = ' ';
    }
    if (suppress_zero) {
        digit_count = 0u;
    } else {
        do {
            reversed[digit_count++] = alphabet[magnitude % base];
            magnitude /= base;
        } while (magnitude != 0u);
    }

    if (alternate && base == 8u) {
        if (digit_count == 0u) {
            precision = 1;
        } else if (reversed[digit_count - 1u] != '0' &&
                   (precision < 0 || (size_t)precision <= digit_count)) {
            precision = (int)digit_count + 1;
        }
    } else if (alternate && digit_count != 0u && !magnitude_is_zero &&
               (base == 16u || base == 2u)) {
        prefix[0] = '0';
        prefix[1] = base == 2u
            ? (uppercase ? 'B' : 'b')
            : (uppercase ? 'X' : 'x');
        prefix_length = 2u;
    }

    if (precision >= 0 && (size_t)precision > digit_count)
        precision_zeroes = (size_t)precision - digit_count;
    if (digit_count > (size_t)-1 - precision_zeroes - prefix_length -
                          (sign != '\0' ? 1u : 0u)) {
        errno = EOVERFLOW;
        return -1;
    }
    content_length = digit_count + precision_zeroes + prefix_length +
                     (sign != '\0' ? 1u : 0u);
    field_padding = (width > 0 && (size_t)width > content_length)
        ? (size_t)width - content_length : 0u;

    if (!left_align && !zero_width_pad &&
        _rin_stdio_format_repeat(sink, ' ', field_padding) != 0)
        return -1;
    if (sign != '\0' && _rin_stdio_format_emit(sink, sign) != 0)
        return -1;
    if (prefix_length != 0u &&
        _rin_stdio_format_append(sink, prefix, prefix_length) != 0)
        return -1;
    if (zero_width_pad &&
        _rin_stdio_format_repeat(sink, '0', field_padding) != 0)
        return -1;
    if (_rin_stdio_format_repeat(sink, '0', precision_zeroes) != 0)
        return -1;
    while (digit_count != 0u) {
        if (_rin_stdio_format_emit(sink, reversed[--digit_count]) != 0)
            return -1;
    }
    if (left_align &&
        _rin_stdio_format_repeat(sink, ' ', field_padding) != 0)
        return -1;
    return 0;
}

/* POSIX positional arguments (%n$, %*m$, %.*m$).  A positional format is planned
 * before any output: every referenced argument is fetched once, in index order,
 * with the C type its conversion implies.  Sequential formats never enter this
 * path, so their behaviour is unchanged.  Mixing positional and sequential
 * conversions, an index gap, two conversions that disagree on an index's type,
 * and width modifiers (%w...) inside a positional format fail with EINVAL. */
#define RIN_STDIO_POSITIONAL_MAX 64u

typedef enum rin_stdio_pos_type {
    RIN_STDIO_POS_NONE = 0,
    RIN_STDIO_POS_INT,
    RIN_STDIO_POS_LONG,
    RIN_STDIO_POS_LLONG,
    RIN_STDIO_POS_INTMAX,
    RIN_STDIO_POS_PTRDIFF,
    RIN_STDIO_POS_UINT,
    RIN_STDIO_POS_ULONG,
    RIN_STDIO_POS_ULLONG,
    RIN_STDIO_POS_UINTMAX,
    RIN_STDIO_POS_SIZE,
    RIN_STDIO_POS_DOUBLE,
    RIN_STDIO_POS_LDOUBLE,
    RIN_STDIO_POS_POINTER
} rin_stdio_pos_type;

typedef union rin_stdio_pos_slot {
    intmax_t s;
    uintmax_t u;
    double d;
    long double ld;
    void* p;
} rin_stdio_pos_slot;

typedef struct rin_stdio_pos_plan {
    int positional;
    unsigned int count;
    unsigned char types[RIN_STDIO_POSITIONAL_MAX];
    rin_stdio_pos_slot slots[RIN_STDIO_POSITIONAL_MAX];
} rin_stdio_pos_plan;

/* Parses "digits$" at *cursor.  Returns the 1-based index and advances past the
 * '$', or returns 0 and leaves *cursor untouched. */
static unsigned int rin_stdio_pos_index(const char** cursor) {
    const char* p = *cursor;
    unsigned long value = 0u;
    if (*p < '1' || *p > '9') return 0u;
    while (*p >= '0' && *p <= '9') {
        value = value * 10u + (unsigned long)(*p - '0');
        if (value > RIN_STDIO_POSITIONAL_MAX) return RIN_STDIO_POSITIONAL_MAX + 1u;
        ++p;
    }
    if (*p != '$') return 0u;
    *cursor = p + 1;
    return (unsigned int)value;
}

static int rin_stdio_pos_type_for(char conversion, int length_kind) {
    /* length_kind: 0 none, 1 hh, 2 h, 3 l, 4 ll, 5 L, 6 z, 7 t, 8 j. */
    switch (conversion) {
        case 'd': case 'i':
            if (length_kind == 3) return RIN_STDIO_POS_LONG;
            if (length_kind == 4) return RIN_STDIO_POS_LLONG;
            if (length_kind == 8) return RIN_STDIO_POS_INTMAX;
            if (length_kind == 6 || length_kind == 7) return RIN_STDIO_POS_PTRDIFF;
            return RIN_STDIO_POS_INT;
        case 'u': case 'o': case 'x': case 'X': case 'b': case 'B':
            /* %hh and %h narrow an int fetch in the sequential parser. */
            if (length_kind == 1 || length_kind == 2) return RIN_STDIO_POS_INT;
            if (length_kind == 3) return RIN_STDIO_POS_ULONG;
            if (length_kind == 4) return RIN_STDIO_POS_ULLONG;
            if (length_kind == 8) return RIN_STDIO_POS_UINTMAX;
            if (length_kind == 6 || length_kind == 7) return RIN_STDIO_POS_SIZE;
            return RIN_STDIO_POS_UINT;
        case 'c':
            return length_kind == 3 ? RIN_STDIO_POS_UINT : RIN_STDIO_POS_INT;
        case 's': case 'p': case 'n':
            return RIN_STDIO_POS_POINTER;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            return length_kind == 5 ? RIN_STDIO_POS_LDOUBLE : RIN_STDIO_POS_DOUBLE;
        default:
            return RIN_STDIO_POS_NONE;
    }
}

/* Records that argument `index` (1-based) has `type`.  A second use with a
 * different type is an error. */
static int rin_stdio_pos_note(rin_stdio_pos_plan* plan, unsigned int index,
                              int type) {
    if (index == 0u || index > RIN_STDIO_POSITIONAL_MAX || type == RIN_STDIO_POS_NONE)
        return -1;
    if (plan->types[index - 1u] != 0u && plan->types[index - 1u] != (unsigned char)type)
        return -1;
    plan->types[index - 1u] = (unsigned char)type;
    if (index > plan->count) plan->count = index;
    return 0;
}

/* Walks the format and decides whether it is positional.  Returns 0 when it is
 * sequential or positional-and-valid, and -1 (EINVAL) for an invalid positional
 * format.  A format that fails to parse before any positional conversion is
 * left to the sequential parser, which reports its own errors. */
static int rin_stdio_pos_plan_format(const char* fmt, rin_stdio_pos_plan* plan) {
    const char* p = fmt;
    int positional_seen = 0;
    int sequential_seen = 0;
    plan->positional = 0;
    plan->count = 0u;
    for (unsigned int i = 0u; i < RIN_STDIO_POSITIONAL_MAX; ++i) plan->types[i] = 0u;
    while (*p) {
        unsigned int index;
        unsigned int width_index = 0u;
        unsigned int precision_index = 0u;
        int length_kind = 0;
        char conversion;
        int failed = 0;
        if (*p != '%') {
            ++p;
            continue;
        }
        ++p;
        if (*p == '%') {
            ++p;
            continue;
        }
        index = rin_stdio_pos_index(&p);
        if (index > RIN_STDIO_POSITIONAL_MAX) return -1;
        if (index != 0u) positional_seen = 1;
        else sequential_seen = 1;
        while (*p == '-' || *p == '0' || *p == '+' || *p == ' ' || *p == '#') ++p;
        if (*p == '*') {
            ++p;
            width_index = rin_stdio_pos_index(&p);
            if (width_index > RIN_STDIO_POSITIONAL_MAX) return -1;
            if (width_index != 0u) positional_seen = 1;
            else sequential_seen = 1;
        } else {
            while (*p >= '0' && *p <= '9') ++p;
        }
        if (*p == '.') {
            ++p;
            if (*p == '*') {
                ++p;
                precision_index = rin_stdio_pos_index(&p);
                if (precision_index > RIN_STDIO_POSITIONAL_MAX) return -1;
                if (precision_index != 0u) positional_seen = 1;
                else sequential_seen = 1;
            } else {
                while (*p >= '0' && *p <= '9') ++p;
            }
        }
        if (*p == 'L') { length_kind = 5; ++p; }
        else if (*p == 'l') { ++p; if (*p == 'l') { ++p; length_kind = 4; } else length_kind = 3; }
        else if (*p == 'h') { ++p; if (*p == 'h') { ++p; length_kind = 1; } else length_kind = 2; }
        else if (*p == 'z') { length_kind = 6; ++p; }
        else if (*p == 't') { length_kind = 7; ++p; }
        else if (*p == 'j') { length_kind = 8; ++p; }
        else if (*p == 'w') failed = 1;
        conversion = *p;
        if (failed || conversion == '\0') {
            if (positional_seen) return -1;
            break;
        }
        ++p;
        if (width_index != 0u &&
            rin_stdio_pos_note(plan, width_index, RIN_STDIO_POS_INT) != 0)
            return -1;
        if (precision_index != 0u &&
            rin_stdio_pos_note(plan, precision_index, RIN_STDIO_POS_INT) != 0)
            return -1;
        if (conversion != '%') {
            int type = rin_stdio_pos_type_for(conversion, length_kind);
            if (type == RIN_STDIO_POS_NONE) {
                if (positional_seen) return -1;
                break;
            }
            if (index != 0u && rin_stdio_pos_note(plan, index, type) != 0)
                return -1;
        }
    }
    if (positional_seen && sequential_seen) return -1;
    if (!positional_seen) return 0;
    for (unsigned int i = 0u; i < plan->count; ++i)
        if (plan->types[i] == 0u) return -1;
    plan->positional = 1;
    return 0;
}

/* Fetches every planned argument once, in index order, with its exact C type. */
static void rin_stdio_pos_fetch(rin_stdio_pos_plan* plan, va_list ap) {
    for (unsigned int i = 0u; i < plan->count; ++i) {
        rin_stdio_pos_slot* slot = &plan->slots[i];
        switch ((rin_stdio_pos_type)plan->types[i]) {
            case RIN_STDIO_POS_INT: slot->s = va_arg(ap, int); break;
            case RIN_STDIO_POS_LONG: slot->s = va_arg(ap, long); break;
            case RIN_STDIO_POS_LLONG: slot->s = va_arg(ap, long long); break;
            case RIN_STDIO_POS_INTMAX: slot->s = va_arg(ap, intmax_t); break;
            case RIN_STDIO_POS_PTRDIFF: slot->s = va_arg(ap, ptrdiff_t); break;
            case RIN_STDIO_POS_UINT: slot->u = va_arg(ap, unsigned int); break;
            case RIN_STDIO_POS_ULONG: slot->u = va_arg(ap, unsigned long); break;
            case RIN_STDIO_POS_ULLONG: slot->u = va_arg(ap, unsigned long long); break;
            case RIN_STDIO_POS_UINTMAX: slot->u = va_arg(ap, uintmax_t); break;
            case RIN_STDIO_POS_SIZE: slot->u = va_arg(ap, size_t); break;
            case RIN_STDIO_POS_DOUBLE: slot->d = va_arg(ap, double); break;
            case RIN_STDIO_POS_LDOUBLE: slot->ld = va_arg(ap, long double); break;
            case RIN_STDIO_POS_POINTER: slot->p = va_arg(ap, void*); break;
            case RIN_STDIO_POS_NONE:
            default: break;
        }
    }
}

/* Positional-or-sequential argument readers used by the conversion loop.  The
 * FALLBACK type is exactly the va_arg type the sequential parser uses at that
 * site; T is the type the positional slot was fetched with.  In a sequential
 * format the index is unused and va_arg supplies the value. */
#define RIN_FMT_S(FALLBACK, T, index) \
    (positional ? (T)plan.slots[(index) - 1u].s : (T)va_arg(ap, FALLBACK))
#define RIN_FMT_U(FALLBACK, T, index) \
    (positional ? (T)plan.slots[(index) - 1u].u : (T)va_arg(ap, FALLBACK))
#define RIN_FMT_D(T, index) \
    (positional ? (T)plan.slots[(index) - 1u].d : (T)va_arg(ap, T))
#define RIN_FMT_LD(T, index) \
    (positional ? (T)plan.slots[(index) - 1u].ld : (T)va_arg(ap, T))
#define RIN_FMT_P(T, index) \
    (positional ? (T)plan.slots[(index) - 1u].p : (T)va_arg(ap, T))

_STDIO_PRINTF_FN int vsnprintf(char* buf, size_t size, const char* fmt, va_list ap) {
    _RinStdioFormatSink sink = {buf, size, 0u};
    char* format_allocation = (char*)0;
    if (!fmt || (!buf && size != 0u)) {
        errno = EINVAL;
        return -1;
    }

    /* Plan a positional format before any output; sequential formats keep the
     * original single-pass behaviour. */
    rin_stdio_pos_plan plan;
    int positional = 0;
    if (rin_stdio_pos_plan_format(fmt, &plan) != 0) {
        errno = EINVAL;
        return -1;
    }
    positional = plan.positional;
    if (positional) rin_stdio_pos_fetch(&plan, ap);

#define _RIN_STDIO_FORMAT_PUT(value) \
    do { if (_rin_stdio_format_emit(&sink, (char)(value)) != 0) goto format_error; } while (0)
#define _RIN_STDIO_FORMAT_REPEAT(value, count) \
    do { if (_rin_stdio_format_repeat(&sink, (char)(value), (size_t)(count)) != 0) goto format_error; } while (0)
#define _RIN_STDIO_FORMAT_APPEND(text, count) \
    do { if (_rin_stdio_format_append(&sink, (text), (size_t)(count)) != 0) goto format_error; } while (0)

    while (*fmt) {
        if (*fmt != '%') {
            _RIN_STDIO_FORMAT_PUT(*fmt++);
            continue;
        }
        fmt++; /* skip '%' */
        /* BATCH41: a trailing '%' fails closed (glibc and the wide
         * parser both reject it with EINVAL). */
        if (!*fmt) {
            errno = EINVAL;
            goto format_error;
        }

        /* Positional indices: %n$ selects the value; *m$ and .*m$ select width and
         * precision.  Sequential formats leave every index at 0. */
        unsigned int value_index = 0u;
        unsigned int width_index = 0u;
        unsigned int precision_index = 0u;
        if (positional && *fmt != '%') {
            value_index = rin_stdio_pos_index(&fmt);
            if (value_index == 0u) {
                errno = EINVAL;
                goto format_error;
            }
        }

        /* フラグとパディング */
        int pad = 0, zero = 0, left_align = 0;
        int plus = 0, space = 0, alternate = 0;
        int precision = -1;
        int width_set = 0;

        /* フラグ処理 */
        for (;;) {
            if (*fmt == '-') { left_align = 1; fmt++; continue; }
            if (*fmt == '0') { zero = 1; fmt++; continue; }
            if (*fmt == '+') { plus = 1; fmt++; continue; }
            if (*fmt == ' ') { space = 1; fmt++; continue; }
            if (*fmt == '#') { alternate = 1; fmt++; continue; }
            break;
        }

        /* 幅 (dynamic: %*d も扱う) */
        if (*fmt == '*') {
            const char* star_after = fmt + 1;
            width_set = 1;
            if (positional) {
                width_index = rin_stdio_pos_index(&star_after);
                if (width_index == 0u) {
                    errno = EINVAL;
                    goto format_error;
                }
            }
            pad = RIN_FMT_S(int, int, width_index);
            if (pad == INT_MIN) { errno = EOVERFLOW; goto format_error; }
            if (pad < 0) { left_align = 1; pad = -pad; }
            fmt = star_after;
        } else {
            width_set = *fmt >= '0' && *fmt <= '9';
            while (*fmt >= '0' && *fmt <= '9') {
                int digit = *fmt++ - '0';
                if (pad > (INT_MAX - digit) / 10) {
                    errno = EOVERFLOW;
                    goto format_error;
                }
                pad = pad * 10 + digit;
            }
        }

        /* 精度 (.n、.* 両対応) */
        if (*fmt == '.') {
            fmt++;
            if (*fmt == '*') {
                const char* prec_after = fmt + 1;
                if (positional) {
                    precision_index = rin_stdio_pos_index(&prec_after);
                    if (precision_index == 0u) {
                        errno = EINVAL;
                        goto format_error;
                    }
                }
                precision = RIN_FMT_S(int, int, precision_index);
                fmt = prec_after;
            } else {
                precision = 0;
                while (*fmt >= '0' && *fmt <= '9') {
                    int digit = *fmt++ - '0';
                    if (precision > (INT_MAX - digit) / 10) {
                        errno = EOVERFLOW;
                        goto format_error;
                    }
                    precision = precision * 10 + digit;
                }
            }
        }

        /* 長さ修飾子 (l, ll, h) - スキップ */
        int is_long = 0;
        int is_longlong = 0;
        int is_longdouble = 0;
        int is_short = 0;
        int is_char = 0;
        int is_intmax = 0;
        int is_ptrdiff = 0;
        int is_size = 0;
        int has_width_modifier = 0;
        int width_fast = 0;
        unsigned int width_bits = 0u;
        if (*fmt == 'L') {
            fmt++;
            is_longdouble = 1;
        } else if (*fmt == 'l') {
            fmt++;
            is_long = 1;
            if (*fmt == 'l') { fmt++; is_longlong = 1; }
        } else if (*fmt == 'h') {
            fmt++;
            if (*fmt == 'h') {
                fmt++;
                is_char = 1;
            } else {
                is_short = 1;
            }
        } else if (*fmt == 'z') {
            fmt++;
            is_size = 1;
        } else if (*fmt == 'j') {
            fmt++;
            is_intmax = 1;
        } else if (*fmt == 't') {
            fmt++;
            is_ptrdiff = 1;
        } else if (*fmt == 'w') {
            int parsed = rin_stdio_parse_width_spec(
                &fmt, &width_bits, &width_fast);
            if (parsed != 1) goto format_error;
            has_width_modifier = 1;
        }

        if (has_width_modifier && *fmt != 'd' && *fmt != 'i' && *fmt != 'u' &&
            *fmt != 'o' && *fmt != 'x' && *fmt != 'X' && *fmt != 'b' &&
            *fmt != 'B' && *fmt != 'n') {
            errno = EINVAL;
            goto format_error;
        }
        if (*fmt == 'w') {
            errno = EINVAL;
            goto format_error;
        }

        switch (*fmt) {
            case 'd':
            case 'i':
            case 'u':
            case 'o':
            case 'x':
            case 'X':
            case 'b':
            case 'B': {
                int is_signed = *fmt == 'd' || *fmt == 'i';
                int negative = 0;
                unsigned int base = *fmt == 'o' ? 8u :
                    (*fmt == 'x' || *fmt == 'X') ? 16u :
                    (*fmt == 'b' || *fmt == 'B') ? 2u : 10u;
                uintmax_t magnitude;
                if (is_signed) {
                    intmax_t value;
                    if (has_width_modifier && width_bits == 8u)
                        value = width_fast
                            ? (int_fast8_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int_fast8_t)
                            : (int8_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int8_t);
                    else if (has_width_modifier && width_bits == 16u)
                        value = width_fast
                            ? (int_fast16_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int_fast16_t)
                            : (int16_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int16_t);
                    else if (has_width_modifier && width_bits == 32u)
                        value = width_fast
                            ? (int_fast32_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int_fast32_t)
                            : (int32_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int32_t);
                    else if (has_width_modifier && width_bits == 64u)
                        value = width_fast
                            ? (int_fast64_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int_fast64_t)
                            : (int64_t)RIN_STDIO_VA_ARG_PROMOTED(ap, int64_t);
                    else if (is_char)
                        value = (signed char)RIN_FMT_S(int, int, value_index);
                    else if (is_short)
                        value = (short)RIN_FMT_S(int, int, value_index);
                    else if (is_longlong)
                        value = RIN_FMT_S(long long, long long, value_index);
                    else if (is_long)
                        value = RIN_FMT_S(long, long, value_index);
                    else if (is_size || is_ptrdiff)
                        value = RIN_FMT_S(ptrdiff_t, ptrdiff_t, value_index);
                    else if (is_intmax)
                        value = RIN_FMT_S(intmax_t, intmax_t, value_index);
                    else
                        value = RIN_FMT_S(int, int, value_index);
                    negative = value < 0;
                    magnitude = negative
                        ? (uintmax_t)(-(value + 1)) + 1u
                        : (uintmax_t)value;
                } else {
                    if (has_width_modifier && width_bits == 8u)
                        magnitude = width_fast
                            ? (uint_fast8_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint_fast8_t)
                            : (uint8_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint8_t);
                    else if (has_width_modifier && width_bits == 16u)
                        magnitude = width_fast
                            ? (uint_fast16_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint_fast16_t)
                            : (uint16_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint16_t);
                    else if (has_width_modifier && width_bits == 32u)
                        magnitude = width_fast
                            ? (uint_fast32_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint_fast32_t)
                            : (uint32_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint32_t);
                    else if (has_width_modifier && width_bits == 64u)
                        magnitude = width_fast
                            ? (uint_fast64_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint_fast64_t)
                            : (uint64_t)RIN_STDIO_VA_ARG_PROMOTED(ap, uint64_t);
                    else if (is_char)
                        magnitude = (unsigned char)RIN_FMT_S(int, int, value_index);
                    else if (is_short)
                        magnitude = (unsigned short)RIN_FMT_S(int, int, value_index);
                    else if (is_longlong)
                        magnitude = RIN_FMT_U(unsigned long long, unsigned long long, value_index);
                    else if (is_long)
                        magnitude = RIN_FMT_U(unsigned long, unsigned long, value_index);
                    else if (is_size || is_ptrdiff)
                        magnitude = RIN_FMT_U(size_t, size_t, value_index);
                    else if (is_intmax)
                        magnitude = RIN_FMT_U(uintmax_t, uintmax_t, value_index);
                    else
                        magnitude = RIN_FMT_U(unsigned int, unsigned int, value_index);
                }
                if (_rin_stdio_format_integer(
                        &sink, magnitude, is_signed, negative, base,
                        *fmt == 'X' || *fmt == 'B', pad, left_align, zero,
                        plus, space, alternate, precision) != 0)
                    goto format_error;
                break;
            }
            case 'n': {
                if (width_set || precision >= 0 || zero || left_align ||
                    plus || space || alternate || is_longdouble) {
                    errno = EINVAL;
                    goto format_error;
                }
#define RIN_STDIO_STORE_N(type, maximum) do { \
                    type* output; \
                    if ((uint64_t)sink.length > (uint64_t)(maximum)) { \
                        errno = ERANGE; \
                        goto format_error; \
                    } \
                    output = RIN_FMT_P(type*, value_index); \
                    if (!output) { errno = EFAULT; goto format_error; } \
                    *output = (type)sink.length; \
                } while (0)
                if (has_width_modifier) {
                    unsigned int type_bits = rin_stdio_width_type_bits(
                        width_bits, width_fast);
                    if (type_bits == 0u || type_bits > 64u) {
                        errno = ENOSYS;
                        goto format_error;
                    }
                    uint64_t maximum = type_bits == 64u
                        ? (uint64_t)INT64_MAX
                        : (UINT64_C(1) << (type_bits - 1u)) - 1u;
                    if (width_fast) {
                        switch (width_bits) {
                            case 8u: RIN_STDIO_STORE_N(int_fast8_t, maximum); break;
                            case 16u: RIN_STDIO_STORE_N(int_fast16_t, maximum); break;
                            case 32u: RIN_STDIO_STORE_N(int_fast32_t, maximum); break;
                            case 64u: RIN_STDIO_STORE_N(int_fast64_t, maximum); break;
                            default: errno = EINVAL; goto format_error;
                        }
                    } else {
                        switch (width_bits) {
                            case 8u: RIN_STDIO_STORE_N(int8_t, maximum); break;
                            case 16u: RIN_STDIO_STORE_N(int16_t, maximum); break;
                            case 32u: RIN_STDIO_STORE_N(int32_t, maximum); break;
                            case 64u: RIN_STDIO_STORE_N(int64_t, maximum); break;
                            default: errno = EINVAL; goto format_error;
                        }
                    }
                } else if (is_char) {
                    RIN_STDIO_STORE_N(signed char, SCHAR_MAX);
                } else if (is_short) {
                    RIN_STDIO_STORE_N(short, SHRT_MAX);
                } else if (is_longlong) {
                    RIN_STDIO_STORE_N(long long, LLONG_MAX);
                } else if (is_long) {
                    RIN_STDIO_STORE_N(long, LONG_MAX);
                } else if (is_size || is_ptrdiff) {
                    RIN_STDIO_STORE_N(ptrdiff_t, PTRDIFF_MAX);
                } else if (is_intmax) {
                    RIN_STDIO_STORE_N(intmax_t, INTMAX_MAX);
                } else {
                    RIN_STDIO_STORE_N(int, INT_MAX);
                }
#undef RIN_STDIO_STORE_N
                break;
            }
            case 'p': {
                /* BATCH41: %p honors the field width (spaces; the
                 * zero-padded implementation-defined spelling stays). */
                uintptr_t n = (uintptr_t)RIN_FMT_P(void*, value_index);
                char tmp[2u * sizeof(uintptr_t)]; int i = 0;
                size_t plen = 2u + 2u * sizeof(uintptr_t);
                do { tmp[i++] = "0123456789abcdef"[n & 0xF]; n >>= 4; } while (n);
                while (i < (int)(2u * sizeof(uintptr_t))) tmp[i++] = '0';
                if (!left_align) {
                    _RIN_STDIO_FORMAT_REPEAT(' ',
                        (size_t)pad > plen ? (size_t)pad - plen : 0u);
                }
                _RIN_STDIO_FORMAT_PUT('0');
                _RIN_STDIO_FORMAT_PUT('x');
                while (i--) _RIN_STDIO_FORMAT_PUT(tmp[i]);
                if (left_align) {
                    _RIN_STDIO_FORMAT_REPEAT(' ',
                        (size_t)pad > plen ? (size_t)pad - plen : 0u);
                }
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            case 'a':
            case 'A': {
#if !defined(__RINOS__) || defined(RINOS_ABI_HAS_LONG_DOUBLE)
                typedef long double rin_stdio_format_fp_t;
                rin_stdio_format_fp_t val = is_longdouble
                    ? RIN_FMT_LD(long double, value_index)
                    : (rin_stdio_format_fp_t)RIN_FMT_D(double, value_index);
#else
                typedef double rin_stdio_format_fp_t;
                if (is_longdouble) {
                    errno = EINVAL;
                    goto format_error;
                }
                rin_stdio_format_fp_t val = RIN_FMT_D(double, value_index);
#endif
                int prec = (precision >= 0) ? precision : 6;
                const int hexadecimal_conversion =
                    *fmt == 'a' || *fmt == 'A';
                if ((*fmt == 'g' || *fmt == 'G') && prec == 0)
                    prec = 1;
                char stack_ftmp[4096];
                size_t integer_capacity = 309u;
                size_t fcapacity;
#if defined(__LDBL_MAX_10_EXP__) && (!defined(__RINOS__) || defined(RINOS_ABI_HAS_LONG_DOUBLE))
                /* Sized by the long double ABI, not the OS: __RINOS__ is defined in every build. */
                if (is_longdouble)
                    integer_capacity =
                        (size_t)__LDBL_MAX_10_EXP__ + 1u;
#endif
                if ((size_t)prec > SIZE_MAX - integer_capacity - 64u) {
                    errno = EOVERFLOW;
                    goto format_error;
                }
                fcapacity = integer_capacity + (size_t)prec + 64u;
                if (fcapacity < sizeof(stack_ftmp))
                    fcapacity = sizeof(stack_ftmp);
                char* ftmp = stack_ftmp;
                int fi = 0;
                size_t candidate_length = 0u;
                int special_value = 0;
                if (fcapacity > sizeof(stack_ftmp)) {
                    format_allocation = (char*)malloc(fcapacity);
                    if (!format_allocation) {
                        errno = ENOMEM;
                        goto format_error;
                    }
                    ftmp = format_allocation;
                }

                /* Classify special values without doing arithmetic on them.
                 * In particular, inf - inf is invalid and must not set
                 * FE_INVALID merely because printf is rendering infinity. */
                if (__builtin_isnan(val)) {
                    special_value = 1;
                    if (__builtin_signbit(val) &&
                        (size_t)fi + 1u < fcapacity)
                        ftmp[fi++] = '-';
                    const char* ns = "nan";
                    if (*fmt == 'F' || *fmt == 'E' || *fmt == 'G' ||
                        *fmt == 'A') ns = "NAN";
                    while (*ns && (size_t)fi + 1u < fcapacity)
                        ftmp[fi++] = *ns++;
                } else {
                    /* Do not infer infinity from magnitude or x-x: arithmetic
                     * classification raises FE_INVALID for infinity and may
                     * disturb the caller's floating-point environment. */
                    const int is_inf = __builtin_isinf(val);
                    if (is_inf) {
                        special_value = 1;
                        if (val < 0 && (size_t)fi + 1u < fcapacity)
                            ftmp[fi++] = '-';
                        const char* ns = "inf";
                        if (*fmt == 'F' || *fmt == 'E' || *fmt == 'G' ||
                            *fmt == 'A') ns = "INF";
                        while (*ns && (size_t)fi + 1u < fcapacity)
                            ftmp[fi++] = *ns++;
                    } else {
                        /* Normal number */
                        if (val < 0.0L ||
                            (val == 0.0L &&
                             _rin_stdio_double_signbit((double)val))) {
                            ftmp[fi++] = '-';
                            val = -val;
                        }

                        if (hexadecimal_conversion) {
                            unsigned int mantissa_bits = 53u;
#if defined(__DBL_MANT_DIG__)
                            mantissa_bits = (unsigned int)__DBL_MANT_DIG__;
#endif
#if defined(__LDBL_MANT_DIG__) && (!defined(__RINOS__) || defined(RINOS_ABI_HAS_LONG_DOUBLE))
                            /* __RINOS__ is defined in every build, so the test is the long double ABI, not the OS. */
                            if (is_longdouble)
                                mantissa_bits = (unsigned int)__LDBL_MANT_DIG__;
#endif
                            candidate_length = (size_t)fi;
                            if (_rin_stdio_format_hex_float_candidate(
                                    ftmp, fcapacity, &candidate_length,
                                    (long double)val, *fmt == 'A', precision,
                                    alternate, mantissa_bits) != 0)
                                goto format_error;
                            if (candidate_length > (size_t)INT_MAX) {
                                errno = EOVERFLOW;
                                goto format_error;
                            }
                            fi = (int)candidate_length;
                        } else {
                        /* Exact decimal conversion.  dec_limbs holds value =
                         * N / 10^dec_frac exactly, so every digit, guard,
                         * and rounding remainder below comes from integer
                         * reads, never from floating-point scaling. */
                        int scientific = (*fmt == 'e' || *fmt == 'E');
                        const int general = (*fmt == 'g' || *fmt == 'G');
                        int scientific_exponent = 0;
                        uint64_t dec_sig = UINT64_C(0);
                        int dec_binexp = 0;
                        uint32_t dec_stack[160];
                        uint32_t* dec_limbs = dec_stack;
                        uint32_t dec_count = 0u;
                        uint32_t* dec_owned = (uint32_t*)0;
                        long long dec_frac = 0;
                        long long dec_total = 0;
                        long long dec_first = 0;
                        long long dec_keep = 0;
                        long long dec_inc = 0;
                        long long dec_stop = 0;
                        int dec_up = 0;
                        int dec_pow10 = 0;
                        unsigned int dec_mant = 53u;
                        long long dec_q;
                        long long dec_j;
#if defined(__DBL_MANT_DIG__)
                        dec_mant = (unsigned int)__DBL_MANT_DIG__;
#endif
#if !defined(__RINOS__) && defined(__LDBL_MANT_DIG__)
                        if (is_longdouble)
                            dec_mant = (unsigned int)__LDBL_MANT_DIG__;
#endif
                        if (dec_mant < 2u || dec_mant > 64u) {
                            errno = EINVAL;
                            goto format_error;
                        }
                        _rin_stdio_decimal_decompose((long double)val,
                                                     &dec_sig, &dec_binexp);
                        if (_rin_stdio_decimal_build(
                                dec_sig, dec_binexp, dec_stack,
                                (uint32_t)(sizeof(dec_stack) /
                                           sizeof(dec_stack[0])),
                                &dec_limbs, &dec_count, &dec_frac,
                                &dec_owned) != 0)
                            goto format_error;
                        dec_total = _rin_stdio_decimal_total_digits(dec_limbs,
                                                                    dec_count);
                        /* The top limb is nonzero for any nonzero value, so
                         * its leading digit is significant.  Zero formats
                         * with a zero exponent. */
                        dec_first = (dec_sig == UINT64_C(0))
                            ? 0 : dec_total - 1 - dec_frac;
                        if (general && (dec_first >= (long long)prec ||
                                        dec_first < -4)) {
                            scientific = 1;
                        }
                        /* Lowest nonzero place, so wide %g stops emitting
                         * once only trimmed zeros remain.  The default
                         * sits below any emittable place (places stay
                         * within int range): unscanned %g emits all. */
                        dec_stop = -((long long)1 << 62);
                        if (general && prec > 64 &&
                            dec_sig != UINT64_C(0)) {
                            for (dec_j = 0; dec_j < dec_total; ++dec_j) {
                                if ((dec_limbs[(uint32_t)(dec_j / 9)] /
                                     _rin_stdio_decimal_pow10[
                                         (unsigned int)(dec_j % 9)]) %
                                        10u != 0u) {
                                    dec_stop = dec_j - dec_frac;
                                    break;
                                }
                            }
                        } else if (general && dec_sig == UINT64_C(0)) {
                            dec_stop = 1;
                        }
#define _RIN_STDIO_DEC_PUT(ch) \
    do { \
        if ((size_t)fi + 1u < fcapacity) \
            ftmp[fi++] = (char)(ch); \
    } while (0)
#define _RIN_STDIO_DEC_DIGIT(q) \
    (dec_pow10 \
         ? ((q) == dec_first ? '1' : '0') \
         : !dec_up ? (char)('0' + _rin_stdio_decimal_digit_at( \
                                dec_limbs, dec_frac, dec_total, (q))) \
           : (q) < dec_inc ? '0' \
           : (q) == dec_inc ? (char)('1' + _rin_stdio_decimal_digit_at( \
                                         dec_limbs, dec_frac, dec_total, \
                                         (q))) \
           : (char)('0' + _rin_stdio_decimal_digit_at( \
                         dec_limbs, dec_frac, dec_total, (q))))
                        if (!general && !scientific) {
                            /* %f/%F: integer part, point, prec fraction. */
                            long long top =
                                dec_total - dec_frac >= 1
                                ? dec_total - dec_frac - 1 : 0;
                            dec_keep = -(long long)prec;
                            dec_up = _rin_stdio_decimal_round_up(
                                _rin_stdio_decimal_digit_at(dec_limbs,
                                                            dec_frac,
                                                            dec_total,
                                                            dec_keep - 1),
                                _rin_stdio_decimal_digit_at(dec_limbs,
                                                            dec_frac,
                                                            dec_total,
                                                            dec_keep),
                                _rin_stdio_decimal_below_nonzero(
                                    dec_limbs, dec_count, dec_frac, dec_total,
                                    dec_keep - 1));
                            dec_inc = dec_keep;
                            if (dec_up) {
                                while (dec_inc <= top &&
                                       _rin_stdio_decimal_digit_at(
                                           dec_limbs, dec_frac, dec_total,
                                           dec_inc) == 9u)
                                    ++dec_inc;
                                if (dec_inc > top)
                                    top = dec_inc;
                            }
                            for (dec_q = top; dec_q >= 0; --dec_q)
                                _RIN_STDIO_DEC_PUT(
                                    _RIN_STDIO_DEC_DIGIT(dec_q));
                            if (prec > 0) {
                                _RIN_STDIO_DEC_PUT('.');
                                for (dec_q = -1; dec_q >= dec_keep; --dec_q)
                                    _RIN_STDIO_DEC_PUT(
                                        _RIN_STDIO_DEC_DIGIT(dec_q));
                            }
                        } else if (scientific) {
                            /* %e/%E, and scientific %g/%G.  A carry across
                             * the decade bumps the exponent; %g falling
                             * back across the -4 edge (9.99999e-5 becomes
                             * 0.0001) switches to fixed below. */
                            long long frac = general
                                ? (long long)prec - 1 : (long long)prec;
                            dec_keep = dec_first - frac;
                            dec_up = _rin_stdio_decimal_round_up(
                                _rin_stdio_decimal_digit_at(dec_limbs,
                                                            dec_frac,
                                                            dec_total,
                                                            dec_keep - 1),
                                _rin_stdio_decimal_digit_at(dec_limbs,
                                                            dec_frac,
                                                            dec_total,
                                                            dec_keep),
                                _rin_stdio_decimal_below_nonzero(
                                    dec_limbs, dec_count, dec_frac, dec_total,
                                    dec_keep - 1));
                            dec_inc = dec_keep;
                            if (dec_up) {
                                while (dec_inc <= dec_first &&
                                       _rin_stdio_decimal_digit_at(
                                           dec_limbs, dec_frac, dec_total,
                                           dec_inc) == 9u)
                                    ++dec_inc;
                                if (dec_inc > dec_first) {
                                    dec_first += 1;
                                    dec_pow10 = 1;
                                    dec_up = 0;
                                    dec_stop = dec_first;
                                    dec_keep = dec_first - frac;
                                    if (general &&
                                        dec_first < (long long)prec &&
                                        dec_first >= -4)
                                        scientific = 0;
                                }
                            }
                            if (scientific) {
                                scientific_exponent = (int)dec_first;
                                _RIN_STDIO_DEC_PUT(
                                    _RIN_STDIO_DEC_DIGIT(dec_first));
                                if (frac > 0) {
                                    _RIN_STDIO_DEC_PUT('.');
                                    for (dec_q = dec_first - 1;
                                         dec_q >= dec_keep; --dec_q) {
                                        if (general && !alternate &&
                                            dec_q < dec_stop &&
                                            (!dec_up || dec_q < dec_inc))
                                            break;
                                        _RIN_STDIO_DEC_PUT(
                                            _RIN_STDIO_DEC_DIGIT(dec_q));
                                    }
                                }
                            }
                        }
                        if (general && !scientific) {
                            /* Fixed %g/%G, either chosen up front or reached
                             * by a carry falling back from scientific. */
                            if (!dec_pow10) {
                                dec_keep = dec_first - (long long)prec + 1;
                                dec_up = _rin_stdio_decimal_round_up(
                                    _rin_stdio_decimal_digit_at(
                                        dec_limbs, dec_frac, dec_total,
                                        dec_keep - 1),
                                    _rin_stdio_decimal_digit_at(
                                        dec_limbs, dec_frac, dec_total,
                                        dec_keep),
                                    _rin_stdio_decimal_below_nonzero(
                                        dec_limbs, dec_count, dec_frac,
                                        dec_total, dec_keep - 1));
                                dec_inc = dec_keep;
                                if (dec_up) {
                                    while (dec_inc <= dec_first &&
                                           _rin_stdio_decimal_digit_at(
                                               dec_limbs, dec_frac, dec_total,
                                               dec_inc) == 9u)
                                        ++dec_inc;
                                    if (dec_inc > dec_first) {
                                        dec_first += 1;
                                        dec_pow10 = 1;
                                        dec_up = 0;
                                        dec_stop = dec_first;
                                        dec_keep = dec_first -
                                            (long long)prec + 1;
                                        if (dec_first >= (long long)prec) {
                                            /* 99.99 with %.2g becomes
                                             * 1e+02: re-enter scientific
                                             * for the rounded power. */
                                            scientific = 1;
                                            scientific_exponent =
                                                (int)dec_first;
                                        }
                                    }
                                }
                            }
                            if (scientific) {
                                _RIN_STDIO_DEC_PUT(
                                    _RIN_STDIO_DEC_DIGIT(dec_first));
                                if (prec > 1 && !alternate) {
                                    _RIN_STDIO_DEC_PUT('.');
                                    for (dec_q = dec_first - 1;
                                         dec_q >= dec_keep; --dec_q) {
                                        if (!alternate && dec_q < dec_stop &&
                                            (!dec_up || dec_q < dec_inc))
                                            break;
                                        _RIN_STDIO_DEC_PUT(
                                            _RIN_STDIO_DEC_DIGIT(dec_q));
                                    }
                                }
                            } else if (dec_first >= 0) {
                                for (dec_q = dec_first; dec_q >= 0; --dec_q)
                                    _RIN_STDIO_DEC_PUT(
                                        _RIN_STDIO_DEC_DIGIT(dec_q));
                                if (dec_keep < 0) {
                                    _RIN_STDIO_DEC_PUT('.');
                                    for (dec_q = -1; dec_q >= dec_keep;
                                         --dec_q) {
                                        if (!alternate && dec_q < dec_stop &&
                                            (!dec_up || dec_q < dec_inc))
                                            break;
                                        _RIN_STDIO_DEC_PUT(
                                            _RIN_STDIO_DEC_DIGIT(dec_q));
                                    }
                                }
                            } else {
                                _RIN_STDIO_DEC_PUT('0');
                                _RIN_STDIO_DEC_PUT('.');
                                for (dec_q = -1; dec_q > dec_first; --dec_q)
                                    _RIN_STDIO_DEC_PUT('0');
                                for (dec_q = dec_first; dec_q >= dec_keep;
                                     --dec_q) {
                                    if (!alternate && dec_q < dec_stop &&
                                        (!dec_up || dec_q < dec_inc))
                                        break;
                                    _RIN_STDIO_DEC_PUT(
                                        _RIN_STDIO_DEC_DIGIT(dec_q));
                                }
                            }
                        }
                        if (scientific && (size_t)fi + 1u < fcapacity) {
                            ftmp[fi++] = (*fmt == 'E' || *fmt == 'G') ? 'E' : 'e';
                            if (scientific_exponent < 0) {
                                ftmp[fi++] = '-';
                                scientific_exponent = -scientific_exponent;
                            } else {
                                ftmp[fi++] = '+';
                            }
                            {
                                char exponent_digits[16];
                                int exponent_size = 0;
                                do {
                                    exponent_digits[exponent_size++] = (char)(
                                        '0' + scientific_exponent % 10);
                                    scientific_exponent /= 10;
                                } while (scientific_exponent != 0);
                                if (exponent_size < 2)
                                    exponent_digits[exponent_size++] = '0';
                                while (exponent_size-- > 0 &&
                                       (size_t)fi + 1u < fcapacity)
                                    ftmp[fi++] =
                                        exponent_digits[exponent_size];
                            }
                        }
                        if (general && !alternate) {
                            if (scientific) {
                                int exponent_mark = 0;
                                while (exponent_mark < fi &&
                                       ftmp[exponent_mark] != 'e' &&
                                       ftmp[exponent_mark] != 'E')
                                    ++exponent_mark;
                                if (exponent_mark < fi) {
                                    int point = 0;
                                    while (point < exponent_mark &&
                                           ftmp[point] != '.')
                                        ++point;
                                    if (point < exponent_mark) {
                                        int mantissa_end = exponent_mark;
                                        while (mantissa_end > point + 1 &&
                                               ftmp[mantissa_end - 1] == '0')
                                            --mantissa_end;
                                        if (mantissa_end == point + 1)
                                            --mantissa_end;
                                        int tail = fi - exponent_mark;
                                        for (int k = 0; k < tail; ++k)
                                            ftmp[mantissa_end + k] =
                                                ftmp[exponent_mark + k];
                                        fi = mantissa_end + tail;
                                    }
                                }
                            } else {
                                int point = 0;
                                while (point < fi && ftmp[point] != '.') ++point;
                                if (point < fi) {
                                    while (fi > point + 1 &&
                                           ftmp[fi - 1] == '0')
                                        --fi;
                                    if (fi == point + 1) --fi;
                                }
                            }
                        }
                        if (dec_owned) {
                            free(dec_owned);
                            dec_owned = (uint32_t*)0;
                        }
#undef _RIN_STDIO_DEC_PUT
#undef _RIN_STDIO_DEC_DIGIT
                        }

                    }
                }
                ftmp[fi] = '\0';

                /* Apply width/padding */
                if (plus && (fi == 0 || ftmp[0] != '-') &&
                    (size_t)fi + 1u < fcapacity) {
                    for (int k = fi; k > 0; --k) ftmp[k] = ftmp[k - 1];
                    ftmp[0] = '+';
                    ++fi;
                }
                if (space && !plus && (fi == 0 || ftmp[0] != '-') &&
                    (size_t)fi + 1u < fcapacity) {
                    for (int k = fi; k > 0; --k) ftmp[k] = ftmp[k - 1];
                    ftmp[0] = ' ';
                    ++fi;
                }
                if (!hexadecimal_conversion && alternate && !special_value &&
                    (size_t)fi + 1u < fcapacity) {
                    /* '#' keeps the decimal point even when no
                     * fractional digit was emitted (%#.0f, %#.1g,
                     * %#.6g of 1000).  inf/nan never take one. */
                    int point = 0;
                    int has_dot = 0;
                    while (point < fi && ftmp[point] != 'e' &&
                           ftmp[point] != 'E') {
                        if (ftmp[point] == '.') has_dot = 1;
                        ++point;
                    }
                    if (!has_dot) {
                        if (point == fi) ftmp[fi++] = '.';
                        else {
                            for (int k = fi; k > point; --k)
                                ftmp[k] = ftmp[k - 1];
                            ftmp[point] = '.';
                            ++fi;
                        }
                    }
                }
                if (!left_align && zero && fi > 0 && !special_value) {
                    size_t prefix = 0u;
                    if (ftmp[0] == '-' || ftmp[0] == '+' || ftmp[0] == ' ')
                        prefix = 1u;
                    if (hexadecimal_conversion && prefix + 1u < (size_t)fi &&
                        ftmp[prefix] == '0' &&
                        (ftmp[prefix + 1u] == 'x' ||
                         ftmp[prefix + 1u] == 'X'))
                        prefix += 2u;
                    _RIN_STDIO_FORMAT_APPEND(ftmp, prefix);
                    _RIN_STDIO_FORMAT_REPEAT('0',
                        pad > fi ? (size_t)(pad - fi) : 0u);
                    _RIN_STDIO_FORMAT_APPEND(ftmp + prefix,
                                             (size_t)fi - prefix);
                } else {
                    if (!left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            pad > fi ? (size_t)(pad - fi) : 0u);
                    }
                    _RIN_STDIO_FORMAT_APPEND(ftmp, (size_t)fi);
                }
                if (left_align) {
                    _RIN_STDIO_FORMAT_REPEAT(' ',
                        pad > fi ? (size_t)(pad - fi) : 0u);
                }
                if (format_allocation) {
                    free(format_allocation);
                    format_allocation = (char*)0;
                }
                break;
            }
            case 'S':
            case 's': {
                if (is_long || *fmt == 'S') {
                    const wchar_t* wide;
                    if ((!is_long && *fmt == 'S') &&
                        (is_longlong || is_longdouble || is_short || is_char ||
                         is_intmax || is_ptrdiff || is_size ||
                         has_width_modifier)) {
                        errno = EINVAL;
                        goto format_error;
                    }
                    if (is_long && (is_longlong || is_longdouble || is_short ||
                                    is_char || is_intmax || is_ptrdiff ||
                                    is_size || has_width_modifier)) {
                        errno = EINVAL;
                        goto format_error;
                    }
                    wide = RIN_FMT_P(const wchar_t*, value_index);
                    if (_rin_stdio_format_wide_string(
                            &sink, wide, pad, precision, left_align) != 0)
                        goto format_error;
                } else {
                    const char* s = RIN_FMT_P(const char*, value_index);
                    size_t len = 0u;
                    if (is_longlong || is_longdouble || is_short || is_char ||
                        is_intmax || is_ptrdiff || is_size ||
                        has_width_modifier) {
                        errno = EINVAL;
                        goto format_error;
                    }
                    if (!s) s = "(null)";
                    if (precision >= 0) {
                        /* %.*s permits a non-NUL-terminated bounded input. */
                        while (len < (size_t)precision && s[len]) len++;
                    } else {
                        while (s[len]) len++;
                    }
                    if (!left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            (size_t)pad > len ? (size_t)pad - len : 0u);
                    }
                    _RIN_STDIO_FORMAT_APPEND(s, len);
                    if (left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            (size_t)pad > len ? (size_t)pad - len : 0u);
                    }
                }
                break;
            }
            case 'c': {
                if (is_long) {
                    char encoded[MB_LEN_MAX];
                    mbstate_t conversion_state = {0u, 0u};
                    size_t encoded_length;
                    if ((is_long && (is_longlong || is_longdouble || is_short ||
                                     is_char || is_intmax || is_ptrdiff ||
                                     is_size || has_width_modifier)) ||
                        (!is_long && (is_longlong || is_longdouble || is_short ||
                                      is_char || is_intmax || is_ptrdiff ||
                                      is_size || has_width_modifier))) {
                        errno = EINVAL;
                        goto format_error;
                    }
                    encoded_length = wcrtomb(
                        encoded, (wchar_t)RIN_FMT_U(int, wint_t, value_index),
                        &conversion_state);
                    if (encoded_length == (size_t)-1)
                        goto format_error;
                    if (!left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            (size_t)pad > encoded_length
                                ? (size_t)pad - encoded_length : 0u);
                    }
                    _RIN_STDIO_FORMAT_APPEND(encoded, encoded_length);
                    if (left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            (size_t)pad > encoded_length
                                ? (size_t)pad - encoded_length : 0u);
                    }
                } else {
                    int ch;
                    if (is_longlong || is_longdouble || is_short || is_char ||
                        is_intmax || is_ptrdiff || is_size ||
                        has_width_modifier) {
                        errno = EINVAL;
                        goto format_error;
                    }
                    /* %c honors field width; zero padding is ignored. */
                    ch = RIN_FMT_S(int, int, value_index);
                    if (!left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            (size_t)pad > 1u ? (size_t)pad - 1u : 0u);
                    }
                    _RIN_STDIO_FORMAT_PUT(ch);
                    if (left_align) {
                        _RIN_STDIO_FORMAT_REPEAT(' ',
                            (size_t)pad > 1u ? (size_t)pad - 1u : 0u);
                    }
                }
                break;
            }
            case 'C': {
                char encoded[MB_LEN_MAX];
                mbstate_t conversion_state = {0u, 0u};
                size_t encoded_length;
                if (is_longlong || is_longdouble || is_short || is_char ||
                    is_intmax || is_ptrdiff || is_size ||
                    has_width_modifier) {
                    errno = EINVAL;
                    goto format_error;
                }
                encoded_length = wcrtomb(
                    encoded, (wchar_t)RIN_FMT_U(int, wint_t, value_index), &conversion_state);
                if (encoded_length == (size_t)-1)
                    goto format_error;
                if (!left_align) {
                    _RIN_STDIO_FORMAT_REPEAT(' ',
                        (size_t)pad > encoded_length
                            ? (size_t)pad - encoded_length : 0u);
                }
                _RIN_STDIO_FORMAT_APPEND(encoded, encoded_length);
                if (left_align) {
                    _RIN_STDIO_FORMAT_REPEAT(' ',
                        (size_t)pad > encoded_length
                            ? (size_t)pad - encoded_length : 0u);
                }
                break;
            }
            case '%':
                _RIN_STDIO_FORMAT_PUT('%');
                break;
            default:
                errno = EINVAL;
                goto format_error;
        }
        fmt++;
    }
    if (sink.buffer && sink.capacity > 0u) {
        size_t terminator = sink.length < sink.capacity
            ? sink.length : sink.capacity - 1u;
        sink.buffer[terminator] = '\0';
    }
#undef _RIN_STDIO_FORMAT_PUT
#undef _RIN_STDIO_FORMAT_REPEAT
#undef _RIN_STDIO_FORMAT_APPEND
    return (int)sink.length;

format_error:
    if (format_allocation) free(format_allocation);
    if (sink.buffer && sink.capacity > 0u) {
        size_t terminator = sink.length < sink.capacity
            ? sink.length : sink.capacity - 1u;
        sink.buffer[terminator] = '\0';
    }
#undef _RIN_STDIO_FORMAT_PUT
#undef _RIN_STDIO_FORMAT_REPEAT
#undef _RIN_STDIO_FORMAT_APPEND
    return -1;
}

_STDIO_PRINTF_FN int snprintf(char* buf, size_t size, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

_STDIO_PRINTF_FN int sprintf(char* buf, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, (size_t)-1, fmt, ap);
    va_end(ap);
    return n;
}

_STDIO_PRINTF_FN int vsprintf(char* buf, const char* fmt, va_list ap) {
    return vsnprintf(buf, (size_t)-1, fmt, ap);
}

static inline int _rin_stdio_vformat_write(FILE* stream, const char* fmt,
                                           va_list ap) {
    va_list copy;
    int required;
    int written;
    char* buffer;
    size_t capacity;

    if (!stream || !fmt) {
        errno = EINVAL;
        return -1;
    }
    va_copy(copy, ap);
    required = vsnprintf((char*)0, 0u, fmt, copy);
    va_end(copy);
    if (required < 0) return -1;
    if ((size_t)required >= (size_t)-1) {
        errno = EOVERFLOW;
        return -1;
    }
    capacity = (size_t)required + 1u;
    buffer = (char*)malloc(capacity);
    if (!buffer) {
        errno = ENOMEM;
        return -1;
    }
    va_copy(copy, ap);
    written = vsnprintf(buffer, capacity, fmt, copy);
    va_end(copy);
    if (written < 0 || written != required) {
        free(buffer);
        if (written >= 0) errno = EINVAL;
        return -1;
    }
    if (_rin_stdio_write_all(stream, buffer, (size_t)written) != 0) {
        free(buffer);
        return -1;
    }
    free(buffer);
    return written;
}

_STDIO_PRINTF_FN int vprintf(const char* fmt, va_list ap) {
    return _rin_stdio_vformat_write(stdout, fmt, ap);
}

_STDIO_PRINTF_FN int printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}

_STDIO_PRINTF_FN int vfprintf(FILE* stream, const char* fmt, va_list ap) {
    return _rin_stdio_vformat_write(stream, fmt, ap);
}

_STDIO_PRINTF_FN int fprintf(FILE* stream, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(stream, fmt, ap);
    va_end(ap);
    return n;
}
#endif /* !sprintf || _STDIO_GLOBAL_IMPL */

/* POSIX formatted-allocation helpers.  Size the allocation from the formatter's
 * required-length result and preserve the caller's va_list with va_copy. */
#if !defined(vasprintf) || defined(_STDIO_GLOBAL_IMPL)
_STDIO_PRINTF_FN int vasprintf(char** result, const char* fmt, va_list ap) {
    size_t capacity;
    va_list copy;
    int required;
    int written;
    char* buffer;
    if (!result || !fmt) {
        errno = EINVAL;
        return -1;
    }
    *result = (char*)0;
    va_copy(copy, ap);
    required = vsnprintf((char*)0, 0u, fmt, copy);
    va_end(copy);
    if (required < 0) return -1;
    if ((size_t)required >= (size_t)-1) {
        errno = EOVERFLOW;
        return -1;
    }
    capacity = (size_t)required + 1u;
    buffer = (char*)malloc(capacity);
    if (!buffer) {
        errno = ENOMEM;
        return -1;
    }
    va_copy(copy, ap);
    written = vsnprintf(buffer, capacity, fmt, copy);
    va_end(copy);
    if (written < 0 || written != required) {
        free(buffer);
        if (written >= 0) errno = EINVAL;
        return -1;
    }
    *result = buffer;
    return written;
}
#endif /* !vasprintf || _STDIO_GLOBAL_IMPL */

#if !defined(asprintf) || defined(_STDIO_GLOBAL_IMPL)
_STDIO_PRINTF_FN int asprintf(char** result, const char* fmt, ...) {
    va_list ap;
    int written;
    va_start(ap, fmt);
    written = vasprintf(result, fmt, ap);
    va_end(ap);
    return written;
}
#endif /* !asprintf || _STDIO_GLOBAL_IMPL */

/* ═══════════════════════════════════════════════════════════════
 * フォーマット入力
 * ═══════════════════════════════════════════════════════════════*/
#include "stdio_scanf_impl.h"

/* perror - エラーメッセージ出力 */
_RIN_STDIO_API void perror(const char* s) {
    int error_number = errno;
    const char* error_message = strerror(error_number);
    size_t length = 0;
    size_t error_message_length = 0;
    int result = 0;
    while (error_message[error_message_length]) ++error_message_length;
    flockfile(stderr);
    if (s && *s) {
        while (s[length]) ++length;
        if (_rin_stdio_write_all_buffered(stderr, s, length) != 0) result = -1;
        if (_rin_stdio_write_all_buffered(stderr, ": ", 2) != 0) result = -1;
    }
    if (_rin_stdio_write_all_buffered(stderr, error_message,
                                      error_message_length) != 0)
        result = -1;
    if (_rin_stdio_write_all_buffered(stderr, "\n", 1) != 0) result = -1;
    (void)result;
    funlockfile(stderr);
}

/* remove - ファイル削除 */
#if !(defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    !defined(RIN_KERNEL))  /* hosted Windows: host CRT provides remove() */
_RIN_STDIO_API int remove(const char* pathname) {
    intptr_t result = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL1(SYS_UNLINK, (uintptr_t)pathname));
    if (result < 0 && errno == EISDIR) {
        result = _rin_stdio_syscall_result(
            _RIN_STDIO_SYSCALL1(SYS_RMDIR, (uintptr_t)pathname));
    }
    if (result < 0) return -1;
    if (result != 0) {
        errno = EOVERFLOW;
        return -1;
    }
    return 0;
}
#endif /* hosted Windows host-owned remove */

/* rename - ファイル名変更 */
#if !(defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    !defined(RIN_KERNEL))  /* hosted Windows: host CRT provides rename() */
_RIN_STDIO_API int rename(const char* oldpath, const char* newpath) {
    intptr_t result = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL2(SYS_RENAME, (uintptr_t)oldpath,
                            (uintptr_t)newpath));
    if (result < 0) return -1;
    if (result != 0) {
        errno = EOVERFLOW;
        return -1;
    }
    return 0;
}
#endif /* hosted Windows host-owned rename */

/* tmpfile - 一時ファイルを開く */
/* renameat is declared by stdio.h for RinOS user processes. Keep the
 * descriptor-relative operation backed by the native path-at syscall. */
#if !(defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    !defined(RIN_KERNEL))  /* hosted Windows: host CRT owns the path-at names */
_RIN_STDIO_API int renameat(int olddirfd, const char* oldpath, int newdirfd,
                            const char* newpath) {
    return rin_renameat_inline(olddirfd, oldpath, newdirfd, newpath);
}
#endif /* hosted Windows host-owned renameat */

#if !(defined(_WIN32) && defined(__STDC_HOSTED__) && __STDC_HOSTED__ && \
    (!defined(RIN_FREESTANDING) || !(RIN_FREESTANDING)) && \
    !defined(RIN_KERNEL))  /* hosted Windows: host CRT owns the path-at names */
_RIN_STDIO_API int renameat2(int olddirfd, const char* oldpath, int newdirfd,
                             const char* newpath, unsigned int flags) {
    return rin_renameat2_inline(olddirfd, oldpath, newdirfd, newpath, flags);
}
#endif /* hosted Windows host-owned renameat2 */

/* ctermid - 制御端末名 */
_RIN_STDIO_API char* ctermid(char* s) {
    static char name[] = "/dev/tty";
    static const char tty[] = "/dev/tty";
    size_t i;
    if (s == NULL) return name;
    for (i = 0u; i < sizeof(tty); ++i) s[i] = tty[i];
    return s;
}

#if defined(RIN_ENABLE_UNSAFE_LEGACY_STDIO)
/* Unsafe legacy APIs are available only when explicitly enabled in both the
 * consumer and runtime build. The public declarations carry deprecation. */
#if defined(__GNUC__) || defined(__clang__)
#define _RIN_STDIO_UNSAFE_LEGACY_API \
    __attribute__((deprecated("unsafe legacy stdio API; use fgets/tmpfile/mkstemp")))
#elif defined(_MSC_VER)
#define _RIN_STDIO_UNSAFE_LEGACY_API \
    __declspec(deprecated("unsafe legacy stdio API; use fgets/tmpfile/mkstemp"))
#else
#define _RIN_STDIO_UNSAFE_LEGACY_API
#endif
_RIN_STDIO_API _RIN_STDIO_UNSAFE_LEGACY_API char* gets(char* s) {
    char* p = s;
    int c;
    if (!s) {
        errno = EINVAL;
        return NULL;
    }
    for (;;) {
        c = getchar();
        if (c == EOF) {
            if (p == s) return NULL;
            break;
        }
        if (c == '\n') break;
        *p++ = (char)c;
    }
    *p = '\0';
    return s;
}
#endif

static inline int _rin_stdio_vdprintf_write(int fd, const char* data,
                                            size_t length) {
    size_t written = 0u;
    while (written < length) {
        size_t chunk = length - written;
        intptr_t result;
        if (chunk > (size_t)_RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES)
            chunk = (size_t)_RIN_STDIO_MAX_SYSCALL_TRANSFER_BYTES;
        result = _rin_stdio_syscall_result(_RIN_STDIO_SYSCALL3(
            SYS_WRITE, (uintptr_t)fd, (uintptr_t)(data + written),
            (uintptr_t)chunk));
        if (result < 0) return -1;
        if (result == 0 || (uintptr_t)result > (uintptr_t)chunk) {
            errno = EIO;
            return -1;
        }
        written += (size_t)result;
    }
    return 0;
}

/* vdprintf - fdへ書式出力 */
_RIN_STDIO_API int vdprintf(int fd, const char* fmt, va_list ap) {
    va_list copy;
    int required;
    int written;
    char* buffer;
    size_t capacity;
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (!fmt) {
        errno = EINVAL;
        return -1;
    }
    va_copy(copy, ap);
    required = vsnprintf((char*)0, 0u, fmt, copy);
    va_end(copy);
    if (required < 0) return -1;
    if ((size_t)required >= (size_t)-1) {
        errno = EOVERFLOW;
        return -1;
    }
    capacity = (size_t)required + 1u;
    buffer = (char*)malloc(capacity);
    if (!buffer) {
        errno = ENOMEM;
        return -1;
    }
    va_copy(copy, ap);
    written = vsnprintf(buffer, capacity, fmt, copy);
    va_end(copy);
    if (written < 0 || written != required) {
        free(buffer);
        if (written >= 0) errno = EINVAL;
        return -1;
    }
    if (_rin_stdio_vdprintf_write(fd, buffer, (size_t)written) != 0) {
        free(buffer);
        return -1;
    }
    free(buffer);
    return written;
}

/* dprintf - fdへ書式出力 */
_RIN_STDIO_API int dprintf(int fd, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vdprintf(fd, fmt, ap);
    va_end(ap);
    return n;
}

_RIN_STDIO_API FILE* tmpfile(void) {
    char name[] = "/tmp/rinXXXXXX";
    int fd = _rin_mkostemps_internal(name, 0, O_CLOEXEC);
    FILE* stream;
    if (fd < 0) return NULL;
    intptr_t unlink_result = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL1(SYS_UNLINK, (uintptr_t)name));
    if (unlink_result != 0) {
        if (unlink_result > 0) errno = EIO;
        int unlink_error = errno;
        (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)fd);
        errno = unlink_error;
        return NULL;
    }
    stream = fdopen(fd, "w+");
    if (!stream) {
        int fdopen_error = errno;
        (void)_RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)fd);
        errno = fdopen_error;
        return NULL;
    }
    return stream;
}

#if defined(RIN_ENABLE_UNSAFE_LEGACY_STDIO)
/* tmpnam returns an unreserved path and is unsafe for file creation. */
_RIN_STDIO_API _RIN_STDIO_UNSAFE_LEGACY_API char* tmpnam(char* s) {
#if defined(__cplusplus)
    static thread_local char fallback[L_tmpnam];
#else
    static _Thread_local char fallback[L_tmpnam];
#endif
    static const char hex[] = "0123456789abcdef";
    static const char base36[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char generated[L_tmpnam] = "/tmp/";
    char* destination = s != NULL ? s : fallback;
    size_t length = 0u;
    int fd = -1;
    intptr_t result;
    intptr_t process_id;

    /* BATCH41: route through the file syscall layer (a raw _syscall0
     * executes a host syscall instruction under test/UM builds). */
    process_id = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL0((uintptr_t)SYS_GETPID));
    if (process_id < 0) return NULL;
    if ((uint64_t)process_id > UINT32_MAX) {
        errno = EOVERFLOW;
        return NULL;
    }
    for (;;) {
        uint32_t sequence = _rin_stdio_tmpnam_next_sequence();
        uint32_t remaining = sequence;
        if (sequence == UINT32_MAX) {
            errno = EOVERFLOW;
            return NULL;
        }
        for (size_t index = 0u; index < 8u; ++index) {
            const unsigned int shift = (unsigned int)((7u - index) * 4u);
            generated[5u + index] =
                hex[((uint32_t)process_id >> shift) & 0x0fu];
        }
        for (size_t index = 0u; index < 6u; ++index) {
            generated[18u - index] = base36[remaining % 36u];
            remaining /= 36u;
        }
        generated[19] = '\0';
        /* BATCH41: open the candidate through the syscall layer like the
         * rest of this file; a bare open() would bind to whatever open
         * the including TU provides (host open misreads nested flags). */
        fd = (int)_rin_stdio_syscall_result(_RIN_STDIO_SYSCALL3(
            SYS_OPEN, (uintptr_t)generated,
            (uintptr_t)(O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC), 0600u));
        if (fd >= 0) break;
        if (errno != EEXIST) return NULL;
    }
    /* Reserve exclusively while checking the candidate, then remove it before
     * returning.  The monotonically allocated sequence prevents this process
     * from returning an earlier successful name again. */
    result = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL1(SYS_CLOSE, (uintptr_t)fd));
    if (result < 0) {
        int close_error = errno;
        (void)_rin_stdio_syscall_result(
            _RIN_STDIO_SYSCALL1(SYS_UNLINK, (uintptr_t)generated));
        errno = close_error;
        return NULL;
    }
    if (result != 0) {
        errno = EIO;
        (void)_RIN_STDIO_SYSCALL1(SYS_UNLINK, (uintptr_t)generated);
        return NULL;
    }
    result = _rin_stdio_syscall_result(
        _RIN_STDIO_SYSCALL1(SYS_UNLINK, (uintptr_t)generated));
    if (result < 0) return NULL;
    if (result != 0) {
        errno = EIO;
        return NULL;
    }
    while (generated[length] != '\0') ++length;
    if (length + 1u > L_tmpnam) {
        errno = EOVERFLOW;
        return NULL;
    }
    for (size_t index = 0u; index <= length; ++index)
        destination[index] = generated[index];
    return destination;
}
#undef _RIN_STDIO_UNSAFE_LEGACY_API
#endif

#endif /* !MIDL_PASS */

#ifdef __cplusplus
}
#endif

#if defined(__RIN_FILE_OFFSET_BITS64) && !defined(MIDL_PASS)
#define fseeko fseeko64
#define ftello ftello64
#endif

#undef _RIN_STDIO_API
#undef _RIN_STDIO_INTERNAL
#endif /* _RIN_STDIO_IMPL_H */
