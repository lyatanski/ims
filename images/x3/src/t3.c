// SPDX-License-Identifier: (BSD-2-Clause OR GPL-2.0)
/* LI_T3: how the CC-TF triggers this CC-POI (TS 33.128 7.12.5), the X1
 * messages of ETSI TS 103 221-1 V1.23.1 over its HTTP profile (Profile A,
 * 7.2): each request is an X1Request container in a POST, each answer an
 * X1Response container in a 200 OK, an error being an ErrorResponse inside
 * it (7.2.2.2), never an HTTP status.
 *
 * Understood: ActivateTask, ModifyTask and DeactivateTask (7.12.5.2.2 to
 * 7.12.5.2.4) and DeactivateAllTasks; Create-, Modify- and
 * RemoveDestination and RemoveAllDestinations, for the MDF3s the Tasks
 * deliver to; Ping, Keepalive and GetNEStatus. Anything else of the schema
 * gets 1080.
 *
 * A Task is one media endpoint: an ipv4Address or ipv6Address and a udpPort
 * target identifier, with the 3GPP IMST3TargetIdentifierExtensions
 * TriggerScope (Bidirectional when absent) and PayloadDirectionAssignment
 * (NotDetermined when absent). The H248ContextID is ignored: no H.248 here.
 * The SDP task details extension gives the LocalSDP and RemoteSDP, which a
 * ModifyTask replaces only when it carries them. The 3GPP elements are
 * matched by their local names, whatever release of the
 * urn:3GPP:ns:li:3GPPX1Extensions namespace they come in.
 *
 * Clause 8 of TS 103 221-1 requires mutual TLS. This is plain HTTP, so the
 * socket must only be reachable from the CC-TFs.
 */

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include "agent.h"

#define X1VERSION "v1.23.1"
#define NS_X1     "http://uri.etsi.org/03221/X1/2017/10"
#define NS_XSI    "http://www.w3.org/2001/XMLSchema-instance"
#define NS_C      "http://uri.etsi.org/03280/common/2017/07"
/* An HTTP request, head and body */
#define REQ_MAX (256u << 10)
/* Requests in one container */
#define X1MAX 64

struct conn {
    int    fd;
    char*  buf;
    size_t len;
    bool   continued; /* "100 Continue" sent */
    char*  out;
    size_t outlen, outoff;
    bool   close_after;
};

/* A growing string, for the response */
struct sb {
    char*  s;
    size_t len, cap;
    bool   oom;
};

static void sb_add(struct sb* b, const char* s, size_t n)
{
    if (b->oom)
        return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n + 1)
            cap *= 2;
        char* p = realloc(b->s, cap);
        if (!p) {
            b->oom = true;
            return;
        }
        b->s   = p;
        b->cap = cap;
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

static void sb_str(struct sb* b, const char* s)
{
    sb_add(b, s, strlen(s));
}

static void sb_printf(struct sb* b, const char* fmt, ...)
{
    char    tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0)
        sb_add(b, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
}

/* s as XML character data */
static void sb_esc(struct sb* b, const char* s)
{
    for (; s && *s; s++) {
        switch (*s) {
        case '&':
            sb_str(b, "&amp;");
            break;
        case '<':
            sb_str(b, "&lt;");
            break;
        case '>':
            sb_str(b, "&gt;");
            break;
        default:
            sb_add(b, s, 1);
        }
    }
}

/* TS 103 280 QualifiedMicrosecondDateTime */
static void timestamp(char* buf, size_t len)
{
    struct timeval tv;
    struct tm      tm;
    gettimeofday(&tv, NULL);
    gmtime_r(&tv.tv_sec, &tm);
    size_t n = strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(buf + n, len - n, ".%06ldZ", (long)tv.tv_usec);
}

/* --- XML helpers -------------------------------------------------------- */

static xmlXPathContextPtr xp;

/* The text of the first node path selects under node, or NULL. The caller
 * frees it */
static char* xtext(xmlNodePtr node, const char* path)
{
    xp->node                = node;
    xmlXPathObjectPtr o     = xmlXPathEvalExpression((const xmlChar*)path, xp);
    char*             value = NULL;
    if (o && o->nodesetval && o->nodesetval->nodeNr > 0) {
        xmlChar* c = xmlNodeGetContent(o->nodesetval->nodeTab[0]);
        if (c) {
            value = strdup((const char*)c);
            xmlFree(c);
        }
    }
    xmlXPathFreeObject(o);
    return value;
}

/* The nodes path selects under node; the caller frees the object */
static xmlXPathObjectPtr xnodes(xmlNodePtr node, const char* path)
{
    xp->node = node;
    return xmlXPathEvalExpression((const xmlChar*)path, xp);
}

static int nnodes(xmlXPathObjectPtr o)
{
    return o && o->nodesetval ? o->nodesetval->nodeNr : 0;
}

