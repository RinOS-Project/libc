/* SPDX-License-Identifier: MIT */
/*
 * RinOS libc - shared descriptor-relative path request helpers.
 *
 * fcntl.h and unistd.h both issue RinPathAtCallV1 requests. Hosted builds may
 * replace fcntl.h with the host header, so the request helpers live in this
 * neutral internal header that either owner can include.
 */

#ifndef _RIN_INTERNAL_PATH_AT_REQUEST_H
#define _RIN_INTERNAL_PATH_AT_REQUEST_H

#include "../errno.h"
#include "../sys/syscall.h"
#include <rin/fs/path_at_abi.h>

#ifndef _RIN_FCNTL_PATH_AT_CALL
#define _RIN_FCNTL_PATH_AT_CALL(call) \
    _syscall1((uintptr_t)SYS_PATH_AT, (uintptr_t)(call))
#endif

static inline void _rin_path_at_init(RinPathAtCallV1* call,
                                     unsigned int operation) {
    size_t index;
    for (index = 0u; index < sizeof(*call); ++index)
        ((unsigned char*)call)[index] = 0u;
    call->struct_size = (uint32_t)sizeof(*call);
    call->version = RIN_PATH_AT_CALL_VERSION;
    call->operation = (uint16_t)operation;
    call->dirfd = AT_FDCWD;
    call->secondary_dirfd = AT_FDCWD;
}

static inline intptr_t _rin_path_at_value(RinPathAtCallV1* call) {
    intptr_t result = _RIN_FCNTL_PATH_AT_CALL(call);
    if (result < 0) {
        errno = result >= -4095L ? (int)-result : EIO;
        return -1;
    }
    return result;
}

static inline int _rin_path_at_zero(RinPathAtCallV1* call) {
    intptr_t result = _rin_path_at_value(call);
    if (result < 0) return -1;
    if (result != 0) {
        errno = EIO;
        return -1;
    }
    return 0;
}

#endif /* _RIN_INTERNAL_PATH_AT_REQUEST_H */
