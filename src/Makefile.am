
ACLOCAL_AMFLAGS = -I m4
AM_CPPFLAGS = -I$(top_srcdir)/../fdcx-hash

if HAVE_CAPNP
AM_CPPFLAGS += @CAPNP_CFLAGS@ -I$(top_srcdir)/ipc/mining
endif

noinst_LIBRARIES = libfdcxpool.a
# Portable C SHA-256 (sha2.c). The optimized x86 asm (sha256_code_release, yasm) and SHA-NI
# intrinsic paths were dropped: sha256 here only builds merkle roots / coinbase txids, not the
# PoW (FDCXHash), so the speedup was negligible for FDCX and it removes the yasm build dep.
libfdcxpool_a_SOURCES = libfdcxpool.c sha2.c

bin_PROGRAMS = fdcxpool fdcxmsg notifier
fdcxpool_SOURCES = fdcxpool.c generator.c fdcx_node.c stratifier.c connector.c \
		 yyjson.c yyjson_util.c fdcx_pow.cpp fdcx_pow.h
fdcxpool_LDADD = libfdcxpool.a @LIBS@ @CAPNP_LIBS@

# FDCXHash (PoW): build src/fdcx-hash as a static lib via its own CMake and link it.
# Single source of truth with the node (no vendored copy). Out-of-tree CMake build dir,
# so nothing is written into the node's fdcx-hash tree. Requires cmake at build time.
FDCXHASH_BUILD = $(top_builddir)/fdcxhash-build
FDCXHASH_LIB = $(FDCXHASH_BUILD)/libFDCXHash.a
fdcxpool_LDADD += $(FDCXHASH_LIB)
$(FDCXHASH_LIB):
	cmake -S $(top_srcdir)/../fdcx-hash -B $(FDCXHASH_BUILD) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(FDCXHASH_BUILD) --target FDCXHash
$(fdcxpool_OBJECTS) $(fdcxpool_LINK): $(FDCXHASH_LIB)

if HAVE_CAPNP
fdcxpool_SOURCES += $(top_srcdir)/ipc/mining/mining_ipc.cpp \
	$(top_srcdir)/ipc/mining/init.capnp.c++ \
	$(top_srcdir)/ipc/mining/mining.capnp.c++ \
	$(top_srcdir)/ipc/mining/common.capnp.c++ \
	$(top_srcdir)/ipc/mining/echo.capnp.c++ \
	$(top_srcdir)/ipc/mining/rpc.capnp.c++ \
	$(top_srcdir)/ipc/mining/mp/proxy.capnp.c++
endif

fdcxmsg_SOURCES = fdcxmsg.c
fdcxmsg_LDADD = libfdcxpool.a

notifier_SOURCES = notifier.c
notifier_LDADD = libfdcxpool.a

install-exec-hook:
	setcap CAP_NET_BIND_SERVICE=+eip $(bindir)/fdcxpool
	$(LN_S) -f fdcxpool $(DESTDIR)$(bindir)/fdcxproxy

uninstall-local:
	rm -f $(bindir)/fdcxproxy
