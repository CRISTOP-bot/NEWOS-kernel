/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/net/net_socket.c
 * Description: NEWOS socket table plus the user-facing BSD-ish socket API.
 * Added: 2026-11-22
 */
#include <net/net_stack.h>
#include <net/net_internal.h>
#include <core/core_time.h>
#include <core/core_printk.h>
#include <iru_string.h>

/* Socket handles are slots in one process-owned table. The stack is
 * cooperative (single CPU, poll driven, no interrupts touching it), so
 * a plain array and no locks is exactly the right shape: two syscalls
 * never overlap, and the RX path runs on the same stack as the caller
 * that is polling for it.
 *
 * The slot itself carries the transport state (TCP control block and
 * the one-segment-in-flight sender, or the single queued UDP datagram);
 * net_tcp.c and net_udp.c operate on the same struct so a handle never
 * needs translating. */

static struct net_socket g_socks[NET_SOCK_MAX];
static u16 g_ephemeral = 49152;

/* --- slot table --------------------------------------------------------- */

struct net_socket *net_sock_alloc(int type, int owner)
{
    if (type != NET_SOCK_TCP && type != NET_SOCK_UDP)
        return NULL;

    for (int i = 0; i < NET_SOCK_MAX; i++) {
        struct net_socket *s = &g_socks[i];
        u64 rto;

        if (s->used)
            continue;
        memset(s, 0, sizeof(*s));
        s->used = 1;
        s->type = type;
        s->owner = owner;
        s->tcp_state = NET_TCP_CLOSED;
        s->mss = NET_TCP_MSS;

        /* One second of retransmission timeout, clamped to the tick
         * counter's granularity. */
        rto = net_ms_to_ticks(1000);
        if (rto == 0)
            rto = 1;
        if (rto > 0xFFFFFFFFu)
            rto = 0xFFFFFFFFu;
        s->rto_ticks = (u32)rto;
        return s;
    }
    return NULL;
}

struct net_socket *net_sock_get(int handle, int owner)
{
    if (handle < 0 || handle >= NET_SOCK_MAX)
        return NULL;
    if (!g_socks[handle].used || g_socks[handle].owner != owner)
        return NULL;
    return &g_socks[handle];
}

void net_sock_free(struct net_socket *s)
{
    if (!s)
        return;
    memset(s, 0, sizeof(*s));
}

/* Exact 4-tuple match. During the SYN handshake rip/rport are already
 * published by net_tcp_connect(), so the reply finds the socket. */
struct net_socket *net_sock_find_tcp(u32 rip, u16 rport, u16 lport)
{
    for (int i = 0; i < NET_SOCK_MAX; i++) {
        struct net_socket *s = &g_socks[i];

        if (!s->used || s->type != NET_SOCK_TCP)
            continue;
        if (s->rip == rip && s->rport == rport && s->lport == lport)
            return s;
    }
    return NULL;
}

struct net_socket *net_sock_find_udp(u16 lport)
{
    for (int i = 0; i < NET_SOCK_MAX; i++) {
        struct net_socket *s = &g_socks[i];

        if (!s->used || s->type != NET_SOCK_UDP)
            continue;
        if (s->lport == lport)
            return s;
    }
    return NULL;
}

struct net_socket *net_sock_find_udp_peer(u32 rip, u16 rport, u16 lport)
{
    for (int i = 0; i < NET_SOCK_MAX; i++) {
        struct net_socket *s = &g_socks[i];

        if (!s->used || s->type != NET_SOCK_UDP || !s->connected)
            continue;
        if (s->rip == rip && s->rport == rport && s->lport == lport)
            return s;
    }
    return NULL;
}

u16 net_sock_ephemeral(void)
{
    /* Walk the ephemeral range, skipping ports one of our sockets already
     * owns. The range is large enough that 16384 probes always succeed. */
    for (u32 i = 0; i < 16384u; i++) {
        u16 port = g_ephemeral++;
        int busy = 0;

        if (g_ephemeral < 49152)
            g_ephemeral = 49152;
        for (int j = 0; j < NET_SOCK_MAX; j++) {
            if (g_socks[j].used && g_socks[j].lport == port) {
                busy = 1;
                break;
            }
        }
        if (!busy)
            return port;
    }
    return 0;
}

void net_sock_reset_all(void)
{
    memset(g_socks, 0, sizeof(g_socks));
    g_ephemeral = 49152;
}

/* --- /proc/net snapshot rendering --------------------------------------- */

/* Bounded text sink for net_sock_render(): len counts every character
 * offered (including past the end), but only the first size-1 are
 * stored, so the result is always NUL-terminated and truncation is
 * reported honestly (bytes actually written) rather than overflowing
 * like a length-only snprintf return would tempt a caller to do. */
struct sock_out {
    char *buf;
    size_t size;
    size_t len;
};

static void sock_out_ch(struct sock_out *o, char c)
{
    if (o->len + 1 < o->size)
        o->buf[o->len] = c;
    o->len++;
}

