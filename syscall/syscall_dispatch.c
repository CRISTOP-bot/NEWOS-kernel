/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/syscall/syscall_dispatch.c
 * Description: Resolve a user path against the caller's cwd into `out` (512 bytes).
 * Added: 2026-10-17
 */
#include <syscall/syscall.h>
#include <process/proc_signal.h>
#include <process/proc_process.h>
#include <process/proc_thread.h>
#include <process/sched.h>
#include <ipc/ipc.h>
#include <mm/mm_usercopy.h>
#include <mm/mm_vmm.h>
#include <mm/mm_pmm.h>
#include <fs/vfs.h>
#include <fs/devfs.h>
#include <core/core_printk.h>
#include <core/core_console.h>
#include <core/core_time.h>
#include <core/core_version.h>
#include <abi/syscall_abi.h>
#include <net/net_stack.h>
int net_sock_open(int type, int owner);
int net_sock_connect(int handle, int owner, u32 ip, u16 port, u32 timeout_ms);
int net_sock_bind(int handle, int owner, u16 port);
int net_sock_send(int handle, int owner, const void *buf, u32 len, u32 timeout_ms);
int net_sock_recv(int handle, int owner, void *buf, u32 len, u32 timeout_ms);
int net_sock_close(int handle, int owner);
#include <net/wifi.h>
#include <drivers/nic.h>
#include <iru_string.h>
#include <x86_cpu.h>

/* Resolve a user path against the caller's cwd into `out` (512 bytes).
 * Absolute paths pass through; relative ones join cwd + '/' + path. */
static int make_abs(struct process *p, const char *in, char *out)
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

/* Copy a NUL-terminated user string, bounded by `cap`. Returns 0 with
 * `out` filled, -1 on any fault or missing terminator.
 *
 * Copies byte-by-byte so validation never runs past the string: the argv
 * block ends up to 15 padding bytes below USER_STACK_TOP, so a fixed
 * 16-byte chunk would over-read a short string (e.g. "/dev", 5 bytes)
 * into unmapped memory above the stack and fail validation even though
 * the string itself is fully mapped. */