static bool is_uuid(const char* s)
{
    static const char pat[] = "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx";
    if (!s || strlen(s) != 36)
        return false;
    for (int i = 0; i < 36; i++) {
        if (pat[i] == '-') {
            if (s[i] != '-')
                return false;
        } else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return false; /* the schema has lower case only */
        }
    }
    return true;
}

static void uuid_bytes(const char* s, uint8_t* out)
{
    int k = 0;
    for (int i = 0; s[i] && k < 16; i++) {
        if (s[i] == '-')
            continue;
        unsigned v;
        sscanf(s + i, "%2x", &v);
        out[k++] = (uint8_t)v;
        i++;
    }
}

/* SDP with CRLF line ends: the XML parser turned each into LF (XML 1.0
 * 2.11) */
static char* sdp_crlf(const char* s)
{
    size_t n = 0;
    for (const char* p = s; *p; p++)
        n += *p == '\n' ? 2 : 1;
    char* out = malloc(n + 1);
    if (!out)
        return NULL;
    char* o = out;
    for (const char* p = s; *p; p++) {
        if (*p == '\r')
            continue;
        if (*p == '\n')
            *o++ = '\r';
        *o++ = *p;
    }
    *o = 0;
    return out;
}

/* --- Tasks and Destinations --------------------------------------------- */

static int find_task(const char* xid)
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].used && strcmp(tasks[i].xid, xid) == 0)
            return i;
    return -1;
}

static int find_dest(const char* did)
{
    for (int i = 0; i < MAX_DESTS; i++)
        if (dests[i].used && strcmp(dests[i].did, did) == 0)
            return i;
    return -1;
}

static void task_free(int ti)
{
    struct task* t = &tasks[ti];
    group_detach(ti);
    for (int j = 0; j < t->ndests; j++)
        dests[t->dests[j]].users--;
    free(t->lsdp);
    free(t->rsdp);
    memset(t, 0, sizeof(*t));
}

static void dest_free(int di)
{
    struct dest* d = &dests[di];
    x3_dest_close(d);
    free(d->q);
    free(d->details);
    memset(d, 0, sizeof(*d));
    d->fd = -1;
}

/* --- One request ------------------------------------------------------- */

struct req {
    xmlNodePtr  node;
    const char* type; /* without "Request" */
    int         ecode;
    char        edesc[256];
    struct sb   body; /* what the response holds after the head */
    char        id[48];
};

static void fail(struct req* r, int code, const char* fmt, ...)
{
    va_list ap;
    r->ecode = code;
    va_start(ap, fmt);
    vsnprintf(r->edesc, sizeof(r->edesc), fmt, ap);
    va_end(ap);
}

