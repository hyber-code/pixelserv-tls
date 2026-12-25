#include "util.h" // _GNU_SOURCE

#include <ctype.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <sys/stat.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include "socket_handler.h"
#include "certs.h"
#include "logger.h"
#include "clients.h"
#include "domains.h"

// private data for socket_handler() use
  static const char httpcors_headers[] =
   "Access-Control-Allow-Origin: %s\r\n"
   "Access-Control-Allow-Credentials: true\r\n"
   "Access-Control-Allow-Headers: Origin, X-Requested-With, Content-Type, Accept, documentReferer\r\n";

  static const char httpnulltext[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: text/html; charset=UTF-8\r\n"
  "Connection: keep-alive\r\n"
  "Content-Length: 0\r\n"
  "%s" /* optional CORS */
  "\r\n";

  // HTTP 204 No Content for Google generate_204 URLs
  static const char http204[] =
  "HTTP/1.1 204 No Content\r\n"
  "Content-Length: 0\r\n"
  "Content-Type: text/html; charset=UTF-8\r\n"
  "\r\n";

  // HTML stats response pieces; the page runs inline script and style and nothing else
  static const char httpstats1[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: text/html; charset=utf-8\r\n"
  "Cache-Control: no-store\r\n"
  "X-Content-Type-Options: nosniff\r\n"
  "X-Frame-Options: DENY\r\n"
  "Referrer-Policy: no-referrer\r\n"
  "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
  "img-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n"
  "Content-Length: ";
  // total content length goes between these two strings
  static const char httpstats2[] =
  "\r\n"
  "Connection: keep-alive\r\n"
  "\r\n";
  // TXT stats response pieces
  static const char txtstats1[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: text/plain; charset=utf-8\r\n"
  "Cache-Control: no-store\r\n"
  "X-Content-Type-Options: nosniff\r\n"
  "Content-Length: ";
  // total content length goes between these two strings
  static const char txtstats2[] =
  "\r\n"
  "Connection: keep-alive\r\n"
  "\r\n";
  // split here because we care about the length of what follows
  static const char txtstats3[] =
  "\r\n";
  // Prometheus text format
  static const char metrics1[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
  "Cache-Control: no-store\r\n"
  "X-Content-Type-Options: nosniff\r\n"
  "Content-Length: ";

  static const char httpredirect[] =
  "HTTP/1.1 307 Temporary Redirect\r\n"
  "Location: %s\r\n"
  "Content-type: text/plain\r\n"
  "Content-length: 0\r\n"
  "Connection: keep-alive\r\n"
  "%s" /* optional CORS */
  "\r\n";

  static const char httpnullpixel[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: image/gif\r\n"
  "Content-length: 42\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "GIF89a" // header
  "\1\0\1\0"  // little endian width, height
  "\x80"    // Global Colour Table flag
  "\0"    // background colour
  "\0"    // default pixel aspect ratio
  "\1\1\1"  // RGB
  "\0\0\0"  // RBG black
  "!\xf9"  // Graphical Control Extension
  "\4"  // 4 byte GCD data follow
  "\1"  // there is transparent background color
  "\0\0"  // delay for animation
  "\0"  // transparent colour
  "\0"  // end of GCE block
  ","  // image descriptor
  "\0\0\0\0"  // NW corner
  "\1\0\1\0"  // height * width
  "\0"  // no local color table
  "\2"  // start of image LZW size
  "\1"  // 1 byte of LZW encoded image data
  "D"    // image data
  "\0"  // end of image data
  ";";  // GIF file terminator

  static const char http501[] =
  "HTTP/1.1 501 Method Not Implemented\r\n"
  "Connection: keep-alive\r\n"
  "\r\n";

  static const char httpnull_png[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: image/png\r\n"
  "Content-length: 67\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "\x89"
  "PNG"
  "\r\n"
  "\x1a\n"  // EOF
  "\0\0\0\x0d" // 13 bytes length
  "IHDR"
  "\0\0\0\1\0\0\0\1"  // width x height
  "\x08"  // bit depth
  "\x06"  // Truecolour with alpha
  "\0\0\0"  // compression, filter, interlace
  "\x1f\x15\xc4\x89"  // CRC
  "\0\0\0\x0a"  // 10 bytes length
  "IDAT"
  "\x78\x9c\x63\0\1\0\0\5\0\1"
  "\x0d\x0a\x2d\xb4"  // CRC
  "\0\0\0\0"  // 0 length
  "IEND"
  "\xae\x42\x60\x82";  // CRC

  static const char httpnull_jpg[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: image/jpeg\r\n"
  "Content-length: 159\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "\xff\xd8"  // SOI, Start Of Image
  "\xff\xe0"  // APP0
  "\x00\x10"  // length of section 16
  "JFIF\0"
  "\x01\x01"  // version 1.1
  "\x01"      // pixel per inch
  "\x00\x48"  // horizontal density 72
  "\x00\x48"  // vertical density 72
  "\x00\x00"  // size of thumbnail 0 x 0
  "\xff\xdb"  // DQT
  "\x00\x43"  // length of section 3+64
  "\x00"      // 0 QT 8 bit
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xff\xff\xff\xff\xff\xff\xff"
  "\xff\xc0"  // SOF
  "\x00\x0b"  // length 11
  "\x08\x00\x01\x00\x01\x01\x01\x11\x00"
  "\xff\xc4"  // DHT Define Huffman Table
  "\x00\x14"  // length 20
  "\x00\x01"  // DC table 1
  "\x00\x00\x00\x00\x00\x00\x00\x00"
  "\x00\x00\x00\x00\x00\x00\x00\x03"
  "\xff\xc4"  // DHT
  "\x00\x14"  // length 20
  "\x10\x01"  // AC table 1
  "\x00\x00\x00\x00\x00\x00\x00\x00"
  "\x00\x00\x00\x00\x00\x00\x00\x00"
  "\xff\xda"  // SOS, Start of Scan
  "\x00\x08"  // length 8
  "\x01"    // 1 component
  "\x01\x00"
  "\x00\x3f\x00"  // Ss 0, Se 63, AhAl 0
  "\x37" // image
  "\xff\xd9";  // EOI, End Of image

  static const char httpnull_swf[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: application/x-shockwave-flash\r\n"
  "Content-length: 25\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "FWS"
  "\x05"  // File version
  "\x19\x00\x00\x00"  // litle endian size 16+9=25
  "\x30\x0A\x00\xA0"  // Frame size 1 x 1
  "\x00\x01"  // frame rate 1 fps
  "\x01\x00"  // 1 frame
  "\x43\x02"  // tag type is 9 = SetBackgroundColor block 3 bytes long
  "\x00\x00\x00"  // black
  "\x40\x00"  // tag type 1 = show frame
  "\x00\x00";  // tag type 0 - end file

  static const char httpnull_ico[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: image/x-icon\r\n"
  "Cache-Control: max-age=2592000\r\n"
  "Content-length: 70\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "\x00\x00" // reserved 0
  "\x01\x00" // ico
  "\x01\x00" // 1 image
  "\x01\x01\x00" // 1 x 1 x >8bpp colour
  "\x00" // reserved 0
  "\x01\x00" // 1 colour plane
  "\x20\x00" // 32 bits per pixel
  "\x30\x00\x00\x00" // size 48 bytes
  "\x16\x00\x00\x00" // start of image 22 bytes in
  "\x28\x00\x00\x00" // size of DIB header 40 bytes
  "\x01\x00\x00\x00" // width
  "\x02\x00\x00\x00" // height
  "\x01\x00" // colour planes
  "\x20\x00" // bits per pixel
  "\x00\x00\x00\x00" // no compression
  "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
  "\x00\x00\x00\x00" // end of header
  "\x00\x00\x00\x00" // Colour table
  "\x00\x00\x00\x00" // XOR B G R
  "\x80\xF8\x9C\x41"; // AND ?

  /* Newer image types. A 1x1 transparent WebP (34 bytes) and an empty SVG */
  static const char httpnull_webp[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: image/webp\r\n"
  "Content-Length: 34\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "RIFF" "\x1a\x00\x00\x00" "WEBP" "VP8L" "\x0d\x00\x00\x00"
  "\x2f\x00\x00\x00" "\x10\x07\x10\x11\x11\x88\x88\xfe\x07\x00";

  static const char httpnull_svg[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: image/svg+xml\r\n"
  "Content-Length: 62\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1\" height=\"1\"/>";

  /* css, json and js are fetched by scripts, so like the default reply they carry CORS headers: %s */
  static const char httpnull_css[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: text/css; charset=UTF-8\r\n"
  "Content-Length: 0\r\n"
  "Connection: keep-alive\r\n"
  "%s" /* optional CORS */
  "\r\n";

  static const char httpnull_json[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: application/json\r\n"
  "Content-Length: 2\r\n"
  "Connection: keep-alive\r\n"
  "%s" /* optional CORS */
  "\r\n"
  "{}";

  static const char httpnull_js[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: application/javascript; charset=UTF-8\r\n"
  "Content-Length: 0\r\n"
  "Connection: keep-alive\r\n"
  "%s" /* optional CORS */
  "\r\n";

  /* HEAD: the headers of the default reply */
  static const char httphead[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: text/html; charset=UTF-8\r\n"
  "Content-Length: 0\r\n"
  "Connection: keep-alive\r\n"
  "\r\n";

  /* Answers to the connectivity checks operating systems make, so a device whose check host is
     blocked does not decide it is offline */
  static const struct { const char *path, *type, *body; } connectivity_checks[] = {
    { "/hotspot-detect.html",          "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>" },
    { "/library/test/success.html",    "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>" },
    { "/connecttest.txt",              "text/plain", "Microsoft Connect Test" },
    { "/ncsi.txt",                     "text/plain", "Microsoft NCSI" },
    { "/success.txt",                  "text/plain", "success\n" },
    { "/nm-check.txt",                 "text/plain", "NetworkManager is online\n" },
  };

  static const char httpoptions[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: text/html\r\n"
  "Content-length: 11\r\n"
  "Allow: GET,OPTIONS\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "GET,OPTIONS";

  static const char httpcacert[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-Type: application/x-x509-ca-cert\r\n"
  "Accept-Ranges: bytes\r\n"
  "Content-Length: ";
  static const char httpcacert2[] =
  "\r\n"
  "\r\n";

  static const char httpfilenotfound[] =
  "HTTP/1.1 404 Not Found\r\n"
  "Content-Type: text/plain\r\n"
  "Content-Length: 15\r\n"
  "\r\n"
  "404 - Not Found";

  static const char favicon_ico[] =
  "HTTP/1.1 200 OK\r\n"
  "Content-type: image/x-icon\r\n"
  "Content-length: 598\r\n"
  "Connection: keep-alive\r\n"
  "\r\n"
  "\x00\x00" // reserved 0
  "\x01\x00" // ico
  "\x01\x00" // 1 image
  "\x10\x10\x00" // 16 x 16 x >8bpp colour
  "\x00" // reserved 0
  "\x01\x00" // 1 colour plane
  "\x20\x00" // 32 bits per pixel
  "\x40\x02\x00\x00" // size 576 bytes
  "\x16\x00\x00\x00" // start of image 22 bytes in
  "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
  "\x00\x00\x00\x10\x00\x00\x00\x10\x08\x06\x00\x00\x00\x1f\xf3\xff"
  "\x61\x00\x00\x00\x06\x62\x4b\x47\x44\x00\xff\x00\xff\x00\xff\xa0"
  "\xbd\xa7\x93\x00\x00\x01\xf5\x49\x44\x41\x54\x38\xcb\x95\x91\x4b"
  "\x6b\x13\x51\x18\x86\x9f\x33\x33\x49\x26\x17\xab\x81\x6a\x89\x69"
  "\x24\x44\xac\x48\x2b\x54\x2a\x12\xd1\x08\x25\xb8\xd1\xae\xf4\x3f"
  "\x8a\x60\x41\x2b\x55\x90\xaa\x50\x5d\xc4\x45\x29\xb6\xa6\x41\x6d"
  "\x6a\x8b\x6d\xed\x18\x72\x31\x97\x69\x3a\xc9\xcc\x1c\x17\x2d\x85"
  "\x49\xc6\x85\x67\xf3\xc1\xe1\x7d\x9f\xf7\xbb\x88\xcd\xed\x9a\x7c"
  "\xff\x71\x0b\xf3\xb0\xc7\xff\xbc\x48\x38\x48\x3e\x97\x41\x7b\xb5"
  "\xf4\x8d\xc2\xca\xcf\x21\x81\x94\x00\x12\x10\xa7\x55\x08\xaf\xa6"
  "\xd7\xb3\xd1\x3a\xe6\x70\xb2\xaa\x2a\x8c\x27\x46\x48\xa7\xce\x11"
  "\x8d\x04\xd9\x37\x5a\x6c\xed\xd4\x19\xd4\x9a\xdd\x3e\xda\x20\x55"
  "\x55\x15\x6e\xcf\xa4\x98\xbb\x7f\x95\x78\x3c\x8c\x6d\xbb\x28\x8a"
  "\xe0\x73\xf1\x80\xf9\xc5\x0d\xaa\x35\x13\x71\x62\x12\x80\x36\xd8"
  "\x76\xe6\x52\x9c\x47\x73\x93\xd4\x6a\x26\x4f\x9e\xaf\x63\x59\x36"
  "\xd9\x99\x14\xb9\x6c\x9a\x46\xf3\x88\x67\x2f\x8b\xc8\xe3\xf9\x60"
  "\x10\xa0\x28\x30\x75\x6d\x0c\x3d\xa4\xb2\xf0\xe6\x2b\x6b\x25\x03"
  "\x80\x4a\xd5\x64\xec\x7c\x8c\x99\xeb\x17\x59\x5a\x2e\x53\x6f\x1c"
  "\x9e\x76\xa1\x78\x01\x0a\xb1\x48\x10\xcb\x72\xf8\xd3\xec\x22\x00"
  "\x55\x11\xb4\x4d\x8b\x56\xc7\x42\x55\x05\x7a\xc8\x93\xe9\x05\x38"
  "\x8e\x4b\xa5\x66\x12\x0a\xa9\x5c\xc9\x8c\x22\x04\xb8\xae\x24\x99"
  "\x18\x21\x9d\x8a\x63\x54\x3a\xb4\x3a\xd6\xc9\xf4\x3e\x23\x48\x29"
  "\x59\x2f\x19\xcc\xde\xc9\x70\x73\x3a\x49\x79\xa7\xc6\x44\x66\x94"
  "\x7c\xee\x32\x91\x70\x80\xe5\xc2\x36\xa6\xd9\xf3\x9c\xd3\x03\x10"
  "\x42\x60\x54\xda\xac\xae\xef\x73\x2f\x9b\xe6\xf1\xc3\x49\x52\xc9"
  "\xb3\x1c\xfc\x6e\x33\xbf\x58\x64\x6d\xc3\x18\x3a\xb9\x36\xf8\xe1"
  "\x38\x92\x4f\xab\x7b\xdc\xba\x31\xce\x99\x58\x88\xa7\x2f\xbe\xb0"
  "\xf9\xa3\x4a\xb3\x65\x79\xb6\xef\xbb\x83\xe3\x45\x0a\xf6\x7e\x35"
  "\x59\x2b\x19\x5c\x18\x8d\x22\x5d\x49\xbd\xd1\xf5\x35\xfb\x02\x00"
  "\x6c\xdb\xa5\xb0\xb2\x8b\xe3\x48\xa6\xa7\x12\xe8\xba\x86\xbf\x1d"
  "\x34\x3f\xb0\xa2\x08\x76\x76\x1b\xbc\x7e\xf7\x1d\xcb\xea\xe3\xba"
  "\x12\xe1\x63\x96\x80\x16\x8b\x06\x7d\xc9\xb6\xed\xf2\xf6\x43\x19"
  "\xd7\xfd\x57\x36\x44\xf4\x00\xda\x83\xfc\x04\x7a\x48\xa3\x7b\xd4"
  "\xf7\x8f\x10\xfe\xe6\xb0\x1e\x60\xf6\x6e\x86\xbf\x92\xfc\xd0\x99"
  "\x74\x8d\x76\xe7\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";

// private functions for socket_handler() use

// redirect utility functions
static char* strstr_last(const char* const str1, const char* const str2) {
  size_t len1, len2;
  const char *strp;
  len2 = strlen(str2);
  if (len2==0) {
    return (char *) str1;
  }
  len1 = strlen(str1);
  if (len1 < len2) {
    return 0;
  }
  for (strp = str1 + len1 - len2; ; strp--) {
    if (*strp == *str2 && strncmp(strp, str2, len2) == 0) {
      return (char *)strp;
    }
    if (strp == str1)
      break;
  }
  return 0;
}

/* strstr behavior undefined if one or more parameter is null.
   Not portable as MacOS default to crash. */
static char* strstr_first(const char* const str1, const char* const str2) {
  if (!str1) return NULL;
  if (!str2) return (char*)str1;
  return (char *)strstr(str1, str2);
}

static int from_hex(const char ch) {
  return isdigit((unsigned char)ch) ? ch - '0' : tolower((unsigned char)ch) - 'a' + 10;
}

/* decoded is at least as large as encoded; both may be the same buffer only when
   the caller does not need the encoded text afterwards */
static void urldecode(char* const decoded, const char* const encoded) {
  const char* pstr = encoded;
  char* pbuf = decoded;

  while (*pstr) {
    if (*pstr == '%') {
      if (isxdigit((unsigned char)pstr[1]) && isxdigit((unsigned char)pstr[2])) {
        *pbuf++ = from_hex(pstr[1]) << 4 | from_hex(pstr[2]);
        pstr += 2;
      } else {
        *pbuf++ = *pstr;     /* not an escape: keep the percent sign */
      }
    } else {
      *pbuf++ = *pstr;
    }
    pstr++;
  }
  *pbuf = '\0';
}

extern struct Global *g;

/* Case-insensitive lookup of one header in the header block [hdrs, end).
   Copies the value (without surrounding blanks) into out; returns 1 when found.
   The text is not modified, so this is safe to call from any thread. */
static int get_header(const char *hdrs, const char *end, const char *name, char *out, size_t outlen)
{
  size_t nlen = strlen(name);
  const char *p = hdrs;

  out[0] = '\0';
  while (p < end) {
    const char *nl = memchr(p, '\n', end - p);
    const char *eol = nl ? nl : end;
    size_t llen = eol - p;

    if (llen && p[llen - 1] == '\r')
      llen--;
    if (llen > nlen && p[nlen] == ':' && !strncasecmp(p, name, nlen)) {
      const char *v = p + nlen + 1, *ve = p + llen;
      size_t n;
      while (v < ve && (*v == ' ' || *v == '\t'))
        v++;
      while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t'))
        ve--;
      n = ve - v;
      if (n >= outlen)
        n = outlen - 1;
      memcpy(out, v, n);
      out[n] = '\0';
      return 1;
    }
    p = nl ? nl + 1 : end;
  }
  return 0;
}

static int peek_socket(int fd, SSL *ssl) {
  char buf[10];
  int rv = -1;

  if (!ssl)
    rv = recv(fd, buf, 10, MSG_PEEK);
  else
    rv = SSL_peek(ssl, buf, 10);
  TESTPRINT("%s rv:%d\n", __FUNCTION__, rv);
  return rv;
}

static int ssl_read(SSL *ssl, char *buf, int len) {
  int ret;

  ERR_clear_error();
  ret = SSL_read(ssl, buf, len);
  /* WANT_READ means the receive timeout hit: report it like a plain socket would */
  if (ret < 0 && SSL_get_error(ssl, ret) == SSL_ERROR_WANT_READ)
    errno = EAGAIN;
  return ret;
}

static int read_socket(int fd, char **msg, SSL *ssl)
{
  char *tmp = realloc(*msg, CHAR_BUF_SIZE + 1);
  if (!tmp) {
    log_msg(LGG_ERR, "Out of memory. Cannot malloc receiver buffer.");
    return -1;
  }
  *msg = tmp;

  int i, rv, msg_len = 0;
  char *bufptr = *msg;
  for (i=1; i<=MAX_CHAR_BUF_LOTS;) { /* 128K max with CHAR_BUF_SIZE == 4K */
    if (!ssl)
      rv = recv(fd, bufptr, CHAR_BUF_SIZE, 0);
    else
      rv = ssl_read(ssl, bufptr, CHAR_BUF_SIZE);
    if (rv <= 0) {
      if (msg_len == 0)
        return rv;          /* errno tells why */
      break;                /* process what we have */
    }
    msg_len += rv;
    if (rv < CHAR_BUF_SIZE)
      break;
    ++i;
    if (i > MAX_CHAR_BUF_LOTS)
      break;
    if (!(tmp = realloc(*msg, CHAR_BUF_SIZE * i + 1))) {
        log_msg(LGG_ERR, "Out of memory. Cannot realloc receiver buffer. Size: %d", CHAR_BUF_SIZE * i);
        break;              /* start processing with whatever we received already */
    }
    *msg = tmp;
    log_msg(LGG_DEBUG, "Realloc receiver buffer. Size: %d", CHAR_BUF_SIZE * i);
    bufptr = *msg + CHAR_BUF_SIZE * (i - 1);
  }
  TESTPRINT("%s: fd:%d msg_len:%d ssl:%p\n", __FUNCTION__, fd, msg_len, (void *)ssl);
  return msg_len;
}

static int write_socket(int fd, const char *msg, int msg_len, SSL *ssl)
{
  if (ssl) {
    ERR_clear_error();
    return SSL_write(ssl, msg, msg_len);
  }
  /* a blocking call, so zero should not be returned */
  return send(fd, msg, msg_len, 0);
}

static int write_pipe(int fd, response_struct *pipedata) {
  // note that the parent must not perform a blocking pipe read without checking
  // for available data, or else it may deadlock when we don't write anything
  int rv = write(fd, pipedata, sizeof(*pipedata));
  if (rv < 0) {
    log_msg(LGG_ERR, "write() to pipe reported error: %m");
  } else if (rv == 0) {
    log_msg(LGG_ERR, "write() to pipe reported no data written and no error");
  } else if (rv != sizeof(*pipedata)) {
    log_msg(LGG_ERR, "write() to pipe reported writing only %d bytes of expected %u",
        rv, (unsigned int)sizeof(*pipedata));
  }
  return rv;
}

void get_client_ip(int socket_fd, char *ip, int ip_len, char *port, int port_len)
{
  struct sockaddr_storage sin_addr;
  socklen_t sin_addr_len = sizeof(sin_addr);

  if (ip == NULL || ip_len <= 0)
    return;
  ip[0] = '\0';
  if (port && port_len > 0)
    port[0] = '\0';
  if (socket_fd < 0)
    return;

  if (!getpeername(socket_fd, (struct sockaddr*)&sin_addr, &sin_addr_len) &&
      getnameinfo((struct sockaddr *)&sin_addr, sin_addr_len,
               ip, ip_len, port, port_len, NI_NUMERICHOST | NI_NUMERICSERV ) != 0) {
    ip[0] = '\0';
    log_msg(LGG_ERR, "getnameinfo failed to get client_ip");
  }
}

/* TLS handshake, done in the connection's own thread so that a slow or silent client can never
   hold up the accept loop. Returns 0 when the connection is ready for requests. On failure the
   outcome is reported to the main thread for the statistics and -1 is returned. */
static int tls_handshake(conn_tlstor_struct *c, response_struct *pd, const char *client_ip)
{
  tlsext_cb_arg_struct *t = c->tlsext_cb_arg;
  struct timeval tv = { PIXEL_HANDSHAKE_SLICE, 0 };
  struct timespec t0 = {0, 0};
  int tries = PIXEL_HANDSHAKE_TRIES, sslerr = SSL_ERROR_NONE, ret;
  unsigned long reason = 0;

  t->status = SSL_UNKNOWN;
  t->servername[0] = '\0';
  c->ssl = tls_session_new(c->new_fd, t);
  if (c->ssl == NULL) {
    t->status = SSL_ERR;
    goto failed;
  }
  /* a client that goes silent costs a thread for at most PIXEL_HANDSHAKE_TRIES seconds */
  setsockopt(c->new_fd, SOL_SOCKET, SO_RCVTIMEO, (char*)&tv, sizeof tv);
  setsockopt(c->new_fd, SOL_SOCKET, SO_SNDTIMEO, (char*)&tv, sizeof tv);
  get_time(&t0);

  for (;;) {
    errno = 0;
    ERR_clear_error();
    ret = SSL_accept(c->ssl);
    if (ret == 1) {
      pd->run_time += elapsed_time_msec(t0);
      return 0;
    }
    sslerr = SSL_get_error(c->ssl, ret);
    if (sslerr == SSL_ERROR_WANT_READ && --tries > 0)
      continue;
    break;
  }
  reason = ERR_peek_last_error();

  switch (sslerr) {
    case SSL_ERROR_WANT_READ:
      log_msg(LGG_NOTICE, "handshake failed: reached max retries. client %s server %s", client_ip, t->servername);
      break;
    case SSL_ERROR_SSL:
      switch (ERR_GET_REASON(reason)) {
        case SSL_R_SSLV3_ALERT_BAD_CERTIFICATE:
          pd->hs = HS_BADCERT;
          log_msg(LGG_NOTICE, "handshake failed: bad cert. client %s server %s", client_ip, t->servername);
          break;
        case SSL_R_TLSV1_ALERT_UNKNOWN_CA:
          pd->hs = HS_UNKNOWNCA;
          log_msg(LGG_NOTICE, "handshake failed: unknown CA. client %s server %s", client_ip, t->servername);
          break;
        case SSL_R_SSLV3_ALERT_CERTIFICATE_UNKNOWN:
          pd->hs = HS_UNKNOWNCERT;
          log_msg(LGG_NOTICE, "handshake failed: unknown cert. client %s server %s", client_ip, t->servername);
          break;
        case SSL_R_UNSUPPORTED_PROTOCOL:
        case SSL_R_NO_PROTOCOLS_AVAILABLE:
        case SSL_R_VERSION_TOO_LOW:
          pd->hs = HS_OLDTLS;
          log_msg(LGG_NOTICE, "handshake refused: client %s only speaks TLS older than 1.2", client_ip);
          break;
        case SSL_R_CALLBACK_FAILED:
          break;            /* the certificate lookup already logged why */
        default:
          log_msg(LGG_NOTICE, "handshake failed: client %s server %s. Lib(%d) Reason(%d)",
              client_ip, t->servername, ERR_GET_LIB(reason), ERR_GET_REASON(reason));
      }
      break;
    case SSL_ERROR_SYSCALL:
      if (t->status == SSL_MISS)
        break;
      if (errno == 0 || errno == ECONNRESET) {
        char m[2];
        if (recv(c->new_fd, m, 2, MSG_PEEK | MSG_DONTWAIT) == 0) {
          pd->hs = HS_SHUTDOWN;
          log_msg(LGG_NOTICE, "handshake failed: shutdown after ServerHello. client %s server %s", client_ip, t->servername);
          break;
        }
      }
      log_msg(LGG_NOTICE, "handshake failed: socket I/O error. client %s server %s. errno: %d",
          client_ip, t->servername, errno);
      break;
    default:
      ;
  }

failed:
  if (t0.tv_sec || t0.tv_nsec)
    pd->run_time += elapsed_time_msec(t0);
  snprintf(pd->host, sizeof pd->host, "%s", t->servername);
  pd->status = FAIL_TLS;
  pd->ssl = t->status;
  pd->rx_total = 0;
  return -1;
}

/* the CA certificate as a complete HTTP response; returns its size or -1 */
static int build_ca_response(const char *pem_dir, char **out)
{
  char fname[PIXELSERV_MAX_PATH], hdr[192];
  FILE *fp;
  long sz;
  int hl;
  char *p;

  if (snprintf(fname, sizeof fname, "%s/ca.crt", pem_dir) >= (int)sizeof fname || !(fp = fopen(fname, "r")))
    return -1;
  if (fseek(fp, 0L, SEEK_END) != 0 || (sz = ftell(fp)) <= 0 || sz > 65536 || fseek(fp, 0L, SEEK_SET) != 0) {
    fclose(fp);
    return -1;
  }
  hl = snprintf(hdr, sizeof hdr, "%s%ld%s", httpcacert, sz, httpcacert2);
  if (!(p = malloc(hl + sz))) {
    fclose(fp);
    return -1;
  }
  memcpy(p, hdr, hl);
  if (fread(p + hl, 1, sz, fp) != (size_t)sz) {
    free(p);
    fclose(fp);
    return -1;
  }
  fclose(fp);
  *out = p;
  return hl + (int)sz;
}

/* A redirect target must be a plain URL: reject anything that could break out of the header */
static int url_is_safe(const char *url)
{
  for (; *url; url++)
    if ((unsigned char)*url <= 0x20 || (unsigned char)*url >= 0x7f)
      return 0;
  return 1;
}

void* conn_handler( void *ptr )
{
  int argc = GLOBAL(g, argc);
  char **argv = GLOBAL(g, argv);
  const int new_fd = CONN_TLSTOR(ptr, new_fd);
  const int pipefd = GLOBAL(g, pipefd);
  const char* const stats_url = GLOBAL(g, stats_url);
  const char* const stats_text_url = GLOBAL(g, stats_text_url);
  const int do_204 = GLOBAL(g, do_204);
  const int do_redirect = GLOBAL(g, do_redirect);
  // NOTES:
  // - from here on, all exit points should be counted or at least logged
  // - exit() should not be called from the child process
  response_struct pipedata = {0};
  struct timeval timeout = {GLOBAL(g, select_timeout), 0};
  struct timespec start_time = {0, 0};
  int rv = 0;
  char *buf = NULL;
  char* aspbuf = NULL;
  const char* response;
  const char* cors_tmpl;     /* reply template with a %s for CORS headers, when response is one */
  int rsize;
  char* version_string = NULL;
  char* stat_string = NULL;
  int num_req = 0; // number of requests processed by this thread
  char *req_url = NULL;
  size_t req_len = 0;
  #define HOST_LEN_MAX 255
  char host[HOST_LEN_MAX + 1] = {'\0'};
  char *post_buf = NULL;
  size_t post_buf_len = 0;
  unsigned int total_bytes = 0; /* number of bytes received by this thread */
  #define CORS_ORIGIN_LEN_MAX 256
  char cors_origin[CORS_ORIGIN_LEN_MAX] = {'\0'};
  int have_origin = 0;
  char client_ip[INET6_ADDRSTRLEN]= {'\0'}; //yipst
  unsigned char peer[16];
  const char *method = NULL;

  // the socket is connected, but we need to perform a check for incoming data
  // since we're using blocking checks, we first want to set a timeout
  if (setsockopt(new_fd, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(struct timeval)) < 0)
    log_msg(LGG_DEBUG, "setsockopt(timeout) reported error: %m");

  pipedata.run_time = CONN_TLSTOR(ptr, init_time);
  get_client_ip(new_fd, client_ip, sizeof client_ip, NULL, 0);
  client_addr_from_fd(new_fd, pipedata.client);
  memcpy(peer, pipedata.client, sizeof peer);   /* for the per-client connection count */

  if (CONN_TLSTOR(ptr, ssl_port)) {
    if (tls_handshake(ptr, &pipedata, client_ip) != 0) {
      write_pipe(pipefd, &pipedata);
      num_req = -1;      /* not a service thread in the statistics */
      goto done;
    }
    timeout.tv_sec = GLOBAL(g, select_timeout);
    setsockopt(new_fd, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(struct timeval));
    {   /* the handshake set a 1 s send limit: give a slow client the normal time for the reply */
      struct timeval stv = { GLOBAL(g, http_keepalive), 0 };
      setsockopt(new_fd, SOL_SOCKET, SO_SNDTIMEO, (char*)&stv, sizeof stv);
    }
  }
  pipedata.ssl_ver = (CONN_TLSTOR(ptr, ssl)) ? SSL_version(CONN_TLSTOR(ptr, ssl)) : 0;
  memset(&pipedata.hs, 0, sizeof pipedata.hs);

  /* main event loop */
  while(1) {

    /* wait for requests */
    {
      struct pollfd pfd = { new_fd, POLLIN, POLLIN };
      int selrv = poll(&pfd, 1, 1000 * GLOBAL(g, http_keepalive));
      TESTPRINT("socket:%d selrv:%d errno:%d\n", new_fd, selrv, errno);

      /* selrv -1: error; selrv 0: no data before timed out;
         selrv > 0 and peek_socket <= 0: client disconnects */

      int peekrv = peek_socket(new_fd, CONN_TLSTOR(ptr, ssl));
      if (total_bytes == 0 && peekrv <= 0) {

        /* no data in the whole session. counted as one 'cls'
           run_time is ignorable */
        if (CONN_TLSTOR(ptr, ssl))
          pipedata.ssl = SSL_HIT_CLS;
        pipedata.status = FAIL_CLOSED;
        pipedata.rx_total = 0;
        write_pipe(pipefd, &pipedata);
        num_req++;
        break; /* done with this thread */
      }
      if (selrv <= 0 || peekrv <=0 )
        break; /* done with this thread */
    }

    get_time(&start_time);

    int log_verbose = log_get_verb();
    response = cors_tmpl = httpnulltext;
    rsize = 0;
    post_buf_len = 0;
    have_origin = 0;
    method = NULL;
    pipedata.status = FAIL_GENERAL;

    errno = 0;
    rv = read_socket(new_fd, &buf, CONN_TLSTOR(ptr, ssl));
    if (rv <= 0) {
      if (errno == ECONNRESET || rv == 0) {
        log_msg(LGG_DEBUG, "recv() ECONNRESET: %m");
        pipedata.status = FAIL_CLOSED;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        log_msg(LGG_DEBUG, "recv() EAGAIN: %m");
        pipedata.status = FAIL_TIMEOUT;
      } else {
        log_msg(LGG_DEBUG, "recv() error: %m");
        pipedata.status = FAIL_GENERAL;
      }
    } else {                    // got some data
      pipedata.ssl = CONN_TLSTOR(ptr, ssl) ? SSL_HIT : SSL_NOT_TLS;

      buf[rv] = '\0';
      TESTPRINT("\nreceived %d bytes\n'%s'\n", rv, buf);
      pipedata.rx_total = rv;
      total_bytes += rv;

      /* Split the request into request line, header block and body without strtok(), which keeps
         global state and is not safe with several connection threads. */
      char *body = strstr_first(buf, "\r\n\r\n");
      int body_len = 0;                                 /* body bytes that arrived with the request */
      if (body) {
        body += 4;
        body_len = (int)(buf + rv - body);
      }
      char *line = buf + strspn(buf, "\r\n");
      char *eol = line + strcspn(line, "\r\n");
      char *hdr_start = eol + strspn(eol, "\r\n");
      const char *hdr_end = body ? body - 4 : buf + rv;
      if (hdr_start > hdr_end)
        hdr_start = (char *)hdr_end;
      size_t line_len = eol - line;
      *eol = '\0';

      if (log_verbose >= LGG_INFO) {
        if (line_len > req_len || !req_url) {
          char *tmp_url = realloc(req_url, line_len + 1);
          if (!tmp_url) { free(req_url); req_url = NULL; req_len = 0; }
          else { req_url = tmp_url; req_len = line_len; }
        }
        if (req_url) memcpy(req_url, line, line_len + 1);
        get_header(hdr_start, hdr_end, "Host", host, sizeof host);
        TESTPRINT("socket:%d host:%s\n", new_fd, host);
      }

      /* CORS */
      if (get_header(hdr_start, hdr_end, "Origin", cors_origin, sizeof cors_origin)) {
        have_origin = 1;
        if (!strcmp(cors_origin, "null")) { /* some web developers are just ... */
          cors_origin[0] = '*';
          cors_origin[1] = '\0';
        }
      }

      char *path = NULL, *sp;
      line += strspn(line, " ");
      if (*line) {
        method = line;
        if ((sp = strchr(line, ' '))) {
          *sp = '\0';
          path = sp + 1 + strspn(sp + 1, " ");
          if (*path == '\0')
            path = NULL;
          else if ((sp = strchr(path, ' ')))
            *sp = '\0';
        }
      }

      if (method == NULL) {
        log_msg(LGG_DEBUG, "client did not specify method");
      } else {
        TESTPRINT("method: '%s'\n", method);
        if (!strcmp(method, "OPTIONS")) {
          pipedata.status = SEND_OPTIONS;
          response = httpoptions;
          rsize = sizeof httpoptions - 1;
        } else if (!strcmp(method, "POST")) {
          char lenbuf[32];
          long length = 0;
          size_t recv_len = 0, cap = 0;
          int wait_cnt = MAX_HTTP_POST_RETRY;

          if (get_header(hdr_start, hdr_end, "Content-Length", lenbuf, sizeof lenbuf)) {
            length = strtol(lenbuf, NULL, 10);
            if (length < 0)
              length = 0;
          }

          if (length > 0) {
            long got = body_len > 0 ? body_len : 0;     /* extra bytes beyond Content-Length are ignored */
            if (got > length)
              got = length;
            long remaining = length - got;

            if (log_verbose >= LGG_INFO) {
              /* keep the start of the body for the log */
              char *tmp;
              log_msg(LGG_DEBUG, "POST socket: %d Content-Length: %ld", new_fd, length);
              cap = length < MAX_HTTP_POST_LEN ? (size_t)length : MAX_HTTP_POST_LEN;
              tmp = realloc(post_buf, cap + 1);
              if (!tmp) {
                log_msg(LGG_ERR, "Out of memory. Cannot malloc receiver buffer.");
                cap = 0;
              } else {
                post_buf = tmp;
                recv_len = (size_t)got < cap ? (size_t)got : cap;
                if (recv_len)
                  memcpy(post_buf, body, recv_len);
              }
            }
            pipedata.run_time += elapsed_time_msec(start_time);

            /* read the rest of the body; what does not fit in post_buf is discarded */
            while (remaining > 0 && wait_cnt > 0) {
              char drain[CHAR_BUF_SIZE];
              int want = remaining < (long)sizeof drain ? (int)remaining : (int)sizeof drain;
              get_time(&start_time);

              if (CONN_TLSTOR(ptr, ssl))
                rv = ssl_read(CONN_TLSTOR(ptr, ssl), drain, want);
              else
                rv = recv(new_fd, drain, want, 0);

              log_msg(LGG_DEBUG, "POST socket:%d recv length:%d; errno:%d", new_fd, rv, errno);
              if (rv > 0) {
                pipedata.rx_total += rv;
                remaining -= rv;
                if (recv_len < cap) {
                  size_t n = (size_t)rv < cap - recv_len ? (size_t)rv : cap - recv_len;
                  memcpy(post_buf + recv_len, drain, n);
                  recv_len += n;
                }
                pipedata.run_time += elapsed_time_msec(start_time);
                wait_cnt = MAX_HTTP_POST_RETRY; /* reset timeout */
              } else
                --wait_cnt;
            }
            if (post_buf && cap)
              post_buf[recv_len] = '\0';
            else
              recv_len = 0;
            get_time(&start_time);
          }

          post_buf_len = recv_len;
          pipedata.status = SEND_POST;
          /* default httpnulltext response */
        } else if (!strcmp(method, "GET")) {
          // send default from here, no matter what happens
          pipedata.status = DEFAULT_REPLY;
          if (path == NULL) {
            pipedata.status = SEND_NO_URL;
            log_msg(LGG_DEBUG, "client did not specify URL for GET request");
          } else if (!strncmp(path, "/favicon.ico", 12)) {
            pipedata.status = SEND_ICO;
            response = favicon_ico;
            rsize = sizeof favicon_ico - 1;
          } else if (!strncmp(path, "/log=", 5) && CONN_TLSTOR(ptr, allow_admin)) {
            /* /log=N&k=KEY: the key is the one on the statistics page, so another web page or
               device cannot switch on logging of every request */
            char *end;
            long v = strtol(path + 5, &end, 10);
            if (end == path + 5 || v > LGG_DEBUG || v < 0 || strncmp(end, "&k=", 3) || !stats_token_ok(end + 3))
              pipedata.status = SEND_BAD;
            else {
              pipedata.status = ACTION_LOG_VERB;
              pipedata.verb = (int)v;
              rsize = asprintf(&aspbuf,
                               "HTTP/1.1 303 See Other\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n",
                               stats_url);
              response = aspbuf;
            }
          } else if (!strncmp(path, "/ca.crt", 7) && (path[7] == '\0' || path[7] == '?')) {
            response = httpfilenotfound;
            rsize = sizeof httpfilenotfound - 1;
            pipedata.status = SEND_BAD_PATH;

            if ((rv = build_ca_response(GLOBAL(g, pem_dir), &aspbuf)) > 0) {
              response = aspbuf;
              rsize = rv;
              pipedata.status = SEND_TXT;
            }
          } else if (CONN_TLSTOR(ptr, allow_admin) && clients_ignore_request(path, stats_url)) {
            pipedata.status = SEND_STATS;
            rsize = asprintf(&aspbuf,
                             "HTTP/1.1 303 See Other\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n",
                             stats_url);
            response = aspbuf;
          } else if (CONN_TLSTOR(ptr, allow_admin) && domains_request(path, stats_url)) {
            pipedata.status = SEND_STATS;
            rsize = asprintf(&aspbuf,
                             "HTTP/1.1 303 See Other\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n",
                             stats_url);
            response = aspbuf;
          } else if (CONN_TLSTOR(ptr, allow_admin) && stats_reset_requested(path, stats_url)) {
            pipedata.status = SEND_STATS;
            {   /* the main thread owns the counters: ask it to reset them */
              response_struct reset_msg = {0};
              reset_msg.status = ACTION_RESET;
              write_pipe(pipefd, &reset_msg);
            }
            /* redirect back so that reloading the page does not reset again */
            rsize = asprintf(&aspbuf,
                             "HTTP/1.1 303 See Other\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n",
                             stats_url);
            response = aspbuf;
          } else if (!strcmp(path, stats_url) && CONN_TLSTOR(ptr, allow_admin)) {
            pipedata.status = SEND_STATS;
            version_string = get_version(argc, argv);
            stat_string = get_stats_html(version_string, stats_text_url);
            {   /* out of memory: a fixed text, no second allocation */
              const char *page = stat_string ? stat_string : "statistics unavailable";
              rsize = asprintf(&aspbuf,
                               "%s%u%s%s",
                               httpstats1,
                               (unsigned int)strlen(page),
                               httpstats2,
                               page);
            }
            free(version_string);
            free(stat_string);
            response = aspbuf;
          } else if (!strcmp(path, stats_text_url) && CONN_TLSTOR(ptr, allow_admin)) {
            pipedata.status = SEND_STATSTEXT;
            version_string = get_version(argc, argv);
            stat_string = get_stats();
            rsize = asprintf(&aspbuf,
                             "%s%u%s%s\n%s%s",
                             txtstats1,
                             (unsigned int)(strlen(version_string) + 1 + strlen(stat_string) + 2),
                             txtstats2,
                             version_string,
                             stat_string,
                             txtstats3);
            free(version_string);
            free(stat_string);
            response = aspbuf;
          } else if ((!strcmp(path, "/metrics") || !strcmp(path, "/clients.txt") || !strcmp(path, "/domains.txt")) && CONN_TLSTOR(ptr, allow_admin)) {
            pipedata.status = SEND_STATSTEXT;
            stat_string = !strcmp(path, "/metrics") ? get_metrics() : !strcmp(path, "/domains.txt") ? domains_text() : clients_text();
            {
              const char *text = stat_string ? stat_string : "";
              rsize = asprintf(&aspbuf, "%s%u\r\nConnection: keep-alive\r\n\r\n%s",
                               metrics1, (unsigned int)strlen(text), text);
            }
            free(stat_string);
            response = aspbuf;
          } else if (do_204 && (!strcasecmp(path, "/generate_204") || !strcasecmp(path, "/gen_204"))) {
            pipedata.status = SEND_204;
            response = http204;
            rsize = sizeof http204 - 1;
          } else if (!strncasecmp(path, "/pagead/imgad?", 14) ||
                     !strncasecmp(path, "/pagead/conversion/", 19 ) ||
                     !strncasecmp(path, "/pcs/view?xai=AKAOj", 19 ) ||
                     !strncasecmp(path, "/daca_images/simgad/", 20)) {
            pipedata.status = SEND_GIF;
            response = httpnullpixel;
            rsize = sizeof httpnullpixel - 1;
          } else {
            size_t ci;
            const char *check_type = NULL, *check_body = NULL;
            char *url = NULL;

            if (do_204)
              for (ci = 0; ci < sizeof connectivity_checks / sizeof connectivity_checks[0]; ci++)
                if (!strcasecmp(path, connectivity_checks[ci].path)) {
                  check_type = connectivity_checks[ci].type;
                  check_body = connectivity_checks[ci].body;
                  break;
                }
            if (check_body) {
              pipedata.status = SEND_204;
              rsize = asprintf(&aspbuf,
                               "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\nConnection: keep-alive\r\n\r\n%s",
                               check_type, (unsigned int)strlen(check_body), check_body);
              response = aspbuf;
              goto response_chosen;
            }

            // pick out encoded urls (usually advert redirects)
            if (do_redirect && strcasestr(path, "=http")) {
              char *decoded = malloc(strlen(path)+1);
              if (decoded) {
                urldecode(decoded, path);

                // double decode
                urldecode(path, decoded);
                free(decoded);
                url = strstr_last(path, "http://");
                if (url == NULL) {
                  url = strstr_last(path, "https://");
                }
              }
              // WORKAROUND: google analytics block - request bomb on pages with conversion callbacks (see in chrome)
              if (url) {
                char referer[512];
                if (get_header(hdr_start, hdr_end, "Referer", referer, sizeof referer) && strstr(referer, url)) {
                  url = NULL;
                  TESTPRINT("Not redirecting likely callback URL: %s\n", referer);
                }
              }
              /* the decoded text came from the client: never put line breaks or blanks into a header */
              if (url && !url_is_safe(url))
                url = NULL;
            }
            if (do_redirect && url) {
              if (!have_origin) {
                rsize = asprintf(&aspbuf, httpredirect, url, "");
              } else {
                char *tmpcors = NULL;
                int ret = asprintf(&tmpcors, httpcors_headers, cors_origin);
                if (ret > 0) rsize = asprintf(&aspbuf, httpredirect, url, tmpcors);
                free(tmpcors);
              }
              pipedata.status = SEND_REDIRECT;
              response = aspbuf;
            } else {
              /* the file name is what comes before the first of "?#;=" (leading ones are skipped) */
              char *path_tok = path + strspn(path, "?#;=");
              path_tok[strcspn(path_tok, "?#;=")] = '\0';
              char *file = *path_tok ? strrchr(path_tok, '/') : NULL;
              if (file == NULL) {
                pipedata.status = SEND_BAD_PATH;
                log_msg(LGG_DEBUG, "URL contains invalid file path %s", path);
              } else {
                TESTPRINT("file: '%s'\n", file);
                char *ext = strrchr(file, '.');
                if (ext == NULL) {
                  pipedata.status = SEND_NO_EXT;
                  log_msg(LGG_DEBUG, "no file extension %s from path %s", file, path);
                } else {
                  TESTPRINT("ext: '%s'\n", ext);
                  if (!strcasecmp(ext, ".gif")) {
                    pipedata.status = SEND_GIF;
                    response = httpnullpixel;
                    rsize = sizeof httpnullpixel - 1;
                  } else if (!strcasecmp(ext, ".png")) {
                    pipedata.status = SEND_PNG;
                    response = httpnull_png;
                    rsize = sizeof httpnull_png - 1;
                  } else if (!strncasecmp(ext, ".jp", 3)) {
                    pipedata.status = SEND_JPG;
                    response = httpnull_jpg;
                    rsize = sizeof httpnull_jpg - 1;
                  } else if (!strcasecmp(ext, ".swf")) {
                    pipedata.status = SEND_SWF;
                    response = httpnull_swf;
                    rsize = sizeof httpnull_swf - 1;
                  } else if (!strcasecmp(ext, ".ico")) {
                    pipedata.status = SEND_ICO;
                    response = httpnull_ico;
                    rsize = sizeof httpnull_ico - 1;
                  } else if (!strcasecmp(ext, ".webp")) {
                    pipedata.status = SEND_OTHER;
                    response = httpnull_webp;
                    rsize = sizeof httpnull_webp - 1;
                  } else if (!strcasecmp(ext, ".svg")) {
                    pipedata.status = SEND_OTHER;
                    response = httpnull_svg;
                    rsize = sizeof httpnull_svg - 1;
                  } else if (!strcasecmp(ext, ".css")) {
                    pipedata.status = SEND_OTHER;
                    response = cors_tmpl = httpnull_css;
                  } else if (!strcasecmp(ext, ".json")) {
                    pipedata.status = SEND_OTHER;
                    response = cors_tmpl = httpnull_json;
                  } else if (!strcasecmp(ext, ".js") || !strcasecmp(ext, ".mjs")) {
                    pipedata.status = SEND_TXT;
                    response = cors_tmpl = httpnull_js;
                  } else if (!strncasecmp(ext, ".js", 3)) {  // .jsx, .jsp ...
                    pipedata.status = SEND_TXT;
                    response = httpnulltext;
                    rsize = sizeof httpnulltext - 1;
                  } else {
                    pipedata.status = SEND_UNK_EXT;
                    log_msg(LGG_DEBUG, "unrecognized file extension %s from path %s", ext, path);
                  }
                }
              }
            }
          } // end of GET
        } else {
          if (!strcmp(method, "HEAD")) {
            pipedata.status = SEND_HEAD;
            response = httphead;
            rsize = sizeof httphead - 1;
          } else {
            // something else, possibly even non-HTTP
            log_msg(LGG_DEBUG, "Sending HTTP 501 response for unknown HTTP method: %s", method);
            pipedata.status = SEND_BAD;
            response = http501;
            rsize = sizeof http501 - 1;
          }
        }
      }
response_chosen:
      TESTPRINT("%s: req type %d\n", __FUNCTION__, pipedata.status);

      /* cors */
      if (response == cors_tmpl) {
        if (!have_origin) {
          rsize = asprintf(&aspbuf, cors_tmpl, "");
        } else {
          char *tmpcors = NULL;
          int ret = asprintf(&tmpcors, httpcors_headers, cors_origin);
          if (ret > 0) rsize = asprintf(&aspbuf, cors_tmpl, tmpcors);
          free(tmpcors);
        }
        response = aspbuf;
      }
      if (response == aspbuf && (aspbuf == NULL || rsize <= 0)) {
        /* out of memory while building the reply */
        pipedata.status = FAIL_GENERAL;
      }
    }

    // done processing socket connection; now handle selected result action
    if (pipedata.status == FAIL_GENERAL) {
      log_msg(LGG_DEBUG, "Client request processing completed with FAIL_GENERAL status");
    } else if (pipedata.status != FAIL_TIMEOUT && pipedata.status != FAIL_CLOSED) {

      // only attempt to send response if we've chosen a valid response type
      errno = 0;
      rv = write_socket(new_fd, response, rsize, CONN_TLSTOR(ptr, ssl));
      if (rv <= 0 && rsize > 0) {
        int gone = errno == ECONNRESET || errno == EPIPE;
        if (CONN_TLSTOR(ptr, ssl)) {
          /* TLS: the peer closed (close_notify or a plain EOF) while the reply was written */
          int se = SSL_get_error(CONN_TLSTOR(ptr, ssl), rv);
          gone = gone || se == SSL_ERROR_ZERO_RETURN || (se == SSL_ERROR_SYSCALL && (errno == 0 || errno == ECONNRESET || errno == EPIPE));
        }
        if (gone) {
          if (CONN_TLSTOR(ptr, ssl))
            snprintf(host, sizeof host, "%s", CONN_TLSTOR(ptr, tlsext_cb_arg)->servername);
          log_msg(LGG_INFO, "client left before the reply: %s method: %s server: %s", client_ip, method ? method : "-", host);
          pipedata.status = FAIL_REPLY;
        } else {
          log_msg(LGG_ERR, "attempt to send response for status=%d resulted in send() error: %m", pipedata.status);
          pipedata.status = FAIL_GENERAL;
        }
      } else if (rv != rsize) {
        log_msg(LGG_ERR, "send() reported only %d of %d bytes sent; status=%d", rv, rsize, pipedata.status);
      }

      if (log_verbose >= LGG_INFO) {
        log_xcs(LGG_INFO, client_ip, host, pipedata.ssl_ver, req_url, post_buf, post_buf_len);
      }
    }
    free(aspbuf);
    aspbuf = NULL;

    /*** NOTE: pipedata.status should not be altered after this point ***/

    // store time delta in milliseconds
    pipedata.run_time += elapsed_time_msec(start_time);
    if (CONN_TLSTOR(ptr, ssl))
      snprintf(pipedata.host, sizeof pipedata.host, "%s", CONN_TLSTOR(ptr, tlsext_cb_arg)->servername);
    else
      pipedata.host[0] = '\0';
    write_pipe(pipefd, &pipedata);
    num_req++;

    TESTPRINT("run_time %.2f\n", pipedata.run_time);
    pipedata.run_time = 0.0;
    host[0] = '\0';

    if (pipedata.status == FAIL_CLOSED)
      break; /* goto done_with_this_thread */

  } /* end of main event loop */

  /* done with the thread and let's finish with some house keeping */
  log_msg(LGG_DEBUG, "Exit recv loop socket:%d rv:%d errno:%d num_req:%d\n", new_fd, rv, errno, num_req);

done:
  // signal the socket connection that we're done read-write
  if(CONN_TLSTOR(ptr, ssl)){
    SSL_set_shutdown(CONN_TLSTOR(ptr, ssl), SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
    SSL_free(CONN_TLSTOR(ptr, ssl));
  }

  if (shutdown(new_fd, SHUT_RDWR) < 0)
    log_msg(LGG_DEBUG, "%s shutdown error: %m", __FUNCTION__);
  if (close(new_fd) < 0)
    log_msg(LGG_DEBUG, "%s close error: %m", __FUNCTION__);

  // decrement number of service threads/processes by one before we exit
  // don't check for write errors
  memset(&pipedata, 0, sizeof(pipedata));
  pipedata.status = ACTION_DEC_KCC;
  pipedata.krq = num_req;
  memcpy(pipedata.client, peer, sizeof pipedata.client);
  rv = write(pipefd, &pipedata, sizeof(pipedata));
  (void)rv;

  free(req_url);
  free(post_buf);
  free(aspbuf);
  free(buf);
  conn_stor_relinq(ptr);
  return NULL;
}
