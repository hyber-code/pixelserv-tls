/*
* pixelserv.c a small mod to public domain server.c -- a stream socket server demo
* from http://beej.us/guide/bgnet/
* single pixel http string from http://proxytunnel.sourceforge.net/pixelserv.php
*/

#include <fcntl.h>
#include <pthread.h>
#ifdef DROP_ROOT
#include <grp.h>
#include <pwd.h>
#endif
#ifdef linux
#include <linux/version.h>
#endif
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "certs.h"
#include "clients.h"
#include "domains.h"
#include "logger.h"
#include "socket_handler.h"
#include "util.h"

#if defined(__GLIBC__) && !defined(__UCLIBC__)
#  include <malloc.h>
#endif

#ifndef SO_BINDTODEVICE
#  define SO_BINDTODEVICE IP_RECVIF
#endif

#ifndef PAGE_SIZE
#  define PAGE_SIZE 4096
#endif
/* Stack of a connection thread. OpenSSL 3 needs well more than the 36 KB used before; the pages
   are only committed when a thread really touches them, so this costs address space, not memory. */
#define THREAD_STACK_SIZE  (32*PAGE_SIZE)
#define TCP_FASTOPEN_QLEN  25
#define MAX_LISTENERS      (MAX_PORTS * 2)   /* one IPv4 and one IPv6 socket per port */

const char *tls_pem = DEFAULT_PEM_PATH;
int tls_ports[MAX_TLS_PORTS + 1] = {0}; /* one extra port for admin */
int num_tls_ports = 0;
int admin_port = 0;
struct Global *g;
static cert_tlstor_t cert_tlstor;
static int max_num_threads = DEFAULT_THREAD_MAX;
static int max_per_client = DEFAULT_PER_CLIENT;   /* 0: no limit */

/* Open connections per client address, so one busy or broken device cannot take every thread.
   Only the main thread touches this; at most max_num_threads entries are ever in use. */
typedef struct { unsigned char addr[16]; int n; } peer_count;
static peer_count *peers;
static time_t peer_limit_logged;

static peer_count *peer_find(const unsigned char addr[16], int create)
{
  peer_count *free_slot = NULL;
  int i;
  if (!peers)
    return NULL;
  for (i = 0; i < max_num_threads; i++) {
    if (peers[i].n == 0) {
      if (!free_slot) free_slot = &peers[i];
    } else if (!memcmp(peers[i].addr, addr, 16))
      return &peers[i];
  }
  if (create && free_slot) {
    memcpy(free_slot->addr, addr, 16);
    free_slot->n = 0;
  }
  return create ? free_slot : NULL;
}

static void peer_release(const unsigned char addr[16])
{
  peer_count *p = peer_find(addr, 0);
  if (p && p->n > 0)
    p->n--;
}
static int sig_pipe[2] = { -1, -1 };    /* signal handler -> main loop */
static pthread_attr_t conn_attr;

/* The signals are blocked in every thread; this thread waits for them with sigwait() and tells the
   main loop which one arrived. No signal handler runs asynchronously, so nothing can interrupt the
   main loop at a bad moment and no work has to be async-signal-safe. */
static sigset_t wait_signals;

static void *signal_thread(void *arg)
{
  int sig;
  (void)arg;
  for (;;) {
    if (sigwait(&wait_signals, &sig) == 0) {
      unsigned char c = (unsigned char)sig;
      ssize_t r = write(sig_pipe[1], &c, 1);
      (void)r;
    }
  }
  return NULL;
}

/* Runs in the main loop, so it may log, allocate and write files. */
static void handle_signal(int sig)
{
  char *stats_string;

  if (sig != SIGTERM && sig != SIGINT && sig != SIGUSR1) {
    log_msg(LGG_WARNING, "Ignoring unsupported signal number: %d", sig);
    return;
  }
  conn_stor_flush();
#if defined(__GLIBC__) && !defined(__UCLIBC__)
  malloc_trim(0);
#endif

  // log stats
  stats_string = get_stats();
  log_msg(LGG_CRIT, "%s", stats_string);
  free(stats_string);

  sslctx_tbl_save(tls_pem);
  stats_save(tls_pem);

  if (sig != SIGUSR1) {
    log_msg(LGG_NOTICE, "exit on signal %d", sig);
    /* connection threads may still be running: leave without running exit handlers */
    _exit(EXIT_SUCCESS);
  }
}

