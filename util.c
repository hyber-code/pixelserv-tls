#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <openssl/rand.h>
#include "util.h"
#include "logger.h"
#include "certs.h"
#include "clients.h"
#include "domains.h"
#if defined(__GLIBC__) && defined(BACKTRACE)
#include <execinfo.h>
#endif

// stats data
// Only the main thread changes the counters (service threads report through a pipe);
// every other thread only reads them.
ctr_t count = 0;
ctr_t avg = 0;
ctr_t rmx = 0;
ctr_t tav = 0;
ctr_t tmx = 0;
ctr_t ers = 0;
ctr_t tmo = 0;
ctr_t cls = 0;
ctr_t nou = 0;
ctr_t pth = 0;
ctr_t nfe = 0;
ctr_t ufe = 0;
ctr_t gif = 0;
ctr_t bad = 0;
ctr_t txt = 0;
ctr_t jpg = 0;
ctr_t png = 0;
ctr_t swf = 0;
ctr_t ico = 0;
ctr_t oth = 0;
ctr_t sta = 0;
ctr_t stt = 0;
ctr_t noc = 0;
ctr_t rdr = 0;
ctr_t pst = 0;
ctr_t hed = 0;
ctr_t opt = 0;
ctr_t cly = 0;

ctr_t slh = 0;
ctr_t slm = 0;
ctr_t sle = 0;
ctr_t slc = 0;
ctr_t slu = 0;
ctr_t uca = 0;
ctr_t ucb = 0;
ctr_t uce = 0;
ctr_t ush = 0;
ctr_t rtl = 0;
volatile sig_atomic_t kcc = 0;
ctr_t kmx = 0;
float kvg = 0.0;
ctr_t krq = 0;
ctr_t clt = 0;
ctr_t v13 = 0;
ctr_t v12 = 0;
ctr_t v10 = 0;
ctr_t zrt = 0;

// private data
static struct timespec startup_time = {0, 0};
static clockid_t clock_source = CLOCK_MONOTONIC;

void get_time(struct timespec *time) {
  if (clock_gettime(clock_source, time) < 0) {
    if (errno == EINVAL &&
        clock_source == CLOCK_MONOTONIC) {
      clock_source = CLOCK_REALTIME;
      syslog(LOG_WARNING, "clock_gettime() reports CLOCK_MONOTONIC not supported; switching to less accurate CLOCK_REALTIME");
      get_time(time); // try again with new clock setting
    } else {
      // this should never happen
      syslog(LOG_ERR, "clock_gettime() reported failure getting time: %m");
      time->tv_sec = time->tv_nsec = 0;
    }
  }
}

unsigned int process_uptime(void)
{
    struct timespec now;
    get_time(&now);
    return (unsigned int) difftime(now.tv_sec, startup_time.tv_sec);
}

char* get_version(int argc, char* argv[]) {
  char* retbuf = NULL;
  char* optbuf = NULL;
  unsigned int optlen = 0, freeoptbuf = 0;
  unsigned int arglen[argc];

  // capture startup_time if not yet set
  if (!startup_time.tv_sec) {
    get_time(&startup_time);
  }

  // determine total size of all arguments
  for (int i = 1; i < argc; ++i) {
    arglen[i] = strlen(argv[i]) + 1; // add 1 for leading space
    optlen += arglen[i];
  }
  if (optlen > 0) {
    // allocate a buffer to hold all arguments
    optbuf = malloc((optlen * sizeof(char)) + 1);
    if (optbuf) {
      freeoptbuf = 1;
      // concatenate arguments into buffer
      for (int i = 1, optlen = 0; i < argc; ++i) {
        optbuf[optlen] = ' '; // prepend a space to each argument
        strncpy(optbuf + optlen + 1, argv[i], arglen[i]);
        optlen += arglen[i];
      }
      optbuf[optlen] = '\0';
    } else {
      optbuf = " <malloc error>";
    }
  } else {
    optbuf = " <none>";
  }

  if (asprintf(&retbuf, "pixelserv-tls %s (compiled: %s" FEATURE_FLAGS ") options:%s",
          VERSION, __DATE__ " " __TIME__, optbuf) < 1) {
    retbuf = strdup(" <asprintf error>");
  }

  if (freeoptbuf) {
    free(optbuf);
    freeoptbuf = 0;
  }

  return retbuf;
}

#define U(x) ((unsigned long long)(x))

/* Plain text statistics, one line: the format is a public interface for scripts, do not change it */
char* get_stats(void) {
    char* retbuf = NULL;
    unsigned int uptime = process_uptime();
    int sct = sslctx_tbl_get_cnt_total();
    int sch = sslctx_tbl_get_cnt_hit();
    int scm = sslctx_tbl_get_cnt_miss();
    int scp = sslctx_tbl_get_cnt_purge();
    int sst = sslctx_tbl_get_sess_cnt();
    int ssh = sslctx_tbl_get_sess_hit();
    int ssm = sslctx_tbl_get_sess_miss();
    int ssp = sslctx_tbl_get_sess_purge();

    if (asprintf(&retbuf, "%u uts, %d log, %d kcc, %llu kmx, %.2f kvg, %llu krq, %llu req, %llu avg, %llu rmx, %llu tav, %llu tmx, "
        "%llu slh, %llu slm, %llu sle, %llu slc, %llu slu, %llu v13, %llu v12, %llu v10, %llu zrt, %llu uca, %llu ucb, %llu uce, %llu ush, "
        "%d sct, %d sch, %d scm, %d scp, %d ssh, %d ssm, %d ssp, %llu nfe, %llu gif, %llu ico, %llu txt, %llu jpg, %llu png, %llu swf, "
        "%llu ufe, %llu opt, %llu pst, %llu hed, %llu rdr, %llu nou, %llu pth, %llu 204, %llu bad, %llu cls, %llu cly, %llu clt, %llu err",
        uptime, (int)log_get_verb(), (int)kcc, U(kmx), kvg, U(krq), U(count), U(avg), U(rmx), U(tav), U(tmx),
        U(slh), U(slm), U(sle), U(slc), U(slu), U(v13), U(v12), U(v10), U(zrt), U(uca), U(ucb), U(uce), U(ush),
        sct, sch, scm, scp, sst + ssh, ssm, ssp, U(nfe), U(gif), U(ico), U(txt), U(jpg), U(png), U(swf),
        U(ufe), U(opt), U(pst), U(hed), U(rdr), U(nou), U(pth), U(noc), U(bad), U(cls), U(cly), U(clt), U(ers)) < 1)
        retbuf = strdup(" <asprintf error>");
    return retbuf;
}

