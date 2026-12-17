cmake_minimum_required(VERSION 3.16)
project(fdcxpool VERSION 1.1.1 LANGUAGES C CXX)

# Match the node/miner: build out-of-tree (cmake -S . -B build), Release by default.
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)          # ckpool relies on GNU C extensions
add_compile_options(-Wall)
add_definitions(-D_GNU_SOURCE)

# ---- config.h: probe only the headers the sources actually test ---------------
include(CheckIncludeFile)
check_include_file(byteswap.h    HAVE_BYTESWAP_H)
check_include_file(endian.h      HAVE_ENDIAN_H)
check_include_file(sys/endian.h  HAVE_SYS_ENDIAN_H)
check_include_file(linux/un.h    HAVE_LINUX_UN_H)

# ---- FDCXHash (the PoW): single source of truth with the node ------------------
# Build the fdcx-hash submodule via its own CMake, out-of-tree, and link its FDCXHash target.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/fdcx-hash/CMakeLists.txt)
	message(FATAL_ERROR "fdcx-hash submodule is missing: run git submodule update --init")
endif()
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/fdcx-hash ${CMAKE_BINARY_DIR}/fdcxhash-build)

# ---- required + optional system libs ------------------------------------------
find_package(Threads REQUIRED)
# OpenSSL: TLS stratum servers (tlsurl), TLS 1.3 needs 1.1.1 or newer.
find_package(OpenSSL 1.1.1 REQUIRED)
find_library(RT_LIB rt)
find_library(M_LIB m)

# ZMQ is optional: enables the zmqblock fast block-notify path.
find_library(ZMQ_LIB zmq)
find_path(ZMQ_INCLUDE_DIR zmq.h)
if(ZMQ_LIB AND ZMQ_INCLUDE_DIR)
	set(HAVE_ZMQ_H 1)
	message(STATUS "ZMQ..............: yes (${ZMQ_LIB})")
else()
	message(STATUS "ZMQ..............: no (block detection falls back to polling)")
endif()

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/config.h.in ${CMAKE_BINARY_DIR}/config.h)

# Common include dirs: generated config.h + the pool sources + the FDCXHash headers.
set(FDCX_INCLUDES ${CMAKE_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/fdcx-hash)

# ---- libfdcxpool: internal utility + portable SHA-256 (merkle/coinbase) --------
add_library(fdcxpool_lib STATIC src/libfdcxpool.c src/sha2.c)
target_include_directories(fdcxpool_lib PUBLIC ${FDCX_INCLUDES})

# ---- the pool / stratum server -------------------------------------------------
add_executable(fdcxpool
	src/fdcxpool.c src/generator.c src/fdcx_node.c src/stratifier.c src/connector.c
	src/yyjson.c src/yyjson_util.c src/fdcx_pow.cpp)
target_include_directories(fdcxpool PRIVATE ${FDCX_INCLUDES})
set_target_properties(fdcxpool PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_link_libraries(fdcxpool fdcxpool_lib FDCXHash OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${M_LIB} ${RT_LIB})
if(HAVE_ZMQ_H)
	target_include_directories(fdcxpool PRIVATE ${ZMQ_INCLUDE_DIR})
	target_link_libraries(fdcxpool ${ZMQ_LIB})
endif()

# ---- admin socket client + block notifier -------------------------------------
add_executable(fdcxmsg src/fdcxmsg.c)
target_include_directories(fdcxmsg PRIVATE ${FDCX_INCLUDES})
target_link_libraries(fdcxmsg fdcxpool_lib Threads::Threads ${M_LIB} ${RT_LIB})

add_executable(notifier src/notifier.c)
target_include_directories(notifier PRIVATE ${FDCX_INCLUDES})
target_link_libraries(notifier fdcxpool_lib Threads::Threads ${M_LIB} ${RT_LIB})

install(TARGETS fdcxpool fdcxmsg notifier RUNTIME DESTINATION bin)

# ---- tests (ctest): PoW KAT + portable sha256 correctness ----------------------
enable_testing()

add_executable(kat_fdcx_pow test/kat_fdcx_pow.cpp src/fdcx_pow.cpp)
target_include_directories(kat_fdcx_pow PRIVATE ${FDCX_INCLUDES})
set_target_properties(kat_fdcx_pow PROPERTIES CXX_STANDARD 17)
target_link_libraries(kat_fdcx_pow FDCXHash)
add_test(NAME kat_fdcx_pow COMMAND kat_fdcx_pow)

add_executable(sha256_test test/sha256.c)
target_include_directories(sha256_test PRIVATE ${FDCX_INCLUDES})
target_link_libraries(sha256_test fdcxpool_lib Threads::Threads ${M_LIB} ${RT_LIB})
add_test(NAME sha256 COMMAND sha256_test)
