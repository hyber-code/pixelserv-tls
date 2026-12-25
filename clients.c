#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
# include <linux/netlink.h>
# include <linux/rtnetlink.h>
# include <linux/neighbour.h>
#endif

#include "certs.h"
#include "clients.h"
#include "logger.h"
#include "util.h"
#include "oui_table.h"

#define MAX_CLIENTS   512     /* addresses remembered; with IPv6 privacy addresses one device uses several */
#define NAME_LEN      64
#define VENDOR_LEN    32
#define DAYS          7
#define HOURS         24
#define MAX_NEIGH     1024
#define MAX_SHOWN     15      /* devices in the "needs attention" list */
#define RESOLVE_PER_TICK 4
#define NOTRUST_MIN   5       /* handshake failures before a device can be called "does not trust the CA" */
#define DEFAULT_LIST_MIN 500  /* failed handshakes in 7 days before a device is put on the list (-F) */
#define SERVED_SHARE  20      /* "hardly ever served": fewer than 1 served request per 20 failures */

typedef struct {
    unsigned char addr[16];
    time_t first, last;
    unsigned char mac[6];
    unsigned char has_mac;
    unsigned char name_state;        /* 0 not yet resolved, 1 resolved, 2 failed: try again later */
    time_t name_try;
    char name[NAME_LEN];
    char vendor[VENDOR_LEN];
    unsigned day_head;               /* day number (UTC) of the newest day bucket, 0 = none */
    unsigned day_cnt[DAYS][CL_EVENTS];
    unsigned hour_head;
    unsigned short hour_ok[HOURS], hour_fail[HOURS], hour_app[HOURS];
    unsigned long long unexpected;   /* failed handshakes since the last reset that were not app telemetry */
} client_t;

static void weekly_report(void);
static pthread_mutex_t cl_lock = PTHREAD_MUTEX_INITIALIZER;
static client_t *tbl;
static int tbl_n;
static unsigned list_min = DEFAULT_LIST_MIN;
void clients_set_threshold(int n) { if (n > 0) list_min = (unsigned)n; }
static char dir_path[PIXELSERV_MAX_PATH];
static char leases_path[PIXELSERV_MAX_PATH];
static time_t leases_mtime;
static time_t last_report;
static int dirty;

typedef struct { unsigned char addr[16]; unsigned char mac[6]; char name[NAME_LEN]; } neigh_t;
static neigh_t *neigh, *leases;
static int neigh_n, leases_n;

#define MAX_IGNORE 128
static char ignore_keys[MAX_IGNORE][48];
static int ignore_n;

/* ---- addresses ---------------------------------------------------------------- */

static void addr_text(const unsigned char a[16], char *out, size_t n)
{
    static const unsigned char v4prefix[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
    if (!memcmp(a, v4prefix, 12))
        inet_ntop(AF_INET, a + 12, out, n);
    else
        inet_ntop(AF_INET6, a, out, n);
}

static int text_addr(const char *s, unsigned char out[16])
{
    struct in_addr v4;
    if (inet_pton(AF_INET, s, &v4) == 1) {
        memset(out, 0, 10);
        out[10] = out[11] = 0xff;
        memcpy(out + 12, &v4, 4);
        return 1;
    }
    return inet_pton(AF_INET6, s, out) == 1;
}

void client_addr_from_fd(int fd, unsigned char addr[16])
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof ss;

    memset(addr, 0, 16);
    if (fd < 0 || getpeername(fd, (struct sockaddr *)&ss, &len) != 0)
        return;
    if (ss.ss_family == AF_INET) {
        addr[10] = addr[11] = 0xff;
        memcpy(addr + 12, &((struct sockaddr_in *)&ss)->sin_addr, 4);
    } else if (ss.ss_family == AF_INET6) {
        memcpy(addr, &((struct sockaddr_in6 *)&ss)->sin6_addr, 16);
    }
}

static int mac_text_parse(const char *s, unsigned char mac[6])
{
    unsigned int m[6];
    char tail;
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%c", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &tail) != 6)
        return 0;
    for (int i = 0; i < 6; i++) mac[i] = (unsigned char)m[i];
    return 1;
}

static void mac_text(const unsigned char mac[6], char *out)
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* ---- vendors ------------------------------------------------------------------- */

static int cmp_u32(const void *a, const void *b)
{
    unsigned int x = *(const unsigned int *)a >> 8, y = *(const unsigned int *)b >> 8;
    return x < y ? -1 : x > y;
}

/* optional complete list: oui.txt next to the certificates, in the IEEE (oui.txt), Wireshark
   (manuf) or plain "AABBCC Vendor" format */
/* oui.txt (IEEE list or Wireshark manuf file) is read into memory once, and again only when it
   changes: scanning a file of several MB for every device would hold the device lock for long. */
typedef struct { unsigned key; unsigned off; } oui_ent;
static oui_ent *oui_tbl;
static char *oui_names;
static size_t oui_n;
static time_t oui_mtime;

static int cmp_oui(const void *a, const void *b)
{
    unsigned x = ((const oui_ent *)a)->key, y = ((const oui_ent *)b)->key;
    return x < y ? -1 : x > y;
}

