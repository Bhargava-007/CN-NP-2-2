#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/if_tun.h>
#include <arpa/inet.h>
 
#define RBUF 65536
#define QMAX 64
 
enum { LISTEN_S = 0, SYN_RCVD, ESTABLISHED, LAST_ACK };
 
static int loss_pct = 0;     /* simulated loss of outgoing DATA segments, percent */
static int drop_first = 0;   /* if 1: drop only the very first data segment */
static int data_count = 0;   /* number of data segments passed to send_tcp */
 
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
 
/* ---------- RTO estimator (RFC 6298) ---------- */
#define RTO_MIN 200.0
#define RTO_MAX 60000.0
#define RTO_INIT 1000.0
 
struct rto { int have_sample; double srtt, rttvar, rto; };
 
static double clampd(double v) {
    if (v < RTO_MIN) return RTO_MIN;
    if (v > RTO_MAX) return RTO_MAX;
    return v;
}
void rto_init(struct rto *r) { r->have_sample = 0; r->srtt = 0; r->rttvar = 0; r->rto = RTO_INIT; }
void rto_sample(struct rto *r, double rtt) {
    if (!r->have_sample) { r->srtt = rtt; r->rttvar = rtt / 2.0; r->have_sample = 1; }
    else {
        r->rttvar = 0.75 * r->rttvar + 0.25 * fabs(r->srtt - rtt);
        r->srtt = 0.875 * r->srtt + 0.125 * rtt;
    }
    r->rto = clampd(r->srtt + 4.0 * r->rttvar);
}
void rto_backoff(struct rto *r) { r->rto = clampd(r->rto * 2.0); }
 
/* ---------- Reassembler ---------- */
struct reasm {
    uint32_t rcv_nxt;
    unsigned char data[RBUF];
    unsigned char have[RBUF];
};
 
void reasm_init(struct reasm *r, uint32_t start) {
    r->rcv_nxt = start;
    memset(r->have, 0, RBUF);
}
 
int reasm_insert(struct reasm *r, uint32_t seq, const unsigned char *p, int len,
                 unsigned char *out) {
    int32_t diff = (int32_t)(seq - r->rcv_nxt);
    if (diff < 0) {
        int skip = -diff;
        if (skip >= len) return 0;
        p += skip; len -= skip; diff = 0;
    }
    if (diff >= RBUF) return 0;
    if (diff + len > RBUF) len = RBUF - diff;
    memcpy(r->data + diff, p, len);
    memset(r->have + diff, 1, len);
 
    int n = 0;
    while (n < RBUF && r->have[n]) n++;
    if (n == 0) return 0;
 
    memcpy(out, r->data, n);
    memmove(r->data, r->data + n, RBUF - n);
    memmove(r->have, r->have + n, RBUF - n);
    memset(r->have + (RBUF - n), 0, n);
    r->rcv_nxt += n;
    return n;
}
 
/* ---------- Connection ---------- */
struct seg {
    uint32_t seq;
    int len;
    unsigned char data[1100];
    double sent;      /* time of (first) send, ms */
    int retx;         /* 1 if retransmitted (Karn's rule: no RTT sample) */
};
 
struct conn {
    int state;
    unsigned char peer_ip[4];
    unsigned char local_ip[4];
    uint16_t peer_port;
    uint32_t snd_una;     /* oldest unacknowledged seq */
    uint32_t snd_nxt;     /* next seq to send */
    struct reasm r;
    struct rto rto;
    struct seg q[QMAX];   /* retransmit queue, q[0] is the oldest */
    int qn;
    double deadline;      /* retransmit timer expiry, ms */
    int dupacks;          /* consecutive duplicate ACKs */
};
 
static struct conn c;
static unsigned char out[RBUF];
 
const char *state_name(int s) {
    switch (s) {
        case LISTEN_S:    return "LISTEN";
        case SYN_RCVD:    return "SYN_RCVD";
        case ESTABLISHED: return "ESTABLISHED";
        case LAST_ACK:    return "LAST_ACK";
    }
    return "?";
}
 