static void sock_out_str(struct sock_out *o, const char *s)
{
    while (*s)
        sock_out_ch(o, *s++);
}

/* Exactly width uppercase hex digits, zero padded (the "%0widthX" the
 * Linux /proc/net format uses for addresses, ports and states). */
static void sock_out_hex(struct sock_out *o, u32 value, int width)
{
    static const char hex[] = "0123456789ABCDEF";

    for (int shift = (width - 1) * 4; shift >= 0; shift -= 4)
        sock_out_ch(o, hex[(value >> shift) & 0xFu]);
}

/* Decimal, space-padded to width (width 0 = no padding). */
static void sock_out_dec(struct sock_out *o, u32 value, int width)
{
    char digits[10];
    int n = 0;

    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    for (int pad = width - n; pad > 0; pad--)
        sock_out_ch(o, ' ');
    while (n > 0)
        sock_out_ch(o, digits[--n]);
}

/* Linux prints IPv4 addresses as the little-endian word: 10.0.2.15
 * (stored host-order 0x0A00020F) appears as "0F02000A". */
static u32 net_ip_le_word(u32 ip)
{
    return ((ip & 0xffu) << 24) | ((ip & 0xff00u) << 8) |
           ((ip >> 8) & 0xff00u) | ((ip >> 24) & 0xffu);
}

/* Internal tcp_state -> Linux /proc/net/tcp state code. Linux codes
 * with no internal equivalent (SYN_RECV=03, LISTEN=0A, CLOSING=0B) are
 * never produced: this stack has no listener, and its CLOSED slot
 * maps to Linux CLOSE=07 like its UDP sockets. */
static u32 net_tcp_linux_state(int state)
{
    switch (state) {
    case NET_TCP_ESTABLISHED: return 0x01u;
    case NET_TCP_SYN_SENT:    return 0x02u;
    case NET_TCP_FIN_WAIT_1:  return 0x04u;
    case NET_TCP_FIN_WAIT_2:  return 0x05u;
    case NET_TCP_TIME_WAIT:   return 0x06u;
    case NET_TCP_CLOSE_WAIT:  return 0x08u;
    case NET_TCP_LAST_ACK:    return 0x09u;
    case NET_TCP_CLOSED:
    default:                  return 0x07u;
    }
}