/* <taskDetails> into t. 0, or -1 with the error set */
static int parse_task(struct req* r, struct task* t, int tfail)
{
    xmlXPathObjectPtr o;
    char*             v;
    int               rc = -1;

    xmlNodePtr td;
    o = xnodes(r->node, "x1:taskDetails");
    if (nnodes(o) != 1) {
        xmlXPathFreeObject(o);
        fail(r, 1010, "taskDetails is mandatory");
        return -1;
    }
    td = o->nodesetval->nodeTab[0];
    xmlXPathFreeObject(o);

    v = xtext(td, "x1:xId");
    if (!is_uuid(v)) {
        free(v);
        fail(r, 1010, "xId is not a UUID");
        return -1;
    }
    snprintf(t->xid, sizeof(t->xid), "%s", v);
    snprintf(r->id, sizeof(r->id), " %s", v);
    free(v);

    /* Table 7.12.5.2.2-2: an address and a UDP port, and the 3GPP
     * extensions. Every identifier of a Task has to match (6.2.1.2), and
     * any other kind is not one a CC-POI matches media on */
    bool addr = false, port = false;
    t->scope  = X3_BIDIRECTIONAL;
    t->pda    = PDA_NOT_DETERMINED;
    o         = xnodes(td, "x1:targetIdentifiers/x1:targetIdentifier/*");
    for (int i = 0; i < nnodes(o); i++) {
        xmlNodePtr  n    = o->nodesetval->nodeTab[i];
        const char* name = (const char*)n->name;
        xmlChar*    c    = xmlNodeGetContent(n);
        const char* s    = c ? (const char*)c : "";
        if (strcmp(name, "ipv4Address") == 0 && !addr) {
            addr          = inet_pton(AF_INET, s, t->key.addr) == 1;
            t->key.family = AF_INET;
            if (!addr)
                fail(r, 1010, "ipv4Address is not an address");
        } else if (strcmp(name, "ipv6Address") == 0 && !addr) {
            addr          = inet_pton(AF_INET6, s, t->key.addr) == 1;
            t->key.family = AF_INET6;
            if (!addr)
                fail(r, 1010, "ipv6Address is not an address");
        } else if (strcmp(name, "udpPort") == 0 && !port) {
            char*         end;
            unsigned long p = strtoul(s, &end, 10);
            port            = *s && !*end && p > 0 && p <= 65535;
            t->key.port     = htons((uint16_t)p);
            if (!port)
                fail(r, 1010, "udpPort is not a port");
        } else if (strcmp(name, "targetIdentifierExtension") == 0) {
            char* ts  = xtext(n, ".//*[local-name()='TriggerScope']");
            char* pda = xtext(n, ".//*[local-name()='PayloadDirectionAssignment']");
            if (ts && strcmp(ts, "Unidirectional") == 0)
                t->scope = X3_UNIDIRECTIONAL;
            else if (ts && strcmp(ts, "Bidirectional") != 0)
                fail(r, 1010, "TriggerScope is Unidirectional or Bidirectional");
            if (pda && strcmp(pda, "ToTarget") == 0)
                t->pda = PDA_TO_TARGET;
            else if (pda && strcmp(pda, "FromTarget") == 0)
                t->pda = PDA_FROM_TARGET;
            else if (pda && strcmp(pda, "NotDetermined") != 0)
                fail(r, 1010, "PayloadDirectionAssignment is ToTarget, FromTarget or NotDetermined");
            free(ts);
            free(pda);
        } else {
            fail(r, 3020, "an ipv4Address or ipv6Address, a udpPort and the IMS T3 extensions");
        }
        if (c)
            xmlFree(c);
        if (r->ecode)
            break;
    }
    xmlXPathFreeObject(o);
    if (r->ecode)
        return -1;
    if (!addr || !port) {
        fail(r, 3020, "an ipv4Address or ipv6Address and a udpPort");
        return -1;
    }

    v = xtext(td, "x1:deliveryType");
    if (!v || strcmp(v, "X3Only") != 0) {
        free(v);
        fail(r, 1010, "deliveryType is X3Only");
        return -1;
    }
    free(v);

    o = xnodes(td, "x1:listOfDIDs/x1:dId");
    for (int i = 0; i < nnodes(o) && !r->ecode; i++) {
        xmlChar* c = xmlNodeGetContent(o->nodesetval->nodeTab[i]);
        if (!is_uuid((const char*)c)) {
            fail(r, 1010, "dId is not a UUID");
        } else {
            int di = find_dest((const char*)c);
            if (di < 0)
                fail(r, 2040, "%s", c);
            else if (t->ndests < TASK_DESTS) {
                bool dup = false;
                for (int j = 0; j < t->ndests; j++)
                    dup |= t->dests[j] == di;
                if (!dup)
                    t->dests[t->ndests++] = di;
            }
        }
        if (c)
            xmlFree(c);
    }
    xmlXPathFreeObject(o);
    if (r->ecode)
        goto out;
    v = xtext(td, "x1:listOfDIDs/x1:dSId");
    if (v) {
        free(v);
        fail(r, 2060, "Destination Sets are not supported");
        goto out;
    }
    if (t->ndests == 0) {
        fail(r, tfail, "a Task needs at least one Destination");
        goto out;
    }

    v = xtext(td, "x1:correlationID");
    if (v) {
        char* end;
        errno   = 0;
        t->corr = strtoull(v, &end, 10);
        if (!*v || *end || errno) {
            free(v);
            fail(r, 1010, "correlationID is a non-negative integer");
            goto out;
        }
        free(v);
    }
    /* 7.12.5.2.2: the XID of the CC-TF's Task, for the XID of the xCC */
    v = xtext(td, "x1:productID");
    if (v && !is_uuid(v)) {
        free(v);
        fail(r, 1010, "productID is not a UUID");
        goto out;
    }
    uuid_bytes(v ? v : t->xid, t->pxid);
    free(v);

    o = xnodes(td, "x1:taskDetailsExtensions//*[local-name()='LocalSDP']");
    if (nnodes(o) > 0) {
        xmlChar* c = xmlNodeGetContent(o->nodesetval->nodeTab[0]);
        t->lsdp    = sdp_crlf(c ? (const char*)c : "");
        xmlFree(c);
    }
    xmlXPathFreeObject(o);
    o = xnodes(td, "x1:taskDetailsExtensions//*[local-name()='RemoteSDP']");
    if (nnodes(o) > 0) {
        xmlChar* c = xmlNodeGetContent(o->nodesetval->nodeTab[0]);
        t->rsdp    = sdp_crlf(c ? (const char*)c : "");
        xmlFree(c);
    }
    xmlXPathFreeObject(o);
    t->lsdp_due = t->rsdp_due = true;
    rc                        = 0;
out:
    return rc;
}

static int free_task_slot(void)
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (!tasks[i].used)
            return i;
    return -1;
}

static void log_task(const char* what, const struct task* t)
{
    char a[INET6_ADDRSTRLEN] = "";
    if (!verbose)
        return;
    /* The media endpoint identifies the target's call: lab use only */
    inet_ntop(t->key.family, t->key.addr, a, sizeof(a));
    printf("x3: %s %s [%s]:%u %s %s, %d destination(s)\n", what, t->xid, a, ntohs(t->key.port),
           t->scope == X3_BIDIRECTIONAL ? "Bidirectional" : "Unidirectional",
           t->pda == PDA_TO_TARGET     ? "ToTarget"
           : t->pda == PDA_FROM_TARGET ? "FromTarget"
                                       : "NotDetermined",
           t->ndests);
}

