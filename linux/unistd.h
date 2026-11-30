/*
 * RinOS libc - linux/unistd.h
 * Linux source numbers and unistd definitions. LINUX_NR_* preserves Linux
 * values; __NR_* remains in the RinOS dispatch namespace from sys/syscall.h.
 */

#ifndef _LINUX_UNISTD_H
#define _LINUX_UNISTD_H

#include "../sys/syscall.h"

/* LINUX_NR_* preserves Linux source numbers.  The __NR_* capability aliases
 * below target RinOS's separate, generated syscall namespace. */
#define RIN_LINUX_CAPGET_CAPSET_SUPPORTED 1

/* x86 (32-bit) syscall numbers */
/* Support __i386__, __i686__, or 32-bit mode (-m32) */
#if defined(__i386__) || defined(__i686__) || (defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 4)

#define LINUX_NR_exit           1
#define LINUX_NR_fork           2
#define LINUX_NR_read           3
#define LINUX_NR_write          4
#define LINUX_NR_open           5
#define LINUX_NR_close          6
#define LINUX_NR_waitpid        7
#define LINUX_NR_creat          8
#define LINUX_NR_link           9
#define LINUX_NR_unlink         10
#define LINUX_NR_execve         11
#define LINUX_NR_chdir          12
#define LINUX_NR_time           13
#define LINUX_NR_mknod          14
#define LINUX_NR_chmod          15
#define LINUX_NR_lchown         16
#define LINUX_NR_break          17
#define LINUX_NR_oldstat        18
#define LINUX_NR_lseek          19
#define LINUX_NR_getpid         20
#define LINUX_NR_mount          21
#define LINUX_NR_umount         22
#define LINUX_NR_setuid         23
#define LINUX_NR_getuid         24
#define LINUX_NR_stime          25
#define LINUX_NR_ptrace         26
#define LINUX_NR_alarm          27
#define LINUX_NR_oldfstat       28
#define LINUX_NR_pause          29
#define LINUX_NR_utime          30
#define LINUX_NR_stty           31
#define LINUX_NR_gtty           32
#define LINUX_NR_access         33
#define LINUX_NR_nice           34
#define LINUX_NR_ftime          35
#define LINUX_NR_sync           36
#define LINUX_NR_kill           37
#define LINUX_NR_rename         38
#define LINUX_NR_mkdir          39
#define LINUX_NR_rmdir          40
#define LINUX_NR_dup            41
#define LINUX_NR_pipe           42
#define LINUX_NR_times          43
#define LINUX_NR_prof           44
#define LINUX_NR_brk            45
#define LINUX_NR_setgid         46
#define LINUX_NR_getgid         47
#define LINUX_NR_signal         48
#define LINUX_NR_geteuid        49
#define LINUX_NR_getegid        50
#define LINUX_NR_acct           51
#define LINUX_NR_umount2        52
#define LINUX_NR_lock           53
#define LINUX_NR_ioctl          54
#define LINUX_NR_fcntl          55
#define LINUX_NR_mpx            56
#define LINUX_NR_setpgid        57
#define LINUX_NR_ulimit         58
#define LINUX_NR_oldolduname    59
#define LINUX_NR_umask          60
#define LINUX_NR_chroot         61
#define LINUX_NR_ustat          62
#define LINUX_NR_dup2           63
#define LINUX_NR_getppid        64
#define LINUX_NR_getpgrp        65
#define LINUX_NR_setsid         66
#define LINUX_NR_sigaction      67
#define LINUX_NR_sgetmask       68
#define LINUX_NR_ssetmask       69
#define LINUX_NR_setreuid       70
#define LINUX_NR_setregid       71
#define LINUX_NR_sigsuspend     72
#define LINUX_NR_sigpending     73
#define LINUX_NR_sethostname    74
#define LINUX_NR_setrlimit      75
#define LINUX_NR_getrlimit      76
#define LINUX_NR_getrusage      77
#define LINUX_NR_gettimeofday   78
#define LINUX_NR_settimeofday   79
#define LINUX_NR_getgroups      80
#define LINUX_NR_setgroups      81
#define LINUX_NR_select         82
#define LINUX_NR_symlink        83
#define LINUX_NR_oldlstat       84
#define LINUX_NR_readlink       85
#define LINUX_NR_uselib         86
#define LINUX_NR_swapon         87
#define LINUX_NR_reboot         88
#define LINUX_NR_readdir        89
#define LINUX_NR_mmap           90
#define LINUX_NR_munmap         91
#define LINUX_NR_truncate       92
#define LINUX_NR_ftruncate      93
#define LINUX_NR_fchmod         94
#define LINUX_NR_fchown         95
#define LINUX_NR_getpriority    96
#define LINUX_NR_setpriority    97
#define LINUX_NR_profil         98
#define LINUX_NR_statfs         99
#define LINUX_NR_fstatfs        100
#define LINUX_NR_ioperm         101
#define LINUX_NR_socketcall     102
#define LINUX_NR_syslog         103
#define LINUX_NR_setitimer      104
#define LINUX_NR_getitimer      105
#define LINUX_NR_stat           106
#define LINUX_NR_lstat          107
#define LINUX_NR_fstat          108
#define LINUX_NR_olduname       109
#define LINUX_NR_iopl           110
#define LINUX_NR_vhangup        111
#define LINUX_NR_idle           112
#define LINUX_NR_vm86old        113
#define LINUX_NR_wait4          114
#define LINUX_NR_swapoff        115
/* Linux number 116 remains available only in the separate Linux namespace.
 * Use sysinfo() from <sys/sysinfo.h> to dispatch through RinOS's ABI. */
