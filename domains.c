#define _GNU_SOURCE
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "certs.h"
#include "domains.h"
#include "logger.h"
#include "util.h"

/* Keeping it tiny: one table of a few hundred short entries, suffix and simple '*' matching, no
   regular-expression library. Everything is counted per pattern key, never per full host name. */

#define MAX_DOMAINS   192
#define KEY_LEN       80
#define DAYS          7
#define CLIENT_SLOTS  4        /* distinct devices remembered per pattern (enough for the rule below) */
#define HOST_SLOTS    4        /* distinct host names remembered per pattern and hour (rotation) */

/* The learning rules. All numbers in one place; a pattern is learned when it never served a page and
   either fails a lot, fails from more than one device, or rotates its host names. */
#define LEARN_FAILS     50     /* failures in 7 days */
#define LEARN_CLIENTS   2      /* ... or from this many devices */
#define ROTATE_HOSTS    3      /* ... or this many different host names under one pattern within an hour */
#define CONFIRM_DAYS    7      /* a learned pattern that still never serves a page is confirmed after this */

enum { ST_WATCH, ST_LEARNED, ST_CONFIRMED, ST_NOT };

typedef struct {
    char key[KEY_LEN];
    unsigned char state, user;         /* user: the state was set on the statistics page or in the file */
    time_t first, last, since;         /* since: when the state was last changed */
    unsigned day_head;                 /* day number (UTC) of the newest bucket, 0 = none */
    unsigned day_fail[DAYS], day_ok[DAYS];
    unsigned clients[CLIENT_SLOTS];    /* hashes of client addresses */
    unsigned char clients_n;
    unsigned hour_head;
    unsigned hosts[HOST_SLOTS];        /* hashes of host names seen this hour */
    unsigned char hosts_n, rotating, builtin_seen;   /* builtin_seen: a host under this key is on the built-in list */
    unsigned long long total_fail;     /* failures since the statistics were last reset */
    unsigned char found;               /* pixelserv learned it by itself (kept when you confirm it later) */
} dom_t;

static pthread_mutex_t dom_lock = PTHREAD_MUTEX_INITIALIZER;
static dom_t *tbl;
static int tbl_n;
static int dirty;
static char dir_path[PIXELSERV_MAX_PATH];

/* ---- the built-in list ------------------------------------------------------------------------
   Services that only apps and devices talk to, never a web page in a browser: crash reporting,
   analytics SDKs, device telemetry. A browser that lacks the certificate shows itself on ordinary
   advert and tracker hosts instead, which are deliberately not here (googlesyndication, doubleclick,
   go-mpulse, scorecardresearch ...). '*' matches one or more name characters within a label. */
