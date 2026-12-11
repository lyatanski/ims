// SPDX-License-Identifier: (BSD-2-Clause OR GPL-2.0)
/* x3cap: the CC-POI agent of the media node (TS 33.127 7.4.4, TS 33.128
 * 7.12.5/7.12.6). It loads and attaches the X3 capture program
 * (bpf/x3_kern.c), takes the CC-TF's LI_T3 triggers (t3.c) into its target
 * map, and delivers what it captures as xCC over LI_X3 (x3.c).
 *
 *   x3cap run -i IFACE [-i IFACE ...] -t [ADDR:]PORT [-n NEID] [-d DIR] [-v]
 *                                     attach to each IFACE's tc ingress and
 *                                     egress, pin the maps in DIR, take
 *                                     LI_T3 on PORT, and run
 *   x3cap list [-d DIR]               the media endpoints matched on
 *   x3cap stats [-d DIR]              packets captured, dropped, truncated
 *
 * IFACE is the media node's core-side interface and lo: two endpoints of the
 * node (the two legs of a call between its own users) talk over lo. All of
 * them have to have the same link-layer header length.
 *
 * -v logs each Task, and the media endpoint it matches on, which identifies
 * the target's call: lab use only.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <linux/if_ether.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include <libxml/parser.h>

#include "agent.h"

/* The skeleton embeds the BPF object as one very long string literal */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Woverlength-strings"
#include "x3_kern.skel.h"
#pragma clang diagnostic pop

#define DEFAULT_DIR "/sys/fs/bpf/x3"
#ifndef BPF_FS_MAGIC
#define BPF_FS_MAGIC 0xcafe4a11
#endif
/* Fixed, so that a run replaces the filters a crashed one left behind
 * instead of adding a second pair */
#define TC_HANDLE   0x58
#define TC_PRIORITY 0x58
#define MAX_IFACES  4

static const char* const map_names[] = {"x3_targets", "x3_events", "x3_stats"};

struct dest   dests[MAX_DESTS];
struct task*  tasks;
struct group* groups;
int           targets_fd = -1;
bool          verbose;
const char*   ne_id;

static volatile sig_atomic_t stop;
static int                   epfd = -1;
static unsigned long long    events;

/* What an epoll event is for */
struct watch {
    int   kind;
    void* ptr;
};

/* libbpf's warnings, less the kernel's answer to creating the clsact qdisc
 * when it is there already, which is not an error */
static int libbpf_print(enum libbpf_print_level level, const char* fmt, va_list ap)
{
    if (level == LIBBPF_DEBUG || strstr(fmt, "Kernel error message") != NULL)
        return 0;
    return vfprintf(stderr, fmt, ap);
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static int pin_path(char* buf, size_t len, const char* dir, const char* name)
{
    int n = snprintf(buf, len, "%s/%s", dir, name);
    return n > 0 && (size_t)n < len ? 0 : -1;
}

/* bpffs at /sys/fs/bpf, mounting it when the container has none */
static int ensure_bpffs(const char* dir)
{
    struct statfs st;
    if (statfs("/sys/fs/bpf", &st) == 0 && st.f_type == BPF_FS_MAGIC)
        goto mkdir;
    if (mount("bpf", "/sys/fs/bpf", "bpf", 0, NULL) < 0) {
        fprintf(stderr, "x3cap: no bpffs at /sys/fs/bpf and cannot mount one: %s\n",
                strerror(errno));
        return -1;
    }
mkdir:
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) {
        fprintf(stderr, "x3cap: mkdir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    return 0;
}

/* Bytes before the IP header on the interface, from its ARPHRD type */
static int l2_len(const char* ifname)
{
    char path[128];
    int  type = -1;
    snprintf(path, sizeof(path), "/sys/class/net/%s/type", ifname);
    FILE* f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &type) != 1)
            type = -1;
        fclose(f);
    }
    switch (type) {
    case 1:   /* ARPHRD_ETHER */
    case 772: /* ARPHRD_LOOPBACK */
        return ETH_HLEN;
    case 65534: /* ARPHRD_NONE: tun, wireguard */
        return 0;
    default:
        fprintf(stderr, "x3cap: %s: unsupported link type %d\n", ifname, type);
        return -1;
    }
}

