cmake_minimum_required(VERSION 3.19...4.3)

if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0)
	set(CMAKE_POLICY_VERSION_MINIMUM 3.10 CACHE STRING "Minimum policy version for bundled dependencies")
endif()

get_property(KYTY_GENERATOR_IS_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT KYTY_GENERATOR_IS_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build" FORCE)
	set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

project(Kyty)

find_program(SCCACHE_PROGRAM sccache)
find_program(CCACHE_PROGRAM ccache)

foreach(lang IN ITEMS C CXX)
    # An explicitly empty launcher disables caching for this language.
    if(NOT DEFINED CMAKE_${lang}_COMPILER_LAUNCHER)
        if(SCCACHE_PROGRAM)
            set(CMAKE_${lang}_COMPILER_LAUNCHER "${SCCACHE_PROGRAM}")
            message(STATUS "sccache enabled for ${lang}: ${SCCACHE_PROGRAM}")
        elseif(CCACHE_PROGRAM)
            set(CMAKE_${lang}_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            message(STATUS "ccache enabled for ${lang}: ${CCACHE_PROGRAM}")
        endif()
    endif()
endforeach()

set(KYTY_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(KYTY_TESTS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests")
set(KYTY_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty")

if(CMAKE_SYSTEM_NAME MATCHES ".*Linux")
	set(LINUX TRUE)
endif()

if (NOT (WIN32 OR LINUX OR APPLE))
    message(FATAL_ERROR "only Windows, Linux, and macOS builds are supported")
endif()

if(WIN32)
	# Prevent Windows headers from defining min/max macros in all targets.
	add_compile_definitions(NOMINMAX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include("${KYTY_SOURCE_DIR}/utils.cmake")
include(CTest)

option(KYTY_ENABLE_CLANG_TIDY "Run clang-tidy checks during builds" OFF)

set(KYTY_BUILD_ORIGIN "Source" CACHE STRING "Build provenance shown in diagnostics")
set_property(CACHE KYTY_BUILD_ORIGIN PROPERTY STRINGS Source Official Fork)
if(NOT KYTY_BUILD_ORIGIN STREQUAL "Source" AND NOT KYTY_BUILD_ORIGIN STREQUAL "Official" AND
   NOT KYTY_BUILD_ORIGIN STREQUAL "Fork")
	message(FATAL_ERROR "KYTY_BUILD_ORIGIN must be Source, Official, or Fork")
endif()

set(KYTY_RELEASE_TAG "" CACHE STRING "Release tag embedded in official builds")
set(KYTY_BUILD_REPOSITORY "" CACHE STRING "GitHub repository embedded in fork builds")
set(KYTY_OFFICIAL_BUILD OFF)
set(KYTY_FORK_BUILD OFF)
if(KYTY_BUILD_ORIGIN STREQUAL "Official")
	if(KYTY_RELEASE_TAG STREQUAL "")
		message(FATAL_ERROR "Official builds require KYTY_RELEASE_TAG")
	endif()
	set(KYTY_OFFICIAL_BUILD ON)
elseif(KYTY_BUILD_ORIGIN STREQUAL "Fork")
	if(KYTY_BUILD_REPOSITORY STREQUAL "")
		message(FATAL_ERROR "Fork builds require KYTY_BUILD_REPOSITORY")
	endif()
	set(KYTY_FORK_BUILD ON)
endif()

set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "only 64-bit builds are supported")
endif()

if(CMAKE_BUILD_TYPE MATCHES Debug)
	set(KYTY_BUILD KYTY_BUILD_DEBUG)
else()
	set(KYTY_BUILD KYTY_BUILD_RELEASE)
endif()

if(LINUX OR APPLE)
	# macOS rides the POSIX/Linux code paths until it gets a dedicated platform
	set(KYTY_PLATFORM KYTY_PLATFORM_LINUX)
else()
	set(KYTY_PLATFORM KYTY_PLATFORM_WINDOWS)
endif()

set(CLANG FALSE)
set(GCC FALSE)
set(KYTY_CLANG_CL FALSE)
get_filename_component(KYTY_CXX_COMPILER_NAME "${CMAKE_CXX_COMPILER}" NAME_WE)
string(TOLOWER "${KYTY_CXX_COMPILER_NAME}" KYTY_CXX_COMPILER_NAME)

if(CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
	set(CLANG TRUE)
	set(KYTY_COMPILER CLANG)
	if(WIN32 AND KYTY_CXX_COMPILER_NAME STREQUAL "clang-cl")
		set(KYTY_CLANG_CL TRUE)
		set(KYTY_LINKER LLD_LINK)
	elseif(APPLE)
		set(KYTY_LINKER LD64) # Apple's default linker; lld flags don't apply
	else()
		set(KYTY_LINKER LLD)
	endif()
	if ((CMAKE_AR MATCHES "llvm") AND (CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12.0.0) AND (CMAKE_CXX_COMPILER MATCHES "winlibs"))
		string(REPLACE "llvm-ar.exe" "ar.exe" CMAKE_AR ${CMAKE_AR}) # llvm-ar.exe 11.0.0 from winlibs is broken
	endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
	set(GCC TRUE)
	set(KYTY_COMPILER GCC)
	set(KYTY_LINKER LD)
else()
	message(FATAL_ERROR "only Clang and GCC are supported; found ${CMAKE_CXX_COMPILER_ID}")
endif()

set(KYTY_PROJECT_NAME "Emulator" CACHE STRING "Project name suffix")

string(TOLOWER ${KYTY_COMPILER} KYTY_COMPILER_ID)
string(TOLOWER ${KYTY_LINKER} KYTY_LINKER_ID)

if (CLANG AND (KYTY_LINKER STREQUAL LLD))
	set(KYTY_LD_OPTIONS "-fuse-ld=lld")
endif()

if (KYTY_LINKER STREQUAL LD AND NOT LINUX)
	set(KYTY_LD_OPTIONS "-Wl,--image-base=0x100000000000")
endif()

project(Kyty${KYTY_PROJECT_NAME}${CMAKE_BUILD_TYPE}${KYTY_COMPILER} VERSION 0.3.0)

include_directories(
	${KYTY_THIRD_PARTY_DIR}/gtest/include
	${KYTY_THIRD_PARTY_DIR}/gtest
	${KYTY_THIRD_PARTY_DIR}/fmt/include
	${KYTY_THIRD_PARTY_DIR}/magic_enum/include/magic_enum
	${PROJECT_BINARY_DIR}
	${KYTY_SOURCE_DIR}
)

set(KYTY_VERSION "${PROJECT_VERSION}")

configure_file(
  ${KYTY_SOURCE_DIR}/cmake_config.h.in
  ${PROJECT_BINARY_DIR}/cmake_config.h
  )

find_package(Git)

add_custom_target(KytyGitVersion
	COMMAND ${CMAKE_COMMAND}
		-D INPUT_FILE=${KYTY_SOURCE_DIR}/kytyGitVersion.h.in
		-D OUTPUT_FILE=${PROJECT_BINARY_DIR}/kytyGitVersion.h
		-D GIT_EXECUTABLE=${GIT_EXECUTABLE}
		-D GIT_WORKING_DIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}
		-P ${KYTY_SOURCE_DIR}/generate_version.cmake
	BYPRODUCTS ${PROJECT_BINARY_DIR}/kytyGitVersion.h
	COMMENT "Generate kytyGitVersion.h"
)

add_library(kyty_git_version INTERFACE)
add_dependencies(kyty_git_version KytyGitVersion)

if (CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12.0.0)
	list(APPEND KYTY_IWYU
		kyty_emulator
		kyty_emulator_core
		common
		#launcher
	)
	list(APPEND KYTY_CLANG_TIDY
		kyty_emulator
		kyty_emulator_core
		#common
		launcher
	)
endif()

option(KYTY_BUILD_LAUNCHER "Build Qt launcher" ON)

config_compiler_and_linker()

add_subdirectory("${KYTY_THIRD_PARTY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/3rdparty")

# Native Darwin arm64 build: guest x86-64 code runs through FEXCore instead of Rosetta. Off by default; x86-64 builds are unaffected.
option(KYTY_FEX_GUEST "Build the Darwin arm64 emulator with FEXCore" OFF)
if(KYTY_FEX_GUEST)
	set(KYTY_FEX_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/fex-darwin/FEX" CACHE PATH "FEX source tree with the Darwin arm64 port")
	add_subdirectory("${KYTY_THIRD_PARTY_DIR}/fex-darwin" "${CMAKE_CURRENT_BINARY_DIR}/fex")
endif()

# ThinLTO for Kyty's own code only (common, the emulator and the tests built from its sources); 3rdparty above is unchanged.
# Under Rosetta every out-of-line call is expensive, and the hot paths call small accessors across translation units.
option(KYTY_THIN_LTO "Build Kyty's own code with ThinLTO" OFF)
if(KYTY_THIN_LTO)
	add_compile_options(-flto=thin)
	# No shared -object_path_lto: parallel links would overwrite each other's N.x86_64.thinlto.o (missing .llvm.* symbols).
	add_link_options(-flto=thin)
	# Its module-level .zerofill asm reserves the guest ranges; as LTO bitcode the segments are dropped (SIGBUS at start).
	set_source_files_properties("${KYTY_SOURCE_DIR}/kernel/macosGuestAddressSpace.cpp" PROPERTIES COMPILE_OPTIONS -fno-lto)
endif()

# Profile-guided optimisation of Kyty's own code (clang / clang-cl). instrument: the emulator writes
# LLVM_PROFILE_FILE (default default_<id>.profraw in its working dir) when its window closes;
# merge with `llvm-profdata merge -o kyty.profdata *.profraw`. use: optimise with that file.
# The mode enters the shader store key, so each mode starts with its own store.
# Default: use with the checked-in profile (pgo/README.md) for clang-cl, when that clang reads it.
set(kyty_pgo_checked_in "${CMAKE_CURRENT_SOURCE_DIR}/pgo/kyty-fd5f8406.profdata")
# Static functions are named by file name only, so the profile matches in any checkout.
set(kyty_pgo_names "SHELL:-mllvm -static-func-full-module-prefix=false")
set(kyty_pgo_default "OFF")
if(NOT DEFINED CACHE{KYTY_PGO} AND WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
   AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
	include(CheckCXXSourceCompiles)
	set(CMAKE_REQUIRED_FLAGS "-fprofile-use=${kyty_pgo_checked_in} -mllvm -static-func-full-module-prefix=false")
	check_cxx_source_compiles("int main() { return 0; }" KYTY_PGO_CHECKED_IN_READABLE)
	unset(CMAKE_REQUIRED_FLAGS)
	if(KYTY_PGO_CHECKED_IN_READABLE)
		set(kyty_pgo_default "use")
	endif()
endif()
set(KYTY_PGO "${kyty_pgo_default}" CACHE STRING "Profile-guided optimisation: OFF, instrument or use")
set(KYTY_PGO_PROFILE "" CACHE FILEPATH "Merged .profdata read by KYTY_PGO=use (empty: the checked-in one)")
if(NOT KYTY_PGO_PROFILE)
	set(KYTY_PGO_PROFILE "${kyty_pgo_checked_in}")
endif()
message(STATUS "KYTY_PGO: ${KYTY_PGO}")
if(KYTY_PGO STREQUAL "instrument")
	add_compile_options(-fprofile-generate "${kyty_pgo_names}")
	add_compile_definitions(KYTY_PGO_INSTRUMENT=1)
	if(MSVC)
		# lld-link is not told where clang keeps clang_rt.profile (the objects name it in /DEFAULTLIB).
		execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir
		                OUTPUT_VARIABLE kyty_clang_resource OUTPUT_STRIP_TRAILING_WHITESPACE)
		add_link_options("/LIBPATH:${kyty_clang_resource}/lib/windows")
	else()
		add_link_options(-fprofile-generate)
	endif()
elseif(KYTY_PGO STREQUAL "use")
	if(NOT EXISTS "${KYTY_PGO_PROFILE}")
		message(FATAL_ERROR "KYTY_PGO=use needs KYTY_PGO_PROFILE=<merged .profdata>")
	endif()
	# Code changed since the training run only loses its counts (the silenced "hash mismatch" warning).
	add_compile_options("-fprofile-use=${KYTY_PGO_PROFILE}" "${kyty_pgo_names}" -Wno-profile-instr-unprofiled
	                    -Wno-backend-plugin)
elseif(NOT KYTY_PGO STREQUAL "OFF")
	message(FATAL_ERROR "KYTY_PGO must be OFF, instrument or use (got ${KYTY_PGO})")
endif()

# GPU frame capture recording (KYTY_GPU_CAPTURE=<dir> at run time). Off, its hooks compile away: they
# measurably slowed the CP even when idle. Capture replay (ctest gpu_capture_replay*) is built either way.
option(KYTY_GPU_CAPTURE "Build the GPU frame capture recording hooks into the emulator" OFF)
if(KYTY_GPU_CAPTURE)
	add_compile_definitions(KYTY_GPU_CAPTURE_RECORDING=1)
endif()

if(TARGET OpenAL AND CLANG)
	function(kyty_patch_openal_source rel_path out_name search_str replace_str)
		set(_orig "${KYTY_THIRD_PARTY_DIR}/openal-soft/${rel_path}")
		set(_patched "${CMAKE_CURRENT_BINARY_DIR}/${out_name}")
		file(READ "${_orig}" _src)
		string(REPLACE "${search_str}" "${replace_str}" _src "${_src}")
		file(WRITE "${_patched}.tmp" "${_src}")
		execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different
			"${_patched}.tmp" "${_patched}"
		)
		file(REMOVE "${_patched}.tmp")
		set_source_files_properties("${_orig}"
			DIRECTORY "${KYTY_THIRD_PARTY_DIR}/openal-soft"
			PROPERTIES HEADER_FILE_ONLY TRUE
		)
		target_sources(OpenAL PRIVATE "${_patched}")
	endfunction()

	set(_kyty_openal_fix_header "${CMAKE_CURRENT_BINARY_DIR}/openal_nonblocking_fix.h")
	file(GENERATE OUTPUT "${_kyty_openal_fix_header}" CONTENT
		"#pragma once\n#include \"opthelpers.h\"\n#undef NONBLOCKING\n#define NONBLOCKING\n"
	)
	if(KYTY_CLANG_CL)
		target_compile_options(OpenAL PRIVATE
			$<$<COMPILE_LANGUAGE:CXX>:/FI${_kyty_openal_fix_header}>
		)
		# MSVC STL 14.52+ breaks template argument deduction for &std::unique_ptr::operator* in views::transform.
		target_include_directories(OpenAL PRIVATE "${KYTY_THIRD_PARTY_DIR}/openal-soft/alc")
		kyty_patch_openal_source("alc/alc.cpp" "openal_alc_patched.cpp"
			"std::views::transform(&ContextBase::EffectSlotCluster::operator*)"
			"std::views::transform([](auto &c) -> auto& { return *c; })"
		)
	else()
		target_compile_options(OpenAL PRIVATE
			"$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include \"${_kyty_openal_fix_header}\">"
		)
		if(LINUX)
			# Clang <= 19 with libstdc++ 14 rejects is_constructible_v on std::array of a nested struct with NSDMIs.
			foreach(_effect_name IN ITEMS chorus distortion pshifter fshifter)
				kyty_patch_openal_source("alc/effects/${_effect_name}.cpp" "openal_${_effect_name}_patched.cpp"
					"mUpsampler.emplace()"
					"mUpsampler.emplace(decltype(mUpsampler)::value_type{})"
				)
			endforeach()
		endif()
	endif()
endif()
add_subdirectory("${KYTY_SOURCE_DIR}/common" "${CMAKE_CURRENT_BINARY_DIR}/common")

# The shader store key (src/shader_store_key.cmake): the translation sources, hashed at build time,
# and what of the build can change their results. shortcut: multi-config generators share one key
# for all configurations; give each its own once the store runs in more than Release.
string(TOUPPER "${CMAKE_BUILD_TYPE}" kyty_store_config)
get_directory_property(kyty_store_options COMPILE_OPTIONS)
# The profile's path differs per checkout; its counts never change what the code computes.
list(TRANSFORM kyty_store_options REPLACE "^-fprofile-use=.*" "-fprofile-use")
get_directory_property(kyty_store_definitions COMPILE_DEFINITIONS)
string(JOIN "\n" kyty_store_build
	"${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} ${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}"
	"${CMAKE_SYSTEM_PROCESSOR} ${CMAKE_OSX_ARCHITECTURES}"
	"${CMAKE_BUILD_TYPE} ${CMAKE_INTERPROCEDURAL_OPTIMIZATION}"
	"${CMAKE_CXX_FLAGS}"
	"${CMAKE_CXX_FLAGS_${kyty_store_config}}"
	"${kyty_store_options}"
	"${kyty_store_definitions}")
file(CONFIGURE OUTPUT "${PROJECT_BINARY_DIR}/shaderStoreBuild.txt" CONTENT "@kyty_store_build@\n" @ONLY)
include("${KYTY_SOURCE_DIR}/shader_store_key.cmake")
kyty_shader_store_key_files("${CMAKE_CURRENT_SOURCE_DIR}" kyty_store_key_sources)
list(TRANSFORM kyty_store_key_sources PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
add_custom_command(
	OUTPUT "${PROJECT_BINARY_DIR}/shaderStoreKey.h"
	COMMAND ${CMAKE_COMMAND} "-DROOT=${CMAKE_CURRENT_SOURCE_DIR}"
	        "-DBUILD_FILE=${PROJECT_BINARY_DIR}/shaderStoreBuild.txt"
	        "-DOUTPUT=${PROJECT_BINARY_DIR}/shaderStoreKey.h" -P "${KYTY_SOURCE_DIR}/shader_store_key.cmake"
	DEPENDS ${kyty_store_key_sources} "${PROJECT_BINARY_DIR}/shaderStoreBuild.txt"
	COMMENT "Hash the shader store sources"
	VERBATIM
)

file(GLOB kyty_emulator_src CONFIGURE_DEPENDS
	"${KYTY_SOURCE_DIR}/libs/*.cpp"
	"${KYTY_SOURCE_DIR}/libs/*.h"
	"${KYTY_SOURCE_DIR}/graphics/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/*.h"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/*.h"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/command_processor/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/command_processor/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/cache/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/cache/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/image/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/image/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/pipeline/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/pipeline/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/upscaler/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/upscaler/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/cfg/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/cfg/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/translate/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/translate/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/backend/spirv/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/backend/spirv/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/opcodes/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/opcodes/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/opcodes/*.inc"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/*.h"
	"${KYTY_SOURCE_DIR}/graphics/presentation/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/*.h"
	"${KYTY_SOURCE_DIR}/graphics/presentation/window/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/window/*.h"
	"${KYTY_SOURCE_DIR}/kernel/*.cpp"
	"${KYTY_SOURCE_DIR}/kernel/*.h"
	"${KYTY_SOURCE_DIR}/loader/*.cpp"
	"${KYTY_SOURCE_DIR}/loader/*.h"
)

find_program(KYTY_GLSLANG_VALIDATOR NAMES glslangValidator glslang REQUIRED)
set(gpu_tiler_shader_dir "${KYTY_SOURCE_DIR}/graphics/host_gpu/shaders")
set(gpu_tiler_generated_dir "${PROJECT_BINARY_DIR}/gpu_tiler_shaders")
set(gpu_tiler_shader_names
	standard256
	standard4
	standard4_3d
	standard64
	standard64_3d
	prt
	prt_3d
	render_target
	depth
	promote_d16
	demote_d16
	color_transform
	color_clear
)
file(GLOB gpu_tiler_shader_includes CONFIGURE_DEPENDS "${gpu_tiler_shader_dir}/gpu_tiler_*.inc")
foreach(shader_name IN LISTS gpu_tiler_shader_names)
	set(shader_source "${gpu_tiler_shader_dir}/gpu_tiler_${shader_name}.comp")
	set(shader_spv "${gpu_tiler_generated_dir}/gpu_tiler_${shader_name}.spv")
	set(shader_header "${gpu_tiler_generated_dir}/gpu_tiler_${shader_name}_spv.h")
	string(TOUPPER "GPU_TILER_${shader_name}_SPV" shader_symbol)
	add_custom_command(
		OUTPUT "${shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
		COMMAND "${KYTY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 -Os
		        "-I${gpu_tiler_shader_dir}" -o "${shader_spv}" "${shader_source}"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${shader_spv} -DOUTPUT=${shader_header}
		        -DSYMBOL=${shader_symbol} -P "${KYTY_SOURCE_DIR}/embed_spirv.cmake"
		DEPENDS "${shader_source}" ${gpu_tiler_shader_includes}
		VERBATIM
	)
	list(APPEND gpu_tiler_shader_headers "${shader_header}")
endforeach()

set(fault_buffer_shader_source "${gpu_tiler_shader_dir}/fault_buffer_process.comp")
set(fault_buffer_shader_spv "${gpu_tiler_generated_dir}/fault_buffer_process.spv")
set(fault_buffer_shader_header "${gpu_tiler_generated_dir}/fault_buffer_process_spv.h")
add_custom_command(
	OUTPUT "${fault_buffer_shader_header}"
	COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
	COMMAND "${KYTY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 -Os
	        -DCACHING_PAGEBITS=14 -DMAX_PAGE_FAULTS=1024
	        -o "${fault_buffer_shader_spv}" "${fault_buffer_shader_source}"
	COMMAND ${CMAKE_COMMAND} -DINPUT=${fault_buffer_shader_spv} -DOUTPUT=${fault_buffer_shader_header}
	        -DSYMBOL=FAULT_BUFFER_PROCESS_SPV -P "${KYTY_SOURCE_DIR}/embed_spirv.cmake"
	DEPENDS "${fault_buffer_shader_source}"
	VERBATIM
)
list(APPEND kyty_emulator_src "${fault_buffer_shader_header}")
list(APPEND kyty_emulator_src ${gpu_tiler_shader_headers})

set(gpu_blit_generated_dir "${PROJECT_BINARY_DIR}/gpu_blit_shaders")
function(add_gpu_blit_shader shader_name shader_file)
	set(shader_source "${gpu_tiler_shader_dir}/${shader_file}")
	set(shader_spv "${gpu_blit_generated_dir}/${shader_name}.spv")
	set(shader_header "${gpu_blit_generated_dir}/${shader_name}_spv.h")
	string(TOUPPER "${shader_name}_SPV" shader_symbol)
	add_custom_command(
		OUTPUT "${shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_blit_generated_dir}"
		COMMAND "${KYTY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 -Os ${ARGN}
		        "-I${gpu_tiler_shader_dir}" -o "${shader_spv}" "${shader_source}"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${shader_spv} -DOUTPUT=${shader_header}
		        -DSYMBOL=${shader_symbol} -P "${KYTY_SOURCE_DIR}/embed_spirv.cmake"
		DEPENDS "${shader_source}" "${gpu_tiler_shader_dir}/gpu_video_out_hdr10_to_sdr.inc"
		VERBATIM
	)
	set(gpu_blit_shader_headers ${gpu_blit_shader_headers} "${shader_header}" PARENT_SCOPE)
endfunction()
add_gpu_blit_shader(gpu_blit_fs_triangle gpu_blit_fs_triangle.vert)
add_gpu_blit_shader(gpu_blit_color_to_ms_depth gpu_blit_color_to_ms_depth.frag)
add_gpu_blit_shader(gpu_blit_first_sample_float gpu_blit_first_sample.frag)
add_gpu_blit_shader(gpu_blit_first_sample_uint gpu_blit_first_sample.frag -DFIRST_SAMPLE_UINT)
add_gpu_blit_shader(gpu_blit_first_sample_sint gpu_blit_first_sample.frag -DFIRST_SAMPLE_SINT)
add_gpu_blit_shader(gpu_sample_mask gpu_sample_mask.frag)
add_gpu_blit_shader(gpu_video_out_overlay gpu_video_out_overlay.frag)
add_gpu_blit_shader(gpu_imgui_hdr gpu_video_out_overlay.frag -DIMGUI_HDR=1)
add_gpu_blit_shader(gpu_pssr_linear gpu_pssr_linear.comp)
add_gpu_blit_shader(gpu_pssr_motion gpu_pssr_motion.comp)
add_gpu_blit_shader(gpu_bvh_mirror gpu_bvh_mirror.comp)
add_gpu_blit_shader(gpu_bvh_walk gpu_bvh_mirror.comp -DWALK=1)
add_gpu_blit_shader(gpu_dispatch_threads gpu_dispatch_threads.comp)
# At SPIR-V 1.6 glslang declares a task shader's workgroup size with LocalSizeId, which needs maintenance4.
add_gpu_blit_shader(gpu_mesh_indirect gpu_mesh_indirect.task --target-env spirv1.5)
list(APPEND kyty_emulator_src ${gpu_blit_shader_headers})
list(APPEND kyty_emulator_src "${PROJECT_BINARY_DIR}/shaderStoreKey.h")

list(APPEND kyty_emulator_src
	"${KYTY_SOURCE_DIR}/emulator.h"
	"${KYTY_SOURCE_DIR}/emulator.cpp"
)
list(REMOVE_DUPLICATES kyty_emulator_src)

if (KYTY_CLANG_CL)
	set_source_files_properties(${kyty_emulator_src} PROPERTIES COMPILE_FLAGS "-Wno-pragma-pack -Wno-deprecated-declarations -D_TIMESPEC_DEFINED")
endif()

# Keep the renderer's OpenAL headers and compile definitions private.
set(spatial_renderer_src
	"${KYTY_SOURCE_DIR}/libs/spatialRenderer.cpp"
	"${KYTY_SOURCE_DIR}/libs/audio3d.cpp"
	"${KYTY_SOURCE_DIR}/libs/audioSpeakerArray.cpp"
)
list(REMOVE_ITEM kyty_emulator_src ${spatial_renderer_src})
add_library(kyty_spatial_audio STATIC ${spatial_renderer_src})
target_link_libraries(kyty_spatial_audio PRIVATE common OpenAL::OpenAL)

set(kyty_emulator_link_libraries common Vulkan::Headers SPIRV-Tools-static SDL3::SDL3-static kyty_spatial_audio imgui xxhash FFmpeg::ffmpeg fmt::fmt nlohmann_json::nlohmann_json LibAtrac9 kyty_git_version Zydis::Zydis xbyak::xbyak opus OpenXR::openxr_loader libzstd_static)

# Linux system libraries.
if(LINUX)
	find_package(Threads REQUIRED)
	list(APPEND kyty_emulator_link_libraries m ${CMAKE_DL_LIBS} Threads::Threads)
endif()

set(inc_headers
	${KYTY_SOURCE_DIR}
	${KYTY_THIRD_PARTY_DIR}/VulkanMemoryAllocator/include
	${KYTY_THIRD_PARTY_DIR}/SPIRV-Headers/include
	${KYTY_THIRD_PARTY_DIR}/fmt/include
	${KYTY_THIRD_PARTY_DIR}/xxHash
	${KYTY_THIRD_PARTY_DIR}/cpuinfo/include
	${KYTY_THIRD_PARTY_DIR}/renderdoc
	${KYTY_THIRD_PARTY_DIR}/stb
	${KYTY_THIRD_PARTY_DIR}/ffx-api
)

if (KYTY_CLANG_CL)
	list(APPEND kyty_emulator_link_libraries winpthread)
	list(APPEND inc_headers
		${KYTY_THIRD_PARTY_DIR}/winpthread/include
	)
endif()

list(APPEND check_headers
	${KYTY_SOURCE_DIR}
)

# A test that passes the emulator sources compiles its own copy of them.
function(add_kyty_full_emulator_test target source)
	add_executable(${target} EXCLUDE_FROM_ALL ${source} ${ARGN})
	target_link_options(${target} PRIVATE ${KYTY_LD_OPTIONS})
	if(ARGN)
		configure_macos_guest_address_space(${target})
		target_link_libraries(${target} ${kyty_emulator_link_libraries})
		target_include_directories(${target} PRIVATE ${inc_headers})
	else()
		target_link_libraries(${target} kyty_emulator_core)
	endif()
	if (WIN32)
		target_link_libraries(${target} iphlpapi dxgi winusb cfgmgr32 setupapi)
	endif()
	if (KYTY_CLANG_CL)
		target_link_libraries(${target} onecore)
		add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KYTY_THIRD_PARTY_DIR}/winpthread/bin/libwinpthread-1.dll" $<TARGET_FILE_DIR:${target}>/libwinpthread-1.dll)
	endif()
endfunction()

# Darwin arm64 build (KYTY_FEX_GUEST): the emulator sources compiled for the FEX guest, plus the guest runtime of src/fex.
# Build it with --target kyty_emulator_fex; the x86-64 targets are not meant for this configuration.
if(KYTY_FEX_GUEST)
	target_compile_definitions(common PRIVATE KYTY_FEX_GUEST=1)
	add_executable(kyty_emulator_fex EXCLUDE_FROM_ALL "${KYTY_SOURCE_DIR}/fex/frontend.cpp" ${kyty_emulator_src}
		"${KYTY_SOURCE_DIR}/fex/fexGuest.cpp" "${KYTY_SOURCE_DIR}/fex/pthreadHandles.cpp")
	target_link_libraries(kyty_emulator_fex PRIVATE ${kyty_emulator_link_libraries} kyty_fex pthread ${CMAKE_DL_LIBS})
	target_include_directories(kyty_emulator_fex PRIVATE ${inc_headers})
	# The FEX guest runtime uses exceptions and RTTI (FEXCore headers); the rest of Kyty builds without them.
	target_compile_options(kyty_emulator_fex PRIVATE -frtti -fexceptions)
	target_compile_definitions(kyty_emulator_fex PRIVATE KYTY_FEX_GUEST=1)
	# Test build: the guest fixtures of tests/fex and the hooks they drive.
	option(KYTY_FEX_CAPTURE_FIXTURE "Build the FEX guest fixtures into kyty_emulator_fex" OFF)
	if(KYTY_FEX_CAPTURE_FIXTURE)
		target_include_directories(kyty_emulator_fex PRIVATE "${KYTY_TESTS_DIR}/fex")
		target_compile_definitions(kyty_emulator_fex PRIVATE KYTY_FEX_CAPTURE_FIXTURE=1 KYTY_FEX_TEST_HOOKS=1)
	endif()
endif()

# The macOS x86_64 guest address space needs its .zerofill segments anchored
# by linker flags, or the kernel kills the binary on load (posix_spawn EIO).
function(configure_macos_guest_address_space target)
	if(APPLE AND (CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64" OR
			(NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")))
		target_sources(${target} PRIVATE "${KYTY_SOURCE_DIR}/kernel/macosGuestAddressSpace.cpp")
		target_compile_definitions(${target} PRIVATE KYTY_LINKED_GUEST_ADDRESS_SPACE=1)
		target_link_options(${target} PUBLIC
			-Wl,-ld_classic,-no_pie,-no_fixup_chains,-no_huge,-pagezero_size,0x40000,-segaddr,SYSTEM_MANAGED,0x40000,-segaddr,SYSTEM_RESERVED,0x7ffffc000,-segaddr,USER_AREA,0x7000000000,-image_base,0x700000000000)
	endif()
endfunction()

# kyty_emulator and its tests link one compiled copy of the emulator sources.
add_library(kyty_emulator_core OBJECT ${kyty_emulator_src})
target_link_libraries(kyty_emulator_core PUBLIC ${kyty_emulator_link_libraries})
target_include_directories(kyty_emulator_core PUBLIC ${inc_headers})
# The emulator sources throw and catch (refusals named as exceptions), as kyty_emulator_fex compiles them.
if((CLANG OR GCC) AND NOT KYTY_CLANG_CL)
	target_compile_options(kyty_emulator_core PRIVATE -fexceptions)
endif()
configure_macos_guest_address_space(kyty_emulator_core)

add_kyty_full_emulator_test(shader_cfg_tests "${KYTY_TESTS_DIR}/shaderCfgTests.cpp")

add_executable(push_descriptor_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PushDescriptorPolicyTests.cpp"
)
target_include_directories(push_descriptor_policy_tests PRIVATE ${inc_headers})
target_link_libraries(push_descriptor_policy_tests Vulkan::Headers)
if(APPLE)
	# Keeps device-address buffers alive until queued MoltenVK work completes (the game lost the device
	# otherwise). Needs a real Vulkan driver through SDL_VULKAN_LIBRARY, so it stays opt-in.
	add_executable(device_address_lifetime_gpu_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/DeviceAddressLifetimeGpuTests.cpp"
	)
	target_include_directories(device_address_lifetime_gpu_tests PRIVATE ${inc_headers})
	target_link_libraries(device_address_lifetime_gpu_tests Vulkan::Headers)
endif()

add_executable(device_fault_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/DeviceFaultTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/deviceFault.cpp"
)
target_include_directories(device_fault_tests PRIVATE ${inc_headers})
target_link_libraries(device_fault_tests Vulkan::Headers)
# Loses the GPU device on purpose (the driver resets the context), so it is opt-in.
option(KYTY_DEVICE_FAULT_GPU_TEST "Register the forced device-loss test of VK_EXT_device_fault" OFF)

add_executable(scalar_provenance_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ScalarProvenanceTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/gpu_format.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/ReadLaneElimination.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/ResourceMaterialization.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/SrtWalker.cpp"
)
target_link_libraries(scalar_provenance_tests fmt::fmt xbyak::xbyak)
target_include_directories(scalar_provenance_tests PRIVATE ${inc_headers})

add_executable(build_flags_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/BuildFlagsTests.cpp")
if(KYTY_TARGET_X86_64_V3)
	target_compile_definitions(build_flags_tests PRIVATE KYTY_EXPECT_X86_64_V3)
endif()

add_executable(texture_track_range_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/TextureTrackRangeTests.cpp")
target_include_directories(texture_track_range_tests PRIVATE ${inc_headers})
add_executable(texture_track_range_mutant_no_clamp_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/TextureTrackRangeTests.cpp")
target_include_directories(texture_track_range_mutant_no_clamp_tests PRIVATE ${inc_headers})
target_compile_definitions(texture_track_range_mutant_no_clamp_tests PRIVATE KYTY_TRACKEDGE_MUTANT_NO_CLAMP=1)

add_executable(page_manager_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PageManagerTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/pageManager.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/guestStacks.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/memTrackProf.cpp"
)
target_link_libraries(page_manager_tests common)
target_include_directories(page_manager_tests PRIVATE ${inc_headers})

add_executable(apr_preopen_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/AprPreopenTests.cpp")
target_link_libraries(apr_preopen_tests PRIVATE common)
target_include_directories(apr_preopen_tests PRIVATE ${inc_headers})

add_executable(driver_cache_policy_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/DriverCachePolicyTests.cpp")
target_link_libraries(driver_cache_policy_tests PRIVATE common)
target_include_directories(driver_cache_policy_tests PRIVATE ${inc_headers})

add_executable(archive_file_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ArchiveFileTests.cpp"
)
target_link_libraries(archive_file_tests common ZArchive::zarchive)
target_include_directories(archive_file_tests PRIVATE ${inc_headers})

add_executable(trophy_system_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/TrophySystemTests.cpp"
)
target_link_libraries(trophy_system_tests common Vulkan::Headers)
target_include_directories(trophy_system_tests PRIVATE ${inc_headers})

add_executable(avplayer_file_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AvPlayerFileTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(avplayer_file_tests common FFmpeg::ffmpeg ZArchive::zarchive)
target_include_directories(avplayer_file_tests PRIVATE ${inc_headers})

add_executable(vdecsw_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VdecswTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/videoDec2Decoder.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(vdecsw_tests common FFmpeg::ffmpeg)
target_include_directories(vdecsw_tests PRIVATE ${inc_headers})

add_executable(bit_array_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/BitArrayTests.cpp"
)
target_include_directories(bit_array_tests PRIVATE ${inc_headers})

add_executable(polygon_mode_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PolygonModeTests.cpp"
)
target_link_libraries(polygon_mode_tests common Vulkan::Headers fmt::fmt)
target_include_directories(polygon_mode_tests PRIVATE ${inc_headers})

add_executable(guest_printf_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GuestPrintfTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/guestPrintf.cpp"
)
target_link_libraries(guest_printf_tests common fmt::fmt)
target_include_directories(guest_printf_tests PRIVATE ${inc_headers})

add_executable(lru_cache_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/LruCacheTests.cpp"
)
target_include_directories(lru_cache_tests PRIVATE ${inc_headers})

add_executable(aliased_color_pass_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AliasedColorPassPolicyTests.cpp"
)
target_include_directories(aliased_color_pass_policy_tests PRIVATE ${inc_headers})

add_executable(buffer_cache_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/BufferCachePolicyTests.cpp"
)
target_link_libraries(buffer_cache_policy_tests common)
target_include_directories(buffer_cache_policy_tests PRIVATE ${inc_headers})

add_executable(dispatch_chain_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/DispatchChainPolicyTests.cpp"
)
target_include_directories(dispatch_chain_policy_tests PRIVATE ${inc_headers})

add_executable(stream_reuse_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/StreamReusePolicyTests.cpp"
)
target_include_directories(stream_reuse_policy_tests PRIVATE ${inc_headers})

add_executable(image_presence_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ImagePresenceTests.cpp"
)
target_include_directories(image_presence_tests PRIVATE ${inc_headers})

add_executable(adaptive_spin_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AdaptiveSpinTests.cpp"
)
target_include_directories(adaptive_spin_tests PRIVATE ${inc_headers})

add_executable(mip_stats_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/MipStatsPolicyTests.cpp"
)
target_include_directories(mip_stats_policy_tests PRIVATE ${inc_headers})

add_executable(unmap_wait_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/UnmapWaitPolicyTests.cpp"
)
target_include_directories(unmap_wait_policy_tests PRIVATE ${inc_headers})

add_executable(mesh_indirect_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/MeshIndirectPolicyTests.cpp"
)
target_include_directories(mesh_indirect_policy_tests PRIVATE ${inc_headers})

add_executable(image_heap_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ImageHeapPolicyTests.cpp"
)
target_link_libraries(image_heap_policy_tests common)
target_include_directories(image_heap_policy_tests PRIVATE ${inc_headers})

add_executable(cp_pending_writes_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/CpPendingWritesTests.cpp"
)
target_include_directories(cp_pending_writes_tests PRIVATE ${inc_headers})

add_executable(async_pipeline_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AsyncPipelinePolicyTests.cpp"
)
target_include_directories(async_pipeline_policy_tests PRIVATE ${inc_headers})

add_executable(tess_pretranslate_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/TessPretranslatePolicyTests.cpp"
)
target_include_directories(tess_pretranslate_policy_tests PRIVATE ${inc_headers})

add_executable(staging_memory_policy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/StagingMemoryPolicyTests.cpp"
)
target_link_libraries(staging_memory_policy_tests Vulkan::Headers)
target_include_directories(staging_memory_policy_tests PRIVATE ${inc_headers})

add_executable(eager_pages_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/EagerPagesTests.cpp")
target_link_libraries(eager_pages_tests fmt::fmt common)
target_include_directories(eager_pages_tests PRIVATE ${inc_headers})

add_executable(range_set_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/RangeSetTests.cpp")
target_link_libraries(range_set_tests fmt::fmt common)
target_include_directories(range_set_tests PRIVATE ${inc_headers})

add_executable(recorder_host_copy_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/RecorderHostCopyTests.cpp"
)
target_include_directories(recorder_host_copy_tests PRIVATE ${inc_headers})

add_executable(slot_vector_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SlotVectorTests.cpp"
)
target_include_directories(slot_vector_tests PRIVATE ${inc_headers})

add_executable(common_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/CommonTests.cpp")
target_link_libraries(common_tests common kyty_test_gtest)

add_executable(ime_dialog_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ImeDialogTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/imeCommon.cpp"
	"${KYTY_SOURCE_DIR}/libs/imeDialog.cpp"
)
target_include_directories(ime_dialog_tests PRIVATE ${inc_headers})

add_executable(ime_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ImeTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/ime.cpp"
	"${KYTY_SOURCE_DIR}/libs/imeCommon.cpp"
)
target_compile_definitions(ime_tests PRIVATE KYTY_IME_TESTS)
target_link_libraries(ime_tests common fmt::fmt)
target_include_directories(ime_tests PRIVATE ${inc_headers})

add_executable(memory_tracker_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/MemoryTrackerTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/pageManager.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/guestStacks.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/memTrackProf.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/memoryTracker.cpp"
)
target_link_libraries(memory_tracker_tests fmt::fmt common)
target_include_directories(memory_tracker_tests PRIVATE ${inc_headers})

add_executable(shader_vertex_metadata_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ShaderVertexMetadataTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/shaderVertexMetadata.cpp"
)
target_include_directories(shader_vertex_metadata_tests PRIVATE ${inc_headers})

add_executable(resource_materialization_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ResourceMaterializationTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/gpu_format.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/ResourceMaterialization.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/SrtWalker.cpp"
)
target_link_libraries(resource_materialization_tests fmt::fmt xbyak::xbyak)
target_include_directories(resource_materialization_tests PRIVATE ${inc_headers})

add_executable(resource_tracking_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ResourceTrackingTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/gpu_format.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/shaderPixelParameter.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/SrtWalker.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/ResourceTracking.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/ResourceMaterialization.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/ShaderInfoCollection.cpp"
)
target_link_libraries(resource_tracking_tests fmt::fmt xbyak::xbyak)
target_include_directories(resource_tracking_tests PRIVATE ${inc_headers})

add_executable(shader_optimization_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/ShaderOptimizationTests.cpp")
target_link_libraries(shader_optimization_tests fmt::fmt xbyak::xbyak)
target_include_directories(shader_optimization_tests PRIVATE ${inc_headers})

add_executable(movrel_pruning_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/MovRelPruningTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/Block.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/Type.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/Value.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/opcodes/ValueOpcodes.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/ir/passes/MovRelPruning.cpp"
)
target_link_libraries(movrel_pruning_tests common kyty_test_gtest)
target_include_directories(movrel_pruning_tests PRIVATE ${inc_headers})

add_executable(shader_structurize_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ShaderStructurizeTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/cfg/ShaderCFG.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/ExportOps.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/ImageOps.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/MemoryOps.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/ScalarAluOps.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/ShaderDecoder.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/recompiler/frontend/decode/VectorAluOps.cpp"
)
target_link_libraries(shader_structurize_tests common kyty_test_gtest)
target_include_directories(shader_structurize_tests PRIVATE ${inc_headers})

add_executable(audio_out2_port_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AudioOut2PortTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libAudio2.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(audio_out2_port_tests common fmt::fmt kyty_spatial_audio)
target_include_directories(audio_out2_port_tests PRIVATE ${inc_headers})

add_executable(audio_out_timing_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/AudioOutTimingTests.cpp")
target_link_libraries(audio_out_timing_tests common fmt::fmt SDL3::SDL3-static kyty_spatial_audio)
target_include_directories(audio_out_timing_tests PRIVATE ${inc_headers})
if(KYTY_FEX_GUEST)
	target_compile_definitions(audio_out_timing_tests PRIVATE KYTY_FEX_GUEST=1)
	target_compile_options(audio_out_timing_tests PRIVATE -fexceptions)
endif()

add_executable(ngs2_sampler_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/Ngs2SamplerTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/ngs2_reverb.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(ngs2_sampler_tests common fmt::fmt LibAtrac9)
target_include_directories(ngs2_sampler_tests PRIVATE ${inc_headers})

add_executable(ajm_resample_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AjmResampleTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(ajm_resample_tests common fmt::fmt FFmpeg::ffmpeg LibAtrac9 opus)
target_include_directories(ajm_resample_tests PRIVATE ${inc_headers})

add_executable(pad_haptics_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PadHapticsTests.cpp"
)
target_link_libraries(pad_haptics_tests common fmt::fmt SDL3::SDL3-static opus kyty_spatial_audio)
target_include_directories(pad_haptics_tests PRIVATE ${inc_headers})

add_executable(controller_settings_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ControllerSettingsTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/padVr.cpp"
)
target_link_libraries(controller_settings_tests common fmt::fmt SDL3::SDL3-static)
target_include_directories(controller_settings_tests PRIVATE ${inc_headers})

add_executable(host_input_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/HostInputTests.cpp")
target_link_libraries(host_input_tests common fmt::fmt SDL3::SDL3-static)
target_include_directories(host_input_tests PRIVATE ${inc_headers})

add_executable(wheel_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/WheelTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/window/wheel.cpp")
target_link_libraries(wheel_tests common fmt::fmt SDL3::SDL3-static)
target_include_directories(wheel_tests PRIVATE ${inc_headers})

# Opens a connected wheel through the KYTY_WHEEL code path; needs the device, so not a ctest case.
add_executable(wheel_check EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/WheelCheck.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/window/wheel.cpp")
target_link_libraries(wheel_check common fmt::fmt SDL3::SDL3-static)
target_include_directories(wheel_check PRIVATE ${inc_headers})

add_executable(usb_host_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/UsbHostTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/usbHost.cpp")
target_include_directories(usb_host_tests PRIVATE ${inc_headers})

# Reads a KYTY_USB_PASSTHRU device through the WinUSB backend; needs the device, so not a ctest case.
add_executable(usb_check EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/UsbCheck.cpp"
	"${KYTY_SOURCE_DIR}/libs/usbHost.cpp")
target_include_directories(usb_check PRIVATE ${inc_headers})
if (WIN32)
	target_link_libraries(usb_host_tests winusb setupapi cfgmgr32)
	target_link_libraries(usb_check winusb setupapi cfgmgr32)
endif()

add_executable(save_data_memory_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SaveDataMemoryTests.cpp"
)
target_link_libraries(save_data_memory_tests common fmt::fmt)
target_include_directories(save_data_memory_tests PRIVATE ${inc_headers})

add_executable(png_enc_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/PngEncTests.cpp")
target_link_libraries(png_enc_tests common fmt::fmt)
target_include_directories(png_enc_tests PRIVATE ${inc_headers})

add_executable(jpeg_dec_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/JpegDecTests.cpp")
target_link_libraries(jpeg_dec_tests common fmt::fmt)
target_include_directories(jpeg_dec_tests PRIVATE ${inc_headers})

add_executable(jpeg_enc_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/JpegEncTests.cpp")
target_link_libraries(jpeg_enc_tests common fmt::fmt)
target_include_directories(jpeg_enc_tests PRIVATE ${inc_headers})

add_executable(occlusion_queries_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/OcclusionQueriesTests.cpp")
target_link_libraries(occlusion_queries_tests common fmt::fmt Vulkan::Headers)
target_include_directories(occlusion_queries_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(command_scheduler_tests
	"${KYTY_TESTS_DIR}/CommandSchedulerTests.cpp")

add_executable(ces_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/CesTests.cpp")
target_link_libraries(ces_tests common fmt::fmt SDL3::SDL3-static)
target_include_directories(ces_tests PRIVATE ${inc_headers})

add_executable(rtc_format_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/RtcFormatTests.cpp")
target_link_libraries(rtc_format_tests common fmt::fmt)
target_include_directories(rtc_format_tests PRIVATE ${inc_headers})

add_executable(save_data_dialog_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SaveDataDialogTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/dialog.cpp"
)
target_link_libraries(save_data_dialog_tests common fmt::fmt)
target_include_directories(save_data_dialog_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(system_dialog_overlay_tests
	"${KYTY_TESTS_DIR}/SystemDialogOverlayTests.cpp")

add_kyty_full_emulator_test(http_uri_parse_tests
	"${KYTY_TESTS_DIR}/HttpUriParseTests.cpp")

add_kyty_full_emulator_test(http2_abort_request_tests
	"${KYTY_TESTS_DIR}/Http2AbortRequestTests.cpp")

add_executable(net_request_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NetRequestTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libHttp2.cpp"
	"${KYTY_SOURCE_DIR}/libs/libNpWebApi2.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(net_request_tests common kyty_test_gtest)
target_include_directories(net_request_tests PRIVATE ${inc_headers})

add_executable(rtc_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/RtcTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libRtc.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(rtc_tests common kyty_test_gtest)
target_include_directories(rtc_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(ajm_instance_tests "${KYTY_TESTS_DIR}/AjmInstanceTests.cpp")

add_executable(voice_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VoiceTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libVoice.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(voice_tests common kyty_test_gtest)
target_include_directories(voice_tests PRIVATE ${inc_headers})

add_executable(playgo_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PlayGoTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libPlayGo.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/systemContent.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(playgo_tests common nlohmann_json::nlohmann_json kyty_test_gtest)
target_include_directories(playgo_tests PRIVATE ${inc_headers})

add_executable(vr_tracker2_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VrTracker2Tests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libVrTracker2.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(vr_tracker2_tests common kyty_test_gtest)
target_include_directories(vr_tracker2_tests PRIVATE ${inc_headers})

# The test reads NotoSans-Regular.ttf, which this fork does not download: pass -DKYTY_NOTO_SANS_DIR.
if(KYTY_NOTO_SANS_DIR)
	add_executable(font_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/FontTests.cpp"
		"${KYTY_SOURCE_DIR}/libs/libFont.cpp"
		"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
		"${KYTY_SOURCE_DIR}/loader/timer.cpp")
	target_link_libraries(font_tests common SDL3::SDL3-static FFmpeg::ffmpeg kyty_test_gtest)
	target_include_directories(font_tests PRIVATE ${inc_headers})
	target_compile_definitions(font_tests PRIVATE KYTY_NOTO_SANS_DIR="${KYTY_NOTO_SANS_DIR}")
endif()

add_executable(hle_import_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/HleImportTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libJson2.cpp"
	"${KYTY_SOURCE_DIR}/libs/libTextToSpeech2.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(hle_import_tests common nlohmann_json::nlohmann_json kyty_test_gtest)
target_include_directories(hle_import_tests PRIVATE ${inc_headers})

add_executable(splash_animation_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/SplashAnimationTests.cpp")
target_link_libraries(splash_animation_tests kyty_test_gtest)
target_include_directories(splash_animation_tests PRIVATE ${inc_headers})

add_executable(event_queue_lifetime_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/EventQueueLifetimeTests.cpp"
	"${KYTY_SOURCE_DIR}/kernel/descriptors.cpp"
	"${KYTY_SOURCE_DIR}/kernel/eventQueue.cpp"
	"${KYTY_SOURCE_DIR}/kernel/syncTrace.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(event_queue_lifetime_tests common fmt::fmt)
target_include_directories(event_queue_lifetime_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(kernel_file_system_tests
	"${KYTY_TESTS_DIR}/KernelFileSystemTests.cpp")
add_kyty_full_emulator_test(pthread_sched_param_tests "${KYTY_TESTS_DIR}/PthreadSchedParamTests.cpp")
target_link_libraries(pthread_sched_param_tests ZArchive::zarchive)
add_test(NAME pthread_sched_param COMMAND $<TARGET_FILE:pthread_sched_param_tests>)
add_kyty_full_emulator_test(pthread_fpu_control_tests "${KYTY_TESTS_DIR}/PthreadFpuControlTests.cpp")
target_link_libraries(pthread_fpu_control_tests ZArchive::zarchive)
add_test(NAME pthread_fpu_control COMMAND $<TARGET_FILE:pthread_fpu_control_tests>)
target_link_libraries(kernel_file_system_tests ZArchive::zarchive)

add_kyty_full_emulator_test(kernel_module_info_tests "${KYTY_TESTS_DIR}/KernelModuleInfoTests.cpp")
target_link_libraries(kernel_module_info_tests kyty_test_gtest)
if(WIN32)
	add_kyty_full_emulator_test(signal_target_tests "${KYTY_TESTS_DIR}/SignalTargetTests.cpp")
	target_link_libraries(signal_target_tests kyty_test_gtest)
endif()

add_executable(sync_on_address_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SyncOnAddressTests.cpp"
	"${KYTY_SOURCE_DIR}/kernel/syncOnAddress.cpp"
)
target_link_libraries(sync_on_address_tests common)
target_include_directories(sync_on_address_tests PRIVATE ${inc_headers})

add_executable(guest_snprintf_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GuestSnprintfTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/guestPrintf.cpp"
)
target_link_libraries(guest_snprintf_tests common fmt::fmt)
target_include_directories(guest_snprintf_tests PRIVATE ${inc_headers})

add_executable(libc_stdio_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/LibcStdioTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libcStdio.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
)
target_link_libraries(libc_stdio_tests common fmt::fmt)
target_include_directories(libc_stdio_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(libc_registration_tests "${KYTY_TESTS_DIR}/LibcRegistrationTests.cpp")

add_executable(image_page_table_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ImagePageTableTests.cpp"
)
target_link_libraries(image_page_table_tests common fmt::fmt)
target_include_directories(image_page_table_tests PRIVATE ${inc_headers})

add_executable(refresh_prof_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/RefreshProfTests.cpp"
)
target_include_directories(refresh_prof_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(shader_recompiler_compute_tests "${KYTY_TESTS_DIR}/ShaderRecompilerComputeTests.cpp")

set(gpu_test_generated_dir "${PROJECT_BINARY_DIR}/gpu_test_shaders")
foreach(test_shader gpu_test_ms_depth gpu_test_ray_query)
	set(test_shader_spv "${gpu_test_generated_dir}/${test_shader}.spv")
	set(test_shader_header "${gpu_test_generated_dir}/${test_shader}_spv.h")
	string(TOUPPER "${test_shader}_SPV" test_shader_symbol)
	add_custom_command(
		OUTPUT "${test_shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_test_generated_dir}"
		COMMAND "${KYTY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 -Os
		        -o "${test_shader_spv}" "${gpu_tiler_shader_dir}/${test_shader}.comp"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${test_shader_spv}
		        -DOUTPUT=${test_shader_header} -DSYMBOL=${test_shader_symbol}
		        -P "${KYTY_SOURCE_DIR}/embed_spirv.cmake"
		DEPENDS "${gpu_tiler_shader_dir}/${test_shader}.comp"
		VERBATIM
	)
	target_sources(shader_recompiler_compute_tests PRIVATE "${test_shader_header}")
endforeach()

add_kyty_full_emulator_test(virtual_memory_allocation_tests "${KYTY_TESTS_DIR}/VirtualMemoryAllocationTests.cpp"
	${kyty_emulator_src})
add_executable(gpu_blit_shader_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GpuBlitShaderTests.cpp"
	"${gpu_blit_generated_dir}/gpu_mesh_indirect_spv.h")
target_link_libraries(gpu_blit_shader_tests Vulkan::Headers)
target_include_directories(gpu_blit_shader_tests PRIVATE ${inc_headers})

# GoogleTest from the fmt submodule, for upstream tests written against gtest.
add_library(kyty_test_gtest STATIC EXCLUDE_FROM_ALL
	"${KYTY_THIRD_PARTY_DIR}/fmt/test/gtest/gmock-gtest-all.cc")
target_include_directories(kyty_test_gtest PUBLIC "${KYTY_THIRD_PARTY_DIR}/fmt/test/gtest")
target_sources(virtual_memory_allocation_tests PRIVATE "${KYTY_TESTS_DIR}/TrinityTests.cpp")
target_link_libraries(virtual_memory_allocation_tests kyty_test_gtest)

add_executable(dlss_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/DlssTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/upscaler/dlss.cpp")
target_link_libraries(dlss_tests common Vulkan::Headers SDL3::SDL3-static kyty_test_gtest)
target_include_directories(dlss_tests PRIVATE ${inc_headers})

if (WIN32)
	add_executable(fsr_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/FsrTests.cpp"
		"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/upscaler/dlss.cpp"
		"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/upscaler/fsr.cpp")
	target_link_libraries(fsr_tests common Vulkan::Headers SDL3::SDL3-static kyty_test_gtest)
	target_include_directories(fsr_tests PRIVATE ${inc_headers})
endif()

add_executable(psml_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PsmlTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libPsml.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(psml_tests common kyty_test_gtest)
target_include_directories(psml_tests PRIVATE ${inc_headers})
target_compile_definitions(virtual_memory_allocation_tests PRIVATE
	KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS=1)

add_kyty_full_emulator_test(net_resolver_tests "${KYTY_TESTS_DIR}/NetResolverTests.cpp")
target_link_libraries(net_resolver_tests kyty_test_gtest)

add_kyty_full_emulator_test(agc_tests "${KYTY_TESTS_DIR}/AgcTests.cpp")
target_link_libraries(agc_tests kyty_test_gtest)

add_kyty_full_emulator_test(kernel_thread_tests "${KYTY_TESTS_DIR}/KernelThreadTests.cpp")
target_link_libraries(kernel_thread_tests kyty_test_gtest)

add_kyty_full_emulator_test(kernel_event_flag_tests "${KYTY_TESTS_DIR}/KernelEventFlagTests.cpp")
target_sources(kernel_event_flag_tests PRIVATE "${KYTY_TESTS_DIR}/KernelSemaphoreTests.cpp")
target_link_libraries(kernel_event_flag_tests kyty_test_gtest)

add_kyty_full_emulator_test(video_dec2_tests "${KYTY_TESTS_DIR}/VideoDec2Tests.cpp")
target_link_libraries(video_dec2_tests kyty_test_gtest)

add_kyty_full_emulator_test(user_service_tests "${KYTY_TESTS_DIR}/UserServiceTests.cpp")
target_link_libraries(user_service_tests kyty_test_gtest)
target_sources(user_service_tests PRIVATE "${KYTY_TESTS_DIR}/TimeZoneTests.cpp")

# These tests use exceptions.
if(NOT KYTY_CLANG_CL)
	foreach(kyty_exception_test scalar_provenance_tests resource_tracking_tests shader_optimization_tests avplayer_file_tests
			virtual_memory_allocation_tests shader_recompiler_compute_tests)
		target_compile_options(${kyty_exception_test} PRIVATE -fexceptions)
	endforeach()
endif()

if(BUILD_TESTING)
	add_test(NAME emulator_user_name_cli
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --user-name 1234567890123456)
	add_test(NAME emulator_user_name_too_long
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --user-name 12345678901234567)
	set_tests_properties(emulator_user_name_too_long PROPERTIES WILL_FAIL TRUE)
	add_test(NAME emulator_present_mode_cli
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --present-mode Immediate)
	add_test(NAME emulator_present_mode_invalid
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --present-mode Invalid)
	set_tests_properties(emulator_present_mode_invalid PROPERTIES WILL_FAIL TRUE)
	add_test(NAME emulator_output_resolution_cli
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --output-resolution fhd)
	add_test(NAME emulator_output_resolution_invalid
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --output-resolution 720p)
	set_tests_properties(emulator_output_resolution_invalid PROPERTIES WILL_FAIL TRUE)
	add_test(NAME ime_dialog COMMAND $<TARGET_FILE:ime_dialog_tests>)
	add_test(NAME ime COMMAND $<TARGET_FILE:ime_tests>)
	add_test(NAME net_resolver COMMAND $<TARGET_FILE:net_resolver_tests>)
	add_test(NAME agc COMMAND $<TARGET_FILE:agc_tests>)
	add_test(NAME shader_cfg COMMAND $<TARGET_FILE:shader_cfg_tests>)
	add_test(NAME gpu_blit_shaders COMMAND $<TARGET_FILE:gpu_blit_shader_tests>)
	add_test(NAME fatal_check_retires_speculative_thread COMMAND $<TARGET_FILE:shader_cfg_tests> --fatal-retire-only)
	if(APPLE)
		set(mad_default_rounding product)
	else()
		set(mad_default_rounding separate)
	endif()
	add_test(NAME shader_mad_rounding_default COMMAND ${CMAKE_COMMAND} -E env --unset=KYTY_MAD_SEPARATE_ROUNDING $<TARGET_FILE:shader_cfg_tests> --mad-rounding-only ${mad_default_rounding})
	add_test(NAME shader_mad_rounding_fused COMMAND ${CMAKE_COMMAND} -E env KYTY_MAD_SEPARATE_ROUNDING=0 $<TARGET_FILE:shader_cfg_tests> --mad-rounding-only fused)
	add_test(NAME shader_mad_rounding_separate COMMAND ${CMAKE_COMMAND} -E env KYTY_MAD_SEPARATE_ROUNDING=1 $<TARGET_FILE:shader_cfg_tests> --mad-rounding-only separate)
	add_test(NAME shader_mad_rounding_product COMMAND ${CMAKE_COMMAND} -E env KYTY_MAD_SEPARATE_ROUNDING=2 $<TARGET_FILE:shader_cfg_tests> --mad-rounding-only product)
	add_test(NAME shader_mad_rounding_invalid COMMAND ${CMAKE_COMMAND} -E env KYTY_MAD_SEPARATE_ROUNDING=invalid $<TARGET_FILE:shader_cfg_tests> --mad-rounding-only ${mad_default_rounding})
	add_test(NAME shader_draw_lookup_memo COMMAND ${CMAKE_COMMAND} -E env KYTY_DRAW_LOOKUP_MEMO=1 $<TARGET_FILE:shader_cfg_tests> --draw-lookup-memo-only)
	add_test(NAME push_descriptor_policy COMMAND $<TARGET_FILE:push_descriptor_policy_tests>)
	add_test(NAME device_fault COMMAND $<TARGET_FILE:device_fault_tests>)
	if(KYTY_DEVICE_FAULT_GPU_TEST)
		add_test(NAME device_fault_gpu COMMAND $<TARGET_FILE:device_fault_tests> --force-device-lost)
		set_tests_properties(device_fault_gpu PROPERTIES SKIP_RETURN_CODE 2)
	endif()
	add_test(NAME scalar_provenance COMMAND $<TARGET_FILE:scalar_provenance_tests>)
	add_test(NAME image_page_table COMMAND $<TARGET_FILE:image_page_table_tests>)
	add_test(NAME refresh_prof COMMAND $<TARGET_FILE:refresh_prof_tests>)
	add_test(NAME memory_tracker COMMAND $<TARGET_FILE:memory_tracker_tests>)
	add_test(NAME eager_pages COMMAND $<TARGET_FILE:eager_pages_tests>)
	add_test(NAME range_set COMMAND $<TARGET_FILE:range_set_tests>)
	add_test(NAME page_manager COMMAND $<TARGET_FILE:page_manager_tests>)
	add_test(NAME texture_track_range COMMAND $<TARGET_FILE:texture_track_range_tests>)
	add_test(NAME texture_track_range_mutant_no_clamp
	         COMMAND $<TARGET_FILE:texture_track_range_mutant_no_clamp_tests>)
	set_tests_properties(texture_track_range_mutant_no_clamp PROPERTIES WILL_FAIL TRUE)
	add_test(NAME build_flags COMMAND $<TARGET_FILE:build_flags_tests>)
	add_test(NAME driver_cache_policy COMMAND $<TARGET_FILE:driver_cache_policy_tests>)
	add_test(NAME apr_preopen COMMAND $<TARGET_FILE:apr_preopen_tests>)
	add_test(NAME archive_file COMMAND $<TARGET_FILE:archive_file_tests>)
	add_test(NAME trophy_system COMMAND $<TARGET_FILE:trophy_system_tests>)
	add_test(NAME avplayer_file COMMAND $<TARGET_FILE:avplayer_file_tests>)
	add_test(NAME vdecsw COMMAND $<TARGET_FILE:vdecsw_tests>)
	add_test(NAME bit_array COMMAND $<TARGET_FILE:bit_array_tests>)
	add_test(NAME guest_printf COMMAND ${CMAKE_COMMAND} -E env KYTY_GUEST_STDOUT=1
		$<TARGET_FILE:guest_printf_tests> enabled)
	add_test(NAME guest_printf_disabled COMMAND ${CMAKE_COMMAND} -E env KYTY_GUEST_STDOUT=0
		$<TARGET_FILE:guest_printf_tests> disabled)
	add_test(NAME guest_printf_default COMMAND ${CMAKE_COMMAND} -E env --unset=KYTY_GUEST_STDOUT
		$<TARGET_FILE:guest_printf_tests> disabled)
	add_test(NAME guest_printf_invalid COMMAND ${CMAKE_COMMAND} -E env KYTY_GUEST_STDOUT=true
		$<TARGET_FILE:guest_printf_tests> disabled)
	add_test(NAME lru_cache COMMAND $<TARGET_FILE:lru_cache_tests>)
	add_test(NAME polygon_mode COMMAND $<TARGET_FILE:polygon_mode_tests>)
	add_test(NAME common COMMAND $<TARGET_FILE:common_tests>)
	add_test(NAME shader_vertex_metadata COMMAND $<TARGET_FILE:shader_vertex_metadata_tests>)
	add_test(NAME resource_materialization COMMAND $<TARGET_FILE:resource_materialization_tests>)
	add_test(NAME resource_tracking COMMAND $<TARGET_FILE:resource_tracking_tests>)
	add_test(NAME shader_optimization COMMAND $<TARGET_FILE:shader_optimization_tests>)
	# These count the walker's guest reads: KYTY_SRT_WALK_REUSE validation would add reads.
	set_tests_properties(shader_cfg resource_materialization resource_tracking PROPERTIES
	                     ENVIRONMENT "KYTY_SRT_WALK_REUSE=0")
	add_test(NAME srt_random_walkers COMMAND ${CMAKE_COMMAND} -E env KYTY_SRT_INLINE_THUNKS=2 $<TARGET_FILE:resource_materialization_tests> --random-walkers)
	add_test(NAME srt_walk_reuse COMMAND ${CMAKE_COMMAND} -E env KYTY_SRT_WALK_REUSE=1 $<TARGET_FILE:resource_tracking_tests> --walk-reuse-only)
	add_test(NAME aliased_color_pass_policy COMMAND $<TARGET_FILE:aliased_color_pass_policy_tests>)
	add_test(NAME buffer_cache_policy COMMAND $<TARGET_FILE:buffer_cache_policy_tests>)
	add_test(NAME dispatch_chain_policy COMMAND $<TARGET_FILE:dispatch_chain_policy_tests>)
	add_test(NAME stream_reuse_policy COMMAND $<TARGET_FILE:stream_reuse_policy_tests>)
	add_test(NAME image_presence COMMAND $<TARGET_FILE:image_presence_tests>)
	add_test(NAME adaptive_spin COMMAND $<TARGET_FILE:adaptive_spin_tests>)
	add_test(NAME mip_stats_policy COMMAND $<TARGET_FILE:mip_stats_policy_tests>)
	add_test(NAME unmap_wait_policy COMMAND $<TARGET_FILE:unmap_wait_policy_tests>)
	add_test(NAME mesh_indirect_policy COMMAND $<TARGET_FILE:mesh_indirect_policy_tests>)
	add_test(NAME image_heap_policy COMMAND $<TARGET_FILE:image_heap_policy_tests>)
	add_test(NAME async_pipeline_policy COMMAND $<TARGET_FILE:async_pipeline_policy_tests>)
	add_test(NAME cp_pending_writes COMMAND $<TARGET_FILE:cp_pending_writes_tests>)
	add_test(NAME tess_pretranslate_policy COMMAND $<TARGET_FILE:tess_pretranslate_policy_tests>)
	add_test(NAME staging_memory_policy COMMAND $<TARGET_FILE:staging_memory_policy_tests>)
	add_test(NAME recorder_host_copy COMMAND $<TARGET_FILE:recorder_host_copy_tests>)
	add_test(NAME aliased_mrt COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --aliased-mrt-only)
	add_test(NAME aliased_mrt_passes COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --aliased-mrt-passes-only)
	add_test(NAME aliased_mrt_incompatible COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --aliased-mrt-incompatible-only)
	set_tests_properties(aliased_mrt_incompatible PROPERTIES PASS_REGULAR_EXPRESSION "per-target passes: P4 ")
	add_test(NAME aliased_mrt_passes_side_effect COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --aliased-mrt-passes-side-effect-only)
	set_tests_properties(aliased_mrt_passes_side_effect PROPERTIES PASS_REGULAR_EXPRESSION "per-target passes: V3 ")
	add_test(NAME event_queue_lifetime COMMAND $<TARGET_FILE:event_queue_lifetime_tests>)
	add_test(NAME kernel_file_system COMMAND $<TARGET_FILE:kernel_file_system_tests>)
	# Host calls on closed or unmapped game memory: no GPU needed, so GitHub runs them.
	add_test(NAME kernel_guest_pointers COMMAND $<TARGET_FILE:kernel_file_system_tests> --guest-pointers-only)
	# The excluded test expects dlsym to refuse an encoded name, which it has always accepted.
	add_test(NAME kernel_module_info COMMAND $<TARGET_FILE:kernel_module_info_tests>
		--gtest_filter=-RuntimeLinker.BindsImportsByNidLibraryAndModuleName)
	add_test(NAME sync_on_address COMMAND $<TARGET_FILE:sync_on_address_tests>)
	add_test(NAME guest_snprintf COMMAND $<TARGET_FILE:guest_snprintf_tests>)
	add_test(NAME libc_stdio COMMAND $<TARGET_FILE:libc_stdio_tests>)
	set_tests_properties(libc_stdio PROPERTIES TIMEOUT 60)
	add_test(NAME libc_registration COMMAND $<TARGET_FILE:libc_registration_tests>)
	add_test(NAME audio_out2_port COMMAND $<TARGET_FILE:audio_out2_port_tests>)
	add_test(NAME audio_out_timing COMMAND $<TARGET_FILE:audio_out_timing_tests>)
	add_test(NAME ngs2_sampler COMMAND $<TARGET_FILE:ngs2_sampler_tests>)
	add_test(NAME ajm_resample COMMAND $<TARGET_FILE:ajm_resample_tests>)
	add_test(NAME ajm_instance COMMAND $<TARGET_FILE:ajm_instance_tests>)
	add_test(NAME pad_haptics COMMAND $<TARGET_FILE:pad_haptics_tests>)
	add_test(NAME controller_settings COMMAND $<TARGET_FILE:controller_settings_tests>)
	add_test(NAME host_input COMMAND $<TARGET_FILE:host_input_tests>)
	add_test(NAME host_input_touch_pad_swipes COMMAND $<TARGET_FILE:host_input_tests> --touch-pad-swipes)
	add_test(NAME wheel COMMAND $<TARGET_FILE:wheel_tests>)
	add_test(NAME usb_host COMMAND $<TARGET_FILE:usb_host_tests>)
	add_test(NAME save_data_memory COMMAND $<TARGET_FILE:save_data_memory_tests>)
	add_test(NAME png_enc COMMAND $<TARGET_FILE:png_enc_tests>)
	add_test(NAME jpeg_dec COMMAND $<TARGET_FILE:jpeg_dec_tests>)
	add_test(NAME jpeg_enc COMMAND $<TARGET_FILE:jpeg_enc_tests>)
	add_test(NAME occlusion_queries COMMAND $<TARGET_FILE:occlusion_queries_tests>)
	add_test(NAME command_scheduler COMMAND $<TARGET_FILE:command_scheduler_tests>)
	add_test(NAME ces COMMAND $<TARGET_FILE:ces_tests>)
	add_test(NAME rtc_format COMMAND $<TARGET_FILE:rtc_format_tests>)
	add_test(NAME save_data_dialog COMMAND $<TARGET_FILE:save_data_dialog_tests>)
	add_test(NAME system_dialog_overlay COMMAND $<TARGET_FILE:system_dialog_overlay_tests>)
	# 77: no Vulkan device to draw with.
	set_tests_properties(system_dialog_overlay PROPERTIES SKIP_RETURN_CODE 77)
	add_test(NAME http_uri_parse COMMAND $<TARGET_FILE:http_uri_parse_tests>)
	add_test(NAME http2_abort_request COMMAND $<TARGET_FILE:http2_abort_request_tests>)
	add_test(NAME net_request COMMAND $<TARGET_FILE:net_request_tests>)
	add_test(NAME rtc COMMAND $<TARGET_FILE:rtc_tests>)
	add_test(NAME voice COMMAND $<TARGET_FILE:voice_tests>)
	add_test(NAME playgo COMMAND $<TARGET_FILE:playgo_tests>)
	add_test(NAME vr_tracker2 COMMAND $<TARGET_FILE:vr_tracker2_tests>)
	add_test(NAME hle_import COMMAND $<TARGET_FILE:hle_import_tests>)
	add_test(NAME kernel_event_flag COMMAND $<TARGET_FILE:kernel_event_flag_tests>)
	add_test(NAME user_service COMMAND $<TARGET_FILE:user_service_tests>)
	add_test(NAME shader_recompiler_compute COMMAND $<TARGET_FILE:shader_recompiler_compute_tests>)
	# Its buffer-cache GC cases set the memory thresholds themselves (see buffer_cache_dirty_gc).
	set_tests_properties(shader_recompiler_compute PROPERTIES ENVIRONMENT KYTY_BUFFER_IDLE_FRAMES=0)
	add_test(NAME shader_recompiler_mad_f32 COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --mad-f32-only)
	add_test(NAME shader_recompiler_runtime_records_store COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --runtime-records-store-only)
	add_test(NAME shader_recompiler_movrel COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --movrel-only)
	add_test(NAME shader_recompiler_movrel_array COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --movrel-only)
	add_test(NAME shader_recompiler_dpp_row_xor COMMAND ${CMAKE_COMMAND} -E env KYTY_DPP_ROW_XOR=1 $<TARGET_FILE:shader_recompiler_compute_tests> --dpp-row-only)
	add_test(NAME shader_recompiler_dpp_row_xor_off COMMAND ${CMAKE_COMMAND} -E env KYTY_DPP_ROW_XOR=0 $<TARGET_FILE:shader_recompiler_compute_tests> --dpp-row-only)
	add_test(NAME shader_recompiler_dpp_quad_ops COMMAND ${CMAKE_COMMAND} -E env KYTY_DPP_QUAD_OPS=1 $<TARGET_FILE:shader_recompiler_compute_tests> --dpp-quad-only)
	add_test(NAME shader_recompiler_dpp_quad_ops_off COMMAND ${CMAKE_COMMAND} -E env KYTY_DPP_QUAD_OPS=0 $<TARGET_FILE:shader_recompiler_compute_tests> --dpp-quad-only)
	add_test(NAME shader_recompiler_nonwritable COMMAND ${CMAKE_COMMAND} -E env KYTY_SPV_NONWRITABLE=1 $<TARGET_FILE:shader_recompiler_compute_tests> --nonwritable-only)
	add_test(NAME shader_recompiler_nonwritable_off COMMAND ${CMAKE_COMMAND} -E env KYTY_SPV_NONWRITABLE=0 $<TARGET_FILE:shader_recompiler_compute_tests> --nonwritable-only)
	add_test(NAME shader_recompiler_flat_page_once COMMAND ${CMAKE_COMMAND} -E env KYTY_FLAT_PAGE_ONCE=1 $<TARGET_FILE:shader_recompiler_compute_tests> --flat-page-once-only)
	add_test(NAME shader_recompiler_flat_page_once_off COMMAND ${CMAKE_COMMAND} -E env KYTY_FLAT_PAGE_ONCE=0 $<TARGET_FILE:shader_recompiler_compute_tests> --flat-page-once-only)
	add_test(NAME shader_recompiler_atomic_barrier COMMAND ${CMAKE_COMMAND} -E env KYTY_PS_ATOMIC_BARRIER=1 $<TARGET_FILE:shader_recompiler_compute_tests> --atomic-barrier-only)
	add_test(NAME shader_recompiler_atomic_barrier_off COMMAND ${CMAKE_COMMAND} -E env KYTY_PS_ATOMIC_BARRIER=0 $<TARGET_FILE:shader_recompiler_compute_tests> --atomic-barrier-only)
	set_tests_properties(shader_recompiler_movrel_array PROPERTIES ENVIRONMENT KYTY_MOVREL_ARRAY=1)
	add_test(NAME shader_recompiler_exec_select_forward COMMAND ${CMAKE_COMMAND} -E env KYTY_EXEC_SELECT_DEMAND=0 $<TARGET_FILE:shader_recompiler_compute_tests> --exec-select-forward-only)
	add_test(NAME shader_recompiler_exec_branches COMMAND ${CMAKE_COMMAND} -E env KYTY_EXEC_BRANCHES=1 $<TARGET_FILE:shader_recompiler_compute_tests> --exec-branches-only)
	add_test(NAME shader_recompiler_exec_branches_off COMMAND ${CMAKE_COMMAND} -E env KYTY_EXEC_BRANCHES=0 $<TARGET_FILE:shader_recompiler_compute_tests> --exec-branches-only)
	add_test(NAME shader_recompiler_exec_select_demand COMMAND ${CMAKE_COMMAND} -E env KYTY_EXEC_SELECT_DEMAND=1 $<TARGET_FILE:shader_recompiler_compute_tests> --exec-select-forward-only)
	add_test(NAME shader_recompiler_lane_slots COMMAND ${CMAKE_COMMAND} -E env KYTY_SHADER_OPT_LANE_SLOTS=0 $<TARGET_FILE:shader_recompiler_compute_tests> --lane-slots-only)
	add_test(NAME shader_recompiler_lane_slots_on COMMAND ${CMAKE_COMMAND} -E env KYTY_SHADER_OPT_LANE_SLOTS=1 $<TARGET_FILE:shader_recompiler_compute_tests> --lane-slots-only)
	add_test(NAME shader_recompiler_const_read_alias COMMAND ${CMAKE_COMMAND} -E env KYTY_CONST_READ_ALIAS=1 $<TARGET_FILE:shader_recompiler_compute_tests> --const-read-alias-only)
	add_test(NAME shader_recompiler_const_read_alias_off COMMAND ${CMAKE_COMMAND} -E env KYTY_CONST_READ_ALIAS=0 $<TARGET_FILE:shader_recompiler_compute_tests> --const-read-alias-only)
	add_test(NAME shader_recompiler_compare_select_fold COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --compare-select-fold-only)
	add_test(NAME shader_recompiler_mad_f32_spirv COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --mad-f32-spirv-only)
	add_test(NAME shader_recompiler_mad_f32_product COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --mad-f32-product-only)
	add_test(NAME shader_recompiler_mad_f32_product_spirv COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --mad-f32-product-spirv-only)
	add_test(NAME shader_recompiler_mad32x16 COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --fork-correctness-only mad32x16)
	add_test(NAME shader_recompiler_negative_offset COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --fork-correctness-only negative-offset)
	add_test(NAME shader_recompiler_div_f32 COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --fork-correctness-only div-f32)
	add_test(NAME shader_recompiler_ds_minmax COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --fork-correctness-only ds-minmax)
	add_test(NAME shader_recompiler_hw_rcp COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --hw-table-only rcp)
	add_test(NAME shader_recompiler_f16_store_rtz COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-float16-store-only)
	set_tests_properties(shader_recompiler_f16_store_rtz PROPERTIES ENVIRONMENT KYTY_F16_STORE_RTZ=1)
	add_test(NAME shader_recompiler_hw_sincos COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --hw-table-only sincos)
	add_test(NAME shader_recompiler_omod_negative_zero COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --fork-correctness-only omod-negative-zero)
	add_test(NAME host_gpu_clock COMMAND ${CMAKE_COMMAND} -E env KYTY_GPU_CLOCK=host KYTY_EOP_AT_GPU=1 $<TARGET_FILE:shader_recompiler_compute_tests> --host-gpu-clock-only)
	add_test(NAME shader_recompiler_helper_quad
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --ds-append-helper-quad-only)
	add_test(NAME shader_recompiler_tessellation
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --tessellation-only)
	add_test(NAME shader_recompiler_float_min_max
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --float-min-max-only)
	add_test(NAME shader_recompiler_storage_bounds
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --storage-bounds-only)
	add_test(NAME shader_recompiler_dpp
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --dpp-only)
	add_test(NAME shader_recompiler_relaxed_float
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --relaxed-float-only)
	add_test(NAME shader_recompiler_vop3_conversions
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --vop3-conversions-only)
	add_test(NAME shader_recompiler_f16_rounding
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --f16-rounding-only)
	add_test(NAME shader_recompiler_f16_native
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --f16-native-only)
	add_test(NAME shader_recompiler_quadmask
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --quadmask-only)
	add_test(NAME shader_recompiler_integer16_ternary
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --integer16-ternary-only)
	add_test(NAME shader_recompiler_mad_u16
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --mad-u16-only)
	add_test(NAME shader_recompiler_mul_hi24
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --mul-hi24-only)
	add_test(NAME shader_recompiler_alignbyte
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --alignbyte-only)
	add_test(NAME shader_recompiler_buffer_format_store
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-format-store-only)
	add_test(NAME graphics_pipeline_rasterization
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --polygon-mode-only)
	# Skipped where the device lacks a production rasterization feature (the harness names it).
	set_tests_properties(graphics_pipeline_rasterization PROPERTIES SKIP_RETURN_CODE 77)
	add_test(NAME graphics_depth_attachment_feedback
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --sampled-depth-resource-only)
	set_tests_properties(graphics_depth_attachment_feedback PROPERTIES SKIP_RETURN_CODE 77)
	add_test(NAME shader_recompiler_sampler_modes
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --sampler-border-only)
	add_test(NAME shader_recompiler_depth_compare_color
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --depth-compare-color-only)
	add_test(NAME shader_store
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --shader-store-only)
	add_test(NAME shader_store_key
		COMMAND ${CMAKE_COMMAND} "-DSCRIPT=${KYTY_SOURCE_DIR}/shader_store_key.cmake"
		        "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/shader_store_key_test" -P "${KYTY_TESTS_DIR}/ShaderStoreKeyTests.cmake")
	add_test(NAME graphics_draw_offsets
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --draw-offset-only)
	add_test(NAME graphics_draw_storage_join
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --draw-storage-join-only)
	set_tests_properties(graphics_draw_storage_join PROPERTIES SKIP_RETURN_CODE 77)
	add_test(NAME graphics_draw_index_storage_join
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --draw-index-storage-join-only)
	set_tests_properties(graphics_draw_index_storage_join PROPERTIES SKIP_RETURN_CODE 77)
	add_test(NAME graphics_partial_cp_copy
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --partial-cp-copy-only)
	add_test(NAME graphics_small_formatted_image_sync
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --small-formatted-image-sync-only)
	add_test(NAME virtual_memory_allocation
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests>)
	# The same with the views found by walking all of them, then with both searches compared.
	foreach(view_index 0 2)
		add_test(NAME virtual_memory_allocation_view_index_${view_index}
			COMMAND $<TARGET_FILE:virtual_memory_allocation_tests>)
		set_tests_properties(virtual_memory_allocation_view_index_${view_index} PROPERTIES
			ENVIRONMENT "KYTY_VIEW_INDEX=${view_index};KYTY_SIGNAL_ON_TARGET=0")
	endforeach()
	# Windows commits the whole guest memory (12.5 GiB) in each process: one of the three at a time.
	set_tests_properties(virtual_memory_allocation virtual_memory_allocation_view_index_0
		virtual_memory_allocation_view_index_2 PROPERTIES RESOURCE_LOCK virtual_memory_allocation)
	add_test(NAME trinity_mode
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests> --trinity-only)
	add_test(NAME psml COMMAND $<TARGET_FILE:psml_tests>)
	add_test(NAME pssr COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --pssr-only)
	add_test(NAME guest_red_zone_patcher
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests> --red-zone-patcher-only)
	if(WIN32)
		add_test(NAME guest_stack_debug_print
			COMMAND $<TARGET_FILE:virtual_memory_allocation_tests> --guest-stack-debug-print-only)
	endif()
	add_test(NAME command_scheduler_timeline
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --scheduler-only)
	add_test(NAME command_scheduler_runtime
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --scheduler-runtime-only)
	add_test(NAME submission_release
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --submission-release-only)
	add_test(NAME buffer_cache_device_address_retire
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-cache-retire-only)
	set_tests_properties(buffer_cache_device_address_retire PROPERTIES
		ENVIRONMENT "MTL_DEBUG_LAYER=1;MTL_DEBUG_LAYER_ERROR_MODE=assert"
		PASS_REGULAR_EXPRESSION "BufferCacheDeviceAddressRetire +ok"
		# Drivers whose release policy keeps per-use retire ticks have nothing to check here.
		SKIP_REGULAR_EXPRESSION "BufferCacheDeviceAddressRetire +skipped")
	add_test(NAME stream_buffer_ring
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --stream-buffer-only)
	add_test(NAME gpu_command_lane
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-command-lane-only)
	# KYTY_WRITTEN_SYNC_DEFER through the packet loop; the "off" run is the reference for its bytes.
	add_test(NAME written_sync_defer
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --written-sync-defer-only)
	add_test(NAME written_sync_defer_off
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --written-sync-defer-only)
	set_tests_properties(written_sync_defer_off PROPERTIES ENVIRONMENT "KYTY_WRITTEN_SYNC_DEFER=0")
	set_tests_properties(written_sync_defer written_sync_defer_off PROPERTIES
		SKIP_REGULAR_EXPRESSION "WrittenSyncDeferral +skipped")
	add_test(NAME wait_until_safe_for_rendering
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --wait-until-safe-for-rendering-only)
	add_test(NAME gpu_markers
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-markers-only)
	add_test(NAME gpu_markers_off
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-markers-only)
	# A made-up device-lost result, never a real loss: the report must come out before the exit.
	add_test(NAME gpu_markers_loss
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-markers-loss-only)
	set_tests_properties(gpu_markers gpu_markers_loss PROPERTIES
		ENVIRONMENT "KYTY_GPU_MARKERS=1"
		SKIP_REGULAR_EXPRESSION "GpuMarkers +skipped")
	set_tests_properties(gpu_markers_loss PROPERTIES
		PASS_REGULAR_EXPRESSION "ok before the loss.*GPU markers, rendering.*long fill.*simulated loss failed")
	add_test(NAME pm4_flip
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --flip-only)
	add_test(NAME video_out_flip_rate
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --flip-rate-only)
	add_test(NAME video_out_array_layer
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --present-array-layer-only)
	add_test(NAME pm4_reset_queue
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --reset-queue-only)
	add_test(NAME image_upload_and_release
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-upload-only)
	add_test(NAME image_allocation_pressure
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-allocation-pressure-only)
	add_test(NAME video_out_hdr10_to_sdr
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --video-out-only)
	add_test(NAME depth_bits
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --depth-bits-only)
	add_test(NAME srgb_texture
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --srgb-texture-only)
	add_test(NAME unmapped_texture
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --unmapped-texture-only)
	add_test(NAME unmapped_texture_no_null_descriptor
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --unmapped-texture-no-null-only)
	add_test(NAME ps_pos_fixed_pt
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --ps-pos-fixed-pt-only)
	add_test(NAME resolve_inplace_new_context
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --resolve-inplace-only)
	set_tests_properties(resolve_inplace_new_context PROPERTIES ENVIRONMENT KYTY_RESOLVE_INPLACE=1)
	add_test(NAME texture_slot_memo
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --texture-slot-memo-only)
	set_tests_properties(texture_slot_memo PROPERTIES ENVIRONMENT KYTY_TEXTURE_SLOT_MEMO=1)
	add_test(NAME texture_prepass
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --texture-prepass-only)
	set_tests_properties(texture_prepass PROPERTIES
		ENVIRONMENT "KYTY_TEXTURE_PREPASS=1;KYTY_RESOLVE_INPLACE=2;KYTY_PERF_STATS=1")
	add_test(NAME msaa_storage
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --msaa-storage-only)
	add_test(NAME gpu_capture_replay
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-capture-replay-only)
	add_test(NAME gpu_capture_replay_loop
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-capture-replay-loop-only)
	# Local game captures in KYTY_GPU_REPLAY_DIR (never committed); where it is unset, generated synthetic
	# captures (a replayable one and one with an unmappable range) take the same file path.
	add_test(NAME gpu_capture_replay_local
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-replay-dir-only)
	set_tests_properties(gpu_capture_replay_local PROPERTIES SKIP_REGULAR_EXPRESSION "GpuReplayDir skipped")
	add_test(NAME pm4_context_state
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --context-state-only)
	add_test(NAME gpu_tiler
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --gpu-tiler-only)
	add_test(NAME image_transfer_layout
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-layout-only)

	add_test(NAME texture_cache_layered_image
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --layered-image-only)
	add_test(NAME host_image_allocation
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --host-image-allocation-only)
	add_test(NAME texture_cache_image_views
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-view-cache-only)
	add_test(NAME texture_cache_storage_sampled
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --storage-sampled-only)
	add_test(NAME texture_cache_depth_readback
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --depth-readback-only)
	add_test(NAME compute_meta_clear_classification
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --compute-meta-clear-only)
	add_test(NAME native_indirect_dispatch
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --native-indirect-only)
	# Devices with few per-stage descriptors (MoltenVK) cannot create the 132-record material pipeline.
	set_tests_properties(native_indirect_dispatch PROPERTIES
		SKIP_REGULAR_EXPRESSION "NativeIndirectDispatch +skipped")
	add_test(NAME buffer_cache_dirty_gc
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-cache-gc-only)
	# The case checks page-granular fault publication; the default readback window publishes
	# whole 256 KiB windows by design (BufferCache::ReadFaultMemory).
	# Its residency checks set the memory thresholds themselves, so idle collection stays off.
	set_tests_properties(buffer_cache_dirty_gc PROPERTIES ENVIRONMENT
		"KYTY_READBACK_WINDOW_KIB=0;KYTY_BUFFER_IDLE_FRAMES=0;KYTY_UNMAP_RANGE_WAIT=0")
	# KYTY_UNMAP_RANGE_WAIT: the same case with scoped unmap waits, and with their verification.
	add_test(NAME buffer_cache_unmap_range_wait
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-cache-gc-only)
	set_tests_properties(buffer_cache_unmap_range_wait PROPERTIES
		ENVIRONMENT "KYTY_READBACK_WINDOW_KIB=0;KYTY_BUFFER_IDLE_FRAMES=0;KYTY_UNMAP_RANGE_WAIT=1")
	add_test(NAME buffer_cache_unmap_range_verify
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-cache-gc-only)
	set_tests_properties(buffer_cache_unmap_range_verify PROPERTIES
		ENVIRONMENT "KYTY_READBACK_WINDOW_KIB=0;KYTY_BUFFER_IDLE_FRAMES=0;KYTY_UNMAP_RANGE_WAIT=2")
	add_test(NAME buffer_cache_bda_read_eviction
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --bda-read-eviction-only)
	add_test(NAME compute_dispatch_start
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --dispatch-start-only)
	add_test(NAME vop1_swap
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --vop1-swap-only)
	add_test(NAME color_render_target_1d
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --rt1d-only)

	add_test(NAME texture_cache_image_unmap
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-unmap-only)
	add_test(NAME texture_cache_image_overlap
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-overlap-only)
	add_test(NAME texture_cache_written_beside
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-written-beside-only)
	add_test(NAME texture_cache_evicted_image
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --image-evict-only)
	add_test(NAME texture_cache_evicted_htile
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --evicted-htile-only)
	add_test(NAME scissored_depth_clear
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --scissored-depth-clear-only)
	add_test(NAME color_mode_disable
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --color-mode-disable-only)
	add_test(NAME custom_restart_index
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --custom-restart-only)
	add_test(NAME shading_rate_encoding
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --shading-rate-only)
	add_test(NAME texture_cache_htile_clear
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --htile-clear-only)
	# Raw/BC alias write order (default on, read once): runs the cache flow with the switch set explicitly.
	add_test(NAME texture_cache_bc_alias_order
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --bc-alias-order-only)
	set_tests_properties(texture_cache_bc_alias_order PROPERTIES
		ENVIRONMENT KYTY_TEXCACHE_OVERLAP_INVALIDATE=1)
	add_test(NAME buffer_cache_ranges
		COMMAND $<TARGET_FILE:shader_recompiler_compute_tests> --buffer-cache-range-only)

	# MoltenVK lacks 64-bit atomics, fragment barycentrics, null descriptors and more. With this
	# variable (set on every test, only the GPU harness reads it) the Full harness asks for what the
	# device has and skips the cases that need the rest.
	if(APPLE)
		get_property(kyty_all_tests DIRECTORY PROPERTY TESTS)
		foreach(kyty_test IN LISTS kyty_all_tests)
			set_property(TEST ${kyty_test} APPEND PROPERTY ENVIRONMENT KYTY_HARNESS_RELAXED_FULL=1)
			# The tests check the sampled table heap, off by default on Apple (KYTY_SAMPLED_TABLE_HEAP).
			set_property(TEST ${kyty_test} APPEND PROPERTY ENVIRONMENT KYTY_SAMPLED_TABLE_HEAP=1)
		endforeach()
	endif()

	add_custom_target(kyty_tests DEPENDS
		ime_dialog_tests
		ime_tests
		shader_cfg_tests
		scalar_provenance_tests
		image_page_table_tests
		refresh_prof_tests
		memory_tracker_tests
		eager_pages_tests
		range_set_tests
		page_manager_tests
		build_flags_tests
		driver_cache_policy_tests
		apr_preopen_tests
		archive_file_tests
		trophy_system_tests
		avplayer_file_tests
		vdecsw_tests
		bit_array_tests
		guest_printf_tests
		push_descriptor_policy_tests
		device_fault_tests
		lru_cache_tests
		polygon_mode_tests
		common_tests
		shader_vertex_metadata_tests
		resource_materialization_tests
		resource_tracking_tests
		shader_optimization_tests
		aliased_color_pass_policy_tests
		buffer_cache_policy_tests
		dispatch_chain_policy_tests
		stream_reuse_policy_tests
		image_presence_tests
		adaptive_spin_tests
		mip_stats_policy_tests
		unmap_wait_policy_tests
		mesh_indirect_policy_tests
		image_heap_policy_tests
		async_pipeline_policy_tests
		cp_pending_writes_tests
		tess_pretranslate_policy_tests
		staging_memory_policy_tests
		recorder_host_copy_tests
		event_queue_lifetime_tests
		kernel_file_system_tests
		kernel_module_info_tests
		sync_on_address_tests
		guest_snprintf_tests
		libc_stdio_tests
		libc_registration_tests
		shader_recompiler_compute_tests
		virtual_memory_allocation_tests
		audio_out2_port_tests
		audio_out_timing_tests
		ngs2_sampler_tests
		ajm_resample_tests
		ajm_instance_tests
		pad_haptics_tests
		controller_settings_tests
		host_input_tests
		wheel_tests
		usb_host_tests
		save_data_memory_tests
		png_enc_tests
		jpeg_dec_tests
		jpeg_enc_tests
		occlusion_queries_tests
		command_scheduler_tests
		ces_tests
		rtc_format_tests
		save_data_dialog_tests
		system_dialog_overlay_tests
		http_uri_parse_tests
		http2_abort_request_tests
		net_request_tests
		rtc_tests
		voice_tests
		playgo_tests
		vr_tracker2_tests
		hle_import_tests
		kernel_event_flag_tests
		psml_tests
		user_service_tests
	)
	if(WIN32)
		# Handlers on the thread a signal is raised for.
		add_dependencies(kyty_tests signal_target_tests)
		add_test(NAME signal_on_target COMMAND $<TARGET_FILE:signal_target_tests>)
		set_tests_properties(signal_on_target PROPERTIES ENVIRONMENT KYTY_SIGNAL_ON_TARGET=1)
		# These two check the old way: a handler beside its thread, a mutex given to a thread in a handler.
		set_tests_properties(virtual_memory_allocation kernel_file_system PROPERTIES
			ENVIRONMENT KYTY_SIGNAL_ON_TARGET=0)
	endif()
endif()

# Test Darwin signal-context restoration for SSE4a instructions.
if(APPLE AND (CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64" OR
		(NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")))
	add_executable(macos_sse4a_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/macosSse4aTests.cpp"
		"${KYTY_SOURCE_DIR}/loader/x64InstructionEmulator.cpp"
		"${KYTY_SOURCE_DIR}/loader/guestInstructionPatcher.cpp"
	)
	target_link_libraries(macos_sse4a_tests common fmt::fmt Zydis::Zydis xbyak::xbyak)
	target_include_directories(macos_sse4a_tests PRIVATE ${inc_headers})
	if(BUILD_TESTING)
		add_test(NAME macos_sse4a COMMAND $<TARGET_FILE:macos_sse4a_tests>)
		set_tests_properties(macos_sse4a PROPERTIES TIMEOUT 15)
		add_dependencies(kyty_tests macos_sse4a_tests)
	endif()
endif()

add_executable(kyty_emulator "${KYTY_SOURCE_DIR}/main.cpp")

set(KYTY_TROPHY_UNLOCK_SOUND "${CMAKE_CURRENT_SOURCE_DIR}/assets/sounds/trophy-unlock.wav")
add_custom_target(kyty_trophy_sound
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:kyty_emulator>/assets/sounds"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KYTY_TROPHY_UNLOCK_SOUND}"
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/sounds/trophy-unlock.wav"
	VERBATIM)
add_dependencies(kyty_emulator kyty_trophy_sound)
install(FILES "${KYTY_TROPHY_UNLOCK_SOUND}" DESTINATION assets/sounds)

add_custom_target(kyty_touch_cursors
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_CURRENT_SOURCE_DIR}/assets/cursors"
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/cursors"
	VERBATIM)
add_dependencies(kyty_emulator kyty_touch_cursors)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/assets/cursors" DESTINATION assets)

# libFont's fallback font, found beside the emulator so a moved build or a deleted source tree keeps it.
set(KYTY_FALLBACK_FONTS
	"${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/tracy/profiler/src/font/Roboto-Regular.ttf"
	"${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/tracy/profiler/src/font/Roboto-Bold.ttf"
	"${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/tracy/profiler/src/font/Roboto-Italic.ttf"
	"${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/tracy/profiler/src/font/Roboto-BoldItalic.ttf")
add_custom_target(kyty_fallback_fonts
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:kyty_emulator>/assets/fonts"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different ${KYTY_FALLBACK_FONTS}
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/fonts"
	VERBATIM)
add_dependencies(kyty_emulator kyty_fallback_fonts)
install(FILES ${KYTY_FALLBACK_FONTS} DESTINATION assets/fonts)

target_link_libraries(kyty_emulator kyty_emulator_core)
if (WIN32)
	target_link_libraries(kyty_emulator opengl32)
	target_link_libraries(kyty_emulator iphlpapi)
	target_link_libraries(kyty_emulator setupapi)
	target_link_libraries(kyty_emulator winusb cfgmgr32)
	target_link_libraries(kyty_emulator ws2_32)
	target_link_libraries(kyty_emulator dxgi)
endif()
if (KYTY_CLANG_CL)
	target_link_libraries(kyty_emulator onecore)
endif()
if (CLANG AND NOT KYTY_CLANG_CL)
	target_link_libraries(kyty_emulator pthread)
endif()
# dlopen/dlsym/dladdr for RenderDoc.
target_link_libraries(kyty_emulator ${CMAKE_DL_LIBS})

clang_tidy_check(kyty_emulator "" "${check_headers}" "${inc_headers}")
clang_tidy_check(kyty_emulator_core "" "${check_headers}" "${inc_headers}")

include_what_you_use(kyty_emulator "${inc_headers}")
include_what_you_use(kyty_emulator_core "${inc_headers}")

set(KYTY_EMULATOR_MAP_NAME "kyty_emulator_${KYTY_COMPILER_ID}_${KYTY_LINKER_ID}.map")

set(KYTY_EMULATOR_MAP_LINK_PATH "${CMAKE_CURRENT_BINARY_DIR}/${KYTY_EMULATOR_MAP_NAME}")
set(KYTY_EMULATOR_PDB_LINK_PATH "${CMAKE_CURRENT_BINARY_DIR}/kyty_emulator.pdb")

if(KYTY_CLANG_CL)
	target_link_options(kyty_emulator PRIVATE
		"/DYNAMICBASE:NO"
		"/DEBUG:FULL"
		"/PDB:${KYTY_EMULATOR_PDB_LINK_PATH}"
		"/lldmap:${KYTY_EMULATOR_MAP_LINK_PATH}"
	)
	add_custom_command(TARGET kyty_emulator POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KYTY_THIRD_PARTY_DIR}/winpthread/bin/libwinpthread-1.dll" $<TARGET_FILE_DIR:kyty_emulator>/libwinpthread-1.dll)
elseif(WIN32 OR LINUX)
	set_target_properties(kyty_emulator PROPERTIES LINK_FLAGS "${KYTY_LD_OPTIONS}")
	# LINK_FLAGS is a space-delimited string: a -Map path containing spaces would
	# be split into bogus arguments, so pass it as a discrete link option instead.
	target_link_options(kyty_emulator PRIVATE "-Wl,-Map=${KYTY_EMULATOR_MAP_LINK_PATH}")
endif()

if(LINUX)
    target_link_options(kyty_emulator PRIVATE
        $<$<CONFIG:Release>:-Wl,--strip-all>
    )
endif()

if(APPLE)
	# The emulator writes x86-64 trampolines/PLT stubs into memory and executes them, and
	# runs guest code under Rosetta. That requires the JIT / unsigned-executable-memory
	# entitlements, so re-sign the binary after every link (an unsigned/relinked binary
	# reverts to the hardened defaults and aborts when it first executes written code).
	add_custom_command(TARGET kyty_emulator POST_BUILD
		COMMAND codesign -s - --force --options runtime
			--entitlements "${KYTY_SOURCE_DIR}/macos_jit.entitlements"
			$<TARGET_FILE:kyty_emulator>
		COMMENT "Codesign kyty_emulator with JIT entitlements (macOS)")
endif()

install(TARGETS kyty_emulator DESTINATION .)
if(KYTY_BUILD_LAUNCHER)
	add_subdirectory("${KYTY_SOURCE_DIR}/launcher" "${CMAKE_CURRENT_BINARY_DIR}/launcher")
	if(BUILD_TESTING)
		add_test(NAME launcher_settings COMMAND $<TARGET_FILE:launcher_settings_tests>)
		# Windows: Qt's DLLs are not next to the test.
		set_tests_properties(launcher_settings PROPERTIES
		                     ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${Qt6_DIR}/../../../bin")
		add_dependencies(kyty_tests launcher_settings_tests)
	endif()

	if(LINUX)
		target_link_options(launcher PRIVATE $<$<CONFIG:Release>:-Wl,--strip-all>)
		target_link_options(kyty_updater PRIVATE $<$<CONFIG:Release>:-Wl,--strip-all>)
	endif()
endif()
if(KYTY_CLANG_CL)
	install(FILES "${KYTY_THIRD_PARTY_DIR}/winpthread/bin/libwinpthread-1.dll" DESTINATION .)
endif()
