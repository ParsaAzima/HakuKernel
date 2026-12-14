# i386 targets: the original kernel image, user C library, test ELFs, modules.
#
# Everything lands under build/i386/ except the bootable image at the
# repository root. The kernel sources are one shared tree; the 64-bit port's
# sources are filtered out because a 32-bit object and an x64 object cannot
# share a link line.

set(I386_DIR "${HAKU_BUILD}/i386")
file(MAKE_DIRECTORY "${I386_DIR}")
set(I386_ARCH "${HAKU_ROOT}/kernel/arch/x86")

set(I386_IMAGE "${HAKU_ROOT}/haku.img")
set(I386_KERNEL_PE "${I386_DIR}/kernel.pe")
set(I386_USER_ELF "${I386_DIR}/user.elf")
set(I386_EXEC_TARGET "${I386_DIR}/exec_target.elf")
set(I386_CHILD "${I386_DIR}/child.elf")
set(I386_VFORK "${I386_DIR}/vfork_target.elf")
set(I386_FAULT "${I386_DIR}/fault.elf")
set(I386_LIB_ELF "${I386_DIR}/lib.elf")
set(I386_AP_ELF "${I386_DIR}/AP.ELF")
set(I386_ROOTFS_INIT "${I386_DIR}/INIT")
set(I386_MODULE "${I386_DIR}/MODULE.HKM")
set(I386_HELLO "${I386_DIR}/HELLO.HKM")
set(I386_ROMFS "${I386_DIR}/ROMFS.HKM")

# ------------------------------------------------------------ kernel objects

# clang-cl inherits SSE2 defaults and uses SSE for constant-size memory moves;
# Haku never sets CR4.OSFXSR and does not save XMM state across a task switch,
# so the 32-bit objects are built for a CPU without vector registers.
set(I386_NO_SSE -mno-sse -mno-sse2 -mno-mmx)

set(I386_INCLUDES
    "${HAKU_ROOT}/include"
    "${I386_ARCH}/kernel"
    "${I386_ARCH}/mm"
    "${I386_ARCH}/elf"
    "${HAKU_ROOT}/kernel/drivers"
    "${HAKU_ROOT}/kernel/fs/fat12"
    "${HAKU_ROOT}/kernel/fs/vfs"
    "${HAKU_ROOT}/kernel/fs/test"
    "${HAKU_ROOT}/kernel/fs/ramfs"
    "${HAKU_ROOT}/kernel/fs/devfs"
    "${HAKU_ROOT}/kernel/fs/procfs"
    "${HAKU_ROOT}/kernel/fs/initramfs"
    "${HAKU_ROOT}/kernel/kernel"
    "${HAKU_ROOT}/kernel/module"
    "${HAKU_ROOT}/kernel/net")

# kernel/module/lib is libhakumod and kernel/module/demo holds example
# modules; both are compiled per module below, never into the kernel image.
file(GLOB_RECURSE I386_C_FILES CONFIGURE_DEPENDS "${HAKU_ROOT}/kernel/*.c")
list(FILTER I386_C_FILES EXCLUDE REGEX "/arch/x86_64/")
list(FILTER I386_C_FILES EXCLUDE REGEX "/module/lib/")
list(FILTER I386_C_FILES EXCLUDE REGEX "/module/demo/")
list(SORT I386_C_FILES)

set(I386_KERNEL_OBJECTS "")
foreach(source IN LISTS I386_C_FILES)
    haku_c_object(obj i386 "${source}"
        INCLUDES ${I386_INCLUDES}
        FLAGS /c /GS- /Os /W3 ${I386_NO_SSE})
    list(APPEND I386_KERNEL_OBJECTS "${obj}")
endforeach()

haku_nasm_object(i386_entry i386 win32
    "${I386_ARCH}/kernel/entry.asm" INCLUDES "${HAKU_ROOT}/include")
haku_nasm_object(i386_isr i386 win32
    "${I386_ARCH}/kernel/isr.asm" INCLUDES "${HAKU_ROOT}/include")
haku_nasm_object(i386_ap_trampoline i386 win32
    "${I386_ARCH}/kernel/ap_trampoline.asm"
    INCLUDES "${HAKU_ROOT}/include")

# ----------------------------------------------------- user test programs
#
# user/lib is linked into a fixed-base PE image and then repacked as ELF32;
# the boot ELFs (user.asm and friends) are assembled as flat images whose
# layout the ELF header already describes.

set(I386_USER_INCLUDES "${HAKU_ROOT}/include")
set(I386_USER_LINK_FLAGS
    /nologo /MACHINE:X86 /SUBSYSTEM:CONSOLE /ENTRY:start
    /BASE:0x40000000 /FIXED /DYNAMICBASE:NO /NXCOMPAT:NO /SAFESEH:NO
    /ALIGN:4096 /FILEALIGN:512 /NODEFAULTLIB)

