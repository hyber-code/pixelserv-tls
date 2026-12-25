#ifndef _CERTS_H_
#define _CERTS_H_

#include <arpa/inet.h>
#include <pthread.h>
#include <time.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#if OPENSSL_VERSION_NUMBER < 0x10101000L
# error "pixelserv-tls needs OpenSSL 1.1.1 or newer"
#endif

#define PIXEL_SSL_SESS_CACHE_SIZE (128*20)
#define PIXEL_SSL_SESS_TIMEOUT 3600 /* seconds */
#define PIXEL_HANDSHAKE_SLICE 1     /* seconds one handshake read may wait */
#define PIXEL_HANDSHAKE_TRIES 4     /* so a silent client holds a thread for 4 s at most */
#define PIXEL_TICK 30               /* seconds between light housekeeping runs (device names, MAC addresses) */
#define PIXEL_HOUSEKEEPING 300      /* seconds between the slow housekeeping jobs */
#define PIXEL_LEAF_BACKDATE (24*3600L)      /* notBefore is one day in the past (clock skew) */
#define PIXEL_LEAF_LIFETIME (398*24*3600L)  /* current browser limit */
#define PIXEL_LEAF_RENEW (24*3600L)         /* renew a leaf certificate this long before it expires */
#define PIXEL_CA_WARN_DAYS 30
#define DEFAULT_MAX_CERT_FILES 20000
#ifndef DEFAULT_PEM_PATH
#define DEFAULT_PEM_PATH "/opt/var/cache/pixelserv"
#endif
#define PIXELSERV_MAX_PATH 1024
#define PIXELSERV_MAX_SERVER_NAME 253   /* longest legal DNS name */

/* ECDHE-RSA-AES128-GCM-SHA256 :
   Android >= 4.4.2; Chrome >= 51; Firefox >= 49;
   IE 11 Win 10; Edge >= 13; Safari >= 9; Apple ATS 9 iOS 9 */
#define PIXELSERV_CIPHER_LIST \
  "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384:" \
  "ECDHE-RSA-CHACHA20-POLY1305:ECDHE-ECDSA-AES128-GCM-SHA256:" \
  "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305"

#define PIXELSERV_TLSV1_3_CIPHERS \
  "TLS_CHACHA20_POLY1305_SHA256:TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384"

typedef struct {
    const char* pem_dir;
    STACK_OF(X509_INFO) *cachain;
    X509_NAME *issuer;
    EVP_PKEY *privkey;
    time_t ca_not_after;    /* 0 when no CA certificate was loaded */
    int usable;             /* 1 when ca.crt and ca.key are loaded and belong together */
    int broken;             /* 1 when a CA is configured but cannot be used (damaged, wrong key, ...) */
} cert_tlstor_t;

typedef enum {
    SSL_NOT_TLS,
    SSL_ERR,
    SSL_MISS,
    SSL_HIT,
    SSL_HIT_CLS,
    SSL_UNKNOWN
} ssl_enum;

/* why a TLS handshake failed; reported to the main thread for the statistics */
typedef enum {
    HS_NONE,
    HS_BADCERT,
    HS_UNKNOWNCA,
    HS_UNKNOWNCERT,
    HS_SHUTDOWN,
    HS_OLDTLS,
    HS_OTHER
} hs_enum;

typedef struct {
    char servername[PIXELSERV_MAX_SERVER_NAME + 2]; /* SNI, or the local address when the client sent none */
    char server_ip[INET6_ADDRSTRLEN];               /* local address the client connected to */
    ssl_enum status;
} tlsext_cb_arg_struct;

typedef struct {
    int new_fd;
    SSL *ssl;
    int ssl_port;           /* listening port when the connection is TLS, else 0 */
    double init_time;
    tlsext_cb_arg_struct *tlsext_cb_arg;
    int allow_admin;
    tlsext_cb_arg_struct v;
} conn_tlstor_struct;

typedef struct {
    char *cert_name;
    unsigned int last_use; /* seconds since process up */
    int reuse_count;
    SSL_CTX *sslctx;
} sslctx_cache_struct;

#define CONN_TLSTOR(p, e) ((conn_tlstor_struct*)p)->e

/* certificate authority and certificate store */
void cert_tlstor_init(const char *pem_dir, cert_tlstor_t *c);
void cert_tlstor_cleanup(cert_tlstor_t *c);
void cert_files_init(const char *pem_dir, int max_files);
int cert_files_count(void);
int cert_files_limit(void);
int ca_days_left(void);        /* days until ca.crt expires; INT_MAX when unknown */
void *housekeeping(void *ptr);

/* name handling (exported for the tests) */
int pixel_host_normalize(char *host);   /* lower-cases; returns 1 when host is a plain, safe DNS name or IP literal */
int pixel_pem_name(const char *host, char *out, size_t outlen);

/* certificate cache of per-host SSL_CTX objects */
void sslctx_tbl_init(int tbl_size);
void sslctx_tbl_cleanup(void);
void sslctx_tbl_load(const char* pem_dir);
void sslctx_tbl_save(const char* pem_dir);
int sslctx_tbl_get_cnt_total(void);
int sslctx_tbl_get_cnt_hit(void);
int sslctx_tbl_get_cnt_miss(void);
int sslctx_tbl_get_cnt_purge(void);
int sslctx_tbl_get_sess_cnt(void);
int sslctx_tbl_get_sess_hit(void);
int sslctx_tbl_get_sess_miss(void);
int sslctx_tbl_get_sess_purge(void);
void sslctx_tbl_reset_counters(void);

/* TLS */
SSL_CTX * create_default_sslctx(void);
SSL *tls_session_new(int fd, tlsext_cb_arg_struct *t);
int tls_clienthello_cb(SSL *ssl, int *ad, void *arg);
int is_ssl_conn(int fd, char *srv_ip, int srv_ip_len, const int *ssl_ports, int num_ssl_ports);
void run_benchmark(const cert_tlstor_t *ct, const char *cert);

/* pool of per-connection state */
void conn_stor_init(int slots);
void conn_stor_relinq(conn_tlstor_struct *p);
conn_tlstor_struct* conn_stor_acquire(void);
void conn_stor_flush(void);

#endif
