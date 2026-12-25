#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>

#include "certs.h"
#include "clients.h"
#include "domains.h"
#include "logger.h"
#include "util.h"

#if defined(__GLIBC__) && !defined(__UCLIBC__)
#  include <malloc.h>
#endif

static SSL_CTX *g_sslctx;
static cert_tlstor_t *g_ct;

/* Certificate cache: per-host SSL_CTX objects, sorted by name. All access is under tbl_lock because
   TLS handshakes run in the connection threads. gen_lock serialises certificate creation so that two
   clients asking for the same new host do not generate it twice. */
static pthread_mutex_t tbl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gen_lock = PTHREAD_MUTEX_INITIALIZER;
static sslctx_cache_struct *sslctx_tbl;
static int sslctx_tbl_size, sslctx_tbl_end;
static int sslctx_tbl_cnt_hit, sslctx_tbl_cnt_miss, sslctx_tbl_cnt_purge;

static int cert_file_count, cert_file_limit = DEFAULT_MAX_CERT_FILES;

static void **conn_stor;
static int conn_stor_last = -1, conn_stor_max = -1;
static pthread_mutex_t cslock = PTHREAD_MUTEX_INITIALIZER;

int sslctx_tbl_get_cnt_total(void) { return sslctx_tbl_end; }
int sslctx_tbl_get_cnt_hit(void) { return sslctx_tbl_cnt_hit; }
int sslctx_tbl_get_cnt_miss(void) { return sslctx_tbl_cnt_miss; }
int sslctx_tbl_get_cnt_purge(void) { return sslctx_tbl_cnt_purge; }
int sslctx_tbl_get_sess_cnt(void) { return SSL_CTX_sess_number(g_sslctx); }
/* OpenSSL keeps these session counters itself and cannot reset them, so remember a baseline */
static int sess_hit_base, sess_miss_base, sess_purge_base;
int sslctx_tbl_get_sess_hit(void) { return SSL_CTX_sess_hits(g_sslctx) - sess_hit_base; }
int sslctx_tbl_get_sess_miss(void) { return SSL_CTX_sess_misses(g_sslctx) - sess_miss_base; }
int sslctx_tbl_get_sess_purge(void) { return SSL_CTX_sess_cache_full(g_sslctx) - sess_purge_base; }
void sslctx_tbl_reset_counters(void)
{
    pthread_mutex_lock(&tbl_lock);
    sslctx_tbl_cnt_hit = sslctx_tbl_cnt_miss = sslctx_tbl_cnt_purge = 0;
    pthread_mutex_unlock(&tbl_lock);
    if (g_sslctx) {
        sess_hit_base = SSL_CTX_sess_hits(g_sslctx);
        sess_miss_base = SSL_CTX_sess_misses(g_sslctx);
        sess_purge_base = SSL_CTX_sess_cache_full(g_sslctx);
    }
}

int cert_files_count(void) { return cert_file_count; }
int cert_files_limit(void) { return cert_file_limit; }

int ca_days_left(void)
{
    if (!g_ct || !g_ct->ca_not_after)
        return INT_MAX;
    return (int)((g_ct->ca_not_after - time(NULL)) / 86400);
}

/* ---- pool of per-connection state ---------------------------------------- */

void conn_stor_init(int slots) {
    if (slots < 0) {
        log_msg(LGG_ERR, "%s invalid slots %d", __FUNCTION__, slots);
        return;
    }
    conn_stor = malloc((slots ? slots : 1) * sizeof(void *));
    if (!conn_stor) {
        log_msg(LGG_ERR, "Failed to allocate conn_stor of size %d", slots);
        return;
    }
    conn_stor_last = -1;
    conn_stor_max = slots;
}

void conn_stor_flush(void) {
    pthread_mutex_lock(&cslock);
    if (conn_stor && conn_stor_last > conn_stor_max / 2) {
        int threshold = conn_stor_max / 2;
        for (; conn_stor_last >= threshold; conn_stor_last--) {
            free(conn_stor[conn_stor_last]);
            conn_stor[conn_stor_last] = NULL;
        }
    }
    pthread_mutex_unlock(&cslock);
}

void conn_stor_relinq(conn_tlstor_struct *p) {
    pthread_mutex_lock(&cslock);
    if (!conn_stor || conn_stor_last + 1 >= conn_stor_max) {
        free(p);        /* pool is full: just give the memory back */
    } else {
        conn_stor[++conn_stor_last] = p;
    }
    pthread_mutex_unlock(&cslock);
}

conn_tlstor_struct* conn_stor_acquire(void) {
    conn_tlstor_struct *ret = NULL;

    pthread_mutex_lock(&cslock);
    if (conn_stor && conn_stor_last >= 0) {
        ret = conn_stor[conn_stor_last];
        conn_stor[conn_stor_last--] = NULL;
    }
    pthread_mutex_unlock(&cslock);

    if (ret == NULL)
        ret = malloc(sizeof(conn_tlstor_struct));
    if (ret != NULL) {
        memset(ret, 0, sizeof(conn_tlstor_struct));
        ret->tlsext_cb_arg = &ret->v;
    }
    return ret;
}

/* ---- host names ------------------------------------------------------------ */

/* Accept only names that are safe to use as a file name and inside a certificate:
   letters, digits, '-', '_' and '.', at most 63 characters per label, no empty labels.
   Lower-cases the name in place. */
