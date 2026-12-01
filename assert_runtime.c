/* SPDX-License-Identifier: MIT */
/* Runtime owner of assert(): the failure report and termination for the RinOS
 * assert.h. The message goes to the platform log, then abort() raises SIGABRT,
 * so a failed assertion ends the process the same way as any other abort. */

#include "assert.h"
#include "stdlib.h"

/* Provided by the platform runtime (kernel or user log sink). */
extern void rin_log(const char* message);

static size_t assert_append(char* out, size_t capacity, size_t length,
                            const char* text) {
    size_t index = 0u;
    while (text[index] != '\0' && length + 1u < capacity)
        out[length++] = text[index++];
    out[length] = '\0';
    return length;
}

static size_t assert_append_decimal(char* out, size_t capacity, size_t length,
                                    unsigned int value) {
    char digits[12];
    size_t count = 0u;
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    while (count != 0u && length + 1u < capacity)
        out[length++] = digits[--count];
    out[length] = '\0';
    return length;
}

/* Formats the failure report into out (always NUL-terminated, never overrun)
 * and returns its length. Exported so the report format is testable without
 * terminating the process. */
size_t rin_assert_format_report(char* out, size_t capacity, const char* expr,
                                const char* file, int line) {
    size_t length = 0u;
    if (capacity == 0u) return 0u;
    out[0] = '\0';
    length = assert_append(out, capacity, length, "assertion failed: ");
    length = assert_append(out, capacity, length, expr ? expr : "?");
    length = assert_append(out, capacity, length, " (");
    length = assert_append(out, capacity, length, file ? file : "?");
    length = assert_append(out, capacity, length, ":");
    length = assert_append_decimal(out, capacity, length,
                                   line < 0 ? 0u : (unsigned int)line);
    return assert_append(out, capacity, length, ")\n");
}

void __assert_fail(const char* expr, const char* file, int line) {
    /* The report is bounded: a long expression or path is truncated, never
     * overrun, because assert may fire while the heap is unusable. */
    char message[512];
    (void)rin_assert_format_report(message, sizeof(message), expr, file, line);
    rin_log(message);
    abort();
}