static void activate(struct req* r)
{
    struct task t = {0};
    if (parse_task(r, &t, 3000) < 0)
        goto bad;
    if (find_task(t.xid) >= 0) {
        fail(r, 2010, "%s", t.xid);
        goto bad;
    }
    int ti = free_task_slot();
    if (ti < 0) {
        fail(r, 3000, "too many Tasks");
        goto bad;
    }
    t.used    = true;
    tasks[ti] = t;
    for (int j = 0; j < t.ndests; j++)
        dests[t.dests[j]].users++;
    if (group_attach(ti) < 0) {
        fail(r, 3000, "cannot match on the media endpoint");
        tasks[ti].used = false;
        for (int j = 0; j < t.ndests; j++)
            dests[t.dests[j]].users--;
        goto bad;
    }
    log_task("activated", &tasks[ti]);
    sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
    return;
bad:
    free(t.lsdp);
    free(t.rsdp);
}

/* 7.12.5.2.3: the whole Task again; an SDP it leaves out stays as it was */
static void modify(struct req* r)
{
    struct task t = {0};
    if (parse_task(r, &t, 3001) < 0)
        goto bad;
    int ti = find_task(t.xid);
    if (ti < 0) {
        fail(r, 2020, "%s", t.xid);
        goto bad;
    }
    struct task* o = &tasks[ti];
    if (!t.lsdp && o->lsdp)
        t.lsdp = strdup(o->lsdp), t.lsdp_due = o->lsdp_due;
    else if (t.lsdp && o->lsdp && strcmp(t.lsdp, o->lsdp) == 0)
        t.lsdp_due = o->lsdp_due;
    if (!t.rsdp && o->rsdp)
        t.rsdp = strdup(o->rsdp), t.rsdp_due = o->rsdp_due;
    else if (t.rsdp && o->rsdp && strcmp(t.rsdp, o->rsdp) == 0)
        t.rsdp_due = o->rsdp_due;
    /* The Sequence Numbers of the Destinations it keeps go on */
    for (int j = 0; j < t.ndests; j++)
        for (int k = 0; k < o->ndests; k++)
            if (t.dests[j] == o->dests[k] && memcmp(t.pxid, o->pxid, 16) == 0 && t.corr == o->corr)
                t.seq[j] = o->seq[k];
    task_free(ti);
    t.used    = true;
    tasks[ti] = t;
    for (int j = 0; j < t.ndests; j++)
        dests[t.dests[j]].users++;
    if (group_attach(ti) < 0) {
        /* The old Task is gone already: say so */
        fail(r, 3001, "cannot match on the media endpoint; the Task is removed");
        task_free(ti);
        return;
    }
    log_task("modified", &tasks[ti]);
    sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
    return;
bad:
    free(t.lsdp);
    free(t.rsdp);
}

static void deactivate(struct req* r)
{
    char* xid = xtext(r->node, "x1:xId");
    if (!is_uuid(xid)) {
        fail(r, 1010, "xId is not a UUID");
    } else {
        snprintf(r->id, sizeof(r->id), " %s", xid);
        int ti = find_task(xid);
        if (ti < 0) {
            fail(r, 2020, "%s", xid);
        } else {
            if (verbose)
                printf("x3: deactivated %s\n", xid);
            task_free(ti);
            sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
        }
    }
    free(xid);
}

/* <destinationDetails> into d: its DID, address, port and protocol, and
 * the details themselves to answer with */