static void oui_file_load(const char *path, time_t mtime)
{
    char line[256];
    size_t cap = 0, pool_len = 0, pool_cap = 0, n = 0;
    oui_ent *t = NULL;
    char *pool = NULL;
    FILE *fp = fopen(path, "r");

    oui_mtime = mtime;
    if (!fp)
        return;
    while (fgets(line, sizeof line, fp)) {
        char hex[8];
        int h = 0;
        const char *p = line;
        size_t len;
        if (*p == '#' || *p == ' ' || *p == '\t')
            continue;
        for (; *p && !isspace((unsigned char)*p) && h < 7; p++)
            if (isxdigit((unsigned char)*p))
                hex[h++] = (char)toupper((unsigned char)*p);
            else if (*p != ':' && *p != '-')
                break;
        hex[h] = '\0';
        if (h != 6 || *p == '/')
            continue;
        p += strspn(p, " \t");
        if (!strncmp(p, "(hex)", 5) || !strncmp(p, "(base 16)", 9))
            p += strcspn(p, ")") + 1, p += strspn(p, " \t");
        len = strcspn(p, "\t\r\n");
        if (len == 0)
            continue;
        if (len >= VENDOR_LEN)
            len = VENDOR_LEN - 1;
        if (n == cap) {
            oui_ent *nt = realloc(t, (cap = cap ? cap * 2 : 4096) * sizeof *t);
            if (!nt) break;
            t = nt;
        }
        if (pool_len + len + 1 > pool_cap) {
            char *np = realloc(pool, pool_cap = (pool_cap ? pool_cap * 2 : 65536) + len + 1);
            if (!np) break;
            pool = np;
        }
        t[n].key = (unsigned)strtoul(hex, NULL, 16) << 8;
        t[n].off = (unsigned)pool_len;
        memcpy(pool + pool_len, p, len);
        pool[pool_len + len] = '\0';
        pool_len += len + 1;
        n++;
    }
    fclose(fp);
    if (n)
        qsort(t, n, sizeof *t, cmp_oui);
    free(oui_tbl);
    free(oui_names);
    oui_tbl = t;
    oui_names = pool;
    oui_n = n;
    log_msg(LGG_NOTICE, "%s: %u maker prefixes", path, (unsigned)n);
}

static int vendor_from_file(const unsigned char mac[6], char *out, size_t n)
{
    char path[PIXELSERV_MAX_PATH];
    struct stat st;
    oui_ent want = { 0, 0 }, *hit;

    if (snprintf(path, sizeof path, "%s/oui.txt", dir_path) >= (int)sizeof path || stat(path, &st) != 0)
        return 0;
    if (st.st_mtime != oui_mtime)
        oui_file_load(path, st.st_mtime);
    if (!oui_n)
        return 0;
    want.key = ((unsigned)mac[0] << 24) | ((unsigned)mac[1] << 16) | ((unsigned)mac[2] << 8);
    if (!(hit = bsearch(&want, oui_tbl, oui_n, sizeof *oui_tbl, cmp_oui)))
        return 0;
    snprintf(out, n, "%s", oui_names + hit->off);
    return out[0] != '\0';
}

static void vendor_lookup(const unsigned char mac[6], char *out, size_t n)
{
    unsigned int key = ((unsigned)mac[0] << 24) | ((unsigned)mac[1] << 16) | ((unsigned)mac[2] << 8);
    const unsigned int *hit;

    if (mac[0] & 0x02) {      /* locally administered: phones and PCs make these up to hide who they are */
        snprintf(out, n, "Private address");
        return;
    }
    hit = bsearch(&key, oui_prefixes, sizeof oui_prefixes / sizeof oui_prefixes[0], sizeof oui_prefixes[0], cmp_u32);
    if (hit) {
        snprintf(out, n, "%s", oui_vendors[*hit & 0xff]);
        return;
    }
    if (!vendor_from_file(mac, out, n))
        snprintf(out, n, "%02X:%02X:%02X", mac[0], mac[1], mac[2]);
}

/* ---- buckets ---------------------------------------------------------------------- */

static unsigned *day_bucket(client_t *c, unsigned day)
{
    if (c->day_head == 0 || day > c->day_head + DAYS) {
        memset(c->day_cnt, 0, sizeof c->day_cnt);
        c->day_head = day;
    } else if (day > c->day_head) {
        for (unsigned d = c->day_head + 1; d <= day; d++)
            memset(c->day_cnt[d % DAYS], 0, sizeof c->day_cnt[0]);
        c->day_head = day;
    }
    return c->day_cnt[day % DAYS];
}

static void hour_add(client_t *c, unsigned hour, unsigned ok, unsigned fail, unsigned app)
{
    unsigned v;
    if (c->hour_head == 0 || hour > c->hour_head + HOURS) {
        memset(c->hour_ok, 0, sizeof c->hour_ok);
        memset(c->hour_fail, 0, sizeof c->hour_fail);
        memset(c->hour_app, 0, sizeof c->hour_app);
        c->hour_head = hour;
    } else if (hour > c->hour_head) {
        for (unsigned h = c->hour_head + 1; h <= hour; h++)
            c->hour_ok[h % HOURS] = c->hour_fail[h % HOURS] = c->hour_app[h % HOURS] = 0;
        c->hour_head = hour;
    }
    v = c->hour_ok[hour % HOURS] + ok;
    c->hour_ok[hour % HOURS] = v > 65535 ? 65535 : v;
    v = c->hour_fail[hour % HOURS] + fail;
    c->hour_fail[hour % HOURS] = v > 65535 ? 65535 : v;
    v = c->hour_app[hour % HOURS] + app;
    c->hour_app[hour % HOURS] = v > 65535 ? 65535 : v;
}

/* caller holds cl_lock */
static client_t *find_client(const unsigned char addr[16], time_t now, int create)
{
    static int last_idx;
    int i, oldest = 0;

    if (last_idx < tbl_n && !memcmp(tbl[last_idx].addr, addr, 16))
        return &tbl[last_idx];
    for (i = 0; i < tbl_n; i++)
        if (!memcmp(tbl[i].addr, addr, 16))
            return &tbl[last_idx = i];
    if (!create || !tbl)
        return NULL;
    if (tbl_n < MAX_CLIENTS) {
        i = tbl_n++;
    } else {            /* full: the address that has been quiet longest makes room */
        for (i = 1; i < tbl_n; i++)
            if (tbl[i].last < tbl[oldest].last)
                oldest = i;
        i = oldest;
    }
    memset(&tbl[i], 0, sizeof tbl[i]);
    memcpy(tbl[i].addr, addr, 16);
    tbl[i].first = tbl[i].last = now;
    return &tbl[last_idx = i];
}

void clients_record(const unsigned char addr[16], client_event ev)
{
    time_t now = time(NULL);
    client_t *c;

    pthread_mutex_lock(&cl_lock);
    if ((c = find_client(addr, now, 1)) != NULL) {
        c->last = now;
        day_bucket(c, (unsigned)(now / 86400))[ev]++;
        if (ev == CL_OK || ev >= CL_FAIL_CA)
            hour_add(c, (unsigned)(now / 3600), ev == CL_OK, ev != CL_OK && ev != CL_FAIL_APP, ev == CL_FAIL_APP);
        dirty = 1;
    }
    pthread_mutex_unlock(&cl_lock);
}

