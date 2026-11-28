/* SPDX-License-Identifier: MIT */

#ifndef RIN_LIBC_ACCOUNT_COMPAT_H
#define RIN_LIBC_ACCOUNT_COMPAT_H

/* Preserve an explicit provider selection across header include orders.
 * pwd.h/grp.h use this marker before choosing the hosted account provider. */
#if !defined(RIN_ACCOUNT_CUSTOM_SYSCALL_HOOK) && \
    ((defined(_RIN_CREDENTIAL_SYSCALL1) && \
      !defined(RIN_LIBC_DEFAULT_CREDENTIAL_SYSCALL1)) || \
     (defined(_RIN_ACCOUNT_SYSCALL2) && \
      !defined(RIN_LIBC_DEFAULT_ACCOUNT_SYSCALL2)))
#define RIN_ACCOUNT_CUSTOM_SYSCALL_HOOK 1
#endif

#include "features.h"
#include "errno.h"
#include "stddef.h"
#include "stdint.h"
#include "sys/types.h"
#include "rin/abi.h"
#include "rin/contract_abi.h"
#include "sys/syscall.h"

#define __RIN_CREDENTIALS_VERSION_1 1u
#define __RIN_CREDENTIALS_FLAG_SECURE_EXEC RIN_CREDENTIALS_FLAG_SECURE_EXEC
#define __RIN_CREDENTIALS_FLAGS_ALL RIN_CREDENTIALS_FLAGS_ALL
#define __RIN_CREDENTIALS_MAX_GROUPS 8u
#define __RIN_CREDENTIAL_SET_VERSION 1u
#define __RIN_CREDENTIAL_SET_UID 1u
#define __RIN_CREDENTIAL_SET_GID 2u
#define __RIN_CREDENTIAL_SET_EUID 3u
#define __RIN_CREDENTIAL_SET_EGID 4u
#define __RIN_SUPPLEMENTARY_GROUPS_VERSION 1u
#define __RIN_SUPPLEMENTARY_GROUPS_OPERATION_SET 1u
#define __RIN_SUPPLEMENTARY_GROUPS_USER_VERSION 2u
#define __RIN_SUPPLEMENTARY_GROUPS_OPERATION_GET 2u
#define __RIN_ACCOUNT_QUERY_VERSION 1u
#define __RIN_ACCOUNT_INFO_VERSION 1u
#define __RIN_ACCOUNT_QUERY_BY_UID 1u
#define __RIN_ACCOUNT_QUERY_BY_NAME 2u
#define __RIN_ACCOUNT_QUERY_BY_INDEX 3u
#define __RIN_ACCOUNT_INFO_FLAG_ACTIVE 1u
#define __RIN_ACCOUNT_INFO_FLAG_ADMIN 2u

typedef struct __rin_credentials_v1 {
    uint32_t struct_size;
    uint32_t version;
    uint32_t uid;
    uint32_t gid;
    uint32_t effective_uid;
    uint32_t effective_gid;
    uint32_t groups[__RIN_CREDENTIALS_MAX_GROUPS];
    uint32_t group_count;
    uint32_t umask;
    uint64_t capabilities;
    uint32_t personality;
    uint32_t flags;
    uint64_t reserved[4];
} __rin_credentials_v1;

typedef struct __rin_credential_set_v1 {
    uint32_t struct_size;
    uint16_t version;
    uint16_t operation;
    uint32_t value;
    uint32_t flags;
    uint64_t reserved;
} __rin_credential_set_v1;

typedef struct __rin_supplementary_groups_v1 {
    uint32_t struct_size;
    uint16_t version;
    uint16_t operation;
    uint32_t target_uid;
    uint32_t group_count;
    uint32_t groups[__RIN_CREDENTIALS_MAX_GROUPS];
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved;
} __rin_supplementary_groups_v1;

typedef struct __rin_account_query_v1 {
    uint32_t struct_size;
    uint16_t version;
    uint16_t kind;
    uint32_t uid;
    uint32_t flags;
    uint8_t name[32];
    uint64_t reserved;
} __rin_account_query_v1;