/* ---- persistent statistics --------------------------------------------- */
/* Counters are saved to <cert dir>/stats.dat (a small text file) on shutdown and every
   10 minutes when something changed, and loaded at start, so they survive restarts and
   reboots. Delete the file while the server is stopped to reset all counters. */

time_t stats_since = 0;
static time_t stats_last_save = 0;
static unsigned long long stats_last_count = (unsigned long long)-1;
static pthread_mutex_t stats_file_lock = PTHREAD_MUTEX_INITIALIZER;

/* gauge: a value that goes up and down; the others only count up */
static const struct { const char *name; ctr_t *val; int gauge; } stats_persist[] = {
    {"count", &count, 0}, {"avg", &avg, 1}, {"rmx", &rmx, 1}, {"tav", &tav, 1}, {"tmx", &tmx, 1}, {"ers", &ers, 0},
    {"tmo", &tmo, 0}, {"cls", &cls, 0}, {"nou", &nou, 0}, {"pth", &pth, 0}, {"nfe", &nfe, 0}, {"ufe", &ufe, 0},
    {"gif", &gif, 0}, {"bad", &bad, 0}, {"txt", &txt, 0}, {"jpg", &jpg, 0}, {"png", &png, 0}, {"swf", &swf, 0},
    {"ico", &ico, 0}, {"oth", &oth, 0}, {"sta", &sta, 0}, {"stt", &stt, 0}, {"noc", &noc, 0}, {"rdr", &rdr, 0},
    {"pst", &pst, 0}, {"hed", &hed, 0}, {"opt", &opt, 0}, {"cly", &cly, 0}, {"slh", &slh, 0}, {"slm", &slm, 0},
    {"sle", &sle, 0}, {"slc", &slc, 0}, {"slu", &slu, 0}, {"uca", &uca, 0}, {"ucb", &ucb, 0}, {"uce", &uce, 0},
    {"ush", &ush, 0}, {"rtl", &rtl, 0}, {"kmx", &kmx, 1}, {"krq", &krq, 1}, {"clt", &clt, 0}, {"v13", &v13, 0},
    {"v12", &v12, 0}, {"v10", &v10, 0}, {"zrt", &zrt, 0}
};
#define STATS_N (sizeof stats_persist / sizeof stats_persist[0])

void stats_save(const char *dir)
{
    char path[PIXELSERV_MAX_PATH], tmp[PIXELSERV_MAX_PATH];
    FILE *fp;
    size_t i;
    if (!dir) return;
    pthread_mutex_lock(&stats_file_lock);    /* the timer thread, a reset and shutdown can all save */
    if (!stats_since) stats_since = time(NULL);
    snprintf(path, sizeof path, "%s/stats.dat", dir);
    snprintf(tmp, sizeof tmp, "%s/stats.dat.tmp", dir);
    if (!(fp = fopen(tmp, "w"))) {
        static int warned;      /* statistics that cannot be saved would silently start from zero again: say so once */
        if (!warned++)
            log_msg(LGG_ERR, "cannot save the statistics to %s: %m. The folder must be writable by the pixelserv-tls user", tmp);
        pthread_mutex_unlock(&stats_file_lock);
        return;
    }
    fprintf(fp, "pixelserv-stats 1\nsince %ld\n", (long)stats_since);
    for (i = 0; i < STATS_N; i++)
        fprintf(fp, "%s %llu\n", stats_persist[i].name, U(*stats_persist[i].val));
    fprintf(fp, "kvg %.3f\n", kvg);
    if (fclose(fp) == 0)
        rename(tmp, path);   /* atomic replace: a power cut never leaves a half-written file */
    else
        remove(tmp);
    stats_last_save = time(NULL);
    stats_last_count = count;
    pthread_mutex_unlock(&stats_file_lock);
    clients_save(dir);
    domains_save();
}

/* Reset: a random token generated at start is embedded in the statistics page; only a request
   carrying it can reset the counters, so a web page on another site cannot trigger a reset. */
static char stats_token[33];

void stats_token_init(void)
{
    unsigned char r[16];
    int i;
    if (RAND_bytes(r, sizeof r) != 1) {
        /* no secure randomness: leave the token empty, which disables the reset button */
        stats_token[0] = '\0';
        return;
    }
    for (i = 0; i < (int)sizeof r; i++)
        snprintf(stats_token + 2 * i, 3, "%02x", r[i]);
}

int stats_reset_requested(const char *path, const char *stats_url)
{
    size_t n = strlen(stats_url);
    if (!stats_token[0] || strncmp(path, stats_url, n) || strncmp(path + n, "?reset=", 7))
        return 0;
    return strcmp(path + n + 7, stats_token) == 0;
}

int stats_token_ok(const char *tok)
{
    return stats_token[0] && !strcmp(tok, stats_token);
}

void stats_reset(const char *dir)
{
    size_t i;
    for (i = 0; i < STATS_N; i++)
        *stats_persist[i].val = 0;
    kvg = 0.0;
    stats_seed_ema();
    sslctx_tbl_reset_counters();
    clients_reset();
    domains_reset();
    stats_since = time(NULL);
    log_msg(LGG_NOTICE, "statistics reset from the statistics page");
    stats_save(dir);
}

void stats_save_periodic(const char *dir)
{
    if (stats_last_count == count || time(NULL) - stats_last_save < 600)
        return;
    stats_save(dir);
}

