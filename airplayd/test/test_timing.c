/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Timing client: a simulated phone clock with a known offset and known path delays, then a fake NTP server on a loopback UDP
 * socket answering with a fixed offset from our monotonic clock. */
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

#include "ap_net.h"
#include "tcheck.h"
#include "timing.h"

static uint64_t be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}
static void put64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

/* phone answer to req: its clock = local + off_ns (may be negative), arrival after d1, departure after d1 + proc */
static void phone_answer(const uint8_t *req, uint8_t *resp, uint64_t t_send, int64_t off_ns, uint64_t d1, uint64_t proc)
{
    memset(resp, 0, 32);
    resp[0] = 0x80;
    resp[1] = 0xd3;
    resp[3] = 7;
    memcpy(resp + 8, req + 24, 8);
    put64(resp + 16, timing_ns_to_q32((uint64_t)((int64_t)(t_send + d1) + off_ns)));
    put64(resp + 24, timing_ns_to_q32((uint64_t)((int64_t)(t_send + d1 + proc) + off_ns)));
}

static int64_t iabs64(int64_t v) { return v < 0 ? -v : v; }

static void simulated(int64_t off_ns, const char *what)
{
    timing_client t;
    uint8_t req[32], resp[32], reply[32];
    uint64_t now = 5000000000ull, q;
    int64_t est = 0;
    int i;
    timing_init(&t, 8, 250, 3000);
    CHECK(timing_offset_ns(&t, now, &est) == -1 && timing_remote_q32(&t, now, &q) == -1, "%s: no offset before a response", what);
    for (i = 0; i < 12; i++) {
        /* delays 2..9 ms out, 3 ms back on most samples; sample 3 is slow and asymmetric (an outlier the filter must not pick) */
        uint64_t d1 = i == 3 ? 80000000ull : 3000000ull, d2 = i == 3 ? 5000000ull : 3000000ull, proc = 200000ull;
        CHECK(timing_due(&t, now), "%s: request %d due", what, i);
        timing_request(&t, now, req);
        CHECK(req[0] == 0x80 && req[1] == 0xd2 && req[3] == 7 && be64(req + 24) == timing_ns_to_q32(now), "%s: request %d layout", what, i);
        phone_answer(req, resp, now, off_ns, d1, proc);
        CHECK(timing_on_packet(&t, resp, 32, now + d1 + proc + d2, reply) == 0, "%s: response %d accepted", what, i);
        if (i == 3)
            CHECK(t.rtt_us[3] >= 84990 && t.rtt_us[3] <= 85010, "%s: the slow response's raw delay 85 ms (%u us)", what, t.rtt_us[3]);
        now = t.next_due_ns;
    }
    CHECK(t.synced && timing_offset_ns(&t, now, &est) == 0, "%s: synced", what);
    CHECK(iabs64(est - off_ns) < 20000, "%s: offset %lld ns, expected %lld (error %lld ns)", what, (long long)est, (long long)off_ns,
          (long long)(est - off_ns));
    CHECK(timing_remote_q32(&t, now, &q) == 0 &&
              iabs64((int64_t)(timing_q32_to_ns(q) - (uint64_t)((int64_t)now + off_ns))) < 20000,
          "%s: remote clock at now", what);
    CHECK(t.sync_delay > 0.0059 && t.sync_delay < 0.0061, "%s: best delay 6 ms (%.6f)", what, t.sync_delay);
    CHECK(t.rtt_count == 12 && t.rtt_us[11 % TIMING_SLOTS] >= 5990 && t.rtt_us[11 % TIMING_SLOTS] <= 6010 &&
              t.rtt_us[10 % TIMING_SLOTS] >= 5990 && t.rtt_us[10 % TIMING_SLOTS] <= 6010,
          "%s: raw delay of every response for the statistics (%u responses, last %u us)", what, t.rtt_count, t.rtt_us[11 % TIMING_SLOTS]);
    CHECK(t.burst_left == 0 && t.next_due_ns > now - 3000000000ull, "%s: burst over, 3 s interval", what);
}

