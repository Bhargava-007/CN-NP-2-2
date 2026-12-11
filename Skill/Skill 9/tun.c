#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/if_tun.h>
#include <arpa/inet.h>
 
#define RBUF 65536
 
enum { LISTEN_S = 0, SYN_RCVD, ESTABLISHED, LAST_ACK };
 
/* ---------- Reassembler ---------- */
struct reasm {
    uint32_t rcv_nxt;               /* next in-order byte expected */
    unsigned char data[RBUF];       /* data[i] = byte at rcv_nxt + i */
    unsigned char have[RBUF];       /* have[i] = 1 if data[i] is filled */
};
 
void reasm_init(struct reasm *r, uint32_t start) {
    r->rcv_nxt = start;
    memset(r->have, 0, RBUF);
}
 
/* Insert a segment; returns number of in-order bytes delivered into out */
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
 
static struct reasm test_r;
static unsigned char test_out[RBUF];
 
void selftest(void) {
    int n;
    reasm_init(&test_r, 1000);
 
    n = reasm_insert(&test_r, 1005, (unsigned char *)"WORLD", 5, test_out);
    printf("insert seq=1005 WORLD  -> delivered %d (expect 0)\n", n);
 
    n = reasm_insert(&test_r, 1010, (unsigned char *)"!!!", 3, test_out);
    printf("insert seq=1010 !!!    -> delivered %d (expect 0)\n", n);
 
    n = reasm_insert(&test_r, 1000, (unsigned char *)"HELLO", 5, test_out);
    printf("insert seq=1000 HELLO  -> delivered %d: %.*s (expect 13: HELLOWORLD!!!)\n",
           n, n, test_out);
    printf("rcv_nxt=%u (expect 1013)\n", test_r.rcv_nxt);
 
    n = reasm_insert(&test_r, 1000, (unsigned char *)"HELLO", 5, test_out);
    printf("insert seq=1000 HELLO again (duplicate) -> delivered %d (expect 0)\n", n);
 
    n = reasm_insert(&test_r, 1011, (unsigned char *)"abcd", 4, test_out);
    printf("insert seq=1011 abcd (overlap) -> delivered %d: %.*s (expect 2: cd)\n",
           n, n, test_out);
    printf("rcv_nxt=%u (expect 1015)\n", test_r.rcv_nxt);
}
 
/* ---------- Connection ---------- */
struct conn {
    int state;
    unsigned char peer_ip[4];
    uint16_t peer_port;
    uint32_t snd_nxt;      /* next seq we will send */
    struct reasm r;        /* receive side */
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
 
/* ---------- Main ---------- */
int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "selftest") == 0) {
        selftest();
        return 0;
    }
 
    int fd = tun_open("tun0");
    if (fd < 0) return 1;
 
    memset(&c, 0, sizeof(c));
    c.state = LISTEN_S;
 
    unsigned char buf[2048];
    while (1) {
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
                c.peer_port = sport;
                reasm_init(&c.r, seq + 1);
                c.snd_nxt = 1000;
                send_tcp(fd, ip_dst, ip_src, dport, sport,
                         c.snd_nxt, c.r.rcv_nxt, 0x12, NULL, 0);
                c.snd_nxt++;
                c.state = SYN_RCVD;
                printf("OUT SYN-ACK  -> state=SYN_RCVD\n");
                fflush(stdout);
            }
            continue;
        }
 
        if (memcmp(ip_src, c.peer_ip, 4) != 0 || sport != c.peer_port) continue;
 
        /* ---- RST: abort connection ---- */
        if (flags & 0x04) {
            printf("     RST received -> back to LISTEN\n");
            c.state = LISTEN_S;
            fflush(stdout);
            continue;
        }
 
        /* ---- LAST_ACK: wait for ACK of our FIN ---- */
        if (c.state == LAST_ACK) {
            if (flags & 0x01) {
                send_tcp(fd, ip_dst, ip_src, dport, sport,
                         c.snd_nxt - 1, c.r.rcv_nxt, 0x11, NULL, 0);
            } else if ((flags & 0x10) && ack == c.snd_nxt) {
                printf("     final ACK -> connection CLOSED, back to LISTEN\n");
                c.state = LISTEN_S;
            }
            fflush(stdout);
            continue;
        }
 
        /* ---- SYN_RCVD: wait for the final ACK ---- */
        if (c.state == SYN_RCVD) {
            if ((flags & 0x02) && !(flags & 0x10)) {
                send_tcp(fd, ip_dst, ip_src, dport, sport,
                         c.snd_nxt - 1, c.r.rcv_nxt, 0x12, NULL, 0);
                continue;
            }
            if ((flags & 0x10) && ack == c.snd_nxt) {
                c.state = ESTABLISHED;
                printf("     -> state=ESTABLISHED\n");
                fflush(stdout);
            }
        }
 
        /* ---- ESTABLISHED: reassemble incoming data and echo ---- */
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
 
                send_tcp(fd, ip_dst, ip_src, dport, sport,
                         c.snd_nxt, c.r.rcv_nxt, 0x18, reply, rlen);
                printf("OUT DATA seq=%u len=%d ack=%u\n", c.snd_nxt, rlen, c.r.rcv_nxt);
                c.snd_nxt += rlen;
            } else {
                printf("BUFFERED/DUP seq=%u (expected %u) -> dup ACK %u\n",
                       seq, expected, c.r.rcv_nxt);
                send_tcp(fd, ip_dst, ip_src, dport, sport,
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
                send_tcp(fd, ip_dst, ip_src, dport, sport,
                         c.snd_nxt, c.r.rcv_nxt, 0x11, NULL, 0);
                c.snd_nxt += 1;
                c.state = LAST_ACK;
                fflush(stdout);
            }
        }
    }
    return 0;
}