static const char *const builtin[] = {
    /* Google / Firebase SDKs */
    "app-measurement.com", "firebaselogging.googleapis.com", "firebaselogging-pa.googleapis.com",
    "firebaseinstallations.googleapis.com", "firebaseremoteconfig.googleapis.com",
    "crashlyticsreports-pa.googleapis.com", "firebase-settings.crashlytics.com", "settings.crashlytics.com",
    "reports.crashlytics.com", "region*.google-analytics.com", "region*.analytics.google.com",
    "device-provisioning.googleapis.com", "mobile-sdk-api.googleapis.com", "googleadservices.com",
    /* app analytics and attribution SDKs */
    "appsflyersdk.com", "appsflyer.com", "adjust.com", "adjust.io", "adjust.net.in", "branch.io",
    "kochava.com", "singular.net", "tenjin.io", "amplitude.com", "mixpanel.com", "segment.io", "segment.com",
    "bugsnag.com", "sentry.io", "datadoghq.com", "datadoghq.eu", "newrelic.com", "nr-data.net",
    "crashlytics.com", "instabug.com", "flurry.com", "localytics.com", "leanplum.com", "braze.com",
    "braze.eu", "appboy.com", "urbanairship.com", "airship.com", "clevertap.com", "moengage.com",
    "mparticle.com", "launchdarkly.com", "split.io", "optimizely.com", "statsig.com", "embrace.io",
    "appcenter.ms", "hockeyapp.net", "fabric.io", "appdynamics.com", "dynatrace.com", "raygun.io",
    "smartlook.com", "uxcam.com", "countly.com", "onesignal.com", "pushwoosh.com", "batch.com",
    "adobedc.net", "sc.omtrdc.net", "unity3d.com", "unityads.unity3d.com", "supersonicads.com",
    "ironsrc.mobi", "applovin.com", "applvn.com", "vungle.com", "chartboost.com", "inmobi.com",
    "adcolony.com", "startappservice.com", "tapjoy.com", "mintegral.com", "pangle.io", "bytedance.com",
    /* makers: phones, PCs, consoles, TVs, streaming boxes */
    "dqa.samsung.com", "smetrics.samsung.com", "samsungacr.com", "samsungcloudsolution.com",
    "samsungcloudsolution.net", "samsungrm.net", "samsungotn.net", "samsung-gamelauncher.com",
    "vortex.data.microsoft.com", "vortex-win.data.microsoft.com", "*.events.data.microsoft.com",
    "events.data.microsoft.com", "settings-win.data.microsoft.com", "watson.telemetry.microsoft.com",
    "telemetry.microsoft.com", "*.pipe.aria.microsoft.com", "telemetry.api.swiftkey.com",
    "metrics.apple.com", "metrics.icloud.com", "xp.apple.com", "iadsdk.apple.com",
    "smetrics.aem.playstation.com", "telemetry-console.api.playstation.com", "telemetry.playstation.net",
    "telemetry.playstation.com", "*.logs.roku.com", "device-metrics-us.amazon.com",
    "device-metrics-us-2.amazon.com", "mads.amazon.com", "unagi.amazon.com", "unagi-na.amazon.com",
    "mobileanalytics.*.amazonaws.com", "lgtvsdp.com", "lgsmartad.com", "lgappstv.com",
    "events.gfe.nvidia.com", "gfwsl.geforce.com", "tracking.miui.com", "data.mistat.xiaomi.com",
    "mistat.intl.xiaomi.com", "tracking.intl.miui.com", "metrics*.data.hicloud.com",
    "logservice*.hicloud.com", "metrics.vizio.com", "tvinteractive.tv",
    /* apps that phone home */
    "w3-reporting.reddit.com", "w3-reporting-nel.reddit.com", "log*.tiktokv.com", "log*.tiktokv.us",
    "log*.byteoversea.com", "mon.tiktokv.com", "mon*.byteoversea.com", "incoming.telemetry.mozilla.org",
    "location.services.mozilla.com", "trk.pinterest.com", "spade.twitch.tv", "sb.scorecardresearch.com",
    "e.crashlytics.com", "logs.spotify.com", "apresolve.spotify.com", "ichnaea.netflix.com",
    "ib.adnxs.com", "graph.instagram.com", "b-graph.facebook.com", "rupload.facebook.com",
    NULL
};

/* a host name whose first label is one of these is telemetry wherever it lives */
static const char *const first_labels[] = {
    "telemetry", "crashlytics", "crashreport", "crashreports", "crash-reports", "crash-report",
    "mobile-collector", "device-metrics", "app-measurement", "firebaselogging", "smetrics", NULL
};

/* parents with real pages and telemetry side by side: learned patterns keep one more label */
static const char *const mixed[] = {
    "google.com", "googleapis.com", "gstatic.com", "googleusercontent.com", "youtube.com", "facebook.com",
    "fbcdn.net", "instagram.com", "whatsapp.net", "reddit.com", "tiktokv.com", "tiktok.com", "byteoversea.com",
    "samsung.com", "microsoft.com", "live.com", "windows.net", "windows.com", "office.com", "azure.com",
    "apple.com", "icloud.com", "amazon.com", "amazon.co.uk", "amazonaws.com", "cloudfront.net",
    "akamaized.net", "akamai.net", "akadns.net", "edgekey.net", "edgesuite.net", "cloudflare.com",
    "fastly.net", "playstation.com", "playstation.net", "sony.com", "xboxlive.com", "github.com",
    "githubusercontent.com", "twitter.com", "x.com", "twimg.com", "pinterest.com", "snapchat.com",
    "spotify.com", "netflix.com", "nflxvideo.net", "roku.com", "lge.com", "mozilla.com", "mozilla.org",
    "mozilla.net", "yahoo.com", "bing.com", "nvidia.com", "xiaomi.com", "miui.com", "huawei.com",
    "hicloud.com", "adobe.com", "salesforce.com", "trafficmanager.net", "wikipedia.org", "bbc.co.uk",
    "bbci.co.uk", "disney.com", "disneyplus.com", "hbomax.com", "twitch.tv", "discord.com", "steampowered.com",
    NULL
};

