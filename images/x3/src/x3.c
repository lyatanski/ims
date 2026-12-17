// SPDX-License-Identifier: (BSD-2-Clause OR GPL-2.0)
/* LI_X3: the xCC of the CC-POI (TS 33.128 7.12.6) in X3 PDUs (ETSI TS 103
 * 221-2 V1.10.1) to the Destinations of each Task.
 *
 * A PDU carries the intercepted IP packet whole (Payload Format 5 or 6,
 * 7.12.6.3), its Payload Direction from the Task's TriggerScope and
 * PayloadDirectionAssignment (table 7.12.6.4-1), the XID the CC-TF gave as
 * the ProductID, and its Correlation ID; then the Sequence Number, the
 * Timestamp of the capture, and the SDP Session Description of its direction
 * (7.12.6.5) in the first PDU of that direction and again after the SDP
 * changes.
 *
 * TCP, with the Keepalives of 6.2.4 both ways, or UDP, a datagram per PDU.
 * A Destination is connected to while it has PDUs to send, and its PDUs wait
 * in a queue of QUEUE_MAX octets while it is down or slow; beyond that they
 * are dropped and counted. Nothing waits on a Destination.
 *
 * Not done: the TLS profile of 6.2, and reporting a Destination's faults
 * over X1 (the CC-TF is told nothing).
 */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "agent.h"

#define X3_VERSION   6 /* 5.2.1: major 0, minor 6 */
#define PDU_X3       2
#define PDU_KA       3
#define PDU_KA_ACK   4
#define HDR_LEN      40
#define ATTR_SEQ     8
#define ATTR_TS      9
#define ATTR_SDP     22
#define FMT_IPV4     5
#define FMT_IPV6     6
#define QUEUE_MAX    (4u << 20)
#define TIME_P1      60  /* 6.2.4: a Keepalive at least this often */
#define TIME_P2      180 /* and its Acknowledgement within this */
#define RETRY        1   /* seconds between connection attempts */
#define PDU_MAX      (HDR_LEN + 8 + 12 + 4 + 65535 + X3_SNAPLEN)

static int64_t boot_to_real_ns;

/* CLOCK_BOOTTIME (what the capture is stamped with) to the wall clock: kept
 * up to date, as the wall clock may be stepped */
void x3_clock_sync(void)
{
    struct timespec r, b;
    clock_gettime(CLOCK_REALTIME, &r);
    clock_gettime(CLOCK_BOOTTIME, &b);
    boot_to_real_ns = ((int64_t)r.tv_sec - b.tv_sec) * 1000000000LL + (r.tv_nsec - b.tv_nsec);
}

static uint8_t* put16(uint8_t* p, uint16_t v)
{
    p[0] = v >> 8;
    p[1] = v;
    return p + 2;
}

static uint8_t* put32(uint8_t* p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
    return p + 4;
}

static uint8_t* put64(uint8_t* p, uint64_t v)
{
    p = put32(p, v >> 32);
    return put32(p, (uint32_t)v);
}