typedef struct __rin_account_info_v1 {
    uint32_t struct_size;
    uint16_t version;
    uint16_t flags;
    uint32_t uid;
    uint32_t gid;
    uint32_t role;
    uint32_t reserved0;
    uint8_t name[32];
    uint8_t display_name[32];
    uint8_t home_dir[256];
    uint8_t shell[64];
    uint64_t reserved[4];
} __rin_account_info_v1;

typedef RinGroupQueryV1 __rin_group_query_v1;
typedef RinGroupInfoV1 __rin_group_info_v1;
typedef RinGroupManageV1 __rin_group_manage_v1;

#ifndef MIDL_PASS
#include "internal/user_snapshot.h"

#if defined(__cplusplus)
static_assert(sizeof(__rin_credentials_v1) == 112,
              "credential wire layout changed");
static_assert(sizeof(__rin_credential_set_v1) == 24,
              "credential-set wire layout changed");
static_assert(sizeof(__rin_supplementary_groups_v1) == 64,
              "supplementary-groups wire layout changed");
static_assert(sizeof(__rin_account_query_v1) == 56,
              "account-query wire layout changed");
static_assert(sizeof(__rin_account_info_v1) == 440,
              "account-info wire layout changed");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(__rin_credentials_v1) == 112,
               "credential wire layout changed");
_Static_assert(sizeof(__rin_credential_set_v1) == 24,
               "credential-set wire layout changed");
_Static_assert(sizeof(__rin_supplementary_groups_v1) == 64,
               "supplementary-groups wire layout changed");
_Static_assert(sizeof(__rin_account_query_v1) == 56,
               "account-query wire layout changed");
_Static_assert(sizeof(__rin_account_info_v1) == 440,
               "account-info wire layout changed");
#endif

#ifndef _RIN_CREDENTIAL_SYSCALL1
#define RIN_LIBC_DEFAULT_CREDENTIAL_SYSCALL1 1
#define _RIN_CREDENTIAL_SYSCALL1(number, argument) \
    _syscall1((uintptr_t)(number), (uintptr_t)(argument))
#endif

#ifndef _RIN_ACCOUNT_SYSCALL2
#define RIN_LIBC_DEFAULT_ACCOUNT_SYSCALL2 1
#define _RIN_ACCOUNT_SYSCALL2(number, argument1, argument2) \
    _syscall2((uintptr_t)(number), (uintptr_t)(argument1), \
              (uintptr_t)(argument2))
#endif

static inline int __rin_account_string_terminated(const uint8_t* value,
                                                  size_t capacity)
{
    size_t index;
    if (!value || capacity == 0u || value[0] == 0u) return 0;
    for (index = 0u; index < capacity; ++index) {
        if (value[index] == 0u) return 1;
    }
    return 0;
}

static inline int __rin_account_errno(intptr_t result)
{
    uintptr_t error;
    if (result == 0) return 0;
    if (result > 0) return EIO;
    error = (uintptr_t)0 - (uintptr_t)result;
    return error > 4095u ? EIO : (int)error;
}

static inline int __rin_group_count_result(intptr_t result)
{
    if (result < 0) {
        errno = __rin_account_errno(result);
        return -1;
    }
    if ((uint64_t)result > INT32_MAX) {
        errno = EIO;
        return -1;
    }
    return (int)result;
}

static inline void __rin_account_zero(void* value, size_t size);

static inline int __rin_getgroups_checked(int size, gid_t list[])
{
    RinSupplementaryGroupsUserV2 request;
    intptr_t result;
    uint32_t index;
    if (size < 0) {
        errno = EINVAL;
        return -1;
    }
    if (size != 0 && !list) {
        errno = EFAULT;
        return -1;
    }
    __rin_account_zero(&request, sizeof(request));
    request.struct_size = sizeof(request);
    request.version = __RIN_SUPPLEMENTARY_GROUPS_USER_VERSION;
    request.operation = __RIN_SUPPLEMENTARY_GROUPS_OPERATION_GET;
    request.group_count = (uint32_t)size;
    request.groups_address = (uint64_t)(uintptr_t)list;
    result = _RIN_CREDENTIAL_SYSCALL1(RIN_SYS_CREDENTIAL_GROUPS_SET,
                                     &request);
    if (result < 0) {
        errno = __rin_account_errno(result);
        return -1;
    }
    if ((uint64_t)result > __RIN_CREDENTIALS_MAX_GROUPS ||
        (size != 0 && result > size)) {
        errno = EIO;
        return -1;
    }
    for (index = 0u; size != 0 && index < (uint32_t)result; ++index) {
        uint32_t prior;
        for (prior = 0u; prior < index; ++prior) {
            if ((uint32_t)list[prior] == (uint32_t)list[index]) {
                errno = EIO;
                return -1;
            }
        }
    }
    return (int)result;
}

