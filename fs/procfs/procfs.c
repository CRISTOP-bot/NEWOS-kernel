/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/fs/procfs/procfs.c
 * Description: procfs: the read-only kernel information filesystem mounted at /proc.
 * Added: 2026-10-17
 */
#include <fs/vfs.h>
#include <fs/procfs/procfs.h>
#include <core/core_bootinfo.h>
#include <core/core_printk.h>
#include <core/core_time.h>
#include <core/core_version.h>
#include <core/core_cpuinfo.h>
#include <mm/mm_pmm.h>
/* net_stack.h getters, declared locally: the FS layer may not import NET. */
u32 net_ip_local(void);
u32 net_ip_netmask(void);
u32 net_ip_gateway(void);
/* sched_visit() (SYS_PS introspection), declared locally for the same
 * reason: the FS layer may not import PROC. Only the count is used. */
struct process;
void sched_visit(void (*fn)(struct process *p, void *arg), void *arg);
#include <iru_format.h>
#include <iru_string.h>

/* procfs: the read-only kernel information filesystem mounted at /proc.
 *
 * The current implementation exposes the small, honest core of a live
 * /proc: identity, uptime, memory, mounts, filesystems and the boot
 * command line. Process listing still lives behind SYS_PS because the
 * process and filesystem layers are deliberately independent; adding a
 * process provider is future work (see ROADMAP.md, v0.4). */

enum procfs_kind {
    PROCFS_VERSION,
    PROCFS_CMDLINE,
    PROCFS_UPTIME,
    PROCFS_MEMINFO,
    PROCFS_CPUINFO,
    PROCFS_STAT,
    PROCFS_FILESYSTEMS,
    PROCFS_MOUNTS,
    PROCFS_NET_ROUTE,
    PROCFS_NET_ARP,
    PROCFS_NET_TCP,
    PROCFS_NET_UDP,
    PROCFS_NET_TCP6,
    PROCFS_NET_UDP6,
    PROCFS_NET_RAW,
    PROCFS_NET_RAW6,
    PROCFS_NET_UNIX,
};

struct procfs_file {
    const char *name;
    enum procfs_kind kind;
};

static const struct procfs_file procfs_files[] = {
    { "version",     PROCFS_VERSION     },
    { "cmdline",     PROCFS_CMDLINE     },
    { "uptime",      PROCFS_UPTIME      },
    { "meminfo",     PROCFS_MEMINFO     },
    { "cpuinfo",     PROCFS_CPUINFO     },
    { "stat",        PROCFS_STAT        },
    { "filesystems", PROCFS_FILESYSTEMS },
    { "mounts",      PROCFS_MOUNTS      },
};

static const char procfs_filesystems[] =
    "nodev\ttmpfs\n"
    "nodev\tdevfs\n"
    "nodev\tproc\n"
    "nodev\tsysfs\n";

/* The synthetic root is a RAM-backed tree; these entries describe the
 * current fixed mount set. They are intentionally read-only. */
static const struct procfs_file procfs_net_files[] = {
    { "route", PROCFS_NET_ROUTE },
    { "arp",   PROCFS_NET_ARP   },
    { "tcp",   PROCFS_NET_TCP   },
    { "udp",   PROCFS_NET_UDP   },
    { "tcp6",  PROCFS_NET_TCP6  },
    { "udp6",  PROCFS_NET_UDP6  },
    { "raw",   PROCFS_NET_RAW   },
    { "raw6",  PROCFS_NET_RAW6  },
    { "unix",  PROCFS_NET_UNIX  },
};

/* proc net files use little-endian hex IPv4 words (host order reversed). */
static unsigned long procfs_hex_le(u32 ip)
{
    return (unsigned long)(((ip & 0xffu) << 24) | ((ip & 0xff00u) << 8) |
                           ((ip >> 8) & 0xff00u) | ((ip >> 24) & 0xffu));
}

static const char procfs_mounts[] =
    "tmpfs / tmpfs rw 0 0\n"
    "devfs /dev devfs rw 0 0\n"
    "proc /proc proc ro 0 0\n"
    "sysfs /sys sysfs ro 0 0\n";

static size_t procfs_format(char *buf, size_t size, const char *fmt, ...)
{
    __builtin_va_list args;
    __builtin_va_start(args, fmt);
    size_t n = vsnformat(buf, size, fmt, args);
    __builtin_va_end(args);
    if (n >= size)
        n = size ? size - 1 : 0;
    return n;
}

