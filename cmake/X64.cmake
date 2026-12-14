# x86-64 targets: kernel image, user C library and its test ELFs, modules.
#
# Everything lands under build/x64/ except the bootable image, which stays at
# the repository root where the docs and QEMU command lines name it.

set(X64_DIR "${HAKU_BUILD}/x64")
file(MAKE_DIRECTORY "${X64_DIR}")
set(X64_ARCH "${HAKU_ROOT}/kernel/arch/x86_64")

set(X64_IMAGE "${HAKU_ROOT}/haku64.img")
set(X64_KERNEL_PE "${X64_DIR}/kernel64.pe")
set(X64_USER_EXEC "${X64_DIR}/exec_elf64.elf")
set(X64_INIT_ELF "${X64_DIR}/INIT.ELF")
set(X64_AP_ELF "${X64_DIR}/AP64.ELF")
set(X64_MODULE "${X64_DIR}/X64MOD.HKM")
set(X64_ROMFS "${X64_DIR}/ROMFS.HKM")

# ------------------------------------------------------------ kernel objects

set(X64_INCLUDES
    "${X64_ARCH}/kernel"
    "${X64_ARCH}/mm"
    "${X64_ARCH}/compat"
    "${HAKU_ROOT}/include"
    "${HAKU_ROOT}/kernel/module"
    "${HAKU_ROOT}/kernel/drivers"
    "${HAKU_ROOT}/kernel/fs/fat12"
    "${HAKU_ROOT}/kernel/net")

# The 64-bit sources, then the shared drivers and the tested 32-bit ATA/FAT12
# logic that the compat headers retarget at this port.
file(GLOB_RECURSE X64_C_FILES CONFIGURE_DEPENDS "${X64_ARCH}/*.c")
list(SORT X64_C_FILES)
list(APPEND X64_C_FILES
    "${HAKU_ROOT}/kernel/drivers/ata.c"
    "${HAKU_ROOT}/kernel/drivers/acpi.c"
    "${HAKU_ROOT}/kernel/drivers/apic.c"
    "${HAKU_ROOT}/kernel/drivers/display.c"
    "${HAKU_ROOT}/kernel/drivers/vga_text.c"
    "${HAKU_ROOT}/kernel/drivers/fbcon.c"
    "${HAKU_ROOT}/kernel/drivers/font_terminus.c"
    "${HAKU_ROOT}/kernel/fs/fat12/fat12.c"
    "${HAKU_ROOT}/kernel/net/net.c"
    "${HAKU_ROOT}/kernel/net/virtio_net.c")

set(X64_KERNEL_OBJECTS "")
foreach(source IN LISTS X64_C_FILES)
    haku_c_object(obj x64 "${source}"
        INCLUDES ${X64_INCLUDES} FLAGS /c /GS- /Zl /Os /W3)
    list(APPEND X64_KERNEL_OBJECTS "${obj}")
endforeach()

haku_nasm_object(x64_entry x64 win64
    "${X64_ARCH}/boot/entry64.asm")
haku_nasm_object(x64_isr x64 win64
    "${X64_ARCH}/kernel/isr64.asm")
haku_nasm_object(x64_ap_trampoline x64 win64
    "${X64_ARCH}/kernel/ap_trampoline64.asm")

# ------------------------------------------------------ libhakumod (x86-64)

set(X64_MODULE_INCLUDES
    "${HAKU_ROOT}/include"
    "${HAKU_ROOT}/kernel/module"
    "${X64_ARCH}/compat")
set(X64_MODULE_FLAGS /c /GS- /Zl /Os /Gy /W3)

haku_c_object(x64_modlib x64 "${HAKU_ROOT}/kernel/module/lib/module_lib.c"
    INCLUDES ${X64_MODULE_INCLUDES} FLAGS ${X64_MODULE_FLAGS})
haku_nasm_object(x64_modruntime x64 win64
    "${HAKU_ROOT}/kernel/module/lib/runtime64.asm")
