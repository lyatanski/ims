// SPDX-License-Identifier: (BSD-2-Clause OR GPL-2.0)
/* The CC-POI agent: what its LI_T3 side (t3.c), its LI_X3 side (x3.c) and
 * the loader (x3cap.c) share. */
#ifndef X3_AGENT_H
#define X3_AGENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <time.h>

#include "x3_abi.h"

/* Destinations (MDF3s) known at once */
#define MAX_DESTS 64
/* Destinations of one Task */
#define TASK_DESTS 8
/* Tasks on one media endpoint: one per X1 Task at the CC-TF, so one per
 * LEA intercepting the same target */
#define KEY_TASKS 8
/* Tasks at once */
#define MAX_TASKS 16384

/* TS 33.128 7.12.5.2.2 PayloadDirectionAssignment */
enum pda {
    PDA_NOT_DETERMINED = 0,
    PDA_TO_TARGET,
    PDA_FROM_TARGET,
};

enum dest_state {
    DEST_IDLE = 0,   /* no connection, nothing to send */
    DEST_CONNECTING, /* TCP connect in progress */
    DEST_UP,
    DEST_WAIT, /* down, next attempt at retry */
};

struct dest {
    bool                    used;
    char                    did[37];
    char*                   details; /* <destinationDetails> content, as given */
    int                     proto;   /* IPPROTO_TCP or IPPROTO_UDP */
    struct sockaddr_storage sa;
    socklen_t               salen;
    int                     users; /* Tasks delivering to it */

    int             fd;
    enum dest_state state;
    time_t          retry;
    uint8_t*        q; /* PDUs not written yet, TCP only */
    size_t          qlen, qoff, qcap;
    uint8_t         rbuf[256]; /* what the MDF3 sends: Keepalive (Ack)s */
    size_t          rlen;
    uint32_t        ka_seq;
    time_t          ka_sent, ka_acked;

    unsigned long long sent, dropped, connects;
};

struct task {
    bool          used;
    char          xid[37];
    uint8_t       pxid[16]; /* the XID field of its PDUs: the ProductID */
    uint64_t      corr;
    struct x3_key key;
    uint8_t       scope; /* enum x3_scope */
    uint8_t       pda;   /* enum pda */
    int           dests[TASK_DESTS];
    uint32_t      seq[TASK_DESTS]; /* 5.3.9: per XID, DID and Correlation ID */
    int           ndests;
    int           group; /* index into the endpoint groups */
    /* TS 33.128 7.12.6.5: the SDP of the incoming media (LocalSDP) and of the
     * outgoing (RemoteSDP), CRLF line ends, or NULL. Each goes in the first
     * PDU of its direction, and again after it changes */
    char* lsdp;
    char* rsdp;
    bool  lsdp_due, rsdp_due;
};

/* The Tasks on one media endpoint, behind one x3_targets entry */
struct group {
    bool          used;
    struct x3_key key;
    uint8_t       flags; /* enum x3_flag */
    int           tasks[KEY_TASKS];
    int           ntasks;
};

extern struct dest  dests[MAX_DESTS];
extern struct task* tasks;
extern struct group* groups;
extern int           targets_fd; /* the x3_targets map */
extern bool          verbose;
extern const char*   ne_id; /* this CC-POI's NE Identifier, or NULL: any */

/* x3.c: LI_X3 */
void x3_deliver(const struct x3_event* ev, size_t len);
void x3_dest_event(struct dest* d, uint32_t events);
void x3_dest_close(struct dest* d);
void x3_timer(time_t now);
int  x3_dest_fd_events(const struct dest* d); /* EPOLL* wanted, or 0 */
void x3_rearm(struct dest* d);                /* re-register with epoll */
void x3_clock_sync(void);

/* t3.c: LI_T3 */
int  t3_listen(const char* addr);
void t3_accept(int lfd);
void t3_conn_event(void* conn, uint32_t events);

/* x3cap.c: the event loop and the target map */
int  loop_add(int fd, uint32_t events, int kind, void* ptr);
int  loop_mod(int fd, uint32_t events, int kind, void* ptr);
void loop_del(int fd);
int  group_attach(int ti);
void group_detach(int ti);

enum loop_kind {
    LOOP_RING = 1,
    LOOP_T3_LISTEN,
    LOOP_T3_CONN,
    LOOP_DEST,
};

#endif
