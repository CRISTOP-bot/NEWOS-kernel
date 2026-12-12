/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/syscall/syscall_posix.c
 * Description: POSIX extension set for the int $0x80 dispatcher.
 * Added: 2026-10-17
 */
#include <syscall/syscall.h>
#include <process/proc_process.h>
#include <process/proc_signal.h>
#include <mm/mm_usercopy.h>
#include <mm/mm_vmm.h>
#include <mm/mm_pmm.h>
#include <mm/mm_heap.h>
#include <fs/vfs.h>
#include <fs/devfs.h>
#include <process/sched.h>
#include <core/core_console.h>
#include <ipc/ipc.h>
#include <core/core.h>
#include <core/core_time.h>
#include <core/core_printk.h>
#include <abi/syscall_abi.h>
#include <iru_string.h>
#include <iru_list.h>

/* Linux-compat socket fd support (dbclient/ssh). */
int net_sock_open(int type, int owner);
int net_sock_connect(int handle, int owner, u32 ip, u16 port, u32 timeout_ms);
int net_sock_bind(int handle, int owner, u16 port);
int net_sock_send(int handle, int owner, const void *buf, u32 len, u32 timeout_ms);
int net_sock_recv(int handle, int owner, void *buf, u32 len, u32 timeout_ms);
int net_sock_close(int handle, int owner);
u32 net_ip_local(void);
u32 net_ip_netmask(void);
void net_mac_get(u8 mac[6]);

/* POSIX extension set for the int $0x80 dispatcher.
 *
 * syscall_dispatch() delegates every number it does not implement itself
 * here: the Linux x86_64 calls an unmodified musl static binary needs at
 * startup and for stdio (memory mapping, stat family, fd management,
 * terminal ioctls, identity getters, clocks, and no-op signal stubs).
 *
 * Return convention matches the rest of the ABI: >= 0 success,
 * SYSCALL_RET_ERROR (-1) failure; no errno objects are exposed. */

/* ---- small shared helpers --------------------------------------------- */

static s64 days_from_civil(s64 y, u32 m, u32 d)
{
    y -= m <= 2;
    s64 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = (u32)(y - era * 400);
    u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (s64)doe - 719468;
}

/* Seconds since the Unix epoch from the CMOS wall clock (best effort:
 * second granularity, no TZ). */
static s64 epoch_now(void)
{
    struct nsh_time t;
    if (core_time_wallclock(&t) != 0)
        return 0;
    s64 days = days_from_civil((s64)t.year, t.mon, t.day);
    return days * 86400 + (s64)t.hour * 3600 + (s64)t.min * 60 + t.sec;
}

static u64 epoch_frac_ns(void)
{
    u64 hz = core_time_hz();
    if (!hz)
        return 0;
    return (core_time_ticks() % hz) * 1000000000ull / hz;
}

/* Resolve a user path against the caller's cwd (same rules as the core
 * dispatcher's make_abs). */
static int posix_abs(struct process *p, const char *in, char *out)
{
    if (!p || !in || !*in)
        return -1;
    if (in[0] == '/') {
        if (strlen(in) >= 512)
            return -1;
        strcpy(out, in);
        return 0;
    }
    size_t cl = strlen(p->cwd);
    size_t il = strlen(in);
    if (cl + 1 + il >= 512)
        return -1;
    memcpy(out, p->cwd, cl);
    size_t n = cl;
    if (n == 0 || out[n - 1] != '/')
        out[n++] = '/';
    memcpy(out + n, in, il + 1);
    return 0;
}

static int posix_user_string(char *out, const void *user_ptr, size_t cap)
{
    size_t done = 0;

    if (cap == 0 || !user_ptr)
        return -1;
    while (done + 1 < cap) {
        u8 c;
        if (copy_from_user(&c, (const u8 *)user_ptr + done, 1) != 0)
            return -1;
        out[done] = (char)c;
        if (c == '\0')
            return 0;
        done++;
    }
    out[cap - 1] = '\0';
    return -1;
}

static struct vfs_file *posix_file(struct process *p, int fd)
{
    if (!p || fd < 0 || fd >= PROCESS_MAX_FDS)
        return NULL;
    return p->fds[fd].file;
}

/* ---- stat family -------------------------------------------------------- */

static void fill_stat(struct vfs_inode *in, struct nsh_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_ino = in->ino;
    st->st_nlink = 1;
    st->st_mode = in->mode;
    st->st_blksize = 4096;
    st->st_size = (s64)in->size;
    if (in->mode & VFS_MODE_DIR)
        st->st_size = 4096;
    st->st_blocks = ((s64)in->size + 511) / 512;
    st->st_atime_sec = st->st_mtime_sec = st->st_ctime_sec =
        (nsh_s64)epoch_now();
}

static long posix_stat_at(struct process *p, u64 upath, u64 ubuf)
{
    static char path[512];
    static char abs[512];
    struct nsh_stat st;

    if (posix_user_string(path, (const void *)(uintptr_t)upath,
                          sizeof(path)) != 0)
        return -14; /* EFAULT */
    if (posix_abs(p, path, abs) != 0)
        return -2; /* ENOENT */
    struct vfs_inode *in = vfs_lookup(abs);
    if (!in)
        return -2; /* ENOENT */
    fill_stat(in, &st);
    if (copy_to_user((void *)(uintptr_t)ubuf, &st, sizeof(st)) != 0)
        return -14; /* EFAULT */
    return 0;
}

/* Linux struct statfs on x86_64 (120 bytes). All NEWOS mounts are RAM
 * backed; report the physical frame pool so `df` shows something honest. */
struct newos_statfs {
    long f_type;
    long f_bsize;
    unsigned long f_blocks;
    unsigned long f_bfree;
    unsigned long f_bavail;
    unsigned long f_files;
    unsigned long f_ffree;
    int f_fsid[2];
    long f_namelen;
    long f_frsize;
    long f_spare[5];
};

static void fill_statfs(struct newos_statfs *st)
{
    memset(st, 0, sizeof(*st));
    st->f_type = 0x858458f6; /* TMPFS_MAGIC */
    st->f_bsize = 4096;
    st->f_frsize = 4096;
    st->f_blocks = pmm_total_frames();
    st->f_bfree = pmm_free_frames();
    st->f_bavail = st->f_bfree;
    st->f_namelen = 255;
}

static long posix_statfs_path(struct process *p, u64 upath, u64 ubuf)
{
    static char path[512];
    static char abs[512];
    struct newos_statfs st;

    if (posix_user_string(path, (const void *)(uintptr_t)upath,
                          sizeof(path)) != 0)
        return -14; /* EFAULT */
    if (posix_abs(p, path, abs) != 0)
        return -2;  /* ENOENT */
    if (!vfs_lookup(abs))
        return -2;
    fill_statfs(&st);
    if (copy_to_user((void *)(uintptr_t)ubuf, &st, sizeof(st)) != 0)
        return -14;
    return 0;
}

static long posix_fstat(struct x64_iframe *f, struct process *p)
{
    struct vfs_file *file = posix_file(p, (int)f->rdi);
    struct nsh_stat st;

    if (!file || !file->inode)
        return SYSCALL_RET_ERROR;
    fill_stat(file->inode, &st);
    if (copy_to_user((void *)(uintptr_t)f->rsi, &st, sizeof(st)) != 0)
        return SYSCALL_RET_ERROR;
    return 0;
}

/* ---- getdents64 --------------------------------------------------------- */

static u8 dt_type(u32 mode)
{
    if ((mode & VFS_MODE_TYPE_MASK) == VFS_MODE_DIR)
        return NSH_DT_DIR;
    if ((mode & VFS_MODE_TYPE_MASK) == VFS_MODE_CHAR)
        return NSH_DT_CHR;
    return NSH_DT_REG;
}

static long posix_getdents64(struct x64_iframe *f, struct process *p)
{
    struct vfs_file *file = posix_file(p, (int)f->rdi);
    u64 cap = f->rdx;
    u64 written = 0;
    size_t want = (size_t)file->offset;
    size_t seen = 0;

    if (!file || !file->inode || !(file->inode->mode & VFS_MODE_DIR))
        return SYSCALL_RET_ERROR;

    struct list_node *node;
    LIST_FOR_EACH(node, &file->inode->children) {
        struct vfs_inode *in = LIST_NODE_ENTRY(node, struct vfs_inode, chain);
        if (seen++ < want)
            continue;
        size_t namelen = strlen(in->name);
        if (namelen >= 256)
            continue;
        size_t reclen = (19 + namelen + 1 + 7) & ~(size_t)7;
        if (written + reclen > cap)
            break;
        u8 rec[32 + 256];
        memset(rec, 0, reclen);
        *(u64 *)(rec + 0) = in->ino;                 /* d_ino */
        *(u64 *)(rec + 8) = (u64)(want + 1);         /* d_off (next index) */
        *(u16 *)(rec + 16) = (u16)reclen;            /* d_reclen */
        rec[18] = dt_type(in->mode);                 /* d_type */
        memcpy(rec + 19, in->name, namelen + 1);
        if (copy_to_user((u8 *)(uintptr_t)f->rsi + written, rec,
                         reclen) != 0)
            break;
        written += reclen;
        want++;
    }
    file->offset = want;
    return (long)written;
}