static int tc_attach(int ifindex, enum bpf_tc_attach_point ap, int prog_fd)
{
    LIBBPF_OPTS(bpf_tc_hook, hook, .ifindex = ifindex, .attach_point = ap);
    LIBBPF_OPTS(bpf_tc_opts, opts, .handle = TC_HANDLE, .priority = TC_PRIORITY,
                .prog_fd = prog_fd, .flags = BPF_TC_F_REPLACE);

    int rc = bpf_tc_hook_create(&hook);
    if (rc && rc != -EEXIST)
        return rc;
    return bpf_tc_attach(&hook, &opts);
}

static void tc_detach(int ifindex, enum bpf_tc_attach_point ap)
{
    LIBBPF_OPTS(bpf_tc_hook, hook, .ifindex = ifindex, .attach_point = ap);
    LIBBPF_OPTS(bpf_tc_opts, opts, .handle = TC_HANDLE, .priority = TC_PRIORITY);
    /* The clsact qdisc stays: other programs may have filters on it */
    bpf_tc_detach(&hook, &opts);
}

/* --- The event loop ------------------------------------------------------ */

/* The watches, by fd: epoll hands back data.ptr only */
static struct watch* watch_of(int fd);
static int           watch_set(int fd, struct watch* w);

int loop_mod(int fd, uint32_t ev, int kind, void* ptr)
{
    (void)kind;
    (void)ptr;
    struct watch* w = watch_of(fd);
    if (!w)
        return -1;
    struct epoll_event e = {.events = ev, .data.ptr = w};
    return epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &e);
}

void loop_del(int fd)
{
    struct watch* w = watch_of(fd);
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    if (w)
        watch_set(fd, NULL);
    free(w);
}

/* epoll keeps no fd -> data lookup of its own; a table indexed by fd does */
static struct watch** watches;
static size_t         nwatches;

static struct watch* watch_of(int fd)
{
    return fd >= 0 && (size_t)fd < nwatches ? watches[fd] : NULL;
}

static int watch_set(int fd, struct watch* w)
{
    if ((size_t)fd >= nwatches) {
        size_t         n = nwatches ? nwatches : 256;
        while (n <= (size_t)fd)
            n *= 2;
        struct watch** t = realloc(watches, n * sizeof(*t));
        if (!t)
            return -1;
        memset(t + nwatches, 0, (n - nwatches) * sizeof(*t));
        watches  = t;
        nwatches = n;
    }
    watches[fd] = w;
    return 0;
}

int loop_add(int fd, uint32_t ev, int kind, void* ptr)
{
    struct watch* w = malloc(sizeof(*w));
    if (!w)
        return -1;
    w->kind              = kind;
    w->ptr               = ptr;
    struct epoll_event e = {.events = ev, .data.ptr = w};
    if (watch_set(fd, w) < 0 || epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &e) < 0) {
        watch_set(fd, NULL);
        free(w);
        return -1;
    }
    return 0;
}

/* --- Endpoint groups ----------------------------------------------------- */

static bool key_local(const struct x3_key* k)
{
    struct ifaddrs *ifa, *i;
    bool            local = false;
    if (getifaddrs(&ifa) < 0)
        return true;
    for (i = ifa; i && !local; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != k->family)
            continue;
        if (k->family == AF_INET)
            local = memcmp(&((struct sockaddr_in*)i->ifa_addr)->sin_addr, k->addr, 4) == 0;
        else
            local = memcmp(&((struct sockaddr_in6*)i->ifa_addr)->sin6_addr, k->addr, 16) == 0;
    }
    freeifaddrs(ifa);
    return local;
}

