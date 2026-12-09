#include <process/proc_signal.h>
#include <process/proc_process.h>
#include <process/sched.h>
#include <mm/mm_usercopy.h>
#include <core/core_printk.h>
#include <iru_string.h>
#include <x86_frame.h>

#define SIG_RET_ERROR (-1)

/* Minimal Linux x86_64 signal delivery. It is intentionally small: enough for
 * glibc startup, handler install/return, kill/tgkill, and default actions.
 * No real-time queue, no ptrace, no job-control groups beyond basic defaults. */

static u64 sig_bit(int sig)
{
    if (sig < 1 || sig > K_SIG_MAX)
        return 0;
    return 1ull << (sig - 1);
}

static int sig_valid(int sig)
{
    return sig >= 1 && sig <= K_SIG_MAX;
}

static int sig_uncatchable(int sig)
{
    return sig == K_SIGKILL || sig == K_SIGSTOP;
}

static int sig_default_ignore(int sig)
{
    switch (sig) {
    case K_SIGCHLD:
    case K_SIGURG:
    case K_SIGWINCH:
    case K_SIGCONT:
        return 1;
    default:
        return 0;
    }
}

static int sig_default_stop(int sig)
{
    return sig == K_SIGSTOP || sig == K_SIGTSTP ||
           sig == K_SIGTTIN || sig == K_SIGTTOU;
}

void signal_init_process(struct process *p)
{
    if (!p)
        return;
    memset(&p->sig, 0, sizeof(p->sig));
    p->sig.altstack.ss_flags = K_SS_DISABLE;
}

int signal_send(struct process *p, int sig)
{
    if (!p || !sig_valid(sig))
        return -1;
    p->sig.pending |= sig_bit(sig);
    return 0;
}

static struct process *find_pid(pid_t pid)
{
    if (pid <= 0)
        return NULL;
    return sched_find_process(pid);
}

int signal_send_pid(pid_t pid, int sig)
{
    struct process *p = find_pid(pid);
    if (!p)
        return -1;
    return signal_send(p, sig);
}

static int pick_signal(struct process *p)
{
    u64 deliverable = p->sig.pending & ~p->sig.blocked;
    /* SIGKILL/SIGSTOP can't be blocked, but we don't track them specially. */
    deliverable |= (p->sig.pending & (sig_bit(K_SIGKILL) | sig_bit(K_SIGSTOP)));
    if (!deliverable)
        return 0;
    for (int sig = 1; sig <= K_SIG_MAX; sig++) {
        if (deliverable & sig_bit(sig))
            return sig;
    }
    return 0;
}

/* Linux x86_64 rt_sigframe, simplified. Must be ABI-compatible enough for
 * glibc's __restore_rt / rt_sigreturn. */
struct linux_sigcontext {
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    u16 cs, gs, fs, __pad0;
    u64 err, trapno, oldmask, cr2;
    u64 fpstate; /* pointer */
    u64 reserved1[8];
};

struct linux_ucontext {
    unsigned long uc_flags;
    struct linux_ucontext *uc_link;
    k_stack_t uc_stack;
    struct linux_sigcontext uc_mcontext;
    k_sigset_t uc_sigmask;
    char __fpregs_mem[512] __attribute__((aligned(16)));
};

struct linux_siginfo {
    int si_signo;
    int si_errno;
    int si_code;
    int __pad0;
    int _sifields[28];
};

struct rt_sigframe {
    char *pretcode;
    struct linux_ucontext uc;
    struct linux_siginfo info;
};

static void term_signal(struct process *p, int sig)
{
    if (!p)
        return;
    p->exit_code = PROCESS_EXIT_SIGNAL_BASE + sig;
    process_exit(p, p->exit_code);
}

