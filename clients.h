#ifndef CLIENTS_H
#define CLIENTS_H

#include <time.h>

/* What happened for one client address. The statistics page turns these into the
   "which devices fail HTTPS" table: a device that fails the handshake hundreds of times and
   never succeeds most likely does not have the CA certificate installed. */
typedef enum {
    CL_HTTP,            /* plain HTTP request */
    CL_OK,              /* HTTPS request served */
    CL_FAIL_CA,         /* handshake failed: client reported an unknown CA */
    CL_FAIL_CERT,       /* handshake failed: client reported a bad or unknown certificate */
    CL_FAIL_SHUT,       /* handshake failed: client closed the connection after our ServerHello */
    CL_FAIL_OLD,        /* handshake refused: client only speaks TLS 1.1 or older */
    CL_FAIL_OTHER,      /* handshake failed for another reason (silent client, I/O error ...) */
    CL_FAIL_APP,        /* handshake failed on an app telemetry host: expected, apps ignore user CAs (see domains.h) */
    CL_EVENTS
} client_event;

/* dir: certificate folder (clients.dat, clients.ignore, oui.txt live there)
   leases: dnsmasq/Pi-hole lease file for names and MAC addresses, or NULL to look in the usual places */
void clients_init(const char *dir, const char *leases);
/* failed handshakes in 7 days before a device is put on the list (default 500) */
void clients_set_threshold(int n);
/* addr is a 16-byte address, IPv4 as ::ffff:a.b.c.d. Called from the main thread. */
void clients_record(const unsigned char addr[16], client_event ev);
void clients_save(const char *dir);
void clients_reset(void);
/* Once a minute from the housekeeping thread: MAC addresses, names, weekly report. */
void clients_tick(void);
/* Section for the statistics page (allocated, caller frees) and the tab-separated version */
char *clients_html(void);
char *clients_text(void);
int clients_attention_count(void);     /* devices that most likely lack the CA certificate */
/* a failed handshake that was not app telemetry (main thread); kept per address since the last reset */
void clients_note_unexpected(const unsigned char addr[16]);
/* those failures from devices that cannot or need not install the CA (TVs, consoles, ignored), by today's view */
unsigned long long clients_excluded_total(void);
int clients_seen_count(int *ipv4, int *ipv6);
/* ?ignore=KEY&k=TOKEN or ?unignore=KEY&k=TOKEN after the statistics URL: returns 1 when it was one */
int clients_ignore_request(const char *path, const char *stats_url);

/* helpers shared with the connection threads */
void client_addr_from_fd(int fd, unsigned char addr[16]);

#endif