haku_c_object(x64_demo x64 "${HAKU_ROOT}/kernel/module/demo/x64demo.c"
    INCLUDES ${X64_MODULE_INCLUDES} FLAGS ${X64_MODULE_FLAGS})
haku_c_object(x64_romfs x64 "${HAKU_ROOT}/kernel/module/demo/romfs.c"
    INCLUDES ${X64_MODULE_INCLUDES} FLAGS ${X64_MODULE_FLAGS})

haku_python(OUTPUTS "${X64_MODULE}"
    ARGS "${HAKU_TOOLS}/mkhakumod.py"
         "${x64_demo}" "${x64_modlib}" "${x64_modruntime}" "${X64_MODULE}"
         --name HAKU-X64
    DEPENDS "${x64_demo}" "${x64_modlib}" "${x64_modruntime}"
            "${HAKU_TOOLS}/mkhakumod.py")
haku_python(OUTPUTS "${X64_ROMFS}"
    ARGS "${HAKU_TOOLS}/mkhakumod.py"
         "${x64_romfs}" "${x64_modlib}" "${x64_modruntime}" "${X64_ROMFS}"
         --name HAKU-ROMFS
    DEPENDS "${x64_romfs}" "${x64_modlib}" "${x64_modruntime}"
            "${HAKU_TOOLS}/mkhakumod.py")

# ------------------------------------------------------------------ userland

set(X64_USER_INCLUDES "${HAKU_ROOT}/include")
set(X64_USER_FLAGS /c /GS- /Zl /Os /W3)

file(GLOB X64_LIB_ASM CONFIGURE_DEPENDS "${HAKU_ROOT}/user/lib64/*.asm")
file(GLOB X64_LIB_C CONFIGURE_DEPENDS "${HAKU_ROOT}/user/lib64/*.c")
list(SORT X64_LIB_ASM)
list(SORT X64_LIB_C)

set(X64_LIB_OBJECTS "")
foreach(source IN LISTS X64_LIB_ASM)
    haku_nasm_object(obj x64 win64 "${source}" INCLUDES ${X64_USER_INCLUDES})
    list(APPEND X64_LIB_OBJECTS "${obj}")
endforeach()
foreach(source IN LISTS X64_LIB_C)
    haku_c_object(obj x64 "${source}"
        INCLUDES ${X64_USER_INCLUDES} FLAGS ${X64_USER_FLAGS})
    list(APPEND X64_LIB_OBJECTS "${obj}")
endforeach()

set(X64_USER_LINK_FLAGS
    /nologo /MACHINE:X64 /SUBSYSTEM:CONSOLE /ENTRY:_start
    /BASE:0x8000400000 /FIXED /DYNAMICBASE:NO /NXCOMPAT:NO
    /ALIGN:4096 /FILEALIGN:512 /NODEFAULTLIB)

foreach(test IN ITEMS init64 ap_probe)
    set(source "${HAKU_ROOT}/user/tests/${test}.c")
    set(pe "${X64_DIR}/${test}.exe")
    haku_c_object(obj x64 "${source}"
        INCLUDES ${X64_USER_INCLUDES} FLAGS ${X64_USER_FLAGS})
    haku_link("${pe}" ARCH x64 FLAGS ${X64_USER_LINK_FLAGS}
        OBJECTS ${X64_LIB_OBJECTS} "${obj}" DEPENDS "${HAKU_ABI_STAMP}")
    if(test STREQUAL "init64")
        set(elf "${X64_INIT_ELF}")
    else()
        set(elf "${X64_AP_ELF}")
    endif()
    haku_python(OUTPUTS "${elf}"
        ARGS "${HAKU_TOOLS}/pe2elf64.py" "${pe}" "${elf}"
        DEPENDS "${pe}" "${HAKU_TOOLS}/pe2elf64.py")
endforeach()