void signal_deliver(struct x64_iframe *f)
{
    struct process *p = process_current();
    if (!p || !f)
        return;
    if ((f->cs & 3) != 3)
        return;
    if (p->sig.in_handler)
        return;

    int sig = pick_signal(p);
    if (!sig)
        return;
    p->sig.pending &= ~sig_bit(sig);

    struct k_sigaction *ka = &p->sig.actions[sig];
    u64 handler = ka->sa_handler;
    if (handler == K_SIG_IGN)
        return;
    if (handler == K_SIG_DFL) {
        if (sig_default_ignore(sig) || sig_default_stop(sig))
            return;
        term_signal(p, sig);
        return;
    }
    if (sig_uncatchable(sig)) {
        term_signal(p, sig);
        return;
    }

    /* Build rt_sigframe on user stack. */
    u64 usp = f->rsp;
    if ((ka->sa_flags & K_SA_ONSTACK) &&
        !(p->sig.altstack.ss_flags & K_SS_DISABLE) &&
        p->sig.altstack.ss_sp) {
        usp = (u64)(uintptr_t)p->sig.altstack.ss_sp + p->sig.altstack.ss_size;
    }
    usp -= sizeof(struct rt_sigframe);
    usp &= ~0xfull; /* 16-byte align */

    struct rt_sigframe kf;
    memset(&kf, 0, sizeof(kf));
    kf.pretcode = (char *)(uintptr_t)ka->sa_restorer;
    kf.info.si_signo = sig;
    kf.uc.uc_flags = 0;
    kf.uc.uc_link = 0;
    kf.uc.uc_stack = p->sig.altstack;
    kf.uc.uc_sigmask.bits[0] = p->sig.blocked;
    kf.uc.uc_mcontext.r8 = f->r8;
    kf.uc.uc_mcontext.r9 = f->r9;
    kf.uc.uc_mcontext.r10 = f->r10;
    kf.uc.uc_mcontext.r11 = f->r11;
    kf.uc.uc_mcontext.r12 = f->r12;
    kf.uc.uc_mcontext.r13 = f->r13;
    kf.uc.uc_mcontext.r14 = f->r14;
    kf.uc.uc_mcontext.r15 = f->r15;
    kf.uc.uc_mcontext.rdi = f->rdi;
    kf.uc.uc_mcontext.rsi = f->rsi;
    kf.uc.uc_mcontext.rbp = f->rbp;
    kf.uc.uc_mcontext.rbx = f->rbx;
    kf.uc.uc_mcontext.rdx = f->rdx;
    kf.uc.uc_mcontext.rax = f->rax;
    kf.uc.uc_mcontext.rcx = f->rcx;
    kf.uc.uc_mcontext.rsp = f->rsp;
    kf.uc.uc_mcontext.rip = f->rip;
    kf.uc.uc_mcontext.eflags = f->rflags;
    kf.uc.uc_mcontext.cs = (u16)f->cs;
    kf.uc.uc_mcontext.gs = 0;
    kf.uc.uc_mcontext.fs = 0;
    kf.uc.uc_mcontext.err = f->err;
    kf.uc.uc_mcontext.trapno = f->vec;
    kf.uc.uc_mcontext.oldmask = p->sig.blocked;
    kf.uc.uc_mcontext.cr2 = 0;
    kf.uc.uc_mcontext.fpstate = (u64)(usp + __builtin_offsetof(struct rt_sigframe, uc.__fpregs_mem));
    memcpy(kf.uc.__fpregs_mem, p->thread.fpu, sizeof(p->thread.fpu));

    if (copy_to_user((void *)(uintptr_t)usp, &kf, sizeof(kf)) != 0) {
        term_signal(p, K_SIGSEGV);
        return;
    }

    u64 new_mask = p->sig.blocked | ka->sa_mask.bits[0];
    if (!(ka->sa_flags & K_SA_NODEFER))
        new_mask |= sig_bit(sig);
    new_mask &= ~(sig_bit(K_SIGKILL) | sig_bit(K_SIGSTOP));
    p->sig.saved_mask = p->sig.blocked;
    p->sig.blocked = new_mask;
    p->sig.in_handler = 1;

    f->rip = handler;
    f->rsp = usp;
    f->rdi = (u64)sig;
    f->rsi = usp + __builtin_offsetof(struct rt_sigframe, info);
    f->rdx = usp + __builtin_offsetof(struct rt_sigframe, uc);
    /* Return address for handler: sa_restorer must be valid. */
    /* We already placed pretcode at [rsp]; handler will ret to it. */
}