/* ---------- TUN and packet helpers ---------- */
int tun_open(const char *name) {
    int fd = open("/dev/net/tun", O_RDWR);
    if (fd < 0) { perror("open"); return -1; }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) { perror("ioctl"); close(fd); return -1; }
    return fd;
}
 
uint16_t csum(const unsigned char *p, int len) {
    uint32_t sum = 0;
    while (len > 1) { sum += (p[0] << 8) | p[1]; p += 2; len -= 2; }
    if (len) sum += p[0] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)(~sum & 0xffff);
}
 
void put16(unsigned char *p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xff; }
void put32(unsigned char *p, uint32_t v) {
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}
 
void send_tcp(int fd, const unsigned char *src_ip, const unsigned char *dst_ip,
              uint16_t sport, uint16_t dport,
              uint32_t seq, uint32_t ack, uint8_t flags,
              const unsigned char *payload, int plen) {
    /* simulated loss of outgoing data segments */
    if (plen > 0) {
        data_count++;
        int drop = 0;
        if (drop_first) drop = (data_count == 1);
        else if (loss_pct > 0 && (rand() % 100) < loss_pct) drop = 1;
        if (drop) {
            printf("     (simulated DROP of seq=%u len=%d)\n", seq, plen);
            fflush(stdout);
            return;
        }
    }
 
    unsigned char pkt[1500];
    int tcp_len = 20 + plen;
    int total = 20 + tcp_len;
    memset(pkt, 0, 40);
 
    pkt[0] = 0x45;
    put16(pkt + 2, total);
    pkt[6] = 0x40;
    pkt[8] = 64;
    pkt[9] = 6;
    memcpy(pkt + 12, src_ip, 4);
    memcpy(pkt + 16, dst_ip, 4);
    put16(pkt + 10, csum(pkt, 20));
 
    unsigned char *t = pkt + 20;
    put16(t, sport);
    put16(t + 2, dport);
    put32(t + 4, seq);
    put32(t + 8, ack);
    t[12] = 5 << 4;
    t[13] = flags;
    put16(t + 14, 65535);
    if (plen > 0) memcpy(t + 20, payload, plen);
 
    unsigned char ph[12 + 1480];
    memcpy(ph, src_ip, 4);
    memcpy(ph + 4, dst_ip, 4);
    ph[8] = 0; ph[9] = 6;
    put16(ph + 10, tcp_len);
    memcpy(ph + 12, t, tcp_len);
    put16(t + 16, csum(ph, 12 + tcp_len));
 
    if (write(fd, pkt, total) < 0) perror("write");
}
 
/* Send new data: transmit it AND keep a copy in the retransmit queue */
void send_data(int fd, const unsigned char *p, int len) {
    uint32_t seq = c.snd_nxt;
    send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
             seq, c.r.rcv_nxt, 0x18, p, len);
    if (c.qn < QMAX) {
        struct seg *s = &c.q[c.qn++];
        s->seq = seq; s->len = len;
        memcpy(s->data, p, len);
        s->sent = now_ms();
        s->retx = 0;
        if (c.qn == 1) c.deadline = s->sent + c.rto.rto;
    }
    c.snd_nxt += len;
}
 
