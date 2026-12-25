dnl The version below is the only place it is written: the program, the man page and the
dnl packages take it from here.
AC_INIT([pixelserv-tls], [2.6.9], [])
AM_INIT_AUTOMAKE([-Wall -Werror foreign])
AC_CANONICAL_HOST
AC_PROG_CC
AC_USE_SYSTEM_EXTENSIONS
AC_CONFIG_HEADERS([config.h])

AC_CHECK_LIB([dl], [dlopen], [], [])
AC_CHECK_LIB([rt], [clock_gettime], [], [])
AC_CHECK_LIB([pthread], [main], [],
	AC_MSG_ERROR([libpthread not found]))
AC_CHECK_LIB([crypto], [EVP_EncryptInit], [],
	AC_MSG_FAILURE([can't find openssl crypto lib]))
AC_CHECK_LIB([ssl], [SSL_CTX_new], [],
	AC_MSG_FAILURE([can't find openssl ssl lib]))

AC_MSG_CHECKING([for OpenSSL 1.1.1 or newer])
AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <openssl/opensslv.h>
#if OPENSSL_VERSION_NUMBER < 0x10101000L || defined(LIBRESSL_VERSION_NUMBER)
# error "OpenSSL 1.1.1 or newer is required"
#endif
]], [[]])],
	[AC_MSG_RESULT([yes])],
	[AC_MSG_RESULT([no])
	 AC_MSG_ERROR([OpenSSL 1.1.1 or newer is required (3.x recommended; LibreSSL is not supported)])])

AC_ARG_ENABLE([static], AS_HELP_STRING([--enable-static], [Build static binary]))
AS_IF([test "x$enable_static" = "xyes"], [
    EXTRA_LDFLAGS="-static"
])

dnl Hardening flags, used only when the compiler and linker accept them
AC_DEFUN([PX_TRY_CFLAG], [
    AC_MSG_CHECKING([whether the compiler accepts $1])
    px_save_CFLAGS="$CFLAGS"
    CFLAGS="$CFLAGS $1 -Werror"
    AC_COMPILE_IFELSE([AC_LANG_PROGRAM([], [])],
        [AC_MSG_RESULT([yes]); HARDEN_CFLAGS="$HARDEN_CFLAGS $1"],
        [AC_MSG_RESULT([no])])
    CFLAGS="$px_save_CFLAGS"
])
AC_DEFUN([PX_TRY_LDFLAG], [
    AC_MSG_CHECKING([whether the linker accepts $1])
    px_save_LDFLAGS="$LDFLAGS"
    LDFLAGS="$LDFLAGS $1"
    AC_LINK_IFELSE([AC_LANG_PROGRAM([], [])],
        [AC_MSG_RESULT([yes]); HARDEN_LDFLAGS="$HARDEN_LDFLAGS $1"],
        [AC_MSG_RESULT([no])])
    LDFLAGS="$px_save_LDFLAGS"
])
HARDEN_CFLAGS=""
HARDEN_LDFLAGS=""
dnl -U first: Debian and others define _FORTIFY_SOURCE themselves
PX_TRY_CFLAG([-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2])
PX_TRY_CFLAG([-fstack-protector-strong])
PX_TRY_CFLAG([-Wextra])
AS_IF([test "x$enable_static" != "xyes"], [
    PX_TRY_CFLAG([-fPIE])
    PX_TRY_LDFLAG([-pie])
])
PX_TRY_LDFLAG([-Wl,-z,relro,-z,now])
PX_TRY_LDFLAG([-Wl,-z,noexecstack])

case "${host_os}" in
    darwin*)
        EXTRA_LDFLAGS+=" -Wl,-dead_strip"
        ;;
    linux* | *)
        EXTRA_LDFLAGS+=" -Wl,--gc-sections -s"
        ;;
esac

AC_SUBST([EXTRA_LDFLAGS])
AC_SUBST([HARDEN_CFLAGS])
AC_SUBST([HARDEN_LDFLAGS])

AC_CONFIG_FILES([
 Makefile
])
AC_OUTPUT