long signal_sys_rt_sigreturn(struct x64_iframe *f, struct process *p)
{
    if (!p || !f)
        return SIG_RET_ERROR;
    /* Frame is at current user RSP (restorer did syscall). */
    struct rt_sigframe kf;
    u64 usp = f->rsp;
    if (copy_from_user(&kf, (const void *)(uintptr_t)usp, sizeof(kf)) != 0)
        return SIG_RET_ERROR;

    f->r8 = kf.uc.uc_mcontext.r8;
    f->r9 = kf.uc.uc_mcontext.r9;
    f->r10 = kf.uc.uc_mcontext.r10;
    f->r11 = kf.uc.uc_mcontext.r11;
    f->r12 = kf.uc.uc_mcontext.r12;
    f->r13 = kf.uc.uc_mcontext.r13;
    f->r14 = kf.uc.uc_mcontext.r14;
    f->r15 = kf.uc.uc_mcontext.r15;
    f->rdi = kf.uc.uc_mcontext.rdi;
    f->rsi = kf.uc.uc_mcontext.rsi;
    f->rbp = kf.uc.uc_mcontext.rbp;
    f->rbx = kf.uc.uc_mcontext.rbx;
    f->rdx = kf.uc.uc_mcontext.rdx;
    f->rax = kf.uc.uc_mcontext.rax;
    f->rcx = kf.uc.uc_mcontext.rcx;
    f->rsp = kf.uc.uc_mcontext.rsp;
    f->rip = kf.uc.uc_mcontext.rip;
    f->rflags = (kf.uc.uc_mcontext.eflags & 0x00000000002d7fd5ull) | 0x202;
    f->cs = 0x1b;
    f->ss = 0x23;
    memcpy(p->thread.fpu, kf.uc.__fpregs_mem, sizeof(p->thread.fpu));
    p->sig.blocked = kf.uc.uc_sigmask.bits[0] & ~(sig_bit(K_SIGKILL) | sig_bit(K_SIGSTOP));
    p->sig.in_handler = 0;
    return (long)f->rax;
}

long signal_sys_rt_sigaction(struct x64_iframe *f, struct process *p)
{
    int sig = (int)f->rdi;
    const void *uact = (const void *)(uintptr_t)f->rsi;
    void *uold = (void *)(uintptr_t)f->rdx;
    size_t sigsetsize = (size_t)f->r10;
    if (!p || !sig_valid(sig) || sig_uncatchable(sig))
        return SIG_RET_ERROR;
    if (sigsetsize != sizeof(k_sigset_t) && sigsetsize != 8)
        return SIG_RET_ERROR;

    struct k_sigaction old = p->sig.actions[sig];
    if (uold && copy_to_user(uold, &old, sizeof(old)) != 0)
        return SIG_RET_ERROR;
    if (uact) {
        struct k_sigaction act;
        memset(&act, 0, sizeof(act));
        if (copy_from_user(&act, uact, sizeof(act)) != 0)
            return SIG_RET_ERROR;
        act.sa_mask.bits[0] &= ~(sig_bit(K_SIGKILL) | sig_bit(K_SIGSTOP));
        p->sig.actions[sig] = act;
        if (act.sa_handler == K_SIG_IGN)
            p->sig.pending &= ~sig_bit(sig);
    }
    return 0;
}

