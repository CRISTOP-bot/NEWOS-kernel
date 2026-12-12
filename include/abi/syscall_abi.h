/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/include/abi/syscall_abi.h
 * Description: User/kernel shared syscall ABI.
 * Added: 2026-10-17
 */
#ifndef UAPI_SYSCALL_H
#define UAPI_SYSCALL_H

/* User/kernel shared syscall ABI.
 *
 * System calls are triggered with `int $0x80` (trap gate, DPL 3):
 *     rax = syscall number
 *     rdi, rsi, rdx, r10, r8, r9 = arguments (SysV order)
 *     rax = return value (>= 0 on success, negative errno-ish on error)
 *
 * The only registers preserved guarantees: all GPRs except rax are restored
 * (rcx and r11 are clobbered by the instruction, matching the SysV ABI).
 */

/* Linux x86_64 syscall numbers are retained for calls whose Linux-compatible
 * subset is implemented here. This is not a promise of full Linux ABI
 * compatibility. NEWOS-specific calls live in the vendor block 450+. */

#define SYS_READ     0
#define SYS_WRITE    1
#define SYS_OPEN     2
#define SYS_CLOSE    3
#define SYS_STAT     4
#define SYS_FSTAT    5
#define SYS_LSTAT    6
#define SYS_POLL     7
#define SYS_LSEEK    8
#define SYS_MMAP     9
#define SYS_MPROTECT 10
#define SYS_MUNMAP   11
#define SYS_BRK      12
#define SYS_RT_SIGACTION   13
#define SYS_RT_SIGPROCMASK 14
#define SYS_RT_SIGRETURN 15
#define SYS_IOCTL    16
#define SYS_PREAD64  17
#define SYS_READV    19
#define SYS_WRITEV   20
#define SYS_ACCESS   21
#define SYS_PIPE     22
#define SYS_SELECT   23   /* legacy select: rdi=nfds rsi/rx/r10=fd_set */
#define SYS_SCHED_YIELD 24
#define SYS_MREMAP   25
#define SYS_MADVISE  28
#define SYS_DUP      32
#define SYS_DUP2     33
#define SYS_SLEEP    35   /* Linux nanosleep: rdi = struct nsh_timespec * */
#define SYS_GETPID   39
#define SYS_FORK     57
#define SYS_EXECVE   59
#define SYS_EXIT     60
#define SYS_WAITPID  61   /* Linux wait4: rdi=pid (-1=any child), rsi=int *status, rdx=options (WNOHANG) */
#define SYS_KILL     62
#define SYS_UNAME    63
#define SYS_FCNTL    72
#define SYS_FSYNC    74   /* no-op success: the VFS is RAM-backed */
#define SYS_FDATASYNC 75
#define SYS_TRUNCATE 76
#define SYS_FTRUNCATE 77
#define SYS_GETCWD   79
#define SYS_CHDIR    80
#define SYS_RENAME   82
#define SYS_MKDIR    83
#define SYS_RMDIR    84
#define SYS_UNLINK   87
#define SYS_READLINK 89
#define SYS_CHMOD    90
#define SYS_FCHMOD   91
#define SYS_CHOWN    92
#define SYS_FCHOWN   93
#define SYS_UMASK    95
#define SYS_GETTIMEOFDAY 96
#define SYS_SYSINFO_LINUX 99
#define SYS_TIMES    100
#define SYS_GETUID   102
#define SYS_GETGID   104
#define SYS_SETUID   105
#define SYS_SETGID   106
#define SYS_GETEUID  107
#define SYS_GETEGID  108
#define SYS_GETGROUPS 115
#define SYS_SETGROUPS 116
#define SYS_SETRESUID 117
#define SYS_GETRESUID 118
#define SYS_SETRESGID 119
#define SYS_GETRESGID 120
#define SYS_GETPPID  110
#define SYS_GETPGRP  111
#define SYS_SETSID   112
#define SYS_RT_SIGPENDING 127
#define SYS_RT_SIGTIMEDWAIT 128
#define SYS_RT_SIGSUSPEND 130
#define SYS_SIGALTSTACK 131
#define SYS_SCHED_GETPARAM 143
#define SYS_SCHED_SETSCHEDULER 144
#define SYS_SCHED_GETSCHEDULER 145
#define SYS_SCHED_GET_PRIORITY_MAX 146
#define SYS_SCHED_GET_PRIORITY_MIN 147
#define SYS_PRCTL 157
#define SYS_ARCH_PRCTL 158
#define SYS_GETTID 186
#define SYS_FUTEX 202
#define SYS_GETDENTS64 217
#define SYS_SET_TID_ADDRESS 218
#define SYS_CLOCK_GETTIME 228
#define SYS_EXIT_GROUP 231
#define SYS_TGKILL 234
#define SYS_OPENAT 257
#define SYS_NEWFSTATAT 262
#define SYS_UNLINKAT 263
#define SYS_RENAMEAT 264
#define SYS_READLINKAT 267
#define SYS_PSELECT6 270
#define SYS_GETRANDOM 318