int pixel_host_normalize(char *h)
{
    size_t len = strlen(h), i, label = 0;
    if (len == 0 || len > PIXELSERV_MAX_SERVER_NAME)
        return 0;
    if (h[0] == '-' || h[0] == '_')
        return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)h[i];
        if (c >= 'A' && c <= 'Z')
            c = h[i] = (char)(c + 32);
        if (c == '.') {
            if (label == 0)
                return 0;       /* leading dot or ".." */
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return 0;
        if (++label > 63)
            return 0;
    }
    return label != 0;          /* no trailing dot */
}

static int is_ip_literal(const char *s)
{
    unsigned char buf[sizeof(struct in6_addr)];
    return inet_pton(AF_INET, s, buf) == 1 || inet_pton(AF_INET6, s, buf) == 1;
}

/* host -> certificate file name. Hosts with three or more labels share one wildcard certificate
   per parent domain: a.b.example.com -> "_.b.example.com" (the certificate is for *.b.example.com).
   Two-label names, IP addresses and the usual 2-letter country domains get their own certificate. */
int pixel_pem_name(const char *host, char *out, size_t outlen)
{
    int dot_count = 0, n;
    const char *tld = NULL, *p = strchr(host, '.');

    if (is_ip_literal(host))
        return snprintf(out, outlen, "%s", host) < (int)outlen ? 0 : -1;
    while (p) {
        dot_count++;
        tld = p + 1;
        p = strchr(tld, '.');
    }
    if (dot_count <= 1 || (dot_count == 2 && strlen(tld) == 2))
        n = snprintf(out, outlen, "%s", host);
    else
        n = snprintf(out, outlen, "_%s", strchr(host, '.'));
    return (n > 0 && (size_t)n < outlen) ? 0 : -1;
}

/* local address of the connection, used as the certificate name when the client sent no SNI */
static int fallback_name(const char *ip, char *out, size_t outlen)
{
    char tmp[INET6_ADDRSTRLEN];
    unsigned char buf[sizeof(struct in6_addr)];
    char *pct;

    snprintf(tmp, sizeof tmp, "%s", ip);
    if ((pct = strchr(tmp, '%')))
        *pct = '\0';                    /* link-local scope id */
    if (!strncasecmp(tmp, "::ffff:", 7) && inet_pton(AF_INET, tmp + 7, buf) == 1)
        memmove(tmp, tmp + 7, strlen(tmp + 7) + 1);   /* IPv4-mapped */
    if (!is_ip_literal(tmp))
        return 0;
    return snprintf(out, outlen, "%s", tmp) < (int)outlen;
}

/* ---- certificate files -------------------------------------------------------- */

/* Files in the certificate folder that are not site certificates. A client must never be able to
   name one of them as a "site": the certificate for that site would be read from, written to and,
   when it does not load, deleted at exactly that path (2.6.7 and older lost ca.key that way). */
static int is_reserved_file(const char *n)
{
    static const char *names[] = { "ca.crt", "ca.key", "ca.key.passphrase", "stats.dat", "prefetch", "clients.dat",
                                   "clients.ignore", "oui.txt", "domains.list", NULL };
    size_t len = strlen(n);
    int i;
    for (i = 0; names[i]; i++)
        if (!strcasecmp(n, names[i]))
            return 1;
    if (n[0] == '.' || (len > 4 && !strcasecmp(n + len - 4, ".tmp")))
        return 1;               /* hidden and temporary files */
    return 0;
}

/* Count the certificates already on disk (for the limit), remove temporary files left behind by
   a crash or power cut, and make the private keys readable by the owner only. */
void cert_files_init(const char *pem_dir, int max_files)
{
    DIR *d;
    struct dirent *e;
    char path[PIXELSERV_MAX_PATH];
    struct stat st;

    cert_file_limit = max_files > 0 ? max_files : DEFAULT_MAX_CERT_FILES;
    cert_file_count = 0;
    if (!(d = opendir(pem_dir))) {
        log_msg(LGG_ERR, "cannot read certificate folder %s: %m", pem_dir);
        return;
    }
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (snprintf(path, sizeof path, "%s/%s", pem_dir, e->d_name) >= (int)sizeof path)
            continue;
        if (!strncmp(e->d_name, ".tmp.", 5) || !strcmp(e->d_name, "stats.dat.tmp") || !strcmp(e->d_name, "prefetch.tmp")
            || !strcmp(e->d_name, "clients.dat.tmp") || !strcmp(e->d_name, "clients.ignore.tmp")
            || !strcmp(e->d_name, "domains.list.tmp")) {
            unlink(path);
            continue;
        }
        if (e->d_name[0] == '.' || is_reserved_file(e->d_name))
            continue;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        cert_file_count++;
        if (st.st_mode & 077)
            (void)chmod(path, 0600);    /* files from older versions were world-readable */
    }
    closedir(d);
    log_msg(LGG_NOTICE, "%d certificate files in %s (limit %d)", cert_file_count, pem_dir, cert_file_limit);
}

/* ---- certificate generation ------------------------------------------------------- */