int net_sock_render(char *buf, size_t size, int udp)
{
    struct sock_out o;
    u32 sl = 0;

    if (!buf || size == 0)
        return -1;
    o.buf = buf;
    o.size = size;
    o.len = 0;

    /* Header lines byte-identical to the procfs stubs for these files. */
    if (!udp)
        sock_out_str(&o, "  sl  local_address rem_address   st tx_queue "
                         "rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    else
        sock_out_str(&o, "  sl  local_address rem_address   st tx_queue "
                         "rx_queue tr tm->when retrnsmt   uid  timeout inode "
                         "ref pointer drops\n");

    for (int i = 0; i < NET_SOCK_MAX; i++) {
        struct net_socket *s = &g_socks[i];
        u32 lip, st, txq = 0, rxq = 0;

        if (!s->used)
            continue;
        if (udp ? (s->type != NET_SOCK_UDP) : (s->type != NET_SOCK_TCP))
            continue;

        /* No per-socket local address exists (bind takes a port only);
         * the stack has the one host address. An unbound socket
         * (lport 0) renders 00000000:0000, as Linux does. */
        lip = s->lport ? net_ip_local() : 0;
        if (udp) {
            st = 0x07u;                 /* Linux: every UDP socket is 07 */
            rxq = s->udp_ready ? s->udp_len : 0;
        } else {
            st = net_tcp_linux_state(s->tcp_state);
            txq = s->snd_nxt >= s->snd_una ? s->snd_nxt - s->snd_una : 0;
            rxq = s->rx_len;
        }

        /* "%4d: %08X:%04X %08X:%04X %02X %08X:%08X 00:00000000 00000000
         *  %5u %8u %u" -- sl is the per-file row counter, uid is 0 and
         * inode is handle+1000, as there is no socket inode table to
         * take a number from (and slot 0 must not read as "no inode"). */
        sock_out_dec(&o, sl++, 4);
        sock_out_str(&o, ": ");
        sock_out_hex(&o, net_ip_le_word(lip), 8);
        sock_out_ch(&o, ':');
        sock_out_hex(&o, s->lport, 4);
        sock_out_ch(&o, ' ');
        sock_out_hex(&o, net_ip_le_word(s->rip), 8);
        sock_out_ch(&o, ':');
        sock_out_hex(&o, s->rport, 4);
        sock_out_ch(&o, ' ');
        sock_out_hex(&o, st, 2);
        sock_out_ch(&o, ' ');
        sock_out_hex(&o, txq, 8);
        sock_out_ch(&o, ':');
        sock_out_hex(&o, rxq, 8);
        sock_out_str(&o, " 00:00000000 00000000");
        sock_out_ch(&o, ' ');
        sock_out_dec(&o, 0, 5);         /* uid */
        sock_out_ch(&o, ' ');
        sock_out_dec(&o, 0, 8);         /* timeout */
        sock_out_ch(&o, ' ');
        sock_out_dec(&o, (u32)i + 1000u, 0);    /* inode = handle + 1000 */
        if (udp)
            sock_out_str(&o, " 1 00000000 0");   /* ref pointer drops */
        sock_out_ch(&o, '\n');
    }

    if (o.len < size)
        buf[o.len] = '\0';
    else
        buf[size - 1] = '\0';
    return (int)(o.len < size ? o.len : size - 1);
}

/* --- public handle API -------------------------------------------------- */

int net_sock_open(int type, int owner)
{
    for (int i = 0; i < NET_SOCK_MAX; i++) {
        if (!g_socks[i].used) {
            if (!net_sock_alloc(type, owner))
                return -1;
            return i;
        }
    }
    return -1;
}

int net_sock_connect(int handle, int owner, u32 ip, u16 port,
                     u32 timeout_ms)
{
    struct net_socket *s = net_sock_get(handle, owner);

    if (!s || port == 0)
        return -1;
    if (s->type == NET_SOCK_TCP)
        return net_tcp_connect(s, ip, port, timeout_ms);

    /* Connected UDP: latch the peer, pick a local port if unbound. */
    if (s->lport == 0) {
        s->lport = net_sock_ephemeral();
        if (s->lport == 0)
            return -1;
    }
    s->rip = ip;
    s->rport = port;
    s->connected = 1;
    return 0;
}

int net_sock_bind(int handle, int owner, u16 port)
{
    struct net_socket *s = net_sock_get(handle, owner);

    if (!s)
        return -1;
    if (s->type == NET_SOCK_TCP) {
        if (s->tcp_state != NET_TCP_CLOSED)
            return -1;
        s->lport = port ? port : net_sock_ephemeral();
        return s->lport ? 0 : -1;
    }

    s->lport = port ? port : net_sock_ephemeral();
    return s->lport ? 0 : -1;
}

int net_sock_send(int handle, int owner, const void *buf, u32 len,
                  u32 timeout_ms)
{
    struct net_socket *s = net_sock_get(handle, owner);

    if (!s || !buf)
        return -1;
    if (s->type == NET_SOCK_TCP)
        return net_tcp_send(s, buf, len, timeout_ms);

    if (!s->connected || s->rport == 0)
        return -1;
    if (s->lport == 0) {
        s->lport = net_sock_ephemeral();
        if (s->lport == 0)
            return -1;
    }
    return net_udp_sendto(s, s->rip, s->rport, buf, len, timeout_ms);
}

int net_sock_recv(int handle, int owner, void *buf, u32 len,
                  u32 timeout_ms)
{
    struct net_socket *s = net_sock_get(handle, owner);
    u64 deadline;

    if (!s || (!buf && len))
        return -1;
    if (s->type == NET_SOCK_TCP)
        return net_tcp_recv(s, buf, len, timeout_ms);

    if (len == 0)
        return 0;
    deadline = net_ticks() + net_ms_to_ticks(timeout_ms);
    while (!s->udp_ready) {
        if (net_ticks() >= deadline)
            return -1;
        net_poll();
        if (s->udp_ready)
            break;
        if (timeout_ms == 0)
            return -1;
        core_time_delay_us(1000);
    }

    {
        u32 n = s->udp_len < len ? s->udp_len : len;

        memcpy(buf, s->udp, n);
        s->udp_ready = 0;
        s->udp_len = 0;
        return (int)n;
    }
}

int net_sock_close(int handle, int owner)
{
    struct net_socket *s = net_sock_get(handle, owner);

    if (!s)
        return -1;
    if (s->type == NET_SOCK_TCP)
        net_tcp_close(s);
    net_sock_free(s);
    return 0;
}

/* --- ICMP convenience --------------------------------------------------- */

int net_ping(u32 ip, u32 timeout_ms, u32 *rtt_us)
{
    static u8 reply[64];
    static const char payload[] = "NEWOS ping";
    u32 rlen = 0;
    u64 t0, t1, hz;

    if (!net_up() || !rtt_us)
        return -1;

    /* net_icmp_ping() takes microseconds and keeps its own budget in a
     * 32-bit counter; 60 s is far beyond any useful RTT and cannot
     * overflow the multiply. */
    if (timeout_ms > 60000)
        timeout_ms = 60000;

    t0 = net_ticks();
    if (net_icmp_ping(ip, payload, (u32)(sizeof(payload) - 1),
                      reply, &rlen, timeout_ms * 1000u) != 0)
        return -1;
    t1 = net_ticks();

    hz = core_time_hz();
    if (hz == 0)
        *rtt_us = (u32)((t1 - t0) * 1000u);
    else
        *rtt_us = (u32)(((t1 - t0) * 1000000u) / hz);
    return 0;
}