static inline void __rin_account_zero(void* value, size_t size)
{
    uint8_t* bytes = (uint8_t*)value;
    size_t index;
    for (index = 0u; index < size; ++index) bytes[index] = 0u;
}

static inline int __rin_credentials_get(__rin_credentials_v1* credentials)
{
    uint32_t left;
    uint32_t right;
    int error;
    if (!credentials) return EFAULT;
    __rin_account_zero(credentials, sizeof(*credentials));
    credentials->struct_size = sizeof(*credentials);
    credentials->version = __RIN_CREDENTIALS_VERSION_1;
    error = __rin_account_errno(_RIN_CREDENTIAL_SYSCALL1(
        RIN_SYS_CREDENTIALS_GET, credentials));
    if (error != 0) return error;
    if (credentials->struct_size != sizeof(*credentials) ||
        credentials->version != __RIN_CREDENTIALS_VERSION_1 ||
        credentials->group_count > __RIN_CREDENTIALS_MAX_GROUPS ||
        credentials->personality > 3u ||
        (credentials->flags & ~__RIN_CREDENTIALS_FLAGS_ALL) != 0u) {
        return EIO;
    }
    for (left = 0u; left < credentials->group_count; ++left) {
        for (right = left + 1u; right < credentials->group_count; ++right) {
            if (credentials->groups[left] == credentials->groups[right])
                return EIO;
        }
    }
    for (left = credentials->group_count;
         left < __RIN_CREDENTIALS_MAX_GROUPS; ++left) {
        if (credentials->groups[left] != 0u) return EIO;
    }
    for (left = 0u; left < 4u; ++left) {
        if (credentials->reserved[left] != 0u) return EIO;
    }
    return 0;
}

#if defined(_RIN_USE_GNU_RESID)
static inline int __rin_getres_ids(uint32_t kind, uint64_t real_output,
                                   uint64_t effective_output,
                                   uint64_t saved_output)
{
    RinCredentialGetResV1 query;
    int error;
    __rin_account_zero(&query, sizeof(query));
    query.struct_size = sizeof(query);
    query.version = RIN_CREDENTIAL_GETRES_VERSION_1;
    query.kind = kind;
    query.real_id_output = real_output;
    query.effective_id_output = effective_output;
    query.saved_id_output = saved_output;
    error = __rin_account_errno(_RIN_CREDENTIAL_SYSCALL1(
        RIN_SYS_CREDENTIALS_GETRES, &query));
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}

static inline int getresuid(uid_t* real_uid, uid_t* effective_uid,
                            uid_t* saved_uid)
{
    return __rin_getres_ids(RIN_CREDENTIAL_GETRES_KIND_UID,
        (uint64_t)(uintptr_t)real_uid,
        (uint64_t)(uintptr_t)effective_uid,
        (uint64_t)(uintptr_t)saved_uid);
}

static inline int getresgid(gid_t* real_gid, gid_t* effective_gid,
                            gid_t* saved_gid)
{
    return __rin_getres_ids(RIN_CREDENTIAL_GETRES_KIND_GID,
        (uint64_t)(uintptr_t)real_gid,
        (uint64_t)(uintptr_t)effective_gid,
        (uint64_t)(uintptr_t)saved_gid);
}
#endif /* _RIN_USE_GNU_RESID */

