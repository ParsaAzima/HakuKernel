# Haku freestanding toolchain and build helpers.
#
# The project enables no CMake language: every compile is an explicit
# add_custom_command, so the switches stay exactly the freestanding set the
# kernel needs (no default run-time library, no manifest, no host headers) and
# CMake still sees the whole dependency graph. Ninja runs the independent
# commands in parallel, and each C compile writes a Clang depfile
# (-clang:-MD/-clang:-MF) so a changed header rebuilds every object that
# included it.
#
# Both ports use Clang's cl driver against the MSVC ABI and lld-link, with
# NASM for the assembly. There is one configure and one Ninja graph for both
# arches; --target per object selects i686 or x86_64, which is how the build
# avoided a second binary directory.

get_filename_component(HAKU_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(HAKU_BUILD "${CMAKE_BINARY_DIR}")
set(HAKU_OBJ_DIR "${HAKU_BUILD}/obj")
set(HAKU_ARTIFACTS "${HAKU_BUILD}/artifacts.json")
set(HAKU_ABI_STAMP "${HAKU_BUILD}/abi.stamp")
set(HAKU_TOOLS "${HAKU_ROOT}/tools")

# Every NASM source that includes an ABI mirror is rebuilt when that mirror
# changes. NASM has no depfile support here, so the helper below depends on
# all four headers explicitly; the C compiles get the same coverage from their
# Clang depfiles.
set(HAKU_ABI_HEADERS
    "${HAKU_ROOT}/include/haku/abi.h" "${HAKU_ROOT}/include/haku/abi.inc"
    "${HAKU_ROOT}/include/haku/abi64.h" "${HAKU_ROOT}/include/haku/abi64.inc")

find_package(Python3 3.8 COMPONENTS Interpreter REQUIRED)

# ---------------------------------------------------------------- toolchain
#
# LLVM installs clang-cl/lld-link under Program Files on Windows and does not
# add them to PATH; the 32-bit NASM install lives under LOCALAPPDATA. Check the
# standard locations before PATH, and let HAKU_CLANG_CL / HAKU_LLD_LINK /
# HAKU_NASM override everything for a custom tree.

find_program(HAKU_CLANG_CL
    NAMES clang-cl clang-cl-23 clang-cl-22 clang-cl-21 clang-cl-20
          clang-cl-19 clang-cl-18
    HINTS "C:/Program Files/LLVM/bin" "C:/Program Files (x86)/LLVM/bin")
find_program(HAKU_LLD_LINK
    NAMES lld-link lld-link-23 lld-link-22 lld-link-21 lld-link-20
          lld-link-19 lld-link-18
    HINTS "C:/Program Files/LLVM/bin" "C:/Program Files (x86)/LLVM/bin")
find_program(HAKU_NASM
    NAMES nasm
    HINTS "$ENV{LOCALAPPDATA}/bin/NASM" "C:/Program Files/NASM")

if(DEFINED ENV{HAKU_CLANG_CL})
    set(HAKU_CLANG_CL "$ENV{HAKU_CLANG_CL}")
endif()
if(DEFINED ENV{HAKU_LLD_LINK})
    set(HAKU_LLD_LINK "$ENV{HAKU_LLD_LINK}")
endif()
if(DEFINED ENV{HAKU_NASM})
    set(HAKU_NASM "$ENV{HAKU_NASM}")
endif()

if(NOT HAKU_CLANG_CL)
    message(FATAL_ERROR
        "clang-cl not found: install LLVM (C:/Program Files/LLVM/bin on "
        "Windows, or `apt install clang lld` elsewhere), or set HAKU_CLANG_CL")
endif()
if(NOT HAKU_LLD_LINK)
    message(FATAL_ERROR
        "lld-link not found: it ships with LLVM; install lld or set "
        "HAKU_LLD_LINK")
endif()
if(NOT HAKU_NASM)
    message(FATAL_ERROR
        "NASM not found (winget install NASM.NASM on Windows, `apt install "
        "nasm` elsewhere), or set HAKU_NASM")
endif()

# The same compiler binary is retargeted per object; the last --target wins.
set(HAKU_TARGET_x64 "--target=x86_64-pc-windows-msvc")
set(HAKU_TARGET_i386 "--target=i686-pc-windows-msvc")

file(MAKE_DIRECTORY "${HAKU_OBJ_DIR}")
message(STATUS "Haku toolchain: clang-cl=${HAKU_CLANG_CL}")
message(STATUS "Haku toolchain: lld-link=${HAKU_LLD_LINK}")
message(STATUS "Haku toolchain: nasm=${HAKU_NASM}")
message(STATUS "Haku toolchain: python=${Python3_EXECUTABLE}")

# ----------------------------------------------------------------- helpers

# Compile one C source to a COFF object for `arch`. Output paths mirror the
# source tree under build/obj/<arch>, so two sources with the same basename
# never collide. The depfile is read by Ninja, not declared as an output.
function(haku_c_object out arch source)
    cmake_parse_arguments(ARG "" "" "INCLUDES;FLAGS;DEPENDS" ${ARGN})
    file(RELATIVE_PATH rel "${HAKU_ROOT}" "${source}")
    set(obj "${HAKU_OBJ_DIR}/${arch}/${rel}.obj")
    set(inc_flags "")
    foreach(inc IN LISTS ARG_INCLUDES)
        list(APPEND inc_flags "/I${inc}")
    endforeach()
    add_custom_command(
        OUTPUT "${obj}"
        COMMAND "${HAKU_CLANG_CL}" "${HAKU_TARGET_${arch}}" -fno-builtin
                /nologo ${ARG_FLAGS} ${inc_flags}
                "/Fo${obj}" "${source}" "-clang:-MD" "-clang:-MF${obj}.d"
        DEPFILE "${obj}.d"
        DEPENDS "${source}" ${ARG_DEPENDS}
        COMMENT "CC [${arch}] ${rel}"
        VERBATIM)
    set(${out} "${obj}" PARENT_SCOPE)
endfunction()

# Assemble one NASM source with an explicit output format (win32, win64, bin,
# elf32). DEFINES entries are written without the leading -D.
function(haku_nasm_object out arch format source)
    cmake_parse_arguments(ARG "" "" "DEFINES;INCLUDES;DEPENDS" ${ARGN})
    file(RELATIVE_PATH rel "${HAKU_ROOT}" "${source}")
    set(obj "${HAKU_OBJ_DIR}/${arch}/${rel}.obj")
    set(args "")
    foreach(inc IN LISTS ARG_INCLUDES)
        list(APPEND args "-I${inc}")
    endforeach()
    foreach(def IN LISTS ARG_DEFINES)
        list(APPEND args "-D${def}")
    endforeach()
    add_custom_command(
        OUTPUT "${obj}"
        COMMAND "${HAKU_NASM}" ${args} -f ${format} "${source}" -o "${obj}"
        DEPENDS "${source}" ${HAKU_ABI_HEADERS} ${ARG_DEPENDS}
        COMMENT "AS [${arch}] ${rel}"
        VERBATIM)
    set(${out} "${obj}" PARENT_SCOPE)
endfunction()

# Link objects with lld-link. The caller passes every switch (/MACHINE,
# /ENTRY, /BASE, /ALIGN, /NODEFAULTLIB ...); the helper only appends /OUT.
function(haku_link out)
    cmake_parse_arguments(ARG "" "ARCH" "FLAGS;OBJECTS;DEPENDS" ${ARGN})
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "${HAKU_LLD_LINK}" ${ARG_FLAGS} "/OUT:${out}" ${ARG_OBJECTS}
        DEPENDS ${ARG_OBJECTS} ${ARG_DEPENDS}
        COMMENT "LD [${ARG_ARCH}] ${out}"
        VERBATIM)