static int group_sync(int gi)
{
    struct group*    g = &groups[gi];
    struct x3_target v = {.handle = (uint32_t)gi, .scope = X3_UNIDIRECTIONAL, .flags = g->flags};
    for (int k = 0; k < g->ntasks; k++)
        if (tasks[g->tasks[k]].scope == X3_BIDIRECTIONAL)
            v.scope = X3_BIDIRECTIONAL;
    if (bpf_map_update_elem(targets_fd, &g->key, &v, BPF_ANY)) {
        fprintf(stderr, "x3cap: target map: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Task ti onto the group of its endpoint, made if there is none */
int group_attach(int ti)
{
    struct task* t    = &tasks[ti];
    int          gi   = -1, fresh = -1;
    for (int i = 0; i < MAX_TASKS && gi < 0; i++) {
        if (groups[i].used && memcmp(&groups[i].key, &t->key, sizeof(t->key)) == 0)
            gi = i;
        else if (!groups[i].used && fresh < 0)
            fresh = i;
    }
    if (gi < 0) {
        if (fresh < 0)
            return -1;
        gi = fresh;
        memset(&groups[gi], 0, sizeof(groups[gi]));
        groups[gi].used  = true;
        groups[gi].key   = t->key;
        groups[gi].flags = key_local(&t->key) ? 0 : X3_REMOTE;
    }
    struct group* g = &groups[gi];
    if (g->ntasks == KEY_TASKS) {
        if (g->ntasks == 0)
            g->used = false;
        return -1;
    }
    g->tasks[g->ntasks++] = ti;
    t->group              = gi;
    if (group_sync(gi) < 0) {
        group_detach(ti);
        return -1;
    }
    return 0;
}

void group_detach(int ti)
{
    struct task*  t = &tasks[ti];
    struct group* g = &groups[t->group];
    if (!g->used)
        return;
    for (int k = 0; k < g->ntasks; k++) {
        if (g->tasks[k] == ti) {
            g->tasks[k] = g->tasks[--g->ntasks];
            break;
        }
    }
    if (g->ntasks == 0) {
        bpf_map_delete_elem(targets_fd, &g->key);
        g->used = false;
    } else {
        group_sync(t->group);
    }
}

/* --- run ------------------------------------------------------------------ */

static int on_ring(void* ctx, void* data, size_t len)
{
    (void)ctx;
    events++;
    x3_deliver(data, len);
    return 0;
}

static int cmd_run(char** ifnames, int nif, const char* t3, const char* dir)
{
    char                path[256];
    struct x3_kern_bpf* skel = NULL;
    struct ring_buffer* rb   = NULL;
    int                 ifindex[MAX_IFACES];
    int                 attached = 0;
    int                 rc       = 1;
    int                 l2       = -1;
    int                 lfd = -1, tfd = -1;

    for (int i = 0; i < nif; i++) {
        ifindex[i] = (int)if_nametoindex(ifnames[i]);
        if (!ifindex[i]) {
            fprintf(stderr, "x3cap: no interface %s\n", ifnames[i]);
            return 1;
        }
        int l = l2_len(ifnames[i]);
        if (l < 0)
            return 1;
        if (l2 >= 0 && l != l2) {
            fprintf(stderr, "x3cap: %s: link-layer header of %d bytes, not %d\n", ifnames[i], l, l2);
            return 1;
        }
        l2 = l;
    }
    if (ensure_bpffs(dir) < 0)
        return 1;

    tasks  = calloc(MAX_TASKS, sizeof(*tasks));
    groups = calloc(MAX_TASKS, sizeof(*groups));
    if (!tasks || !groups)
        return 1;
    for (int i = 0; i < MAX_DESTS; i++)
        dests[i].fd = -1;

    /* Pins left by a run that did not exit cleanly would keep its targets */
    for (size_t i = 0; i < sizeof(map_names) / sizeof(*map_names); i++)
        if (pin_path(path, sizeof(path), dir, map_names[i]) == 0)
            unlink(path);

    skel = x3_kern_bpf__open();
    if (!skel) {
        fprintf(stderr, "x3cap: open: %s\n", strerror(errno));
        return 1;
    }
    skel->rodata->x3_l2_len = (__u32)l2;
    if (x3_kern_bpf__load(skel)) {
        fprintf(stderr, "x3cap: load failed\n");
        goto out;
    }
    targets_fd = bpf_map__fd(skel->maps.x3_targets);

    struct bpf_map* maps[] = {skel->maps.x3_targets, skel->maps.x3_events,
                              skel->maps.x3_stats};
    for (size_t i = 0; i < sizeof(maps) / sizeof(*maps); i++) {
        if (pin_path(path, sizeof(path), dir, map_names[i]) < 0
            || bpf_map__pin(maps[i], path)) {
            fprintf(stderr, "x3cap: pin %s failed\n", map_names[i]);
            goto out;
        }
    }

    for (; attached < nif; attached++) {
        if (tc_attach(ifindex[attached], BPF_TC_INGRESS, bpf_program__fd(skel->progs.x3_ingress))
            || tc_attach(ifindex[attached], BPF_TC_EGRESS, bpf_program__fd(skel->progs.x3_egress))) {
            fprintf(stderr, "x3cap: attach to %s failed\n", ifnames[attached]);
            tc_detach(ifindex[attached], BPF_TC_INGRESS);
            goto out;
        }
    }

    rb = ring_buffer__new(bpf_map__fd(skel->maps.x3_events), on_ring, NULL, NULL);
    if (!rb) {
        fprintf(stderr, "x3cap: ring buffer: %s\n", strerror(errno));
        goto out;
    }

    epfd = epoll_create1(EPOLL_CLOEXEC);
    lfd  = t3_listen(t3);
    tfd  = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (epfd < 0 || lfd < 0 || tfd < 0)
        goto out;
    struct itimerspec its = {.it_interval = {1, 0}, .it_value = {1, 0}};
    timerfd_settime(tfd, 0, &its, NULL);
    static int kind_timer = 0;
    if (loop_add(ring_buffer__epoll_fd(rb), EPOLLIN, LOOP_RING, NULL) < 0
        || loop_add(lfd, EPOLLIN, LOOP_T3_LISTEN, NULL) < 0
        || loop_add(tfd, EPOLLIN, 0, &kind_timer) < 0) {
        fprintf(stderr, "x3cap: epoll: %s\n", strerror(errno));
        goto out;
    }
    x3_clock_sync();

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    printf("x3cap: attached to");
    for (int i = 0; i < nif; i++)
        printf(" %s", ifnames[i]);
    printf(" (l2 %d), maps in %s, NE %s\n", l2, dir, ne_id ? ne_id : "any");
    fflush(stdout);

    while (!stop) {
        struct epoll_event ev[64];
        int                n = epoll_wait(epfd, ev, 64, 1000);
        if (n < 0 && errno != EINTR) {
            fprintf(stderr, "x3cap: epoll_wait: %s\n", strerror(errno));
            goto out;
        }
        for (int i = 0; i < n; i++) {
            struct watch* w = ev[i].data.ptr;
            switch (w->kind) {
            case LOOP_RING:
                ring_buffer__consume(rb);
                break;
            case LOOP_T3_LISTEN:
                t3_accept(lfd);
                break;
            case LOOP_T3_CONN:
                t3_conn_event(w->ptr, ev[i].events);
                break;
            case LOOP_DEST:
                x3_dest_event(w->ptr, ev[i].events);
                break;
            default: {
                uint64_t ticks;
                if (read(tfd, &ticks, sizeof(ticks)) > 0)
                    x3_timer(time(NULL));
            }
            }
        }
    }
    rc = 0;

out:
    /* Detach and unpin: no target outlives the process */
    for (int i = 0; i < attached; i++) {
        tc_detach(ifindex[i], BPF_TC_EGRESS);
        tc_detach(ifindex[i], BPF_TC_INGRESS);
    }
    for (size_t i = 0; i < sizeof(map_names) / sizeof(*map_names); i++)
        if (pin_path(path, sizeof(path), dir, map_names[i]) == 0)
            unlink(path);
    ring_buffer__free(rb);
    x3_kern_bpf__destroy(skel);
    printf("x3cap: detached, %llu packets captured\n", events);
    for (int i = 0; i < MAX_DESTS; i++)
        if (dests[i].used)
            printf("x3cap: destination %s: %llu PDUs sent, %llu dropped, %llu connections\n",
                   dests[i].did, dests[i].sent, dests[i].dropped, dests[i].connects);
    return rc;
}

/* --- list, stats ---------------------------------------------------------- */

static int open_map(const char* dir, const char* name)
{
    char path[256];
    if (pin_path(path, sizeof(path), dir, name) < 0)
        return -1;
    int fd = bpf_obj_get(path);
    if (fd < 0)
        fprintf(stderr, "x3cap: %s: %s (is \"x3cap run\" up?)\n", path, strerror(errno));
    return fd;
}

static int cmd_list(const char* dir)
{
    struct x3_key    key, next;
    struct x3_target val;
    char             a[INET6_ADDRSTRLEN];
    int              fd = open_map(dir, "x3_targets");

    if (fd < 0)
        return 1;
    void* prev = NULL;
    while (bpf_map_get_next_key(fd, prev, &next) == 0) {
        if (bpf_map_lookup_elem(fd, &next, &val) == 0) {
            inet_ntop(next.family == AF_INET ? AF_INET : AF_INET6, next.addr, a, sizeof(a));
            printf("[%s]:%u handle %u %s%s\n", a, ntohs(next.port), val.handle,
                   val.scope == X3_BIDIRECTIONAL ? "bi" : "uni",
                   val.flags & X3_REMOTE ? " remote" : "");
        }
        key  = next;
        prev = &key;
    }
    return 0;
}

static int cmd_stats(const char* dir)
{
    static const char* const names[X3_STAT_MAX] = {"captured", "dropped", "truncated"};
    int                      ncpu               = libbpf_num_possible_cpus();
    int                      fd                 = open_map(dir, "x3_stats");

    if (fd < 0 || ncpu <= 0)
        return 1;
    __u64* v = calloc((size_t)ncpu, sizeof(*v));
    if (!v)
        return 1;
    for (__u32 i = 0; i < X3_STAT_MAX; i++) {
        unsigned long long sum = 0;
        if (bpf_map_lookup_elem(fd, &i, v) == 0)
            for (int c = 0; c < ncpu; c++)
                sum += v[c];
        printf("%s %llu\n", names[i], sum);
    }
    free(v);
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: x3cap run -i IFACE [-i IFACE ...] -t [ADDR:]PORT [-n NEID] [-d DIR] [-v]\n"
            "       x3cap list [-d DIR]\n"
            "       x3cap stats [-d DIR]\n"
            "DIR defaults to " DEFAULT_DIR "\n");
}

int main(int argc, char** argv)
{
    const char* dir = DEFAULT_DIR;
    const char* t3  = NULL;
    char*       ifnames[MAX_IFACES];
    int         nif = 0;
    int         opt;

    if (argc < 2) {
        usage();
        return 2;
    }
    const char* cmd = argv[1];
    optind          = 2;
    while ((opt = getopt(argc, argv, "+i:t:n:d:v")) != -1) {
        switch (opt) {
        case 'i':
            if (nif == MAX_IFACES) {
                fprintf(stderr, "x3cap: at most %d interfaces\n", MAX_IFACES);
                return 2;
            }
            ifnames[nif++] = optarg;
            break;
        case 't':
            t3 = optarg;
            break;
        case 'n':
            ne_id = optarg;
            break;
        case 'd':
            dir = optarg;
            break;
        case 'v':
            verbose = true;
            break;
        default:
            usage();
            return 2;
        }
    }
    if (optind != argc) {
        usage();
        return 2;
    }

    libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
    libbpf_set_print(libbpf_print);
    if (strcmp(cmd, "run") == 0 && nif > 0 && t3) {
        xmlInitParser();
        return cmd_run(ifnames, nif, t3, dir);
    }
    if (strcmp(cmd, "list") == 0)
        return cmd_list(dir);
    if (strcmp(cmd, "stats") == 0)
        return cmd_stats(dir);
    usage();
    return 2;
}
