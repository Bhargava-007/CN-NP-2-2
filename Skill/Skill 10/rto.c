#include <stdio.h>
#include <math.h>
 
#define RTO_MIN 200.0     /* ms */
#define RTO_MAX 60000.0   /* ms */
#define RTO_INIT 1000.0   /* ms, before any sample */
 
struct rto {
    int have_sample;
    double srtt;      /* smoothed RTT, ms */
    double rttvar;    /* RTT variation, ms */
    double rto;       /* current timeout, ms */
};
 
static double clamp(double v) {
    if (v < RTO_MIN) return RTO_MIN;
    if (v > RTO_MAX) return RTO_MAX;
    return v;
}
 
void rto_init(struct rto *r) {
    r->have_sample = 0;
    r->srtt = 0;
    r->rttvar = 0;
    r->rto = RTO_INIT;
}
 
/* Call when an ACK arrives for a segment that was NOT retransmitted (Karn's rule) */
void rto_sample(struct rto *r, double rtt_ms) {
    if (!r->have_sample) {
        r->srtt = rtt_ms;
        r->rttvar = rtt_ms / 2.0;
        r->have_sample = 1;
    } else {
        r->rttvar = 0.75 * r->rttvar + 0.25 * fabs(r->srtt - rtt_ms);
        r->srtt   = 0.875 * r->srtt + 0.125 * rtt_ms;
    }
    r->rto = clamp(r->srtt + 4.0 * r->rttvar);
}
 
/* Call when the retransmit timer fires */
void rto_backoff(struct rto *r) {
    r->rto = clamp(r->rto * 2.0);
}
 
#ifdef RTO_TEST
int main(void) {
    struct rto r;
    rto_init(&r);
    printf("init            rto=%.3f (expect 1000.000)\n", r.rto);
 
    rto_sample(&r, 100);
    printf("sample 100      srtt=%.3f rttvar=%.3f rto=%.3f (expect 100.000 50.000 300.000)\n",
           r.srtt, r.rttvar, r.rto);
 
    rto_sample(&r, 140);
    printf("sample 140      srtt=%.3f rttvar=%.3f rto=%.3f (expect 105.000 47.500 295.000)\n",
           r.srtt, r.rttvar, r.rto);
 
    rto_sample(&r, 60);
    printf("sample 60       srtt=%.3f rttvar=%.3f rto=%.3f (expect 99.375 46.875 286.875)\n",
           r.srtt, r.rttvar, r.rto);
 
    rto_backoff(&r);
    printf("timeout 1       rto=%.3f (expect 573.750)\n", r.rto);
    rto_backoff(&r);
    printf("timeout 2       rto=%.3f (expect 1147.500)\n", r.rto);
 
    struct rto q;
    rto_init(&q);
    rto_sample(&q, 1);
    printf("tiny rtt (1ms)  rto=%.3f (expect 200.000, min clamp)\n", q.rto);
 
    for (int i = 0; i < 20; i++) rto_backoff(&q);
    printf("many timeouts   rto=%.3f (expect 60000.000, max clamp)\n", q.rto);
    return 0;
}
#endif