/* The main thread is the only writer of the statistics: connection threads report through the pipe. */
static void process_record(const response_struct *pd)
{
  if (pd->status == FAIL_TLS) {
    /* a TLS handshake that did not complete */
    switch (pd->ssl) {
      case SSL_ERR:        ++sle; break;
      case SSL_MISS:       ++slm; break;
      default:             ++slu; break;
    }
    switch (pd->hs) {
      case HS_BADCERT:     ++ucb; break;
      case HS_UNKNOWNCA:   ++uca; break;
      case HS_UNKNOWNCERT: ++uce; break;
      case HS_SHUTDOWN:    ++ush; break;
      case HS_OLDTLS:      ++rtl; break;
      default:             ;
    }
    ++count;
    {
      /* A failure on the client's side (it refused the certificate, gave up or hung up) on an app telemetry host
         is expected and counted apart, whatever the exact reason. Failures on pixelserv's side (no or unusable
         certificate) and TLS 1.1-only clients are not telemetry. */
      int client_side = pd->ssl != SSL_ERR && pd->ssl != SSL_MISS;
      int app = client_side && pd->hs != HS_OLDTLS && pd->host[0] && domains_note_fail(pd->host, pd->client);
      if (client_side && !app)
        clients_note_unexpected(pd->client);
      clients_record(pd->client,
                     app ? CL_FAIL_APP :
                     pd->hs == HS_UNKNOWNCA ? CL_FAIL_CA :
                     (pd->hs == HS_BADCERT || pd->hs == HS_UNKNOWNCERT) ? CL_FAIL_CERT :
                     pd->hs == HS_SHUTDOWN ? CL_FAIL_SHUT :
                     pd->hs == HS_OLDTLS ? CL_FAIL_OLD : CL_FAIL_OTHER);
    }
    return;
  }

  if (pd->status == ACTION_RESET) {
    stats_reset(tls_pem);
    return;
  }

  switch (pd->status) {
    case FAIL_GENERAL:   ++ers; break;
    case FAIL_TIMEOUT:   ++tmo; break;
    case FAIL_CLOSED:    ++cls; break;
    case FAIL_REPLY:     ++cly; break;
    case SEND_GIF:       ++gif; break;
    case SEND_TXT:       ++txt; break;
    case SEND_JPG:       ++jpg; break;
    case SEND_PNG:       ++png; break;
    case SEND_SWF:       ++swf; break;
    case SEND_ICO:       ++ico; break;
    case SEND_OTHER:     ++oth; break;
    case SEND_BAD:       ++bad; break;
    case SEND_STATS:     ++sta; break;
    case SEND_STATSTEXT: ++stt; break;
    case SEND_204:       ++noc; break;
    case SEND_REDIRECT:  ++rdr; break;
    case SEND_NO_EXT:    ++nfe; break;
    case SEND_UNK_EXT:   ++ufe; break;
    case SEND_NO_URL:    ++nou; break;
    case SEND_BAD_PATH:  ++pth; break;
    case SEND_POST:      ++pst; break;
    case SEND_HEAD:      ++hed; break;
    case SEND_OPTIONS:   ++opt; break;
    case ACTION_LOG_VERB:  log_set_verb(pd->verb); break;
    case ACTION_DEC_KCC: --kcc; peer_release(pd->client); break;
    default:
      log_msg(LGG_DEBUG, "conn_handler reported unknown response value: %d", pd->status);
  }
  if (pd->ssl == SSL_HIT || pd->ssl == SSL_HIT_CLS) {
    if (pd->ssl == SSL_HIT)
      ++slh;
    else
      ++slc;
    switch (pd->ssl_ver) {
      case TLS1_3_VERSION: ++v13; break;
      case TLS1_2_VERSION: ++v12; break;
      case TLS1_VERSION:   ++v10; break;
      default:             ;
    }
  }
  if (pd->status < ACTION_LOG_VERB) {
    count++;
    /* looking at the statistics page is not a sign that a device trusts the CA */
    if (pd->rx_total > 0 && pd->status != FAIL_TIMEOUT && pd->status != FAIL_CLOSED
        && pd->status != SEND_STATS && pd->status != SEND_STATSTEXT) {
      clients_record(pd->client, pd->ssl == SSL_HIT ? CL_OK : CL_HTTP);
      if (pd->ssl == SSL_HIT && pd->host[0])
        domains_note_served(pd->host);
    }
    stats_add_request(pd->rx_total, pd->run_time, pd->status == FAIL_TIMEOUT);
  } else if (pd->status == ACTION_DEC_KCC && pd->krq >= 0) {
    /* krq is -1 for a connection whose TLS handshake failed: not a service thread */
    stats_add_thread(pd->krq);
  }
}

