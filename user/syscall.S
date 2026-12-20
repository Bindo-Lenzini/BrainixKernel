// BrainixKernel — user/syscall.S
.section .text

.global read_backend
.global exit
.global write_backend
.global close_backend
.global open_backend
.global vfs_fd_control
.global close
.global fd_restrict
.global yield
.global brk
.global exec
.global fork
.global wait
.global readdir
.global pipe
.global ipc_pair
.global ipc_pair_rights
.global ipc_send
.global ipc_recv
.global ipc_send_wait
.global ipc_recv_wait
.global ipc_send_endpoint
.global ipc_recv_endpoint
.global ipc_send_file
.global ipc_recv_file
.global ipc_send_vfs
.global ipc_recv_vfs
.global sbuf_create
.global sbuf_map
.global sbuf_unmap
.global sbuf_access
.global sbuf_destroy
.global ipc_ring_create
.global ipc_ring_map
.global ipc_ring_unmap
.global ipc_ring_info
.global ipc_ring_notify
.global ipc_ring_wait
.global ipc_ring_destroy
.global getcpu
.global dev_map
.global dev_unmap
.global dev_irq_register
.global dev_irq_count
.global service_gen
.global cap_find
.global cap_find_n
.global cap_derive
.global cap_revoke
.global cap_delete
.global cap_rights
.global dev_log
.global net_ring_register
.global net_ctrl_get
.global blk_ring_register
.global blk_ctrl_get
.global input_ring_register
.global input_ctrl_get
.global gpu_ring_register
.global gpu_ctrl_get
.global drv_crash_arm
.global drv_crash_poll
.global ipc_map
.global dup2
.global socket
.global bind
.global sendto
.global recvfrom
.global connect
.global send
.global recv
.global chmod
.global chown
.global getgroups
.global setgroups
.global __bk_getpid
.global __bk_getppid
.global __bk_lseek
.global __bk_stat
.global __bk_fstat
.global __bk_uname
.global __bk_clock_gettime
.global __bk_clock_getres
.global __bk_getrandom
.global __bk_nanosleep
.global __bk_clock_nanosleep
.global __bk_fcntl
.global __bk_ioctl
.global __bk_readv
.global __bk_writev
.global __bk_getcwd
.global __bk_access
.global __bk_openat
.global __bk_posix_read
.global __bk_posix_write
.global __bk_posix_close
.global __bk_fstatat
.global __bk_set_tid_address
.global __bk_dup3
.global __bk_pipe2
.global __bk_faccessat
.global __bk_getdents64
.global __bk_unlinkat
.global __bk_poll
.global __bk_ppoll
.global __bk_getuid
.global __bk_geteuid
.global __bk_getgid
.global __bk_getegid
.global __bk_gettid
.global __bk_getpgid
.global __bk_setpgid
.global __bk_setsid
.global __bk_getsid
.global __bk_getrlimit
.global __bk_setrlimit
.global __bk_prlimit64
.global __bk_umask
.global __bk_ftruncate
.global __bk_truncate
.global __bk_fsync
.global __bk_fdatasync
.global __bk_sync
.global __bk_renameat
.global __bk_renameat2
.global __bk_fchmod
.global __bk_fchmodat
.global __bk_fchown
.global __bk_fchownat
.global __bk_utimensat
.global __bk_statfs
.global __bk_fstatfs
.global __bk_mkdirat
.global __bk_linkat
.global __bk_symlinkat
.global __bk_readlinkat
.global __bk_chdir
.global __bk_fchdir
.global __bk_getrusage
.global __bk_times
.global __bk_getgroups
.global __bk_sigaltstack
.global __bk_getpriority
.global __bk_setpriority
.global __bk_sched_getaffinity
.global __bk_sched_setaffinity
.global __bk_clone
.global __bk_execve
.global __bk_thread_create
.global __bk_futex
.global __bk_set_robust_list
.global __bk_wait4
.global __bk_waitid
.global __bk_mmap
.global __bk_munmap
.global __bk_mprotect
.global __bk_rt_sigaction
.global __bk_rt_sigprocmask
.global __bk_kill
.global __bk_sigreturn_trampoline

write_backend:
    mov x8, #0
    svc #0
    ret

read_backend:
    mov x8, #3
    svc #0
    ret

exit:
    mov x8, #1
    svc #0
    ret

open_backend:
    mov x8, #40
    svc #0
    ret

vfs_fd_control:
    mov x8, #41
    svc #0
    ret