void stats_load(const char *dir)
{
    char path[PIXELSERV_MAX_PATH], line[96], name[32], val[40];
    FILE *fp;
    size_t i;
    if (!dir) return;
    snprintf(path, sizeof path, "%s/stats.dat", dir);
    if (!(fp = fopen(path, "r"))) {
        stats_since = time(NULL);
        return;
    }
    if (!fgets(line, sizeof line, fp) || strncmp(line, "pixelserv-stats 1", 17)) {
        log_msg(LGG_WARNING, "ignoring %s: unknown format", path);
        fclose(fp);
        stats_since = time(NULL);
        return;
    }
    while (fgets(line, sizeof line, fp)) {
        if (sscanf(line, "%31s %39s", name, val) != 2)
            continue;
        if (!strcmp(name, "kvg")) {
            kvg = (float)atof(val);
            if (!(kvg >= 0.0f) || kvg > 1e9f) kvg = 0.0f;
            continue;
        }
        if (val[0] < '0' || val[0] > '9')
            continue;
        if (!strcmp(name, "since")) { stats_since = (time_t)strtoull(val, NULL, 10); continue; }
        for (i = 0; i < STATS_N; i++)
            if (!strcmp(name, stats_persist[i].name)) { *stats_persist[i].val = strtoull(val, NULL, 10); break; }
    }
    fclose(fp);
    if (!stats_since) stats_since = time(NULL);
    stats_last_count = count;
    stats_last_save = time(NULL);
    stats_seed_ema();
    log_msg(LGG_NOTICE, "restored statistics from %s (%llu requests so far)", path, U(count));
}

/* ---- Prometheus text format ------------------------------------------------------------- */

void sb_addf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (!b->p) return;
    for (;;) {
        va_start(ap, fmt);
        n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
        va_end(ap);
        if (n < 0) { b->p[b->len] = '\0'; return; }
        if ((size_t)n < b->cap - b->len) { b->len += n; return; }
        size_t ncap = b->cap * 2 + n + 1;
        char *np = realloc(b->p, ncap);
        if (!np) { free(b->p); b->p = NULL; return; }
        b->p = np;
        b->cap = ncap;
    }
}

char* get_metrics(void)
{
    sbuf b;
    size_t i;
    int days = ca_days_left();

    b.cap = 8192; b.len = 0; b.p = malloc(b.cap);
    if (!b.p) return NULL;
    b.p[0] = '\0';
    for (i = 0; i < STATS_N; i++)
        sb_addf(&b, "# TYPE pixelserv_%s%s %s\npixelserv_%s%s %llu\n",
                stats_persist[i].name, stats_persist[i].gauge ? "" : "_total", stats_persist[i].gauge ? "gauge" : "counter",
                stats_persist[i].name, stats_persist[i].gauge ? "" : "_total", U(*stats_persist[i].val));
    sb_addf(&b, "# TYPE pixelserv_uptime_seconds gauge\npixelserv_uptime_seconds %u\n", process_uptime());
    sb_addf(&b, "# TYPE pixelserv_threads_active gauge\npixelserv_threads_active %d\n", (int)kcc);
    sb_addf(&b, "# TYPE pixelserv_cert_cache_entries gauge\npixelserv_cert_cache_entries %d\n", sslctx_tbl_get_cnt_total());
    sb_addf(&b, "# TYPE pixelserv_cert_cache_hits_total counter\npixelserv_cert_cache_hits_total %d\n", sslctx_tbl_get_cnt_hit());
    sb_addf(&b, "# TYPE pixelserv_cert_cache_misses_total counter\npixelserv_cert_cache_misses_total %d\n", sslctx_tbl_get_cnt_miss());
    sb_addf(&b, "# TYPE pixelserv_cert_files gauge\npixelserv_cert_files %d\n", cert_files_count());
    if (days != INT_MAX)
        sb_addf(&b, "# TYPE pixelserv_ca_days_left gauge\npixelserv_ca_days_left %d\n", days);
    return b.p;
}

/* ---- HTML statistics page ------------------------------------------------ */

int listen_families = 0;

void sb_addesc(sbuf *b, const char *s)
{
    for (; s && *s; s++) {
        switch (*s) {
            case '&': sb_addf(b, "&amp;"); break;
            case '<': sb_addf(b, "&lt;"); break;
            case '>': sb_addf(b, "&gt;"); break;
            case '"': sb_addf(b, "&quot;"); break;
            case '\'': sb_addf(b, "&#39;"); break;
            default: sb_addf(b, "%c", *s);
        }
    }
}

/* 1234567 -> "1,234,567" */
const char *fmt_num(unsigned long long v, char *out)
{
    char raw[32];
    int n = snprintf(raw, sizeof raw, "%llu", v), i, o = 0;
    for (i = 0; i < n; i++) {
        if (i > 0 && (n - i) % 3 == 0) out[o++] = ',';
        out[o++] = raw[i];
    }
    out[o] = '\0';
    return out;
}

static double pct(double part, double whole) { return whole > 0 ? 100.0 * part / whole : 0.0; }

static void html_row(sbuf *b, const char *label, const char *code, unsigned long long v, const char *unit)
{
    char num[40];
    sb_addf(b, "<tr><td class=l>%s <span class=c>%s</span></td><td class=v>%s%s</td></tr>",
            label, code, fmt_num(v, num), unit);
}

static void tile(sbuf *b, const char *cls, const char *big, const char *label, const char *detail)
{
    sb_addf(b, "<div class=tile><div class='n%s'>%s</div><div class=t>%s</div>", cls, big, label);
    if (detail && *detail)
        sb_addf(b, "<div class=d>%s</div>", detail);
    sb_addf(b, "</div>");
}

