# HakuKernel -- freestanding x86-64 and i386 build (CMake + Ninja).
#
#   cmake -S . -B build -G Ninja
#   cmake --build build            # both ports: haku64.img and haku.img
#   cmake --build build --target haku64
#   ctest --test-dir build --output-on-failure
#
# The build is one Ninja graph for both arches; every compile is an explicit
# command with the freestanding switches, depfiles for headers, and targets
# that only group generated files. See cmake/Haku.cmake for the helpers and
# docs/building.md for the target map.
#
# `python build.py headless` remains the test harness: it drives this build
# and then boots the image in QEMU to assert the marker list. It reads
# build/artifacts.json, which this file writes at configure time.

cmake_minimum_required(VERSION 3.20)
project(HakuKernel VERSION 0.6 LANGUAGES NONE)

enable_testing()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(Haku)
include(X64)
include(I386)
include(Tests)

add_custom_target(haku ALL)
add_dependencies(haku haku64 haku32)

# Stable per-arch names for scripts and CI. The image groups above carry the
# human-facing names (haku64/haku32); these aliases say which port they build.
add_custom_target(haku-x64 DEPENDS haku64)
add_custom_target(haku-i386 DEPENDS haku32)

# The harness needs to know where the per-arch artifacts landed without
# duplicating this file's naming rules in Python.
file(WRITE "${HAKU_ARTIFACTS}"
"{
  \"x64\": {
    \"image\": \"${X64_IMAGE}\",
    \"user_exec\": \"${X64_USER_EXEC}\",
    \"init_elf\": \"${X64_INIT_ELF}\",
    \"ap_elf\": \"${X64_AP_ELF}\",
    \"module\": \"${X64_MODULE}\",
    \"romfs\": \"${X64_ROMFS}\"
  },
  \"i386\": {
    \"image\": \"${I386_IMAGE}\",
    \"user_elf\": \"${I386_USER_ELF}\",
    \"exec_target\": \"${I386_EXEC_TARGET}\",
    \"child\": \"${I386_CHILD}\",
    \"vfork_target\": \"${I386_VFORK}\",
    \"fault\": \"${I386_FAULT}\",
    \"lib\": \"${I386_LIB_ELF}\",
    \"ap_elf\": \"${I386_AP_ELF}\",
    \"rootfs_init\": \"${I386_ROOTFS_INIT}\",
    \"module\": \"${I386_MODULE}\",
    \"hello\": \"${I386_HELLO}\",
    \"romfs\": \"${I386_ROMFS}\"
  }
}
")