static inline int __rin_account_validate_info(const __rin_account_info_v1* info)
{
    const uint16_t allowed_flags = __RIN_ACCOUNT_INFO_FLAG_ACTIVE |
        __RIN_ACCOUNT_INFO_FLAG_ADMIN;
    size_t index;
    if (!info || info->struct_size != sizeof(*info) ||
        info->version != __RIN_ACCOUNT_INFO_VERSION ||
        (info->flags & (uint16_t)~allowed_flags) != 0u ||
        info->reserved0 != 0u ||
        !__rin_account_string_terminated(info->name, sizeof(info->name)) ||
        !__rin_account_string_terminated(info->display_name,
                                         sizeof(info->display_name)) ||
        !__rin_account_string_terminated(info->home_dir,
                                         sizeof(info->home_dir)) ||
        !__rin_account_string_terminated(info->shell,
                                         sizeof(info->shell))) {
        return EIO;
    }
    for (index = 0u; index < 4u; ++index) {
        if (info->reserved[index] != 0u) return EIO;
    }
    return 0;
}

static inline int __rin_account_query(uint16_t kind, uint32_t uid,
                                      const char* name,
                                      __rin_account_info_v1* info)
{
    __rin_account_query_v1 query;
    char name_snapshot[sizeof(query.name)];
    size_t index = 0u;
    intptr_t result;
    int error;
    if (!info) return EFAULT;
    __rin_account_zero(&query, sizeof(query));
    query.struct_size = sizeof(query);
    query.version = __RIN_ACCOUNT_QUERY_VERSION;
    query.kind = kind;
    query.uid = uid;
    if (kind == __RIN_ACCOUNT_QUERY_BY_NAME) {
        if (!name) return EINVAL;
        if (__rin_user_snapshot_string(name, name_snapshot,
                                       sizeof(name_snapshot)) != 0) {
            error = errno;
            return error == ENAMETOOLONG ? EINVAL : error;
        }
        if (name_snapshot[0] == '\0') return EINVAL;
        while (index < sizeof(query.name) &&
               name_snapshot[index] != '\0') {
            query.name[index] = (uint8_t)name_snapshot[index];
            ++index;
        }
        if (index == sizeof(query.name)) return EINVAL;
    } else if ((kind != __RIN_ACCOUNT_QUERY_BY_UID &&
                kind != __RIN_ACCOUNT_QUERY_BY_INDEX) || name != 0) {
        return EINVAL;
    }

    __rin_account_zero(info, sizeof(*info));
    info->struct_size = sizeof(*info);
    info->version = __RIN_ACCOUNT_INFO_VERSION;
    result = _RIN_ACCOUNT_SYSCALL2(RIN_SYS_ACCOUNT_QUERY, &query, info);
    error = __rin_account_errno(result);
    if (error != 0) return error;
    return __rin_account_validate_info(info);
}

static inline int __rin_group_validate_info(
    const __rin_group_info_v1* info)
{
    uint32_t index;
    if (!info || info->struct_size != sizeof(*info) ||
        info->version != RIN_GROUP_INFO_VERSION ||
        (info->flags & (uint16_t)~(RIN_GROUP_INFO_FLAG_MEMBERSHIP |
                                   RIN_GROUP_INFO_FLAG_SNAPSHOT)) != 0u ||
        ((info->flags & RIN_GROUP_INFO_FLAG_SNAPSHOT) != 0u &&
         ((info->flags & RIN_GROUP_INFO_FLAG_MEMBERSHIP) == 0u ||
          info->reserved[0] == 0u)) ||
        info->member_count > RIN_GROUP_MAX_MEMBERS ||
        !__rin_account_string_terminated(info->name, sizeof(info->name)))
        return EIO;
    for (index = 1u;
         index < sizeof(info->reserved) / sizeof(info->reserved[0]);
         ++index) {
        if (info->reserved[index] != 0u) return EIO;
    }
    if ((info->flags & RIN_GROUP_INFO_FLAG_SNAPSHOT) == 0u &&
        info->reserved[0] != 0u)
        return EIO;
    for (index = 0u; index < info->member_count; ++index) {
        uint32_t other;
        for (other = index + 1u; other < info->member_count; ++other) {
            if (info->member_ids[index] == info->member_ids[other])
                return EIO;
        }
    }
    for (index = info->member_count; index < RIN_GROUP_MAX_MEMBERS; ++index) {
        if (info->member_ids[index] != 0u) return EIO;
    }
    return 0;
}