static int parse_dest(struct req* r, struct dest* d)
{
    xmlXPathObjectPtr o = xnodes(r->node, "x1:destinationDetails");
    if (nnodes(o) != 1) {
        xmlXPathFreeObject(o);
        fail(r, 1010, "destinationDetails is mandatory");
        return -1;
    }
    xmlNodePtr dd = o->nodesetval->nodeTab[0];
    xmlXPathFreeObject(o);

    char* did = xtext(dd, "x1:dId");
    char* dt  = xtext(dd, "x1:deliveryType");
    char* ip  = xtext(dd, "x1:deliveryAddress/x1:ipAddressAndPort/c:address/c:IPv4Address");
    char* ip6 = xtext(dd, "x1:deliveryAddress/x1:ipAddressAndPort/c:address/c:IPv6Address");
    char* tcp = xtext(dd, "x1:deliveryAddress/x1:ipAddressAndPort/c:port/c:TCPPort");
    char* udp = xtext(dd, "x1:deliveryAddress/x1:ipAddressAndPort/c:port/c:UDPPort");
    int   rc  = -1;

    if (!is_uuid(did)) {
        fail(r, 1010, "dId is not a UUID");
        goto out;
    }
    snprintf(d->did, sizeof(d->did), "%s", did);
    snprintf(r->id, sizeof(r->id), " %s", did);
    if (!dt || !(strcmp(dt, "X3Only") == 0 || strcmp(dt, "X2andX3") == 0 || strcmp(dt, "X2Only") == 0)) {
        fail(r, 1010, "deliveryType is X2Only, X3Only or X2andX3");
        goto out;
    }
    if (strcmp(dt, "X2Only") == 0) {
        fail(r, 3040, "a CC-POI delivers over X3");
        goto out;
    }
    if ((!ip && !ip6) || (!tcp && !udp)) {
        fail(r, 6020, "only ipAddressAndPort");
        goto out;
    }
    char*         end;
    const char*   ps = tcp ? tcp : udp;
    unsigned long p  = strtoul(ps, &end, 10);
    if (!*ps || *end || p == 0 || p > 65535) {
        fail(r, 1010, "deliveryAddress is not an address and port");
        goto out;
    }
    memset(&d->sa, 0, sizeof(d->sa));
    if (ip) {
        struct sockaddr_in* sin = (struct sockaddr_in*)&d->sa;
        sin->sin_family         = AF_INET;
        sin->sin_port           = htons((uint16_t)p);
        if (inet_pton(AF_INET, ip, &sin->sin_addr) != 1) {
            fail(r, 1010, "deliveryAddress is not an address and port");
            goto out;
        }
        d->salen = sizeof(*sin);
    } else {
        struct sockaddr_in6* sin6 = (struct sockaddr_in6*)&d->sa;
        sin6->sin6_family         = AF_INET6;
        sin6->sin6_port           = htons((uint16_t)p);
        if (inet_pton(AF_INET6, ip6, &sin6->sin6_addr) != 1) {
            fail(r, 1010, "deliveryAddress is not an address and port");
            goto out;
        }
        d->salen = sizeof(*sin6);
    }
    d->proto = tcp ? IPPROTO_TCP : IPPROTO_UDP;

    /* The details as given, for nobody asks for them yet; kept serialised */
    xmlBufferPtr b = xmlBufferCreate();
    for (xmlNodePtr c = dd->children; c; c = c->next)
        xmlNodeDump(b, dd->doc, c, 0, 0);
    d->details = strdup((const char*)xmlBufferContent(b));
    xmlBufferFree(b);
    rc = 0;
out:
    free(did);
    free(dt);
    free(ip);
    free(ip6);
    free(tcp);
    free(udp);
    return rc;
}

static void create_dest(struct req* r)
{
    struct dest d = {0};
    if (parse_dest(r, &d) < 0)
        goto bad;
    if (find_dest(d.did) >= 0) {
        fail(r, 2030, "%s", d.did);
        goto bad;
    }
    int di = -1;
    for (int i = 0; i < MAX_DESTS && di < 0; i++)
        if (!dests[i].used)
            di = i;
    if (di < 0) {
        fail(r, 6000, "too many Destinations");
        goto bad;
    }
    d.used    = true;
    d.fd      = -1;
    dests[di] = d;
    sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
    return;
bad:
    free(d.details);
}

/* 6.3.2: the whole Destination again. The connection starts over if it
 * moved */
static void modify_dest(struct req* r)
{
    struct dest d = {0};
    if (parse_dest(r, &d) < 0)
        goto bad;
    int di = find_dest(d.did);
    if (di < 0) {
        fail(r, 2040, "%s", d.did);
        goto bad;
    }
    struct dest* o = &dests[di];
    if (o->proto != d.proto || o->salen != d.salen || memcmp(&o->sa, &d.sa, d.salen) != 0) {
        x3_dest_close(o);
        o->proto = d.proto;
        o->sa    = d.sa;
        o->salen = d.salen;
    }
    free(o->details);
    o->details = d.details;
    sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
    return;
bad:
    free(d.details);
}

static void remove_dest(struct req* r)
{
    char* did = xtext(r->node, "x1:dId");
    if (!is_uuid(did)) {
        fail(r, 1010, "dId is not a UUID");
    } else {
        snprintf(r->id, sizeof(r->id), " %s", did);
        int di = find_dest(did);
        if (di < 0)
            fail(r, 2040, "%s", did);
        else if (dests[di].users > 0)
            fail(r, 7010, "in use by %d Task(s)", dests[di].users);
        else {
            dest_free(di);
            sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
        }
    }
    free(did);
}