# ------------------------------------------ embedded and disk test programs
#
# The ring-3 image is assembled flat, wrapped as ELF64, then embedded in the
# kernel's .rdata. The disk program is the same layout with 192 KiB of filler:
# its BSS lands on the page after the code, which is the one value the tool
# derives instead of taking.

haku_nasm_object(x64_ring3_flat x64 bin
    "${X64_ARCH}/user/ring3_elf64.asm"
    INCLUDES "${HAKU_ROOT}/include"
    DEFINES "USER64_BASE=0x8000400000" "USER64_BSS_OFFSET=0x2000")
haku_python(OUTPUTS "${X64_DIR}/ring3_elf64.elf"
    ARGS "${HAKU_TOOLS}/mkelf64.py" "${x64_ring3_flat}"
         "${X64_DIR}/ring3_elf64.elf"
         --base=0x8000400000 --data-offset=0x2000
    DEPENDS "${x64_ring3_flat}" "${HAKU_TOOLS}/mkelf64.py")

# NASM's incbin takes forward slashes on Windows and POSIX alike.
file(TO_CMAKE_PATH "${X64_DIR}/ring3_elf64.elf" x64_ring3_elf)
haku_nasm_object(x64_user_image x64 win64
    "${X64_ARCH}/user/user64_image.asm"
    DEFINES "USER64_IMAGE=${x64_ring3_elf}"
    DEPENDS "${X64_DIR}/ring3_elf64.elf")

haku_nasm_object(x64_exec_flat x64 bin
    "${X64_ARCH}/user/exec_elf64.asm"
    INCLUDES "${HAKU_ROOT}/include")
haku_python(OUTPUTS "${X64_USER_EXEC}"
    ARGS "${HAKU_TOOLS}/mkelf64.py" "${x64_exec_flat}" "${X64_USER_EXEC}"
         --base=0x8000400000 --data-after-code
    DEPENDS "${x64_exec_flat}" "${HAKU_TOOLS}/mkelf64.py")

# ------------------------------------------------------------- kernel image

haku_link("${X64_KERNEL_PE}" ARCH x64
    FLAGS /nologo /MACHINE:X64 /SUBSYSTEM:NATIVE /ENTRY:entry64
          /BASE:0x10000 /ALIGN:16 /FIXED
          "/MAP:${X64_DIR}/kernel64.map" /NODEFAULTLIB
    OBJECTS "${x64_entry}" "${x64_isr}" "${x64_ap_trampoline}"
            "${x64_user_image}" "${x64_modruntime}" ${X64_KERNEL_OBJECTS}
    DEPENDS "${HAKU_ABI_STAMP}")

haku_python(OUTPUTS "${X64_IMAGE}"
                    "${X64_DIR}/kernel64.bin"
                    "${X64_DIR}/stage1.bin"
                    "${X64_DIR}/stage2_64.bin"
    ARGS "${HAKU_TOOLS}/mkbootimage.py" --arch=x64
         "--nasm=${HAKU_NASM}" "--kernel=${X64_KERNEL_PE}"
         "--image=${X64_IMAGE}" "--work=${X64_DIR}" "--root=${HAKU_ROOT}"
    DEPENDS "${X64_KERNEL_PE}"
            "${HAKU_ROOT}/kernel/arch/x86/boot/stage1.asm"
            "${HAKU_ROOT}/kernel/arch/x86/boot/stage2.asm"
            "${HAKU_TOOLS}/mkbootimage.py" "${HAKU_TOOLS}/pe2bin.py"
            "${HAKU_TOOLS}/mkimg.py")

# ------------------------------------------------------------------- groups

haku_group(haku64-image "${X64_IMAGE}")
haku_group(haku64-user "${X64_INIT_ELF}" "${X64_AP_ELF}" "${X64_USER_EXEC}")
haku_group(haku64-modules "${X64_MODULE}" "${X64_ROMFS}")
haku_group(haku64 haku64-image haku64-user haku64-modules)
