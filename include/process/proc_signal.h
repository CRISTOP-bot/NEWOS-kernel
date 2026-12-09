#ifndef KERNEL_PROC_SIGNAL_H
#define KERNEL_PROC_SIGNAL_H

#include <core/core_types.h>

struct process;
struct x64_iframe;

/* Minimal Linux-compatible signal support for x86_64 user processes.
 * Enough for glibc static binaries and common POSIX programs: rt_sigaction,
 * rt_sigprocmask, rt_sigreturn, sigaltstack, kill/tgkill delivery,
 * default actions, and handler delivery on return to ring 3. */

#define K_SIG_MAX 64

#define K_SIGHUP    1
#define K_SIGINT    2
#define K_SIGQUIT   3
#define K_SIGILL    4
#define K_SIGTRAP   5
#define K_SIGABRT   6
#define K_SIGBUS    7
#define K_SIGFPE    8
#define K_SIGKILL   9
#define K_SIGUSR1   10
#define K_SIGSEGV   11
#define K_SIGUSR2   12
#define K_SIGPIPE   13
#define K_SIGALRM   14
#define K_SIGTERM   15
#define K_SIGSTKFLT 16
#define K_SIGCHLD   17
#define K_SIGCONT   18
#define K_SIGSTOP   19
#define K_SIGTSTP   20
#define K_SIGTTIN   21
#define K_SIGTTOU   22
#define K_SIGURG    23
#define K_SIGXCPU   24
#define K_SIGXFSZ   25
#define K_SIGVTALRM 26
#define K_SIGPROF   27
#define K_SIGWINCH  28
#define K_SIGIO     29
#define K_SIGPWR    30
#define K_SIGSYS    31

#define K_SA_RESTORER  0x04000000
#define K_SA_ONSTACK   0x08000000
#define K_SA_RESTART   0x10000000
#define K_SA_NODEFER   0x40000000
#define K_SA_RESETHAND 0x80000000
#define K_SA_SIGINFO   0x00000004

#define K_SIG_DFL ((u64)0)
#define K_SIG_IGN ((u64)1)

#define K_SIG_BLOCK   0
#define K_SIG_UNBLOCK 1
#define K_SIG_SETMASK 2

typedef struct {
    u64 bits[1];
} k_sigset_t;

struct k_sigaction {
    u64 sa_handler;
    u64 sa_flags;
    u64 sa_restorer;
    k_sigset_t sa_mask;
};

typedef struct {
    void *ss_sp;
    int ss_flags;
    u64 ss_size;
} k_stack_t;

#define K_SS_ONSTACK 1
#define K_SS_DISABLE 2

struct k_signal_state {
    u64 pending;
    u64 blocked;
    u64 saved_mask;       /* for sigsuspend / handler restore */
    int in_sigsuspend;
    int in_handler;
    struct k_sigaction actions[K_SIG_MAX + 1];
    k_stack_t altstack;
};

/* x86_64 Linux rt_sigframe layout (enough for rt_sigreturn). */
struct k_ucontext {
    unsigned long uc_flags;
    void *uc_link;
    k_stack_t uc_stack;
    unsigned long uc_mcontext_r8;
    unsigned long uc_mcontext_r9;
    unsigned long uc_mcontext_r10;
    unsigned long uc_mcontext_r11;
    unsigned long uc_mcontext_r12;
    unsigned long uc_mcontext_r13;
    unsigned long uc_mcontext_r14;
    unsigned long uc_mcontext_r15;
    unsigned long uc_mcontext_rdi;
    unsigned long uc_mcontext_rsi;
    unsigned long uc_mcontext_rbp;
    unsigned long uc_mcontext_rbx;
    unsigned long uc_mcontext_rdx;
    unsigned long uc_mcontext_rax;
    unsigned long uc_mcontext_rcx;
    unsigned long uc_mcontext_rsp;
    unsigned long uc_mcontext_rip;
    unsigned long uc_mcontext_eflags;
    unsigned short uc_mcontext_cs;
    unsigned short uc_mcontext_gs;
    unsigned short uc_mcontext_fs;
    unsigned short uc_mcontext_pad;
    unsigned long uc_mcontext_err;
    unsigned long uc_mcontext_trapno;
    unsigned long uc_mcontext_oldmask;
    unsigned long uc_mcontext_cr2;
    void *uc_mcontext_fpstate;
    unsigned long uc_mcontext_reserved1[8];
    /* sigset_t uc_sigmask follows in Linux; we keep a simplified frame. */
};

void signal_init_process(struct process *p);
int  signal_send(struct process *p, int sig);
int  signal_send_pid(pid_t pid, int sig);
void signal_deliver(struct x64_iframe *f);
long signal_sys_rt_sigaction(struct x64_iframe *f, struct process *p);
long signal_sys_rt_sigprocmask(struct x64_iframe *f, struct process *p);
long signal_sys_rt_sigreturn(struct x64_iframe *f, struct process *p);
long signal_sys_sigaltstack(struct x64_iframe *f, struct process *p);
long signal_sys_rt_sigpending(struct x64_iframe *f, struct process *p);
long signal_sys_rt_sigsuspend(struct x64_iframe *f, struct process *p);
long signal_sys_kill(struct x64_iframe *f, struct process *p);
long signal_sys_tgkill(struct x64_iframe *f, struct process *p);

#endif