close:
    mov x8, #5
    svc #0
    ret

close_backend:
    mov x8, #5
    svc #0
    ret

fd_restrict:
    mov x8, #37
    svc #0
    ret

yield:
    mov x8, #2
    svc #0
    ret

brk:
    mov x8, #6
    svc #0
    ret

exec:
    mov x8, #7
    svc #0
    ret

fork:
    mov x8, #8
    svc #0
    ret

wait:
    mov x8, #9
    svc #0
    ret

readdir:
    mov x8, #10
    svc #0
    ret

pipe:
    mov x8, #11
    svc #0
    ret

ipc_pair:
    mov x8, #20
    svc #0
    ret

ipc_pair_rights:
    mov x8, #36
    svc #0
    ret

ipc_send:
    mov x8, #21
    svc #0
    ret

ipc_recv:
    mov x8, #22
    svc #0
    ret

ipc_send_wait:
    mov x8, #32
    svc #0
    ret

ipc_recv_wait:
    mov x8, #33
    svc #0
    ret

ipc_send_endpoint:
    mov x8, #34
    svc #0
    ret

ipc_recv_endpoint:
    mov x8, #35
    svc #0
    ret

ipc_send_file:
    mov x8, #38
    svc #0
    ret

ipc_recv_file:
    mov x8, #39
    svc #0
    ret

ipc_send_vfs:
    mov x8, #42
    svc #0
    ret

ipc_recv_vfs:
    mov x8, #43
    svc #0
    ret

ipc_map:
    mov x8, #31
    svc #0
    ret

dup2:
    mov x8, #12
    svc #0
    ret

socket:
    mov x8, #13
    svc #0
    ret

sendto:
    mov x8, #14
    svc #0
    ret

recvfrom:
    mov x8, #15
    svc #0
    ret

bind:
    mov x8, #16
    svc #0
    ret

connect:
    mov x8, #17
    svc #0
    ret

send:
    mov x8, #18
    svc #0
    ret

recv:
    mov x8, #19
    svc #0
    ret

chmod:
    mov x8, #29
    svc #0
    ret

chown:
    mov x8, #30
    svc #0
    ret

getgroups:
    mov x8, #27
    svc #0
    ret

setgroups:
    mov x8, #28
    svc #0
    ret

// Shared zero-copy buffer syscalls (Stage 6).
sbuf_create:
    mov x8, #55
    svc #0
    ret

sbuf_map:
    mov x8, #56
    svc #0
    ret

sbuf_unmap:
    mov x8, #57
    svc #0
    ret

sbuf_access:
    mov x8, #58
    svc #0
    ret

sbuf_destroy:
    mov x8, #59
    svc #0
    ret

// Zero-copy IPC ring channel syscalls (Roadmap 2.0 item 1).
ipc_ring_create:
    mov x8, #82
    svc #0
    ret

ipc_ring_map:
    mov x8, #83
    svc #0
    ret

ipc_ring_unmap:
    mov x8, #84
    svc #0
    ret

ipc_ring_info:
    mov x8, #85
    svc #0
    ret

ipc_ring_notify:
    mov x8, #86
    svc #0
    ret

ipc_ring_wait:
    mov x8, #87
    svc #0
    ret

ipc_ring_destroy:
    mov x8, #88
    svc #0
    ret

getcpu:
    mov x8, #60
    svc #0
    ret

dev_map:
    mov x8, #61
    svc #0
    ret

dev_unmap:
    mov x8, #62
    svc #0
    ret

dev_irq_register:
    mov x8, #63
    svc #0
    ret

dev_irq_count:
    mov x8, #64
    svc #0
    ret

service_gen:
    mov x8, #65
    svc #0
    ret

cap_derive:
    mov x8, #44
    svc #0
    ret

cap_revoke:
    mov x8, #45
    svc #0
    ret

cap_delete:
    mov x8, #46
    svc #0
    ret

cap_rights:
    mov x8, #47
    svc #0
    ret

cap_find:
    mov x8, #66
    svc #0
    ret

dev_log:
    mov x8, #67
    svc #0
    ret

net_ring_register:
    mov x8, #68
    svc #0
    ret

net_ctrl_get:
    mov x8, #69
    svc #0
    ret

blk_ring_register:
    mov x8, #70
    svc #0
    ret

blk_ctrl_get:
    mov x8, #71
    svc #0
    ret

cap_find_n:
    mov x8, #72
    svc #0
    ret