/* second-level labels that make a 3-label registrable name (co.uk, com.au, ...) */
static const char *const second_level[] = { "co", "com", "net", "org", "gov", "edu", "ac", "or", "ne", "go", NULL };

/* ---- matching ------------------------------------------------------------------------------- */

/* glob where '*' matches one or more characters that are not a dot; case-insensitive */
static int glob_match(const char *pat, const char *s)
{
    for (;;) {
        if (*pat == '*') {
            const char *p = pat + 1;
            if (*s == '\0' || *s == '.') return 0;
            for (s++; ; s++) {
                if (glob_match(p, s)) return 1;
                if (*s == '\0' || *s == '.') return 0;
            }
        }
        if (*pat == '\0') return *s == '\0';
        if (*s == '\0' || tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
        pat++; s++;
    }
}

/* pattern matches the host itself or any name under it */
static int suffix_match(const char *pat, const char *host)
{
    size_t lp = strlen(pat), lh = strlen(host);
    if (strchr(pat, '*'))
        return glob_match(pat, host);
    if (lh == lp) return !strcasecmp(pat, host);
    return lh > lp && host[lh - lp - 1] == '.' && !strcasecmp(host + lh - lp, pat);
}

static int is_ip_literal(const char *host)
{
    const char *p;
    if (strchr(host, ':')) return 1;                       /* IPv6 */
    for (p = host; *p; p++) if (!isdigit((unsigned char)*p) && *p != '.') return 0;
    return 1;
}

int domains_builtin_match(const char *host)
{
    int i;
    const char *dot;
    if (!host || !*host || is_ip_literal(host)) return 0;
    for (i = 0; builtin[i]; i++)
        if (suffix_match(builtin[i], host)) return 1;
    if ((dot = strchr(host, '.')) != NULL)
        for (i = 0; first_labels[i]; i++)
            if ((size_t)(dot - host) == strlen(first_labels[i]) && !strncasecmp(host, first_labels[i], (size_t)(dot - host)))
                return 1;
    return 0;
}

/* The key: the registrable name (example.com, example.co.uk), one label longer under a mixed parent
   (api.playstation.com). Random or numbered prefixes all fall under the same key. */
int domains_key(const char *host, char *out, size_t n)
{
    const char *lab[16];
    int nl = 0, keep, i;
    const char *p;
    size_t len;

    out[0] = '\0';
    if (!host || !*host || is_ip_literal(host) || (len = strlen(host)) > 253) return 0;
    for (p = host; *p && nl < 16; ) {
        lab[nl++] = p;
        while (*p && *p != '.') p++;
        if (*p == '.') p++;
    }
    if (nl < 2 || nl >= 16) return 0;
    keep = 2;
    if (nl >= 3 && strlen(lab[nl - 1]) == 2) {                 /* country code: co.uk style? */
        size_t l2 = (size_t)(strchr(lab[nl - 2], '.') - lab[nl - 2]);
        for (i = 0; second_level[i]; i++)
            if (l2 == strlen(second_level[i]) && !strncasecmp(lab[nl - 2], second_level[i], l2)) { keep = 3; break; }
    }
    for (i = 0; mixed[i]; i++)
        if (!strcasecmp(mixed[i], lab[nl - keep])) { keep++; break; }
    if (keep > nl) keep = nl;
    snprintf(out, n, "%s", lab[nl - keep]);
    for (char *q = out; *q; q++) *q = (char)tolower((unsigned char)*q);
    return 1;
}

/* ---- table -------------------------------------------------------------------------------- */

static unsigned hash_bytes(const void *v, size_t n)
{
    const unsigned char *p = v;
    unsigned h = 2166136261u;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h ? h : 1;
}

static dom_t *find(const char *key, int create, time_t now)
{
    int i, oldest = 0;
    for (i = 0; i < tbl_n; i++)
        if (!strcmp(tbl[i].key, key)) return &tbl[i];
    if (!create || !tbl) return NULL;
    if (tbl_n < MAX_DOMAINS) {
        i = tbl_n++;
    } else {                /* full: the quietest pattern without a user decision makes room */
        for (i = 1; i < tbl_n; i++)
            if (!tbl[i].user && (tbl[oldest].user || tbl[i].last < tbl[oldest].last)) oldest = i;
        if (tbl[oldest].user) return NULL;
        i = oldest;
    }
    memset(&tbl[i], 0, sizeof tbl[i]);
    snprintf(tbl[i].key, sizeof tbl[i].key, "%s", key);
    tbl[i].first = tbl[i].last = tbl[i].since = now;
    return &tbl[i];
}

static void roll_days(dom_t *d, unsigned day)
{
    if (d->day_head == 0 || day > d->day_head + DAYS) {
        memset(d->day_fail, 0, sizeof d->day_fail);
        memset(d->day_ok, 0, sizeof d->day_ok);
        d->day_head = day;
    } else if (day > d->day_head) {
        for (unsigned x = d->day_head + 1; x <= day; x++) d->day_fail[x % DAYS] = d->day_ok[x % DAYS] = 0;
        d->day_head = day;
    }
}

static void sums(const dom_t *d, unsigned nowd, unsigned *fail7, unsigned *ok7)
{
    unsigned x;
    *fail7 = *ok7 = 0;
    if (!d->day_head) return;
    for (x = nowd >= DAYS - 1 ? nowd - (DAYS - 1) : 0; x <= nowd; x++)
        if (x <= d->day_head && x + DAYS > d->day_head) { *fail7 += d->day_fail[x % DAYS]; *ok7 += d->day_ok[x % DAYS]; }
}

static void set_state(dom_t *d, int st, int user, time_t now)
{
    if (d->state != st || d->user != user) {
        d->state = (unsigned char)st; d->user = (unsigned char)user; d->since = now; dirty = 1;
    }
}

static int expected_now(const dom_t *d, int builtin_hit)
{
    if (d && d->state == ST_NOT) return 0;
    if (builtin_hit) return 1;
    return d && (d->state == ST_LEARNED || d->state == ST_CONFIRMED);
}

int domains_note_fail(const char *host, const unsigned char client[16])
{
    char key[KEY_LEN];
    time_t now = time(NULL);
    unsigned day = (unsigned)(now / 86400), hour = (unsigned)(now / 3600), h, fail7, ok7;
    int hit = domains_builtin_match(host), i, exp;
    dom_t *d;

    if (!domains_key(host, key, sizeof key)) return 0;
    pthread_mutex_lock(&dom_lock);
    d = find(key, 1, now);
    if (!d) { pthread_mutex_unlock(&dom_lock); return hit; }
    d->last = now;
    if (hit) d->builtin_seen = 1;
    roll_days(d, day);
    if (d->day_fail[day % DAYS] < 0xffffffffu) d->day_fail[day % DAYS]++;
    d->total_fail++;
    /* one device: the IPv4 address, or the /64 of an IPv6 address (privacy addresses change daily) */
    h = !memcmp(client, "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12) ? hash_bytes(client + 12, 4) : hash_bytes(client, 8);
    for (i = 0; i < d->clients_n && d->clients[i] != h; i++) ;
    if (i == d->clients_n && d->clients_n < CLIENT_SLOTS) d->clients[d->clients_n++] = h;
    if (hour != d->hour_head) { d->hour_head = hour; d->hosts_n = 0; }
    h = hash_bytes(host, strlen(host));
    for (i = 0; i < d->hosts_n && d->hosts[i] != h; i++) ;
    if (i == d->hosts_n && d->hosts_n < HOST_SLOTS) d->hosts[d->hosts_n++] = h;
    if (d->hosts_n >= ROTATE_HOSTS) d->rotating = 1;
    dirty = 1;
    if (!hit && d->state == ST_WATCH) {
        sums(d, day, &fail7, &ok7);
        if (ok7 == 0 && (fail7 >= LEARN_FAILS || d->clients_n >= LEARN_CLIENTS || d->rotating)) {
            set_state(d, ST_LEARNED, 0, now);
            d->found = 1;
            log_msg(LGG_NOTICE, "learned app telemetry pattern %s (%u failures, %u devices%s)", key, fail7, d->clients_n,
                    d->rotating ? ", rotating host names" : "");
        }
    }
    exp = expected_now(d, hit);
    pthread_mutex_unlock(&dom_lock);
    return exp;
}

void domains_note_served(const char *host)
{
    char key[KEY_LEN];
    time_t now = time(NULL);
    unsigned day = (unsigned)(now / 86400);
    dom_t *d;

    if (!domains_key(host, key, sizeof key)) return;
    pthread_mutex_lock(&dom_lock);
    if ((d = find(key, 0, now)) != NULL) {        /* only patterns we already watch: served pages are the norm */
        d->last = now;
        roll_days(d, day);
        if (d->day_ok[day % DAYS] < 0xffffffffu) d->day_ok[day % DAYS]++;
        if (!d->user && (d->state == ST_LEARNED || d->state == ST_CONFIRMED)) {
            set_state(d, ST_WATCH, 0, now);
            log_msg(LGG_NOTICE, "pattern %s served a page: no longer counted as app telemetry", key);
        }
        dirty = 1;
    }
    pthread_mutex_unlock(&dom_lock);
}

void domains_tick(void)
{
    time_t now = time(NULL);
    unsigned day = (unsigned)(now / 86400), fail7, ok7;
    int i;
    pthread_mutex_lock(&dom_lock);
    for (i = 0; i < tbl_n; i++) {
        dom_t *d = &tbl[i];
        if (d->state == ST_LEARNED && !d->user && now - d->since >= CONFIRM_DAYS * 86400L) {
            sums(d, day, &fail7, &ok7);
            if (ok7 == 0) set_state(d, ST_CONFIRMED, 0, now);
        }
    }
    pthread_mutex_unlock(&dom_lock);
}

unsigned long long domains_expected_total(void)
{
    unsigned long long total = 0;
    int i;
    pthread_mutex_lock(&dom_lock);
    for (i = 0; i < tbl_n; i++)
        if (expected_now(&tbl[i], tbl[i].builtin_seen || domains_builtin_match(tbl[i].key)))
            total += tbl[i].total_fail;
    pthread_mutex_unlock(&dom_lock);
    return total;
}

unsigned domains_expected_7d(void)
{
    unsigned day = (unsigned)(time(NULL) / 86400), total = 0, fail7, ok7;
    int i;
    pthread_mutex_lock(&dom_lock);
    for (i = 0; i < tbl_n; i++)
        if (expected_now(&tbl[i], tbl[i].builtin_seen)) {
            sums(&tbl[i], day, &fail7, &ok7);
            total += fail7;
        }
    pthread_mutex_unlock(&dom_lock);
    return total;
}

/* ---- file: domains.list in the certificate folder ------------------------------------------ */

static void file_path(char *out, size_t n) { snprintf(out, n, "%s/domains.list", dir_path); }

void domains_save(void)
{
    char path[PIXELSERV_MAX_PATH], tmp[PIXELSERV_MAX_PATH];
    FILE *fp;
    int i, j;

    if (!tbl || !dir_path[0]) return;
    pthread_mutex_lock(&dom_lock);
    if (!dirty) { pthread_mutex_unlock(&dom_lock); return; }
    file_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(fp = fopen(tmp, "w"))) { pthread_mutex_unlock(&dom_lock); return; }
    fprintf(fp, "# pixelserv-domains 1: server-name patterns whose failed handshakes are expected (app telemetry).\n"
                "# A line with just a pattern means: confirmed by you. The statistics page writes the other lines.\n");
    for (i = 0; i < tbl_n; i++) {
        dom_t *d = &tbl[i];
        static const char *const st[] = { "watch", "learned", "confirmed", "not" };
        fprintf(fp, "%s %s %u %ld %u", d->key, st[d->state], d->user, (long)d->since, d->day_head);
        for (j = 0; j < DAYS; j++) fprintf(fp, " %u", d->day_fail[j]);
        for (j = 0; j < DAYS; j++) fprintf(fp, " %u", d->day_ok[j]);
        fprintf(fp, " %u %u %u %llu %u\n", d->clients_n, d->rotating, d->builtin_seen, d->total_fail, d->found);
    }
    dirty = 0;
    pthread_mutex_unlock(&dom_lock);
    if (fclose(fp) == 0) rename(tmp, path); else unlink(tmp);
}

static void load(void)
{
    char path[PIXELSERV_MAX_PATH], line[512], key[KEY_LEN], st[16];
    FILE *fp;
    time_t now = time(NULL);
    unsigned nowd = (unsigned)(now / 86400);

    file_path(path, sizeof path);
    if (!(fp = fopen(path, "r"))) return;
    while (fgets(line, sizeof line, fp)) {
        unsigned user, head, f[DAYS], o[DAYS], cn, rot, bs = 0;
        unsigned long long tot = 0;
        unsigned fnd = 0;
        long since;
        dom_t *d;
        int n, j;
        char *e;
        if ((e = strchr(line, '#'))) *e = '\0';
        n = sscanf(line, "%79s %15s %u %ld %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %llu %u", key, st, &user, &since, &head,
                   &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &o[0], &o[1], &o[2], &o[3], &o[4], &o[5], &o[6], &cn, &rot, &bs, &tot, &fnd);
        if (n < 1 || !key[0]) continue;
        for (e = key; *e; e++) *e = (char)tolower((unsigned char)*e);
        if (!(d = find(key, 1, now))) continue;
        if (n == 1) { d->state = ST_CONFIRMED; d->user = 1; continue; }         /* hand-written line */
        d->state = !strcmp(st, "learned") ? ST_LEARNED : !strcmp(st, "confirmed") ? ST_CONFIRMED : !strcmp(st, "not") ? ST_NOT : ST_WATCH;
        if (n >= 4) { d->user = user ? 1 : 0; d->since = (time_t)since; }
        if (n >= 21 && head && head + DAYS > nowd) {
            d->day_head = head;
            for (j = 0; j < DAYS; j++) { d->day_fail[j] = f[j]; d->day_ok[j] = o[j]; }
            d->clients_n = cn > CLIENT_SLOTS ? CLIENT_SLOTS : (unsigned char)cn;
            d->rotating = rot ? 1 : 0;
            d->builtin_seen = (n >= 22 && bs) ? 1 : 0;
            if (n >= 23) d->total_fail = tot;
            if (n >= 24) d->found = fnd ? 1 : 0;
            else for (j = 0; j < DAYS; j++) d->total_fail += f[j];     /* older file: the 7 days are the best we have */
        }
    }
    fclose(fp);
    dirty = 0;
}

void domains_init(const char *dir)
{
    snprintf(dir_path, sizeof dir_path, "%s", dir ? dir : "");
    if (!(tbl = calloc(MAX_DOMAINS, sizeof *tbl))) {
        log_msg(LGG_WARNING, "out of memory: app telemetry patterns are not tracked");
        return;
    }
    pthread_mutex_lock(&dom_lock);
    load();
    pthread_mutex_unlock(&dom_lock);
}

void domains_reset(void)
{
    int i, j;
    pthread_mutex_lock(&dom_lock);
    for (i = 0; i < tbl_n; i++) {
        dom_t *d = &tbl[i];
        d->day_head = 0; d->clients_n = 0; d->hosts_n = 0; d->rotating = 0; d->total_fail = 0;
        for (j = 0; j < DAYS; j++) d->day_fail[j] = d->day_ok[j] = 0;
    }
    for (i = tbl_n - 1; i >= 0; i--)                 /* drop what was never decided or learned */
        if (tbl[i].state == ST_WATCH) tbl[i] = tbl[--tbl_n];
    dirty = 1;
    pthread_mutex_unlock(&dom_lock);
    domains_save();
}

/* ---- statistics page --------------------------------------------------------------------- */

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = '\0';
}