file(GLOB I386_LIB_C CONFIGURE_DEPENDS "${HAKU_ROOT}/user/lib/*.c")
list(SORT I386_LIB_C)
set(I386_LIB_OBJECTS "")
foreach(source IN ITEMS crt0.asm syscall.asm)
    haku_nasm_object(obj i386 win32 "${HAKU_ROOT}/user/lib/${source}"
        INCLUDES ${I386_USER_INCLUDES})
    list(APPEND I386_LIB_OBJECTS "${obj}")
endforeach()
foreach(source IN LISTS I386_LIB_C)
    haku_c_object(obj i386 "${source}"
        INCLUDES ${I386_USER_INCLUDES}
        FLAGS /c /GS- /Zl /O2 /Oi- /W3 ${I386_NO_SSE})
    list(APPEND I386_LIB_OBJECTS "${obj}")
endforeach()

# libtest and the AP probe share the library; the rootfs /INIT does too.
foreach(test IN ITEMS libtest ap_probe)
    haku_c_object(${test}_obj i386 "${HAKU_ROOT}/user/tests/${test}.c"
        INCLUDES ${I386_USER_INCLUDES}
        FLAGS /c /GS- /Zl /Od /Oi- /W3 ${I386_NO_SSE})
endforeach()

haku_link("${I386_DIR}/libtest.exe" ARCH i386 FLAGS ${I386_USER_LINK_FLAGS}
    OBJECTS ${I386_LIB_OBJECTS} "${libtest_obj}"
    DEPENDS "${HAKU_ABI_STAMP}")
haku_python(OUTPUTS "${I386_LIB_ELF}"
    ARGS "${HAKU_TOOLS}/pe2elf.py" "${I386_DIR}/libtest.exe"
         "${I386_LIB_ELF}"
    DEPENDS "${I386_DIR}/libtest.exe" "${HAKU_TOOLS}/pe2elf.py")

haku_link("${I386_DIR}/ap_probe.exe" ARCH i386 FLAGS ${I386_USER_LINK_FLAGS}
    OBJECTS ${I386_LIB_OBJECTS} "${ap_probe_obj}"
    DEPENDS "${HAKU_ABI_STAMP}")
haku_python(OUTPUTS "${I386_AP_ELF}"
    ARGS "${HAKU_TOOLS}/pe2elf.py" "${I386_DIR}/ap_probe.exe"
         "${I386_AP_ELF}"
    DEPENDS "${I386_DIR}/ap_probe.exe" "${HAKU_TOOLS}/pe2elf.py")

# The boot namespace's first program and its helper images. NASM writes the
# flat image straight to the final .elf name, matching the kernel's initramfs
# entries.
add_custom_command(OUTPUT "${I386_USER_ELF}"
    COMMAND "${HAKU_NASM}" "-I${I386_USER_INCLUDES}" -f bin
            "${I386_ARCH}/user/user.asm" -o "${I386_USER_ELF}"
    DEPENDS "${I386_ARCH}/user/user.asm" ${HAKU_ABI_HEADERS}
    COMMENT "AS [i386] user.asm"
    VERBATIM)
add_custom_command(OUTPUT "${I386_EXEC_TARGET}"
    COMMAND "${HAKU_NASM}" "-I${I386_USER_INCLUDES}" -f bin
            "${I386_ARCH}/user/exec_target.asm" -o "${I386_EXEC_TARGET}"
    DEPENDS "${I386_ARCH}/user/exec_target.asm" ${HAKU_ABI_HEADERS}
    COMMENT "AS [i386] exec_target.asm" VERBATIM)
add_custom_command(OUTPUT "${I386_CHILD}"
    COMMAND "${HAKU_NASM}" "-I${I386_USER_INCLUDES}" -f bin
            "${I386_ARCH}/user/child.asm" -o "${I386_CHILD}"
    DEPENDS "${I386_ARCH}/user/child.asm" ${HAKU_ABI_HEADERS}
    COMMENT "AS [i386] child.asm" VERBATIM)
add_custom_command(OUTPUT "${I386_VFORK}"
    COMMAND "${HAKU_NASM}" "-I${I386_USER_INCLUDES}" -f bin
            "${I386_ARCH}/user/vfork_target.asm" -o "${I386_VFORK}"
    DEPENDS "${I386_ARCH}/user/vfork_target.asm" ${HAKU_ABI_HEADERS}
    COMMENT "AS [i386] vfork_target.asm" VERBATIM)
add_custom_command(OUTPUT "${I386_FAULT}"
    COMMAND "${HAKU_NASM}" "-I${I386_USER_INCLUDES}" -f bin
            "${I386_ARCH}/user/fault.asm" -o "${I386_FAULT}"
    DEPENDS "${I386_ARCH}/user/fault.asm" ${HAKU_ABI_HEADERS}
    COMMENT "AS [i386] fault.asm" VERBATIM)

# ------------------------------------------------------------ rootfs program

haku_c_object(i386_rootfs_init i386 "${HAKU_ROOT}/user/rootfs/init.c"
    INCLUDES ${I386_USER_INCLUDES}
    FLAGS /c /GS- /Zl /Od /Oi- /W3 ${I386_NO_SSE})