static int parse_port(const char *s)
{
  char *end;
  long v = strtol(s, &end, 10);
  return (*s && !*end && v > 0 && v < 65536) ? (int)v : -1;
}

/* Returns the listening socket, -1 on error (errno set), -2 when this address family is not
   available on this machine (for example IPv6 switched off), which is not an error. */
static int open_listener(const struct addrinfo *ai, const char *ifname, int use_if)
{
  int one = 1, s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
  (void)ifname; (void)use_if;

  if (s < 0)
    return (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT) ? -2 : -1;
  /* an IPv6 socket must not also take IPv4: that is the job of the IPv4 socket */
  if ((ai->ai_family == AF_INET6 && setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one))
      || setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one)
      || setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one)
#ifdef IF_MODE
      || (use_if && (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, ifname, strlen(ifname))))
#endif
      ) {
    int e = errno;
    close(s);
    errno = e;
    return -1;
  }
#ifdef linux
#  if LINUX_VERSION_CODE >= KERNEL_VERSION(3,7,0) || ENABLE_TCP_FASTOPEN
  (void)setsockopt(s, IPPROTO_TCP, TCP_FASTOPEN, &(int){ TCP_FASTOPEN_QLEN }, sizeof(int));   /* optional */
#  endif
#endif
  if (bind(s, ai->ai_addr, ai->ai_addrlen) || listen(s, BACKLOG)
      || fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK)) {
    int e = errno;
    close(s);
    errno = e;
    return (ai->ai_family == AF_INET6 && (e == EADDRNOTAVAIL || e == EAFNOSUPPORT)) ? -2 : -1;
  }
  return s;
}

/* accept one connection and hand it to its own thread; the TLS handshake happens there */
static void accept_connection(int sockfd)
{
  struct sockaddr_storage their_addr;
  socklen_t sin_size = sizeof their_addr;
  struct timespec init_time = {0, 0};
  conn_tlstor_struct *conn;
  pthread_t conn_thread;
  int new_fd, flags, err;

  get_time(&init_time);
  new_fd = accept(sockfd, (struct sockaddr *) &their_addr, &sin_size);
  if (new_fd < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK)
      cls++;   /* client closed connection before we got a chance to accept it */
    log_msg(LGG_DEBUG, "accept: %m");
    return;
  }
  if (kcc >= max_num_threads) {
    clt++;
    shutdown(new_fd, SHUT_RDWR);
    close(new_fd);
    return;
  }

  unsigned char peer[16];
  peer_count *pc = NULL;
  client_addr_from_fd(new_fd, peer);
  if (max_per_client > 0 && (pc = peer_find(peer, 1)) != NULL && pc->n >= max_per_client) {
    clt++;
    if (time(NULL) - peer_limit_logged >= 60) {
      char ip[INET6_ADDRSTRLEN];
      get_client_ip(new_fd, ip, sizeof ip, NULL, 0);
      log_msg(LGG_NOTICE, "client %s has %d open connections (limit %d, see -M): refusing more", ip, pc->n, max_per_client);
      peer_limit_logged = time(NULL);
    }
    shutdown(new_fd, SHUT_RDWR);
    close(new_fd);
    return;
  }

  conn = conn_stor_acquire();
  if (conn == NULL) {
    log_msg(LGG_WARNING, "%s conn_tlstor alloc failed ", __FUNCTION__);
    close(new_fd);
    return;
  }

  /* Set fd to blocking explicitly.
     On Linux, fd attributes are not inherited from parent.
     On macOS, the attributes are inherited from parent. */
  if ((flags = fcntl(new_fd, F_GETFL, 0)) < 0 || fcntl(new_fd, F_SETFL, flags & (~O_NONBLOCK)) < 0)
    log_msg(LGG_WARNING, "%s fail to set new_fd to blocking", __FUNCTION__);

  /* Set socket to TCP_NODELAY explicitly.
     On Linux, socket options are inherited from parent.
     On macOS, the attributes are not inherited from parent. */
  if (setsockopt(new_fd, IPPROTO_TCP, TCP_NODELAY, &(int){ 1 }, sizeof(int)))
    log_msg(LGG_WARNING, "%s setsockopt() failed on new_fd", __FUNCTION__);

  conn->new_fd = new_fd;
  conn->ssl = NULL;
  conn->allow_admin = (!admin_port) ? 1 : 0;
  conn->tlsext_cb_arg->status = SSL_UNKNOWN;
  conn->ssl_port = is_ssl_conn(new_fd, conn->tlsext_cb_arg->server_ip, sizeof conn->tlsext_cb_arg->server_ip,
                               tls_ports, num_tls_ports);
  if (conn->ssl_port && conn->ssl_port == admin_port)
    conn->allow_admin = 1;
  conn->init_time = elapsed_time_msec(init_time);

  if ((err = pthread_create(&conn_thread, &conn_attr, conn_handler, conn))) {
    log_msg(LGG_ERR, "Failed to create conn_handler thread. err: %d", err);
    shutdown(new_fd, SHUT_RDWR);
    close(new_fd);
    conn_stor_relinq(conn);
    return;
  }
  if (pc)
    pc->n++;
  if (++kcc > (int)kmx)
    kmx = kcc;
}