/* The page is built for phones first: a single column of tiles and cards that widens on larger screens. */
static const char stats_css[] =
  "<style>"
  ":root{color-scheme:light dark;--bg:#f4f5f8;--card:#fff;--fg:#1b2230;--mute:#667085;--line:#e4e7ec;--ok:#16a34a;--warn:#c27803;--bad:#d92d20;--info:#2563eb;--acc:#2563eb}"
  "@media (prefers-color-scheme:dark){:root:not([data-theme]){--bg:#0f1319;--card:#181e27;--fg:#e8ecf2;--mute:#8d97a6;--line:#27303d;--ok:#3ecf7a;--warn:#f0b13a;--bad:#f26d6d;--info:#6aa5f5;--acc:#6aa5f5}}"
  ":root[data-theme=light]{color-scheme:light;--bg:#f4f5f8;--card:#fff;--fg:#1b2230;--mute:#667085;--line:#e4e7ec;--ok:#16a34a;--warn:#c27803;--bad:#d92d20;--info:#2563eb;--acc:#2563eb}"
  ":root[data-theme=dark]{color-scheme:dark;--bg:#0f1319;--card:#181e27;--fg:#e8ecf2;--mute:#8d97a6;--line:#27303d;--ok:#3ecf7a;--warn:#f0b13a;--bad:#f26d6d;--info:#6aa5f5;--acc:#6aa5f5}"
  ":root[data-theme=mono]{color-scheme:light;--bg:#fff;--card:#fff;--fg:#000;--mute:#444;--line:#000;--ok:#000;--warn:#555;--bad:#000;--info:#999;--acc:#000}"
  "[data-theme=mono] .tile,[data-theme=mono] .card,[data-theme=mono] .note,[data-theme=mono] .dev{border-color:#000}[data-theme=mono] .good,[data-theme=mono] .mid,[data-theme=mono] .poor{color:#000}[data-theme=mono] .poor{text-decoration:underline}[data-theme=mono] .bar{background:#fff;border:1px solid #000}[data-theme=mono] .s1{background:#000}[data-theme=mono] .s2{background:#777}[data-theme=mono] .s3{background:#bbb}[data-theme=mono] .s4{background:#e2e2e2;box-shadow:inset 0 0 0 1px #000}[data-theme=mono] .s5{background:repeating-linear-gradient(45deg,#000 0 2px,#fff 2px 5px)}[data-theme=mono] .s6{background:repeating-linear-gradient(90deg,#000 0 1px,#fff 1px 4px);opacity:1}[data-theme=mono] .s7{background:repeating-linear-gradient(0deg,#000 0 1px,#fff 1px 4px);opacity:1}[data-theme=mono] .leg b{border:1px solid #000}"
  "@media print{:root{--bg:#fff;--card:#fff;--fg:#000;--line:#000}.ig,button,footer label{display:none}}"
  "*{box-sizing:border-box}html{overflow-x:hidden}body{margin:0;overflow-wrap:anywhere;background:var(--bg);color:var(--fg);font:15px/1.5 system-ui,-apple-system,Segoe UI,Roboto,sans-serif;-webkit-text-size-adjust:100%}"
  "main{max-width:1100px;margin:0 auto;padding:14px 14px 28px}"
  "header{display:flex;flex-wrap:wrap;gap:6px 12px;align-items:center;justify-content:space-between;margin:6px 0 4px}"
  "h1{font-size:22px;margin:0;letter-spacing:-.01em}"
  "h2{font-size:12px;letter-spacing:.07em;text-transform:uppercase;color:var(--mute);margin:0 0 8px}h2.sec{margin:22px 2px 8px}"
  ".sub{color:var(--mute);font-size:13px;word-break:break-word}.meta{color:var(--mute);font-size:13px;margin:0 0 14px}"
  ".chip{font-size:13px;font-weight:600;padding:3px 11px;border-radius:99px;border:1px solid currentColor}"
  ".tiles{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin-bottom:14px}.tiles>*,.grid>*,.devs>*{min-width:0}"
  "@media(min-width:640px){.tiles{grid-template-columns:repeat(auto-fit,minmax(150px,1fr))}}"
  ".tile,.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:13px 14px}"
  ".tile .n{font-size:25px;font-weight:650;line-height:1.15;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.tile .n.sm{font-size:21px;line-height:1.3}.tile .t{color:var(--mute);font-size:13px}.tile .d{color:var(--mute);font-size:12px;margin-top:2px}"
  ".good{color:var(--ok)}.mid{color:var(--warn)}.poor{color:var(--bad)}"
  ".note{border-left:4px solid var(--warn);background:var(--card);border-radius:8px;padding:10px 14px;margin:0 0 10px;border-top:1px solid var(--line);border-right:1px solid var(--line);border-bottom:1px solid var(--line)}"
  ".note.bad{border-left-color:var(--bad)}.note.ok{border-left-color:var(--ok)}.note.info{border-left-color:var(--mute)}"
  ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,310px),1fr));gap:10px}"
  "table{width:100%;border-collapse:collapse}td{padding:5px 0;border-top:1px solid var(--line)}tr:first-child td{border-top:0}"
  ".l{color:var(--fg)}.c{color:var(--mute);font:11px ui-monospace,Menlo,Consolas,monospace;margin-left:4px}.v{text-align:right;font-variant-numeric:tabular-nums;white-space:nowrap;padding-left:12px}"
  "code{font:12px ui-monospace,Menlo,Consolas,monospace;word-break:break-all}"
  ".s1{background:var(--ok)}.s2{background:var(--info)}.s3{background:var(--warn)}.s4{background:var(--ok);opacity:.55}.s5{background:var(--bad)}.s6{background:var(--mute);opacity:.4}.s7{background:var(--mute);opacity:.7}"
  ".bar{display:flex;height:12px;border-radius:6px;overflow:hidden;background:var(--line);margin:4px 0 10px}.bar i{display:block;height:100%}"
  ".leg{display:flex;flex-wrap:wrap;gap:4px 14px;font-size:12px;color:var(--mute);margin-bottom:8px}.leg b{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:5px;vertical-align:-1px}"
  ".devs{list-style:none;margin:10px 0 0;padding:0;display:grid;gap:8px}"
  ".dev{position:relative;border:1px solid var(--line);border-left:4px solid var(--ok);border-radius:10px;padding:9px 12px;background:var(--bg)}"
  ".dev.bad{border-left-color:var(--bad)}.dev.mid{border-left-color:var(--warn)}.dev.dim{border-left-color:var(--mute);opacity:.75}.dev.plain{border-left-color:var(--line)}"
  ".tag{display:inline-block;font-size:11px;line-height:16px;padding:0 7px;border:1px solid var(--line);border-radius:9px;color:var(--mute)}"
  ".dh{display:flex;flex-wrap:wrap;gap:2px 10px;align-items:baseline;padding-right:84px}.dn{font-size:15px;word-break:break-word}.dm{color:var(--mute);font-size:12px}"
  ".da{margin:2px 0}.ds{display:flex;flex-wrap:wrap;gap:2px 14px;font-size:13px;color:var(--mute)}.ds b{color:var(--fg)}.ds i{font-style:normal;font-size:11px}"
  ".dv{font-size:13px;margin-top:4px}"
  "button{font:inherit;font-size:12px;color:var(--fg);background:var(--card);border:1px solid var(--line);border-radius:6px;padding:3px 9px;cursor:pointer}button:hover{border-color:var(--acc)}"
  ".ig{position:absolute;top:8px;right:8px}.db{display:block;margin-top:6px}"
  "details{margin-top:10px}summary{cursor:pointer;color:var(--acc);font-size:13px}details.ver{margin:-8px 0 14px}"
  "details.more{margin:22px 0 0}details.more>summary{font-size:12px;font-weight:700;letter-spacing:.07em;text-transform:uppercase;color:var(--mute);margin:0 2px 8px;padding:4px 0}details.more>summary:hover{color:var(--acc)}"
  "footer{color:var(--mute);font-size:12px;margin:18px 0 6px;display:flex;flex-wrap:wrap;gap:8px 16px;justify-content:space-between;align-items:center}footer span{display:flex;flex-wrap:wrap;gap:6px 12px;align-items:center}"
  "a{color:var(--acc)}select{font:inherit;font-size:12px;background:var(--card);color:var(--fg);border:1px solid var(--line);border-radius:6px;padding:2px 4px}"
  "</style>";

