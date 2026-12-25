#ifndef DOMAINS_H
#define DOMAINS_H

/* Expected failures: apps ignore a CA certificate that the user installed (Android apps, consoles,
   TVs), so their telemetry servers fail the handshake on every device, for ever. Those failures say
   nothing about whether the certificate is installed. This module tells them apart from the failures
   of a browser without the certificate, by the server name the client asked for (SNI):
   - a built-in list of app telemetry services (patterns),
   - a learned list: a pattern that fails from several devices and never serves a page is telemetry,
   - the user's own decisions on the statistics page (confirm, not telemetry, remove).
   Nothing here changes what is blocked: it only changes how the statistics page counts. */

#include <stddef.h>

void domains_init(const char *dir);               /* domains.list lives in the certificate folder */
/* Main thread, for a failed handshake of the certificate kind: 1 = expected app telemetry. Learns. */
int  domains_note_fail(const char *host, const unsigned char client[16]);
/* Main thread, for every HTTPS request that was served: a pattern that serves pages is not telemetry */
void domains_note_served(const char *host);
void domains_tick(void);                          /* once a minute: auto-confirm after 7 days, ageing */
void domains_save(void);
void domains_reset(void);                         /* counters only; decisions are kept */
char *domains_html(void);                         /* section for the statistics page (caller frees) */
char *domains_text(void);                         /* /domains.txt, tab separated (caller frees) */
/* ?dom-confirm=KEY&k=TOKEN, ?dom-not=KEY, ?dom-forget=KEY after the statistics URL: 1 when handled */
int  domains_request(const char *path, const char *stats_url);
unsigned domains_expected_7d(void);               /* expected failures in the last 7 days, all patterns */
/* expected failures since the statistics were last reset, by today's decisions: a pattern marked or learned
   later counts backwards too, and "Not telemetry" moves its failures back. For the HTTPS outcome on the page. */
unsigned long long domains_expected_total(void);

/* the pattern key a host name is learned under, "" for IP literals and single labels (for tests) */
int  domains_key(const char *host, char *out, size_t n);
/* does host match a built-in pattern (for tests) */
int  domains_builtin_match(const char *host);

#endif