static void request(struct req* r)
{
    if (strcmp(r->type, "ActivateTask") == 0)
        activate(r);
    else if (strcmp(r->type, "ModifyTask") == 0)
        modify(r);
    else if (strcmp(r->type, "DeactivateTask") == 0)
        deactivate(r);
    else if (strcmp(r->type, "DeactivateAllTasks") == 0) {
        for (int i = 0; i < MAX_TASKS; i++)
            if (tasks[i].used)
                task_free(i);
        sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
    } else if (strcmp(r->type, "CreateDestination") == 0)
        create_dest(r);
    else if (strcmp(r->type, "ModifyDestination") == 0)
        modify_dest(r);
    else if (strcmp(r->type, "RemoveDestination") == 0)
        remove_dest(r);
    else if (strcmp(r->type, "RemoveAllDestinations") == 0) {
        bool busy = false;
        for (int i = 0; i < MAX_DESTS; i++)
            busy |= dests[i].used && dests[i].users > 0;
        if (busy) {
            fail(r, 8010, "Destinations in use");
        } else {
            for (int i = 0; i < MAX_DESTS; i++)
                if (dests[i].used)
                    dest_free(i);
            sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
        }
    } else if (strcmp(r->type, "Ping") == 0 || strcmp(r->type, "Keepalive") == 0)
        sb_str(&r->body, "<oK>AcknowledgedAndCompleted</oK>");
    else if (strcmp(r->type, "GetNEStatus") == 0)
        sb_str(&r->body, "<neStatusDetails><neStatus>OK</neStatus><listOfFaults/></neStatusDetails>");
    else
        fail(r, 1080, "Unsupported request");
}

/* --- The container ------------------------------------------------------ */

static const char* const known_types[] = {
    "ActivateTask", "ModifyTask", "DeactivateTask", "DeactivateAllTasks", "CreateDestination",
    "ModifyDestination", "RemoveDestination", "RemoveAllDestinations", "GetTaskDetails",
    "GetDestinationDetails", "GetNEStatus", "GetAllDetails", "ListAllDetails",
    "GetAllTaskDetails", "GetAllDestinationDetails", "GetAllGenericObjectDetails",
    "ReportTaskIssue", "ReportDestinationIssue", "ReportNEIssue", "Ping", "Keepalive",
    "CreateObject", "ModifyObject", "GetObject", "DeleteObject", "ListObjectsOfType",
    "DeleteAllObjects", NULL};

/* The X1Response (or X1TopLevelErrorResponse) to the container in body */
static void container(const char* body, size_t len, struct sb* out)
{
    char              ts[40];
    char              admf[128] = "unknown";
    xmlDocPtr         doc       = NULL;
    xmlXPathObjectPtr msgs      = NULL;
    struct sb         rsp       = {0};
    int               n         = 0;

    timestamp(ts, sizeof(ts));
    doc = xmlReadMemory(body, (int)len, "t3.xml", NULL, XML_PARSE_NONET | XML_PARSE_NOBLANKS);
    if (!doc)
        goto top;
    xp = xmlXPathNewContext(doc);
    xmlXPathRegisterNs(xp, (const xmlChar*)"x1", (const xmlChar*)NS_X1);
    xmlXPathRegisterNs(xp, (const xmlChar*)"xsi", (const xmlChar*)NS_XSI);
    xmlXPathRegisterNs(xp, (const xmlChar*)"c", (const xmlChar*)NS_C);
    msgs = xnodes(xmlDocGetRootElement(doc), "/x1:X1Request/x1:x1RequestMessage");
    n    = nnodes(msgs);
    if (n == 0 || n > X1MAX)
        goto top;
    char* a = xtext(msgs->nodesetval->nodeTab[0], "x1:admfIdentifier");
    if (a) {
        snprintf(admf, sizeof(admf), "%s", a);
        free(a);
    }

    /* Every type is checked before any request is acted on: one the schema
     * does not have makes the container unparseable (6.1) */
    const char* types[X1MAX];
    char        tbuf[X1MAX][48];
    for (int i = 0; i < n; i++) {
        xmlChar* t = xmlGetNsProp(msgs->nodesetval->nodeTab[i], (const xmlChar*)"type",
                                  (const xmlChar*)NS_XSI);
        const char* local = t ? strrchr((const char*)t, ':') : NULL;
        local             = local ? local + 1 : (const char*)t;
        size_t ln         = local ? strlen(local) : 0;
        bool   ok         = ln > 7 && strcmp(local + ln - 7, "Request") == 0 && ln - 7 < 48;
        if (ok) {
            memcpy(tbuf[i], local, ln - 7);
            tbuf[i][ln - 7] = 0;
            ok              = false;
            for (int k = 0; known_types[k] && !ok; k++)
                ok = strcmp(known_types[k], tbuf[i]) == 0;
        }
        if (t)
            xmlFree(t);
        if (!ok)
            goto top;
        types[i] = tbuf[i];
    }

    for (int i = 0; i < n; i++) {
        struct req r = {.node = msgs->nodesetval->nodeTab[i], .type = types[i]};
        char*      ra   = xtext(r.node, "x1:admfIdentifier");
        char*      ne   = xtext(r.node, "x1:neIdentifier");
        char*      ver  = xtext(r.node, "x1:version");
        char*      txid = xtext(r.node, "x1:x1TransactionId");
        char*      mts  = xtext(r.node, "x1:messageTimestamp");

        if (!ra || !ne || !ver || !is_uuid(txid) || !mts)
            fail(&r, 1010, "admfIdentifier, neIdentifier, messageTimestamp, version and "
                           "x1TransactionId are mandatory");
        else if (strncmp(ver, "v1.", 3) != 0)
            fail(&r, 1020, X1VERSION);
        else if (ne_id && strcmp(ne, ne_id) != 0)
            fail(&r, 1060, "Unexpected NE Identifier");
        else
            request(&r);

        sb_printf(&rsp, "<x1ResponseMessage xsi:type=\"%s%s\">",
                  r.ecode ? "Error" : r.type, r.ecode ? "Response" : "Response");
        sb_str(&rsp, "<admfIdentifier>");
        sb_esc(&rsp, ra ? ra : "");
        sb_str(&rsp, "</admfIdentifier><neIdentifier>");
        sb_esc(&rsp, ne_id ? ne_id : (ne ? ne : ""));
        sb_printf(&rsp, "</neIdentifier><messageTimestamp>%s</messageTimestamp>"
                        "<version>" X1VERSION "</version><x1TransactionId>",
                  ts);
        sb_esc(&rsp, txid ? txid : "");
        sb_str(&rsp, "</x1TransactionId>");
        if (r.ecode) {
            sb_printf(&rsp, "<requestMessageType>%s</requestMessageType>"
                            "<errorInformation><errorCode>%d</errorCode><errorDescription>",
                      r.type, r.ecode);
            sb_esc(&rsp, r.edesc);
            sb_str(&rsp, "</errorDescription></errorInformation>");
            printf("t3: %s%s from %s: error %d %s\n", r.type, r.id, admf, r.ecode, r.edesc);
        } else {
            if (r.body.s)
                sb_str(&rsp, r.body.s);
            if (verbose)
                printf("t3: %s%s from %s: ok\n", r.type, r.id, admf);
        }
        fflush(stdout);
        sb_str(&rsp, "</x1ResponseMessage>");
        free(r.body.s);
        free(ra);
        free(ne);
        free(ver);
        free(txid);
        free(mts);
    }
    sb_str(out, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<X1Response xmlns=\"" NS_X1 "\" xmlns:xsi=\"" NS_XSI "\" xmlns:etsi103280=\"" NS_C
                "\">");
    if (rsp.s)
        sb_str(out, rsp.s);
    sb_str(out, "</X1Response>");
    goto done;

top:
    /* 6.1: the identifiers, the timestamp and the version, nothing else */
    printf("t3: unparseable request from %s\n", admf);
    fflush(stdout);
    sb_str(out, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<X1TopLevelErrorResponse xmlns=\"" NS_X1 "\"><admfIdentifier>");
    sb_esc(out, admf);
    sb_str(out, "</admfIdentifier><neIdentifier>");
    sb_esc(out, ne_id ? ne_id : "unknown");
    sb_printf(out, "</neIdentifier><messageTimestamp>%s</messageTimestamp>"
                   "<version>" X1VERSION "</version></X1TopLevelErrorResponse>",
              ts);
done:
    free(rsp.s);
    xmlXPathFreeObject(msgs);
    if (xp) {
        xmlXPathFreeContext(xp);
        xp = NULL;
    }
    xmlFreeDoc(doc);
}