static const char stats_theme_head[] =
  "<script>try{var th=localStorage.getItem('pxtheme');if(th)document.documentElement.setAttribute('data-theme',th)}catch(e){}</script>";

static const char stats_js[] =
  "<script>(function(){var t,c=document.getElementById('ar');"
  /* a button or the 15 s refresh reloads the page: keep the opened lists open and the place on the page
     (a manual refresh starts folded again) */
  "function keep(){try{var o=[];document.querySelectorAll('details[id]').forEach(function(d){if(d.open)o.push(d.id)});"
  "sessionStorage.setItem('pxopen',o.join(','));sessionStorage.setItem('pxy',scrollY)}catch(e){}}"
  "try{var op=sessionStorage.getItem('pxopen');if(op!==null){sessionStorage.removeItem('pxopen');op.split(',').forEach(function(i){var d=i&&document.getElementById(i);if(d)d.open=true})}}catch(e){}"
  "function s(){clearTimeout(t);if(c&&c.checked){t=setTimeout(function(){keep();location.reload()},15000)}}"
  "try{c.checked=localStorage.getItem('pxar')=='1'}catch(e){}"
  "if(c){c.addEventListener('change',function(){try{localStorage.setItem('pxar',c.checked?'1':'0')}catch(e){}s()});s()}"
  "try{var y=sessionStorage.getItem('pxy');if(y){sessionStorage.removeItem('pxy');scrollTo(0,+y)}}catch(e){}"
  "var m=document.getElementById('th');if(m){var v=document.documentElement.getAttribute('data-theme')||'';m.value=v;m.addEventListener('change',function(){"
  "try{if(m.value){localStorage.setItem('pxtheme',m.value);document.documentElement.setAttribute('data-theme',m.value)}else{localStorage.removeItem('pxtheme');document.documentElement.removeAttribute('data-theme')}}catch(e){}})}"
  "var k=document.body.getAttribute('data-t');"
  "var lv=document.getElementById('lv');if(lv)lv.addEventListener('change',function(){location.href='/log='+lv.value+'&k='+k});"
  "document.addEventListener('click',function(e){var b=e.target.closest&&e.target.closest('button[data-k]');if(b){keep();location.href=location.pathname+'?'+b.getAttribute('data-a')+'='+encodeURIComponent(b.getAttribute('data-k'))+'&k='+k}"
  "if(e.target.id=='rs'&&confirm('Reset all statistics, including the device list, to zero? This cannot be undone.'))location.href=location.pathname+'?reset='+k})})()</script>";

static void fmt_uptime(unsigned int up, char *out, size_t n)
{
    if (up >= 86400)
        snprintf(out, n, "%dd %dh %dm", (int)(up / 86400), (int)(up % 86400) / 3600, (int)(up % 3600) / 60);
    else if (up >= 3600)
        snprintf(out, n, "%dh %dm", (int)(up / 3600), (int)(up % 3600) / 60);
    else
        snprintf(out, n, "%dm %ds", (int)(up / 60), (int)(up % 60));
}

