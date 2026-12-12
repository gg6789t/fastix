# Fastix top-level build. Use tools/build.sh, which sets the toolchain.
cmake_minimum_required(VERSION 3.25)

set(FASTIX_TARGET "aarch64-qemu-virt" CACHE STRING "Board config in config/")
set(SEL4_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/seL4")
set(SEL4_TOOLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/seL4_tools")

list(APPEND CMAKE_MODULE_PATH "${SEL4_DIR}" "${SEL4_TOOLS_DIR}/cmake-tool/helpers"
     "${SEL4_TOOLS_DIR}/elfloader-tool")

include(application_settings)
include("${CMAKE_CURRENT_SOURCE_DIR}/config/${FASTIX_TARGET}.cmake")
find_package(seL4 REQUIRED)
find_package(elfloader-tool REQUIRED)
sel4_configure_platform_settings()
ApplyData61ElfLoaderSettings(${KernelPlatform} ${KernelSel4Arch})

project(fastix C ASM)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

include("${SEL4_TOOLS_DIR}/cmake-tool/helpers/cpio.cmake")
include("${SEL4_TOOLS_DIR}/cmake-tool/helpers/rootserver.cmake")

sel4_import_kernel()
sel4_import_libsel4()

# The elfloader links "gcc" (libgcc) by name; nothing in it needs libgcc on
# AArch64 with clang, so satisfy the name with an empty interface target.
add_library(gcc INTERFACE)
add_subdirectory(third_party/util_libs/libcpio)
elfloader_import_project()

# seL4 headers are third-party: include them as system headers so the strict
# Fastix warnings below never fire on them (AGENTS.md rule 3).
set_target_properties(sel4 sel4_autoconf PROPERTIES SYSTEM TRUE)

# Strict flags for Fastix code that includes seL4 headers (AGENTS.md rule 3).
# gnu17, not c17: libsel4 headers use the GNU 'asm' keyword.
set(FASTIX_STRICT_FLAGS
    -std=gnu17 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -Wundef
    -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -fno-common -fno-strict-aliasing
    -ffreestanding -fno-pic -fno-stack-protector -O2 -g)

# Read a constant from the single-source headers (AGENTS.md rule 2).
function(fastix_header_value header name out)
    file(STRINGS "${CMAKE_SOURCE_DIR}/include/fastix/${header}" line
         REGEX "^#define ${name} ")
    string(REGEX MATCH "0x[0-9A-Fa-f]+|[0-9]+" value "${line}")
    if(value STREQUAL "")
        message(FATAL_ERROR "${name} not found in include/fastix/${header}")
    endif()
    set(${out} "${value}" PARENT_SCOPE)
endfunction()
fastix_header_value(vspace.h FASTIX_EXEC_BASE FASTIX_EXEC_BASE)

# Common settings for Fastix code that runs on seL4.
function(fastix_sel4_target target)
    target_include_directories(${target} PRIVATE include arch/${KernelSel4Arch}/include)
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:C>:${FASTIX_STRICT_FLAGS}>)
    target_link_libraries(${target} PRIVATE sel4 sel4_autoconf)
endfunction()

# --- libos: freestanding runtime for servers ---
add_library(libos STATIC
    libs/libos/assert.c
    libs/libos/alloc/kalloc.c
    libs/libos/alloc/slab.c
    libs/libos/alloc/ut_buddy.c
    libs/libos/cap/slot_alloc.c
    libs/libos/cpio/cpio.c
    libs/libos/ds/hashtab.c
    libs/libos/ds/radix.c
    libs/libos/ds/rtree.c
    libs/libos/elf/elf.c
    libs/libos/fmt/kprint.c
    libs/libos/mem/mem.c
    libs/libos/ring/ring.c)
fastix_sel4_target(libos)
target_include_directories(libos PUBLIC libs/libos/include)

# --- libdriver: shared hardware/DTB/DMA/IRQ/VirtIO helpers for devd and drivers ---
add_library(libdriver STATIC
    libs/libdriver/dtb.c
    libs/libdriver/dma.c
    libs/libdriver/irq.c
    libs/libdriver/virtio.c)
fastix_sel4_target(libdriver)
target_include_directories(libdriver PUBLIC libs/libdriver/include)
target_link_libraries(libdriver PRIVATE libos)

# --- isolated drivers (packed into initramfs.cpio under /lib/drivers/) ---
set(FASTIX_BIN_LINK_FLAGS
    -nostdlib -Wl,-e,_start -Wl,-z,max-page-size=4096 -Wl,--build-id=none -Wl,--gc-sections)

function(fastix_driver name)
    add_executable(${name} drivers/common/start.S drivers/common/entry.c ${ARGN})
    fastix_sel4_target(${name})
    target_compile_options(${name} PRIVATE $<$<COMPILE_LANGUAGE:C>:-ffunction-sections -fdata-sections>)
    target_link_libraries(${name} PRIVATE libdriver libos)
    target_link_options(${name} PRIVATE ${FASTIX_BIN_LINK_FLAGS} -static
        -Wl,--image-base=${FASTIX_EXEC_BASE})
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()

fastix_driver(uart_pl011 drivers/uart_pl011/main.c)
fastix_driver(rtc_pl031 drivers/rtc_pl031/main.c)
fastix_driver(virtio_rng drivers/virtio_rng/main.c)
fastix_driver(virtio_blk drivers/virtio_blk/main.c)
fastix_driver(fault_test drivers/fault_test/main.c)
fastix_driver(virtio_net drivers/virtio_net/main.c)

fastix_driver(virtio_gpu drivers/virtio_gpu/main.c drivers/virtio_gpu/screen.c drivers/virtio_gpu/font.c)
fastix_driver(virtio_keyboard drivers/virtio_keyboard/main.c)
set(FASTIX_DRIVERS uart_pl011 rtc_pl031 virtio_rng virtio_blk fault_test virtio_net
    virtio_gpu virtio_keyboard)
set(driver_stripped_files "")
foreach(drv IN LISTS FASTIX_DRIVERS)
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${drv}.stripped"
        COMMAND ${CMAKE_OBJCOPY} --strip-all "${CMAKE_CURRENT_BINARY_DIR}/${drv}"
                "${CMAKE_CURRENT_BINARY_DIR}/${drv}.stripped"
        DEPENDS ${drv} VERBATIM)
    list(APPEND driver_stripped_files "${CMAKE_CURRENT_BINARY_DIR}/${drv}.stripped")