/* --- HTTP ---------------------------------------------------------------- */

int t3_listen(const char* spec)
{
    /* [addr]:port, addr:port or port */
    char        host[128] = "";
    const char* port      = spec;
    const char* colon     = strrchr(spec, ':');
    if (colon) {
        size_t hl = (size_t)(colon - spec);
        if (spec[0] == '[' && hl >= 2 && spec[hl - 1] == ']')
            snprintf(host, sizeof(host), "%.*s", (int)hl - 2, spec + 1);
        else
            snprintf(host, sizeof(host), "%.*s", (int)hl, spec);
        port = colon + 1;
    }
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
                             .ai_flags = AI_PASSIVE | AI_NUMERICHOST}, *ai;
    int rc = getaddrinfo(*host ? host : NULL, port, &hints, &ai);
    if (rc) {
        fprintf(stderr, "t3: %s: %s\n", spec, gai_strerror(rc));
        return -1;
    }
    /* [::] takes IPv4 too */
    struct addrinfo* use = ai;
    for (struct addrinfo* i = ai; i && !*host; i = i->ai_next)
        if (i->ai_family == AF_INET6)
            use = i;
    int fd = socket(use->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int on = 1, off = 0;
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        if (use->ai_family == AF_INET6)
            setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    }
    if (fd < 0 || bind(fd, use->ai_addr, use->ai_addrlen) < 0 || listen(fd, 64) < 0) {
        fprintf(stderr, "t3: listen on %s: %s\n", spec, strerror(errno));
        freeaddrinfo(ai);
        if (fd >= 0)
            close(fd);
        return -1;
    }
    freeaddrinfo(ai);
    printf("t3: LI_T3 on %s\n", spec);
    return fd;
}

static void conn_close(struct conn* c)
{
    loop_del(c->fd);
    close(c->fd);
    free(c->buf);
    free(c->out);
    free(c);
}