/* NEWOS vendor block. */
#define SYS_SPAWN      450
#define SYS_SPAWN2     451
#define SYS_SPAWN3     452
#define SYS_FBINFO     453
#define SYS_FBWRITE    454
#define SYS_MOUSE_GET  455
#define SYS_PS         456
#define SYS_READDIR    457   /* legacy nsh_dirent form, path-based */
#define SYS_GETTIME    458   /* CMOS nsh_time form */
#define SYS_SYSINFO    459
#define SYS_KBD_GRAB   460   /* rdi=1 grab PS/2 keyboard, rdi=0 release */
#define SYS_KBD_READ   461   /* rdi=buf, rsi=len; non-blocking bytes */
#define SYS_CONSOLE_GUI 462  /* rdi=1 suspend fbcon for a framebuffer GUI */

/* Network + wireless vendor block (463+). Handles are small integers owned
 * by the calling process; they are not file descriptors. */
#define SYS_NET_SOCKET  463  /* rdi=type (0 TCP, 1 UDP) -> handle */
#define SYS_NET_CONNECT 464  /* rdi=sock rsi=ip rdx=port r10=timeout_ms */
#define SYS_NET_BIND    465  /* rdi=sock rsi=port -> 0 */
#define SYS_NET_SEND    466  /* rdi=sock rsi=buf rdx=len r10=timeout_ms */
#define SYS_NET_RECV    467  /* rdi=sock rsi=buf rdx=len r10=timeout_ms */
#define SYS_NET_CLOSE   468  /* rdi=sock -> 0 */
#define SYS_NET_DHCP    469  /* rdi=timeout_ms -> 0 */
#define SYS_NET_INFO    470  /* rdi=struct nsh_netinfo * -> 0 */
#define SYS_NET_SETIP   471  /* rdi=ip rsi=mask rdx=gw -> 0 */
#define SYS_NET_PING    472  /* rdi=ip rsi=timeout_ms -> rtt_us or -1 */
#define SYS_WIFI_SCAN   473  /* rdi=aps rsi=max -> count */
#define SYS_WIFI_CONNECT 474 /* rdi=ssid rsi=pass rdx=timeout_ms -> 0 */
#define SYS_WIFI_STATUS 475  /* rdi=struct nsh_wifi_status * -> 0 */
#define SYS_WIFI_DISCONNECT 476 /* -> 0 */
#define SYS_NET_DNS     477  /* rdi=name rsi=ips rdx=max -> count */

/* Linux x86_64 socket syscalls (minimal compat for musl clients). */
#define SYS_SYSLOG     103
#define SYS_STATFS      137
#define SYS_FSTATFS     138
#define SYS_SOCKET      41
#define SYS_CONNECT     42
#define SYS_ACCEPT      43
#define SYS_SENDTO      44
#define SYS_RECVFROM    45
#define SYS_SENDMSG     46
#define SYS_RECVMSG     47
#define SYS_SHUTDOWN    48
#define SYS_BIND        49
#define SYS_LISTEN      50
#define SYS_GETSOCKNAME 51
#define SYS_GETPEERNAME 52
#define SYS_SOCKETPAIR  53
#define SYS_SETSOCKOPT  54
#define SYS_GETSOCKOPT  55


/* Audio vendor block (478+): userland PCM playback via the HDA driver.
 * FIXED FORMAT for v1: 48000 Hz, stereo, 16-bit signed little-endian. */