char* get_stats_html(const char* version, const char* txt_url)
{
    sbuf b;
    char n1[40], n2[40], n3[64], n4[96], since[32] = "";
    unsigned long long req = count, https_total, tls_total, app_exp, dev_exp, slu_real, ok_total;
    double ok_pct, hit_pct, t13_pct;
    unsigned int up = process_uptime();
    int sct = sslctx_tbl_get_cnt_total(), sch = sslctx_tbl_get_cnt_hit();
    int scm = sslctx_tbl_get_cnt_miss(), scp = sslctx_tbl_get_cnt_purge();
    int sst = sslctx_tbl_get_sess_cnt(), ssh = sslctx_tbl_get_sess_hit();
    int ssm = sslctx_tbl_get_sess_miss(), ssp = sslctx_tbl_get_sess_purge();
    int days = ca_days_left(), attention = clients_attention_count(), seen = clients_seen_count(NULL, NULL);
    int status;     /* 0 good, 1 attention, 2 problem */
    const char *cls_ok, *families;
    char *dev;

    b.cap = 32768; b.len = 0; b.p = malloc(b.cap);
    if (!b.p) return NULL;
    b.p[0] = '\0';

    /* What the page counts, in one place. Failed handshakes ("slu") fall into three parts:
       - app telemetry: apps ignore a CA you install, so these fail for ever; by today's decisions, so a
         pattern marked or learned later also moves its past failures here (domains.c)
       - devices that cannot or need not install the CA: TVs, consoles, devices you ignored (clients.c)
       - the rest. Only those count against the acceptance rate.
       A connection that completed the handshake and then closed without a request ("slc") trusted the
       certificate, so it counts as accepted.
       The chip says "Needs attention" only when you can do something: a device most likely lacks the
       CA certificate (install it or press Ignore), or the CA expires soon. "Problem" only when it has expired. */
    app_exp = domains_expected_total();
    if (app_exp > slu) app_exp = slu;
    dev_exp = clients_excluded_total();
    if (dev_exp > slu - app_exp) dev_exp = slu - app_exp;
    slu_real = slu - app_exp - dev_exp;
    ok_total = slh + slc;
    https_total = slh + slm + sle + slc + slu_real;
    tls_total = v13 + v12 + v10;
    ok_pct = pct(ok_total, https_total);
    hit_pct = pct(sch, (double)sch + scm);
    t13_pct = pct(v13, tls_total);

    status = 0;
    if (attention > 0 || days < PIXEL_CA_WARN_DAYS)
        status = 1;
    if (days < 0)
        status = 2;

    if (stats_since) {
        time_t t0 = stats_since;
        struct tm tmv;
        if (localtime_r(&t0, &tmv)) strftime(since, sizeof since, "%d %b %Y", &tmv);
    }
    families = (listen_families & 3) == 3 ? "IPv4 and IPv6" : (listen_families & 2) ? "IPv6" : "IPv4";
    fmt_uptime(up, n3, sizeof n3);

    sb_addf(&b, "<!DOCTYPE html><html lang=en><head><meta charset=utf-8>"
                "<meta name=viewport content='width=device-width,initial-scale=1'>"
                "<link rel=icon href='/favicon.ico' type='image/x-icon'><title>pixelserv-tls statistics</title>%s%s</head><body data-t='%s'><main>",
            stats_css, stats_theme_head, stats_token);

    sb_addf(&b, "<header><h1>pixelserv-tls</h1><span class='chip %s'>%s</span></header>",
            status == 0 ? "good" : status == 1 ? "mid" : "poor",
            status == 0 ? "All good" : status == 1 ? "Needs attention" : "Problem");
    sb_addf(&b, "<p class=meta>Up %s &middot; listening on %s", n3, families);
    if (days != INT_MAX)
        sb_addf(&b, " &middot; CA %s", days < 0 ? "expired" : "valid for another ");
    if (days != INT_MAX && days >= 0)
        sb_addf(&b, "%s days", fmt_num(days, n1));
    if (since[0])
        sb_addf(&b, " &middot; counting since %s", since);
    sb_addf(&b, "</p><details class=ver><summary>Version and options</summary><p class=sub>");
    sb_addesc(&b, version);
    sb_addf(&b, "</p></details>");

    /* key numbers */
    cls_ok = https_total >= 20 && ok_pct >= 80 ? " good" : "";      /* information only: never orange or red */
    sb_addf(&b, "<section class=tiles>");
    snprintf(n4, sizeof n4, "%d ms average, %d ms slowest", (int)tav, (int)tmx);
    snprintf(n3, sizeof n3, "Requests%s%s", since[0] ? " since " : "", since);
    tile(&b, "", fmt_num(req, n1), n3, n4);
    {
        char big[32], det[96];
        /* nothing counted yet (fresh start or reset): a dash, not a "0.0%" that reads like a failure */
        if (https_total > 0)
            snprintf(big, sizeof big, "%.1f%%", ok_pct);
        else
            snprintf(big, sizeof big, "&ndash;");
        if (app_exp + dev_exp)
            snprintf(det, sizeof det, "%s of %s; %s expected failures left out", fmt_num(ok_total, n1), fmt_num(https_total, n2), fmt_num(app_exp + dev_exp, n3));
        else
            snprintf(det, sizeof det, "%s of %s attempts", fmt_num(ok_total, n1), fmt_num(https_total, n2));
        tile(&b, cls_ok, big, "HTTPS accepted", det);
        snprintf(big, sizeof big, "%d", attention);
        snprintf(det, sizeof det, "<a href='#devices'>of %d devices seen</a>", seen);
        tile(&b, attention > 0 ? " mid" : (seen > 0 ? " good" : ""), big, "Devices to check", det);
        if (sch + scm > 0)
            snprintf(big, sizeof big, "%.1f%%", hit_pct);
        else
            snprintf(big, sizeof big, "&ndash;");
        snprintf(det, sizeof det, "%d certs stored, %d files on disk", sct, cert_files_count());
        tile(&b, (sch + scm) >= 20 && hit_pct >= 90 ? " good" : "", big, "Cert cache hits", det);
        if (tls_total > 0)
            snprintf(big, sizeof big, "%.0f%%", t13_pct);
        else
            snprintf(big, sizeof big, "&ndash;");
        snprintf(det, sizeof det, "of %s TLS connections", fmt_num(tls_total, n1));
        tile(&b, "", big, "TLS 1.3", det);
        snprintf(big, sizeof big, "%d / %d", (int)kcc, (int)kmx);
        snprintf(det, sizeof det, "%.2f requests per thread", kvg);
        tile(&b, "", big, "Threads busy / max", det);
    }
    sb_addf(&b, "</section>");

    /* notes: orange or red only for something you can act on; the rest is plain information */
    if (attention > 0)
        sb_addf(&b, "<div class=note><b>%d device%s most likely %s not have the CA certificate installed.</b> Install "
                    "<a href='/ca.crt'>ca.crt</a> on %s, or press Ignore in the <a href='#devices'>device list</a> if %s cannot take it.</div>",
                attention, attention == 1 ? "" : "s", attention == 1 ? "does" : "do", attention == 1 ? "it" : "them", attention == 1 ? "it" : "they");
    if (days < PIXEL_CA_WARN_DAYS)
        sb_addf(&b, "<div class='note bad'><b>The CA certificate %s.</b> Create a new CA and install it on your devices "
                    "before HTTPS stops working.</div>", days < 0 ? "has expired" : "expires soon");
    /* settings to look at some day: shown, but they do not change the chip */
    if (cert_files_count() >= cert_files_limit() && cert_files_limit() > 0)
        sb_addf(&b, "<div class='note info'><b>The certificate limit (%d files) is reached</b>, so new hosts get no certificate. "
                    "Delete unused certificate files or raise the limit with -C.</div>", cert_files_limit());
    if (clt > 0)
        sb_addf(&b, "<div class='note info'><b>All service threads were busy %s times</b> and those requests were dropped. "
                    "A higher thread limit (-T) helps if this keeps growing.</div>", fmt_num(clt, n1));

    /* devices and app telemetry first: the only parts of the page you can act on. The counter tables
       follow, folded away behind one click (the page script keeps them open across a refresh). */
    if ((dev = clients_html()) != NULL) {
        sb_addf(&b, "%s", dev);
        free(dev);
    }
    if ((dev = domains_html()) != NULL) {
        sb_addf(&b, "%s", dev);
        free(dev);
    }

    sb_addf(&b, "<details id=dt class=more><summary>Details: all counters</summary><section class=grid>");

    /* HTTPS outcome */
    sb_addf(&b, "<div class=card><h2>HTTPS outcome</h2>");
    /* the bar shows only what counts, from good to bad; expected failures are one line under it */
    if (https_total > 0) {
        double all = (double)https_total;
        sb_addf(&b, "<div class=bar><i class=s1 style='width:%.2f%%'></i><i class=s4 style='width:%.2f%%'></i>"
                    "<i class=s2 style='width:%.2f%%'></i><i class=s3 style='width:%.2f%%'></i><i class=s5 style='width:%.2f%%'></i></div>",
                pct(slh, all), pct(slc, all), pct(slm, all), pct(sle, all), pct(slu_real, all));
        sb_addf(&b, "<div class=leg><span><b class=s1></b>accepted</span><span><b class=s4></b>accepted, no request</span>"
                    "<span><b class=s2></b>no certificate</span><span><b class=s3></b>unusable cert</span><span><b class=s5></b>other failures</span></div>");
    }
    if (app_exp + dev_exp > 0)
        sb_addf(&b, "<p class=sub>Not in the bar (expected): %s app telemetry, %s from TVs, consoles and ignored devices.</p>",
                fmt_num(app_exp, n1), fmt_num(dev_exp, n2));
    sb_addf(&b, "<table>");
    html_row(&b, "Accepted", "slh", slh, "");
    html_row(&b, "Accepted, then closed without a request", "slc", slc, "");
    html_row(&b, "App telemetry, expected <a href='#telemetry'>(see above)</a>", "app", app_exp, "");
    html_row(&b, "TVs, consoles and ignored devices, expected", "dev", dev_exp, "");
    html_row(&b, "Rejected, no certificate", "slm", slm, "");
    html_row(&b, "Rejected, certificate unusable", "sle", sle, "");
    html_row(&b, "Other failed handshakes", "slu", slu_real, "");
    sb_addf(&b, "</table></div>");

    /* handshake errors */
    sb_addf(&b, "<div class=card><h2>Why handshakes failed (reported by clients)</h2><p class=sub>All failures, including the expected app telemetry.</p><table>");
    html_row(&b, "Unknown CA", "uca", uca, "");
    html_row(&b, "Bad certificate", "ucb", ucb, "");
    html_row(&b, "Unknown certificate", "uce", uce, "");
    html_row(&b, "Shut down after ServerHello", "ush", ush, "");
    html_row(&b, "Client only speaks TLS 1.1 or older (refused)", "rtl", rtl, "");
    sb_addf(&b, "</table></div>");

    /* TLS versions */
    sb_addf(&b, "<div class=card><h2>TLS versions</h2><table>");
    html_row(&b, "TLS 1.3", "v13", v13, "");
    html_row(&b, "TLS 1.2", "v12", v12, "");
    html_row(&b, "TLS 1.0", "v10", v10, "");
    sb_addf(&b, "</table></div>");

    /* requests */
    sb_addf(&b, "<div class=card><h2>Requests</h2><table>");
    html_row(&b, "Total (HTTP and HTTPS)", "req", req, "");
    html_row(&b, "Average size", "avg", avg, " bytes");
    html_row(&b, "Largest", "rmx", rmx, " bytes");
    html_row(&b, "Average processing time", "tav", tav, " ms");
    html_row(&b, "Slowest processing time", "tmx", tmx, " ms");
    html_row(&b, "Log level (0 to 5)", "log", log_get_verb(), "");
    html_row(&b, "Max requests, one thread", "krq", krq, "");
    sb_addf(&b, "</table></div>");

    /* caches */
    sb_addf(&b, "<div class=card><h2>Caches</h2><table>");
    html_row(&b, "Certificates in cache", "sct", sct, "");
    html_row(&b, "Certificate reuses", "sch", sch, "");
    html_row(&b, "Certificate misses", "scm", scm, "");
    html_row(&b, "Certificate purges", "scp", scp, "");
    html_row(&b, "Certificate files on disk", "", cert_files_count(), "");
    html_row(&b, "TLS session reuses", "ssh", sst + ssh, "");
    html_row(&b, "TLS session misses", "ssm", ssm, "");
    html_row(&b, "TLS session purges", "ssp", ssp, "");
    sb_addf(&b, "</table></div>");

    /* what was requested */
    sb_addf(&b, "<div class=card><h2>What was requested (GET)</h2><table>");
    html_row(&b, "Server-side scripting", "nfe", nfe, "");
    html_row(&b, "JavaScript", "txt", txt, "");
    html_row(&b, "GIF", "gif", gif, "");
    html_row(&b, "ICO", "ico", ico, "");
    html_row(&b, "JPG", "jpg", jpg, "");
    html_row(&b, "PNG", "png", png, "");
    html_row(&b, "SWF", "swf", swf, "");
    html_row(&b, "WebP, SVG, CSS, JSON", "oth", oth, "");
    html_row(&b, "Unknown file extension", "ufe", ufe, "");
    sb_addf(&b, "</table></div>");

    /* methods and responses */
    sb_addf(&b, "<div class=card><h2>Methods and responses</h2><table>");
    html_row(&b, "204 and connectivity checks", "204", noc, "");
    html_row(&b, "OPTIONS", "opt", opt, "");
    html_row(&b, "POST", "pst", pst, "");
    html_row(&b, "HEAD", "hed", hed, "");
    html_row(&b, "Redirects", "rdr", rdr, "");
    html_row(&b, "Empty URL", "nou", nou, "");
    html_row(&b, "Malformed URL", "pth", pth, "");
    html_row(&b, "Unknown request (501)", "bad", bad, "");
    sb_addf(&b, "</table></div>");

    /* dropped */
    sb_addf(&b, "<div class=card><h2>Dropped requests</h2><table>");
    html_row(&b, "Client left, no request sent", "cls", cls, "");
    html_row(&b, "Client left before the response (normal for apps)", "cly", cly, "");
    html_row(&b, "All service threads busy", "clt", clt, "");
    html_row(&b, "Unknown reason", "err", ers, "");
    sb_addf(&b, "</table></div>");

    sb_addf(&b, "</section></details>");

    sb_addf(&b, "<footer><span>Short codes are the counter names of the text version");
    if (txt_url && *txt_url) {
        sb_addf(&b, ": <a href='");
        sb_addesc(&b, txt_url);
        sb_addf(&b, "'>text</a>");
    }
    sb_addf(&b, " &middot; <a href='/metrics'>metrics</a> &middot; <a href='/clients.txt'>devices</a> &middot; <a href='/domains.txt'>telemetry</a> &middot; <a href='/ca.crt'>ca.crt</a></span>"
                "<span><label>Theme <select id=th><option value=''>Auto</option><option value=light>Light</option>"
                "<option value=dark>Dark</option><option value=mono>Black &amp; white</option></select></label> "
                "<label><input type=checkbox id=ar> refresh every 15 s</label> ");
    {   /* log level: changed through /log=N with the page key */
        static const char *const lv_names[] = { "0 critical", "1 errors", "2 warnings", "3 notices", "4 info", "5 debug" };
        int cur = log_get_verb(), i;
        sb_addf(&b, "<label>Log <select id=lv>");
        for (i = 0; i <= 5; i++)
            sb_addf(&b, "<option value=%d%s>%s</option>", i, i == cur ? " selected" : "", lv_names[i]);
        sb_addf(&b, "</select></label> ");
    }
    sb_addf(&b, "<button type=button id=rs>Reset statistics</button></span></footer></main>%s</body></html>\r\n",
                stats_js);
    (void)scp; (void)ssp;
    return b.p;
}

