/* SPDX-License-Identifier: MIT */
/* RFC 6724 destination address selection (default policy table).
 *
 * Pure ordering over caller-supplied destination/source facts: the caller
 * owns route and source selection, and passes for each destination whether
 * it is usable, the source address chosen for it, and whether that source is
 * deprecated.  IPv4 addresses are represented as IPv4-mapped IPv6 (RFC 4291)
 * so one policy table covers both families.  The sort is stable: candidates
 * that the rules do not distinguish keep their resolver order. */

#ifndef RIN_INTERNAL_RFC6724_H
#define RIN_INTERNAL_RFC6724_H

#include <stddef.h>
#include <stdint.h>

#define RIN_RFC6724_MAX_CANDIDATES 64u

typedef struct RinRfc6724Candidate {
    uint8_t address[16];
    int usable;            /* rule 1: a destination with no route is last */
    int has_source;        /* 0 when source selection failed: unusable */
    uint8_t source[16];
    int source_deprecated; /* rule 3 */
    uint32_t original_index;
} RinRfc6724Candidate;

typedef struct RinRfc6724PolicyEntry {
    uint8_t prefix[16];
    unsigned int prefix_length;
    int precedence;
    int label;
} RinRfc6724PolicyEntry;

/* RFC 6724 section 2.1 default policy table. */
static const RinRfc6724PolicyEntry rin_rfc6724_policy[] = {
    { {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}, 128, 50, 0 },   /* ::1/128 */
    { {0}, 0, 40, 1 },                                     /* ::/0 */
    { {0,0,0,0,0,0,0,0,0,0,0xff,0xff,0,0,0,0}, 96, 35, 4 }, /* ::ffff:0:0/96 */
    { {0x20,0x02}, 16, 30, 2 },                            /* 2002::/16 */
    { {0x20,0x01,0,0}, 32, 5, 5 },                         /* 2001::/32 */
    { {0xfc}, 7, 3, 13 },                                  /* fc00::/7 */
    { {0}, 96, 1, 3 },                                     /* ::/96 */
    { {0xfe,0xc0}, 10, 1, 11 },                            /* fec0::/10 */
    { {0x3f,0xfe}, 16, 1, 12 }                             /* 3ffe::/16 */
};

/* A policy table is the RFC 6724 section 2.1 table or a configured override
 * (for example one loaded from gai.conf-style settings). Lookup always
 * selects the longest matching prefix, so entry order does not matter. */
typedef struct RinRfc6724Policy {
    const RinRfc6724PolicyEntry* entries;
    size_t count;
} RinRfc6724Policy;

static const RinRfc6724Policy rin_rfc6724_default_policy = {
    rin_rfc6724_policy,
    sizeof(rin_rfc6724_policy) / sizeof(rin_rfc6724_policy[0])
};

static inline int rin_rfc6724_prefix_match(const uint8_t* a, const uint8_t* b,
                                           unsigned int bits)
{
    unsigned int whole = bits / 8u;
    unsigned int rest = bits % 8u;
    unsigned int index;
    for (index = 0u; index < whole; ++index)
        if (a[index] != b[index]) return 0;
    if (rest != 0u) {
        uint8_t mask = (uint8_t)(0xffu << (8u - rest));
        if ((a[whole] & mask) != (b[whole] & mask)) return 0;
    }
    return 1;
}

static inline unsigned int rin_rfc6724_common_prefix(const uint8_t* a,
                                                     const uint8_t* b)
{
    unsigned int bits = 0u;
    unsigned int index;
    for (index = 0u; index < 16u; ++index) {
        uint8_t diff = (uint8_t)(a[index] ^ b[index]);
        if (diff == 0u) {
            bits += 8u;
            continue;
        }
        while ((diff & 0x80u) == 0u) {
            ++bits;
            diff = (uint8_t)(diff << 1);
        }
        break;
    }
    return bits;
}