/* ---- fd management: dup / dup2 / fcntl ---------------------------------- */

/* Clone one fd of `p` onto another slot of the same process (pipe ends
 * share the pipe with a fresh refcounted handle, files get a private copy
 * so offsets stay independent, matching Linux dup). */
/* Compat socket handle for an fd: virtual 100..107 numbers and normal
 * slots installed by dup/dup2 both resolve here (-1 = not a socket). */
static int posix_sock_handle(struct process *p, int fd)
{
    if (fd >= 100 && fd < 108)
        return fd - 100;
    if (p && fd >= 0 && fd < PROCESS_MAX_FDS && p->fds[fd].sock)
        return p->fds[fd].sock - 1;
    return -1;
}

/* Install a compat socket handle into a normal fd slot with a placeholder
 * file (reads/writes are redirected to the net stack by fd number). */
static int posix_sock_install(struct process *p, int to, int handle)
{
    struct vfs_file *nf = kmalloc(sizeof(*nf));

    if (!nf)
        return -1;
    memset(nf, 0, sizeof(*nf));
    nf->flags = VFS_O_READ | VFS_O_WRITE;
    if (p->fds[to].data)
        ipc_pipe_fd_close((struct ipc_pipe_fd *)p->fds[to].data);
    if (p->fds[to].file)
        vfs_close(p->fds[to].file);
    p->fds[to].data = NULL;
    p->fds[to].file = nf;
    p->fds[to].sock = handle + 1;
    return to;
}

static int posix_fd_dup(struct process *p, int from, int to)
{
    struct fd_entry *se = &p->fds[from];
    if (!se->file)
        return -1;
    if (p->fds[to].data)
        ipc_pipe_fd_close((struct ipc_pipe_fd *)p->fds[to].data);
    if (p->fds[to].file)
        vfs_close(p->fds[to].file);
    p->fds[to].file = NULL;
    p->fds[to].data = NULL;
    p->fds[to].sock = 0;

    struct vfs_file *nf = kmalloc(sizeof(*nf));
    if (!nf)
        return -1;
    memcpy(nf, se->file, sizeof(*nf));
    struct ipc_pipe_fd *spf = (struct ipc_pipe_fd *)se->data;
    if (spf && spf->magic == IPC_PIPE_FD_MAGIC) {
        struct ipc_pipe_fd *cpf = ipc_pipe_fd_new(spf->pipe, spf->is_reader);
        if (!cpf) {
            kfree(nf);
            return -1;
        }
        p->fds[to].data = cpf;
    }
    p->fds[to].file = nf;
    p->fds[to].sock = se->sock;
    return to;
}

static int posix_first_free_fd(struct process *p, int start)
{
    for (int i = start; i < PROCESS_MAX_FDS; i++)
        if (!p->fds[i].file)
            return i;
    return -1;
}

static long posix_fcntl(struct x64_iframe *f, struct process *p)
{
    int fd = (int)f->rdi;
    int cmd = (int)f->rsi;
    long arg = (long)f->rdx;
    struct vfs_file *file = posix_file(p, fd);

    if (!file)
        return SYSCALL_RET_ERROR;
    switch (cmd) {
    case NSH_F_DUPFD: {
        if (arg < 0)
            return SYSCALL_RET_ERROR;
        int to = posix_first_free_fd(p, (int)arg);
        if (to < 0 || posix_fd_dup(p, fd, to) < 0)
            return SYSCALL_RET_ERROR;
        return to;
    }
    case NSH_F_GETFD:
        return 0;
    case NSH_F_SETFD:
        return 0;
    case NSH_F_GETFL:
        return (long)file->uflags;
    case NSH_F_SETFL:
        file->uflags = (file->uflags & ~(NSH_O_NONBLOCK | NSH_O_APPEND)) |
                       ((u32)arg & (NSH_O_NONBLOCK | NSH_O_APPEND));
        return 0;
    default:
        return SYSCALL_RET_ERROR;
    }
}

/* ---- ioctl: terminal model ---------------------------------------------- */

/* One flat console behind /dev/serial: termios values are accepted and
 * remembered nowhere; reads still go through the kbd ring, writes through
 * the active console. isatty() succeeds on any console fd, which is the
 * only answer programs actually inspect. */
static const struct nsh_termios posix_termios = {
    .c_iflag = 0000001 | 00000004000 | 00000020,   /* BRKINT|ICRNL|IXON */
    .c_oflag = 0000001 | 0000004,                  /* OPOST|ONLCR */
    .c_cflag = 0010000 | 0000060 | 0000200,        /* B38400|CS8|CREAD */
    .c_lflag = 0000002 | 0000010 | 0000004 |
               0000020 | 0000100,                  /* ISIG|ICANON|ECHO|
                                                    * ECHOE|ECHOK */
    .c_cc = {
        3,   /* VINTR  ^C */
        28,  /* VQUIT  ^\ */
        127, /* VERASE ^? */
        21,  /* VKILL  ^U */
        4,   /* VEOF   ^D */
        0,   /* VTIME */
        1,   /* VMIN */
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
    },
    .c_ispeed = 14,
    .c_ospeed = 14,
};

static void posix_winsize(struct nsh_winsize *ws)
{
    u64 w = 640, h = 400, pitch;
    u32 bpp;
    memset(ws, 0, sizeof(*ws));
    if (fb_present())
        fb_geometry(&w, &h, &pitch, &bpp);
    ws->ws_col = (nsh_u16)(w / 8);
    ws->ws_row = (nsh_u16)(h / 16);
    if (!ws->ws_col)
        ws->ws_col = 80;
    if (!ws->ws_row)
        ws->ws_row = 25;
    ws->ws_xpixel = (nsh_u16)w;
    ws->ws_ypixel = (nsh_u16)h;
}

/* Minimal ifreq/arpreq handling so busybox ifconfig/arp/route ioctls on a
 * compat socket fd report the live eth0 identity instead of failing. */