long signal_sys_rt_sigprocmask(struct x64_iframe *f, struct process *p)
{
    int how = (int)f->rdi;
    const void *uset = (const void *)(uintptr_t)f->rsi;
    void *uold = (void *)(uintptr_t)f->rdx;
    size_t sigsetsize = (size_t)f->r10;
    if (!p || (sigsetsize != sizeof(k_sigset_t) && sigsetsize != 8))
        return SIG_RET_ERROR;
    if (uold) {
        k_sigset_t old = { .bits = { p->sig.blocked } };
        if (copy_to_user(uold, &old, sizeof(old)) != 0)
            return SIG_RET_ERROR;
    }
    if (uset) {
        k_sigset_t set;
        memset(&set, 0, sizeof(set));
        if (copy_from_user(&set, uset, sizeof(set)) != 0)
            return SIG_RET_ERROR;
        u64 m = set.bits[0] & ~(sig_bit(K_SIGKILL) | sig_bit(K_SIGSTOP));
        if (how == K_SIG_BLOCK) p->sig.blocked |= m;
        else if (how == K_SIG_UNBLOCK) p->sig.blocked &= ~m;
        else if (how == K_SIG_SETMASK) p->sig.blocked = m;
        else return SIG_RET_ERROR;
    }
    return 0;
}

long signal_sys_sigaltstack(struct x64_iframe *f, struct process *p)
{
    const k_stack_t *uss = (const k_stack_t *)(uintptr_t)f->rdi;
    k_stack_t *uold = (k_stack_t *)(uintptr_t)f->rsi;
    if (!p)
        return SIG_RET_ERROR;
    if (uold && copy_to_user(uold, &p->sig.altstack, sizeof(*uold)) != 0)
        return SIG_RET_ERROR;
    if (uss) {
        k_stack_t ss;
        if (copy_from_user(&ss, uss, sizeof(ss)) != 0)
            return SIG_RET_ERROR;
        p->sig.altstack = ss;
    }
    return 0;
}

long signal_sys_rt_sigpending(struct x64_iframe *f, struct process *p)
{
    if (!p)
        return SIG_RET_ERROR;
    k_sigset_t set = { .bits = { p->sig.pending } };
    if (copy_to_user((void *)(uintptr_t)f->rdi, &set, sizeof(set)) != 0)
        return SIG_RET_ERROR;
    return 0;
}

long signal_sys_rt_sigsuspend(struct x64_iframe *f, struct process *p)
{
    k_sigset_t set;
    if (!p)
        return SIG_RET_ERROR;
    if (copy_from_user(&set, (const void *)(uintptr_t)f->rdi, sizeof(set)) != 0)
        return SIG_RET_ERROR;
    p->sig.saved_mask = p->sig.blocked;
    p->sig.blocked = set.bits[0] & ~(sig_bit(K_SIGKILL) | sig_bit(K_SIGSTOP));
    p->sig.in_sigsuspend = 1;
    /* Block until a signal is delivered; delivery will adjust mask in
     * rt_sigreturn. Simple cooperative spin/yield. */
    while ((p->sig.pending & ~p->sig.blocked) == 0) {
        if (sched_yield(f))
            return 0;
        __asm__ volatile("pause" ::: "memory");
    }
    return -4; /* -EINTR */
}

long signal_sys_kill(struct x64_iframe *f, struct process *p)
{
    (void)p;
    pid_t pid = (pid_t)f->rdi;
    int sig = (int)f->rsi;
    if (sig == 0)
        return find_pid(pid) ? 0 : SIG_RET_ERROR;
    if (!sig_valid(sig))
        return SIG_RET_ERROR;
    return signal_send_pid(pid, sig);
}

long signal_sys_tgkill(struct x64_iframe *f, struct process *p)
{
    pid_t tgid = (pid_t)f->rdi;
    pid_t tid = (pid_t)f->rsi;
    int sig = (int)f->rdx;
    (void)p;
    if (sig == 0)
        return find_pid(tgid) ? 0 : SIG_RET_ERROR;
    if (!sig_valid(sig))
        return SIG_RET_ERROR;
    /* Single-threaded: tid==tgid==pid. */
    struct process *target = find_pid(tgid);
    if (!target || target->pid != tid)
        return SIG_RET_ERROR;
    return signal_send(target, sig);
}