#define SYS_AUDIO_OPEN  478  /* -> handle (>=0) or -1 (no codec/buffer) */
#define SYS_AUDIO_WRITE 479  /* rdi=handle rsi=pcm rdx=bytes -> bytes played */
#define SYS_AUDIO_CLOSE 480
#define SYS_SPAWN4     481  /* SPAWN3 + r9=stderr fd (-1=default) */  /* rdi=handle -> 0 */
#define AUDIO_RATE      48000u
#define AUDIO_CHANNELS  2u
#define AUDIO_BITS      16u
#define AUDIO_BUF_BYTES (48u * 1024u)   /* 0.25 s @ 48 kHz stereo 16-bit */

/* SEEK_* for SYS_LSEEK (rdi=fd, rsi=offset, rdx=whence; returns new pos). */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

/* Conventional file descriptors. */
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* Negative return values are errors (simple -1 for now). */
#define SYSCALL_RET_ERROR (-1)

/* Shared record types. Self-contained fixed-width types (no core headers):
 * the kernel converts to/from its own u8..u64 when filling them. */
typedef unsigned char      nsh_u8;
typedef unsigned short     nsh_u16;
typedef unsigned int       nsh_u32;
typedef int                nsh_s32;
typedef unsigned long long nsh_u64;
typedef signed long long   nsh_s64;

#define NSH_MAX_ARGS    16
#define NSH_MAX_ARGLEN  128
#define NSH_MAX_PATH    256
#define NSH_NAME_LEN    64

/* ---- Linux-compatible open/fcntl flags ------------------------------ */
#define NSH_O_RDONLY   0
#define NSH_O_WRONLY   1
#define NSH_O_RDWR     2
#define NSH_O_ACCMODE  3
#define NSH_O_CREAT    00000100
#define NSH_O_EXCL     00000200
#define NSH_O_NOCTTY   00000400
#define NSH_O_TRUNC    00001000
#define NSH_O_APPEND   00002000
#define NSH_O_NONBLOCK 00004000
#define NSH_O_CLOEXEC  002000000

#define NSH_F_DUPFD         0
#define NSH_F_GETFD         1
#define NSH_F_SETFD         2
#define NSH_F_GETFL         3
#define NSH_F_SETFL         4
#define NSH_F_GETOWN        9
#define NSH_F_SETOWN        6
#define NSH_FD_CLOEXEC      1

/* SYS_UNLINKAT flags (Linux values). */
#define NSH_AT_EMPTY_PATH   0x1000
#define NSH_AT_REMOVEDIR    0x200
#define NSH_AT_FDCWD        (-100)

/* ---- mmap -------------------------------------------------------------- */
#define NSH_PROT_NONE  0
#define NSH_PROT_READ  1
#define NSH_PROT_WRITE 2
#define NSH_PROT_EXEC  4
#define NSH_MAP_SHARED    1
#define NSH_MAP_PRIVATE   2
#define NSH_MAP_FIXED     0x10
#define NSH_MAP_ANONYMOUS 0x20

/* ---- ioctl console requests (Linux x86_64 values) ---------------------- */
#define NSH_TCGETS     0x5401
#define NSH_TCSETS     0x5402
#define NSH_TCSETSW    0x5403
#define NSH_TCSETSF    0x5404
#define NSH_TIOCGWINSZ 0x5413
#define NSH_TIOCSWINSZ 0x5414
#define NSH_FIONREAD   0x541B

/* ---- poll/select -------------------------------------------------------- */
#define NSH_POLLIN   0x001
#define NSH_POLLOUT  0x004
#define NSH_POLLERR  0x008
#define NSH_POLLHUP  0x010
#define NSH_POLLNVAL 0x020

/* SYS_POLL record: Linux struct pollfd (8 bytes). */
struct nsh_pollfd {
    nsh_s32 fd;
    nsh_u16 events;
    nsh_u16 revents;
};

/* ---- arch_prctl codes --------------------------------------------------- */
#define NSH_ARCH_SET_GS 0x1001
#define NSH_ARCH_SET_FS 0x1002
#define NSH_ARCH_GET_FS 0x1003
#define NSH_ARCH_GET_GS 0x1004

/* ---- auxiliary vector tags (AT_*) -------------------------------------- */
#define NSH_AT_NULL     0
#define NSH_AT_PHDR     3
#define NSH_AT_PHENT    4
#define NSH_AT_PHNUM    5
#define NSH_AT_PAGESZ   6
#define NSH_AT_BASE     7
#define NSH_AT_FLAGS    8
#define NSH_AT_ENTRY    9
#define NSH_AT_UID      11
#define NSH_AT_GID      12
#define NSH_AT_EUID     13
#define NSH_AT_EGID     14
#define NSH_AT_HWCAP    16
#define NSH_AT_SECURE   23
#define NSH_AT_RANDOM   25
#define NSH_AT_EXECFN   31