int domains_request(const char *path, const char *stats_url)
{
    size_t n = strlen(stats_url), len;
    char key[KEY_LEN], tok[40];
    const char *p, *k;
    int action;             /* 0 confirm, 1 not, 2 forget */
    time_t now = time(NULL);
    dom_t *d;

    if (strncmp(path, stats_url, n)) return 0;
    p = path + n;
    if (!strncmp(p, "?dom-confirm=", 13)) { action = 0; p += 13; }
    else if (!strncmp(p, "?dom-not=", 9)) { action = 1; p += 9; }
    else if (!strncmp(p, "?dom-forget=", 12)) { action = 2; p += 12; }
    else return 0;
    if (!(k = strstr(p, "&k="))) return 0;
    len = (size_t)(k - p);
    if (len == 0 || len >= sizeof key) return 0;
    memcpy(key, p, len); key[len] = '\0';
    snprintf(tok, sizeof tok, "%s", k + 3);
    url_decode(key);
    if (!stats_token_ok(tok) || strpbrk(key, " \t\r\n#/") || strlen(key) < 3) return 0;
    for (p = key; *p; p++) if (!isalnum((unsigned char)*p) && !strchr(".-*_", *p)) return 0;

    pthread_mutex_lock(&dom_lock);
    d = find(key, action != 2, now);
    if (d) {
        if (action == 0) set_state(d, ST_CONFIRMED, 1, now);
        else if (action == 1) set_state(d, ST_NOT, 1, now);
        else set_state(d, ST_WATCH, 0, now);
        log_msg(LGG_NOTICE, "pattern %s: %s (statistics page)", key, action == 0 ? "confirmed as app telemetry" :
                action == 1 ? "marked as not telemetry" : "decision removed");
    }
    pthread_mutex_unlock(&dom_lock);
    domains_save();
    return 1;
}