static inline int rin_rfc6724_is_ipv4_mapped(const uint8_t* address)
{
    static const uint8_t prefix[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    return rin_rfc6724_prefix_match(address, prefix, 96u);
}

/* Scope values from RFC 6724 section 3.1.  IPv4 loopback and link-local are
 * link-local scope; all other IPv4 addresses are global. */
static inline int rin_rfc6724_scope(const uint8_t* address)
{
    static const uint8_t loopback[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    static const uint8_t link_local[2] = {0xfe, 0x80};
    static const uint8_t site_local[2] = {0xfe, 0xc0};
    if (rin_rfc6724_is_ipv4_mapped(address)) {
        if (address[12] == 127u) return 2;
        if (address[12] == 169u && address[13] == 254u) return 2;
        return 14;
    }
    if (rin_rfc6724_prefix_match(address, loopback, 128u)) return 2;
    if (rin_rfc6724_prefix_match(address, link_local, 10u)) return 2;
    if (rin_rfc6724_prefix_match(address, site_local, 10u)) return 5;
    if (address[0] == 0xffu) return address[1] & 0x0fu;
    return 14;
}

static inline const RinRfc6724PolicyEntry* rin_rfc6724_policy_entry_in(
    const RinRfc6724Policy* policy, const uint8_t* address)
{
    const RinRfc6724PolicyEntry* best = NULL;
    size_t index;
    if (policy == NULL || policy->entries == NULL) return NULL;
    for (index = 0u; index < policy->count; ++index) {
        const RinRfc6724PolicyEntry* entry = &policy->entries[index];
        if (!rin_rfc6724_prefix_match(address, entry->prefix,
                                      entry->prefix_length))
            continue;
        if (best == NULL || entry->prefix_length > best->prefix_length)
            best = entry;
    }
    return best;
}

static inline const RinRfc6724PolicyEntry* rin_rfc6724_policy_entry(
    const uint8_t* address)
{
    return rin_rfc6724_policy_entry_in(&rin_rfc6724_default_policy, address);
}

static inline int rin_rfc6724_precedence_in(const RinRfc6724Policy* policy,
                                            const uint8_t* address)
{
    const RinRfc6724PolicyEntry* entry =
        rin_rfc6724_policy_entry_in(policy, address);
    return entry ? entry->precedence : 0;
}

static inline int rin_rfc6724_precedence(const uint8_t* address)
{
    return rin_rfc6724_precedence_in(&rin_rfc6724_default_policy, address);
}

static inline int rin_rfc6724_label_in(const RinRfc6724Policy* policy,
                                       const uint8_t* address)
{
    const RinRfc6724PolicyEntry* entry =
        rin_rfc6724_policy_entry_in(policy, address);
    return entry ? entry->label : 0;
}

static inline int rin_rfc6724_label(const uint8_t* address)
{
    return rin_rfc6724_label_in(&rin_rfc6724_default_policy, address);
}

/* Negative when `a` is preferred over `b`, positive when `b` is preferred,
 * zero when the RFC 6724 rules do not distinguish them. */
static inline int rin_rfc6724_compare_in(const RinRfc6724Policy* policy,
                                         const RinRfc6724Candidate* a,
                                         const RinRfc6724Candidate* b)
{
    int a_scope;
    int b_scope;
    int a_match;
    int b_match;
    int a_label_match;
    int b_label_match;
    int a_prec;
    int b_prec;
    unsigned int a_common;
    unsigned int b_common;

    /* Rule 1: avoid unusable destinations (no route, or no source). */
    int a_ok = a->usable && a->has_source;
    int b_ok = b->usable && b->has_source;
    if (a_ok != b_ok) return a_ok ? -1 : 1;
    if (!a_ok) return 0;

    a_scope = rin_rfc6724_scope(a->address);
    b_scope = rin_rfc6724_scope(b->address);
    /* Rule 2: prefer a destination whose scope matches its source. */
    a_match = rin_rfc6724_scope(a->source) == a_scope;
    b_match = rin_rfc6724_scope(b->source) == b_scope;
    if (a_match != b_match) return a_match ? -1 : 1;
    /* Rule 3: avoid deprecated sources. */
    if (a->source_deprecated != b->source_deprecated)
        return a->source_deprecated ? 1 : -1;
    /* Rule 5: prefer matching labels. */
    a_label_match = rin_rfc6724_label_in(policy, a->source) ==
                    rin_rfc6724_label_in(policy, a->address);
    b_label_match = rin_rfc6724_label_in(policy, b->source) ==
                    rin_rfc6724_label_in(policy, b->address);
    if (a_label_match != b_label_match) return a_label_match ? -1 : 1;
    /* Rule 6: prefer higher precedence. */
    a_prec = rin_rfc6724_precedence_in(policy, a->address);
    b_prec = rin_rfc6724_precedence_in(policy, b->address);
    if (a_prec != b_prec) return a_prec > b_prec ? -1 : 1;
    /* Rule 8: prefer smaller scope. */
    if (a_scope != b_scope) return a_scope < b_scope ? -1 : 1;
    /* Rule 9: prefer the longer common prefix with the source. */
    a_common = rin_rfc6724_common_prefix(a->source, a->address);
    b_common = rin_rfc6724_common_prefix(b->source, b->address);
    if (a_common != b_common) return a_common > b_common ? -1 : 1;
    return 0;
}

static inline int rin_rfc6724_compare(const RinRfc6724Candidate* a,
                                      const RinRfc6724Candidate* b)
{
    return rin_rfc6724_compare_in(&rin_rfc6724_default_policy, a, b);
}

/* Stable insertion sort; the original index breaks ties so that the
 * resolver order is kept whenever the rules do not decide. */
static inline void rin_rfc6724_sort_in(const RinRfc6724Policy* policy,
                                       RinRfc6724Candidate* items,
                                       size_t count)
{
    size_t index;
    for (index = 1u; index < count; ++index) {
        RinRfc6724Candidate current = items[index];
        size_t position = index;
        while (position > 0u) {
            RinRfc6724Candidate* prior = &items[position - 1u];
            int order = rin_rfc6724_compare_in(policy, &current, prior);
            if (order > 0 ||
                (order == 0 && current.original_index >= prior->original_index))
                break;
            items[position] = *prior;
            --position;
        }
        items[position] = current;
    }
}

static inline void rin_rfc6724_sort(RinRfc6724Candidate* items, size_t count)
{
    rin_rfc6724_sort_in(&rin_rfc6724_default_policy, items, count);
}

/* ---- gai.conf-style policy overrides ------------------------------------
 *
 * Accepts the glibc-compatible subset used for RFC 6724 tuning:
 *     label <prefix>/<len> <value>
 *     precedence <prefix>/<len> <value>
 * Blank lines and lines starting with '#' are ignored; other keywords
 * (scopev4, reload, ...) are skipped.  A malformed line for a known keyword
 * rejects the whole file, so the caller keeps the RFC 6724 default table
 * (fail-closed).  A prefix the defaults do not contain inherits the field it
 * does not set from its longest matching default entry, and entries for the
 * same prefix are merged, so each line only changes the field it names. */

static inline int rin_rfc6724_ipv6_hex_group(const char* text, size_t length,
                                             uint16_t* out)
{
    uint32_t value = 0u;
    size_t index;
    if (length == 0u || length > 4u) return 0;
    for (index = 0u; index < length; ++index) {
        char digit = text[index];
        uint32_t nibble;
        if (digit >= '0' && digit <= '9') nibble = (uint32_t)(digit - '0');
        else if (digit >= 'a' && digit <= 'f') nibble = (uint32_t)(digit - 'a' + 10);
        else if (digit >= 'A' && digit <= 'F') nibble = (uint32_t)(digit - 'A' + 10);
        else return 0;
        value = (value << 4) | nibble;
    }
    *out = (uint16_t)value;
    return 1;
}

static inline int rin_rfc6724_ipv4_quad(const char* text, size_t length,
                                        uint8_t out[4])
{
    size_t index = 0u;
    int octet;
    for (octet = 0; octet < 4; ++octet) {
        uint32_t value = 0u;
        size_t digits = 0u;
        while (index < length && text[index] >= '0' && text[index] <= '9') {
            value = value * 10u + (uint32_t)(text[index] - '0');
            if (value > 255u) return 0;
            ++index;
            ++digits;
        }
        if (digits == 0u) return 0;
        if (octet < 3) {
            if (index >= length || text[index] != '.') return 0;
            ++index;
        }
        out[octet] = (uint8_t)value;
    }
    return index == length;
}

static inline int rin_rfc6724_has_dot(const char* text, size_t length)
{
    size_t index;
    for (index = 0u; index < length; ++index)
        if (text[index] == '.') return 1;
    return 0;
}

/* Compares the leading `bits` of two already-masked prefixes. */
static inline int rin_rfc6724_prefix_same(const uint8_t* a, const uint8_t* b,
                                          unsigned int bits)
{
    size_t index;
    for (index = 0u; index < 16u; ++index) {
        unsigned int covered = bits >= (index + 1u) * 8u
            ? 8u : (bits > index * 8u ? bits - index * 8u : 0u);
        uint8_t mask = covered == 0u ? 0u : (uint8_t)(0xffu << (8u - covered));
        if ((a[index] & mask) != (b[index] & mask)) return 0;
    }
    return 1;
}

/* Parses one side of an IPv6 text address: colon-separated hex groups, and
 * optionally a dotted IPv4 quad as the final token (two groups).  Returns the
 * number of 16-bit groups written, or -1 when the text is malformed. */
static inline int rin_rfc6724_parse_ipv6_side(const char* text, size_t length,
                                              int allow_ipv4_tail,
                                              uint16_t* groups, int capacity)
{
    int count = 0;
    size_t start = 0u;
    if (length == 0u) return 0;
    for (;;) {
        size_t end = start;
        size_t token_length;
        int last;
        while (end < length && text[end] != ':') ++end;
        token_length = end - start;
        last = end == length;
        if (token_length == 0u) return -1;
        if (rin_rfc6724_has_dot(text + start, token_length)) {
            uint8_t quad[4];
            if (!allow_ipv4_tail || !last) return -1;
            if (!rin_rfc6724_ipv4_quad(text + start, token_length, quad))
                return -1;
            if (count + 2 > capacity) return -1;
            groups[count++] = (uint16_t)((quad[0] << 8) | quad[1]);
            groups[count++] = (uint16_t)((quad[2] << 8) | quad[3]);
            return count;
        }
        if (count >= capacity) return -1;
        if (!rin_rfc6724_ipv6_hex_group(text + start, token_length,
                                        &groups[count]))
            return -1;
        ++count;
        if (last) return count;
        start = end + 1u;
        if (start == length) return -1; /* trailing single ':' */
    }
}

/* Parses an IPv6 text address with optional "::" and dotted IPv4 tail. */
static inline int rin_rfc6724_parse_ipv6(const char* text, size_t length,
                                         uint8_t out[16])
{
    uint16_t head[8];
    uint16_t tail[8];
    int head_count = 0;
    int tail_count = 0;
    size_t gap = length;
    size_t index;
    int position;

    if (length == 0u || length > 45u) return 0;
    for (index = 0u; index + 1u < length; ++index) {
        if (text[index] == ':' && text[index + 1u] == ':') {
            gap = index;
            break;
        }
    }
    if (gap == length) {
        head_count = rin_rfc6724_parse_ipv6_side(text, length, 1, head, 8);
        if (head_count != 8) return 0;
    } else {
        /* A second "::" anywhere in the tail is malformed. */
        for (index = gap + 2u; index + 1u < length; ++index) {
            if (text[index] == ':' && text[index + 1u] == ':') return 0;
        }
        head_count = rin_rfc6724_parse_ipv6_side(text, gap, 0, head, 8);
        if (head_count < 0) return 0;
        if (gap + 2u < length) {
            tail_count = rin_rfc6724_parse_ipv6_side(text + gap + 2u,
                                                     length - gap - 2u, 1,
                                                     tail, 8);
            if (tail_count < 0) return 0;
        }
        /* "::" must stand for at least one zero group. */
        if (head_count + tail_count >= 8) return 0;
    }
    for (position = 0; position < 8; ++position) {
        uint16_t value = 0u;
        if (position < head_count) {
            value = head[position];
        } else if (position >= 8 - tail_count) {
            value = tail[position - (8 - tail_count)];
        }
        out[position * 2] = (uint8_t)(value >> 8);
        out[position * 2 + 1] = (uint8_t)(value & 0xffu);
    }
    return 1;
}

/* Returns the offset of the "/", or length when absent. */
static inline size_t rin_rfc6724_find_slash(const char* text, size_t length)
{
    size_t index;
    for (index = 0u; index < length; ++index)
        if (text[index] == '/') return index;
    return length;
}

static inline int rin_rfc6724_parse_decimal(const char* text, size_t length,
                                            unsigned int maximum,
                                            unsigned int* out)
{
    unsigned int value = 0u;
    size_t index;
    if (length == 0u) return 0;
    for (index = 0u; index < length; ++index) {
        if (text[index] < '0' || text[index] > '9') return 0;
        value = value * 10u + (unsigned int)(text[index] - '0');
        if (value > maximum) return 0;
    }
    *out = value;
    return 1;
}

/* Parses "<ipv6>/<len>" into a 16-byte prefix with its length. */
static inline int rin_rfc6724_parse_prefix(const char* text, size_t length,
                                           uint8_t prefix[16],
                                           unsigned int* prefix_length)
{
    size_t slash = rin_rfc6724_find_slash(text, length);
    size_t index;
    if (slash == length) return 0;
    if (!rin_rfc6724_parse_ipv6(text, slash, prefix)) return 0;
    if (!rin_rfc6724_parse_decimal(text + slash + 1u, length - slash - 1u,
                                   128u, prefix_length))
        return 0;
    /* Bits past the prefix length are not part of the match: clear them. */
    for (index = 0u; index < 16u; ++index) {
        unsigned int bits = *prefix_length >= (index + 1u) * 8u
            ? 8u
            : (*prefix_length > index * 8u ? *prefix_length - index * 8u : 0u);
        uint8_t mask = bits == 0u ? 0u
                                  : (uint8_t)(0xffu << (8u - bits));
        prefix[index] &= mask;
    }
    return 1;
}

static inline size_t rin_rfc6724_token_end(const char* text, size_t length,
                                           size_t start)
{
    size_t end = start;
    while (end < length && text[end] != ' ' && text[end] != '\t' &&
           text[end] != '\r')
        ++end;
    return end;
}

static inline size_t rin_rfc6724_skip_blanks(const char* text, size_t length,
                                             size_t index)
{
    while (index < length && (text[index] == ' ' || text[index] == '\t' ||
                              text[index] == '\r'))
        ++index;
    return index;
}

static inline int rin_rfc6724_keyword_is(const char* text, size_t length,
                                         const char* keyword)
{
    size_t index = 0u;
    while (index < length && keyword[index] != '\0') {
        if (text[index] != keyword[index]) return 0;
        ++index;
    }
    return index == length && keyword[index] == '\0';
}

/* Builds the effective policy table from gai.conf-style text.  `storage`
 * must hold the default table plus one entry per distinct overridden prefix
 * (capacity counts entries).  Returns 1 and sets *out on success.  Returns 0
 * on a malformed line for a known keyword or on capacity exhaustion; the
 * caller then keeps the RFC 6724 default policy. */
static inline int rin_rfc6724_parse_gai_conf(const char* text, size_t length,
                                             RinRfc6724PolicyEntry* storage,
                                             size_t capacity,
                                             RinRfc6724Policy* out)
{
    size_t count = rin_rfc6724_default_policy.count;
    size_t index;
    size_t line = 0u;

    if (capacity < count) return 0;
    for (index = 0u; index < count; ++index)
        storage[index] = rin_rfc6724_default_policy.entries[index];

    while (line < length) {
        size_t end = line;
        size_t cursor;
        size_t key_end;
        size_t prefix_start;
        size_t prefix_end;
        size_t value_start;
        size_t value_end;
        unsigned int value;
        uint8_t prefix[16];
        unsigned int prefix_length;
        size_t slot;
        int is_label;
        int known;
        size_t trailing;
        const RinRfc6724PolicyEntry* inherited;

        while (end < length && text[end] != '\n') ++end;
        cursor = rin_rfc6724_skip_blanks(text, end, line);
        if (cursor == end || text[cursor] == '#') {
            line = end + 1u;
            continue;
        }
        key_end = rin_rfc6724_token_end(text, end, cursor);
        is_label = rin_rfc6724_keyword_is(text + cursor, key_end - cursor, "label");
        known = is_label ||
                rin_rfc6724_keyword_is(text + cursor, key_end - cursor,
                                       "precedence");
        if (!known) {
            /* Unrecognized directives (scopev4, reload, ...) are not used. */
            line = end + 1u;
            continue;
        }
        prefix_start = rin_rfc6724_skip_blanks(text, end, key_end);
        prefix_end = rin_rfc6724_token_end(text, end, prefix_start);
        value_start = rin_rfc6724_skip_blanks(text, end, prefix_end);
        value_end = rin_rfc6724_token_end(text, end, value_start);
        if (prefix_start == prefix_end || value_start == value_end) return 0;
        trailing = rin_rfc6724_skip_blanks(text, end, value_end);
        if (trailing < end && text[trailing] != '#') return 0;
        if (!rin_rfc6724_parse_prefix(text + prefix_start,
                                      prefix_end - prefix_start, prefix,
                                      &prefix_length))
            return 0;
        if (!rin_rfc6724_parse_decimal(text + value_start,
                                       value_end - value_start, 1000u, &value))
            return 0;

        /* Find an existing entry for this exact prefix, else inherit the
         * untouched field from the longest matching default entry. */
        slot = count;
        for (index = 0u; index < count; ++index) {
            if (storage[index].prefix_length == prefix_length &&
                rin_rfc6724_prefix_same(storage[index].prefix, prefix,
                                        prefix_length)) {
                slot = index;
                break;
            }
        }
        if (slot == count) {
            if (count >= capacity) return 0;
            inherited = rin_rfc6724_policy_entry_in(
                &rin_rfc6724_default_policy, prefix);
            storage[count].prefix_length = prefix_length;
            for (index = 0u; index < 16u; ++index)
                storage[count].prefix[index] = prefix[index];
            storage[count].precedence = inherited ? inherited->precedence : 0;
            storage[count].label = inherited ? inherited->label : 0;
            slot = count;
            ++count;
        }
        if (is_label) storage[slot].label = (int)value;
        else storage[slot].precedence = (int)value;
        line = end + 1u;
    }
    out->entries = storage;
    out->count = count;
    return 1;
}

#endif /* RIN_INTERNAL_RFC6724_H */