/* ---- getdents64 file types --------------------------------------------- */
#define NSH_DT_UNKNOWN 0
#define NSH_DT_FIFO    1
#define NSH_DT_CHR     2
#define NSH_DT_DIR     4
#define NSH_DT_REG     8

/* SYS_READDIR record: one per directory child. */
struct nsh_dirent {
    char   name[NSH_NAME_LEN];
    nsh_u32 mode;                 /* VFS_MODE_* bits */
    nsh_u64 size;
};

/* SYS_PS record: one per runnable/zombie process. */
struct nsh_proc {
    nsh_s64 pid;
    nsh_s64 ppid;
    nsh_s64 state;                /* PROCESS_STATE_* */
    char   name[32];
};

/* SYS_UNAME record: Linux struct utsname layout. */
struct nsh_uname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

/* SYS_GETTIME record: real CMOS clock, 24h. */
struct nsh_time {
    nsh_u16 year;
    nsh_u8  mon;
    nsh_u8  day;
    nsh_u8  hour;
    nsh_u8  min;
    nsh_u8  sec;
    nsh_u8  _pad;
};

/* SYS_SYSINFO record: memory + uptime. */
struct nsh_sysinfo {
    nsh_u64 total_frames;
    nsh_u64 free_frames;
    nsh_u64 uptime_sec;
    nsh_u64 hz;
};

/* SYS_FBINFO record: panel geometry (all zero when no framebuffer). */
struct nsh_fbinfo {
    nsh_u64 present;
    nsh_u64 width;
    nsh_u64 height;
    nsh_u64 pitch;
    nsh_u32 bpp;
    nsh_u32 _pad;
};

/* SYS_FBWRITE request: blit w*h XRGB8888 pixels from the user buffer
 * `pixels` (exactly w*h*4 bytes) at panel offset (x, y). */
struct nsh_fbwrite {
    nsh_u64 x;
    nsh_u64 y;
    nsh_u64 w;
    nsh_u64 h;
    nsh_u64 pixels;     /* user pointer */
    nsh_u64 pixlen;     /* bytes available at pixels */
};

/* SYS_MOUSE_GET record: latest PS/2 pointer state in device pixels.
 * `seq` increments per hardware packet; `wheel` is the signed delta of
 * the packet that produced the current state (0 when none). */
struct nsh_mouse {
    nsh_s64 x;
    nsh_s64 y;
    nsh_u64 seq;
    nsh_u32 buttons;
    nsh_s32 wheel;
};

/* ---- Linux-layout records used by real binaries ------------------------ */

/* SYS_STAT / SYS_FSTAT / SYS_LSTAT / SYS_NEWFSTATAT record: identical to
 * the x86_64 struct stat of musl and glibc. */
struct nsh_stat {
    nsh_u64 st_dev;
    nsh_u64 st_ino;
    nsh_u64 st_nlink;
    nsh_u32 st_mode;
    nsh_u32 st_uid;
    nsh_u32 st_gid;
    nsh_u32 __st_pad0;
    nsh_u64 st_rdev;
    nsh_s64 st_size;
    nsh_s64 st_blksize;
    nsh_s64 st_blocks;
    /* Use explicit names: glibc defines st_atime as st_atim.tv_sec. */
    nsh_s64 st_atime_sec;
    nsh_s64 st_atime_nsec;
    nsh_s64 st_mtime_sec;
    nsh_s64 st_mtime_nsec;
    nsh_s64 st_ctime_sec;
    nsh_s64 st_ctime_nsec;
    nsh_u64 __st_spare[3];
};

/* SYS_GETDENTS64 record header: variable-length (header + name + NUL,
 * padded to 8). Only the fixed part is a complete type here. */
struct nsh_dirent64 {
    nsh_u64 d_ino;
    nsh_u64 d_off;
    nsh_u16 d_reclen;
    nsh_u8  d_type;
    char    d_name[1];      /* flexible; reclen covers the real bytes */
};

struct nsh_timespec {
    nsh_s64 tv_sec;
    nsh_s64 tv_nsec;
};

struct nsh_timeval {
    nsh_s64 tv_sec;
    nsh_s64 tv_usec;
};