static uint32_t get32(const uint8_t* p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint8_t* hdr(uint8_t* p, uint16_t type, uint32_t hlen, uint32_t plen, uint16_t fmt,
                    uint16_t dir, const uint8_t* xid, uint64_t corr)
{
    p = put16(p, X3_VERSION);
    p = put16(p, type);
    p = put32(p, hlen);
    p = put32(p, plen);
    p = put16(p, fmt);
    p = put16(p, dir);
    if (xid)
        memcpy(p, xid, 16);
    else
        memset(p, 0, 16);
    p += 16;
    return put64(p, corr);
}

/* Octets of the PDU that starts at p, or 0 when fewer than a header are
 * there */
static size_t pdu_len(const uint8_t* p, size_t avail)
{
    if (avail < 12)
        return 0;
    return (size_t)get32(p + 4) + get32(p + 8);
}

int x3_dest_fd_events(const struct dest* d)
{
    switch (d->state) {
    case DEST_CONNECTING:
        return EPOLLOUT;
    case DEST_UP:
        return d->proto == IPPROTO_TCP
                   ? EPOLLIN | (d->qlen > d->qoff ? EPOLLOUT : 0)
                   : 0;
    default:
        return 0;
    }
}

void x3_rearm(struct dest* d)
{
    if (d->fd >= 0 && d->proto == IPPROTO_TCP)
        loop_mod(d->fd, (uint32_t)x3_dest_fd_events(d), LOOP_DEST, d);
}

/* The connection gone. A PDU it was half way through is dropped, as the
 * next connection starts on a PDU boundary; the rest stay queued */
void x3_dest_close(struct dest* d)
{
    if (d->fd >= 0) {
        if (d->proto == IPPROTO_TCP)
            loop_del(d->fd);
        close(d->fd);
        d->fd = -1;
    }
    if (d->proto == IPPROTO_TCP && d->qoff > 0) {
        /* The PDU qoff is in: walk from the front, which is always a
         * boundary (the queue is compacted on them) */
        size_t at = 0;
        while (at < d->qoff) {
            size_t n = pdu_len(d->q + at, d->qlen - at);
            if (n == 0 || at + n > d->qlen)
                break;
            if (at + n > d->qoff) {
                d->dropped++;
                at += n;
                break;
            }
            at += n;
        }
        memmove(d->q, d->q + at, d->qlen - at);
        d->qlen -= at;
        d->qoff = 0;
    }
    d->rlen  = 0;
    d->state = d->used && d->qlen > 0 ? DEST_WAIT : DEST_IDLE;
    d->retry = time(NULL) + RETRY;
}

static void dest_connect(struct dest* d)
{
    int type = d->proto == IPPROTO_TCP ? SOCK_STREAM : SOCK_DGRAM;
    d->fd    = socket(d->sa.ss_family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (d->fd < 0) {
        fprintf(stderr, "x3: destination %s: socket: %s\n", d->did, strerror(errno));
        d->state = DEST_WAIT;
        d->retry = time(NULL) + RETRY;
        return;
    }
    if (connect(d->fd, (struct sockaddr*)&d->sa, d->salen) < 0 && errno != EINPROGRESS) {
        if (verbose)
            fprintf(stderr, "x3: destination %s: connect: %s\n", d->did, strerror(errno));
        close(d->fd);
        d->fd    = -1;
        d->state = DEST_WAIT;
        d->retry = time(NULL) + RETRY;
        return;
    }
    if (d->proto == IPPROTO_UDP) {
        d->state = DEST_UP;
        return;
    }
    d->state = DEST_CONNECTING;
    loop_add(d->fd, EPOLLOUT, LOOP_DEST, d);
}

static void dest_flush(struct dest* d)
{
    while (d->qoff < d->qlen) {
        ssize_t n = send(d->fd, d->q + d->qoff, d->qlen - d->qoff, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR)
                break;
            fprintf(stderr, "x3: destination %s: %s\n", d->did, strerror(errno));
            x3_dest_close(d);
            return;
        }
        d->qoff += (size_t)n;
    }
    /* Back to the front once everything is out, or once the sent part has
     * grown past half the buffer: always on a PDU boundary */
    if (d->qoff == d->qlen) {
        d->qoff = d->qlen = 0;
    } else if (d->qoff > d->qcap / 2) {
        size_t at = 0;
        for (;;) {
            size_t n = pdu_len(d->q + at, d->qlen - at);
            if (n == 0 || at + n > d->qoff)
                break;
            at += n;
        }
        memmove(d->q, d->q + at, d->qlen - at);
        d->qlen -= at;
        d->qoff -= at;
    }
    x3_rearm(d);
}

/* One PDU to Destination d: sent now if it can be, queued otherwise */
static void dest_send(struct dest* d, const uint8_t* pdu, size_t len)
{
    if (d->proto == IPPROTO_UDP) {
        if (d->fd < 0)
            dest_connect(d);
        if (d->fd < 0 || send(d->fd, pdu, len, 0) < 0) {
            d->dropped++;
            return;
        }
        d->sent++;
        return;
    }
    if (d->qlen + len > QUEUE_MAX) {
        d->dropped++;
        return;
    }
    if (d->qlen + len > d->qcap) {
        size_t   cap = d->qcap ? d->qcap : 65536;
        while (cap < d->qlen + len)
            cap *= 2;
        uint8_t* q = realloc(d->q, cap);
        if (!q) {
            d->dropped++;
            return;
        }
        d->q    = q;
        d->qcap = cap;
    }
    memcpy(d->q + d->qlen, pdu, len);
    d->qlen += len;
    d->sent++;
    if (d->state == DEST_IDLE || (d->state == DEST_WAIT && time(NULL) >= d->retry))
        dest_connect(d);
    else if (d->state == DEST_UP && d->qlen - len == d->qoff)
        dest_flush(d);
}

static void send_keepalive(struct dest* d, uint16_t type, uint32_t seq)
{
    uint8_t  pdu[HDR_LEN + 8];
    uint8_t* p = hdr(pdu, type, sizeof(pdu), 0, 0, 0, NULL, 0);
    p          = put16(p, ATTR_SEQ);
    p          = put16(p, 4);
    put32(p, seq);
    dest_send(d, pdu, sizeof(pdu));
}

/* The Sequence Number of a Keepalive (Ack) at p, of n octets: the first
 * conditional attribute that is one */
static int pdu_seq(const uint8_t* p, size_t n, uint32_t* seq)
{
    size_t hlen = get32(p + 4);
    if (hlen > n)
        return -1;
    for (size_t at = HDR_LEN; at + 4 <= hlen;) {
        unsigned type = (unsigned)p[at] << 8 | p[at + 1];
        unsigned alen = (unsigned)p[at + 2] << 8 | p[at + 3];
        if (at + 4 + alen > hlen)
            return -1;
        if (type == ATTR_SEQ && alen == 4) {
            *seq = get32(p + at + 4);
            return 0;
        }
        at += 4 + alen;
    }
    return -1;
}

static void dest_read(struct dest* d)
{
    for (;;) {
        ssize_t n = recv(d->fd, d->rbuf + d->rlen, sizeof(d->rbuf) - d->rlen, 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            fprintf(stderr, "x3: destination %s closed the connection\n", d->did);
            x3_dest_close(d);
            return;
        }
        if (n < 0)
            return;
        d->rlen += (size_t)n;
        size_t at = 0;
        for (;;) {
            size_t len = pdu_len(d->rbuf + at, d->rlen - at);
            if (len == 0 || at + len > d->rlen)
                break;
            uint16_t type = (uint16_t)(d->rbuf[at + 2] << 8 | d->rbuf[at + 3]);
            uint32_t seq;
            if (type == PDU_KA && pdu_seq(d->rbuf + at, len, &seq) == 0)
                send_keepalive(d, PDU_KA_ACK, seq);
            else if (type == PDU_KA_ACK)
                d->ka_acked = time(NULL);
            at += len;
        }
        if (at == 0 && d->rlen == sizeof(d->rbuf)) {
            /* An MDF3 has no business sending more than Keepalives */
            fprintf(stderr, "x3: destination %s sent a PDU too long for a Keepalive\n", d->did);
            x3_dest_close(d);
            return;
        }
        memmove(d->rbuf, d->rbuf + at, d->rlen - at);
        d->rlen -= at;
    }
}

void x3_dest_event(struct dest* d, uint32_t events)
{
    if (d->state == DEST_CONNECTING) {
        int       err = 0;
        socklen_t l   = sizeof(err);
        getsockopt(d->fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err) {
            if (verbose)
                fprintf(stderr, "x3: destination %s: connect: %s\n", d->did, strerror(err));
            x3_dest_close(d);
            return;
        }
        d->state    = DEST_UP;
        d->connects++;
        d->ka_sent  = d->ka_acked = time(NULL);
        printf("x3: destination %s connected\n", d->did);
        fflush(stdout);
        dest_flush(d);
        return;
    }
    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
        dest_read(d);
        if (d->state != DEST_UP)
            return;
    }
    if (events & EPOLLOUT)
        dest_flush(d);
}