void clients_note_unexpected(const unsigned char addr[16])
{
    client_t *c;
    pthread_mutex_lock(&cl_lock);
    if ((c = find_client(addr, time(NULL), 1)) != NULL) { c->unexpected++; dirty = 1; }
    pthread_mutex_unlock(&cl_lock);
}

/* ---- ignore list --------------------------------------------------------------------- */

static void ignore_path(char *out, size_t n) { snprintf(out, n, "%s/clients.ignore", dir_path); }

static void ignore_load(void)
{
    char path[PIXELSERV_MAX_PATH], line[128];
    FILE *fp;

    ignore_n = 0;
    ignore_path(path, sizeof path);
    if (!(fp = fopen(path, "r")))
        return;
    while (fgets(line, sizeof line, fp) && ignore_n < MAX_IGNORE) {
        char *p = line, *e;
        if ((e = strchr(p, '#'))) *e = '\0';
        p += strspn(p, " \t");
        e = p + strlen(p);
        while (e > p && isspace((unsigned char)e[-1])) *--e = '\0';
        if (*p) {
            snprintf(ignore_keys[ignore_n], sizeof ignore_keys[0], "%s", p);
            ignore_n++;
        }
    }
    fclose(fp);
}

static void ignore_store(void)
{
    char path[PIXELSERV_MAX_PATH], tmp[PIXELSERV_MAX_PATH];
    FILE *fp;
    int i;

    ignore_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(fp = fopen(tmp, "w")))
        return;
    fprintf(fp, "# Devices to leave out of the \"needs attention\" list: a MAC address, an IP address or part of a name.\n"
                "# One per line. The statistics page adds and removes lines here when you press Ignore.\n");
    for (i = 0; i < ignore_n; i++)
        fprintf(fp, "%s\n", ignore_keys[i]);
    if (fclose(fp) == 0)
        rename(tmp, path);
    else
        unlink(tmp);
}

static int is_ignored(const char *mac, const char *ip, const char *name)
{
    for (int i = 0; i < ignore_n; i++) {
        const char *k = ignore_keys[i];
        if ((mac[0] && !strcasecmp(k, mac)) || !strcasecmp(k, ip) || (name[0] && strcasestr(name, k)))
            return 1;
    }
    return 0;
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else
            *o++ = *s;
    }
    *o = '\0';
}

int clients_ignore_request(const char *path, const char *stats_url)
{
    size_t n = strlen(stats_url);
    int add;
    char key[48], tok[40];
    const char *p, *k;
    size_t len;

    if (strncmp(path, stats_url, n))
        return 0;
    p = path + n;
    if (!strncmp(p, "?ignore=", 8)) { add = 1; p += 8; }
    else if (!strncmp(p, "?unignore=", 10)) { add = 0; p += 10; }
    else return 0;
    if (!(k = strstr(p, "&k=")))
        return 0;
    len = k - p;
    if (len == 0 || len >= sizeof key)
        return 0;
    memcpy(key, p, len);
    key[len] = '\0';
    snprintf(tok, sizeof tok, "%s", k + 3);
    url_decode(key);
    if (!stats_token_ok(tok) || strpbrk(key, "\r\n#"))
        return 0;

    pthread_mutex_lock(&cl_lock);
    if (add) {
        int i;
        for (i = 0; i < ignore_n; i++)
            if (!strcasecmp(ignore_keys[i], key))
                break;
        if (i == ignore_n && ignore_n < MAX_IGNORE)
            snprintf(ignore_keys[ignore_n++], sizeof ignore_keys[0], "%s", key);
    } else {
        for (int i = 0; i < ignore_n; i++)
            if (!strcasecmp(ignore_keys[i], key)) {
                memmove(ignore_keys[i], ignore_keys[i + 1], (size_t)(ignore_n - i - 1) * sizeof ignore_keys[0]);
                ignore_n--;
                break;
            }
    }
    ignore_store();
    pthread_mutex_unlock(&cl_lock);
    return 1;
}

/* ---- persistence --------------------------------------------------------------------- */

void clients_save(const char *dir)
{
    char path[PIXELSERV_MAX_PATH], tmp[PIXELSERV_MAX_PATH], ip[INET6_ADDRSTRLEN], mac[18], name[NAME_LEN];
    FILE *fp;
    int i, j;
    unsigned d, h;

    if (!dir || !tbl)
        return;
    snprintf(path, sizeof path, "%s/clients.dat", dir);
    snprintf(tmp, sizeof tmp, "%s/clients.dat.tmp", dir);
    pthread_mutex_lock(&cl_lock);
    if (!(fp = fopen(tmp, "w"))) {
        pthread_mutex_unlock(&cl_lock);
        return;
    }
    fprintf(fp, "pixelserv-clients 2\nreport %ld\n", (long)last_report);
    for (i = 0; i < tbl_n; i++) {
        client_t *c = &tbl[i];
        addr_text(c->addr, ip, sizeof ip);
        if (c->has_mac) mac_text(c->mac, mac); else strcpy(mac, "-");
        snprintf(name, sizeof name, "%s", c->name[0] ? c->name : "-");
        for (j = 0; name[j]; j++) if (isspace((unsigned char)name[j])) name[j] = '_';
        fprintf(fp, "C %s %ld %ld %s %s\n", ip, (long)c->first, (long)c->last, mac, name);
        if (c->day_head)
            for (d = c->day_head >= DAYS ? c->day_head - DAYS + 1 : 1; d <= c->day_head; d++) {
                unsigned *b = c->day_cnt[d % DAYS], sum = 0;
                for (j = 0; j < CL_EVENTS; j++) sum += b[j];
                if (!sum) continue;
                fprintf(fp, "D %u", d);
                for (j = 0; j < CL_EVENTS; j++) fprintf(fp, " %u", b[j]);
                fprintf(fp, "\n");
            }
        if (c->hour_head)
            for (h = c->hour_head >= HOURS ? c->hour_head - HOURS + 1 : 1; h <= c->hour_head; h++)
                if (c->hour_ok[h % HOURS] || c->hour_fail[h % HOURS] || c->hour_app[h % HOURS])
                    fprintf(fp, "H %u %u %u %u\n", h, c->hour_ok[h % HOURS], c->hour_fail[h % HOURS], c->hour_app[h % HOURS]);
        if (c->unexpected)
            fprintf(fp, "T %llu\n", c->unexpected);
    }
    dirty = 0;
    pthread_mutex_unlock(&cl_lock);
    if (fclose(fp) == 0)
        rename(tmp, path);
    else
        unlink(tmp);
}