// Use SMA for the first 500 samples approximated by # of requets. Use EMA afterwards
float ema(float curr, int new, int *cnt) {
    if (count < 500) {
      curr *= *cnt;
      curr = (curr + new) / ++(*cnt);
    } else
      curr += 0.002 * (new - curr);
    return curr;
}

/* moving averages of the request size, processing time and requests per thread */
static float favg, ftav;
static int favg_cnt, ftav_cnt, kvg_cnt;

/* after the statistics were restored (or reset) continue from them instead of from zero */
void stats_seed_ema(void)
{
    int n = count < 500 ? (int)count : 500;
    favg = (float)avg;
    ftav = (float)tav;
    favg_cnt = ftav_cnt = kvg_cnt = n;
}

void stats_add_request(int rx_total, double run_time, int timed_out)
{
    if (rx_total > 0) {
        favg = ema(favg, rx_total, &favg_cnt);
        avg = (ctr_t)(favg + 0.5);
        if ((ctr_t)rx_total > rmx)
            rmx = rx_total;
    }
    if (!timed_out && rx_total > 0) {
        ftav = ema(ftav, (int)run_time, &ftav_cnt);
        tav = (ctr_t)(ftav + 0.5);
        if (run_time + 0.5 > tmx)
            tmx = (ctr_t)(run_time + 0.5);
    }
}