int main (int argc, char* argv[])
{
  char* version_string;
  time_t select_timeout = DEFAULT_TIMEOUT;
  time_t http_keepalive = DEFAULT_KEEPALIVE;
  int rv = 0;
  char* ip_addr = DEFAULT_IP;
  int use_ip = 0;
  struct addrinfo hints, *servinfo, *ai;
  int error = 0;
  int pipefd[2];  // IPC pipe ends (0 = read, 1 = write)
  response_struct pipedata;
  char* ports[MAX_PORTS + 1]; /* one extra port for admin */
  fd_set readfds;
  fd_set selectfds;
  int sockfds[MAX_LISTENERS];
  int nsock = 0;
  int nfds = 0;
  int num_ports = 0;
  int i;
#ifdef IF_MODE
  char *ifname = "";
  int use_if = 0;
#endif
#ifdef DROP_ROOT
  char *user = DEFAULT_USER;  // used to be long enough
  struct passwd *pw = 0;
#endif
  char* stats_url = DEFAULT_STATS_URL;
  char* stats_text_url = DEFAULT_STATS_TEXT_URL;
  int do_204 = 1;
#ifndef TEST
  int do_foreground = 0;
#endif // !TEST
  int do_redirect = 0;
  int do_benchmark = 0;
  char *bm_cert = NULL;
  int cert_cache_size = DEFAULT_CERT_CACHE_SIZE;
  int max_cert_files = DEFAULT_MAX_CERT_FILES;
  char *leases_file = NULL;
  long list_min = 0;

#if defined(__GLIBC__) && !defined(__UCLIBC__)
  mallopt(M_ARENA_MAX, 1);
#endif

  // command line arguments processing
  for (i = 1; i < argc && error == 0; ++i) {
    if (argv[i][0] == '-') {
      // handle arguments that don't require a subsequent argument
      switch (argv[i][1]) {
        case '2': do_204 = 0;                                 continue;
        case 'B':
          if ((i + 1) == argc || argv[i + 1][0] == '-') {
            do_benchmark = 1; bm_cert = NULL;
            continue;
          }
          break;
#ifndef TEST
        case 'f': do_foreground = 1;                          continue;
#endif // !TEST
        case 'r': /* deprecated - ignoring */                 continue;
        case 'R': do_redirect = 1;                            continue;
        // no default here because we want to move on to the next section
        case 'l':
          if ((i + 1) == argc || argv[i + 1][0] == '-') {
            log_set_verb(LGG_INFO);
            continue;
          }
          /* fall through */
      }
      // handle arguments that require a subsequent argument
      if ((i + 1) < argc) {
        // switch on parameter letter and process subsequent argument
        switch (argv[i++][1]) {
          case 'B':
            do_benchmark = 1;
            if (argv[i][0] == '-')
              error = 1;
            else
              bm_cert = argv[i];
          continue;
          case 'c':
            errno = 0;
            cert_cache_size = strtol(argv[i], NULL, 10);
            if (errno || cert_cache_size <= 0) {
              error = 1;
            }
          continue;
          case 'F':
            errno = 0;
            list_min = strtol(argv[i], NULL, 10);
            if (errno || list_min <= 0) {
              error = 1;
            }
          continue;
          case 'C':
            errno = 0;
            max_cert_files = strtol(argv[i], NULL, 10);
            if (errno || max_cert_files <= 0) {
              error = 1;
            }
          continue;
          case 'L': leases_file = argv[i];                    continue;
          case 'l':
            if ((logger_level)atoi(argv[i]) > LGG_DEBUG
                || atoi(argv[i]) < 0)
              error = 1;
            else
              log_set_verb((logger_level)atoi(argv[i]));
            continue;
#ifdef IF_MODE
          case 'n':
            ifname = argv[i];
            use_if = 1;
          continue;
#endif
          case 'o':
            log_msg(LGG_ERR, "'-o SELECT_TIMEOUT' is deprecated. will be removed in a future version");
          continue;
          case 'O':
            errno = 0;
            http_keepalive = strtol(argv[i], NULL, 10);
            if (errno || http_keepalive <= 0) {
              error = 1;
            }
          continue;
          case 'A':
            if (parse_port(argv[i]) < 0 || num_tls_ports >= MAX_TLS_PORTS) {
              error = 1;
              continue;
            }
            admin_port = atoi(argv[i]);
            /* fall through */
          case 'k':
            if (parse_port(argv[i]) < 0 || num_tls_ports >= MAX_TLS_PORTS) {
              error = 1;
              continue;
            }
            tls_ports[num_tls_ports++] = atoi(argv[i]);
            /* fall through */
          case 'p':
            if (parse_port(argv[i]) < 0 || num_ports >= MAX_PORTS) {
              error = 1;
            } else {
              ports[num_ports++] = argv[i];
            }
          continue;
          case 's': stats_url = argv[i];                      continue;
          case 't': stats_text_url = argv[i];                 continue;
          case 'T':
            errno = 0;
            max_num_threads = strtol(argv[i], NULL, 10);
            if (errno || max_num_threads <= 0) {
              error = 1;
            }
          continue;
          case 'M':
            errno = 0;
            max_per_client = strtol(argv[i], NULL, 10);
            if (errno || max_per_client < 0) {
              error = 1;
            }
          continue;
#ifdef DROP_ROOT
          case 'u': user = argv[i];                           continue;
#endif
          case 'z':
            tls_pem = argv[i];
          continue;
          default:  error = 1;                                continue;
        }
      } else {
        error = 1;
      }
    } else if (use_ip == 0) {  // assume its a listening IP address
      ip_addr = argv[i];
      use_ip = 1;
    } else {
      error = 1;  // fix bug with 2 IP like args
    } // -
  } // for

  if (error) {
    printf("pixelserv-tls %s (compiled: " __DATE__ " " __TIME__ FEATURE_FLAGS ")\n"
           "Usage: pixelserv-tls [OPTION]" "\n"
           "options:" "\n"
           "\t" "ip_addr/hostname\t(default: all IPv4 and IPv6 addresses)" "\n"
           "\t" "-2\t\t\t(disable the HTTP 204 reply to generate_204 URLs and the connectivity-check replies)" "\n"
           "\t" "-A  ADMIN_PORT\t\t(HTTPS only. Default is none)" "\n"
           "\t" "-B  [CERT_FILE]\t\t(Benchmark crypto and disk then quit)" "\n"
           "\t" "-c  CERT_CACHE_SIZE\t(default: %d)" "\n"
           "\t" "-C  MAX_CERT_FILES\t(most certificate files created on disk; default: %d)" "\n"
#ifndef TEST
           "\t" "-f\t\t\t(stay in foreground/don't daemonize)" "\n"
#endif // !TEST
           "\t" "-F  FAILURES\t\t(failed handshakes in 7 days before a device is listed on the statistics page; default: 500)" "\n"
           "\t" "-k  HTTPS_PORT\t\t(default: "
           SECOND_PORT
           ")" "\n"
           "\t" "-L  LEASE_FILE\t\t(dnsmasq/Pi-hole DHCP leases: device names and MAC addresses; default: look in the usual places)" "\n"
           "\t" "-M  MAX_PER_CLIENT\t(open connections one client address may have; 0: no limit; default: %d)" "\n"
           "\t" "-l  LEVEL\t\t(0:critical 1:error<default> 2:warning 3:notice 4:info 5:debug)" "\n"
#ifdef IF_MODE
           "\t" "-n  IFACE\t\t(default: all interfaces)" "\n"
#endif // IF_MODE
           "\t" "-o  SELECT_TIMEOUT\t(deprecated; will be removed in a future version)" "\n"
           "\t" "-O  KEEPALIVE_TIME\t(for HTTP/1.1 connections; default: %ds)" "\n"
           "\t" "-p  HTTP_PORT\t\t(default: "
           DEFAULT_PORT
           ")" "\n"
           "\t" "-R\t\t\t(enable redirect to encoded path in URLs)" "\n"
           "\t" "-s  STATS_HTML_URL\t(default: "
           DEFAULT_STATS_URL
           ")" "\n"
           "\t" "-t  STATS_TXT_URL\t(default: "
           DEFAULT_STATS_TEXT_URL
           ")" "\n"
           "\t" "-T  MAX_THREADS\t\t(default: %d)\n"
#ifdef DROP_ROOT
           "\t" "-u  USER\t\t(default: \"nobody\")" "\n"
#endif // DROP_ROOT
           "\t" "-z  CERT_PATH\t\t(default: "
           DEFAULT_PEM_PATH
           ")" "\n"
           , VERSION, DEFAULT_CERT_CACHE_SIZE, DEFAULT_MAX_CERT_FILES, DEFAULT_PER_CLIENT, DEFAULT_KEEPALIVE,
           DEFAULT_THREAD_MAX);
    exit(EXIT_FAILURE);
  }

#ifndef TEST
  if (!do_foreground && !do_benchmark && daemon(0, 0)) {
    log_msg(LGG_ERR, "failed to daemonize, exit: %m");
    exit(EXIT_FAILURE);
  }
#endif

  openlog("pixelserv-tls", LOG_PID, LOG_DAEMON);

  version_string = get_version(argc, argv);
  if (version_string) {
      if (!do_benchmark) log_msg(LGG_CRIT, "%s", version_string);
    free(version_string);
  } else {
    exit(EXIT_FAILURE);
  }

  /* Each connection needs a file descriptor. Only ever raise the soft limit. */
  {
    struct rlimit l;
    rlim_t want = (rlim_t)max_num_threads + 50;
    if (getrlimit(RLIMIT_NOFILE, &l) == 0 && l.rlim_cur < want) {
      l.rlim_cur = (l.rlim_max != RLIM_INFINITY && l.rlim_max < want) ? l.rlim_max : want;
      if (setrlimit(RLIMIT_NOFILE, &l) == -1)
        log_msg(LGG_ERR, "setrlimit NOFILE failed: errno:%d", errno);
    }
  }

  // cause failed pipe and socket I/O calls to result in error return values instead of SIGPIPE signals
  signal(SIGPIPE, SIG_IGN);
  umask(027);

  SSL_library_init();
  cert_tlstor_init(tls_pem, &cert_tlstor);
  if (cert_tlstor.broken)
    exit(EXIT_FAILURE);     /* a CA is set up but cannot be used: say so instead of failing every HTTPS request */
  sslctx_tbl_init(cert_cache_size);
  conn_stor_init(max_num_threads);
  if (max_per_client > 0 && !(peers = calloc((size_t)max_num_threads, sizeof *peers)))
    log_msg(LGG_WARNING, "out of memory: the per-client connection limit is off");

  stats_load(tls_pem);
  stats_token_init();
  create_default_sslctx();
  sslctx_tbl_load(tls_pem);
  cert_files_init(tls_pem, max_cert_files);
  clients_init(tls_pem, leases_file);
  domains_init(tls_pem);
  if (list_min > 0)
    clients_set_threshold((int)list_min);

  if (do_benchmark) {
    run_benchmark(&cert_tlstor, bm_cert);
    goto quit_main;
  }

  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;      // IPv4 and IPv6
  hints.ai_socktype = SOCK_STREAM;
  if (!use_ip) {
    hints.ai_flags = AI_PASSIVE;  // use my IP
  }

  if ((!admin_port && !num_ports) || (admin_port && num_ports == 1)) {
    /* no -p no -k */
    tls_ports[num_tls_ports++] = atoi(SECOND_PORT);
    ports[num_ports++] = SECOND_PORT;
    ports[num_ports++] = DEFAULT_PORT;
  } else if ((!admin_port && !num_tls_ports) || (admin_port && num_tls_ports == 1)) {
    /* no -k */
    tls_ports[num_tls_ports++] = atoi(SECOND_PORT);
    ports[num_ports++] = SECOND_PORT;
  } else if (num_ports == num_tls_ports) {
    /* no -p */
    ports[num_ports++] = DEFAULT_PORT;
  }

  // clear the set
  FD_ZERO(&readfds);
  for (i = 0; i < num_ports; i++) {
    int bound = 0;

    rv = getaddrinfo(use_ip ? ip_addr : NULL, ports[i], &hints, &servinfo);
    if (rv) {
      log_msg(LGG_ERR, "getaddrinfo: %s", gai_strerror(rv) );
      exit(EXIT_FAILURE);
    }
    for (ai = servinfo; ai && nsock < MAX_LISTENERS; ai = ai->ai_next) {
      const char *family = ai->ai_family == AF_INET6 ? "IPv6" : "IPv4";
      int sockfd;
#ifdef IF_MODE
      sockfd = open_listener(ai, ifname, use_if);
#else
      sockfd = open_listener(ai, "", 0);
#endif
      if (sockfd == -2) {
        log_msg(LGG_NOTICE, "%s is not available here: not listening on %s port %s", family, use_ip ? ip_addr : "*", ports[i]);
        continue;
      }
      if (sockfd < 0) {
#ifdef IF_MODE
        log_msg(LGG_CRIT, "Abort: %m - %s:%s:%s (%s)", ifname, ip_addr, ports[i], family);
#else
        log_msg(LGG_CRIT, "Abort: %m - %s:%s (%s)", ip_addr, ports[i], family);
#endif
        exit(EXIT_FAILURE);
      }
      sockfds[nsock++] = sockfd;
      bound++;
      listen_families |= ai->ai_family == AF_INET6 ? 2 : 1;
      // add descriptor to the set
      FD_SET(sockfd, &readfds);
      if (sockfd > nfds) {
        nfds = sockfd;
      }
#ifdef IF_MODE
      log_msg(LGG_CRIT, "Listening on %s:%s:%s (%s)", ifname, ip_addr, ports[i], family);
#else
      log_msg(LGG_CRIT, "Listening on %s:%s (%s)", ip_addr, ports[i], family);
#endif
    }
    freeaddrinfo(servinfo); // all done with this structure
    if (!bound) {
      log_msg(LGG_CRIT, "Abort: cannot listen on %s port %s", use_ip ? ip_addr : "*", ports[i]);
      exit(EXIT_FAILURE);
    }
  }

  // open pipe for children to use for writing data back to main
  if (pipe(pipefd) == -1) {
    log_msg(LGG_ERR, "pipe() error: %m");
    exit(EXIT_FAILURE);
  }
  // set non-blocking read mode
  // note that writes are left as blocking because otherwise weird things happen
  if (fcntl(pipefd[0], F_SETFL, fcntl(pipefd[0], F_GETFL) | O_NONBLOCK) == -1) {
    log_msg(LGG_ERR, "fcntl() error setting O_NONBLOCK on read end of pipe: %m");
    exit(EXIT_FAILURE);
  }
  // also have select() monitor the read end of the stats pipe
  FD_SET(pipefd[0], &readfds);
  if (pipefd[0] > nfds) {
    nfds = pipefd[0];
  }

  // set up signal handling: SIGTERM, SIGINT and SIGUSR1 are blocked here (and so in every thread
  // created later) and picked up by signal_thread(), which feeds a pipe that the main loop watches
  if (pipe(sig_pipe) == -1
      || fcntl(sig_pipe[0], F_SETFL, fcntl(sig_pipe[0], F_GETFL) | O_NONBLOCK) == -1) {
    log_msg(LGG_ERR, "signal pipe error: %m");
    exit(EXIT_FAILURE);
  }
  FD_SET(sig_pipe[0], &readfds);
  if (sig_pipe[0] > nfds) {
    nfds = sig_pipe[0];
  }
  sigemptyset(&wait_signals);
  sigaddset(&wait_signals, SIGTERM);
  sigaddset(&wait_signals, SIGINT);
  sigaddset(&wait_signals, SIGUSR1);
  if (pthread_sigmask(SIG_BLOCK, &wait_signals, NULL)) {
    log_msg(LGG_ERR, "pthread_sigmask: %m");
    exit(EXIT_FAILURE);
  }
#if defined(__GLIBC__) && defined(BACKTRACE)
  {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = print_trace;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, NULL))
      log_msg(LGG_ERR, "SIGSEGV %m");
    if (sigaction(SIGABRT, &sa, NULL))
      log_msg(LGG_ERR, "SIGABRT %m");
    if (sigaction(SIGILL, &sa, NULL))
      log_msg(LGG_ERR, "SIGILL %m");
    if (sigaction(SIGFPE, &sa, NULL))
      log_msg(LGG_ERR, "SIGFPE %m");
    if (sigaction(SIGBUS, &sa, NULL))
      log_msg(LGG_ERR, "SIGBUS %m");
  }
