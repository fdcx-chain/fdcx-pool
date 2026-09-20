AM_CPPFLAGS = -I$(top_srcdir)/src -I$(top_srcdir)/../fdcx-hash -I$(top_builddir)

check_PROGRAMS = kat_fdcx_pow sha256
TESTS = kat_fdcx_pow sha256

# FDCX PoW known-answer test: proves the pool's fdcx_pow shim hashes byte-for-byte
# identical to the node (same FDCXHash + coin seed, same little-endian read). Links the
# FDCXHash static lib built out-of-tree via CMake (same rule/pattern as src/Makefile.am).
FDCXHASH_LIB = $(top_builddir)/fdcxhash-build/libFDCXHash.a
$(FDCXHASH_LIB):
	cmake -S $(top_srcdir)/../fdcx-hash -B $(top_builddir)/fdcxhash-build -DCMAKE_BUILD_TYPE=Release
	cmake --build $(top_builddir)/fdcxhash-build --target FDCXHash
kat_fdcx_pow_SOURCES = kat_fdcx_pow.cpp $(top_srcdir)/src/fdcx_pow.cpp
kat_fdcx_pow_CXXFLAGS = -std=c++17
kat_fdcx_pow_LDADD = $(FDCXHASH_LIB)
# Automake drops $(...) vars from the auto-computed deps, so name it explicitly — this
# makes the lib a prerequisite of the program and fires the rule above before linking.
kat_fdcx_pow_DEPENDENCIES = $(FDCXHASH_LIB)

# sha256 correctness test for the portable sha2.c (still used for merkle/coinbase txids).
sha256_SOURCES = sha256.c
sha256_LDADD = $(top_builddir)/src/libfdcxpool.a