static int copy_user_string(char *out, const void *user_ptr, size_t cap)
{
    size_t done = 0;

    if (cap == 0)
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

/* THE int $0x80 dispatcher.
 *
 * Register conventions (see uapi/syscall.h):
 *   rax = number, rdi/rsi/rdx/r10/r8/r9 = args
 *   return value -> rax via the shared isr frame. */

/* A pipe fd stores a refcounted struct ipc_pipe_fd in its data slot; the
 * magic field distinguishes it from a plain file with no private data. */
static struct ipc_pipe_fd *pipe_of(struct process *p, int fd)
{
    struct ipc_pipe_fd *pf;

    if (fd < 0 || fd >= PROCESS_MAX_FDS || !p->fds[fd].file)
        return NULL;
    pf = (struct ipc_pipe_fd *)p->fds[fd].data;
    if (!pf || pf->magic != IPC_PIPE_FD_MAGIC)
        return NULL;
    return pf;
}

/* Clone one parent fd into a child slot (fresh file so offsets stay
 * independent; pipe ends share the pipe and bump its refcount). */
static int fd_inherit(struct process *parent, int pfd,
                      struct process *child, int cfd)
{
    struct fd_entry *se;
    struct vfs_file *nf;
    struct ipc_pipe_fd *spf, *cpf;

    if (pfd < 0 || pfd >= PROCESS_MAX_FDS ||
        cfd < 0 || cfd >= PROCESS_MAX_FDS)
        return -1;
    se = &parent->fds[pfd];
    if (!se->file)
        return -1;

    if (child->fds[cfd].data)
        ipc_pipe_fd_close((struct ipc_pipe_fd *)child->fds[cfd].data);
    if (child->fds[cfd].file)
        vfs_close(child->fds[cfd].file);
    child->fds[cfd].file = NULL;
    child->fds[cfd].data = NULL;
    child->fds[cfd].sock = 0;

    nf = kmalloc(sizeof(*nf));
    if (!nf)
        return -1;
    memcpy(nf, se->file, sizeof(*nf));
    spf = pipe_of(parent, pfd);
    if (spf) {
        cpf = ipc_pipe_fd_new(spf->pipe, spf->is_reader);
        if (!cpf) {
            kfree(nf);
            return -1;
        }
        child->fds[cfd].data = cpf;
    }
    child->fds[cfd].file = nf;
    child->fds[cfd].sock = se->sock;
    return 0;
}

/* SYS_PS collection state (single CPU: no races with the tick reader). */
static struct nsh_proc *s_ps_out;
static size_t s_ps_cap;
static size_t s_ps_count;

static void ps_fill(struct process *q, void *arg)
{
    (void)arg;
    if (s_ps_count >= s_ps_cap)
        return;
    struct nsh_proc *e = &s_ps_out[s_ps_count++];
    e->pid = (nsh_s64)q->pid;
    e->ppid = (nsh_s64)q->ppid;
    e->state = (nsh_s64)q->state;
    memset(e->name, 0, sizeof(e->name));
    strncpy(e->name, q->name, sizeof(e->name) - 1);
}

/* Terminate `want` with SIGINT semantics (exit code 128+9). Shared by
 * SYS_KILL and the Ctrl+C path of SYS_WAITPID. Returns 0 on success. */
static int proc_kill(pid_t want, struct process *self)
{
    if (want <= 1)
        return -1;                         /* pid 0/1: init is sacred */
    struct process *t = sched_find_process(want);
    if (!t || t->state == PROCESS_STATE_EXITED)
        return -1;
    if (t == self)
        process_exit(self, PROCESS_EXIT_SIGNAL_BASE + 9);  /* noreturn */
    sched_remove_runnable(t);
    t->exit_code = PROCESS_EXIT_SIGNAL_BASE + 9;
    t->state = PROCESS_STATE_EXITED;
    if (sched_zombify(t) != 0)
        process_free(t);                   /* not running: safe */
    return 0;
}

long syscall_dispatch(struct x64_iframe *f)
{
    u64 nr = f->rax;
    struct process *p = process_current();
    long ret = SYSCALL_RET_ERROR;

    switch (nr) {
    case SYS_WRITE: {
        int fd = (int)f->rdi;
        u64 len = f->rdx;

        if (!p)
            break;
        /* Linux-compat socket fds (dbclient/ssh): mapped to net handles. */
        if (fd >= 100 && fd < 108) {
            static u8 nbuf[2048];
            u32 nlen = (u32)len;
            if (nlen > sizeof(nbuf)) nlen = sizeof(nbuf);
            if (copy_from_user(nbuf, (const void *)(uintptr_t)f->rsi, nlen) != 0)
                break;
            ret = net_sock_send(fd - 100, (int)p->pid, nbuf, nlen, 30000);
            break;
        }
        if (fd >= 0 && fd < PROCESS_MAX_FDS && p->fds[fd].sock) {
            static u8 nbuf[2048];
            u32 nlen = (u32)len;
            if (nlen > sizeof(nbuf)) nlen = sizeof(nbuf);
            if (copy_from_user(nbuf, (const void *)(uintptr_t)f->rsi, nlen) != 0)
                break;
            ret = net_sock_send(p->fds[fd].sock - 1, (int)p->pid, nbuf, nlen, 30000);
            break;
        }
        if (fd < 0 || fd >= PROCESS_MAX_FDS || !p->fds[fd].file)
            break;

        /* Bounded static bounce buffer: the whole write payload is copied
         * through this single scratch page. */
        static u8 kbuf[512];
        if (len > sizeof(kbuf))
            len = sizeof(kbuf);
        if (copy_from_user(kbuf, (const void *)(uintptr_t)f->rsi, len) != 0)
            break;

        {
            struct ipc_pipe_fd *pf = pipe_of(p, fd);
            if (pf) {
                for (;;) {
                    if (pf->pipe->reader_count == 0)
                        break;      /* no readers: error */
                    /* All-or-nothing: a re-trapped write must never
                     * duplicate bytes, so only commit when the whole
                     * payload fits. */
                    if (pf->pipe->len + len <= IPC_PIPE_CAPACITY) {
                        ret = (long)ipc_pipe_write(pf->pipe, kbuf,
                                                   (size_t)len);
                        break;
                    }
                    if (sched_yield(f))
                        return 0;
                    core_time_delay_us(250);
                }
                break;
            }
        }

        if (p->fds[fd].file->uflags & NSH_O_APPEND) {
            if (p->fds[fd].file->inode)
                p->fds[fd].file->offset = p->fds[fd].file->inode->size;
        }
        int n = vfs_write(p->fds[fd].file, kbuf, len);
        if (n < 0)
            break;
        ret = n;
        break;
    }

    case SYS_GETPID:        if (p)
            ret = (long)p->pid;
        break;

    case SYS_READ: {
        int fd = (int)f->rdi;
        u64 len = f->rdx;

        if (!p || len == 0)
            break;
        if (fd >= 100 && fd < 108) {
            static u8 nbuf[2048];
            u32 nlen = (u32)len;
            if (nlen > sizeof(nbuf)) nlen = sizeof(nbuf);
            long n = net_sock_recv(fd - 100, (int)p->pid, nbuf, nlen, 30000);
            if (n > 0 && copy_to_user((void *)(uintptr_t)f->rsi, nbuf, (size_t)n) != 0)
                break;
            ret = n;
            break;
        }
        if (fd >= 0 && fd < PROCESS_MAX_FDS && p->fds[fd].sock) {
            static u8 nbuf[2048];
            u32 nlen = (u32)len;
            if (nlen > sizeof(nbuf)) nlen = sizeof(nbuf);
            long n = net_sock_recv(p->fds[fd].sock - 1, (int)p->pid, nbuf, nlen, 30000);
            if (n > 0 && copy_to_user((void *)(uintptr_t)f->rsi, nbuf, (size_t)n) != 0)
                break;
            ret = n;
            break;
        }
        if (fd < 0 || fd >= PROCESS_MAX_FDS || !p->fds[fd].file)
            break;

        {
            struct ipc_pipe_fd *pf = pipe_of(p, fd);
            if (pf) {
                static u8 pbuf[512];
                if (len > sizeof(pbuf))
                    len = sizeof(pbuf);
                for (;;) {
                    size_t n = ipc_pipe_read(pf->pipe, pbuf, (size_t)len);
                    if (n > 0) {
                        if (copy_to_user(
                                (void *)(uintptr_t)f->rsi, pbuf, n) != 0)
                            break;
                        ret = (long)n;
                        break;
                    }
                    if (pf->pipe->writer_count == 0) {
                        ret = 0;          /* all writers gone: EOF */
                        break;
                    }
                    if (sched_yield(f))
                        return 0;
                    core_time_delay_us(250);
                }
                break;
            }
        }

        /* /dev/serial on stdin keeps the blocking console semantics the
         * shell relies on (a byte is always delivered); a redirected
         * stdin is an ordinary file and reads through VFS like any fd. */
        if (fd == STDIN_FILENO && devfs_is_serial(p->fds[fd].file)) {
            static u8 kbuf[512];
            if (len > sizeof(kbuf))
                len = sizeof(kbuf);

            while (core_console_rx_available() == 0) {
                /* Idle in favor of runnable peers while waiting for input.
                 * A published handoff returns straight to the epilogue:
                 * resume re-traps from the parked frame, so spinning on
                 * here with a stale `current` would corrupt the peer's
                 * slot (double-rewind). */
                if (sched_yield(f))
                    return 0;
                core_time_delay_us(250);
            }

            int n = 0;
            while (n < (int)len && core_console_rx_available() > 0)
                kbuf[n++] = (u8)core_console_rx_pop();

            if (copy_to_user((void *)(uintptr_t)f->rsi, kbuf, (size_t)n) != 0)
                break;
            ret = n;
            break;
        }

        /* Regular files fill the whole request: like Linux, a read() on a
         * file returns the full count unless EOF is reached. The bounce
         * buffer is 512 bytes, so loop over it instead of truncating the
         * syscall. A single short read is legal, but direct readers that
         * skip the short-read loop (tcc's archive loader does exactly one
         * read() for the ar symbol table) fail without a diagnostic.
         * Pipes and the serial console above keep their short semantics. */
        static u8 kbuf[512];
        long total = 0;
        while ((u64)total < len) {
            size_t chunk = len - (u64)total > sizeof(kbuf)
                               ? sizeof(kbuf)
                               : (size_t)(len - (u64)total);
            int n = vfs_read(p->fds[fd].file, kbuf, chunk);
            if (n < 0) {
                total = total ? total : n;
                break;
            }
            if (n == 0)
                break;              /* EOF */
            if (copy_to_user((u8 *)(uintptr_t)f->rsi + total, kbuf,
                             (size_t)n) != 0) {
                total = total ? total : SYSCALL_RET_ERROR;
                break;
            }
            total += n;
            if ((size_t)n < chunk)
                break;              /* short read: EOF for a file */
        }
        ret = total;
        break;
    }

    case SYS_OPEN: {
        if (!p)
            break;

        /* Userland (and unmodified Linux binaries) pass the Linux x86_64
         * O_* flags; translate them to the VFS read/write/create model. */
        int lflags = (int)f->rsi;
        int flags = 0;
        int acc = lflags & NSH_O_ACCMODE;

        if (acc == NSH_O_RDONLY)
            flags = VFS_O_READ;
        else if (acc == NSH_O_WRONLY)
            flags = VFS_O_WRITE;
        else if (acc == NSH_O_RDWR)
            flags = VFS_O_READ | VFS_O_WRITE;
        else
            break;      /* accmode 3 is reserved by the Linux ABI */
        if (lflags & NSH_O_CREAT)
            flags |= VFS_O_CREATE;

        static char path[512];
        if (copy_user_string(path, (const void *)(uintptr_t)f->rdi,
                             sizeof(path)) != 0)
            break;
        /* The user buffer must hold a NUL-terminated path. */
        if (path[0] == '\0')
            break;

        /* Resolve against the caller's cwd before touching the VFS. */
        static char abs[512];
        if (make_abs(p, path, abs) != 0)
            break;

        int fd = -1;
        for (int i = 0; i < PROCESS_MAX_FDS; i++) {
            if (!p->fds[i].file) {
                fd = i;
                break;
            }
        }
        if (fd < 0)
            break;

        struct vfs_file *file = vfs_open(abs, flags);
        if (!file) {
            /* -ENOENT for a plain lookup miss (see SYS_OPENAT): the
             * generic -1 reads as EPERM to Linux binaries. */
            if (!(lflags & NSH_O_CREAT))
                ret = -2;
            break;
        }
        file->uflags = (u32)lflags;
        if ((lflags & NSH_O_TRUNC) && file->inode && file->inode->ops &&
            file->inode->ops->truncate)
            file->inode->ops->truncate(file->inode, 0);
        if ((lflags & NSH_O_APPEND) && file->inode)
            file->offset = file->inode->size;
        p->fds[fd].file = file;
        ret = fd;
        break;
    }

    case SYS_CLOSE: {
        int fd = (int)f->rdi;
        if (!p)
            break;
        if (fd >= 100 && fd < 108) {
            ret = net_sock_close(fd - 100, (int)p->pid);
            break;
        }
        if (fd >= 0 && fd < PROCESS_MAX_FDS && p->fds[fd].sock) {
            int h = p->fds[fd].sock - 1;
            p->fds[fd].sock = 0;
            if (p->fds[fd].data)
                ipc_pipe_fd_close((struct ipc_pipe_fd *)p->fds[fd].data);
            p->fds[fd].data = NULL;
            if (p->fds[fd].file)
                vfs_close(p->fds[fd].file);
            p->fds[fd].file = NULL;
            ret = net_sock_close(h, (int)p->pid);
            break;
        }
        if (fd < 0 || fd >= PROCESS_MAX_FDS || !p->fds[fd].file)
            break;
        if (p->fds[fd].data)
            ipc_pipe_fd_close((struct ipc_pipe_fd *)p->fds[fd].data);
        p->fds[fd].data = NULL;
        vfs_close(p->fds[fd].file);
        p->fds[fd].file = NULL;
        ret = 0;
        break;
    }

    case SYS_PIPE: {
        /* rdi = int fds[2]: [0] read end, [1] write end. */
        if (!p)
            break;
        int out[2] = { -1, -1 };
        struct ipc_pipe *pipe = ipc_pipe_new();
        struct ipc_pipe_fd *rf = NULL, *wf = NULL;
        struct vfs_file *rfile, *wfile;

        if (!pipe)
            break;
        rf = ipc_pipe_fd_new(pipe, 1);
        wf = ipc_pipe_fd_new(pipe, 0);
        rfile = kzalloc(sizeof(*rfile));
        wfile = kzalloc(sizeof(*wfile));
        if (!rf || !wf || !rfile || !wfile)
            goto pipe_fail;
        for (int i = 0; i < PROCESS_MAX_FDS; i++) {
            if (!p->fds[i].file) {
                if (out[0] < 0)
                    out[0] = i;
                else {
                    out[1] = i;
                    break;
                }
            }
        }
        if (out[1] < 0)
            goto pipe_fail;
        rfile->flags = VFS_O_READ;
        wfile->flags = VFS_O_WRITE;
        p->fds[out[0]].file = rfile;
        p->fds[out[0]].data = rf;
        p->fds[out[1]].file = wfile;
        p->fds[out[1]].data = wf;
        if (copy_to_user((void *)(uintptr_t)f->rdi, out,
                         sizeof(out)) != 0) {
            p->fds[out[0]].file = NULL;
            p->fds[out[0]].data = NULL;
            p->fds[out[1]].file = NULL;
            p->fds[out[1]].data = NULL;
            vfs_close(rfile);
            vfs_close(wfile);
            goto pipe_fail;
        }
        ret = 0;
        break;
    pipe_fail:
        if (rf)
            ipc_pipe_fd_close(rf);
        if (wf)
            ipc_pipe_fd_close(wf);
        if (rfile)
            kfree(rfile);
        if (wfile)
            kfree(wfile);
        /* pipe itself: both counts already dropped by fd_close */
        break;
    }

    case SYS_SLEEP: {
        /* Linux nanosleep: rdi = struct nsh_timespec *, rsi = rem. */
        u64 ms = 0;
        struct nsh_timespec ts;
        if (!p)
            break;
        if (f->rdi) {
            if (copy_from_user(&ts, (const void *)(uintptr_t)f->rdi,
                               sizeof(ts)) != 0)
                break;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0)
                break;
            ms = (u64)ts.tv_sec * 1000 + (u64)ts.tv_nsec / 1000000;
        }
        /* The deadline must survive re-traps: every resume restarts this
         * syscall from scratch, so recomputing `due` per invocation would
         * push it forward each time and sleep forever while a peer stays
         * runnable. */
        if (!p->thread.sleeping) {
            p->thread.sleep_due = core_time_ticks() +
                                  (ms * core_time_hz()) / (u64)1000;
            p->thread.sleeping = 1;
        }
        while ((s64)(core_time_ticks() - p->thread.sleep_due) < 0) {
            /* Don't spin hot while others are runnable; re-check on resume. */
            if (sched_yield(f))
                return 0;
            core_time_delay_us(250);
        }
        p->thread.sleeping = 0;
        ret = 0;
        break;
    }

    case SYS_SPAWN: {
        if (!p)
            break;

        static char path[64];
        memset(path, 0, sizeof(path));
        if (copy_from_user(path, (const void *)(uintptr_t)f->rdi,
                           sizeof(path) - 1) != 0)
            break;

        static char name[16];
        memset(name, 0, sizeof(name));
        if (f->rsi &&
            copy_from_user(name, (const void *)(uintptr_t)f->rsi,
                           sizeof(name) - 1) != 0)
            break;

        struct process *child =
            process_create_from_vfs(path, f->rsi ? name : path);
        if (!child)
            break;
        child->ppid = p->pid;
        memcpy(child->cwd, p->cwd, sizeof(child->cwd));
        sched_add_process(child);
        ret = (long)child->pid;
        break;
    }

    case SYS_SPAWN2:
    case SYS_SPAWN3:
    case SYS_SPAWN4: {
        /* Spawn with real argv: rdi = path, rsi = char **argv,
         * rdx = argc. The child enters with SysV rdi/rsi.
         * SPAWN3 additionally wires r10 = parent fd into the child's
         * stdin and r8 = parent fd into its stdout (-1 keeps the
         * default serial console). */
        if (!p)
            break;

        static char path2[512];
        if (copy_user_string(path2, (const void *)(uintptr_t)f->rdi,
                             sizeof(path2)) != 0)
            break;
        if (path2[0] == '\0')
            break;

        u64 argc64 = f->rdx;
        if (argc64 > NSH_MAX_ARGS)
            break;
        int argc = (int)argc64;

        static nsh_u64 uptrs[NSH_MAX_ARGS];
        if (argc > 0 &&
            copy_from_user(uptrs, (const void *)(uintptr_t)f->rsi,
                           (size_t)argc * sizeof(uptrs[0])) != 0)
            break;

        static char args[NSH_MAX_ARGS][NSH_MAX_ARGLEN];
        int bad = 0;
        for (int i = 0; i < argc && !bad; i++) {
            if (copy_user_string(args[i],
                                 (const void *)(uintptr_t)uptrs[i],
                                 sizeof(args[i])) != 0)
                bad = 1;
        }
        if (bad)
            break;

        static char abs2[512];
        if (make_abs(p, path2, abs2) != 0)
            break;

        const char *base = strrchr(abs2, '/');
        base = (base && base[1]) ? base + 1 : abs2;

        struct process *child =
            process_create_args(abs2, base, argc, args);
        if (!child)
            break;
        child->ppid = p->pid;
        memcpy(child->cwd, p->cwd, sizeof(child->cwd));
        if (nr >= SYS_SPAWN3) {
            int stdin_fd = (int)f->r10;
            int stdout_fd = (int)f->r8;
            int stderr_fd = nr == SYS_SPAWN4 ? (int)f->r9 : -1;
            /* -1 explicitly keeps the child's default serial-console fd.
             * Any other descriptor must exist and clone successfully; never
             * silently claim redirection succeeded when it did not. */
            if (stdin_fd < -1 || stdin_fd >= PROCESS_MAX_FDS ||
                stdout_fd < -1 || stdout_fd >= PROCESS_MAX_FDS ||
                stderr_fd < -1 || stderr_fd >= PROCESS_MAX_FDS ||
                (stdin_fd >= 0 &&
                 (stdin_fd >= PROCESS_MAX_FDS || !p->fds[stdin_fd].file)) ||
                (stdout_fd >= 0 &&
                 (stdout_fd >= PROCESS_MAX_FDS || !p->fds[stdout_fd].file)) ||
                (stderr_fd >= 0 &&
                 (stderr_fd >= PROCESS_MAX_FDS || !p->fds[stderr_fd].file))) {
                process_free(child);
                break;
            }
            if ((stdin_fd >= 0 &&
                 fd_inherit(p, stdin_fd, child, STDIN_FILENO) != 0) ||
                (stdout_fd >= 0 &&
                 fd_inherit(p, stdout_fd, child, STDOUT_FILENO) != 0) ||
                (stderr_fd >= 0 &&
                 fd_inherit(p, stderr_fd, child, STDERR_FILENO) != 0)) {
                process_free(child);
                break;
            }
        }
        sched_add_process(child);
        ret = (long)child->pid;
        break;
    }

    case SYS_WAITPID: {
        /* Linux wait4: rdi = pid (>0 one child, -1 any child),
         * rsi = int *status (0 = legacy bare-exit-code return),
         * rdx = options (WNOHANG=1; WUNTRACED/WCONTINUED have no
         * stopped state to report and are ignored).  Process-group
         * waits (pid 0 / pid < -1) are not implemented: no pgrp table. */
        if (!p)
            break;
        /* pid_t is unsigned in-kernel; decode the signed wait4 pid
         * first so -1 (any child) is not a huge pid. */
        s64 want_signed = (s64)f->rdi;
        pid_t want = (pid_t)want_signed;
        int options = (int)f->rdx;
        if (want_signed == 0 || want_signed < -1) {
            ret = -22;              /* -EINVAL */
            break;
        }

        while (1) {
            /* waitpid is a parent operation. A process must not be able to
             * collect another process's zombie merely by guessing its PID.
             * Spawn sets ppid before making the child runnable, so the
             * child scans below are the whole authorization check. */
            struct process *z = sched_zombie_find_child(p->pid, want);
            if (z) {
                int code = z->exit_code;
                pid_t zpid = z->pid;
                sched_zombie_reclaim(z);
                if (f->rsi) {
                    /* Linux wait4 semantics: return the pid and write a
                     * status word encodable with WIFEXITED/WEXITSTATUS. */
                    int status;
                    if (code >= PROCESS_EXIT_SIGNAL_BASE)
                        status = code - PROCESS_EXIT_SIGNAL_BASE;
                    else
                        status = (code & 0xff) << 8;
                    if (copy_to_user((void *)(uintptr_t)f->rsi, &status,
                                     sizeof(status)) != 0)
                        break;
                    ret = (long)zpid;
                } else {
                    ret = (long)code;    /* legacy: bare exit code */
                }
                break;
            }
            /* No matching child at all: -ECHILD instead of hanging
             * forever (previously a nonexistent pid wedged the shell).
             * Linux-compat callers (bash wait_for/reap) loop on this. */
            if (!sched_has_child(p->pid, want)) {
                ret = -10;              /* -ECHILD */
                break;
            }
            if (options & 1) {          /* WNOHANG: child still running */
                ret = 0;
                break;
            }
            /* Ctrl+C while waiting kills the child (128+9), then we keep
             * waiting until it lands as a zombie so the caller sees the
             * signal exit code. The byte is consumed here so the shell's
             * next read_line does not also receive it.  Only for a
             * specific pid: with want=-1 there is no single foreground
             * child to kill. */
            if (want_signed > 0 && core_console_rx_peek() == 0x03) {
                (void)core_console_rx_pop();
                proc_kill(want, p);
                continue;
            }
            /* Let a runnable child use the CPU; re-poll on resume. A
             * published handoff returns straight to the epilogue (see
             * SYS_READ): spinning on here would double-rewind `rip`. */
            if (sched_yield(f))
                return 0;
            core_time_delay_us(250);
        }
        break;
    }

    case SYS_MKDIR: {
        if (!p)
            break;
        static char path[512];
        if (copy_user_string(path, (const void *)(uintptr_t)f->rdi,
                             sizeof(path)) != 0)
            break;
        if (path[0] == '\0')
            break;
        static char abs[512];
        if (make_abs(p, path, abs) != 0)
            break;
        ret = (vfs_mkdir(abs) == 0) ? 0 : SYSCALL_RET_ERROR;
        break;
    }

    case SYS_UNLINK: {
        if (!p)
            break;
        static char path[512];
        if (copy_user_string(path, (const void *)(uintptr_t)f->rdi,
                             sizeof(path)) != 0)
            break;
        if (path[0] == '\0')
            break;
        static char abs[512];
        if (make_abs(p, path, abs) != 0)
            break;
        ret = (vfs_unlink(abs) == 0) ? 0 : SYSCALL_RET_ERROR;
        break;
    }

    case SYS_RENAME: {
        /* rdi = oldpath, rsi = newpath. Replaces an existing target. */
        if (!p)
            break;
        static char oname[512], nname[512];
        if (copy_user_string(oname, (const void *)(uintptr_t)f->rdi,
                             sizeof(oname)) != 0)
            break;
        if (copy_user_string(nname, (const void *)(uintptr_t)f->rsi,
                             sizeof(nname)) != 0)
            break;
        if (oname[0] == '\0' || nname[0] == '\0')
            break;
        static char oabs[512], nabs[512];
        if (make_abs(p, oname, oabs) != 0)
            break;
        if (make_abs(p, nname, nabs) != 0)
            break;
        ret = (vfs_rename(oabs, nabs) == 0) ? 0 : SYSCALL_RET_ERROR;
        break;
    }

    case SYS_READDIR: {
        /* rdi = path, rsi = struct nsh_dirent *buf, rdx = buf bytes.
         * Returns the child count (capped by the buffer). */
        if (!p)
            break;
        static char path[512];
        if (copy_user_string(path, (const void *)(uintptr_t)f->rdi,
                             sizeof(path)) != 0)
            break;
        static char abs[512];
        if (make_abs(p, (*path ? path : "/"), abs) != 0)
            break;
        struct vfs_inode *dir = vfs_lookup(abs);
        if (!dir || !(dir->mode & VFS_MODE_DIR))
            break;
        u64 cap = f->rdx / sizeof(struct nsh_dirent);
        static struct nsh_dirent dents[64];
        size_t count = 0;
        struct list_node *node;
        LIST_FOR_EACH(node, &dir->children) {
            if ((u64)count >= cap || count >= 64)
                break;
            struct vfs_inode *in =
                LIST_NODE_ENTRY(node, struct vfs_inode, chain);
            memset(&dents[count], 0, sizeof(dents[count]));
            strncpy(dents[count].name, in->name,
                    sizeof(dents[count].name) - 1);
            dents[count].mode = in->mode;
            dents[count].size = in->size;
            count++;
        }
        if (count &&
            copy_to_user((void *)(uintptr_t)f->rsi, dents,
                         count * sizeof(dents[0])) != 0)
            break;
        ret = (long)count;
        break;
    }

    case SYS_CHDIR: {
        if (!p)
            break;
        static char path[512];
        if (copy_user_string(path, (const void *)(uintptr_t)f->rdi,
                             sizeof(path)) != 0)
            break;
        if (path[0] == '\0')
            break;
        static char abs[512];
        if (make_abs(p, path, abs) != 0)
            break;
        struct vfs_inode *dir = vfs_lookup(abs);
        if (!dir || !(dir->mode & VFS_MODE_DIR))
            break;
        if (strlen(abs) >= sizeof(p->cwd))
            break;
        strcpy(p->cwd, abs);
        ret = 0;
        break;
    }

    case SYS_GETCWD: {
        if (!p)
            break;
        size_t len = strlen(p->cwd) + 1;
        if (len > f->rsi)
            break;
        if (copy_to_user((void *)(uintptr_t)f->rdi, p->cwd, len) != 0)
            break;
        ret = (long)len;
        break;
    }

    case SYS_PS: {
        /* rsi = struct nsh_proc *buf, rdx = buffer bytes. */
        if (!p)
            break;
        u64 cap = f->rdx / sizeof(struct nsh_proc);
        static struct nsh_proc procs[32];
        s_ps_count = 0;
        s_ps_out = procs;
        s_ps_cap = (cap > 32) ? 32 : (size_t)cap;
        sched_visit(ps_fill, NULL);
        if (s_ps_count &&
            copy_to_user((void *)(uintptr_t)f->rsi, procs,
                         s_ps_count * sizeof(procs[0])) != 0)
            break;
        ret = (long)s_ps_count;
        break;
    }

    case SYS_KILL:
        ret = signal_sys_kill(f, p);
        break;

    case SYS_UNAME: {
        static struct nsh_uname u;
        memset(&u, 0, sizeof(u));
        strcpy(u.sysname, "NEWOS");
        strcpy(u.nodename, "newos");
        strcpy(u.release, NEWOS_VERSION);
        strcpy(u.version, "Limine " __DATE__);
        strcpy(u.machine, "x86_64");
        strcpy(u.domainname, "(none)");
        if (copy_to_user((void *)(uintptr_t)f->rdi, &u, sizeof(u)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_GETTIME: {
        struct nsh_time t;
        if (core_time_wallclock(&t) != 0)
            break;
        if (copy_to_user((void *)(uintptr_t)f->rdi, &t, sizeof(t)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_SYSINFO: {
        struct nsh_sysinfo si;
        si.total_frames = pmm_total_frames();
        si.free_frames = pmm_free_frames();
        si.hz = core_time_hz();
        si.uptime_sec = si.hz ? core_time_ticks() / si.hz : 0;
        if (copy_to_user((void *)(uintptr_t)f->rdi, &si, sizeof(si)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_FBINFO: {
        struct nsh_fbinfo fi;
        u64 w, h, pitch;
        u32 bpp;
        memset(&fi, 0, sizeof(fi));
        if (fb_present()) {
            fb_geometry(&w, &h, &pitch, &bpp);
            fi.present = 1;
            fi.width = w;
            fi.height = h;
            fi.pitch = pitch;
            fi.bpp = bpp;
        }
        if (copy_to_user((void *)(uintptr_t)f->rdi, &fi, sizeof(fi)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_FBWRITE: {
        /* Blit caller-supplied XRGB8888 pixels. The request header is
         * fetched whole first (fixed size, single validation), then each
         * row is copied separately so a short/malicious pixlen fails
         * cleanly instead of over-reading user memory. */
        struct nsh_fbwrite rq;
        if (!p || !fb_present())
            break;
        if (copy_from_user(&rq, (const void *)(uintptr_t)f->rdi,
                           sizeof(rq)) != 0)
            break;
        if (!rq.w || !rq.h)
            break;
        {
            u64 w, h, pitch;
            u32 bpp;
            fb_geometry(&w, &h, &pitch, &bpp);
            if (rq.x >= w || rq.y >= h)
                break;
            if (rq.w > w - rq.x || rq.h > h - rq.y)
                break;
            if (rq.w > 4096 || rq.h > 4096)
                break;
            if (rq.pixlen / 4 < rq.w * rq.h)
                break;
        }
        {
            /* Row-sized scratch: one 2048-pixel row (8 KiB) per pass. */
            static u32 rowbuf[2048];
            u64 y;
            for (y = 0; y < rq.h; y++) {
                u64 x0 = 0;
                while (x0 < rq.w) {
                    u64 n = rq.w - x0;
                    u64 bytes;
                    if (n > 2048)
                        n = 2048;
                    bytes = n * 4;
                    if (copy_from_user(rowbuf,
                                       (const void *)(uintptr_t)(rq.pixels +
                                                                (y * rq.w +
                                                                 x0) * 4),
                                       (size_t)bytes) != 0)
                        goto fbwrite_fail;
                    if (fb_blit_rows(rq.x + x0, rq.y + y, n, 1,
                                     rowbuf) < 0)
                        goto fbwrite_fail;
                    x0 += n;
                }
            }
        }
        ret = 0;
        break;
    fbwrite_fail:
        break;
    }

    case SYS_LSEEK: {
        int fd = (int)f->rdi;
        s64 off = (s64)f->rsi;
        int whence = (int)f->rdx;
        struct vfs_file *file;
        s64 base, pos;
        if (!p || fd < 0 || fd >= PROCESS_MAX_FDS)
            break;
        file = p->fds[fd].file;
        if (!file)
            break;
        if (whence == SEEK_END) {
            if (!file->inode)
                break;
            base = (s64)file->inode->size;
        } else if (whence == SEEK_CUR) {
            base = (s64)file->offset;
        } else if (whence == SEEK_SET) {
            base = 0;
        } else {
            break;
        }
        pos = base + off;
        if (pos < 0)
            break;
        file->offset = (u64)pos;
        ret = (long)pos;
        break;
    }

    case SYS_MOUSE_GET: {
        struct nsh_mouse m;
        int x, y, b, w;
        u64 seq;

        ps2_mouse_get(&seq, &x, &y, &b, &w);
        memset(&m, 0, sizeof(m));
        m.x = x;
        m.y = y;
        m.seq = seq;
        m.buttons = (nsh_u32)b;
        m.wheel = (nsh_s32)w;
        if (copy_to_user((void *)(uintptr_t)f->rdi, &m, sizeof(m)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_KBD_GRAB: {
        int on = (int)f->rdi;

        if (!p || (on != 0 && on != 1))
            break;
        ret = core_console_kbd_grab((int)p->pid, on);
        break;
    }

    case SYS_CONSOLE_GUI: {
        int on = (int)f->rdi;

        if (!p || (on != 0 && on != 1))
            break;
        ret = core_console_fb_gui((int)p->pid, on);
        break;
    }

    case SYS_KBD_READ: {
        u8 buf[64];
        u64 len = f->rsi;

        if (!len) {
            ret = 0;
            break;
        }
        if (len > sizeof(buf))
            len = sizeof(buf);
        int n = core_console_kbd_gui_read(buf, (int)len);
        if (n > 0 &&
            copy_to_user((void *)(uintptr_t)f->rdi, buf, (size_t)n) != 0)
            break;
        ret = n;
        break;
    }

    /* --- network + wireless ------------------------------------------- */

    case SYS_NET_SOCKET:
        if (!p)
            break;
        ret = net_sock_open((int)f->rdi, (int)p->pid);
        break;

    case SYS_NET_CONNECT:
        if (!p)
            break;
        ret = net_sock_connect((int)f->rdi, (int)p->pid, (u32)f->rsi,
                               (u16)f->rdx, (u32)f->r10);
        break;

    case SYS_NET_BIND:
        if (!p)
            break;
        ret = net_sock_bind((int)f->rdi, (int)p->pid, (u16)f->rsi);
        break;

    case SYS_NET_SEND: {
        static u8 nbuf[2048];
        u32 len = (u32)f->rdx;

        if (!p)
            break;
        if (len > sizeof(nbuf))
            len = sizeof(nbuf);
        if (copy_from_user(nbuf, (const void *)(uintptr_t)f->rsi, len) != 0)
            break;
        ret = net_sock_send((int)f->rdi, (int)p->pid, nbuf, len,
                            (u32)f->r10);
        break;
    }

    case SYS_NET_RECV: {
        static u8 nbuf[2048];
        u32 len = (u32)f->rdx;
        long n;

        if (!p || len == 0)
            break;
        if (len > sizeof(nbuf))
            len = sizeof(nbuf);
        n = net_sock_recv((int)f->rdi, (int)p->pid, nbuf, len,
                          (u32)f->r10);
        if (n > 0 &&
            copy_to_user((void *)(uintptr_t)f->rsi, nbuf, (size_t)n) != 0)
            break;
        ret = n;
        break;
    }

    case SYS_NET_CLOSE:
        if (!p)
            break;
        ret = net_sock_close((int)f->rdi, (int)p->pid);
        break;

    case SYS_NET_DHCP:
        ret = net_dhcp_config((u32)f->rdi ? (u32)f->rdi : 5000);
        break;

    case SYS_NET_INFO: {
        struct nsh_netinfo ni;
        const struct net_nic *nic = net_nic_active();

        memset(&ni, 0, sizeof(ni));
        ni.ip = net_ip_local();
        ni.mask = net_ip_netmask();
        ni.gw = net_ip_gateway();
        ni.dns = net_ip_dns_server();
        net_mac_get(ni.mac);
        ni.up = (nsh_u8)(net_up() ? 1 : 0);
        ni.link = (nsh_u8)(wifi_up() ? 1 : 0);
        if (wifi_up())
            memcpy(ni.ifname, "wlan0", 6);
        else if (nic && nic->name)
            strncpy(ni.ifname, nic->name, sizeof(ni.ifname) - 1);
        else
            memcpy(ni.ifname, "eth0", 5);
        if (copy_to_user((void *)(uintptr_t)f->rdi, &ni, sizeof(ni)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_NET_SETIP:
        net_addr_set((u32)f->rdi, (u32)f->rsi, (u32)f->rdx, 0);
        ret = 0;
        break;

    case SYS_NET_PING: {
        u32 rtt = 0;
        if (net_ping((u32)f->rdi, (u32)f->rsi ? (u32)f->rsi : 1000,
                     &rtt) != 0)
            break;
        ret = (long)rtt;
        break;
    }

    case SYS_WIFI_SCAN: {
        struct wifi_ap aps[16];
        int max = (int)f->rsi;
        int n;

        if (max <= 0)
            break;
        if (max > (int)(sizeof(aps) / sizeof(aps[0])))
            max = (int)(sizeof(aps) / sizeof(aps[0]));
        n = wifi_scan(aps, max);
        if (n < 0)
            break;
        if (n > 0 &&
            copy_to_user((void *)(uintptr_t)f->rdi, aps,
                         (size_t)n * sizeof(aps[0])) != 0)
            break;
        ret = n;
        break;
    }

    case SYS_WIFI_CONNECT: {
        char ssid[NSH_NET_SSID + 1];
        char pass[WIFI_PASS_MAX + 1];

        pass[0] = '\0';
        if (copy_user_string(ssid, (const void *)(uintptr_t)f->rdi,
                             sizeof(ssid)) != 0)
            break;
        if (f->rsi && copy_user_string(pass,
                                       (const void *)(uintptr_t)f->rsi,
                                       sizeof(pass)) != 0)
            break;
        ret = wifi_connect(ssid, f->rsi ? pass : NULL,
                           (u32)f->rdx ? (u32)f->rdx : 5000);
        break;
    }

    case SYS_WIFI_STATUS: {
        struct wifi_status st;
        if (wifi_status(&st) != 0)
            break;
        if (copy_to_user((void *)(uintptr_t)f->rdi, &st, sizeof(st)) != 0)
            break;
        ret = 0;
        break;
    }

    case SYS_WIFI_DISCONNECT:
        ret = wifi_disconnect();
        break;

    case SYS_NET_DNS: {
        char name[128];
        u32 ips[8];
        int n;


        if (copy_user_string(name, (const void *)(uintptr_t)f->rdi,
                             sizeof(name)) != 0)
            break;
        n = (int)f->rdx;
        if (n <= 0)
            break;
        if (n > (int)(sizeof(ips) / sizeof(ips[0])))
            n = (int)(sizeof(ips) / sizeof(ips[0]));
        int rc;

        if (n > (int)(sizeof(ips) / sizeof(ips[0])))
            n = (int)(sizeof(ips) / sizeof(ips[0]));
        rc = net_dns_resolve(name, ips, 3000);

        if (rc != 0)
            break;
        n = 1;
        if (copy_to_user((void *)(uintptr_t)f->rsi, ips,
                         (size_t)n * sizeof(ips[0])) != 0) {

            break;
        }
        ret = n;
        break;
    }

    /* --- audio -------------------------------------------------------- */
    case SYS_AUDIO_OPEN:
        ret = audio_open();
        break;

    case SYS_AUDIO_WRITE:
        if (!p)
            break;
        ret = audio_play((long)f->rdi, (const void *)(uintptr_t)f->rsi,
                         (u32)f->rdx);
        break;

    case SYS_AUDIO_CLOSE:
        ret = audio_close((long)f->rdi);
        break;

    case SYS_EXIT:
    case SYS_EXIT_GROUP:
        if (!p) {
            printk("syscall: SYS_EXIT with no current process\n");
            break;
        }
        process_exit(p, (int)f->rdi);   /* noreturn */
        break;

    default:
        ret = syscall_posix(f, nr);
        break;
    }

    return ret;
}