static long posix_sock_ioctl(struct x64_iframe *f, u64 req)
{
    static u8 kbuf[1024];
    u64 uptr = f->rdx;

    if (!uptr)
        return SYSCALL_RET_ERROR;
    memset(kbuf, 0, sizeof(kbuf));

    /* sockaddr_in at offset 16 of struct ifreq (name[16]). */
    /* SIOCGIFADDR 0x8915, SIOCGIFNETMASK 0x891b, SIOCGIFBRDADDR 0x8919 */
    if (req == 0x8915 || req == 0x891b || req == 0x8919) {
        u32 ip = req == 0x891b ? net_ip_netmask() : net_ip_local();
        if (req == 0x8919)
            ip = net_ip_local();
        memcpy(kbuf, "eth0", 4);
        kbuf[16] = 2; /* AF_INET */
        kbuf[20] = (u8)(ip >> 24);
        kbuf[21] = (u8)(ip >> 16);
        kbuf[22] = (u8)(ip >> 8);
        kbuf[23] = (u8)ip;
        return copy_to_user((void *)(uintptr_t)uptr, kbuf, 32) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    /* SIOCGIFFLAGS 0x8913 */
    if (req == 0x8913) {
        memcpy(kbuf, "eth0", 4);
        kbuf[16] = 0x43; /* IFF_UP | IFF_BROADCAST | IFF_RUNNING (lo byte) */
        return copy_to_user((void *)(uintptr_t)uptr, kbuf, 32) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    /* SIOCGIFHWADDR 0x8927: type at 16 (ARPHRD_ETHER=1), mac at 18. */
    if (req == 0x8927) {
        u8 mac[6];
        memcpy(kbuf, "eth0", 4);
        kbuf[16] = 1;
        net_mac_get(mac);
        memcpy(kbuf + 18, mac, 6);
        return copy_to_user((void *)(uintptr_t)uptr, kbuf, 32) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    /* SIOCGIFCONF 0x8931: ifconf { int len; void *ptr; } + ifreq array. */
    if (req == 0x8931) {
        struct { u32 len; u64 ptr; } ifc;
        if (copy_from_user(&ifc, (const void *)(uintptr_t)uptr,
                           sizeof(ifc)) != 0)
            return SYSCALL_RET_ERROR;
        memcpy(kbuf, "eth0", 4);
        kbuf[16] = 2;
        {
            u32 ip = net_ip_local();
            kbuf[20] = (u8)(ip >> 24);
            kbuf[21] = (u8)(ip >> 16);
            kbuf[22] = (u8)(ip >> 8);
            kbuf[23] = (u8)ip;
        }
        if (ifc.ptr &&
            copy_to_user((void *)(uintptr_t)ifc.ptr, kbuf, 32) != 0)
            return SYSCALL_RET_ERROR;
        ifc.len = 32;
        return copy_to_user((void *)(uintptr_t)uptr, &ifc,
                            sizeof(ifc)) == 0 ? 0 : SYSCALL_RET_ERROR;
    }
    /* SIOCGARP 0x8954: report the requested entry as incomplete (flags 0),
     * which busybox skips, instead of erroring out. */
    if (req == 0x8954) {
        if (copy_from_user(kbuf, (const void *)(uintptr_t)uptr, 68) != 0)
            return SYSCALL_RET_ERROR;
        memset(kbuf + 16, 0, 14);      /* arp_ha */
        memset(kbuf + 32, 0, 4);       /* arp_flags */
        return copy_to_user((void *)(uintptr_t)uptr, kbuf, 68) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    return SYSCALL_RET_ERROR;
}

static long posix_ioctl(struct x64_iframe *f, struct process *p)
{
    int fd = (int)f->rdi;
    u64 req = f->rsi;
    u64 uptr = f->rdx;
    struct vfs_file *file = posix_file(p, fd);

    if (posix_sock_handle(p, fd) >= 0)
        return posix_sock_ioctl(f, req);
    if (!file)
        return SYSCALL_RET_ERROR;
    switch (req) {
    case NSH_TCGETS: {
        struct nsh_termios t = posix_termios;
        return copy_to_user((void *)(uintptr_t)uptr, &t, sizeof(t)) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    case NSH_TCSETS:
    case NSH_TCSETSW:
    case NSH_TCSETSF:
        return 0;
    case NSH_TIOCGWINSZ: {
        struct nsh_winsize ws;
        posix_winsize(&ws);
        return copy_to_user((void *)(uintptr_t)uptr, &ws, sizeof(ws)) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    case NSH_TIOCSWINSZ:
        return 0;
    case NSH_FIONREAD: {
        int zero = 0;
        return copy_to_user((void *)(uintptr_t)uptr, &zero,
                            sizeof(zero)) == 0 ? 0 : SYSCALL_RET_ERROR;
    }
    default:
        return SYSCALL_RET_ERROR;
    }
}

/* ---- memory: mmap / munmap / mprotect / brk ----------------------------- */

static u32 posix_prot_flags(u64 prot)
{
    u32 vf = VMM_PRESENT | VMM_USER | VMM_NX;
    if (prot & NSH_PROT_WRITE)
        vf |= VMM_WRITE;
    if (prot & NSH_PROT_EXEC)
        vf &= ~VMM_NX;
    return vf;
}

static long posix_mmap(struct x64_iframe *f, struct process *p)
{
    uintptr_t hint = (uintptr_t)f->rdi;
    size_t len = (size_t)f->rsi;
    u64 prot = f->rdx;
    u64 flags = f->r10;
    uintptr_t stack_floor;
    uintptr_t va;

    if (!p)
        return SYSCALL_RET_ERROR;
    stack_floor = p->user_stack_start;
    if (!(flags & NSH_MAP_ANONYMOUS))
        return SYSCALL_RET_ERROR;         /* file-backed maps unsupported */
    if (len == 0 || len > (1ull << 34) ||
        len > (size_t)(~(uintptr_t)0) - (PAGE_SIZE - 1))
        return SYSCALL_RET_ERROR;
    len = ALIGN_UP(len, PAGE_SIZE);
    if (flags & NSH_MAP_FIXED) {
        if (hint & (PAGE_SIZE - 1))
            return SYSCALL_RET_ERROR;
        va = hint;
        if (va < USER_SPACE_BASE || va >= stack_floor || va + len < va ||
            va + len > stack_floor)
            return SYSCALL_RET_ERROR;
        /* Replacing existing mappings cannot be rolled back safely yet;
         * reject occupied ranges before changing any page. */
        for (uintptr_t a = va; a < va + len; a += PAGE_SIZE)
            if (vmm_page_lookup(p->space, a, NULL, NULL))
                return SYSCALL_RET_ERROR;
    } else {
        va = p->mmap_next;
        if (hint && !(hint & (PAGE_SIZE - 1)) && hint >= va &&
            hint + len >= hint &&
            hint + len <= stack_floor)
            va = hint;
        if (va + len > stack_floor || va + len < va)
            return SYSCALL_RET_ERROR;
    }

    u32 vf = posix_prot_flags(prot);
    u64 done = 0;
    for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
        if (vmm_alloc_page(p->space, a, vf) != 0) {
            for (uintptr_t undo = va; undo < a; undo += PAGE_SIZE) {
                uintptr_t phys;
                if (vmm_page_lookup(p->space, undo, &phys, NULL)) {
                    vmm_unmap_pages(p->space, undo, 1);
                    pmm_frame_free(phys >> PAGE_SHIFT);
                }
            }
            return SYSCALL_RET_ERROR;
        }
        done += PAGE_SIZE;
    }
    if (!(flags & NSH_MAP_FIXED)) {
        if (done != len)
            return SYSCALL_RET_ERROR;
        p->mmap_next = ALIGN_UP(va + done, PAGE_SIZE);
    } else if (done != len) {
        return SYSCALL_RET_ERROR;
    }
    return (long)va;
}

static long posix_munmap(struct x64_iframe *f, struct process *p)
{
    uintptr_t va = (uintptr_t)f->rdi;
    size_t len = (size_t)f->rsi;

    if (!p || !p->space)
        return SYSCALL_RET_ERROR;
    if ((va & (PAGE_SIZE - 1)) || len == 0 ||
        len > (size_t)(~(uintptr_t)0) - (PAGE_SIZE - 1))
        return SYSCALL_RET_ERROR;
    len = ALIGN_UP(len, PAGE_SIZE);
    if (va + len < va)
        return SYSCALL_RET_ERROR;
    if (va < p->space->user_base || va + len > p->space->user_end)
        return SYSCALL_RET_ERROR;
    for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
        uintptr_t phys;
        u32 flags = 0;
        if (!vmm_page_lookup(p->space, a, &phys, &flags))
            continue;
        if (!(flags & VMM_USER))
            return SYSCALL_RET_ERROR;
        vmm_unmap_pages(p->space, a, 1);
        pmm_frame_free(phys >> PAGE_SHIFT);
    }
    return 0;
}

static long posix_mprotect(struct x64_iframe *f, struct process *p)
{
    uintptr_t va = (uintptr_t)f->rdi;
    size_t len = (size_t)f->rsi;
    u64 prot = f->rdx;

    if (!p || !p->space)
        return SYSCALL_RET_ERROR;
    if ((va & (PAGE_SIZE - 1)) || len == 0 ||
        len > (size_t)(~(uintptr_t)0) - (PAGE_SIZE - 1))
        return SYSCALL_RET_ERROR;
    len = ALIGN_UP(len, PAGE_SIZE);
    if (va + len < va)
        return SYSCALL_RET_ERROR;
    if (va < p->space->user_base || va + len > p->space->user_end)
        return SYSCALL_RET_ERROR;
    u32 vf = posix_prot_flags(prot);
    for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
        uintptr_t phys;
        u32 old = 0;
        if (!vmm_page_lookup(p->space, a, &phys, &old))
            return SYSCALL_RET_ERROR;
        if (!(old & VMM_USER))
            return SYSCALL_RET_ERROR;
        vmm_unmap_pages(p->space, a, 1);
        if (vmm_map_pages(p->space, a, phys, 1, vf) != 0)
            return SYSCALL_RET_ERROR;
    }
    return 0;
}

static long posix_brk(struct x64_iframe *f, struct process *p)
{
    uintptr_t want = (uintptr_t)f->rdi;
    uintptr_t start, limit;

    if (!p)
        return SYSCALL_RET_ERROR;
    start = p->image_end;
    limit = PROCESS_MMAP_BASE;
    if (want == 0)
        return (long)p->brk_cur;
    if (want < start)
        return (long)p->brk_cur;
    if (want > limit)
        return (long)p->brk_cur;

    uintptr_t old_top = ALIGN_UP(p->brk_cur, PAGE_SIZE);
    uintptr_t new_top = ALIGN_UP(want, PAGE_SIZE);
    if (new_top < old_top) {
        for (uintptr_t a = new_top; a < old_top; a += PAGE_SIZE) {
            uintptr_t phys;
            if (vmm_page_lookup(p->space, a, &phys, NULL)) {
                vmm_unmap_pages(p->space, a, 1);
                pmm_frame_free(phys >> PAGE_SHIFT);
            }
        }
    }
    for (uintptr_t a = old_top; a < new_top; a += PAGE_SIZE) {
        if (!vmm_page_lookup(p->space, a, NULL, NULL) &&
            vmm_alloc_page(p->space, a,
                           VMM_USER | VMM_WRITE | VMM_NX) != 0) {
            /* Nothing beyond the old break belongs to the process heap.
             * Release any pages allocated during this failed expansion and
             * leave brk_cur unchanged so malloc never receives unmapped
             * memory as a successful sbrk result. */
            for (uintptr_t undo = old_top; undo < a; undo += PAGE_SIZE) {
                uintptr_t phys;
                if (vmm_page_lookup(p->space, undo, &phys, NULL)) {
                    vmm_unmap_pages(p->space, undo, 1);
                    pmm_frame_free(phys >> PAGE_SHIFT);
                }
            }
            return (long)p->brk_cur;
        }
    }
    p->brk_cur = want;
    return (long)p->brk_cur;
}

/* ---- identity / process group -------------------------------------------- */

static long posix_getppid(struct process *p)
{
    return p ? (long)p->ppid : SYSCALL_RET_ERROR;
}

/* ---- clocks --------------------------------------------------------------- */

static long posix_gettimeofday(struct x64_iframe *f)
{
    struct nsh_timeval tv;
    if (!f->rdi)
        return 0;
    tv.tv_sec = (nsh_s64)epoch_now();
    tv.tv_usec = (nsh_s64)(epoch_frac_ns() / 1000);
    return copy_to_user((void *)(uintptr_t)f->rdi, &tv, sizeof(tv)) == 0
               ? 0 : SYSCALL_RET_ERROR;
}

static long posix_clock_gettime(struct x64_iframe *f)
{
    struct nsh_timespec ts;
    u64 id = f->rdi;

    if (id == 0) {
        ts.tv_sec = (nsh_s64)epoch_now();
        ts.tv_nsec = (nsh_s64)epoch_frac_ns();
    } else {
        u64 hz = core_time_hz();
        u64 t = core_time_ticks();
        ts.tv_sec = hz ? (nsh_s64)(t / hz) : 0;
        ts.tv_nsec = hz ? (nsh_s64)((t % hz) * 1000000000ull / hz) : 0;
    }
    return copy_to_user((void *)(uintptr_t)f->rsi, &ts, sizeof(ts)) == 0
               ? 0 : SYSCALL_RET_ERROR;
}

static long posix_times(struct x64_iframe *f, struct process *p)
{
    struct nsh_tms tms;
    memset(&tms, 0, sizeof(tms));
    tms.tms_utime = core_time_ticks();
    if (p)
        tms.tms_cutime = tms.tms_utime / 2;
    if (f->rdi &&
        copy_to_user((void *)(uintptr_t)f->rdi, &tms, sizeof(tms)) != 0)
        return SYSCALL_RET_ERROR;
    return (long)tms.tms_utime;
}

/* ---- TLS (arch_prctl) ----------------------------------------------------- */

static long posix_arch_prctl(struct x64_iframe *f, struct process *p)
{
    u64 code = f->rdi;
    u64 arg = f->rsi;
    u64 *slot = p ? &p->thread.fsbase : NULL;

    if (!p)
        return SYSCALL_RET_ERROR;
    switch (code) {
    case NSH_ARCH_SET_FS:
        *slot = arg;
        g_user_fsbase = arg;
        arch_set_fsbase(arg);
        return 0;
    case NSH_ARCH_GET_FS:
        return copy_to_user((void *)(uintptr_t)arg, slot,
                            sizeof(u64)) == 0 ? 0 : SYSCALL_RET_ERROR;
    case NSH_ARCH_SET_GS:
    case NSH_ARCH_GET_GS:
        /* GS is unused here; accept symmetrically so startup code that
         * probes both bases does not fail. */
        if (code == NSH_ARCH_GET_GS) {
            u64 zero = 0;
            if (copy_to_user((void *)(uintptr_t)arg, &zero,
                             sizeof(zero)) != 0)
                return SYSCALL_RET_ERROR;
        }
        return 0;
    default:
        return SYSCALL_RET_ERROR;
    }
}

/* ---- truncate family ------------------------------------------------------- */

static int posix_trunc_inode(struct vfs_inode *in, u64 size)
{
    if (!in || !in->ops || !in->ops->truncate)
        return -1;
    return in->ops->truncate(in, (size_t)size) == 0 ? 0 : -1;
}

static long posix_ftruncate(struct x64_iframe *f, struct process *p)
{
    struct vfs_file *file = posix_file(p, (int)f->rdi);
    if (!file)
        return SYSCALL_RET_ERROR;
    return posix_trunc_inode(file->inode, f->rsi) == 0
               ? 0 : SYSCALL_RET_ERROR;
}

/* ---- chmod / chown / fsync ---------------------------------------------- */

/* Mode changes are recorded on the inode (the VFS does not enforce them yet,
 * exactly like the existing umask support). Ownership is a single-user
 * model, so the chown family accepts and discards the ids. */
static long posix_chmod(struct x64_iframe *f, struct process *p, int by_fd)
{
    static char path[512];
    static char abs[512];
    struct vfs_inode *in;

    if (by_fd) {
        struct vfs_file *file = posix_file(p, (int)f->rdi);
        if (!file || !file->inode)
            return SYSCALL_RET_ERROR;
        in = file->inode;
    } else {
        if (posix_user_string(path, (const void *)(uintptr_t)f->rdi,
                              sizeof(path)) != 0)
            return SYSCALL_RET_ERROR;
        if (posix_abs(p, path, abs) != 0)
            return SYSCALL_RET_ERROR;
        in = vfs_lookup(abs);
        if (!in)
            return SYSCALL_RET_ERROR;
    }
    in->mode = (in->mode & VFS_MODE_TYPE_MASK) | (u32)(f->rsi & 07777);
    return 0;
}

/* ---- unlinkat / renameat -------------------------------------------------- */

/* Resolve one *at() path to an absolute VFS path, returning a negative
 * errno on failure. Absolute paths ignore dirfd (Linux semantics).
 * Relative paths with AT_FDCWD resolve against the caller's cwd via
 * posix_abs. A numeric dirfd is validated (EBADF when not an open fd,
 * ENOTDIR when it is not a directory) but, NEWOS having no per-dirfd
 * relative resolution beyond cwd, the path still resolves under cwd:
 * the directory fd is only a validity check, not a search root. That
 * is the documented limitation vs Linux -- musl unlink()/rename() and
 * the busybox rm/mv fast paths pass AT_FDCWD, so they are unaffected;
 * a caller passing a real dirfd with a basename that exists only
 * below that directory gets ENOENT (or acts on a same-named cwd
 * entry) instead of the dirfd-relative entry. */
static int posix_at_abs(struct process *p, int dirfd, const char *path,
                        char *abs)
{
    if (!path || !*path)
        return -2; /* ENOENT: empty path (AT_EMPTY_PATH unsupported) */
    if (path[0] != '/') {
        if (dirfd == NSH_AT_FDCWD) {
            /* cwd-relative, resolved below */
        } else if (dirfd < 0) {
            return -9; /* EBADF */
        } else {
            struct vfs_file *df = posix_file(p, dirfd);

            if (!df || !df->inode)
                return -9; /* EBADF */
            if (!(df->inode->mode & VFS_MODE_DIR))
                return -20; /* ENOTDIR */
            /* Valid directory fd: fall through to cwd resolution. */
        }
    }
    return posix_abs(p, path, abs) == 0 ? 0 : -2; /* ENOENT */
}

static int posix_trailing_slash(const char *path)
{
    size_t n = strlen(path);

    return n > 1 && path[n - 1] == '/';
}

static long posix_unlinkat(struct process *p, int dirfd, u64 upath, u64 flags)
{
    static char path[512];
    static char abs[512];
    struct vfs_inode *in;
    int is_dir, rc;

    if (posix_user_string(path, (const void *)(uintptr_t)upath,
                          sizeof(path)) != 0)
        return -14; /* EFAULT */
    if (flags & ~(u64)(NSH_AT_REMOVEDIR | NSH_AT_EMPTY_PATH))
        return -22; /* EINVAL: unknown flags */
    rc = posix_at_abs(p, dirfd, path, abs);
    if (rc != 0)
        return rc;
    in = vfs_lookup(abs);
    if (!in)
        return -2; /* ENOENT */
    is_dir = (in->mode & VFS_MODE_TYPE_MASK) == VFS_MODE_DIR;
    if (flags & NSH_AT_REMOVEDIR) {
        /* vfs_unlink removes an empty directory (there is no vfs_rmdir). */
        if (!is_dir)
            return -20; /* ENOTDIR */
        if (!list_is_empty(&in->children))
            return -39; /* ENOTEMPTY */
    } else {
        if (is_dir)
            return -21; /* EISDIR */
        if (posix_trailing_slash(path))
            return -20; /* ENOTDIR */
    }
    if (vfs_unlink(abs) != 0)
        return -13; /* EACCES: refused by a synthetic/read-only tree */
    return 0;
}

static long posix_renameat(struct process *p, int olddirfd, u64 uold,
                           int newdirfd, u64 unew)
{
    static char opath[512], npath[512];
    static char oabs[512], nabs[512];
    static char pbuf[512];
    struct vfs_inode *src, *dst;
    const char *base;
    size_t olen;
    int src_dir, dst_dir = 0, rc;

    if (posix_user_string(opath, (const void *)(uintptr_t)uold,
                          sizeof(opath)) != 0)
        return -14; /* EFAULT */
    if (posix_user_string(npath, (const void *)(uintptr_t)unew,
                          sizeof(npath)) != 0)
        return -14; /* EFAULT */
    rc = posix_at_abs(p, olddirfd, opath, oabs);
    if (rc != 0)
        return rc;
    rc = posix_at_abs(p, newdirfd, npath, nabs);
    if (rc != 0)
        return rc;

    src = vfs_lookup(oabs);
    if (!src)
        return -2; /* ENOENT */
    src_dir = (src->mode & VFS_MODE_TYPE_MASK) == VFS_MODE_DIR;
    if (!src_dir && posix_trailing_slash(opath))
        return -20; /* ENOTDIR */

    dst = vfs_lookup(nabs);
    if (dst)
        dst_dir = (dst->mode & VFS_MODE_TYPE_MASK) == VFS_MODE_DIR;
    if (dst && src_dir && !dst_dir)
        return -20; /* ENOTDIR: directory onto non-directory */
    if (dst && !src_dir && dst_dir)
        return -21; /* EISDIR: non-directory onto directory */
    if (!src_dir && posix_trailing_slash(npath))
        return -20; /* ENOTDIR: trailing slash forces a directory */
    if (dst == src)
        return 0; /* rename onto itself is a no-op */
    if (dst && dst_dir && !list_is_empty(&dst->children))
        return -39; /* ENOTEMPTY */

    if (src_dir) {
        olen = strlen(oabs);
        while (olen > 1 && oabs[olen - 1] == '/')
            olen--;
        if ((olen == 1 && nabs[1] != '\0') ||
            (strncmp(nabs, oabs, olen) == 0 && nabs[olen] == '/'))
            return -22; /* EINVAL: move a directory into its own subtree */
    }

    /* The destination parent must exist and be a directory. */
    base = strrchr(nabs, '/');
    if (base && base != nabs) {
        size_t plen = (size_t)(base - nabs);
        struct vfs_inode *par;

        memcpy(pbuf, nabs, plen);
        pbuf[plen] = '\0';
        par = vfs_lookup(pbuf);
        if (!par)
            return -2; /* ENOENT */
        if (!(par->mode & VFS_MODE_DIR))
            return -20; /* ENOTDIR */
    }
    base = base ? base + 1 : nabs;
    if (strlen(base) >= sizeof(src->name))
        return -36; /* ENAMETOOLONG */

    if (vfs_rename(oabs, nabs) != 0)
        return -18; /* EXDEV: vfs_rename is limited to the in-memory
                     * tree; EXDEV lets callers (busybox mv) fall back
                     * to copy + unlink across trees */
    return 0;
}

/* ---- readiness: poll(2) / select(2) / pselect6(2) ------------------------ */

#define POSIX_WAIT_MAX_FDS 64

static struct ipc_pipe_fd *posix_pipe_of(struct process *p, int fd)
{
    struct ipc_pipe_fd *pf;

    if (!p || fd < 0 || fd >= PROCESS_MAX_FDS || !p->fds[fd].file)
        return NULL;
    pf = (struct ipc_pipe_fd *)p->fds[fd].data;
    if (!pf || pf->magic != IPC_PIPE_FD_MAGIC)
        return NULL;
    return pf;
}

/* Revents for one fd. Regular files never block in the VFS, so they are
 * reported ready for whatever was asked; the console reports readable only
 * while bytes are queued (the same ring SYS_READ consumes). */
static short posix_fd_revents(struct process *p, int fd, short want)
{
    struct ipc_pipe_fd *pf;

    if (!p)
        return NSH_POLLNVAL;
    /* Linux-compat socket fds (dbclient/ssh). */
    if (fd >= 100 && fd < 108)
        return want & (NSH_POLLIN | NSH_POLLOUT);
    if (fd < 0 || fd >= PROCESS_MAX_FDS || !p->fds[fd].file)
        return NSH_POLLNVAL;

    pf = posix_pipe_of(p, fd);
    if (pf) {
        short rev = 0;
        if (want & NSH_POLLIN) {
            if (ipc_pipe_avail(pf->pipe) > 0)
                rev |= NSH_POLLIN;
            if (pf->is_reader && pf->pipe->writer_count == 0)
                rev |= NSH_POLLIN | NSH_POLLHUP;
        }
        if (want & NSH_POLLOUT) {
            if (!pf->is_reader) {
                if (pf->pipe->reader_count == 0)
                    rev |= NSH_POLLERR | NSH_POLLOUT;
                else if (ipc_pipe_avail(pf->pipe) < IPC_PIPE_CAPACITY)
                    rev |= NSH_POLLOUT;
            }
        }
        return rev;
    }

    if (fd == STDIN_FILENO && devfs_is_serial(p->fds[fd].file)) {
        short rev = 0;
        if ((want & NSH_POLLIN) && core_console_rx_available() > 0)
            rev |= NSH_POLLIN;
        if (want & NSH_POLLOUT)
            rev |= NSH_POLLOUT;
        return rev;
    }

    return want & (NSH_POLLIN | NSH_POLLOUT);
}

/* Tick budget for a millisecond timeout; -1 means "wait forever". */
static u64 posix_timeout_ticks(long ms)
{
    u64 hz = core_time_hz();

    if (ms <= 0)
        return 0;
    if (ms > 3600000)
        ms = 3600000;
    if (!hz)
        hz = 1000;
    return (u64)ms * hz / 1000 + 1;
}

/* Sleep one small slice, yielding to peers. A published handoff returns
 * straight to the interrupt epilogue (see AGENT.md): the frame re-enters
 * this syscall when the process is scheduled again. */
static int posix_wait_slice(struct x64_iframe *f)
{
    if (sched_yield(f))
        return 1;
    core_time_delay_us(1000);
    return 0;
}

static long posix_poll(struct x64_iframe *f, struct process *p)
{
    struct nsh_pollfd fds[POSIX_WAIT_MAX_FDS];
    u64 uptr = f->rdi;
    u64 count = f->rsi;
    long timeout = (long)f->rdx;
    u64 start = core_time_ticks();
    u64 budget = posix_timeout_ticks(timeout);
    int infinite = timeout < 0;

    if (!p || count > POSIX_WAIT_MAX_FDS)
        return SYSCALL_RET_ERROR;
    if (count && copy_from_user(fds, (const void *)(uintptr_t)uptr,
                                count * sizeof(fds[0])) != 0)
        return SYSCALL_RET_ERROR;

    for (;;) {
        long ready = 0;
        for (u64 i = 0; i < count; i++) {
            fds[i].revents = (nsh_u16)posix_fd_revents(p, fds[i].fd,
                                                       (short)fds[i].events);
            if (fds[i].revents)
                ready++;
        }
        if (ready > 0 || (!infinite && core_time_ticks() - start >= budget)) {
            if (count && copy_to_user((void *)(uintptr_t)uptr, fds,
                                      count * sizeof(fds[0])) != 0)
                return SYSCALL_RET_ERROR;
            return ready;
        }
        if (posix_wait_slice(f))
            return 0;
    }
}

/* Shared select core: the fd_sets are 1024-bit masks. NEWOS processes
 * have PROCESS_MAX_FDS slots plus the Linux-compat socket numbers
 * 100..107, so the first 128 bits are honoured (two u64 words). */
#define SELECT_WORDS 2

static int select_word_has(const u64 *bits, int fd)
{
    return (int)((bits[fd >> 6] >> (fd & 63)) & 1ull);
}

static void select_word_set(u64 *bits, int fd)
{
    bits[fd >> 6] |= 1ull << (fd & 63);
}

static int posix_select_bits(struct process *p, const u64 *rbits,
                             const u64 *wbits, u64 *rout, u64 *wout,
                             u64 *eout)
{
    u64 r[SELECT_WORDS] = { 0, 0 }, w[SELECT_WORDS] = { 0, 0 };
    u64 e[SELECT_WORDS] = { 0, 0 };
    int ready = 0;

    for (int fd = 0; fd < 64 * SELECT_WORDS; fd++) {
        short want = 0;
        if (select_word_has(rbits, fd))
            want |= NSH_POLLIN;
        if (select_word_has(wbits, fd))
            want |= NSH_POLLOUT;
        if (!want)
            continue;
        short rev = posix_fd_revents(p, fd, want);
        if (rev & NSH_POLLNVAL) {
            select_word_set(e, fd);
            ready++;
        } else {
            if (rev & (NSH_POLLIN | NSH_POLLHUP))
                select_word_set(r, fd);
            if (rev & NSH_POLLOUT)
                select_word_set(w, fd);
            if (rev & NSH_POLLERR)
                select_word_set(e, fd);
            if (rev & (NSH_POLLIN | NSH_POLLOUT | NSH_POLLERR | NSH_POLLHUP))
                ready++;
        }
    }
    for (int i = 0; i < SELECT_WORDS; i++) {
        rout[i] = r[i];
        wout[i] = w[i];
        eout[i] = e[i];
    }
    return ready;
}

static long posix_select_wait(struct x64_iframe *f, struct process *p,
                              u64 ur, u64 uw, u64 ue, long timeout_ms)
{
    u64 rbits[SELECT_WORDS] = { 0, 0 }, wbits[SELECT_WORDS] = { 0, 0 };
    u64 ebits[SELECT_WORDS] = { 0, 0 };
    u64 start = core_time_ticks();
    u64 budget = posix_timeout_ticks(timeout_ms);
    int infinite = timeout_ms < 0;
    size_t setbytes = sizeof(rbits);

    if ((ur && copy_from_user(rbits, (const void *)(uintptr_t)ur,
                               setbytes) != 0) ||
        (uw && copy_from_user(wbits, (const void *)(uintptr_t)uw,
                               setbytes) != 0) ||
        (ue && copy_from_user(ebits, (const void *)(uintptr_t)ue,
                               setbytes) != 0))
        return SYSCALL_RET_ERROR;
    (void)ebits; /* exception inputs are reported, not waited on */

    for (;;) {
        u64 ro[SELECT_WORDS], wo[SELECT_WORDS], eo[SELECT_WORDS];
        int ready = posix_select_bits(p, rbits, wbits, ro, wo, eo);
        int done = ready > 0 ||
                   (!infinite && core_time_ticks() - start >= budget);

        if (done) {
            /* POSIX clears the sets that did not fire. */
            if ((ur && copy_to_user((void *)(uintptr_t)ur, ro,
                                     setbytes) != 0) ||
                (uw && copy_to_user((void *)(uintptr_t)uw, wo,
                                     setbytes) != 0) ||
                (ue && copy_to_user((void *)(uintptr_t)ue, eo,
                                     setbytes) != 0))
                return SYSCALL_RET_ERROR;
            return ready;
        }
        if (posix_wait_slice(f))
            return 0;
    }
}

static long posix_pselect6(struct x64_iframe *f, struct process *p)
{
    long timeout_ms = -1;

    if (f->r8) {                       /* struct timespec *timeout */
        struct nsh_timespec ts;
        if (copy_from_user(&ts, (const void *)(uintptr_t)f->r8,
                           sizeof(ts)) != 0)
            return SYSCALL_RET_ERROR;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0)
            timeout_ms = 0;
        else
            timeout_ms = (long)(ts.tv_sec * 1000 +
                                (ts.tv_nsec + 999999) / 1000000);
    }
    return posix_select_wait(f, p, f->rsi, f->rdx, f->r10, timeout_ms);
}

static long posix_select(struct x64_iframe *f, struct process *p)
{
    long timeout_ms = -1;

    if (f->r8) {                       /* struct timeval *timeout */
        struct nsh_timeval tv;
        if (copy_from_user(&tv, (const void *)(uintptr_t)f->r8,
                           sizeof(tv)) != 0)
            return SYSCALL_RET_ERROR;
        if (tv.tv_sec < 0 || tv.tv_usec < 0)
            timeout_ms = 0;
        else
            timeout_ms = (long)(tv.tv_sec * 1000 + (tv.tv_usec + 999) / 1000);
    }
    return posix_select_wait(f, p, f->rsi, f->rdx, f->r10, timeout_ms);
}

/* ---- misc ------------------------------------------------------------------ */

static u64 s_rng_state;

static long posix_getrandom(struct x64_iframe *f, struct process *p)
{
    u8 buf[256];
    u64 want = f->rsi;
    u64 done = 0;

    if (!p || !f->rdi || want == 0)
        return want == 0 ? 0 : SYSCALL_RET_ERROR;
    if (!s_rng_state)
        s_rng_state = core_time_ticks() * 2862933555777941757ull + 3037000499;
    while (done < want) {
        size_t chunk = want - done > sizeof(buf) ? sizeof(buf)
                                                 : (size_t)(want - done);
        for (size_t i = 0; i < chunk; i++) {
            s_rng_state ^= s_rng_state << 13;
            s_rng_state ^= s_rng_state >> 7;
            s_rng_state ^= s_rng_state << 17;
            buf[i] = (u8)(s_rng_state >> 33);
        }
        if (copy_to_user((u8 *)(uintptr_t)f->rdi + done, buf, chunk) != 0)
            return done ? (long)done : SYSCALL_RET_ERROR;
        done += chunk;
    }
    return (long)done;
}

/* readv/writev: static musl's stdio uses writev for buffered output.  The
 * core READ/WRITE cases already contain the pipe, append and VFS semantics,
 * so replay each iovec through the dispatcher instead of duplicating them.
 * The synthetic frame keeps the original user RIP/vector, which makes a
 * blocking READ/WRITE park correctly and re-enter the original syscall. */
static long posix_rwv(struct x64_iframe *f, int write_op)
{
    u64 iov = (u64)f->rsi;
    u64 count = (u64)f->rdx;
    long total = 0;

    if (count > 1024)
        return SYSCALL_RET_ERROR;
    for (u64 i = 0; i < count; i++) {
        u64 pair[2];
        struct x64_iframe sub;
        long n;

        if (copy_from_user(pair, (const void *)(uintptr_t)(iov + i * 16),
                           sizeof(pair)) != 0)
            return total ? total : SYSCALL_RET_ERROR;
        if (!pair[1])
            continue;

        sub = *f;
        sub.rax = write_op ? SYS_WRITE : SYS_READ;
        sub.rdi = f->rdi;
        sub.rsi = pair[0];
        sub.rdx = pair[1];
        n = syscall_dispatch(&sub);
        if (n < 0)
            return total ? total : n;
        total += n;
        if ((u64)n < pair[1])
            break;
    }
    return total;
}

long syscall_posix(struct x64_iframe *f, u64 nr)
{
    struct process *p = process_current();

    switch (nr) {
    case SYS_WRITEV:    return posix_rwv(f, 1);
    case SYS_READV:     return posix_rwv(f, 0);
    /* Memory. */
    case SYS_MMAP:      return posix_mmap(f, p);
    case SYS_MUNMAP:    return posix_munmap(f, p);
    case SYS_MPROTECT:  return posix_mprotect(f, p);
    case SYS_BRK:       return posix_brk(f, p);
    case SYS_MADVISE:   return 0;

    /* fd management. */
    case SYS_DUP: {
        int from = (int)f->rdi;

        if (!p)
            return SYSCALL_RET_ERROR;
        if (from >= 100 && from < 108) {
            int to = posix_first_free_fd(p, 0);
            if (to < 0)
                return SYSCALL_RET_ERROR;
            return posix_sock_install(p, to, from - 100) >= 0
                       ? to : SYSCALL_RET_ERROR;
        }
        {
            int to = posix_first_free_fd(p, 0);
            if (to < 0 || posix_fd_dup(p, from, to) < 0)
                return SYSCALL_RET_ERROR;
            return to;
        }
    }
    case SYS_DUP2: {
        int from = (int)f->rdi, to = (int)f->rsi;

        if (!p)
            return SYSCALL_RET_ERROR;
        if (from >= 100 && from < 108) {
            if (to >= 100 && to < 108)
                return to; /* cosmetic alias; rare */
            if (to < 0 || to >= PROCESS_MAX_FDS)
                return SYSCALL_RET_ERROR;
            return posix_sock_install(p, to, from - 100) >= 0
                       ? to : SYSCALL_RET_ERROR;
        }
        if (from == to && from >= 0 && from < PROCESS_MAX_FDS &&
            p->fds[from].file)
            return to;
        if (from < 0 || from >= PROCESS_MAX_FDS ||
            to < 0 || to >= PROCESS_MAX_FDS || !p->fds[from].file)
            return SYSCALL_RET_ERROR;
        if (to >= 100)
            return SYSCALL_RET_ERROR;
        if (posix_fd_dup(p, from, to) < 0)
            return SYSCALL_RET_ERROR;
        return to;
    }
    case SYS_FCNTL:     return posix_fcntl(f, p);
    case SYS_IOCTL:     return posix_ioctl(f, p);

    /* Filesystem. */
    case SYS_STAT:
    case SYS_LSTAT:     return posix_stat_at(p, f->rdi, f->rsi);
    case SYS_STATFS:    return posix_statfs_path(p, f->rdi, f->rsi);
    case SYS_SYSLOG: {
        /* dmesg: 3=READ_ALL, 4=READ_CLEAR, 5=CLEAR, 6=READ_LEN. */
        int action = (int)f->rdi;
        if (action == 6)
            return (long)klog_length();
        if (action == 10) /* SYSLOG_ACTION_SIZE_BUFFER */
            return 65536;
        if (action == 5)
            return 0; /* ring is append-only; no destructive clear */
        if (action == 3 || action == 4) {
            static u8 logbuf[4096];
            u32 len = (u32)f->rdx;
            if (!f->rsi || len == 0)
                return 0;
            if (len > sizeof(logbuf))
                len = sizeof(logbuf);
            size_t n = klog_copy_last(logbuf, len);
            if (copy_to_user((void *)(uintptr_t)f->rsi, logbuf, n) != 0)
                return -14;
            return (long)n;
        }
        return 0;
    }
    case SYS_FSTATFS: {
        struct newos_statfs st;
        if (!posix_file(p, (int)f->rdi))
            return -9; /* EBADF */
        fill_statfs(&st);
        if (copy_to_user((void *)(uintptr_t)f->rsi, &st, sizeof(st)) != 0)
            return -14;
        return 0;
    }
    case SYS_NEWFSTATAT: return posix_stat_at(p, f->rsi, f->rdx);
    case SYS_FSTAT:     return posix_fstat(f, p);
    case SYS_GETDENTS64: return posix_getdents64(f, p);
    case SYS_ACCESS: {
        static char path[512];
        static char abs[512];
        if (posix_user_string(path, (const void *)(uintptr_t)f->rdi,
                              sizeof(path)) != 0)
            return SYSCALL_RET_ERROR;
        if (posix_abs(p, path, abs) != 0)
            return SYSCALL_RET_ERROR;
        return vfs_lookup(abs) ? 0 : SYSCALL_RET_ERROR;
    }
    case SYS_TRUNCATE: {
        static char path[512];
        static char abs[512];
        if (posix_user_string(path, (const void *)(uintptr_t)f->rdi,
                              sizeof(path)) != 0)
            return SYSCALL_RET_ERROR;
        if (posix_abs(p, path, abs) != 0)
            return SYSCALL_RET_ERROR;
        return posix_trunc_inode(vfs_lookup(abs), f->rsi) == 0
                   ? 0 : SYSCALL_RET_ERROR;
    }
    case SYS_FTRUNCATE: return posix_ftruncate(f, p);
    case SYS_FSYNC:
    case SYS_FDATASYNC: return 0;     /* RAM-backed VFS: nothing to flush */
    case SYS_CHMOD:
    case SYS_FCHMOD:    return posix_chmod(f, p, nr == SYS_FCHMOD);
    case SYS_CHOWN:
    case SYS_FCHOWN:    return 0;     /* single-user model */
    case SYS_READLINK:  return -22;   /* -EINVAL: the VFS has no symlinks */
    case SYS_UNLINKAT:  return posix_unlinkat(p, (int)f->rdi, f->rsi, f->rdx);
    case SYS_RENAMEAT:  return posix_renameat(p, (int)f->rdi, f->rsi,
                                              (int)f->rdx, f->r10);

    /* Identity / process groups.  Single-user model: everyone is
     * root (uid/gid 0), so the setters are no-op successes and the
     * resuid/resgid triples are all zero.  getresuid matters in
     * practice: bash leaves current_user.uid at -1 when it fails and
     * then getpwuid(-1) misses, losing HOME/USER. */
    case SYS_GETUID:
    case SYS_GETGID:
    case SYS_GETEUID:
    case SYS_GETEGID:   return 0;
    case SYS_SETUID:
    case SYS_SETGID:
    case SYS_SETRESUID:
    case SYS_SETRESGID:
    case SYS_SETGROUPS: return 0;
    case SYS_GETRESUID:
    case SYS_GETRESGID: {
        u32 zero = 0;
        if ((f->rdi && copy_to_user((void *)(uintptr_t)f->rdi, &zero,
                                     sizeof(zero)) != 0) ||
            (f->rsi && copy_to_user((void *)(uintptr_t)f->rsi, &zero,
                                     sizeof(zero)) != 0) ||
            (f->rdx && copy_to_user((void *)(uintptr_t)f->rdx, &zero,
                                     sizeof(zero)) != 0))
            return -14;                 /* -EFAULT */
        return 0;
    }
    case SYS_GETGROUPS: {
        /* One supplementary group: gid 0. */
        if ((int)f->rdi == 0)
            return 1;
        if ((int)f->rdi < 1 || !f->rsi)
            return -22;                 /* -EINVAL */
        u32 zero = 0;
        if (copy_to_user((void *)(uintptr_t)f->rsi, &zero,
                         sizeof(zero)) != 0)
            return -14;                 /* -EFAULT */
        return 1;
    }
    case SYS_GETPPID:   return posix_getppid(p);
    case SYS_GETPGRP:   return p ? (long)p->pid : SYSCALL_RET_ERROR;
    case SYS_SETSID:    return p ? (long)p->pid : SYSCALL_RET_ERROR;
    case SYS_UMASK:     return 0000022;

    /* Clocks. */
    case SYS_GETTIMEOFDAY: return posix_gettimeofday(f);
    case SYS_CLOCK_GETTIME: return posix_clock_gettime(f);
    case SYS_TIMES:     return posix_times(f, p);

    /* Signals. */
    case SYS_RT_SIGACTION:  return signal_sys_rt_sigaction(f, p);
    case SYS_RT_SIGPROCMASK:return signal_sys_rt_sigprocmask(f, p);
    case SYS_RT_SIGRETURN:  return signal_sys_rt_sigreturn(f, p);
    case SYS_RT_SIGPENDING: return signal_sys_rt_sigpending(f, p);
    case SYS_RT_SIGSUSPEND: return signal_sys_rt_sigsuspend(f, p);
    case SYS_SIGALTSTACK:   return signal_sys_sigaltstack(f, p);
    case SYS_SET_TID_ADDRESS:
        return (long)(p ? p->pid : 0);

    /* TLS base management. */
    case SYS_ARCH_PRCTL: return posix_arch_prctl(f, p);

    /* Random. */
    case SYS_GETRANDOM: return posix_getrandom(f, p);

    /* Readiness: consoles, pipes and the always-ready VFS files. */
    case SYS_POLL:      return posix_poll(f, p);
    case SYS_SELECT:    return posix_select(f, p);
    case SYS_PSELECT6:  return posix_pselect6(f, p);

    /* ---- Linux socket compat (minimal, for dbclient/ssh) --------------- */
    case SYS_SOCKET: {
        /* rdi=domain, rsi=type, rdx=proto */
        int domain = (int)f->rdi;
        int type = (int)f->rsi & 0xff; /* strip SOCK_NONBLOCK/CLOEXEC flags */
        if (!p || domain != 2 /*AF_INET*/ || (type != 1 && type != 2))
            return SYSCALL_RET_ERROR;
        int h = net_sock_open(type == 2 ? 1 : 0, (int)p->pid);
        if (h < 0)
            return SYSCALL_RET_ERROR;
        return 100 + h; /* compat fd */
    }
    case SYS_CONNECT: {
        /* rdi=fd, rsi=addr, rdx=addrlen */
        int fd = (int)f->rdi;
        struct { u16 fam; u16 port; u32 addr; u8 zero[8]; } sa;
        if (!p || fd < 100 || fd >= 108)
            return SYSCALL_RET_ERROR;
        if (copy_from_user(&sa, (const void *)(uintptr_t)f->rsi, sizeof(sa)) != 0)
            return SYSCALL_RET_ERROR;
        /* port/addr are network order */
        u16 port = (u16)((sa.port >> 8) | (sa.port << 8));
        u32 ip = ((u32)sa.addr & 0xff) << 24 | ((u32)(sa.addr >> 8) & 0xff) << 16 |
                 ((u32)(sa.addr >> 16) & 0xff) << 8 | ((u32)(sa.addr >> 24) & 0xff);
        return net_sock_connect(fd - 100, (int)p->pid, ip, port, 15000);
    }
    case SYS_SENDTO: {
        /* rdi=fd rsi=buf rdx=len r10=flags r8=addr r9=addrlen */
        int fd = (int)f->rdi;
        static u8 sbuf[2048];
        u32 len = (u32)f->rdx;
        if (!p || fd < 100 || fd >= 108) return SYSCALL_RET_ERROR;
        if (len > sizeof(sbuf)) len = sizeof(sbuf);
        if (copy_from_user(sbuf, (const void *)(uintptr_t)f->rsi, len) != 0)
            return SYSCALL_RET_ERROR;
        return net_sock_send(fd - 100, (int)p->pid, sbuf, len, 30000);
    }
    case SYS_RECVFROM: {
        int fd = (int)f->rdi;
        static u8 rbuf[2048];
        u32 len = (u32)f->rdx;
        if (!p || fd < 100 || fd >= 108) return SYSCALL_RET_ERROR;
        if (len > sizeof(rbuf)) len = sizeof(rbuf);
        long n = net_sock_recv(fd - 100, (int)p->pid, rbuf, len, 30000);
        if (n > 0 && copy_to_user((void *)(uintptr_t)f->rsi, rbuf, (size_t)n) != 0)
            return SYSCALL_RET_ERROR;
        /* src addr not filled (enough for TCP client) */
        return n;
    }
    case SYS_SENDMSG:
    case SYS_RECVMSG:
        return SYSCALL_RET_ERROR;
    case SYS_SHUTDOWN: {
        int fd = (int)f->rdi;
        if (!p || fd < 100 || fd >= 108) return SYSCALL_RET_ERROR;
        return net_sock_close(fd - 100, (int)p->pid);
    }
    case SYS_BIND:
    case SYS_LISTEN:
    case SYS_ACCEPT:
        return SYSCALL_RET_ERROR;
    case SYS_GETSOCKNAME:
    case SYS_GETPEERNAME: {
        int fd = (int)f->rdi;
        /* A plain file/console fd is not a socket.  Returning success
         * here made bash's isnetconn() believe stdin was an sshd
         * connection and source ~/.bashrc for every -c command. */
        if (!(fd >= 100 && fd < 108) &&
            !(p && fd >= 0 && fd < PROCESS_MAX_FDS && p->fds[fd].sock))
            return -88;                 /* -ENOTSOCK */
        /* return a zeroed sockaddr_in */
        struct { u16 fam; u16 port; u32 addr; u8 zero[8]; } sa;
        memset(&sa, 0, sizeof(sa));
        sa.fam = 2;
        if (f->rsi && f->rdx) {
            u32 alen = sizeof(sa);
            copy_to_user((void *)(uintptr_t)f->rsi, &sa, sizeof(sa));
            copy_to_user((void *)(uintptr_t)f->rdx, &alen, sizeof(alen));
        }
        return 0;
    }
    case SYS_SOCKETPAIR:
        return SYSCALL_RET_ERROR;
    case SYS_SETSOCKOPT:
    case SYS_GETSOCKOPT: {
        int fd = (int)f->rdi;
        if (!(fd >= 100 && fd < 108) &&
            !(p && fd >= 0 && fd < PROCESS_MAX_FDS && p->fds[fd].sock))
            return -88;                 /* -ENOTSOCK */
        return 0;
    }

    /* ---- glibc/static-linux compatibility gaps ----------------------- */

    case SYS_PREAD64: {
        if (!p)
            return SYSCALL_RET_ERROR;
        int fd = (int)f->rdi;
        void *ubuf = (void *)(uintptr_t)f->rsi;
        size_t len = (size_t)f->rdx;
        s64 off = (s64)f->r10;
        struct vfs_file *file = posix_file(p, fd);
        if (!file || off < 0)
            return SYSCALL_RET_ERROR;
        /* Emulate pread by temporarily moving the file offset. Single-core
         * cooperative kernel: no concurrent fd users. */
        u64 saved = file->offset;
        file->offset = (u64)off;
        static u8 kbuf[512];
        long total = 0;
        while ((size_t)total < len) {
            size_t chunk = len - (size_t)total > sizeof(kbuf)
                               ? sizeof(kbuf)
                               : len - (size_t)total;
            int n = vfs_read(file, kbuf, chunk);
            if (n < 0) {
                total = total ? total : SYSCALL_RET_ERROR;
                break;
            }
            if (n == 0)
                break;
            if (copy_to_user((u8 *)ubuf + total, kbuf, (size_t)n) != 0) {
                total = total ? total : SYSCALL_RET_ERROR;
                break;
            }
            total += n;
            if ((size_t)n < chunk)
                break;
        }
        file->offset = saved;
        return total;
    }

    case SYS_MREMAP:
        /* No in-place remap support yet; glibc sometimes probes it. */
        return SYSCALL_RET_ERROR;

    case SYS_OPENAT: {
        if (!p)
            return SYSCALL_RET_ERROR;
        int dirfd = (int)f->rdi;
        static char path[512];
        static char abs[512];
        if (posix_user_string(path, (const void *)(uintptr_t)f->rsi,
                              sizeof(path)) != 0)
            return SYSCALL_RET_ERROR;

        int lflags = (int)f->rdx;
        int flags = 0;
        int acc = lflags & NSH_O_ACCMODE;
        if (acc == NSH_O_RDONLY)
            flags = VFS_O_READ;
        else if (acc == NSH_O_WRONLY)
            flags = VFS_O_WRITE;
        else if (acc == NSH_O_RDWR)
            flags = VFS_O_READ | VFS_O_WRITE;
        else
            return SYSCALL_RET_ERROR;
        if (lflags & NSH_O_CREAT)
            flags |= VFS_O_CREATE;

        const char *use = path;
        if (path[0] != '/') {
            if (dirfd != -100) /* AT_FDCWD */
                return SYSCALL_RET_ERROR;
            if (posix_abs(p, path, abs) != 0)
                return SYSCALL_RET_ERROR;
            use = abs;
        }

        int fd = posix_first_free_fd(p, 0);
        if (fd < 0)
            return SYSCALL_RET_ERROR;
        struct vfs_file *file = vfs_open(use, flags);
        if (!file)
            /* ENOENT, not the generic -1/EPERM: callers like bash's
             * startup-file probe report any other errno to the user
             * ("~/.bashrc: Operation not permitted" on every boot). */
            return (lflags & NSH_O_CREAT) ? SYSCALL_RET_ERROR : -2;
        file->uflags = (u32)lflags;
        if ((lflags & NSH_O_TRUNC) && file->inode && file->inode->ops &&
            file->inode->ops->truncate)
            file->inode->ops->truncate(file->inode, 0);
        if ((lflags & NSH_O_APPEND) && file->inode)
            file->offset = file->inode->size;
        p->fds[fd].file = file;
        return fd;
    }

    case SYS_READLINKAT:
        /* No symlinks in the VFS. */
        return -22; /* -EINVAL */

    case SYS_GETTID:
        return (long)(p ? p->pid : 1);

    case SYS_TGKILL:
        return signal_sys_tgkill(f, p);

    case SYS_PRCTL:
        /* PR_SET_NAME/PR_GET_NAME and other benign prctls: succeed as no-op
         * for single-threaded processes. */
        return 0;

    case SYS_SCHED_GETPARAM: {
        /* struct sched_param { int sched_priority; } */
        u32 zero = 0;
        if (f->rsi && copy_to_user((void *)(uintptr_t)f->rsi, &zero, sizeof(zero)) != 0)
            return SYSCALL_RET_ERROR;
        return 0;
    }
    case SYS_SCHED_SETSCHEDULER:
        return 0;
    case SYS_SCHED_GETSCHEDULER:
        return 0; /* SCHED_OTHER */
    case SYS_SCHED_GET_PRIORITY_MAX:
    case SYS_SCHED_GET_PRIORITY_MIN:
        return 0;

    case SYS_FUTEX: {
        /* Minimal single-threaded futex: enough for uncontended glibc paths.
         * FUTEX_WAIT: return 0 if *uaddr != val else -EAGAIN-ish (-11).
         * FUTEX_WAKE: return 0 woken. */
        u32 *uaddr = (u32 *)(uintptr_t)f->rdi;
        int op = (int)f->rsi & 127; /* mask FUTEX_PRIVATE_FLAG/clock */
        u32 val = (u32)f->rdx;
        u32 word = 0;
        if (op == 0 || op == 9) { /* WAIT / WAIT_BITSET */
            if (copy_from_user(&word, uaddr, sizeof(word)) != 0)
                return SYSCALL_RET_ERROR;
            if (word != val)
                return -11; /* -EAGAIN */
            return 0;
        }
        if (op == 1 || op == 10) /* WAKE / WAKE_BITSET */
            return 0;
        return SYSCALL_RET_ERROR;
    }

    case SYS_SYSINFO_LINUX: {
        /* Linux struct sysinfo (x86_64). */
        struct {
            long uptime;
            unsigned long loads[3];
            unsigned long totalram;
            unsigned long freeram;
            unsigned long sharedram;
            unsigned long bufferram;
            unsigned long totalswap;
            unsigned long freeswap;
            unsigned short procs;
            unsigned short pad;
            unsigned long totalhigh;
            unsigned long freehigh;
            unsigned int mem_unit;
            char _f[20 - 2 * sizeof(unsigned long) - sizeof(unsigned int)];
        } si;
        memset(&si, 0, sizeof(si));
        u64 hz = core_time_hz();
        si.uptime = hz ? (long)(core_time_ticks() / hz) : 0;
        si.totalram = (unsigned long)pmm_total_frames() * 4096UL;
        si.freeram = (unsigned long)pmm_free_frames() * 4096UL;
        si.mem_unit = 1;
        si.procs = 1;
        if (copy_to_user((void *)(uintptr_t)f->rdi, &si, sizeof(si)) != 0)
            return SYSCALL_RET_ERROR;
        return 0;
    }

    /* Not implemented yet: process plumbing (fork/execve). */
    case SYS_FORK:
    case SYS_EXECVE:
        printk("syscall_posix: pid %u: unsupported syscall %llu\n",
               p ? (unsigned)p->pid : 0, nr);
        return SYSCALL_RET_ERROR;

    default:
        /* Unknown syscalls are common with unmodified Linux static binaries
         * (e.g. fastfetch probes rseq/statx). Return the error without
         * spamming the shared console; pr_debug is filtered in printk_lvl. */
        pr_debug("syscall_posix: pid %u: unknown syscall %llu\n",
                 p ? (unsigned)p->pid : 0, nr);
        return SYSCALL_RET_ERROR;
    }
}