#endif

#ifdef DROP_ROOT
  /* Only root has anything to drop. When started unprivileged (systemd User=,
     docker --user) skip. When root, dropping is mandatory: fail closed instead
     of silently continuing as root. Drop groups first, then gid, then uid. */
  if (geteuid() == 0) {
    if ( (pw = getpwnam(user)) == NULL ) {
      log_msg(LGG_CRIT, "Unknown user \"%s\": refusing to keep running as root. Use -u to name an existing user", user);
      exit(EXIT_FAILURE);
    }
    else if (setgroups(0, NULL) || setgid(pw->pw_gid) || setuid(pw->pw_uid)) {
      log_msg(LGG_CRIT, "failed to drop privileges to %s: %m", user);
      exit(EXIT_FAILURE);
    }
    else if (pw->pw_uid != 0 && setuid(0) == 0) {
      log_msg(LGG_CRIT, "privilege drop to %s did not stick", user);
      exit(EXIT_FAILURE);
    }
  }
#endif

  // threads are started only now, after the privilege drop
  pthread_attr_init(&conn_attr);
  pthread_attr_setdetachstate(&conn_attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&conn_attr, THREAD_STACK_SIZE);
  {
    pthread_t hk_thread, sig_thread;
    if (pthread_create(&sig_thread, &conn_attr, signal_thread, NULL)) {
      log_msg(LGG_CRIT, "Failed to create the signal thread");
      exit(EXIT_FAILURE);
    }
    if (pthread_create(&hk_thread, &conn_attr, housekeeping, (void*)&cert_tlstor))
      log_msg(LGG_ERR, "Failed to create the housekeeping thread");
  }

  struct Global _g = {
        argc,
        argv,
        select_timeout,
        http_keepalive,
        pipefd[1],
        stats_url,
        stats_text_url,
        do_204,
        do_redirect,
        tls_pem,
  };
  g = &_g;

  // nfds now contains the largest fd number of interest;
  //  increment by 1 for use with select()
  ++nfds;

  // main loop
  while(1) {
    int n, k;

    // select() modifies its fd set, so make a working copy
    selectfds = readfds;
    n = select(nfds, &selectfds, NULL, NULL, NULL);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      log_msg(LGG_ERR, "main select() error: %m");
      exit(EXIT_FAILURE);
    }

    // signals first: a shutdown must not wait behind a stream of new connections
    if (FD_ISSET(sig_pipe[0], &selectfds)) {
      unsigned char sigs[16];
      ssize_t r = read(sig_pipe[0], sigs, sizeof sigs);
      for (k = 0; k < r; k++)
        handle_signal(sigs[k]);
    }

    // reports from the connection threads
    if (FD_ISSET(pipefd[0], &selectfds)) {
      for (k = 0; k < 256; k++) {
        rv = read(pipefd[0], &pipedata, sizeof(pipedata));
        if (rv == (int)sizeof(pipedata)) {
          process_record(&pipedata);
        } else if (rv < 0) {
          if (errno != EAGAIN && errno != EINTR)
            log_msg(LGG_WARNING, "error reading from pipe: %m");
          break;
        } else if (rv == 0) {
          break;
        } else {
          log_msg(LGG_WARNING, "pipe read() got %d bytes, but %u bytes were expected - discarding",
            rv, (unsigned int)sizeof(pipedata));
        }
      }
    }

    // new connections
    for (i = 0; i < nsock; i++)
      if (FD_ISSET(sockfds[i], &selectfds))
        accept_connection(sockfds[i]);
  } // end of perpetual accept() loop

quit_main:
  if (!do_benchmark)
    stats_save(tls_pem);
  sslctx_tbl_cleanup();
  cert_tlstor_cleanup(&cert_tlstor);
  return (EXIT_SUCCESS);
}