typedef struct { const dom_t *d; unsigned fail7, ok7; int builtin; } row_t;

/* a pattern nobody has decided on yet and that is not built in: new and repeating, so shown first */
static int is_new(const row_t *r) { return r->d->state == ST_WATCH && !r->builtin && r->fail7 > 0; }

static int cmp_rows(const void *a, const void *b)
{
    const row_t *x = a, *y = b;
    if (is_new(x) != is_new(y)) return is_new(x) ? -1 : 1;
    if (x->fail7 != y->fail7) return x->fail7 < y->fail7 ? 1 : -1;
    return strcmp(x->d->key, y->d->key);
}

static const char *state_text(const row_t *r)
{
    /* one tag only: "Learned" for a pattern pixelserv found by itself (also after you confirm it);
       built-in and hand-added patterns carry none */
    if (r->d->state == ST_NOT) return NULL;
    if (r->d->found || r->d->state == ST_LEARNED || (r->d->state == ST_CONFIRMED && !r->d->user)) return "Learned";
    return NULL;
}

static void row_buttons(sbuf *b, const row_t *r)
{
    const dom_t *d = r->d;
    sb_addf(b, "<span class=db>");
    if (d->state == ST_LEARNED || (d->state == ST_WATCH && !r->builtin))
        { sb_addf(b, "<button type=button data-a=dom-confirm data-k='"); sb_addesc(b, d->key); sb_addf(b, "'>%s</button> ", d->state == ST_LEARNED ? "Confirm" : "Mark as telemetry"); }
    if (d->state != ST_NOT)
        { sb_addf(b, "<button type=button data-a=dom-not data-k='"); sb_addesc(b, d->key); sb_addf(b, "'>Not telemetry</button> "); }
    if (d->state == ST_CONFIRMED || d->state == ST_NOT)
        { sb_addf(b, "<button type=button data-a=dom-forget data-k='"); sb_addesc(b, d->key); sb_addf(b, "'>%s</button>", d->state == ST_NOT ? "Allow again" : "Remove"); }
    sb_addf(b, "</span>");
}