void x3_timer(time_t now)
{
    x3_clock_sync();
    for (int i = 0; i < MAX_DESTS; i++) {
        struct dest* d = &dests[i];
        if (!d->used || d->proto != IPPROTO_TCP)
            continue;
        if (d->state == DEST_WAIT && now >= d->retry)
            dest_connect(d);
        if (d->state != DEST_UP)
            continue;
        if (d->ka_acked < d->ka_sent && now - d->ka_acked >= TIME_P2) {
            fprintf(stderr, "x3: destination %s: no Keepalive Acknowledgement in %d s\n", d->did,
                    TIME_P2);
            x3_dest_close(d);
            continue;
        }
        if (now - d->ka_sent >= TIME_P1) {
            send_keepalive(d, PDU_KA, d->ka_seq++);
            d->ka_sent = now;
        }
        /* A connection no Task needs any more */
        if (d->users == 0 && d->qlen == d->qoff)
            x3_dest_close(d);
    }
}

/* Table 7.12.6.4-1 */
static uint16_t payload_direction(uint8_t pda, uint8_t match)
{
    if (pda == PDA_NOT_DETERMINED)
        return 5;
    bool to = pda == PDA_TO_TARGET;
    if (match == X3_MATCH_SRC)
        to = !to;
    return to ? 2 : 3;
}