#define LINUX_NR_sysinfo    116
#define LINUX_NR_ipc            117
#define LINUX_NR_fsync          118
#define LINUX_NR_syncfs         373
#define LINUX_NR_sigreturn      119
#define LINUX_NR_clone          120
#define LINUX_NR_setdomainname  121
#define LINUX_NR_uname          122
#define LINUX_NR_modify_ldt     123
#define LINUX_NR_adjtimex       124
#define LINUX_NR_mprotect       125
#define LINUX_NR_sigprocmask    126
#define LINUX_NR_create_module  127
#define LINUX_NR_init_module    128
#define LINUX_NR_delete_module  129
#define LINUX_NR_get_kernel_syms 130
#define LINUX_NR_quotactl       131
#define LINUX_NR_getpgid        132
#define LINUX_NR_fchdir         133
#define LINUX_NR_bdflush        134
#define LINUX_NR_sysfs          135
#define LINUX_NR_personality    136
#define LINUX_NR_afs_syscall    137
#define LINUX_NR_setfsuid       138
#define LINUX_NR_setfsgid       139
#define LINUX_NR__llseek        140
#define LINUX_NR_getdents       141
#define LINUX_NR__newselect     142
#define LINUX_NR_flock          143
#define LINUX_NR_msync          144
#define LINUX_NR_readv          145
#define LINUX_NR_writev         146
#define LINUX_NR_getsid         147
#define LINUX_NR_fdatasync      148
#define LINUX_NR__sysctl        149
#define LINUX_NR_mlock          150
#define LINUX_NR_munlock        151
#define LINUX_NR_mlockall       152
#define LINUX_NR_munlockall     153
#define LINUX_NR_sched_setparam 154
#define LINUX_NR_sched_getparam 155
#define LINUX_NR_sched_setscheduler 156
#define LINUX_NR_sched_getscheduler 157
#define LINUX_NR_sched_yield    158
#define LINUX_NR_sched_get_priority_max 159
#define LINUX_NR_sched_get_priority_min 160
#define LINUX_NR_sched_rr_get_interval 161
#define LINUX_NR_nanosleep      162
#define LINUX_NR_mremap         163
#define LINUX_NR_setresuid      164
#define LINUX_NR_getresuid      165
#define LINUX_NR_vm86           166
#define LINUX_NR_query_module   167
#define LINUX_NR_poll           168
#define LINUX_NR_nfsservctl     169
#define LINUX_NR_setresgid      170
#define LINUX_NR_getresgid      171
#define LINUX_NR_prctl          172
#define LINUX_NR_rt_sigreturn   173
#define LINUX_NR_rt_sigaction   174
#define LINUX_NR_rt_sigprocmask 175
#define LINUX_NR_rt_sigpending  176
#define LINUX_NR_rt_sigtimedwait 177
#define LINUX_NR_rt_sigqueueinfo 178
#define LINUX_NR_rt_sigsuspend  179
#define LINUX_NR_pread64        180
#define LINUX_NR_pwrite64       181
#define LINUX_NR_chown          182
#define LINUX_NR_getcwd         183
#define LINUX_NR_capget         184
#define LINUX_NR_capset         185
#define LINUX_NR_sigaltstack    186
#define LINUX_NR_sendfile       187
#define LINUX_NR_getpmsg        188
#define LINUX_NR_putpmsg        189
#define LINUX_NR_vfork          190
#define LINUX_NR_ugetrlimit     191
#define LINUX_NR_mmap2          192
#define LINUX_NR_truncate64     193
#define LINUX_NR_ftruncate64    194
#define LINUX_NR_stat64         195
#define LINUX_NR_lstat64        196
#define LINUX_NR_fstat64        197
#define LINUX_NR_lchown32       198
#define LINUX_NR_getuid32       199
#define LINUX_NR_getgid32       200
#define LINUX_NR_geteuid32      201
#define LINUX_NR_getegid32      202
#define LINUX_NR_setreuid32     203
#define LINUX_NR_setregid32     204
#define LINUX_NR_getgroups32    205
#define LINUX_NR_setgroups32    206
#define LINUX_NR_fchown32       207
#define LINUX_NR_setresuid32    208
#define LINUX_NR_getresuid32    209
#define LINUX_NR_setresgid32    210
#define LINUX_NR_getresgid32    211
#define LINUX_NR_chown32        212
#define LINUX_NR_setuid32       213
#define LINUX_NR_setgid32       214
#define LINUX_NR_setfsuid32     215
#define LINUX_NR_setfsgid32     216
#define LINUX_NR_pivot_root     217
#define LINUX_NR_mincore        218
#define LINUX_NR_madvise        219
#define LINUX_NR_getdents64     220
#define LINUX_NR_fcntl64        221
#define LINUX_NR_gettid         224
#define LINUX_NR_readahead      225
#define LINUX_NR_setxattr       226
#define LINUX_NR_lsetxattr      227
#define LINUX_NR_fsetxattr      228
#define LINUX_NR_getxattr       229
#define LINUX_NR_lgetxattr      230
#define LINUX_NR_fgetxattr      231
#define LINUX_NR_listxattr      232
#define LINUX_NR_llistxattr     233
#define LINUX_NR_flistxattr     234
#define LINUX_NR_removexattr    235
#define LINUX_NR_lremovexattr   236
#define LINUX_NR_fremovexattr   237
#define LINUX_NR_tkill          238
#define LINUX_NR_sendfile64     239
#define LINUX_NR_futex          240
#define LINUX_NR_rseq           386
#define LINUX_NR_sched_setaffinity 241
#define LINUX_NR_sched_getaffinity 242
#define LINUX_NR_set_thread_area 243
#define LINUX_NR_get_thread_area 244
#define LINUX_NR_io_setup       245
#define LINUX_NR_io_destroy     246
#define LINUX_NR_io_getevents   247
#define LINUX_NR_io_submit      248
#define LINUX_NR_io_cancel      249
#define LINUX_NR_fadvise64      250
#define LINUX_NR_exit_group     252
#define LINUX_NR_lookup_dcookie 253
#define LINUX_NR_epoll_create   254
#define LINUX_NR_epoll_ctl      255
#define LINUX_NR_epoll_wait     256
#define LINUX_NR_remap_file_pages 257
#define LINUX_NR_set_tid_address 258
#define LINUX_NR_timer_create   259
#define LINUX_NR_timer_settime  260
#define LINUX_NR_timer_gettime  261
#define LINUX_NR_timer_getoverrun 262
#define LINUX_NR_timer_delete   263
#define LINUX_NR_clock_settime  264
#define LINUX_NR_clock_gettime  265
#define LINUX_NR_clock_getres   266
#define LINUX_NR_clock_nanosleep 267
#define LINUX_NR_statfs64       268
#define LINUX_NR_fstatfs64      269
#define LINUX_NR_tgkill         270
#define LINUX_NR_utimes         271
#define LINUX_NR_fadvise64_64   272
#define LINUX_NR_vserver        273
#define LINUX_NR_mbind          274
#define LINUX_NR_get_mempolicy  275
#define LINUX_NR_set_mempolicy  276
#define LINUX_NR_mq_open        277
#define LINUX_NR_mq_unlink      278
#define LINUX_NR_mq_timedsend   279
#define LINUX_NR_mq_timedreceive 280
#define LINUX_NR_mq_notify      281
#define LINUX_NR_mq_getsetattr  282
#define LINUX_NR_kexec_load     283
#define LINUX_NR_waitid         284
#define LINUX_NR_add_key        286
#define LINUX_NR_request_key    287
#define LINUX_NR_keyctl         288
#define LINUX_NR_ioprio_set     289
#define LINUX_NR_ioprio_get     290
#define LINUX_NR_inotify_init   291
#define LINUX_NR_inotify_add_watch 292
#define LINUX_NR_inotify_rm_watch 293
#define LINUX_NR_migrate_pages  294
#define LINUX_NR_openat         295
#define LINUX_NR_mkdirat        296
#define LINUX_NR_mknodat        297
#define LINUX_NR_fchownat       298
#define LINUX_NR_futimesat      299
#define LINUX_NR_fstatat64      300
#define LINUX_NR_unlinkat       301
#define LINUX_NR_renameat       302
#define LINUX_NR_linkat         303
#define LINUX_NR_symlinkat      304
#define LINUX_NR_readlinkat     305
#define LINUX_NR_fchmodat       306
#define LINUX_NR_faccessat      307
#define LINUX_NR_faccessat2     439
#define LINUX_NR_pselect6       308
#define LINUX_NR_ppoll          309
#define LINUX_NR_unshare        310