.global cap_pa
cap_pa:
    mov x8, #79
    svc #0
    ret

input_ctrl_get:
    mov x8, #73
    svc #0
    ret

input_ring_register:
    mov x8, #74
    svc #0
    ret

gpu_ctrl_get:
    mov x8, #75
    svc #0
    ret

gpu_ring_register:
    mov x8, #76
    svc #0
    ret

.global gpu_present
gpu_present:
    mov x8, #80
    svc #0
    ret

.global gpu_fb_map
gpu_fb_map:
    mov x8, #81
    svc #0
    ret

.global drv_crash_arm
drv_crash_arm:
    mov x8, #77
    svc #0
    ret

drv_crash_poll:
    mov x8, #78
    svc #0
    ret

.global smmu_fault_arm
smmu_fault_arm:
    mov x8, #182
    svc #0
    ret

.global smmu_fault_poll
smmu_fault_poll:
    mov x8, #183
    svc #0
    ret

.global brainix_sysinfo
brainix_sysinfo:
    mov x8, #184
    svc #0
    ret

.global brainix_procinfo
brainix_procinfo:
    mov x8, #185
    svc #0
    ret

.global brainix_capinfo
brainix_capinfo:
    mov x8, #186
    svc #0
    ret

.global fb_get_info
fb_get_info:
    mov x8, #187
    svc #0
    ret

.global blk_wait
blk_wait:
    mov x8, #188
    svc #0
    ret

__bk_getpid:
    mov x8, #89
    svc #0
    ret

__bk_getppid:
    mov x8, #90
    svc #0
    ret

__bk_lseek:
    mov x8, #91
    svc #0
    ret

__bk_stat:
    mov x8, #92
    svc #0
    ret

__bk_fstat:
    mov x8, #93
    svc #0
    ret

__bk_uname:
    mov x8, #94
    svc #0
    ret

__bk_clock_gettime:
    mov x8, #95
    svc #0
    ret

__bk_clock_getres:
    mov x8, #96
    svc #0
    ret

__bk_getrandom:
    mov x8, #97
    svc #0
    ret

__bk_nanosleep:
    mov x8, #98
    svc #0
    ret

__bk_clock_nanosleep:
    mov x8, #106
    svc #0
    ret

__bk_fcntl:
    mov x8, #107
    svc #0
    ret

__bk_ioctl:
    mov x8, #108
    svc #0
    ret

__bk_readv:
    mov x8, #109
    svc #0
    ret

__bk_writev:
    mov x8, #110
    svc #0
    ret

__bk_getcwd:
    mov x8, #111
    svc #0
    ret

__bk_access:
    mov x8, #112
    svc #0
    ret

__bk_openat:
    mov x8, #113
    svc #0
    ret

__bk_posix_read:
    mov x8, #114
    svc #0
    ret

__bk_posix_write:
    mov x8, #115
    svc #0
    ret

__bk_posix_close:
    mov x8, #116
    svc #0
    ret

__bk_fstatat:
    mov x8, #118
    svc #0
    ret

__bk_set_tid_address:
    mov x8, #119
    svc #0
    ret

__bk_dup3:
    mov x8, #120
    svc #0
    ret

__bk_pipe2:
    mov x8, #121
    svc #0
    ret

__bk_faccessat:
    mov x8, #132
    svc #0
    ret

__bk_getdents64:
    mov x8, #133
    svc #0
    ret

__bk_unlinkat:
    mov x8, #134
    svc #0
    ret

__bk_poll:
    mov x8, #135
    svc #0
    ret

__bk_ppoll:
    mov x8, #136
    svc #0
    ret

__bk_wait4:
    mov x8, #137
    svc #0
    ret

__bk_getuid:
    mov x8, #140
    svc #0
    ret

__bk_geteuid:
    mov x8, #141
    svc #0
    ret

__bk_getgid:
    mov x8, #142
    svc #0
    ret

__bk_getegid:
    mov x8, #143
    svc #0
    ret

__bk_gettid:
    mov x8, #144
    svc #0
    ret

__bk_getpgid:
    mov x8, #145
    svc #0
    ret

__bk_setpgid:
    mov x8, #146
    svc #0
    ret

__bk_setsid:
    mov x8, #147
    svc #0
    ret

__bk_getsid:
    mov x8, #148
    svc #0
    ret

__bk_getrlimit:
    mov x8, #149
    svc #0
    ret

__bk_setrlimit:
    mov x8, #150
    svc #0
    ret

