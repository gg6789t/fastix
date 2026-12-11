# libc/CMakeLists.txt - the user-program C toolchain (docs/adr/0007-musl-toolchain.md):
# compiler-rt builtins + musl installed into build/sysroot, and the fastix-cc wrapper.

set(FASTIX_SYSROOT "${CMAKE_BINARY_DIR}/sysroot")
set(FASTIX_SYSROOT_LIB "${FASTIX_SYSROOT}/usr/lib")
get_filename_component(FASTIX_LLVM_BIN "${CMAKE_C_COMPILER}" DIRECTORY)

# --- compiler-rt builtins (fetched by tools/fetch_compiler_rt.sh) ---
set(CRT_DIR "${CMAKE_SOURCE_DIR}/.deps/llvm-project-llvmorg-23.1.6/compiler-rt/lib/builtins")
if(NOT EXISTS "${CRT_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "compiler-rt builtins missing: run tools/fetch_compiler_rt.sh")
endif()

# Read one `set(NAME ...)` source list from compiler-rt's own CMakeLists.txt, so the
# file list always matches the pinned commit.
function(crt_source_list name out)
    file(READ "${CRT_DIR}/CMakeLists.txt" text)
    if(NOT text MATCHES "\nset\\(${name}\n([^)]*)\\)")
        message(FATAL_ERROR "set(${name} ...) not found in ${CRT_DIR}/CMakeLists.txt")
    endif()
    string(REGEX REPLACE "#[^\n]*" "" body "${CMAKE_MATCH_1}")
    string(REGEX MATCHALL "[A-Za-z0-9_/]+\\.c" files "${body}")
    set(${out} ${files} PARENT_SCOPE)
endfunction()

# What compiler-rt builds for AArch64 with no OS (COMPILER_RT_BAREMETAL_BUILD), minus:
# Apple-only files; fp_mode.c, replaced by aarch64/fp_mode.c; and cpu_model/, emupac, SME and
# outline atomics, which need getauxval or CPU features Fastix does not use.
crt_source_list(GENERIC_SOURCES crt_generic)
crt_source_list(GENERIC_TF_SOURCES crt_tf)
list(REMOVE_ITEM crt_generic apple_versioning.c os_version_check.c fp_mode.c)
set(crt_sources "")
foreach(f IN LISTS crt_generic crt_tf ITEMS aarch64/fp_mode.c)
    list(APPEND crt_sources "${CRT_DIR}/${f}")
endforeach()

add_library(clang_rt_builtins STATIC ${crt_sources})
target_compile_options(clang_rt_builtins PRIVATE
    -std=c11 -O2 -ffreestanding -fno-builtin -fvisibility=hidden)
set_target_properties(clang_rt_builtins PROPERTIES
    OUTPUT_NAME clang_rt.builtins-aarch64
    ARCHIVE_OUTPUT_DIRECTORY "${FASTIX_SYSROOT_LIB}")

# --- musl (third_party/musl, never edited; libc/musl_port/ laid over a copy) ---
set(FASTIX_MUSL_OUTPUTS
    "${FASTIX_SYSROOT_LIB}/libc.a" "${FASTIX_SYSROOT_LIB}/crt1.o"
    "${FASTIX_SYSROOT_LIB}/crti.o" "${FASTIX_SYSROOT_LIB}/crtn.o")
add_custom_target(musl ALL
    COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/build_musl.sh" "${CMAKE_SOURCE_DIR}/third_party/musl"
            "${CMAKE_CURRENT_SOURCE_DIR}/musl_port" "${CMAKE_BINARY_DIR}/musl"
            "${FASTIX_SYSROOT}/usr" "${FASTIX_LLVM_BIN}"
            "-I${CMAKE_SOURCE_DIR}/include -I${CMAKE_SOURCE_DIR}/libs/libfastix_sys/include"
    BYPRODUCTS ${FASTIX_MUSL_OUTPUTS}
    COMMENT "Building musl into ${FASTIX_SYSROOT}"
    VERBATIM)

# --- fastix-cc ---
execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-resource-dir
                OUTPUT_VARIABLE FASTIX_CLANG_RESOURCE OUTPUT_STRIP_TRAILING_WHITESPACE
                COMMAND_ERROR_IS_FATAL ANY)
set(FASTIX_CLANG "${CMAKE_C_COMPILER}")
fastix_header_value(config.h FASTIX_PAGE_SIZE FASTIX_PAGE_SIZE)
set(FASTIX_CC "${CMAKE_BINARY_DIR}/bin/fastix-cc")
configure_file(fastix-cc/fastix-cc.in "${FASTIX_CC}" @ONLY
               FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
                                WORLD_READ WORLD_EXECUTE)

# Everything a fastix-cc link reads, for add_custom_command(DEPENDS ...).
set(FASTIX_CC_DEPS "${FASTIX_CC}" ${FASTIX_MUSL_OUTPUTS} musl clang_rt_builtins fastix_sys
    "${FASTIX_SYSROOT_LIB}/libfastix_sys.a"
    "${FASTIX_SYSROOT_LIB}/libclang_rt.builtins-aarch64.a" PARENT_SCOPE)
set(FASTIX_CC "${FASTIX_CC}" PARENT_SCOPE)

# Build a user program from plain C with fastix-cc: fastix_libc_program(<name> <src>...).
function(fastix_libc_program name)
    set(srcs "")
    foreach(s IN LISTS ARGN)
        list(APPEND srcs "${CMAKE_SOURCE_DIR}/${s}")
    endforeach()
    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/${name}"
        COMMAND "${FASTIX_CC}" -std=c17 -O2 -g -Wall -Wextra -Werror -Wpedantic
                -o "${CMAKE_BINARY_DIR}/${name}" ${srcs}
        DEPENDS ${srcs} ${FASTIX_CC_DEPS}
        COMMENT "fastix-cc ${name}"
        VERBATIM)
    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/${name}.stripped"
        COMMAND ${CMAKE_OBJCOPY} --strip-all "${CMAKE_BINARY_DIR}/${name}"
                "${CMAKE_BINARY_DIR}/${name}.stripped"
        DEPENDS "${CMAKE_BINARY_DIR}/${name}"
        VERBATIM)
    add_custom_target(${name}_libc ALL DEPENDS "${CMAKE_BINARY_DIR}/${name}.stripped")
endfunction()
