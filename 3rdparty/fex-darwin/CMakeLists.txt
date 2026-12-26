# SPDX-License-Identifier: GPL-2.0-only
# FEXCore for the Darwin arm64 guest build (KYTY_FEX_GUEST). The FEX sources come from KYTY_FEX_SOURCE_DIR, by default
# the FEX submodule next to this file: FEX-Emu (MIT) release FEX-2610 (14c92681f4d6) plus the Darwin arm64 port, branch
# kytsu/darwin of https://github.com/carbonimax/FEX.git, pinned at cf732650bab8e0cc84503ac060a78a81ba2f9f88. The
# submodule is skipped by a plain recursive update (update = none in .gitmodules), so x86-64 checkouts never fetch it.
# Of its own submodules, FEXCore needs only External/unordered_dense. Reuse the fmt and xxHash targets pinned by main.
if(NOT APPLE OR (CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64") OR
   (NOT CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$"))
	message(FATAL_ERROR "KYTY_FEX_GUEST builds on Darwin arm64 only")
endif()
get_filename_component(FEX_SOURCE "${KYTY_FEX_SOURCE_DIR}" ABSOLUTE)
if(NOT EXISTS "${FEX_SOURCE}/FEXCore/CMakeLists.txt" OR NOT EXISTS "${FEX_SOURCE}/External/unordered_dense/CMakeLists.txt")
	message(FATAL_ERROR "No FEX checkout with External/unordered_dense in ${FEX_SOURCE}. Fetch the submodule with:\n"
		"  git -c submodule.3rdparty/fex-darwin/FEX.update=checkout submodule update --init 3rdparty/fex-darwin/FEX\n"
		"  git -C 3rdparty/fex-darwin/FEX submodule update --init External/unordered_dense")
endif()
set(BUILD_TESTING OFF)
# Kyty builds with -fno-rtti; FEXCore uses dynamic_cast.
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-frtti>)
set(BUILD_SHARED_LIBS OFF)
set(ENABLE_FEX_ALLOCATOR OFF)
set(ENABLE_JEMALLOC_GLIBC_ALLOC OFF)
set(ARCHITECTURE_arm64 1)
add_compile_definitions(ARCHITECTURE_arm64=1)
option(KYTY_FEX_ASSERTIONS "Build FEXCore with ASSERTIONS_ENABLED" OFF)
if(KYTY_FEX_ASSERTIONS)
	add_compile_definitions(ASSERTIONS_ENABLED=1)
endif()
set(HAS_CLANG_PRESERVE_ALL TRUE)
add_compile_definitions("FEX_PRESERVE_ALL_ATTR=__attribute__((preserve_all))" "FEX_HAS_PRESERVE_ALL_ATTR=1" "HAS_PROGRAM_INVOCATION_NAME=0")
set(GIT_VERSION "kyty-darwin")
# Reported by FEXCore as its version: the upstream FEX-Emu revision the Darwin port is based on.
set(GIT_HASH "14c92681f4d62cf84d901460e0358de09c8847a7")
find_package(Python 3.9 REQUIRED COMPONENTS Interpreter)
find_program(GZIP_EXECUTABLE gzip REQUIRED)
include(CheckCXXSourceCompiles)
# ld64 has no ELF section garbage-collection flags.
function(LinkerGC target)
endfunction()
include_directories(${FEX_SOURCE}/Source)
add_subdirectory(${FEX_SOURCE}/External/unordered_dense unordered_dense)
add_subdirectory(${FEX_SOURCE}/External/SoftFloat-3e softfloat)
add_subdirectory(${FEX_SOURCE}/External/cephes cephes)
add_subdirectory(${FEX_SOURCE}/FEXHeaderUtils headers)
add_subdirectory(${FEX_SOURCE}/CodeEmitter emitter)
add_subdirectory(${FEX_SOURCE}/FEXCore core)

# Everything a Kyty target needs to call FEXCore (headers, definitions, archives).
add_library(kyty_fex INTERFACE)
target_link_libraries(kyty_fex INTERFACE FEXCore FEXCore_Base JemallocDummy fmt::fmt FEXHeaderUtils CodeEmitter xxHash::xxhash cephes_128bit softfloat_3e)
target_include_directories(kyty_fex INTERFACE ${FEX_SOURCE}/Source ${FEX_SOURCE}/FEXCore/Source ${CMAKE_BINARY_DIR}/include ${CMAKE_BINARY_DIR}/generated)
target_compile_definitions(kyty_fex INTERFACE ARCHITECTURE_arm64=1 "FEX_PRESERVE_ALL_ATTR=__attribute__((preserve_all))" "FEX_HAS_PRESERVE_ALL_ATTR=1")
install(FILES "${FEX_SOURCE}/LICENSE" DESTINATION "licenses/fex")