haku_link("${I386_DIR}/rootfs_init.exe" ARCH i386
    FLAGS ${I386_USER_LINK_FLAGS}
    OBJECTS ${I386_LIB_OBJECTS} "${i386_rootfs_init}"
    DEPENDS "${HAKU_ABI_STAMP}")
haku_python(OUTPUTS "${I386_ROOTFS_INIT}"
    ARGS "${HAKU_TOOLS}/pe2elf.py" "${I386_DIR}/rootfs_init.exe"
         "${I386_ROOTFS_INIT}"
    DEPENDS "${I386_DIR}/rootfs_init.exe" "${HAKU_TOOLS}/pe2elf.py")

# ------------------------------------------------------ libhakumod (i386)

set(I386_MODULE_FLAGS /c /GS- /Zl /Os /Gy /W3 ${I386_NO_SSE})

haku_c_object(i386_modlib i386 "${HAKU_ROOT}/kernel/module/lib/module_lib.c"
    INCLUDES "${HAKU_ROOT}/include" FLAGS ${I386_MODULE_FLAGS})
haku_nasm_object(i386_modruntime i386 win32
    "${HAKU_ROOT}/kernel/module/lib/runtime.asm")
haku_c_object(i386_hello i386 "${HAKU_ROOT}/kernel/module/demo/hello.c"
    INCLUDES "${HAKU_ROOT}/include" FLAGS ${I386_MODULE_FLAGS})
haku_c_object(i386_romfs i386 "${HAKU_ROOT}/kernel/module/demo/romfs.c"
    INCLUDES "${HAKU_ROOT}/include" FLAGS ${I386_MODULE_FLAGS})
haku_nasm_object(i386_demo i386 elf32
    "${HAKU_ROOT}/kernel/module/demo/haku_demo.asm")

haku_python(OUTPUTS "${I386_MODULE}"
    ARGS "${HAKU_TOOLS}/mkhakumod.py" "${i386_demo}" "${I386_MODULE}"
         --name HAKU-DEMO
    DEPENDS "${i386_demo}" "${HAKU_TOOLS}/mkhakumod.py")
haku_python(OUTPUTS "${I386_HELLO}"
    ARGS "${HAKU_TOOLS}/mkhakumod.py"
         "${i386_hello}" "${i386_modlib}" "${i386_modruntime}"
         "${I386_HELLO}" --name HAKU-HELLO
    DEPENDS "${i386_hello}" "${i386_modlib}" "${i386_modruntime}"
            "${HAKU_TOOLS}/mkhakumod.py")
haku_python(OUTPUTS "${I386_ROMFS}"
    ARGS "${HAKU_TOOLS}/mkhakumod.py"
         "${i386_romfs}" "${i386_modlib}" "${i386_modruntime}"
         "${I386_ROMFS}" --name HAKU-ROMFS
    DEPENDS "${i386_romfs}" "${i386_modlib}" "${i386_modruntime}"
            "${HAKU_TOOLS}/mkhakumod.py")

# ------------------------------------------------------------- kernel image

haku_link("${I386_KERNEL_PE}" ARCH i386
    FLAGS /NOLOGO /SUBSYSTEM:NATIVE /ENTRY:entry /BASE:0x10000
          /ALIGN:16 /FIXED /NODEFAULTLIB "/MAP:${I386_DIR}/kernel.map"
    OBJECTS "${i386_entry}" "${i386_isr}" "${i386_ap_trampoline}"
            ${I386_KERNEL_OBJECTS}
    DEPENDS "${HAKU_ABI_STAMP}")

haku_python(OUTPUTS "${I386_IMAGE}"
                    "${I386_DIR}/kernel.bin"
                    "${I386_DIR}/stage1.bin"
                    "${I386_DIR}/stage2.bin"
    ARGS "${HAKU_TOOLS}/mkbootimage.py" --arch=i386
         "--nasm=${HAKU_NASM}" "--kernel=${I386_KERNEL_PE}"
         "--image=${I386_IMAGE}" "--work=${I386_DIR}" "--root=${HAKU_ROOT}"
    DEPENDS "${I386_KERNEL_PE}"
            "${I386_ARCH}/boot/stage1.asm" "${I386_ARCH}/boot/stage2.asm"
            "${HAKU_TOOLS}/mkbootimage.py" "${HAKU_TOOLS}/pe2bin.py"
            "${HAKU_TOOLS}/mkimg.py")

# ------------------------------------------------------------------- groups

haku_group(haku32-image "${I386_IMAGE}")
haku_group(haku32-user
    "${I386_USER_ELF}" "${I386_EXEC_TARGET}" "${I386_CHILD}"
    "${I386_VFORK}" "${I386_FAULT}" "${I386_LIB_ELF}" "${I386_AP_ELF}")
haku_group(haku32-modules
    "${I386_MODULE}" "${I386_HELLO}" "${I386_ROMFS}")
haku_group(haku32-rootfs "${I386_ROOTFS_INIT}")
haku_group(haku32 haku32-image haku32-user haku32-modules haku32-rootfs)