static void clients_load(void)
{
    char path[PIXELSERV_MAX_PATH], line[256], ip[INET6_ADDRSTRLEN + 2], mac[32], name[NAME_LEN + 2];
    FILE *fp;
    client_t *cur = NULL;
    time_t now = time(NULL);
    long first, last;
    unsigned nowd = (unsigned)(now / 86400), nowh = (unsigned)(now / 3600);

    snprintf(path, sizeof path, "%s/clients.dat", dir_path);
    if (!(fp = fopen(path, "r")))
        return;
    if (!fgets(line, sizeof line, fp) || (strncmp(line, "pixelserv-clients 1", 19) && strncmp(line, "pixelserv-clients 2", 19))) {
        fclose(fp);
        return;
    }
    while (fgets(line, sizeof line, fp)) {
        unsigned a, b, v[CL_EVENTS];
        unsigned long long tot;
        long rep;
        if (sscanf(line, "report %ld", &rep) == 1) {
            last_report = (time_t)rep;
        } else if (sscanf(line, "C %46s %ld %ld %31s %64s", ip, &first, &last, mac, name) == 5) {
            unsigned char addr[16];
            cur = NULL;
            if (now - last > (DAYS + 1) * 86400L || !text_addr(ip, addr) || tbl_n >= MAX_CLIENTS)
                continue;
            cur = find_client(addr, now, 1);
            if (!cur)
                continue;
            cur->first = first;
            cur->last = last;
            if (strcmp(mac, "-") && mac_text_parse(mac, cur->mac)) {
                cur->has_mac = 1;
                vendor_lookup(cur->mac, cur->vendor, sizeof cur->vendor);
            }
            if (strcmp(name, "-")) {
                snprintf(cur->name, sizeof cur->name, "%s", name);
                cur->name_state = 1;
            }
        } else if (cur && line[0] == 'D' && sscanf(line, "D %u", &a) == 1) {
            /* version 1 files have one value less per day (no app telemetry count): missing values stay 0 */
            char *p = line + 1, *e;
            int j;
            strtoul(p, &e, 10);
            for (j = 0; j < CL_EVENTS; j++) { v[j] = (unsigned)strtoul(e, &p, 10); if (p == e) v[j] = 0; e = p; }
            if (a + DAYS > nowd && a <= nowd + 1) {
                unsigned *bk = day_bucket(cur, a);
                for (j = 0; j < CL_EVENTS; j++) bk[j] = v[j];
            }
        } else if (cur && line[0] == 'T' && sscanf(line, "T %llu", &tot) == 1) {
            cur->unexpected = tot;
        } else if (cur && line[0] == 'H' && sscanf(line, "H %u %u %u %u", &a, &b, &v[0], &v[1]) >= 3) {
            if (a + HOURS > nowh && a <= nowh + 1) {
                hour_add(cur, a, b, v[0], sscanf(line, "H %u %u %u %u", &a, &b, &v[0], &v[1]) == 4 ? v[1] : 0);
            }
        }
    }
    fclose(fp);
    dirty = 0;
}

/* ---- MAC addresses and names ---------------------------------------------------------- */

#ifdef __linux__
/* The kernel's neighbour table (ARP for IPv4, NDP for IPv6) tells which MAC address an IP has */
static void neigh_refresh(void)
{
    struct { struct nlmsghdr nh; struct ndmsg nd; } req;
    char buf[16384];
    int fd, done = 0, n = 0, r;

    if (!neigh && !(neigh = malloc(MAX_NEIGH * sizeof *neigh)))
        return;
    if ((fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)) < 0)
        return;
    memset(&req, 0, sizeof req);
    req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ndmsg));
    req.nh.nlmsg_type = RTM_GETNEIGH;
    req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.nh.nlmsg_seq = 1;
    req.nd.ndm_family = AF_UNSPEC;
    if (send(fd, &req, req.nh.nlmsg_len, 0) < 0) {
        close(fd);
        return;
    }
    while (!done && (r = (int)recv(fd, buf, sizeof buf, 0)) > 0) {
        struct nlmsghdr *nh = (struct nlmsghdr *)buf;
        unsigned rl = (unsigned)r;
        for (; NLMSG_OK(nh, rl); nh = NLMSG_NEXT(nh, rl)) {
            struct ndmsg *nd;
            struct rtattr *rta;
            int alen;
            const unsigned char *dst = NULL, *ll = NULL;
            int dstlen = 0;

            if (nh->nlmsg_type == NLMSG_DONE || nh->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
            if (nh->nlmsg_type != RTM_NEWNEIGH || n >= MAX_NEIGH)
                continue;
            nd = NLMSG_DATA(nh);
            if ((nd->ndm_family != AF_INET && nd->ndm_family != AF_INET6)
                || (nd->ndm_state & (NUD_FAILED | NUD_INCOMPLETE)))
                continue;
            alen = (int)nh->nlmsg_len - (int)NLMSG_LENGTH(sizeof *nd);
            for (rta = (struct rtattr *)((char *)nd + NLMSG_ALIGN(sizeof *nd)); RTA_OK(rta, alen); rta = RTA_NEXT(rta, alen)) {
                if (rta->rta_type == NDA_DST) { dst = RTA_DATA(rta); dstlen = (int)RTA_PAYLOAD(rta); }
                else if (rta->rta_type == NDA_LLADDR && RTA_PAYLOAD(rta) == 6) ll = RTA_DATA(rta);
            }
            if (!dst || !ll || (dstlen != 4 && dstlen != 16) || !(ll[0] | ll[1] | ll[2] | ll[3] | ll[4] | ll[5]))
                continue;
            memset(&neigh[n], 0, sizeof neigh[n]);
            if (dstlen == 4) { neigh[n].addr[10] = neigh[n].addr[11] = 0xff; memcpy(neigh[n].addr + 12, dst, 4); }
            else memcpy(neigh[n].addr, dst, 16);
            memcpy(neigh[n].mac, ll, 6);
            n++;
        }
    }
    close(fd);
    neigh_n = n;
}
#else
static void neigh_refresh(void) {}
#endif