void stats_add_thread(int requests)
{
    kvg = ema(kvg, requests, &kvg_cnt);
    if ((ctr_t)requests > krq)
        krq = requests;
}

double elapsed_time_msec(const struct timespec start_time) {
  struct timespec current_time = {0, 0};
  struct timespec diff_time = {0, 0};

  if (!start_time.tv_sec &&
      !start_time.tv_nsec) {
    log_msg(LGG_DEBUG, "check_time(): returning because start_time not set");
    return -1.0;
  }

  get_time(&current_time);

  diff_time.tv_sec = difftime(current_time.tv_sec, start_time.tv_sec) + 0.5;
  diff_time.tv_nsec = current_time.tv_nsec - start_time.tv_nsec;
  if (diff_time.tv_nsec < 0) {
    // normalize nanoseconds
    diff_time.tv_sec  -= 1;
    diff_time.tv_nsec += 1000000000;
  }

  return diff_time.tv_sec * 1000 + ((double)diff_time.tv_nsec / 1000000);
}

#if defined(__GLIBC__) && defined(BACKTRACE)
void print_trace(int sig) {

  void *buf[32];
  char **strings;
  int size, i;
  log_msg(LGG_CRIT, "signal %d\n", sig);
  size = backtrace(buf, 32);
  strings = backtrace_symbols(buf, size);
  log_msg(LGG_CRIT, "backtrace:");
  for (i = 0; i < size; i++)
    log_msg(LGG_CRIT, "%d %s", buf[i], strings[i]);
  free(strings);
  exit(EXIT_FAILURE);
}
#endif
