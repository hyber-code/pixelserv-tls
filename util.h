#ifndef UTIL_H
#define UTIL_H

// common configuration items

#define _GNU_SOURCE             // using a bunch of gcc-specific stuff

// system includes used by more than one source file
#include <errno.h>              // EPIPE, errno, EINTR
#include <netdb.h>              // addrinfo(), AI_PASSIVE, gai_strerror(), freeaddrinfo()
#include <netinet/tcp.h>        // SOL_TCP, TCP_NODELAY
#include <signal.h>             // sig_atomic_t
#include <stdio.h>              // printf() and variants
#include <stdlib.h>             // exit(), EXIT_FAILURE
#include <string.h>             // lots of stuff!
#include <syslog.h>             // syslog(), openlog()
#include <unistd.h>             // close(), setuid(), TEMP_FAILURE_RETRY, fork()
#include <time.h>               // struct timespec, clock_gettime(), difftime()
#include <arpa/inet.h>
#ifdef linux
#  include <linux/version.h>
#endif
#include <openssl/ssl.h>

// preprocessor defines
// The version comes from configure.ac (AC_INIT) through -DVERSION; this is only a fallback
#ifndef VERSION
# define VERSION "dev"
#endif

#define BACKLOG SOMAXCONN       // how many pending connections queue will hold
#define DEFAULT_IP "*"          // default IP address ALL - use this in messages only
#define DEFAULT_PORT "80"       // the default port users will be connecting to
#define DEFAULT_TIMEOUT 1       // default timeout for select() calls, in seconds
#define DEFAULT_KEEPALIVE (DEFAULT_TIMEOUT * 30)
#define DEFAULT_PER_CLIENT 100 // open connections one client address may have (-M)
                                // default keep-alive duration for HTTP/1.1 connections, in seconds
                                // it's the time a connection will stay active
                                // until another request comes and refreshes the timer
#define DEFAULT_THREAD_MAX 1200 // maximum number of concurrent service threads
#define DEFAULT_CERT_CACHE_SIZE 500
                                // default number of certificates to be cached in memory
#define SECOND_PORT "443"
#define MAX_PORTS 10
#define MAX_TLS_PORTS 9         // PLEASE ENSURE MAX_TLS_PORTS < MAX_PORTS

#ifdef DROP_ROOT
# define DEFAULT_USER "nobody"  // nobody used by dnsmasq
#endif

# define DEFAULT_STATS_URL "/servstats"
# define DEFAULT_STATS_TEXT_URL "/servstats.txt"

/* taken from glibc unistd.h and fixes musl */
#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(expression) \
  (__extension__                                                              \
    ({ long int __result;                                                     \
       do __result = (long int) (expression);                                 \
       while (__result == -1L && errno == EINTR);                             \
       __result; }))
#endif

# define FEAT_TFO
# ifdef linux
#   if LINUX_VERSION_CODE >= KERNEL_VERSION(3,7,0) || ENABLE_TCP_FASTOPEN
#     undef FEAT_TFO
#     define FEAT_TFO " tfo"
#   endif
# endif
# ifdef TLS1_3_VERSION
#   define FEAT_TLS1_3  " tls1_3"
# else
#   define FEAT_TLS1_3  " no_tls1_3"
# endif
# define FEATURE_FLAGS " flags:" FEAT_TFO FEAT_TLS1_3

#ifdef TEST
# define TESTPRINT printf
#else
# define TESTPRINT(x,y...)
#endif

// Statistics. Only the main thread changes them (service threads report through a pipe),
// other threads only read, so plain 64-bit counters are enough.
typedef volatile unsigned long long ctr_t;
extern ctr_t count; // req
extern ctr_t avg; // cumulative moving average request size
extern ctr_t rmx; // maximum encountered request size
extern ctr_t tav; // cumulative moving average time in msec
extern ctr_t tmx; // max time in msec
extern ctr_t ers;
extern ctr_t tmo;
extern ctr_t cls;
extern ctr_t nou;
extern ctr_t pth;
extern ctr_t nfe;
extern ctr_t ufe;
extern ctr_t gif;
extern ctr_t bad;
extern ctr_t txt;
extern ctr_t jpg;
extern ctr_t png;
extern ctr_t swf;
extern ctr_t ico;
extern ctr_t oth; // WebP, SVG, CSS, JSON and other modern types
extern ctr_t sta; // so meta!
extern ctr_t stt;
extern ctr_t noc;
extern ctr_t rdr;
extern ctr_t pst;
extern ctr_t hed;
extern ctr_t opt;
extern ctr_t cly;

extern ctr_t slh;
extern ctr_t slm;
extern ctr_t sle;
extern ctr_t slc;
extern ctr_t slu;
extern ctr_t uca;
extern ctr_t ucb;
extern ctr_t uce;
extern ctr_t ush;
extern ctr_t rtl; // handshakes refused because the client only speaks TLS 1.1 or older
extern volatile sig_atomic_t kcc;
extern ctr_t kmx;
extern float kvg;
extern ctr_t krq;
extern ctr_t clt;
extern ctr_t v13;
extern ctr_t v12;
extern ctr_t v10;
extern ctr_t zrt;

struct Global {
    int argc;
    char** argv;
    const time_t select_timeout;
    const time_t http_keepalive;
    const int pipefd;
    const char* const stats_url;
    const char* const stats_text_url;
    const int do_204;
    const int do_redirect;
    const char* pem_dir;
};

#define GLOBAL(p,e) ((struct Global *)p)->e

// util.c functions

// encapsulation of clock_gettime() to perform one-time degradation of source
//  when necessary
void get_time(struct timespec *time);
unsigned int process_uptime(void);

// generate version string
// note that caller is expected to call free()
//  on the return value when done using it
char* get_version(int argc, char* argv[]);

// stats string generator
// NOTES:
// - The return value is heap-allocated, so the caller is expected to call
//   free() on the return value when done using it in order to avoid a memory
//   leak.
char* get_stats(void);
// Full HTML statistics page (allocated, caller frees). version is escaped, txt_url may be NULL.
char* get_stats_html(const char* version, const char* txt_url);
// Prometheus text format (allocated, caller frees)
char* get_metrics(void);
// Persist counters across restarts in <dir>/stats.dat (delete the file to reset)
void stats_load(const char *dir);
void stats_save(const char *dir);
void stats_token_init(void);
int stats_reset_requested(const char *path, const char *stats_url); // 1 when path is <stats_url>?reset=<token>
void stats_reset(const char *dir); // zero all counters, restart "since", save
void stats_save_periodic(const char *dir); // saves at most every 10 minutes and only when something changed
extern time_t stats_since;

float ema(float curr, int new, int *cnt);

// growing text buffer used to build the statistics page
typedef struct { char *p; size_t len, cap; } sbuf;
void sb_addf(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_addesc(sbuf *b, const char *s);                     // HTML-escaped
const char *fmt_num(unsigned long long v, char *out);       // 1234567 -> "1,234,567"; out holds 40 bytes
int stats_token_ok(const char *tok);                        // the random key behind the page's buttons
extern int listen_families;                                 // 1 = IPv4, 2 = IPv6
void stats_seed_ema(void);   // continue the moving averages from the restored statistics
void stats_add_request(int rx_total, double run_time, int timed_out);
void stats_add_thread(int requests);

double elapsed_time_msec(const struct timespec start_time);

#if defined(__GLIBC__) && defined(BACKTRACE)
void print_trace(int sig);
#endif

#endif // UTIL_H