void x3_deliver(const struct x3_event* ev, size_t len)
{
    static uint8_t pdu[PDU_MAX];

    if (len < offsetof(struct x3_event, data) + ev->cap_len || ev->handle >= MAX_TASKS)
        return;
    const struct group* g = &groups[ev->handle];
    if (!g->used)
        return; /* gone since the capture */

    uint16_t fmt = (ev->data[0] >> 4) == 6 ? FMT_IPV6 : FMT_IPV4;
    uint64_t ns  = ev->ts_boot_ns + (uint64_t)boot_to_real_ns;

    for (int k = 0; k < g->ntasks; k++) {
        struct task* t = &tasks[g->tasks[k]];
        if (ev->match == X3_MATCH_SRC && t->scope != X3_BIDIRECTIONAL)
            continue;
        /* 7.12.6.5: the LocalSDP describes the media that comes to the
         * target identifier, the RemoteSDP what leaves it. A Unidirectional
         * trigger has only the one of its own endpoint */
        const char* sdp;
        bool*       due;
        if (ev->match == X3_MATCH_DST) {
            sdp = t->lsdp ? t->lsdp : t->rsdp;
            due = &t->lsdp_due;
        } else {
            sdp = t->rsdp;
            due = &t->rsdp_due;
        }
        size_t sdplen = sdp && *due ? strlen(sdp) : 0;
        if (sdplen > 65535)
            sdplen = 0;
        uint32_t hlen = HDR_LEN + 8 + 12 + (sdplen ? 4 + (uint32_t)sdplen : 0);

        uint8_t* p = hdr(pdu, PDU_X3, hlen, ev->cap_len, fmt, payload_direction(t->pda, ev->match),
                         t->pxid, t->corr);
        uint8_t* seqp = p + 4;
        p = put16(p, ATTR_SEQ);
        p = put16(p, 4);
        p = put32(p, 0);
        p = put16(p, ATTR_TS);
        p = put16(p, 8);
        p = put32(p, (uint32_t)(ns / 1000000000ULL));
        p = put32(p, (uint32_t)(ns % 1000000000ULL));
        if (sdplen) {
            p = put16(p, ATTR_SDP);
            p = put16(p, (uint16_t)sdplen);
            memcpy(p, sdp, sdplen);
            p += sdplen;
            *due = false;
        }
        memcpy(p, ev->data, ev->cap_len);
        p += ev->cap_len;

        for (int j = 0; j < t->ndests; j++) {
            put32(seqp, t->seq[j]++);
            dest_send(&dests[t->dests[j]], pdu, (size_t)(p - pdu));
        }
    }
}
