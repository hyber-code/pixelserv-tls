bin_PROGRAMS = pixelserv-tls
man1_MANS = pixelserv-tls.1
EXTRA_DIST = tools/gen-oui.py tests deploy docs debian

pixelserv_tls_CPPFLAGS = -DVERSION=\"$(PACKAGE_VERSION)\"
pixelserv_tls_CFLAGS = -DDROP_ROOT -DIF_MODE -DDEFAULT_PEM_PATH=\"/var/cache/pixelserv\"
pixelserv_tls_CFLAGS += -O3 -Wall -ffunction-sections -fdata-sections -fno-strict-aliasing -Wformat -Wformat-security -Wno-format-truncation $(HARDEN_CFLAGS) $(EXTRA_CFLAGS)
pixelserv_tls_LDFLAGS = $(HARDEN_LDFLAGS) $(EXTRA_LDFLAGS)
pixelserv_tls_SOURCES = pixelserv.c socket_handler.c certs.c clients.c domains.c util.c logger.c \
	certs.h clients.h domains.h logger.h oui_table.h socket_handler.h util.h