endfunction()

# Run a Python step (packer, converter, image assembler). Every source and
# tool it reads belongs in DEPENDS; every file it writes belongs in OUTPUTS so
# Ninja can clean and re-run it.
function(haku_python)
    cmake_parse_arguments(ARG "" "" "OUTPUTS;ARGS;DEPENDS" ${ARGN})
    list(GET ARG_OUTPUTS 0 first)
    get_filename_component(name "${first}" NAME)
    add_custom_command(
        OUTPUT ${ARG_OUTPUTS}
        COMMAND "${Python3_EXECUTABLE}" ${ARG_ARGS}
        DEPENDS ${ARG_DEPENDS}
        COMMENT "PY ${name}"
        VERBATIM)
endfunction()

# A convenience target that only groups generated files.
function(haku_group target)
    add_custom_target(${target} DEPENDS ${ARGN})
endfunction()

# ------------------------------------------------------------------ ABI gate
#
# The C ABI headers and their NASM mirrors must define the same numbers on
# both ports. This runs before any link, so drift fails a build rather than
# corrupting a syscall interface silently.
add_custom_command(
    OUTPUT "${HAKU_ABI_STAMP}"
    COMMAND "${Python3_EXECUTABLE}" "${HAKU_TOOLS}/check_abi.py"
            "${HAKU_ROOT}/include"
    COMMAND "${CMAKE_COMMAND}" -E touch "${HAKU_ABI_STAMP}"
    DEPENDS "${HAKU_TOOLS}/check_abi.py"
            "${HAKU_ROOT}/include/haku/abi.h"
            "${HAKU_ROOT}/include/haku/abi.inc"
            "${HAKU_ROOT}/include/haku/abi64.h"
            "${HAKU_ROOT}/include/haku/abi64.inc"
    COMMENT "ABI headers in sync"
    VERBATIM)
add_custom_target(abi-check DEPENDS "${HAKU_ABI_STAMP}")