/* ---------- Main ---------- */
int main(int argc, char **argv) {
    if (argc > 1) {
        if (strcmp(argv[1], "first") == 0) drop_first = 1;
        else loss_pct = atoi(argv[1]);
    }
    srand((unsigned)time(NULL));
    if (drop_first) printf("simulated loss: first data segment only\n");
    else printf("simulated data loss: %d%%\n", loss_pct);
    fflush(stdout);
 
    int fd = tun_open("tun0");
    if (fd < 0) return 1;
 
    memset(&c, 0, sizeof(c));
    c.state = LISTEN_S;
    rto_init(&c.rto);
 
    unsigned char buf[2048];
    while (1) {
        /* ---- retransmit timer ---- */
        if (c.qn > 0 && c.state == ESTABLISHED && now_ms() >= c.deadline) {
            struct seg *s = &c.q[0];
            s->retx = 1;
            c.dupacks = 0;
            rto_backoff(&c.rto);
            printf("TIMEOUT -> retransmit seq=%u len=%d, new rto=%.0f ms\n",
                   s->seq, s->len, c.rto.rto);
            send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                     s->seq, c.r.rcv_nxt, 0x18, s->data, s->len);
            c.deadline = now_ms() + c.rto.rto;
            fflush(stdout);
        }
 
        /* ---- wait for a packet, but not past the timer ---- */
        int timeout = -1;
        if (c.qn > 0 && c.state == ESTABLISHED) {
            double d = c.deadline - now_ms();
            timeout = d < 0 ? 0 : (int)d + 1;
        }
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, timeout);
        if (pr < 0) { perror("poll"); break; }
        if (pr == 0) continue;
 
        int n = read(fd, buf, sizeof(buf));
        if (n < 0) { perror("read"); break; }
        if ((buf[0] >> 4) != 4 || buf[9] != 6) continue;
 
        int ihl = (buf[0] & 0x0f) * 4;
        int tot = (buf[2] << 8) | buf[3];
        unsigned char *tcp = buf + ihl;
        unsigned char *ip_src = buf + 12;
        unsigned char *ip_dst = buf + 16;
 
        uint16_t sport, dport;
        uint32_t seq, ack;
        memcpy(&sport, tcp, 2);      sport = ntohs(sport);
        memcpy(&dport, tcp + 2, 2);  dport = ntohs(dport);
        memcpy(&seq, tcp + 4, 4);    seq = ntohl(seq);
        memcpy(&ack, tcp + 8, 4);    ack = ntohl(ack);
        int doff = (tcp[12] >> 4) * 4;
        uint8_t flags = tcp[13];
        int plen = tot - ihl - doff;
        unsigned char *payload = tcp + doff;
 
        if (dport != 8080) continue;
 
        printf("IN  seq=%u ack=%u len=%d flags=0x%02x%s%s%s%s  [%s]\n",
               seq, ack, plen, flags,
               (flags & 0x02) ? " SYN" : "",
               (flags & 0x10) ? " ACK" : "",
               (flags & 0x01) ? " FIN" : "",
               (flags & 0x04) ? " RST" : "",
               state_name(c.state));
        fflush(stdout);
 
        /* ---- LISTEN ---- */
        if (c.state == LISTEN_S) {
            if ((flags & 0x12) == 0x02) {
                memcpy(c.peer_ip, ip_src, 4);
                memcpy(c.local_ip, ip_dst, 4);
                c.peer_port = sport;
                reasm_init(&c.r, seq + 1);
                rto_init(&c.rto);
                c.qn = 0;
                c.dupacks = 0;
                c.snd_nxt = 1000;
                send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                         c.snd_nxt, c.r.rcv_nxt, 0x12, NULL, 0);
                c.snd_nxt++;
                c.snd_una = c.snd_nxt;
                c.state = SYN_RCVD;
                printf("OUT SYN-ACK  -> state=SYN_RCVD\n");
                fflush(stdout);
            }
            continue;
        }
 
        if (memcmp(ip_src, c.peer_ip, 4) != 0 || sport != c.peer_port) continue;
 
        /* ---- RST ---- */
        if (flags & 0x04) {
            printf("     RST received -> back to LISTEN\n");
            c.state = LISTEN_S;
            c.qn = 0;
            fflush(stdout);
            continue;
        }
 
        /* ---- LAST_ACK ---- */
        if (c.state == LAST_ACK) {
            if (flags & 0x01) {
                send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                         c.snd_nxt - 1, c.r.rcv_nxt, 0x11, NULL, 0);
            } else if ((flags & 0x10) && ack == c.snd_nxt) {
                printf("     final ACK -> connection CLOSED, back to LISTEN\n");
                c.state = LISTEN_S;
                c.qn = 0;
            }
            fflush(stdout);
            continue;
        }
 
        /* ---- SYN_RCVD ---- */
        if (c.state == SYN_RCVD) {
            if ((flags & 0x02) && !(flags & 0x10)) {
                send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                         c.snd_nxt - 1, c.r.rcv_nxt, 0x12, NULL, 0);
                continue;
            }
            if ((flags & 0x10) && ack == c.snd_nxt) {
                c.state = ESTABLISHED;
                c.snd_una = c.snd_nxt;
                printf("     -> state=ESTABLISHED\n");
                fflush(stdout);
            }
        }
 
        /* ---- ESTABLISHED: process ACK ---- */
        if (c.state == ESTABLISHED && (flags & 0x10)) {
            int32_t adv = (int32_t)(ack - c.snd_una);
            if (adv > 0 && (int32_t)(c.snd_nxt - ack) >= 0) {
                /* new data acknowledged: free queue, take RTT samples */
                c.snd_una = ack;
                c.dupacks = 0;
                double now = now_ms();
                while (c.qn > 0 &&
                       (int32_t)(c.q[0].seq + (uint32_t)c.q[0].len - ack) <= 0) {
                    if (!c.q[0].retx) {
                        rto_sample(&c.rto, now - c.q[0].sent);
                        printf("     ACK for seq=%u: RTT=%.2f ms  srtt=%.2f  rto=%.0f ms\n",
                               c.q[0].seq, now - c.q[0].sent, c.rto.srtt, c.rto.rto);
                    } else {
                        printf("     ACK for seq=%u (was retransmitted, no RTT sample)\n",
                               c.q[0].seq);
                    }
                    memmove(&c.q[0], &c.q[1], (c.qn - 1) * sizeof(struct seg));
                    c.qn--;
                }
                if (c.qn > 0) c.deadline = now + c.rto.rto;
                fflush(stdout);
            } else if (adv == 0 && plen == 0 && !(flags & 0x03) && c.qn > 0) {
                /* duplicate ACK: same ack as before, no data, outstanding data exists */
                c.dupacks++;
                printf("     dup ACK #%d (ack=%u)\n", c.dupacks, ack);
                if (c.dupacks == 3) {
                    struct seg *s = &c.q[0];
                    s->retx = 1;
                    printf("FAST RETRANSMIT seq=%u len=%d (3 dup ACKs, no timeout)\n",
                           s->seq, s->len);
                    send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                             s->seq, c.r.rcv_nxt, 0x18, s->data, s->len);
                    c.deadline = now_ms() + c.rto.rto;
                }
                fflush(stdout);
            }
        }
 
        /* ---- ESTABLISHED: reassemble data and echo ---- */
        if (c.state == ESTABLISHED && plen > 0) {
            uint32_t expected = c.r.rcv_nxt;
            int got = reasm_insert(&c.r, seq, payload, plen, out);
            if (got > 0) {
                printf("DELIVERED %d bytes: %.*s", got, got > 60 ? 60 : got, out);
                if (out[got - 1] != '\n') printf("\n");
 
                unsigned char reply[1100];
                int copy = got > 1000 ? 1000 : got;
                int rlen = snprintf((char *)reply, sizeof(reply), "echo: ");
                memcpy(reply + rlen, out, copy);
                rlen += copy;
 
                printf("OUT DATA seq=%u len=%d\n", c.snd_nxt, rlen);
                send_data(fd, reply, rlen);
            } else {
                printf("BUFFERED/DUP seq=%u (expected %u) -> dup ACK %u\n",
                       seq, expected, c.r.rcv_nxt);
                send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                         c.snd_nxt, c.r.rcv_nxt, 0x10, NULL, 0);
            }
            fflush(stdout);
        }
 
        /* ---- ESTABLISHED: peer closes (FIN) ---- */
        if (c.state == ESTABLISHED && (flags & 0x01)) {
            uint32_t fin_seq = seq + (plen > 0 ? plen : 0);
            if (fin_seq == c.r.rcv_nxt) {
                c.r.rcv_nxt += 1;
                printf("     FIN received -> ACK it, send our FIN -> LAST_ACK\n");
                send_tcp(fd, c.local_ip, c.peer_ip, 8080, c.peer_port,
                         c.snd_nxt, c.r.rcv_nxt, 0x11, NULL, 0);
                c.snd_nxt += 1;
                c.state = LAST_ACK;
                fflush(stdout);
            }
        }
    }
    return 0;
}