static inline int __rin_group_query(uint16_t kind, uint32_t gid,
                                    uint32_t member_uid, const char* name,
                                    uint64_t snapshot,
                                    __rin_group_info_v1* info)
{
    __rin_group_query_v1 query;
    char name_snapshot[sizeof(query.name)];
    size_t index = 0u;
    intptr_t result;
    int error;
    if (!info) return EFAULT;
    __rin_account_zero(&query, sizeof(query));
    query.struct_size = sizeof(query);
    query.version = RIN_GROUP_QUERY_VERSION;
    query.kind = kind;
    query.gid = gid;
    query.member_uid = member_uid;
    query.reserved = snapshot;
    if (kind == RIN_GROUP_QUERY_BY_NAME) {
        if (!name) return EINVAL;
        if (__rin_user_snapshot_string(name, name_snapshot,
                                       sizeof(name_snapshot)) != 0) {
            error = errno;
            return error == ENAMETOOLONG ? EINVAL : error;
        }
        if (name_snapshot[0] == '\0') return EINVAL;
        while (index < sizeof(query.name) && name_snapshot[index] != '\0') {
            query.name[index] = (uint8_t)name_snapshot[index];
            ++index;
        }
        if (index == sizeof(query.name)) return EINVAL;
    } else if (name != NULL) {
        return EINVAL;
    }
    __rin_account_zero(info, sizeof(*info));
    info->struct_size = sizeof(*info);
    info->version = RIN_GROUP_INFO_VERSION;
    result = _RIN_ACCOUNT_SYSCALL2(RIN_SYS_GROUP_QUERY, &query, info);
    error = __rin_account_errno(result);
    if (error != 0) return error;
    return __rin_group_validate_info(info);
}

static inline int __rin_group_manage(uint16_t operation, uint32_t gid,
                                     uint32_t member_uid, const char* name,
                                     uint32_t* created_gid)
{
    __rin_group_manage_v1 request;
    char name_snapshot[sizeof(request.name)];
    uint32_t index = 0u;
    intptr_t result;
    int error;
    __rin_account_zero(&request, sizeof(request));
    request.struct_size = sizeof(request);
    request.version = RIN_GROUP_MANAGE_VERSION;
    request.operation = operation;
    request.gid = gid;
    request.member_uid = member_uid;
    if (operation == RIN_GROUP_MANAGE_CREATE) {
        if (!name) return EINVAL;
        if (__rin_user_snapshot_string(name, name_snapshot,
                                       sizeof(name_snapshot)) != 0) {
            error = errno;
            return error == ENAMETOOLONG ? EINVAL : error;
        }
        if (name_snapshot[0] == '\0') return EINVAL;
        while (index < sizeof(request.name) && name_snapshot[index] != '\0') {
            request.name[index] = (uint8_t)name_snapshot[index];
            ++index;
        }
        if (index == sizeof(request.name)) return EINVAL;
    } else if (name != NULL) {
        return EINVAL;
    }
    result = _RIN_CREDENTIAL_SYSCALL1(RIN_SYS_GROUP_MANAGE, &request);
    error = __rin_account_errno(result);
    if (error != 0) return error;
    if (operation == RIN_GROUP_MANAGE_CREATE) {
        if (request.gid == 0u ||
            __rin_account_string_terminated(request.name,
                                            sizeof(request.name)) == 0)
            return EIO;
        if (created_gid) *created_gid = request.gid;
    }
    return 0;
}

static inline size_t __rin_account_string_size(const uint8_t* value,
                                               size_t capacity)
{
    size_t size = 0u;
    while (size < capacity && value[size] != 0u) ++size;
    return size < capacity ? size + 1u : 0u;
}

static inline void __rin_account_copy(char* destination,
                                      const uint8_t* source,
                                      size_t size)
{
    size_t index;
    for (index = 0u; index < size; ++index) {
        destination[index] = (char)source[index];
    }
}
#endif /* !MIDL_PASS */

#endif /* RIN_LIBC_ACCOUNT_COMPAT_H */