static EVP_PKEY *new_leaf_key(void)
{
#ifdef PIXELSERV_RSA_LEAF
    /* legacy: RSA 2048 leaf keys (slow to generate on small devices) */
# if OPENSSL_VERSION_MAJOR >= 3
    return EVP_RSA_gen(2048);
# else
    EVP_PKEY *key = NULL;
    BIGNUM *e = BN_new();
    RSA *rsa = RSA_new();
    if (e && rsa && BN_set_word(e, RSA_F4) && RSA_generate_key_ex(rsa, 2048, e, NULL) == 1
        && (key = EVP_PKEY_new()) != NULL && EVP_PKEY_assign_RSA(key, rsa) == 1)
        rsa = NULL;             /* owned by key now */
    else {
        EVP_PKEY_free(key);
        key = NULL;
    }
    RSA_free(rsa);
    BN_free(e);
    return key;
# endif
#else
    /* default: ECDSA P-256, generated in milliseconds even on a Raspberry Pi */
# if OPENSSL_VERSION_MAJOR >= 3
    return EVP_EC_gen("P-256");
# else
    EVP_PKEY *key = NULL;
    EC_KEY *eckey = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (eckey && EC_KEY_generate_key(eckey) == 1 && (key = EVP_PKEY_new()) != NULL
        && EVP_PKEY_assign_EC_KEY(key, eckey) == 1)
        return key;
    EVP_PKEY_free(key);
    EC_KEY_free(eckey);
    return NULL;
# endif
#endif
}

static int add_ext(X509 *x, X509V3_CTX *v3, int nid, const char *value)
{
    X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, v3, nid, (char *)value);
    int ok;
    if (ext == NULL)
        return 0;
    ok = X509_add_ext(x, ext, -1);
    X509_EXTENSION_free(ext);
    return ok != 0;
}

static X509 *ca_cert(void)
{
    X509_INFO *inf;
    int i;
    if (g_ct && g_ct->cachain)
        for (i = 0; i < sk_X509_INFO_num(g_ct->cachain); i++)
            if ((inf = sk_X509_INFO_value(g_ct->cachain, i)) && inf->x509)
                return inf->x509;
    return NULL;
}

/* Create certificate <pem_dir>/<pem_fn> (certificate and private key in one PEM file).
   Written to a temporary file first and renamed, so a crash or power cut never leaves a
   half-written file behind. Returns 0 on success. */
static int generate_cert(const char *pem_fn, const char *path)
{
    char cn[PIXELSERV_MAX_SERVER_NAME + 2], san[PIXELSERV_MAX_SERVER_NAME + 8], tmp[PIXELSERV_MAX_PATH];
    EVP_PKEY *key = NULL;
    X509 *x509 = NULL;
    BIGNUM *serial = NULL;
    X509V3_CTX v3;
    const EVP_MD *md = EVP_sha256();
    FILE *fp = NULL;
    int fd = -1, ok = 0, existed;

    if (!g_ct || !g_ct->usable)
        return -1;
    snprintf(cn, sizeof cn, "%s", pem_fn);
    if (cn[0] == '_')
        cn[0] = '*';                    /* wildcard certificate */

    if ((key = new_leaf_key()) == NULL || (x509 = X509_new()) == NULL)
        goto done;
    if ((serial = BN_new()) == NULL || !BN_rand(serial, 63, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY)
        || BN_is_zero(serial) || !BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(x509)))
        goto done;
    X509_set_version(x509, 2);          /* X509 v3 */
    X509_gmtime_adj(X509_getm_notBefore(x509), -PIXEL_LEAF_BACKDATE);
    X509_gmtime_adj(X509_getm_notAfter(x509), PIXEL_LEAF_LIFETIME - PIXEL_LEAF_BACKDATE);
    X509_set_issuer_name(x509, g_ct->issuer);
    /* a CN holds at most 64 characters; longer names are only in the SAN, which is what clients check */
    if (!X509_NAME_add_entry_by_txt(X509_get_subject_name(x509), "CN", MBSTRING_ASC,
                                    (unsigned char *)(strlen(cn) <= 64 ? cn : "pixelserv-tls"), -1, -1, 0))
        goto done;
    if (!X509_set_pubkey(x509, key))
        goto done;

    X509V3_set_ctx(&v3, ca_cert(), x509, NULL, NULL, 0);
    snprintf(san, sizeof san, "%s:%s", is_ip_literal(cn) ? "IP" : "DNS", cn);
    if (!add_ext(x509, &v3, NID_subject_alt_name, san)
        || !add_ext(x509, &v3, NID_basic_constraints, "critical,CA:FALSE")
        || !add_ext(x509, &v3, NID_key_usage, "critical,digitalSignature")
        || !add_ext(x509, &v3, NID_ext_key_usage, "serverAuth")
        || !add_ext(x509, &v3, NID_subject_key_identifier, "hash"))
        goto done;
    (void)add_ext(x509, &v3, NID_authority_key_identifier, "keyid");   /* only when the CA has a key id */

    if (EVP_PKEY_base_id(g_ct->privkey) == EVP_PKEY_ED25519 || EVP_PKEY_base_id(g_ct->privkey) == EVP_PKEY_ED448)
        md = NULL;
    if (X509_sign(x509, g_ct->privkey, md) <= 0)
        goto done;

    if (snprintf(tmp, sizeof tmp, "%s/.tmp.XXXXXX", g_ct->pem_dir) >= (int)sizeof tmp)
        goto done;
    if ((fd = mkstemp(tmp)) < 0) {      /* created with mode 0600: the private key is for us only */
        log_msg(LGG_ERR, "%s: cannot create a file in %s: %m", __FUNCTION__, g_ct->pem_dir);
        goto done;
    }
    if ((fp = fdopen(fd, "w")) == NULL) {
        close(fd);
        unlink(tmp);
        goto done;
    }
    ok = PEM_write_X509(fp, x509) && PEM_write_PrivateKey(fp, key, NULL, NULL, 0, NULL, NULL);
    if (fflush(fp) != 0)
        ok = 0;
    if (fclose(fp) != 0)
        ok = 0;
    existed = (access(path, F_OK) == 0);
    if (!ok || rename(tmp, path) != 0) {
        log_msg(LGG_ERR, "%s: failed to write %s: %m", __FUNCTION__, path);
        unlink(tmp);
        ok = 0;
        goto done;
    }
    if (!existed)
        cert_file_count++;
    log_msg(LGG_NOTICE, "cert generated to disk: %s", pem_fn);