static void protocol(void)
{
    timing_client t;
    uint8_t req[32], resp[32], reply[32], preq[32];
    uint64_t now = 1000000000ull;
    timing_init(&t, 2, 100, 1000);
    timing_request(&t, now, req);
    CHECK(t.next_due_ns == now + 100000000ull, "burst gap");
    phone_answer(req, resp, now, 1000000000, 1000, 10);
    resp[8] ^= 1;
    CHECK(timing_on_packet(&t, resp, 32, now + 3000, reply) == -1 && t.bogus == 1, "unknown t1 refused");
    resp[8] ^= 1;
    CHECK(timing_on_packet(&t, resp, 31, now + 3000, reply) == -1, "short packet refused");
    CHECK(timing_on_packet(&t, resp, 32, now + 3000, reply) == 0, "matching response");
    CHECK(timing_on_packet(&t, resp, 32, now + 3000, reply) == -1 && t.bogus == 2, "the same t1 is used once");
    timing_request(&t, now + 100000000ull, req);
    CHECK(t.next_due_ns == now + 100000000ull + 1000000000ull, "interval after the burst");
    phone_answer(req, resp, now + 100000000ull, 1000000000, 1000, 10);
    memcpy(resp + 24, resp + 24, 8);
    {   /* duplicate t3: craft a second response with the first t3 */
        uint8_t dup[32];
        timing_request(&t, now + 200000000ull, req);
        phone_answer(req, dup, now + 200000000ull, 1000000000, 1000, 10);
        CHECK(timing_on_packet(&t, resp, 32, now + 100003000ull, reply) == 0, "second response");
        memcpy(dup + 24, resp + 24, 8);
        CHECK(timing_on_packet(&t, dup, 32, now + 200003000ull, reply) == -1 && t.duplicate == 1, "duplicate t3 refused");
    }
    memset(preq, 0, sizeof preq);
    preq[0] = 0x80;
    preq[1] = 0xd2;
    preq[3] = 7;
    put64(preq + 24, 0x1122334455667788ull);
    CHECK(timing_on_packet(&t, preq, 32, 7000000000ull, reply) == 1 && reply[1] == 0xd3 && be64(reply + 8) == 0x1122334455667788ull &&
              be64(reply + 16) == timing_ns_to_q32(7000000000ull),
          "a request of the phone is answered");
    preq[1] = 0x55;
    CHECK(timing_on_packet(&t, preq, 32, 7000000000ull, reply) == -1, "unknown packet type");
}

static void udp_fake_server(void)
{
    uint16_t cport = 0, sport = 0;
    int cfd = net_udp_bind("127.0.0.1", 0, &cport), sfd = net_udp_bind("127.0.0.1", 0, &sport);
    timing_client t;
    const int64_t off = 777250000000ll; /* the fake phone runs 777.25 s ahead */
    uint64_t start = ap_now_ns();
    int64_t est = 0;
    CHECK(cfd >= 0 && sfd >= 0, "loopback sockets");
    timing_init(&t, 8, 20, 1000);
    t.next_due_ns = start;
    while (ap_now_ns() - start < 600000000ull && t.received < 8) {
        struct pollfd p[2] = {{cfd, POLLIN, 0}, {sfd, POLLIN, 0}};
        uint8_t buf[64], reply[32];
        if (timing_due(&t, ap_now_ns())) {
            uint8_t req[32];
            timing_request(&t, ap_now_ns(), req);
            net_sendto(cfd, req, 32, 0x7f000001u, sport);
        }
        if (poll(p, 2, 5) <= 0)
            continue;
        if (p[1].revents & POLLIN) { /* the fake phone */
            struct sockaddr_in sa;
            socklen_t sl = sizeof sa;
            ssize_t n = recvfrom(sfd, buf, sizeof buf, 0, (struct sockaddr *)&sa, &sl);
            if (n == 32 && buf[1] == 0xd2) {
                uint8_t r[32];
                memset(r, 0, 32);
                r[0] = 0x80;
                r[1] = 0xd3;
                r[3] = 7;
                memcpy(r + 8, buf + 24, 8);
                put64(r + 16, timing_ns_to_q32((uint64_t)((int64_t)ap_now_ns() + off)));
                put64(r + 24, timing_ns_to_q32((uint64_t)((int64_t)ap_now_ns() + off)));
                sendto(sfd, r, 32, 0, (struct sockaddr *)&sa, sl);
            }
        }
        if (p[0].revents & POLLIN) {
            ssize_t n = recv(cfd, buf, sizeof buf, 0);
            if (n > 0)
                timing_on_packet(&t, buf, (size_t)n, ap_now_ns(), reply);
        }
    }
    CHECK(t.received >= 8 && t.synced, "fake NTP server: %u responses, synced %d", t.received, t.synced);
    /* V5-8: sent - sent_at_rx = requests unanswered in a row (the phone-gone rule); 0 right after a response, grows with silence */
    CHECK(t.sent - t.sent_at_rx <= 1, "unanswered in a row after the exchange: %u", t.sent - t.sent_at_rx);
    {
        uint8_t q[TIMING_PKT];
        unsigned base = t.sent - t.sent_at_rx;
        timing_request(&t, ap_now_ns(), q);
        timing_request(&t, ap_now_ns(), q);
        CHECK(t.sent - t.sent_at_rx == base + 2, "two silent requests: %u unanswered in a row", t.sent - t.sent_at_rx);
    }
    CHECK(timing_offset_ns(&t, ap_now_ns(), &est) == 0 && iabs64(est - off) < 2000000, "fake NTP server: offset %lld ns (error %lld ns)",
          (long long)est, (long long)(est - off));
    close(cfd);
    close(sfd);
}

int main(void)
{
    simulated(1234567000000ll, "phone ahead by 1234.567 s");
    simulated(-4999000000ll, "phone behind by 4.999 s");
    simulated(3913056000000000000ll, "phone clock in the NTP era");
    protocol();
    udp_fake_server();
    T_DONE("test_timing");
}