static size_t procfs_copy(char *buf, size_t size, const char *text)
{
    size_t n = strlen(text);
    if (n >= size)
        n = size ? size - 1 : 0;
    if (n)
        memcpy(buf, text, n);
    if (size)
        buf[n] = '\0';
    return n;
}

/* Days from civil date (Hinnant's algorithm), as in the syscall layer's
 * epoch_now(): NEWOS has no exported boot-epoch helper, so /proc/stat
 * derives btime from the CMOS wall clock (core_time_wallclock) minus
 * uptime. Returns 0 on RTC failure/invalid result. */
static s64 procfs_days_from_civil(s64 y, u32 m, u32 d)
{
    y -= m <= 2;
    s64 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = (u32)(y - era * 400);
    u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (s64)doe - 719468;
}

static u64 procfs_btime(u64 ticks, u64 hz)
{
    struct nsh_time t;
    if (core_time_wallclock(&t) != 0)
        return 0;
    s64 now = procfs_days_from_civil((s64)t.year, t.mon, t.day) * 86400 +
              (s64)t.hour * 3600 + (s64)t.min * 60 + t.sec;
    s64 btime = now - (s64)(hz ? ticks / hz : 0);
    return btime > 0 ? (u64)btime : 0;
}

static void procfs_count_process(struct process *p, void *arg)
{
    (void)p;
    (*(u64 *)arg)++;
}

static size_t procfs_render(enum procfs_kind kind, char *buf, size_t size)
{
    switch (kind) {
    case PROCFS_VERSION:
        return procfs_format(buf, size, "NEWOS %s (x86_64)\n",
                             NEWOS_VERSION);

    case PROCFS_CMDLINE:
        return procfs_format(buf, size, "%s\n",
                             g_boot_cmdline ? g_boot_cmdline : "");

    case PROCFS_UPTIME: {
        u64 hz = core_time_hz();
        u64 ticks = core_time_ticks();
        u64 sec = hz ? ticks / hz : 0;
        u64 centi = hz ? ((ticks % hz) * 100) / hz : 0;
        return procfs_format(buf, size, "%llu.%02llu\n", sec, centi);
    }

    case PROCFS_MEMINFO: {
        u64 total_kb = pmm_total_frames() * 4;
        u64 free_kb = pmm_free_frames() * 4;
        u64 used_kb = total_kb >= free_kb ? total_kb - free_kb : 0;
        return procfs_format(
            buf, size,
            "MemTotal:       %llu kB\n"
            "MemFree:        %llu kB\n"
            "MemAvailable:   %llu kB\n"
            "MemUsed:        %llu kB\n"
            "Buffers:        0 kB\n"
            "Cached:         0 kB\n"
            "SwapTotal:      0 kB\n"
            "SwapFree:       0 kB\n",
            total_kb, free_kb, free_kb, used_kb);
    }

    case PROCFS_CPUINFO:
        return arch_cpuinfo_render(buf, size);

    case PROCFS_STAT: {
        /* NEWOS has no per-mode CPU accounting (no user/nice/system
         * split anywhere; times() likewise falls back to raw ticks)
         * and no intr/ctxt counters, so those lines stay omitted and
         * the unmeasured cpu fields are honest zeros. Elapsed PIT
         * ticks go to idle, keeping the field sum equal to total
         * elapsed ticks. processes is the live resident count
         * (runnable + zombie via sched_visit, as SYS_PS sees it);
         * NEWOS keeps no cumulative fork counter to report instead.
         * The whole body is well under the 512-byte content buffer. */
        u64 hz = core_time_hz();
        u64 ticks = core_time_ticks();
        u64 processes = 0;
        sched_visit(procfs_count_process, &processes);
        return procfs_format(buf, size,
            "cpu  0 0 0 %llu 0 0 0 0 0 0\n"
            "btime %llu\n"
            "processes %llu\n",
            ticks, procfs_btime(ticks, hz), processes);
    }

    case PROCFS_FILESYSTEMS:
        return procfs_copy(buf, size, procfs_filesystems);

    case PROCFS_MOUNTS:
        return procfs_copy(buf, size, procfs_mounts);

    case PROCFS_NET_ROUTE: {
        u32 local = net_ip_local();
        u32 mask = net_ip_netmask();
        u32 gw = net_ip_gateway();
        u32 net = local & mask;
        return procfs_format(buf, size,
            "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n"
            "eth0\t%08lX\t00000000\t0001\t0\t0\t0\t%08lX\t1500\t0\t0\n"
            "eth0\t00000000\t%08lX\t0003\t0\t0\t0\t00000000\t1500\t0\t0\n",
            procfs_hex_le(net), procfs_hex_le(mask), procfs_hex_le(gw));
    }

    case PROCFS_NET_ARP:
        return procfs_copy(buf, size,
            "IP address\tHW type\tFlags\tHW address\tMask\tDevice\n");

    case PROCFS_NET_TCP:
        return procfs_copy(buf, size,
            "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");

    case PROCFS_NET_UDP:
        return procfs_copy(buf, size,
            "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");

    case PROCFS_NET_RAW:
        return procfs_copy(buf, size,
            "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");

    case PROCFS_NET_TCP6:
    case PROCFS_NET_UDP6:
    case PROCFS_NET_RAW6:
        return procfs_copy(buf, size, "");

    case PROCFS_NET_UNIX:
        return procfs_copy(buf, size,
            "Num\tRefCount\tProtocol\tFlags\tType\tSt\tInode\tPath\n");
    }

    return (size_t)-1;
}

