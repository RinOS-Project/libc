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

#endif /* RIN_INTERNAL_RFC6724_H */
