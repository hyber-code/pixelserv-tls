/* Unit checks for host-name handling and the certificate cache. Built and run by tests/unit.sh */
#include "../certs.c"   /* the file itself, to reach its static functions */
#include "../domains.h"
#include <assert.h>
static int fails;
#define T(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main(void)
{
    char out[300], h[300];
    /* host names */
    snprintf(h, sizeof h, "WWW.Example.COM"); T(pixel_host_normalize(h) && !strcmp(h, "www.example.com"));
    snprintf(h, sizeof h, "a..b"); T(!pixel_host_normalize(h));
    snprintf(h, sizeof h, ".a.b"); T(!pixel_host_normalize(h));
    snprintf(h, sizeof h, "a.b."); T(!pixel_host_normalize(h));
    snprintf(h, sizeof h, "a/b.c"); T(!pixel_host_normalize(h));
    snprintf(h, sizeof h, "_x.com"); T(!pixel_host_normalize(h));
    snprintf(h, sizeof h, "a_b.com"); T(pixel_host_normalize(h));
    snprintf(h, sizeof h, "xn--bcher-kva.example"); T(pixel_host_normalize(h));
    snprintf(h, sizeof h, "1.2.3.4"); T(pixel_host_normalize(h));
    /* file names */
    T(!pixel_pem_name("example.com", out, sizeof out) && !strcmp(out, "example.com"));
    T(!pixel_pem_name("ads.example.com", out, sizeof out) && !strcmp(out, "_.example.com"));
    T(!pixel_pem_name("a.b.example.com", out, sizeof out) && !strcmp(out, "_.b.example.com"));
    T(!pixel_pem_name("ads.example.de", out, sizeof out) && !strcmp(out, "ads.example.de"));
    T(!pixel_pem_name("www.ads.example.co.uk", out, sizeof out) && !strcmp(out, "_.ads.example.co.uk"));
    T(!pixel_pem_name("192.168.1.20", out, sizeof out) && !strcmp(out, "192.168.1.20"));
    T(!pixel_pem_name("2001:db8::1", out, sizeof out) && !strcmp(out, "2001:db8::1"));
    T(!pixel_pem_name("localhost", out, sizeof out) && !strcmp(out, "localhost"));
    /* the server's own address when the client sent no SNI */
    T(fallback_name("192.168.1.5", out, sizeof out) && !strcmp(out, "192.168.1.5"));
    T(fallback_name("::ffff:192.168.1.5", out, sizeof out) && !strcmp(out, "192.168.1.5"));
    T(fallback_name("fe80::1%eth0", out, sizeof out) && !strcmp(out, "fe80::1"));
    T(fallback_name("2001:db8::7", out, sizeof out) && !strcmp(out, "2001:db8::7"));
    T(!fallback_name("", out, sizeof out));
    T(!fallback_name("not-an-ip", out, sizeof out));
    /* the cache: sorted insert, lookup, eviction of the least recently used */
    sslctx_tbl_init(3);
    SSL_CTX *c = SSL_CTX_new(TLS_server_method());
    T(tbl_insert("m.com", c) == 0); T(tbl_insert("a.com", c) == 0); T(tbl_insert("z.com", c) == 0);
    T(sslctx_tbl_end == 3 && !strcmp(sslctx_tbl[0].cert_name, "a.com") && !strcmp(sslctx_tbl[2].cert_name, "z.com"));
    SSL_CTX *g = tbl_get("m.com", 1); T(g == c); SSL_CTX_free(g);
    T(tbl_get("nope.com", 1) == NULL);
    T(tbl_insert("b.com", c) == 0);            /* full: one entry is evicted */
    T(sslctx_tbl_end == 3 && sslctx_tbl_cnt_purge == 1);
    for (int i = 1; i < sslctx_tbl_end; i++) T(strcmp(sslctx_tbl[i - 1].cert_name, sslctx_tbl[i].cert_name) < 0);
    tbl_drop("b.com"); T(sslctx_tbl_end == 2);
    sslctx_tbl_cleanup(); SSL_CTX_free(c);
    /* app telemetry patterns: keys and the built-in list (domains.c) */
    T(domains_key("region1.app-measurement.com", h, sizeof h) && !strcmp(h, "app-measurement.com"));
    T(domains_key("bjcdyi.launches.appsflyersdk.com", h, sizeof h) && !strcmp(h, "appsflyersdk.com"));
    T(domains_key("telemetry-console.api.playstation.com", h, sizeof h) && !strcmp(h, "api.playstation.com"));
    T(domains_key("W3-Reporting.Reddit.com", h, sizeof h) && !strcmp(h, "w3-reporting.reddit.com"));
    T(domains_key("ads.example.co.uk", h, sizeof h) && !strcmp(h, "example.co.uk"));
    T(domains_key("a.b.example.de", h, sizeof h) && !strcmp(h, "example.de"));
    T(!domains_key("192.168.1.20", h, sizeof h) && !domains_key("localhost", h, sizeof h) && !domains_key("", h, sizeof h));
    T(domains_builtin_match("region7.app-measurement.com") && domains_builtin_match("http-intake.logs.us5.datadoghq.com"));
    T(domains_builtin_match("telemetry.api.swiftkey.com") && domains_builtin_match("v10.events.data.microsoft.com"));
    T(domains_builtin_match("log32-normal-alisg.tiktokv.com") && domains_builtin_match("telemetry.anything.example"));
    T(!domains_builtin_match("www.google-analytics.com") && !domains_builtin_match("googleads.g.doubleclick.net"));
    T(!domains_builtin_match("api.playstation.com") && !domains_builtin_match("1.2.3.4") && !domains_builtin_match("notdatadoghq.com"));
    /* learning: one device, 50 failures, never served -> expected; served later -> watched again */
    {
        unsigned char c1[16] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff,192,168,1,2}, c2[16] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff,192,168,1,3};
        int i, e = 0;
        domains_init("/nonexistent-dir");
        for (i = 0; i < 49; i++) e = domains_note_fail("x.unknown-tracker.test", c1);
        T(e == 0);
        T(domains_note_fail("x.unknown-tracker.test", c1) == 1);          /* 50th: learned */
        domains_note_served("y.unknown-tracker.test");
        T(domains_note_fail("x.unknown-tracker.test", c1) == 0);          /* served a page: dropped */
        T(domains_note_fail("a.two-devices.test", c1) == 0 && domains_note_fail("a.two-devices.test", c2) == 1);
        T(domains_note_fail("p1.rotating.test", c1) == 0 && domains_note_fail("p2.rotating.test", c1) == 0 && domains_note_fail("p3.rotating.test", c1) == 1);
        T(domains_note_fail("region1.app-measurement.com", c1) == 1);    /* built in: at once */
        /* the page total follows today's decisions: built in 1 + rotating 3 + two-devices 2 = 6; the served
           pattern (51 failures) is not counted while it is being watched */
        T(domains_expected_total() == 6);
    }
    printf(fails ? "%d unit checks failed\n" : "unit checks passed\n", fails);
    return fails != 0;
}