static int procfs_read(struct vfs_file *f, void *buf, size_t len, size_t *got)
{
    *got = 0;

    if (!f || !f->inode || !f->inode->private)
        return -1;

    const struct procfs_file *file = f->inode->private;
    char content[512];
    size_t n = procfs_render(file->kind, content, sizeof(content));
    if (n == (size_t)-1)
        return -1;

    if (f->offset >= n)
        return 0;

    size_t avail = n - f->offset;
    if (avail > len)
        avail = len;
    memcpy(buf, content + f->offset, avail);
    *got = avail;
    return 0;
}

static struct inode_ops procfs_file_ops = {
    .read = procfs_read,
};

static struct inode_ops procfs_root_ops = {
    /* The VFS core lists children directly; no custom readdir is needed. */
};

static struct vfs_inode *g_proc_root;

struct vfs_inode *procfs_mount(struct vfs_inode *parent)
{
    if (g_proc_root)
        return g_proc_root;

    /* initramfs already created /proc; replace its placeholder ops so the
     * path is a real procfs mount instead of an empty tmpfs directory. */
    struct vfs_inode *root = vfs_lookup("/proc");
    if (!root) {
        if (!parent)
            return NULL;
        root = vfs_alloc_inode(parent, "proc", VFS_MODE_DIR | 0555,
                               &procfs_root_ops, NULL);
    } else {
        root->ops = &procfs_root_ops;
        root->private = NULL;
        root->mode = VFS_MODE_DIR | 0555;
    }
    if (!root)
        return NULL;

    for (size_t i = 0; i < sizeof(procfs_files) / sizeof(procfs_files[0]);
         i++) {
        struct vfs_inode *in =
            vfs_alloc_inode(root, procfs_files[i].name,
                            VFS_MODE_REG | 0444, &procfs_file_ops,
                            (void *)&procfs_files[i]);
        if (!in) {
            pr_warn("procfs: failed to create /proc/%s\n",
                    procfs_files[i].name);
            return NULL;
        }
    }

    {
        struct vfs_inode *netdir =
            vfs_alloc_inode(root, "net", VFS_MODE_DIR | 0555,
                            &procfs_root_ops, NULL);
        if (!netdir) {
            pr_warn("procfs: failed to create /proc/net\n");
            return NULL;
        }
        for (size_t i = 0; i < sizeof(procfs_net_files) / sizeof(procfs_net_files[0]); i++) {
            struct vfs_inode *nin =
                vfs_alloc_inode(netdir, procfs_net_files[i].name,
                                VFS_MODE_REG | 0444, &procfs_file_ops,
                                (void *)&procfs_net_files[i]);
            if (!nin) {
                pr_warn("procfs: failed to create /proc/net/%s\n",
                        procfs_net_files[i].name);
                return NULL;
            }
        }
    }

    g_proc_root = root;
    pr_info("procfs: mounted /proc (%zu files)\n",
            sizeof(procfs_files) / sizeof(procfs_files[0]));
    return root;
}

void procfs_init(void)
{
    procfs_mount(vfs_root());
}