static const char *const lease_candidates[] = {
    "/etc/pihole/dhcp.leases", "/var/lib/misc/dnsmasq.leases", "/var/lib/dnsmasq/dnsmasq.leases",
    "/tmp/dhcp.leases", NULL
};

/* dnsmasq / Pi-hole lease file: "expiry mac ip hostname clientid" */
static void leases_refresh(void)
{
    struct stat st;
    FILE *fp;
    char line[512];
    int i, n = 0;

    if (!leases_path[0])
        for (i = 0; lease_candidates[i]; i++)
            if (stat(lease_candidates[i], &st) == 0) {
                snprintf(leases_path, sizeof leases_path, "%s", lease_candidates[i]);
                break;
            }
    if (!leases_path[0] || stat(leases_path, &st) != 0 || st.st_mtime == leases_mtime)
        return;
    if (!leases && !(leases = malloc(MAX_NEIGH * sizeof *leases)))
        return;
    if (!(fp = fopen(leases_path, "r")))
        return;
    while (n < MAX_NEIGH && fgets(line, sizeof line, fp)) {
        char exp[24], mac[32], ip[64], host[128] = "";
        if (sscanf(line, "%23s %31s %63s %127s", exp, mac, ip, host) < 3)
            continue;
        memset(&leases[n], 0, sizeof leases[n]);
        if (!text_addr(ip, leases[n].addr) || !mac_text_parse(mac, leases[n].mac))
            continue;
        if (host[0] && strcmp(host, "*"))
            snprintf(leases[n].name, sizeof leases[n].name, "%s", host);
        n++;
    }
    fclose(fp);
    leases_n = n;
    leases_mtime = st.st_mtime;
}