done:
    BN_free(serial);
    EVP_PKEY_free(key);
    X509_free(x509);
    return ok ? 0 : -1;
}

/* ---- certificate cache ------------------------------------------------------------- */

/* caller holds tbl_lock; index of name or -1 */
static int tbl_find(const char *name)
{
    int lo = 0, hi = sslctx_tbl_end - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(name, sslctx_tbl[mid].cert_name);
        if (c == 0)
            return mid;
        if (c < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return -1;
}

/* caller holds tbl_lock */
static void tbl_remove_at(int idx)
{
    free(sslctx_tbl[idx].cert_name);
    SSL_CTX_free(sslctx_tbl[idx].sslctx);
    sslctx_tbl_end--;
    memmove(&sslctx_tbl[idx], &sslctx_tbl[idx + 1], sizeof(sslctx_cache_struct) * (sslctx_tbl_end - idx));
    memset(&sslctx_tbl[sslctx_tbl_end], 0, sizeof(sslctx_cache_struct));
}

/* a new reference to the cached SSL_CTX, or NULL */
static SSL_CTX *tbl_get(const char *name, int count)
{
    SSL_CTX *ctx = NULL;
    int idx;

    pthread_mutex_lock(&tbl_lock);
    if ((idx = tbl_find(name)) >= 0) {
        ctx = sslctx_tbl[idx].sslctx;
        SSL_CTX_up_ref(ctx);
        sslctx_tbl[idx].reuse_count++;
        sslctx_tbl[idx].last_use = process_uptime();
        if (count)
            sslctx_tbl_cnt_hit++;
    } else if (count) {
        sslctx_tbl_cnt_miss++;
    }
    pthread_mutex_unlock(&tbl_lock);
    return ctx;
}

static void tbl_drop(const char *name)
{
    int idx;
    pthread_mutex_lock(&tbl_lock);
    if ((idx = tbl_find(name)) >= 0)
        tbl_remove_at(idx);
    pthread_mutex_unlock(&tbl_lock);
}

/* the cache takes its own reference to ctx; the least recently used entry makes room */
static int tbl_insert(const char *name, SSL_CTX *ctx)
{
    int lo, hi, idx, rv = -1;
    char *dup;

    pthread_mutex_lock(&tbl_lock);
    if (sslctx_tbl_size <= 0 || tbl_find(name) >= 0)
        goto out;
    if ((dup = strdup(name)) == NULL)
        goto out;
    if (sslctx_tbl_end >= sslctx_tbl_size) {
        unsigned int oldest = (unsigned int)-1;
        int lru = 0;
        for (idx = 0; idx < sslctx_tbl_end; idx++)
            if (sslctx_tbl[idx].last_use < oldest) {
                oldest = sslctx_tbl[idx].last_use;
                lru = idx;
            }
        tbl_remove_at(lru);
        sslctx_tbl_cnt_purge++;
    }
    lo = 0; hi = sslctx_tbl_end;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (strcmp(sslctx_tbl[mid].cert_name, name) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    memmove(&sslctx_tbl[lo + 1], &sslctx_tbl[lo], sizeof(sslctx_cache_struct) * (sslctx_tbl_end - lo));
    SSL_CTX_up_ref(ctx);
    sslctx_tbl[lo].cert_name = dup;
    sslctx_tbl[lo].sslctx = ctx;
    sslctx_tbl[lo].last_use = process_uptime();
    sslctx_tbl[lo].reuse_count = 0;
    sslctx_tbl_end++;
    rv = 0;
out:
    pthread_mutex_unlock(&tbl_lock);
    return rv;
}

void sslctx_tbl_init(int tbl_size)
{
    if (tbl_size <= 0)
        return;
    sslctx_tbl_end = 0;
    sslctx_tbl = calloc(tbl_size, sizeof(sslctx_cache_struct));
    if (!sslctx_tbl) {
        sslctx_tbl_size = 0;
        log_msg(LGG_ERR, "Failed to allocate sslctx_tbl of size %d", tbl_size);
    } else {
        sslctx_tbl_size = tbl_size;
        sslctx_tbl_cnt_hit = sslctx_tbl_cnt_miss = sslctx_tbl_cnt_purge = 0;
    }
}

void sslctx_tbl_cleanup(void)
{
    pthread_mutex_lock(&tbl_lock);
    while (sslctx_tbl_end > 0)
        tbl_remove_at(sslctx_tbl_end - 1);
    free(sslctx_tbl);
    sslctx_tbl = NULL;
    sslctx_tbl_size = 0;
    pthread_mutex_unlock(&tbl_lock);
}

static int leaf_expiring(SSL_CTX *ctx)
{
    X509 *x = SSL_CTX_get0_certificate(ctx);
    time_t t = time(NULL) + PIXEL_LEAF_RENEW;
    return x == NULL || X509_cmp_time(X509_get0_notAfter(x), &t) <= 0;
}

static SSL_CTX* create_child_sslctx(const char* full_pem_path)
{
    /* The SSL_CTX only carries the certificate, key and chain: protocol versions, ciphers and
       session settings come from the default context that SSL_new() copies them from. */
    SSL_CTX *sslctx = SSL_CTX_new(TLS_server_method());
    X509_INFO *inf;
    int i;

    if (sslctx == NULL)
        return NULL;
    if (SSL_CTX_use_certificate_file(sslctx, full_pem_path, SSL_FILETYPE_PEM) <= 0
        || SSL_CTX_use_PrivateKey_file(sslctx, full_pem_path, SSL_FILETYPE_PEM) <= 0
        || !SSL_CTX_check_private_key(sslctx)) {
        SSL_CTX_free(sslctx);
        log_msg(LGG_WARNING, "%s: cannot use %s", __FUNCTION__, full_pem_path);
        return NULL;
    }
    if (g_ct && g_ct->cachain) {
        for (i = sk_X509_INFO_num(g_ct->cachain) - 1; i >= 0; i--) {
            if ((inf = sk_X509_INFO_value(g_ct->cachain, i)) && inf->x509) {
                X509_up_ref(inf->x509);
                if (!SSL_CTX_add_extra_chain_cert(sslctx, inf->x509)) {
                    X509_free(inf->x509);
                    SSL_CTX_free(sslctx);
                    log_msg(LGG_ERR, "%s: cannot add CA cert %d", __FUNCTION__, i);
                    return NULL;
                }
            }
        }
    }
    return sslctx;
}

static void remove_cert_file(const char *path)
{
    if (unlink(path) == 0 && cert_file_count > 0)
        cert_file_count--;
}

/* Returns a new reference to the SSL_CTX for pem_file, creating (or renewing) the certificate when
   needed. exempt: the name is the server's own address (no SNI), which does not count against the limit. *st is SSL_HIT on success, SSL_MISS when no certificate can be made (no usable CA, or the
   certificate limit is reached) and SSL_ERR when the certificate is unusable. */
static SSL_CTX *leaf_ctx(const char *pem_file, ssl_enum *st, int exempt)
{
    char path[PIXELSERV_MAX_PATH];
    SSL_CTX *ctx;
    int renew = 0, attempt;
    struct stat sb;

    if (is_reserved_file(pem_file)) {
        log_msg(LGG_WARNING, "refused a certificate request for the reserved name %s", pem_file);
        *st = SSL_ERR;
        return NULL;
    }
    ctx = tbl_get(pem_file, 1);
    if (ctx && !leaf_expiring(ctx)) {
        *st = SSL_HIT;
        return ctx;
    }
    if (ctx) {
        log_msg(LGG_NOTICE, "certificate %s expires soon: renewing", pem_file);
        SSL_CTX_free(ctx);
        ctx = NULL;
        tbl_drop(pem_file);
        renew = 1;
    }
    if (snprintf(path, sizeof path, "%s/%s", g_ct->pem_dir, pem_file) >= (int)sizeof path) {
        *st = SSL_ERR;
        return NULL;
    }

    *st = SSL_UNKNOWN;
    pthread_mutex_lock(&gen_lock);
    if (!renew && (ctx = tbl_get(pem_file, 0)) != NULL)
        goto cached;                    /* another thread just made it */
    for (attempt = 0; attempt < 3 && !ctx; attempt++) {
        if (renew || stat(path, &sb) != 0) {
            if (!g_ct->usable) {
                log_msg(LGG_WARNING, "no usable CA: cannot create a certificate for %s", pem_file);
                *st = SSL_MISS;
                break;
            }
            if (!renew && !exempt && cert_file_count >= cert_file_limit) {
                log_msg(LGG_WARNING, "certificate limit (%d) reached: not creating %s", cert_file_limit, pem_file);
                *st = SSL_MISS;
                break;
            }
            if (generate_cert(pem_file, path) != 0) {
                *st = SSL_ERR;
                break;
            }
            renew = 0;
        }
        ctx = create_child_sslctx(path);
        if (ctx && leaf_expiring(ctx)) {    /* old file that is (nearly) expired */
            SSL_CTX_free(ctx);
            ctx = NULL;
            renew = 1;
            continue;
        }
        if (!ctx) {                         /* truncated by a power cut, or foreign: replace it */
            if (lstat(path, &sb) != 0 || !S_ISREG(sb.st_mode)) {
                log_msg(LGG_WARNING, "%s is not a certificate file: left alone", pem_file);
                *st = SSL_ERR;
                break;
            }
            log_msg(LGG_WARNING, "replacing unusable certificate file %s", pem_file);
            remove_cert_file(path);
            renew = 0;
        }
    }
    if (ctx)
        tbl_insert(pem_file, ctx);
    else if (*st == SSL_UNKNOWN)
        *st = SSL_ERR;
cached:
    pthread_mutex_unlock(&gen_lock);
    if (ctx)
        *st = SSL_HIT;
    return ctx;
}

/* ---- cache persistence ------------------------------------------------------------------ */

typedef struct { const char *name; int reuse; } prefetch_ent;

static int cmp_prefetch(const void *a, const void *b)
{
    return ((const prefetch_ent *)b)->reuse - ((const prefetch_ent *)a)->reuse;   /* most used first */
}

void sslctx_tbl_load(const char* pem_dir)
{
    FILE *fp;
    char fname[PIXELSERV_MAX_PATH], line[PIXELSERV_MAX_SERVER_NAME + 32], name[PIXELSERV_MAX_SERVER_NAME + 2];

    snprintf(fname, sizeof fname, "%s/prefetch", pem_dir);
    if ((fp = fopen(fname, "r")) == NULL) {
        log_msg(LGG_NOTICE, "%s: %s doesn't exist.", __FUNCTION__, fname);
        return;
    }
    while (fgets(line, sizeof line, fp) && sslctx_tbl_end < sslctx_tbl_size) {
        SSL_CTX *sslctx;
        if (sscanf(line, "%254s", name) != 1 || strchr(name, '/') || is_reserved_file(name))
            continue;
        if (snprintf(fname, sizeof fname, "%s/%s", pem_dir, name) >= (int)sizeof fname)
            continue;
        if ((sslctx = create_child_sslctx(fname)) == NULL)
            continue;
        if (leaf_expiring(sslctx)) {    /* renewed on demand */
            SSL_CTX_free(sslctx);
            continue;
        }
        tbl_insert(name, sslctx);
        SSL_CTX_free(sslctx);           /* the cache holds its own reference */
        log_msg(LGG_INFO, "%s: %s", __FUNCTION__, name);
    }
    fclose(fp);
    sslctx_tbl_cnt_miss = 0;            /* reset */
}

/* Writes the names of the cached certificates, most used first. The cache itself is not reordered. */
void sslctx_tbl_save(const char* pem_dir)
{
    char fname[PIXELSERV_MAX_PATH], tmp[PIXELSERV_MAX_PATH];
    prefetch_ent *arr;
    FILE *fp;
    int i, n;

    if (snprintf(fname, sizeof fname, "%s/prefetch", pem_dir) >= (int)sizeof fname
        || snprintf(tmp, sizeof tmp, "%s/prefetch.tmp", pem_dir) >= (int)sizeof tmp)
        return;
    pthread_mutex_lock(&tbl_lock);
    n = sslctx_tbl_end;
    arr = n > 0 ? malloc(n * sizeof(prefetch_ent)) : NULL;
    if (arr) {
        for (i = 0; i < n; i++) {
            arr[i].name = sslctx_tbl[i].cert_name;
            arr[i].reuse = sslctx_tbl[i].reuse_count;
        }
        qsort(arr, n, sizeof(prefetch_ent), cmp_prefetch);
        if ((fp = fopen(tmp, "w")) == NULL) {
            log_msg(LGG_ERR, "%s: failed to open %s", __FUNCTION__, tmp);
        } else {
            for (i = 0; i < n; i++)
                fprintf(fp, "%s\t%d\n", arr[i].name, arr[i].reuse);
            if (fclose(fp) == 0)
                rename(tmp, fname);
            else
                unlink(tmp);
        }
        free(arr);
    }
    pthread_mutex_unlock(&tbl_lock);
}

/* ---- CA ---------------------------------------------------------------------------------------- */

static int pem_passwd_cb(char *buf, int size, int rwflag, void *u) {
    int rv = 0, fd;
    char fname[PIXELSERV_MAX_PATH];
    (void)rwflag;

    if (snprintf(fname, sizeof fname, "%s/ca.key.passphrase", (char*)u) >= (int)sizeof fname)
        return 0;
    if ((fd = open(fname, O_RDONLY)) < 0) {
        log_msg(LGG_ERR, "%s: failed to open ca.key.passphrase", __FUNCTION__);
        return 0;
    }
    rv = (int)read(fd, buf, size);
    close(fd);
    if (rv < 0)
        return 0;
    while (rv > 0 && (buf[rv - 1] == '\n' || buf[rv - 1] == '\r'))
        rv--;                           /* trim the line end, nothing else */
    return rv;
}

void cert_tlstor_init(const char *pem_dir, cert_tlstor_t *ct)
{
    FILE *fp;
    char file[PIXELSERV_MAX_PATH];
    X509 *ca = NULL;
    struct stat st;
    X509_INFO *inf;
    int i, days, secs;

    memset(ct, 0, sizeof(cert_tlstor_t));
    ct->pem_dir = pem_dir;
    g_ct = ct;

    snprintf(file, sizeof file, "%s/ca.crt", pem_dir);
    if ((fp = fopen(file, "r")) == NULL) {
        log_msg(LGG_CRIT, "no CA certificate (%s: %m): HTTPS is disabled. Create ca.crt and ca.key, see the README", file);
        return;
    }
    ct->cachain = PEM_X509_INFO_read(fp, NULL, NULL, NULL);
    fclose(fp);
    for (i = 0; ct->cachain && i < sk_X509_INFO_num(ct->cachain); i++)
        if ((inf = sk_X509_INFO_value(ct->cachain, i)) && inf->x509) {
            ca = inf->x509;
            break;
        }
    if (ca == NULL) {
        log_msg(LGG_CRIT, "%s holds no certificate", file);
        ct->broken = 1;
        return;
    }
    ct->issuer = X509_NAME_dup(X509_get_subject_name(ca));

    snprintf(file, sizeof file, "%s/ca.key", pem_dir);
    if ((fp = fopen(file, "r")) == NULL) {
        log_msg(LGG_CRIT, "no CA key (%s: %m): HTTPS is disabled", file);
        ct->broken = 1;
        return;
    }
    if (fstat(fileno(fp), &st) == 0 && (st.st_mode & 077))
        log_msg(LGG_WARNING, "%s is readable by other users: run chmod 600 on it", file);
    ct->privkey = PEM_read_PrivateKey(fp, NULL, pem_passwd_cb, (void*)pem_dir);
    fclose(fp);
    if (ct->privkey == NULL) {
        log_msg(LGG_CRIT, "cannot read %s (wrong passphrase or not a private key)", file);
        ct->broken = 1;
        return;
    }
    if (!X509_check_private_key(ca, ct->privkey)) {
        log_msg(LGG_CRIT, "ca.key does not belong to ca.crt");
        ct->broken = 1;
        return;
    }
    ct->usable = 1;

    if (ASN1_TIME_diff(&days, &secs, NULL, X509_get0_notAfter(ca))) {
        ct->ca_not_after = time(NULL) + (time_t)days * 86400 + secs;
        if (ca_days_left() < 0)
            log_msg(LGG_CRIT, "the CA certificate has EXPIRED: devices no longer trust it. Create a new CA");
        else if (ca_days_left() < PIXEL_CA_WARN_DAYS)
            log_msg(LGG_CRIT, "the CA certificate expires in %d days: create a new CA and install it on your devices", ca_days_left());
    }
}

void cert_tlstor_cleanup(cert_tlstor_t *c)
{
    sk_X509_INFO_pop_free(c->cachain, X509_INFO_free);
    X509_NAME_free(c->issuer);
    EVP_PKEY_free(c->privkey);
    c->cachain = NULL;
    c->issuer = NULL;
    c->privkey = NULL;
}

/* ---- housekeeping thread ------------------------------------------------------------------------ */

void *housekeeping(void *ptr)
{
    cert_tlstor_t *ct = (cert_tlstor_t *) ptr;
    unsigned runs = 0;
    const unsigned per_slow = PIXEL_HOUSEKEEPING / PIXEL_TICK;      /* the slow jobs run every PIXEL_HOUSEKEEPING seconds */

    sleep(5);
    clients_tick();                     /* first pass soon after the start: names and MAC addresses of known devices */
    for (;;) {
        sleep(PIXEL_TICK - 5);
        runs++;
        clients_tick();                 /* MAC addresses, names of devices, weekly report */
        domains_tick();                 /* learned telemetry patterns confirm themselves after 7 days */
        if (runs % per_slow)
            continue;
#if OPENSSL_VERSION_NUMBER >= 0x30400000L
        SSL_CTX_flush_sessions_ex(g_sslctx, time(NULL));
#else
        SSL_CTX_flush_sessions(g_sslctx, time(NULL));
#endif
        stats_save_periodic(ct->pem_dir);
        if (ct->ca_not_after && runs % (86400 / PIXEL_TICK) == 0 && ca_days_left() < PIXEL_CA_WARN_DAYS)
            log_msg(LGG_CRIT, "the CA certificate %s in %d days: create a new CA and install it on your devices",
                    ca_days_left() < 0 ? "expired" : "expires", ca_days_left() < 0 ? -ca_days_left() : ca_days_left());
        if (kcc == 0) {
            if (runs % (3600 / PIXEL_TICK) == 0)
                conn_stor_flush();      /* give the connection pool back after an idle hour */
#if defined(__GLIBC__) && !defined(__UCLIBC__)
            malloc_trim(0);
#endif
        }
    }
    return NULL;
}

/* ---- TLS --------------------------------------------------------------------------------------------- */

/* Reads the first server name from the ClientHello, exactly as long as it says.
   Returns 1 and the name in out, 0 when there is no server_name extension, -1 when it is malformed. */
static int get_sni(SSL *s, char *out, size_t outlen)
{
    const unsigned char *p;
    size_t remaining, len;

    if (!SSL_client_hello_get0_ext(s, TLSEXT_TYPE_server_name, &p, &remaining))
        return 0;
    if (remaining < 5)
        return -1;
    len = ((size_t)p[0] << 8) | p[1];           /* length of the server name list */
    p += 2;
    remaining -= 2;
    if (len != remaining || *p++ != TLSEXT_NAMETYPE_host_name)
        return -1;
    len = ((size_t)p[0] << 8) | p[1];           /* length of the first host name */
    p += 2;
    remaining -= 3;
    if (len == 0 || len > remaining || len >= outlen)
        return -1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 1;
}

int tls_clienthello_cb(SSL *ssl, int *ad, void *arg)
{
    tlsext_cb_arg_struct *cbarg = SSL_get_app_data(ssl);
    char name[PIXELSERV_MAX_SERVER_NAME + 2], pem_file[PIXELSERV_MAX_SERVER_NAME + 3];
    SSL_CTX *ctx;
    int r, own_address = 0;
    (void)arg;

    if (cbarg == NULL || g_ct == NULL) {
        *ad = SSL_AD_INTERNAL_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
    }
    r = get_sni(ssl, name, sizeof name);
    if (r < 0 || (r > 0 && !pixel_host_normalize(name))) {
        log_msg(LGG_WARNING, "rejected a TLS ClientHello with an invalid server name");
        cbarg->status = SSL_ERR;
        *ad = SSL_AD_ILLEGAL_PARAMETER;
        return SSL_CLIENT_HELLO_ERROR;
    }
    if (r == 0) {
        if (!fallback_name(cbarg->server_ip, name, sizeof name)) {
            log_msg(LGG_WARNING, "SNI failed. server name and ip empty.");
            cbarg->status = SSL_ERR;
            *ad = SSL_AD_INTERNAL_ERROR;
            return SSL_CLIENT_HELLO_ERROR;
        }
        own_address = 1;
    }
    snprintf(cbarg->servername, sizeof cbarg->servername, "%s", name);
    if (pixel_pem_name(name, pem_file, sizeof pem_file) != 0) {
        cbarg->status = SSL_ERR;
        *ad = SSL_AD_INTERNAL_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
    }

    if ((ctx = leaf_ctx(pem_file, &cbarg->status, own_address)) == NULL) {
        *ad = SSL_AD_INTERNAL_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
    }
    r = SSL_set_SSL_CTX(ssl, ctx) != NULL;
    SSL_CTX_free(ctx);                          /* SSL_set_SSL_CTX() took its own reference */
    if (!r) {
        cbarg->status = SSL_ERR;
        *ad = SSL_AD_INTERNAL_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
    }
    return SSL_CLIENT_HELLO_SUCCESS;
}

/* The default context holds everything a connection is configured with when SSL_new() copies it
   (protocol versions, ciphers, session cache). The ClientHello callback then swaps in the
   certificate of the requested host. */
SSL_CTX* create_default_sslctx(void)
{
    if (g_sslctx)
        return g_sslctx;

    g_sslctx = SSL_CTX_new(TLS_server_method());
    SSL_CTX_set_options(g_sslctx,
          SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION |
          SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 |
          SSL_OP_CIPHER_SERVER_PREFERENCE);
    SSL_CTX_set_mode(g_sslctx, SSL_MODE_RELEASE_BUFFERS);
    SSL_CTX_set_min_proto_version(g_sslctx, TLS1_2_VERSION);
    SSL_CTX_set_max_proto_version(g_sslctx, TLS1_3_VERSION);
    SSL_CTX_sess_set_cache_size(g_sslctx, PIXEL_SSL_SESS_CACHE_SIZE);
    SSL_CTX_set_session_cache_mode(g_sslctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_set_timeout(g_sslctx, PIXEL_SSL_SESS_TIMEOUT);
    if (SSL_CTX_set_cipher_list(g_sslctx, PIXELSERV_CIPHER_LIST) <= 0)
        log_msg(LGG_ERR, "cipher_list cannot be set");
    if (SSL_CTX_set_ciphersuites(g_sslctx, PIXELSERV_TLSV1_3_CIPHERS) <= 0)
        log_msg(LGG_ERR, "failed to set TLSv1.3 ciphersuites");
    SSL_CTX_set1_groups_list(g_sslctx, "X25519:P-256");
    SSL_CTX_set_client_hello_cb(g_sslctx, tls_clienthello_cb, NULL);
    return g_sslctx;
}

SSL *tls_session_new(int fd, tlsext_cb_arg_struct *t)
{
    SSL *ssl = SSL_new(g_sslctx);
    if (ssl == NULL)
        return NULL;
    if (!SSL_set_fd(ssl, fd)) {
        SSL_free(ssl);
        return NULL;
    }
    SSL_set_app_data(ssl, t);
    return ssl;
}

int is_ssl_conn(int fd, char *srv_ip, int srv_ip_len, const int *ssl_ports, int num_ssl_ports) {

    char server_ip[INET6_ADDRSTRLEN] = {'\0'};
    struct sockaddr_storage sin_addr;
    socklen_t sin_addr_len = sizeof(sin_addr);
    char port[NI_MAXSERV] = {'\0'};
    int rv = 0, i;

    if (getsockname(fd, (struct sockaddr*)&sin_addr, &sin_addr_len) != 0
        || getnameinfo((struct sockaddr *)&sin_addr, sin_addr_len,
                       server_ip, sizeof server_ip,
                       port, sizeof port,
                       NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        log_msg(LGG_ERR, "getsockname/getnameinfo: %s", strerror(errno));
        return 0;
    }
    if (srv_ip)
        snprintf(srv_ip, srv_ip_len, "%s", server_ip);
    for(i=0; i<num_ssl_ports; i++)
        if(atoi(port) == ssl_ports[i])
            rv = ssl_ports[i];
    return rv;
}

void run_benchmark(const cert_tlstor_t *ct, const char *cert)
{
    int c, d;
    char cert_file[PIXELSERV_MAX_PATH];
    struct stat st;
    struct timespec tm;
    float r_tm0 = 0, g_tm0 = 0, tm1;
    SSL_CTX *sslctx = NULL;

    printf("CERT_PATH: %s\n", ct->pem_dir);
    if (!ct->usable) {
        printf("no usable CA in CERT_PATH\n");
        return;
    }
    if (cert) {
        snprintf(cert_file, sizeof cert_file, "%s/%s", ct->pem_dir, cert);
        if (stat(cert_file, &st) != 0) {
            printf("CERT_FILE: %s not found\n", cert);
            return;
        }
    } else
        cert = "_.bing.com";
    snprintf(cert_file, sizeof cert_file, "%s/%s", ct->pem_dir, cert);
    printf("CERT_FILE: %s\n", cert);

    for (c=1; c<=10; c++) {
        get_time(&tm);
        for (d=0; d<5; d++)
            generate_cert(cert, cert_file);
        tm1 = elapsed_time_msec(tm) / 5.0;
        printf("%2d. generate cert to disk: %.3f ms\t", c, tm1);
        g_tm0 += tm1;

        get_time(&tm);
        for (d=0; d<5; d++) {
            stat(cert_file, &st);
            sslctx = create_child_sslctx(cert_file);
            if (sslctx) {
                tbl_insert(cert, sslctx);
                SSL_CTX_free(sslctx);
            }
        }
        tm1 = elapsed_time_msec(tm) / 5.0;
        printf("load from disk: %.3f ms\n", tm1);
        r_tm0 += tm1;
    }
    printf("generate to disk average: %.3f ms\n", g_tm0 / 10.0);
    printf("  load from disk average: %.3f ms\n", r_tm0 / 10.0);
}
