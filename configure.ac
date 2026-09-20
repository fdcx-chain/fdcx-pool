AC_INIT([fdcxpool],[1.2.0],[webmaster@feardc.net])

dnl Must come before anything that expands AC_PROG_CC/AC_PROG_CXX, which is as
dnl early as AC_USE_SYSTEM_EXTENSIONS below. Autoconf fills in a bare "-g -O2"
dnl the moment it detects a compiler, and a later "test -z" then sees a
dnl non-empty value and never applies these.
AC_MSG_CHECKING([whether to set default CFLAGS])
if test -z "$CFLAGS"; then
    CFLAGS="-g -O2 -Wall -march=native"
    AC_MSG_RESULT([yes, setting default CFLAGS to $CFLAGS])
else
    AC_MSG_RESULT([no, using user-provided CFLAGS])
fi

AC_MSG_CHECKING([whether to set default CXXFLAGS])
if test -z "$CXXFLAGS"; then
    CXXFLAGS="-g -O2 -Wall -march=native"
    AC_MSG_RESULT([yes, setting default CXXFLAGS to $CXXFLAGS])
else
    AC_MSG_RESULT([no, using user-provided CXXFLAGS])
fi

AC_CANONICAL_TARGET
AC_CONFIG_MACRO_DIR([m4])
AC_CONFIG_SRCDIR([src/fdcxpool.c])
AC_CONFIG_HEADERS([config.h])

AM_INIT_AUTOMAKE([foreign subdir-objects])
m4_ifdef([AM_SILENT_RULES], [AM_SILENT_RULES([yes])])
AC_USE_SYSTEM_EXTENSIONS

AC_CANONICAL_BUILD
AC_CANONICAL_HOST

dnl Make sure anyone changing configure.ac/Makefile.am has a clue
AM_MAINTAINER_MODE

dnl Checks for programs
AC_PROG_CC
dnl C++ compiler required for the optional Cap'n Proto mining IPC shim
AC_PROG_CXX
# gl_EARLY - maybe later
AM_PROG_CC_C_O
LT_INIT([disable-shared])

# gl_INIT - maybe later

dnl Checks for header files.

AC_FUNC_ALLOCA

PKG_PROG_PKG_CONFIG()

AC_CHECK_HEADERS(stdio.h stdlib.h fcntl.h sys/time.h unistd.h dirent.h)
AC_CHECK_HEADERS(ctype.h errno.h byteswap.h string.h time.h fenv.h)
AC_CHECK_HEADERS(endian.h sys/endian.h arpa/inet.h sys/poll.h syslog.h)
AC_CHECK_HEADERS(alloca.h pthread.h stdio.h math.h signal.h sys/prctl.h)
AC_CHECK_HEADERS(sys/types.h sys/socket.h sys/stat.h linux/un.h netdb.h)
AC_CHECK_HEADERS(stdint.h netinet/in.h netinet/tcp.h sys/ioctl.h getopt.h)
AC_CHECK_HEADERS(sys/epoll.h libpq-fe.h postgresql/libpq-fe.h grp.h)
AC_CHECK_HEADERS(gsl/gsl_math.h gsl/gsl_cdf.h)
AC_CHECK_HEADERS(openssl/x509.h openssl/hmac.h)
AC_CHECK_HEADERS(zmq.h)

# SHA-256 is portable C (sha2.c). The optimized x86 asm (yasm) + SHA-NI paths were dropped:
# sha256 only builds merkle/coinbase here (not the PoW), so the speedup was negligible for FDCX.



AC_SEARCH_LIBS(clock_nanosleep, rt, , echo "Error: Required library rt not found." && exit 1)
AC_SEARCH_LIBS(exp, m, , echo "Error: Required library math not found." && exit 1)
AC_SEARCH_LIBS(pthread_mutex_trylock, pthread, , echo "Error: Required library pthreads not found." && exit 1)
AC_SEARCH_LIBS(zmq_socket, zmq, ZMQ=yes, ZMQ=no)

dnl Optional Cap'n Proto (capnp-rpc) for the Bitcoin Core mining IPC interface.
dnl When present, fdcxpool builds the C++ IPC shim (ipc/mining) and prefers the
dnl IPC interface for block notifications, falling back to ZMQ otherwise.
CAPNP_CFLAGS=""
CAPNP_LIBS=""
CAPNP_REQ="pkg-config package capnp-rpc (e.g. libcapnp-dev), C++ compiler"
PKG_CHECK_MODULES([CAPNP], [capnp-rpc],
  [CAPNP=yes
   AC_DEFINE([HAVE_CAPNP], [1], [Have Cap'n Proto (capnp-rpc) for the mining IPC interface])],
  [CAPNP=no])
AC_SUBST(CAPNP_CFLAGS)
AC_SUBST(CAPNP_LIBS)
AM_CONDITIONAL([HAVE_CAPNP], [test x$CAPNP = xyes])

dnl Stratum V2 removed — FDCX launches Stratum V1 only. (Dropped with the vendored
dnl src/secp256k1 + libsodium deps; re-add here if SV2 is ever pursued.)

AC_CONFIG_FILES([Makefile src/Makefile test/Makefile])

AC_OUTPUT

LDFLAGS="${LDFLAGS} -Wl,--as-needed"

echo
echo "Compilation............: make (or gmake)"
echo "  SHA-256..............: portable C (sha2.c)"
echo "  ZMQ..................: $ZMQ"
if test "x$CAPNP" = "xyes"; then
  echo "  IPC (mining Cap'n)...: yes"
else
  echo "  IPC (mining Cap'n)...: no"
  echo "    requires...........: $CAPNP_REQ"
fi
echo "  SV2 (Stratum V2).....: removed (V1 only)"
echo "  CPPFLAGS.............: $CPPFLAGS"
echo "  CFLAGS...............: $CFLAGS"
if test "x$CAPNP" = "xyes"; then
  echo "  CXXFLAGS.............: $CXXFLAGS"
fi
echo "  LDFLAGS..............: $LDFLAGS"
echo "  LDADD................: $LIBS"
echo "  ARCHITECTURE.........: $host_cpu"
echo
echo "Installation...........: make install (as root if needed, with 'su' or 'sudo')"
echo "  prefix...............: $prefix"
echo