#endif /* x86 32-bit */

#if defined(__x86_64__) && defined(__SIZEOF_POINTER__) && \
    __SIZEOF_POINTER__ == 8
#define LINUX_NR_migrate_pages 256
#endif

/* __NR_* dispatch aliases are defined once by sys/syscall.h.  Linux numeric
 * source references remain available separately as LINUX_NR_* above. */

/* Linux syscall numbers are kept under LINUX_NR_* for tooling. The __NR_*
 * aliases from sys/syscall.h dispatch through RinOS's generated ABI. */
#define LINUX_NR_io_uring_setup    425
#define LINUX_NR_io_uring_enter    426
#define LINUX_NR_io_uring_register 427
#define LINUX_NR_clone3            435
#define LINUX_NR_futex_waitv       449
#define LINUX_NR_cachestat         451
#define LINUX_NR_fchmodat2         452
#define LINUX_NR_statmount         457
#define LINUX_NR_listmount         458

#if defined(__x86_64__) && defined(__SIZEOF_POINTER__) && \
    __SIZEOF_POINTER__ == 8
#define LINUX_NR_rseq 334
#endif

#if defined(__x86_64__) && defined(__SIZEOF_POINTER__) && \
    __SIZEOF_POINTER__ == 8
#define LINUX_NR_capget 125
#define LINUX_NR_capset 126
#endif

#ifndef __NR_capget
#define __NR_capget SYS_CAPGET
#endif
#ifndef __NR_capset
#define __NR_capset SYS_CAPSET
#endif

/* syscall function is defined in sys/syscall.h */

#endif /* _LINUX_UNISTD_H */
