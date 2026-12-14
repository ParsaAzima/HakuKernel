# Runtime gates.
#
# ctest boots each image headless and asserts its marker list through the
# Python harness. `--no-build` tells build.py the artifacts are already
# current, so a test never rebuilds behind ctest's back: CI builds the
# per-arch target first (`cmake --build build --target haku-x64`).
#
# Every gate boots QEMU and binds the same UDP responder ports, so they run
# one at a time. A gate that finds the ports owned by another process still
# recovers on its own: it expects the SKIP marker instead of the link marker.
# The four names match the CI matrix (`-R "^x64"` runs both CPU counts).

add_test(NAME x64
    COMMAND "${Python3_EXECUTABLE}" "${HAKU_ROOT}/build.py"
            headless --no-build)
add_test(NAME x64-smp4
    COMMAND "${Python3_EXECUTABLE}" "${HAKU_ROOT}/build.py"
            headless --no-build --smp=4)
add_test(NAME i386
    COMMAND "${Python3_EXECUTABLE}" "${HAKU_ROOT}/build.py"
            headless --arch=i386 --no-build)
add_test(NAME i386-smp4
    COMMAND "${Python3_EXECUTABLE}" "${HAKU_ROOT}/build.py"
            headless --arch=i386 --no-build --smp=4)

set_tests_properties(x64 x64-smp4 i386 i386-smp4 PROPERTIES
    RUN_SERIAL TRUE
    TIMEOUT 900
    LABELS "boot")