void clients_tick(void)
{
    time_t now = time(NULL);
    unsigned char todo[RESOLVE_PER_TICK][16];
    int ntodo = 0, i, j;

    if (!tbl)
        return;
    neigh_refresh();
    leases_refresh();

    pthread_mutex_lock(&cl_lock);
    for (i = 0; i < tbl_n; i++) {
        client_t *c = &tbl[i];
        for (j = 0; j < neigh_n; j++)
            if (!memcmp(neigh[j].addr, c->addr, 16)) {
                if (!c->has_mac || memcmp(c->mac, neigh[j].mac, 6)) {
                    memcpy(c->mac, neigh[j].mac, 6);
                    c->has_mac = 1;
                    c->vendor[0] = '\0';
                    dirty = 1;
                }
                break;
            }
        for (j = 0; j < leases_n; j++)
            if (!memcmp(leases[j].addr, c->addr, 16)) {
                if (!c->has_mac) {
                    memcpy(c->mac, leases[j].mac, 6);
                    c->has_mac = 1;
                    c->vendor[0] = '\0';
                }
                if (leases[j].name[0] && strcmp(c->name, leases[j].name)) {
                    snprintf(c->name, sizeof c->name, "%s", leases[j].name);
                    c->name_state = 1;
                    dirty = 1;
                }
                break;
            }
        if (c->has_mac && !c->vendor[0])
            vendor_lookup(c->mac, c->vendor, sizeof c->vendor);
        if ((c->name_state == 0 || (c->name_state == 2 && now - c->name_try > 3600)) && ntodo < RESOLVE_PER_TICK
            && now - c->last < DAYS * 86400L) {
            memcpy(todo[ntodo++], c->addr, 16);
            c->name_try = now;
        }
    }
    pthread_mutex_unlock(&cl_lock);

    /* reverse DNS can be slow: do it without holding the lock */
    for (i = 0; i < ntodo; i++) {
        struct sockaddr_storage ss;
        socklen_t sl;
        char host[NI_MAXHOST];
        int rc, ok;
        memset(&ss, 0, sizeof ss);
        if (!memcmp(todo[i], "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12)) {
            struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
            s4->sin_family = AF_INET;
            memcpy(&s4->sin_addr, todo[i] + 12, 4);
            sl = sizeof *s4;
        } else {
            struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
            s6->sin6_family = AF_INET6;
            memcpy(&s6->sin6_addr, todo[i], 16);
            sl = sizeof *s6;
        }
        rc = getnameinfo((struct sockaddr *)&ss, sl, host, sizeof host, NULL, 0, NI_NAMEREQD);
        ok = (rc == 0);
        pthread_mutex_lock(&cl_lock);
        {
            client_t *c = find_client(todo[i], now, 0);
            if (c && c->name_state != 1) {
                if (ok) {
                    snprintf(c->name, sizeof c->name, "%s", host);
                    c->name_state = 1;
                } else
                    c->name_state = 2;
                dirty = 1;
            }
        }
        pthread_mutex_unlock(&cl_lock);
    }
    weekly_report();
}

/* ---- the report ---------------------------------------------------------------------------- */

typedef struct {
    char key[48];
    char addrs[3][INET6_ADDRSTRLEN];
    int n_addr;
    char name[NAME_LEN], vendor[VENDOR_LEN], mac[18];
    time_t last;
    unsigned ok24, fail24, app24, ok7, fail7, app7, http7, ca7, cert7, shut7, old7, other7;
    int ignored, tvlike, verdict;
} group_t;

enum { V_OK, V_MINOR, V_NOTRUST, V_PINNED, V_OLD, V_OTHER, V_APPS, V_APPSONLY };

/* Smart TVs, streaming boxes and game consoles usually cannot install a CA certificate, so they are
   left out of the list: by make (these makers mostly sell such devices) and by words in the name. */
static int tv_like(const char *vendor, const char *name)
{
    static const char *const makes[] = { "NVIDIA", "Roku", "Hisense", "TCL", "Vizio", "Nintendo", "Sony Interactive", NULL };
    static const char *const parts[] = { "shield", "roku", "firetv", "chromecast", "bravia", "appletv", "smarttv",
                                         "playstation", "xbox", "webos", "nintendo", NULL };
    static const char *const words[] = { "tv", "ps4", "ps5", NULL };
    char word[32];
    size_t n = 0;
    int i;

    for (i = 0; makes[i]; i++)
        if (!strncasecmp(vendor, makes[i], strlen(makes[i])))
            return 1;
    for (i = 0; parts[i]; i++)
        if (strcasestr(name, parts[i]))
            return 1;
    for (const char *p = name;; p++) {          /* whole words: "living-room-tv", "TV_Bedroom" */
        if (isalnum((unsigned char)*p)) {
            if (n < sizeof word - 1) word[n++] = (char)tolower((unsigned char)*p);
        } else {
            word[n] = '\0';
            for (i = 0; n && words[i]; i++)
                if (!strcmp(word, words[i]))
                    return 1;
            n = 0;
            if (!*p) break;
        }
    }
    return 0;
}

static const char *verdict_text(int v)
{
    switch (v) {
        case V_NOTRUST: return "Fails on ordinary blocked sites and is never served: the CA certificate is most likely not installed. Install ca.crt on it, or ignore it if that is not possible.";
        case V_PINNED:  return "Some apps reject the certificate (certificate pinning) while others work. Normal, nothing to do.";
        case V_APPS:    return "Certificate installed (pages are served). The failures are app telemetry that ignores it. Normal, nothing to do.";
        case V_APPSONLY: return "Only app telemetry fails and no browser use is seen: a console, TV or phone whose apps ignore the certificate. Nothing to do.";
        case V_OLD:     return "Only speaks TLS 1.1 or older, so blocked HTTPS ads simply fail on it. Nothing to do.";
        case V_OTHER:   return "Some connections give up during the handshake (apps or a device that cannot use the CA). Nothing to do.";
        case V_MINOR:   return "Some failed handshakes, below the limit for listing. Nothing to do.";
        default:        return "No problems.";
    }
}

static void window_sums(const client_t *c, time_t now, unsigned d[CL_EVENTS], unsigned *ok24, unsigned *fail24, unsigned *app24)
{
    unsigned nowd = (unsigned)(now / 86400), nowh = (unsigned)(now / 3600), x;
    int j;

    memset(d, 0, CL_EVENTS * sizeof *d);
    *ok24 = *fail24 = *app24 = 0;
    if (c->day_head)
        for (x = nowd >= DAYS - 1 ? nowd - (DAYS - 1) : 0; x <= nowd; x++)
            if (x <= c->day_head && x + DAYS > c->day_head)
                for (j = 0; j < CL_EVENTS; j++) d[j] += c->day_cnt[x % DAYS][j];
    if (c->hour_head)
        for (x = nowh >= HOURS - 1 ? nowh - (HOURS - 1) : 0; x <= nowh; x++)
            if (x <= c->hour_head && x + HOURS > c->hour_head) {
                *ok24 += c->hour_ok[x % HOURS];
                *fail24 += c->hour_fail[x % HOURS];
                *app24 += c->hour_app[x % HOURS];
            }
}

static void judge(group_t *g)
{
    unsigned cert = g->ca7 + g->cert7 + g->shut7;
    if (cert >= NOTRUST_MIN && g->ok7 * SERVED_SHARE >= cert)
        g->verdict = V_PINNED;              /* it is served, only some apps refuse: normal */
    else if (cert >= list_min)
        g->verdict = V_NOTRUST;             /* hardly ever served and failing a lot: no CA installed */
    else if (cert >= NOTRUST_MIN)
        g->verdict = V_MINOR;
    else if (g->old7 >= 3)
        g->verdict = V_OLD;
    else if (g->other7 >= 10)
        g->verdict = V_OTHER;
    else if (g->app7 > 0 && g->ok7 > 0)
        g->verdict = V_APPS;                /* served, and only app telemetry fails */
    else if (g->app7 >= NOTRUST_MIN)
        g->verdict = V_APPSONLY;            /* never served, only app telemetry: a console, TV or app-only phone */
    else if (g->fail7 > 0)
        g->verdict = V_MINOR;
    else
        g->verdict = V_OK;
}

/* Merge the addresses of one device (same MAC address, as IPv6 privacy addresses change daily).
   The caller owns the returned array; caller holds cl_lock. */
static group_t *build_groups(int *count)
{
    group_t *gr = calloc(tbl_n ? tbl_n : 1, sizeof *gr);
    time_t now = time(NULL);
    int n = 0, i, j;

    if (!gr) { *count = 0; return NULL; }
    for (i = 0; i < tbl_n; i++) {
        client_t *c = &tbl[i];
        char ip[INET6_ADDRSTRLEN], mac[18] = "";
        unsigned d[CL_EVENTS], ok24, fail24, app24;
        group_t *g = NULL;

        if (now - c->last > DAYS * 86400L)
            continue;
        addr_text(c->addr, ip, sizeof ip);
        if (c->has_mac) mac_text(c->mac, mac);
        for (j = 0; j < n; j++)
            if (mac[0] ? !strcmp(gr[j].mac, mac) : (!gr[j].mac[0] && !strcmp(gr[j].addrs[0], ip)))
                { g = &gr[j]; break; }
        if (!g) {
            g = &gr[n++];
            snprintf(g->key, sizeof g->key, "%s", mac[0] ? mac : ip);
            snprintf(g->mac, sizeof g->mac, "%s", mac);
            snprintf(g->vendor, sizeof g->vendor, "%s", c->vendor);
        }
        if (g->n_addr < 3) snprintf(g->addrs[g->n_addr], sizeof g->addrs[0], "%s", ip);
        g->n_addr++;
        if (!g->name[0] && c->name[0]) snprintf(g->name, sizeof g->name, "%s", c->name);
        if (c->last > g->last) g->last = c->last;
        window_sums(c, now, d, &ok24, &fail24, &app24);
        g->ok24 += ok24; g->fail24 += fail24; g->app24 += app24;
        g->ok7 += d[CL_OK]; g->http7 += d[CL_HTTP]; g->app7 += d[CL_FAIL_APP];
        g->ca7 += d[CL_FAIL_CA]; g->cert7 += d[CL_FAIL_CERT]; g->shut7 += d[CL_FAIL_SHUT];
        g->old7 += d[CL_FAIL_OLD]; g->other7 += d[CL_FAIL_OTHER];
        g->fail7 += d[CL_FAIL_CA] + d[CL_FAIL_CERT] + d[CL_FAIL_SHUT] + d[CL_FAIL_OLD] + d[CL_FAIL_OTHER];
    }
    for (i = 0; i < n; i++) {
        gr[i].ignored = is_ignored(gr[i].mac, gr[i].addrs[0], gr[i].name);
        gr[i].tvlike = tv_like(gr[i].vendor, gr[i].name);
        judge(&gr[i]);
    }
    *count = n;
    return gr;
}

static int cmp_groups(const void *a, const void *b)
{
    const group_t *x = a, *y = b;
    if (x->fail7 != y->fail7) return x->fail7 < y->fail7 ? 1 : -1;
    return x->last < y->last ? 1 : x->last > y->last ? -1 : 0;
}

/* on the list (and the only thing that makes the page say "Needs attention"): most likely no CA
   certificate installed, so there is something to do: install it, or press Ignore. Not a TV, not ignored. */
static int on_list(const group_t *g)
{
    return !g->ignored && !g->tvlike && g->verdict == V_NOTRUST;
}

unsigned long long clients_excluded_total(void)
{
    unsigned long long t = 0;
    char ip[INET6_ADDRSTRLEN], mac[18];
    int i;
    pthread_mutex_lock(&cl_lock);
    for (i = 0; i < tbl_n; i++) {
        client_t *c = &tbl[i];
        if (!c->unexpected) continue;
        addr_text(c->addr, ip, sizeof ip);
        if (c->has_mac) mac_text(c->mac, mac); else mac[0] = '\0';
        if (is_ignored(mac, ip, c->name) || tv_like(c->vendor, c->name))
            t += c->unexpected;
    }
    pthread_mutex_unlock(&cl_lock);
    return t;
}

int clients_attention_count(void)
{
    int n = 0, i, cnt = 0;
    group_t *gr;
    pthread_mutex_lock(&cl_lock);
    gr = build_groups(&n);
    pthread_mutex_unlock(&cl_lock);
    for (i = 0; i < n; i++)
        if (on_list(&gr[i]))
            cnt++;
    free(gr);
    return cnt;
}

int clients_seen_count(int *ipv4, int *ipv6)
{
    int i, v4 = 0, v6 = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&cl_lock);
    for (i = 0; i < tbl_n; i++) {
        if (now - tbl[i].last > DAYS * 86400L) continue;
        if (!memcmp(tbl[i].addr, "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12)) v4++; else v6++;
    }
    pthread_mutex_unlock(&cl_lock);
    if (ipv4) *ipv4 = v4;
    if (ipv6) *ipv6 = v6;
    return v4 + v6;
}

static void ago(time_t t, char *out, size_t n)
{
    long s = (long)(time(NULL) - t);
    if (s < 90) snprintf(out, n, "just now");
    else if (s < 5400) snprintf(out, n, "%ld min ago", s / 60);
    else if (s < 172800) snprintf(out, n, "%ld h ago", s / 3600);
    else snprintf(out, n, "%ld days ago", s / 86400);
}

static void device_row(sbuf *b, const group_t *g, int with_verdict)
{
    char num[40], when[24];
    int j;
    const char *sev = (g->ignored || g->tvlike) ? "dim" : on_list(g) ? "bad" : "";

    ago(g->last, when, sizeof when);
    sb_addf(b, "<li class='dev %s'><div class=dh><b class=dn>", sev);
    if (g->name[0]) sb_addesc(b, g->name); else sb_addf(b, "Unnamed device");
    sb_addf(b, "</b><span class=dm>");
    sb_addesc(b, g->vendor[0] ? g->vendor : "Unknown make");
    if (g->mac[0]) { sb_addf(b, " &middot; <code>"); sb_addesc(b, g->mac); sb_addf(b, "</code>"); }
    sb_addf(b, "</span></div><div class=da>");
    for (j = 0; j < g->n_addr && j < 3; j++) { sb_addf(b, "<code>"); sb_addesc(b, g->addrs[j]); sb_addf(b, "</code> "); }
    if (g->n_addr > 3) sb_addf(b, "<span class=dm>+%d more</span>", g->n_addr - 3);
    sb_addf(b, "</div><div class=ds><span><b>%s</b> failed <i>(24 h)</i></span>", fmt_num(g->fail24, num));
    sb_addf(b, "<span><b>%s</b> failed <i>(7 days)</i></span>", fmt_num(g->fail7, num));
    sb_addf(b, "<span><b>%s</b> HTTPS served <i>(7 days)</i></span>", fmt_num(g->ok7, num));
    if (g->app7)
        sb_addf(b, "<span><b>%s</b> app telemetry <i>(7 days, expected)</i></span>", fmt_num(g->app7, num));
    sb_addf(b, "<span>seen %s</span></div>", when);
    if (with_verdict && g->verdict != V_OK)
        sb_addf(b, "<div class=dv>%s</div>", verdict_text(g->verdict));
    if (g->tvlike && !g->ignored)
        sb_addf(b, "<div class=dv>TV, streaming box or console: these usually cannot install a certificate, so it is not listed.</div>");
    if (g->ignored)
        sb_addf(b, "<div class=dv>Ignored.</div>");
    if (!g->tvlike || g->ignored) {
        sb_addf(b, "<button type=button class=ig data-a=%s data-k='", g->ignored ? "unignore" : "ignore");
        sb_addesc(b, g->key);
        sb_addf(b, "'>%s</button>", g->ignored ? "Stop ignoring" : "Ignore");
    }
    sb_addf(b, "</li>");
}

char *clients_html(void)
{
    sbuf b;
    group_t *gr;
    int n = 0, i, shown = 0, attention = 0, fine = 0, ignored = 0, tvs = 0, v4 = 0, v6 = 0;

    b.cap = 8192; b.len = 0; b.p = malloc(b.cap);
    if (!b.p) return NULL;
    b.p[0] = '\0';

    clients_seen_count(&v4, &v6);
    pthread_mutex_lock(&cl_lock);
    gr = build_groups(&n);
    if (gr) qsort(gr, n, sizeof *gr, cmp_groups);

    sb_addf(&b, "<h2 id=devices class=sec>Devices</h2><section class=card>"
                "<p class=sub>Only devices you can do something about are listed here: ones that most likely do not have the CA "
                "certificate installed (at least %u failed handshakes in 7 days on ordinary blocked sites and hardly any request "
                "served). Install <a href='/ca.crt'>ca.crt</a> on them, or press Ignore if they cannot take it. App telemetry "
                "(see the next section), apps that refuse the certificate on a working device, TVs, streaming boxes, consoles, "
                "devices that only speak old TLS and devices you ignore never appear here. The limit is set with -F.</p>", list_min);
    for (i = 0; i < n; i++) {
        if (gr[i].ignored) ignored++;
        else if (gr[i].tvlike) tvs++;
        else if (on_list(&gr[i])) attention++;
        else fine++;
    }
    if (n == 0) {
        sb_addf(&b, "<p>No clients seen yet.</p>");
    } else {
        if (attention == 0)
            sb_addf(&b, "<div class='note ok'><b>No device needs attention.</b></div>");
        else {
            sb_addf(&b, "<ul class=devs>");
            for (i = 0; i < n && shown < MAX_SHOWN; i++)
                if (on_list(&gr[i])) { device_row(&b, &gr[i], 1); shown++; }
            sb_addf(&b, "</ul>");
            if (attention > shown) sb_addf(&b, "<p class=sub>%d more devices are not shown; see the full list below.</p>", attention - shown);
        }
        sb_addf(&b, "<details id=dl><summary>All devices seen in the last 7 days (%d)</summary><ul class=devs>", n);
        for (i = 0; i < n; i++) device_row(&b, &gr[i], 1);
        sb_addf(&b, "</ul></details>");
        sb_addf(&b, "<p class=sub>%d not listed, %d ignored, %d recognised as TV or console. Addresses seen: %d IPv4, %d IPv6. "
                    "Several addresses of one device (IPv6 privacy addresses) are merged when its MAC address is known. "
                    "Names come from DNS or the DHCP lease file; MAC addresses from the network neighbour table, so only "
                    "devices on your own network have them.</p>", fine, ignored, tvs, v4, v6);
    }
    pthread_mutex_unlock(&cl_lock);
    free(gr);
    sb_addf(&b, "</section>");
    return b.p;
}

char *clients_text(void)
{
    sbuf b;
    group_t *gr;
    int n = 0, i, j;

    b.cap = 4096; b.len = 0; b.p = malloc(b.cap);
    if (!b.p) return NULL;
    b.p[0] = '\0';
    pthread_mutex_lock(&cl_lock);
    gr = build_groups(&n);
    if (gr) qsort(gr, n, sizeof *gr, cmp_groups);
    sb_addf(&b, "key\tname\tvendor\tmac\taddresses\tfailed_24h\tserved_24h\tfailed_7d\tserved_7d\tca_7d\tcert_7d\tshutdown_7d\told_tls_7d\tother_7d\tapp_24h\tapp_7d\tignored\tverdict\n");
    for (i = 0; i < n; i++) {
        sb_addf(&b, "%s\t%s\t%s\t%s\t", gr[i].key, gr[i].name[0] ? gr[i].name : "-", gr[i].vendor[0] ? gr[i].vendor : "-", gr[i].mac[0] ? gr[i].mac : "-");
        for (j = 0; j < gr[i].n_addr && j < 3; j++) sb_addf(&b, "%s%s", j ? "," : "", gr[i].addrs[j]);
        sb_addf(&b, "\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%d\t%s\n", gr[i].fail24, gr[i].ok24, gr[i].fail7, gr[i].ok7, gr[i].ca7, gr[i].cert7,
                gr[i].shut7, gr[i].old7, gr[i].other7, gr[i].app24, gr[i].app7, gr[i].ignored || gr[i].tvlike, verdict_text(gr[i].verdict));
    }
    pthread_mutex_unlock(&cl_lock);
    free(gr);
    return b.p;
}

/* once a week, one line in the log with the devices that most need a look */
static void weekly_report(void)
{
    group_t *gr;
    int n = 0, i, shown = 0;
    time_t now = time(NULL);

    pthread_mutex_lock(&cl_lock);
    if (last_report == 0) {
        last_report = now;
        pthread_mutex_unlock(&cl_lock);
        return;
    }
    if (now - last_report < 7 * 86400L) {
        pthread_mutex_unlock(&cl_lock);
        return;
    }
    last_report = now;
    gr = build_groups(&n);
    if (gr) qsort(gr, n, sizeof *gr, cmp_groups);
    for (i = 0; i < n && shown < 5; i++) {
        if (!on_list(&gr[i]))
            continue;
        if (shown == 0)
            log_msg(LGG_CRIT, "weekly report: devices failing the HTTPS handshake (last 7 days, none served):");
        log_msg(LGG_CRIT, "  %s (%s%s%s) %s: %u failures. %s", gr[i].name[0] ? gr[i].name : "unnamed", gr[i].addrs[0],
                gr[i].mac[0] ? ", " : "", gr[i].mac, gr[i].vendor[0] ? gr[i].vendor : "unknown make", gr[i].fail7,
                verdict_text(gr[i].verdict));
        shown++;
    }
    if (shown == 0)
        log_msg(LGG_CRIT, "weekly report: no device is failing the HTTPS handshake. %d devices seen", n);
    dirty = 1;
    pthread_mutex_unlock(&cl_lock);
    free(gr);
}

void clients_reset(void)
{
    pthread_mutex_lock(&cl_lock);
    tbl_n = 0;
    last_report = time(NULL);
    dirty = 1;
    pthread_mutex_unlock(&cl_lock);
    if (dir_path[0]) clients_save(dir_path);
}

void clients_init(const char *dir, const char *leases)
{
    snprintf(dir_path, sizeof dir_path, "%s", dir);
    if (leases)
        snprintf(leases_path, sizeof leases_path, "%s", leases);
    tbl = calloc(MAX_CLIENTS, sizeof *tbl);
    if (!tbl) {
        log_msg(LGG_ERR, "cannot allocate the client table");
        return;
    }
    ignore_load();
    clients_load();
}