endforeach()

# --- devd: isolated device manager & driver supervisor (loads drivers from initramfs.cpio) ---
add_executable(devd
    servers/devd/start.S
    servers/devd/main.c
    servers/devd/kobj.c
    servers/devd/spawn.c
    servers/devd/images.c)
fastix_sel4_target(devd)
target_compile_options(devd PRIVATE $<$<COMPILE_LANGUAGE:C>:-ffunction-sections -fdata-sections>)
target_link_libraries(devd PRIVATE libdriver libos)
target_link_options(devd PRIVATE ${FASTIX_BIN_LINK_FLAGS} -static
    -Wl,--image-base=${FASTIX_EXEC_BASE})
set_target_properties(devd PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# --- user programs (packed into initramfs.cpio under /bin/) ---
set(TEST_LINK_FLAGS -nostdlib -Wl,-e,_start -Wl,-z,max-page-size=4096 -Wl,--build-id=none)
function(fastix_test_program name)
    add_executable(${name} tests/vm/start.S ${ARGN})
    fastix_sel4_target(${name})
    target_include_directories(${name} PRIVATE libs/libfastix_sys/include)
    target_link_libraries(${name} PRIVATE libos)
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()

fastix_test_program(vmtest tests/vm/vmtest.c tests/vm/test_proc.c tests/vm/test_sig.c
                    tests/vm/test_wait.c tests/vm/test_thread.c tests/vm/test_pipe.c tests/vm/test_dev.c
                    tests/vm/test_vfs.c tests/vm/test_vfs2.c tests/vm/test_fs4d.c
                    tests/vm/test_pcache.c tests/vm/test_ext2.c tests/vm/test_libc.c
                    tests/vm/vfsutil.c)
target_link_options(vmtest PRIVATE ${TEST_LINK_FLAGS} -static -Wl,--image-base=${FASTIX_EXEC_BASE})
fastix_test_program(hello_static tests/vm/hello.c)
target_link_options(hello_static PRIVATE ${TEST_LINK_FLAGS} -static
    -Wl,--image-base=${FASTIX_EXEC_BASE})
fastix_test_program(hello_pie tests/vm/hello.c)
target_compile_definitions(hello_pie PRIVATE HELLO_PIE)
target_compile_options(hello_pie PRIVATE -fPIE)
target_link_options(hello_pie PRIVATE ${TEST_LINK_FLAGS} -Wl,-pie -Wl,--no-dynamic-linker)
fastix_test_program(exec_helper tests/vm/exec_helper.c)
target_link_options(exec_helper PRIVATE ${TEST_LINK_FLAGS} -static
    -Wl,--image-base=${FASTIX_EXEC_BASE})

# --- the C toolchain for user programs: musl + compiler-rt + fastix-cc (Phase 5) ---
# libfastix_sys.a: the system call router musl calls (docs/adr/0008-syscall-bridge.md).
add_library(fastix_sys STATIC libs/libfastix_sys/fdcache.c libs/libfastix_sys/net_call.c
            libs/libfastix_sys/poll_call.c libs/libfastix_sys/syscall.c
            libs/libfastix_sys/vfs_call.c arch/aarch64/fastix_sys_leaf.S)
fastix_sel4_target(fastix_sys)
target_compile_options(fastix_sys PRIVATE -Os -ffunction-sections -fdata-sections)
target_include_directories(fastix_sys PRIVATE libs/libfastix_sys/include)
set_target_properties(fastix_sys PROPERTIES
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/sysroot/usr/lib")
add_subdirectory(libc)
fastix_libc_program(libc_hello tests/libc/libc_hello.c)
fastix_libc_program(libc_basic tests/libc/libc_basic.c)
fastix_libc_program(libc_sigwin tests/libc/libc_sigwin.c)
fastix_libc_program(libc_pthread tests/libc/libc_pthread.c)
fastix_libc_program(libc_spawn tests/libc/libc_spawn.c)
fastix_libc_program(libc_sys5d tests/libc/libc_sys5d.c)
fastix_libc_program(libc_5f tests/libc/libc_5f.c)
fastix_libc_program(libc_fdcache tests/libc/libc_fdcache.c)
fastix_libc_program(libc_tty tests/libc/libc_tty.c)
fastix_libc_program(libc_groups tests/libc/libc_groups.c)
fastix_libc_program(libc_unix tests/libc/libc_unix.c)
fastix_libc_program(libc_poll tests/libc/libc_poll.c tests/libc/libc_epoll.c)
set(FASTIX_LIBC_BINS libc_hello libc_basic libc_sigwin libc_pthread libc_spawn libc_sys5d libc_5f
    libc_fdcache libc_tty libc_groups libc_unix libc_poll)

set(FASTIX_INITRAMFS_BINS vmtest hello_static hello_pie exec_helper)
set(bin_stripped_files "")
foreach(bin IN LISTS FASTIX_INITRAMFS_BINS)
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${bin}.stripped"
        COMMAND ${CMAKE_OBJCOPY} --strip-all "${CMAKE_CURRENT_BINARY_DIR}/${bin}"
                "${CMAKE_CURRENT_BINARY_DIR}/${bin}.stripped"
        DEPENDS ${bin} VERBATIM)
    list(APPEND bin_stripped_files "${CMAKE_CURRENT_BINARY_DIR}/${bin}.stripped")
endforeach()

# --- initramfs.cpio: deterministic SVR4 newc CPIO archive ---
set(FASTIX_CUSTOM_INITRAMFS "" CACHE FILEPATH "Optional custom rootfs.cpio (e.g. from rootfs/mkrootfs.py)")
if(FASTIX_CUSTOM_INITRAMFS)
    set(FASTIX_INITRAMFS "${FASTIX_CUSTOM_INITRAMFS}")
else()
set(FASTIX_INITRAMFS "${CMAKE_CURRENT_BINARY_DIR}/initramfs.cpio")
set(INITRAMFS_ARGS
    --out "${FASTIX_INITRAMFS}"
    --dir bin:0755 --dir dev:0755 --dir proc:0555 --dir tmp:01777
    --dir lib:0755 --dir lib/drivers:0755 --dir etc:0755
    --text "etc/hostname=fastix\\n:0644"
    --text "bin/sh_basic=#!  /bin/exec_helper   -flag1  \\n# body\\n:0755"
    --text "bin/sh_chain1=#!/bin/sh_chain2\\n:0755"
    --text "bin/sh_chain2=#!/bin/sh_chain3\\n:0755"
    --text "bin/sh_chain3=#!/bin/sh_chain4\\n:0755"
    --text "bin/sh_chain4=#!/bin/exec_helper a4\\n:0755"
    --text "bin/sh_too_deep=#!/bin/sh_chain1\\n:0755"
    --text "bin/sh_loop=#!/bin/sh_loop\\n:0755"
    --text "bin/sh_bad=#!   \\n:0755"
    --text "bin/not_elf=this is not an ELF binary\\n:0755"
    --symlink "bin/hello_link=hello_static")
foreach(bin IN LISTS FASTIX_INITRAMFS_BINS)
    list(APPEND INITRAMFS_ARGS --file "bin/${bin}=${CMAKE_CURRENT_BINARY_DIR}/${bin}.stripped:0755")
endforeach()
foreach(bin IN LISTS FASTIX_LIBC_BINS)
    list(APPEND INITRAMFS_ARGS --file "bin/${bin}=${CMAKE_CURRENT_BINARY_DIR}/${bin}.stripped:0755")
    list(APPEND bin_stripped_files "${CMAKE_CURRENT_BINARY_DIR}/${bin}.stripped")
endforeach()
foreach(drv IN LISTS FASTIX_DRIVERS)
    list(APPEND INITRAMFS_ARGS --file "lib/drivers/${drv}=${CMAKE_CURRENT_BINARY_DIR}/${drv}.stripped:0755")
endforeach()

add_custom_command(
    OUTPUT "${FASTIX_INITRAMFS}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/mkinitramfs.py"
            ${INITRAMFS_ARGS}
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/mkinitramfs.py"
            ${bin_stripped_files} ${driver_stripped_files}
    VERBATIM)
endif()

# --- vfsd: VFS server, run by procd as a system process (docs/adr/0003-vfsd-core.md) ---
add_executable(vfsd
    servers/vfsd/start.S
    servers/vfsd/client.c
    servers/vfsd/cpiofs.c
    servers/vfsd/devfs.c
    servers/vfsd/ext2_alloc.c
    servers/vfsd/ext2_dir.c
    servers/vfsd/ext2_file.c
    servers/vfsd/ext2_inode.c
    servers/vfsd/ext2_super.c
    servers/vfsd/flock.c
    servers/vfsd/fs_attr.c
    servers/vfsd/fs_file.c
    servers/vfsd/fs_path.c
    servers/vfsd/main.c
    servers/vfsd/namei.c
    servers/vfsd/pcache.c
    servers/vfsd/procfs.c
    servers/vfsd/tmpfs.c
    servers/vfsd/vnode.c)
fastix_sel4_target(vfsd)
target_include_directories(vfsd PRIVATE libs/libfastix_sys/include)
target_compile_definitions(vfsd PRIVATE FASTIX_TEST_HOOKS) # FASTIX_VFS_TEST_STATS
target_link_libraries(vfsd PRIVATE libos)
target_link_options(vfsd PRIVATE ${TEST_LINK_FLAGS} -static -Wl,--image-base=${FASTIX_EXEC_BASE})
set_target_properties(vfsd PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# --- ttyd: terminal & PTY server, run by procd at Rank 40 (docs/adr/0013-ttyd.md) ---
add_executable(ttyd
    servers/ttyd/start.S
    servers/ttyd/keyboard.c
    servers/ttyd/ldisc.c
    servers/ttyd/main.c
    servers/ttyd/tty.c)
fastix_sel4_target(ttyd)
target_include_directories(ttyd PRIVATE libs/libfastix_sys/include)
target_link_libraries(ttyd PRIVATE libos)
target_link_options(ttyd PRIVATE ${TEST_LINK_FLAGS} -static -Wl,--image-base=${FASTIX_EXEC_BASE})
set_target_properties(ttyd PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# --- netd: network, AF_UNIX & readiness server, run by procd at Rank 40 ---
add_executable(netd
    servers/netd/start.S
    servers/netd/dispatch.c
    servers/netd/epoll.c
    servers/netd/main.c
    servers/netd/unix.c
    servers/netd/unix_io.c)
fastix_sel4_target(netd)
target_compile_options(netd PRIVATE $<$<COMPILE_LANGUAGE:C>:-Os -ffunction-sections -fdata-sections>)
target_include_directories(netd PRIVATE libs/libfastix_sys/include)
target_link_libraries(netd PRIVATE libos)
target_link_options(netd PRIVATE ${FASTIX_BIN_LINK_FLAGS} -static
    -Wl,--image-base=${FASTIX_EXEC_BASE})
set_target_properties(netd PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# Embed the core bootstrap servers (devd, vfsd, ttyd, netd) and initramfs.cpio into procd.
# Unstripped ELFs stay in build/ for debugging.
set(FASTIX_BOOT_SERVERS devd vfsd ttyd netd)
set(IMAGES_ASM "${CMAKE_CURRENT_BINARY_DIR}/images.S")
set(images_text "")
set(image_files "${FASTIX_INITRAMFS}")
foreach(img IN LISTS FASTIX_BOOT_SERVERS)
    string(APPEND images_text
"    .section .rodata.image_${img}, \"a\"
    .balign 16
    .global fastix_image_${img}_start
fastix_image_${img}_start:
    .incbin \"${CMAKE_CURRENT_BINARY_DIR}/${img}.stripped\"
    .global fastix_image_${img}_end
fastix_image_${img}_end:
")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${img}.stripped"
        COMMAND ${CMAKE_OBJCOPY} --strip-all "${CMAKE_CURRENT_BINARY_DIR}/${img}"
                "${CMAKE_CURRENT_BINARY_DIR}/${img}.stripped"
        DEPENDS ${img} VERBATIM)
    list(APPEND image_files "${CMAKE_CURRENT_BINARY_DIR}/${img}.stripped")
endforeach()
string(APPEND images_text
"    .section .rodata.image_initramfs, \"a\"
    .balign 16
    .global fastix_image_initramfs_start
fastix_image_initramfs_start:
    .incbin \"${FASTIX_INITRAMFS}\"
    .global fastix_image_initramfs_end
fastix_image_initramfs_end:
")
add_custom_target(stripped_images DEPENDS ${image_files})
file(WRITE "${IMAGES_ASM}" "${images_text}")
set_source_files_properties("${IMAGES_ASM}" PROPERTIES OBJECT_DEPENDS "${image_files}")

# --- procd: the seL4 root task ---
add_executable(procd
    arch/${KernelSel4Arch}/crt0.S
    arch/${KernelSel4Arch}/vdso_tramp.S
    servers/procd/cspace.c
    servers/procd/devboot.c
    servers/procd/exec.c
    servers/procd/fdobj.c
    servers/procd/fmap.c
    servers/procd/frame.c
    servers/procd/futex.c
    servers/procd/heap.c
    servers/procd/images.c
    servers/procd/kobj.c
    servers/procd/loader.c
    servers/procd/main.c
    servers/procd/netlink.c
    servers/procd/pipe.c
    servers/procd/proc.c
    servers/procd/proc_ids.c
    servers/procd/reply.c
    servers/procd/server.c
    servers/procd/server_vfs.c
    servers/procd/signal.c
    servers/procd/sig_sys.c
    servers/procd/sys_misc.c
    servers/procd/ticker.c
    servers/procd/thread.c
    servers/procd/timer.c
    servers/procd/ttylink.c
    servers/procd/vdso.c
    servers/procd/vfslink.c
    servers/procd/vmspace.c
    servers/procd/vm_advise.c
    servers/procd/vm_user.c
    "${IMAGES_ASM}")
fastix_sel4_target(procd)
target_compile_definitions(procd PRIVATE FASTIX_TEST_HOOKS) # test-only procd operations
target_link_libraries(procd PRIVATE libos)
target_link_options(procd PRIVATE -nostdlib -static)
add_dependencies(procd stripped_images)
DeclareRootserver(procd)

# Bootable image: elfloader + kernel + procd in one ELF.
get_property(fastix_image_rel TARGET rootserver_image PROPERTY IMAGE_NAME)
set(FASTIX_IMAGE "${CMAKE_BINARY_DIR}/fastix-image.elf")
add_custom_command(
    OUTPUT "${FASTIX_IMAGE}"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_BINARY_DIR}/${fastix_image_rel}" "${FASTIX_IMAGE}"
    DEPENDS rootserver_image "${CMAKE_BINARY_DIR}/${fastix_image_rel}"
    VERBATIM)
add_custom_target(fastix_image ALL DEPENDS "${FASTIX_IMAGE}")

# QEMU settings for tests/run_qemu_tests.py, taken from the kernel config so
# the runner always boots the same machine the kernel's device tree describes.
file(WRITE "${CMAKE_BINARY_DIR}/qemu.json"
"{
  \"binary\": \"qemu-system-${QEMU_ARCH}\",
  \"machine\": \"virt,secure=off,gic-version=${QEMU_GIC_VERSION}\",
  \"cpu\": \"${ARM_CPU}\",
  \"memory_mib\": ${QEMU_MEMORY},
  \"image\": \"${FASTIX_IMAGE}\",
  \"virtio_rng\": true,
  \"virtio_blk\": true,
  \"virtio_net\": true
}
")