char *domains_html(void)
{
    sbuf b;
    row_t *rows;
    unsigned day = (unsigned)(time(NULL) / 86400), expected = 0, watching = 0;
    int i, n = 0, nb = 0, nl = 0, nc = 0, nn = 0;
    char num[40];

    b.cap = 4096; b.len = 0; b.p = malloc(b.cap);
    if (!b.p) return NULL;
    b.p[0] = '\0';
    pthread_mutex_lock(&dom_lock);
    rows = calloc(tbl_n ? tbl_n : 1, sizeof *rows);
    if (rows)
        for (i = 0; i < tbl_n; i++) {
            row_t *r = &rows[n];
            r->d = &tbl[i];
            r->builtin = tbl[i].builtin_seen || domains_builtin_match(tbl[i].key);
            sums(&tbl[i], day, &r->fail7, &r->ok7);
            if (!r->fail7 && !r->ok7 && tbl[i].state == ST_WATCH) continue;
            if (expected_now(&tbl[i], r->builtin)) expected += r->fail7; else watching += r->fail7;
            if (tbl[i].state == ST_NOT) nn++; else if (tbl[i].state == ST_CONFIRMED) nc++;
            else if (tbl[i].state == ST_LEARNED) nl++; else if (r->builtin) nb++;
            n++;
        }
    if (rows) qsort(rows, (size_t)n, sizeof *rows, cmp_rows);
    sb_addf(&b, "<h2 id=telemetry class=sec>App telemetry</h2><section class=card>"
                "<p class=sub>Apps ignore a certificate you install yourself, so their telemetry servers fail the handshake on every "
                "device, for ever. These failures are <b>expected</b> and do not count against a device: a built-in list of such "
                "services, plus patterns learned here (a pattern that fails from %d or more devices, %d or more times, or rotates its "
                "host names, and never serves a page). A learned pattern confirms itself after %d days; one that serves a page "
                "is dropped again. Only what the statistics count changes, never what is blocked.</p>",
            LEARN_CLIENTS, LEARN_FAILS, CONFIRM_DAYS);
    sb_addf(&b, "<p><b>%s</b> expected failures in 7 days", fmt_num(expected, num));
    sb_addf(&b, " &middot; <b>%s</b> on patterns still being watched", fmt_num(watching, num));
    sb_addf(&b, " &middot; %d built in, %d learned, %d confirmed, %d marked not telemetry</p>", nb, nl, nc, nn);
    if (n == 0) {
        sb_addf(&b, "<p class=sub>No failed handshakes with a server name yet.</p>");
    } else {
        /* folded like the device list: the list grows with every app, so it opens only when wanted */
        int fresh = 0;
        for (i = 0; i < n; i++) fresh += is_new(&rows[i]);
        if (fresh)
            sb_addf(&b, "<details id=tl><summary>All patterns seen in the last 7 days (%d), %d being watched</summary><ul class=devs>", n, fresh);
        else
            sb_addf(&b, "<details id=tl><summary>All patterns seen in the last 7 days (%d)</summary><ul class=devs>", n);
        for (i = 0; i < n; i++) {
            const row_t *r = &rows[i];
            sb_addf(&b, "<li class='dev %s'><div class=dh><b class=dn><code>", expected_now(r->d, r->builtin) ? "dim" : "plain");   /* no colour: nothing to act on */
            sb_addesc(&b, r->d->key);
            sb_addf(&b, "</code></b>");
            if (state_text(r)) sb_addf(&b, "<span class=tag>%s</span>", state_text(r));
            sb_addf(&b, "</div><div class=ds><span><b>%s</b> failed <i>(7 days)</i></span>", fmt_num(r->fail7, num));
            sb_addf(&b, "<span><b>%s</b> served <i>(7 days)</i></span><span>%u device%s</span>%s</div>",
                    fmt_num(r->ok7, num), r->d->clients_n, r->d->clients_n == 1 ? "" : "s",
                    r->d->rotating ? "<span>rotating host names</span>" : "");
            row_buttons(&b, r);
            sb_addf(&b, "</li>");
        }
        sb_addf(&b, "</ul><p class=sub>Also as a tab-separated list: <a href='/domains.txt'>domains.txt</a>.</p></details>");
    }
    sb_addf(&b, "<p class=sub>The <b>Learned</b> tag marks a pattern pixelserv found by itself; the others are built in or added by you. "
                "The decisions are kept in <code>domains.list</code> in the certificate folder; a line with just a "
                "pattern there counts as confirmed. A pattern is the registered name (<code>example.com</code>), one label longer "
                "under big mixed services (<code>api.playstation.com</code>); <code>*</code> stands for one label part.</p></section>");
    pthread_mutex_unlock(&dom_lock);
    free(rows);
    return b.p;
}

char *domains_text(void)
{
    sbuf b;
    unsigned day = (unsigned)(time(NULL) / 86400), fail7, ok7;
    int i;
    static const char *const st[] = { "watch", "learned", "confirmed", "not" };

    b.cap = 2048; b.len = 0; b.p = malloc(b.cap);
    if (!b.p) return NULL;
    b.p[0] = '\0';
    sb_addf(&b, "pattern\tstate\tuser\tbuiltin\texpected\tfailed_7d\tserved_7d\tdevices\trotating\tsince\tlearned\n");
    pthread_mutex_lock(&dom_lock);
    for (i = 0; i < tbl_n; i++) {
        const dom_t *d = &tbl[i];
        int bi = d->builtin_seen || domains_builtin_match(d->key);
        sums(d, day, &fail7, &ok7);
        sb_addf(&b, "%s\t%s\t%u\t%d\t%d\t%u\t%u\t%u\t%u\t%ld\t%u\n", d->key, st[d->state], d->user, bi, expected_now(d, bi),
                fail7, ok7, d->clients_n, d->rotating, (long)d->since, d->found);
    }
    pthread_mutex_unlock(&dom_lock);
    return b.p;
}
