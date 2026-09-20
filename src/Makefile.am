
ACLOCAL_AMFLAGS = -I m4
AM_CPPFLAGS = -I$(top_srcdir)/../fdcx-hash

if HAVE_CAPNP
AM_CPPFLAGS += @CAPNP_CFLAGS@ -I$(top_srcdir)/ipc/mining
endif

if HAVE_SV2
AM_CPPFLAGS += @SV2_CFLAGS@
endif

native_objs :=

if HAVE_X86_SHANI
native_objs += sha256_x86_shani.o
endif
if HAVE_AVX2
native_objs += sha256_code_release/sha256_avx2_rorx2.A
endif
if HAVE_AVX1
native_objs += sha256_code_release/sha256_avx1.A
endif
if HAVE_SSE4
native_objs += sha256_code_release/sha256_sse4.A
endif
if HAVE_ARM_SHA2
native_objs += sha256_arm_shani.o
endif

%.A: %.asm
	yasm -f x64 -f elf64 -X gnu -g dwarf2 -D LINUX -o $@ $<

noinst_LIBRARIES = libfdcxpool.a
libfdcxpool_a_SOURCES = libfdcxpool.c sha2.c sha256_arm_shani.c sha256_code_release
libfdcxpool_a_LIBADD = $(native_objs)

bin_PROGRAMS = fdcxpool fdcxmsg notifier
fdcxpool_SOURCES = fdcxpool.c generator.c fdcx_node.c stratifier.c connector.c \
		 yyjson.c yyjson_util.c fdcx_pow.cpp fdcx_pow.h
fdcxpool_LDADD = libfdcxpool.a @LIBS@ @CAPNP_LIBS@ @SV2_LIBS@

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

if HAVE_SV2
# Codec in libfdcxpool.a so tests link it without recompiling src/sv2_codec.c
# under a second "sv2_codec.o" target (test + src .Po collision forced rebuild).
libfdcxpool_a_SOURCES += sv2_bridge.c sv2_cb.c sv2_codec.c sv2_tx.c
fdcxpool_SOURCES += sv2_noise.c sv2_conn.c sv2_strat.c sv2_jd.c sv2_jdc.c
# Bundled libsecp256k1 must be built before linking fdcxpool. Bootstrap the
# submodule on first build: fresh checkouts have no configure or Makefile.
SECP_CONFIG_FLAGS = --enable-module-ellswift --enable-module-schnorrsig \
	--enable-module-extrakeys --disable-shared --enable-static --with-pic \
	--disable-benchmark --disable-tests --disable-exhaustive-tests \
	--disable-ctime-tests --disable-examples
# VPATH-safe: secp256k1 SOURCE lives in $(top_srcdir); build objects go under
# $(top_builddir) so an out-of-tree build (mkdir build && cd build && ../configure)
# keeps the source tree clean and puts binaries under build/.
$(top_builddir)/src/secp256k1/.libs/libsecp256k1.a:
	test -x $(top_srcdir)/src/secp256k1/configure || \
		( cd $(top_srcdir)/src/secp256k1 && ./autogen.sh )
	$(MKDIR_P) $(top_builddir)/src/secp256k1
	cd $(top_builddir)/src/secp256k1 && \
	if test ! -f Makefile; then \
		$(abs_top_srcdir)/src/secp256k1/configure $(SECP_CONFIG_FLAGS); \
	fi && \
	$(MAKE) $(AM_MAKEFLAGS)
# Ensure secp is built first without overriding automake's program deps
$(fdcxpool_OBJECTS) $(fdcxpool_LINK): $(top_builddir)/src/secp256k1/.libs/libsecp256k1.a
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