/* SYS_TIMES record (struct tms). */
struct nsh_tms {
    nsh_u64 tms_utime;
    nsh_u64 tms_stime;
    nsh_u64 tms_cutime;
    nsh_u64 tms_cstime;
};

/* SYS_IOCTL(TCGETS/TCSETS) record: Linux struct termios. */
struct nsh_termios {
    nsh_u32 c_iflag;
    nsh_u32 c_oflag;
    nsh_u32 c_cflag;
    nsh_u32 c_lflag;
    nsh_u8  c_line;
    nsh_u8  c_cc[19];
    nsh_u32 c_ispeed;
    nsh_u32 c_ospeed;
};

/* Catch accidental kernel/user layout drift at compile time. These records
 * cross the syscall boundary and must retain Linux x86_64 byte offsets. */
typedef char nsh_abi_stat_size_must_be_144[
    sizeof(struct nsh_stat) == 144 ? 1 : -1];
typedef char nsh_abi_stat_size_offset_must_be_48[
    __builtin_offsetof(struct nsh_stat, st_size) == 48 ? 1 : -1];
typedef char nsh_abi_termios_size_must_be_44[
    sizeof(struct nsh_termios) == 44 ? 1 : -1];
typedef char nsh_abi_termios_cc_offset_must_be_17[
    __builtin_offsetof(struct nsh_termios, c_cc) == 17 ? 1 : -1];
typedef char nsh_abi_timespec_size_must_be_16[
    sizeof(struct nsh_timespec) == 16 ? 1 : -1];
typedef char nsh_abi_pollfd_size_must_be_8[
    sizeof(struct nsh_pollfd) == 8 ? 1 : -1];
typedef char nsh_abi_fbwrite_size_must_be_48[
    sizeof(struct nsh_fbwrite) == 48 ? 1 : -1];
typedef char nsh_abi_mouse_size_must_be_32[
    sizeof(struct nsh_mouse) == 32 ? 1 : -1];

/* SYS_IOCTL(TIOCGWINSZ) record: Linux struct winsize. */
struct nsh_winsize {
    nsh_u16 ws_row;
    nsh_u16 ws_col;
    nsh_u16 ws_xpixel;
    nsh_u16 ws_ypixel;
};

/* ---- network + wireless ------------------------------------------------ */

#define NSH_NET_IFNAME 16
#define NSH_NET_SSID   32

#define NSH_NET_TCP 0
#define NSH_NET_UDP 1

/* SYS_NET_INFO: one snapshot of the active interface. Addresses are in
 * host byte order so userland never byte-swaps for printing or the DNS
 * socket API. `up` is nonzero when a NIC is bound and the stack is live. */
struct nsh_netinfo {
    nsh_u32 ip;
    nsh_u32 mask;
    nsh_u32 gw;
    nsh_u32 dns;
    nsh_u8  mac[6];
    nsh_u8  up;
    nsh_u8  link;                 /* 0 ethernet, 1 wifi association */
    char    ifname[NSH_NET_IFNAME];
};

/* SYS_WIFI_SCAN entry. `security`: 0 open, 1 WPA2-PSK. */
struct nsh_wifi_ap {
    char    ssid[NSH_NET_SSID];
    nsh_u8  bssid[6];
    nsh_u8  security;
    nsh_u8  connected;
    nsh_u16 channel;
    nsh_s32 rssi;                 /* dBm, negative */
};

/* SYS_WIFI_STATUS: association state + the addresses DHCP handed out. */
struct nsh_wifi_status {
    char    ssid[NSH_NET_SSID];
    char    ifname[NSH_NET_IFNAME];
    nsh_u8  bssid[6];
    nsh_u8  security;
    nsh_u8  connected;
    nsh_u8  reserved;
    nsh_u16 channel;
    nsh_s32 rssi;
    nsh_u32 ip;
    nsh_u32 gw;
};

typedef char nsh_abi_netinfo_size_must_be_40[
    sizeof(struct nsh_netinfo) == 40 ? 1 : -1];
typedef char nsh_abi_wifi_ap_size_must_be_48[
    sizeof(struct nsh_wifi_ap) == 48 ? 1 : -1];
typedef char nsh_abi_wifi_status_size_must_be_72[
    sizeof(struct nsh_wifi_status) == 72 ? 1 : -1];

#endif