void t3_accept(int lfd)
{
    for (;;) {
        int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            return;
        struct conn* c = calloc(1, sizeof(*c));
        if (!c || !(c->buf = malloc(REQ_MAX + 1))) {
            free(c);
            close(fd);
            continue;
        }
        c->fd = fd;
        loop_add(fd, EPOLLIN, LOOP_T3_CONN, c);
    }
}

static void conn_write(struct conn* c)
{
    while (c->outoff < c->outlen) {
        ssize_t n = send(c->fd, c->out + c->outoff, c->outlen - c->outoff, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                loop_mod(c->fd, EPOLLOUT, LOOP_T3_CONN, c);
                return;
            }
            conn_close(c);
            return;
        }
        c->outoff += (size_t)n;
    }
    free(c->out);
    c->out    = NULL;
    c->outlen = c->outoff = 0;
    if (c->close_after) {
        conn_close(c);
        return;
    }
    loop_mod(c->fd, EPOLLIN, LOOP_T3_CONN, c);
}

static void conn_reply(struct conn* c, const char* status, const char* type, const char* body,
                       size_t blen)
{
    struct sb r = {0};
    sb_printf(&r, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s\r\n", status,
              type, blen, c->close_after ? "Connection: close\r\n" : "");
    sb_add(&r, body, blen);
    free(c->out);
    c->out    = r.s;
    c->outlen = r.len;
    c->outoff = 0;
    conn_write(c);
}

/* The value of header name in the head [h, e), or NULL */
static const char* header(const char* h, const char* e, const char* name, size_t* vlen)
{
    size_t nl = strlen(name);
    for (const char* p = h; p < e;) {
        const char* eol = memchr(p, '\n', (size_t)(e - p));
        if (!eol)
            eol = e;
        if ((size_t)(eol - p) > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char* v = p + nl + 1;
            while (v < eol && (*v == ' ' || *v == '\t'))
                v++;
            const char* ve = eol;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' '))
                ve--;
            *vlen = (size_t)(ve - v);
            return v;
        }
        p = eol + 1;
    }
    return NULL;
}

/* A whole request in the buffer: answered, and taken off it */
static void conn_process(struct conn* c)
{
    c->buf[c->len]  = 0;
    char* end       = strstr(c->buf, "\r\n\r\n");
    if (!end) {
        if (c->len >= REQ_MAX)
            conn_close(c);
        return;
    }
    size_t      hlen = (size_t)(end - c->buf) + 4;
    size_t      vlen;
    const char* v;
    size_t      clen = 0;

    if ((v = header(c->buf, end, "Content-Length", &vlen)))
        clen = strtoul(v, NULL, 10);
    if ((v = header(c->buf, end, "Connection", &vlen)) && vlen == 5 && strncasecmp(v, "close", 5) == 0)
        c->close_after = true;
    if (header(c->buf, end, "Transfer-Encoding", &vlen)) {
        c->close_after = true;
        conn_reply(c, "411 Length Required", "text/plain", "", 0);
        return;
    }
    if (strncmp(c->buf, "POST ", 5) != 0) {
        c->close_after = true;
        static const char m[] = "X1 requests are POSTed\n";
        conn_reply(c, "405 Method Not Allowed", "text/plain", m, sizeof(m) - 1);
        return;
    }
    if (hlen + clen > REQ_MAX) {
        c->close_after = true;
        conn_reply(c, "413 Content Too Large", "text/plain", "", 0);
        return;
    }
    if (c->len < hlen + clen) {
        /* libcurl waits for this before a body over 1 KB */
        if (!c->continued && (v = header(c->buf, end, "Expect", &vlen)) && vlen == 12
            && strncasecmp(v, "100-continue", 12) == 0) {
            static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
            if (send(c->fd, cont, sizeof(cont) - 1, MSG_NOSIGNAL) < 0) {
                conn_close(c);
                return;
            }
            c->continued = true;
        }
        return;
    }

    struct sb out = {0};
    container(c->buf + hlen, clen, &out);
    size_t rest = c->len - hlen - clen;
    memmove(c->buf, c->buf + hlen + clen, rest);
    c->len       = rest;
    c->continued = false;
    if (out.oom) {
        c->close_after = true;
        conn_reply(c, "500 Internal Server Error", "text/plain", "", 0);
    } else {
        conn_reply(c, "200 OK", "application/xml", out.s, out.len);
    }
    free(out.s);
}

void t3_conn_event(void* ptr, uint32_t events)
{
    struct conn* c = ptr;
    if (c->out) {
        if (events & (EPOLLOUT | EPOLLERR | EPOLLHUP))
            conn_write(c);
        return;
    }
    for (;;) {
        ssize_t n = recv(c->fd, c->buf + c->len, REQ_MAX - c->len, 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            conn_close(c);
            return;
        }
        if (n < 0)
            break;
        c->len += (size_t)n;
        if (c->len >= REQ_MAX)
            break;
    }
    conn_process(c);
}