__bk_prlimit64:
    mov x8, #151
    svc #0
    ret

__bk_umask:
    mov x8, #152
    svc #0
    ret

__bk_ftruncate:
    mov x8, #153
    svc #0
    ret

__bk_truncate:
    mov x8, #154
    svc #0
    ret

__bk_fsync:
    mov x8, #155
    svc #0
    ret

__bk_fdatasync:
    mov x8, #156
    svc #0
    ret

__bk_sync:
    mov x8, #157
    svc #0
    ret

__bk_renameat:
    mov x8, #158
    svc #0
    ret

__bk_renameat2:
    mov x8, #159
    svc #0
    ret

__bk_fchmod:
    mov x8, #160
    svc #0
    ret

__bk_fchmodat:
    mov x8, #161
    svc #0
    ret

__bk_fchown:
    mov x8, #162
    svc #0
    ret

__bk_fchownat:
    mov x8, #163
    svc #0
    ret

__bk_utimensat:
    mov x8, #164
    svc #0
    ret

__bk_statfs:
    mov x8, #165
    svc #0
    ret

__bk_fstatfs:
    mov x8, #166
    svc #0
    ret

__bk_mkdirat:
    mov x8, #167
    svc #0
    ret

__bk_linkat:
    mov x8, #168
    svc #0
    ret

__bk_symlinkat:
    mov x8, #169
    svc #0
    ret

__bk_readlinkat:
    mov x8, #170
    svc #0
    ret

__bk_chdir:
    mov x8, #171
    svc #0
    ret

__bk_fchdir:
    mov x8, #172
    svc #0
    ret

__bk_getrusage:
    mov x8, #173
    svc #0
    ret

__bk_times:
    mov x8, #174
    svc #0
    ret

__bk_getgroups:
    mov x8, #175
    svc #0
    ret

__bk_sigaltstack:
    mov x8, #176
    svc #0
    ret

__bk_getpriority:
    mov x8, #177
    svc #0
    ret

__bk_setpriority:
    mov x8, #178
    svc #0
    ret

__bk_sched_getaffinity:
    mov x8, #179
    svc #0
    ret

__bk_sched_setaffinity:
    mov x8, #180
    svc #0
    ret

__bk_clone:
    mov x8, #139
    svc #0
    ret

// execve(path, argv, envp): POSIX -errno on failure.
__bk_execve:
    mov x8, #181
    svc #0
    ret

// Create a thread: __bk_thread_create(fn, arg, stack_top, tls, ptid, ctid).
// The child resumes here with x0 == 0, pops fn/arg from its new stack and
// calls fn(arg); a normal return of fn() exits the thread.
__bk_thread_create:
    // x0=fn, x1=arg, x2=stack_top, x3=tls, x4=ptid, x5=ctid
    stp x0, x1, [x2, #-16]!
    mov x6, x2
    // CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CHILD_SETTID|PARENT_SETTID|
    // CHILD_CLEARTID
    movz x0, #0x0F00
    movk x0, #0x135, lsl #16
    mov x1, x6
    mov x2, x4
    mov x4, x5
    mov x5, #0
    mov x6, #0
    mov x8, #139
    svc #0
    cbz x0, 1f
    ret
1:
    mov x29, #0
    mov x30, #0
    ldp x9, x0, [sp], #16
    blr x9
    mov x0, #0
    mov x8, #1
    svc #0
    b .

__bk_futex:
    mov x8, #124
    svc #0
    ret

__bk_set_robust_list:
    mov x8, #127
    svc #0
    ret

__bk_waitid:
    // The kernel's waitid() also takes a rusage pointer as the fifth
    // argument; this wrapper never requests it.
    mov x4, #0
    mov x8, #138
    svc #0
    ret

__bk_mmap:
    mov x8, #99
    svc #0
    ret

__bk_munmap:
    mov x8, #100
    svc #0
    ret

__bk_mprotect:
    mov x8, #101
    svc #0
    ret

__bk_rt_sigaction:
    mov x8, #102
    svc #0
    ret

__bk_rt_sigprocmask:
    mov x8, #103
    svc #0
    ret

__bk_kill:
    mov x8, #104
    svc #0
    ret

// The kernel enters a handler with LR pointing here and SP at the signal
// frame. Pass the frame pointer in x0 so SYS_RT_SIGRETURN can restore the
// interrupted context.
__bk_sigreturn_trampoline:
    mov x0, sp
    mov x8, #105
    svc #0
    brk #0
