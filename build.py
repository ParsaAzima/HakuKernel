#!/usr/bin/env python3
"""Haku build and test harness.

Usage:
    python build.py                 build haku64.img (x86-64, no boot)
    python build.py run             build + boot haku64.img in a QEMU window
    python build.py headless        build, boot headless, assert every marker
    python build.py x64             alias for the headless x86-64 check
    python build.py ... --arch=i386 build/run the 32-bit kernel instead
    python build.py --memory=MB     guest RAM (default 512, max 1020)
    python build.py inspect ...     examine a FAT12 image (see --help there)

    python build.py shell           busybox ash shell on haku64.img
    python build.py rootfs          boot a minimal Linux-style rootfs (32-bit)
    python build.py rootfs --check  boot it headless and assert the markers
    python build.py probe --init=P --expect=M
                                    run an ELF as /INIT.ELF (--arch=i386 for ELF32)
    python build.py run --arch=i386 --fresh
                                    recreate the 32-bit FAT12 data image first

Compilation, linking and the bootable images belong to CMake + Ninja. This
file is the harness: it builds the target the mode needs, assembles the data
disks, and boots QEMU to assert the serial markers.

    cmake -S . -B build -G Ninja
    cmake --build build --target haku64      # haku64.img + x64 userland
    cmake --build build --target haku32      # haku.img + 32-bit userland
    ctest --test-dir build --output-on-failure

One Ninja graph holds both ports: clang-cl and lld-link build every object
and image with --target per object, while NASM assembles the entry stubs,
test images and boot stages. build/artifacts.json, written by CMake at
configure time, tells this harness where each per-arch artifact landed.
--no-build trusts the existing artifacts, which is what ctest uses.

The 32-bit data image (build/haku_fs.img) is user data: an existing image is
reused as-is so files from previous QEMU sessions survive the build, and it is
recreated only when missing or with --fresh. headless always starts from a
fresh image - its fault-injection tests need pristine state - and verifies the
disk again after QEMU exits (tools/lsfat12.py --check). The x64 seed disk is
rebuilt on every run because the kernel writes NOTE.TXT into it.

All tools are invoked with argument lists (never through cmd.exe), so paths
with spaces just work. clang-cl and lld-link come from LLVM (no Visual Studio
install), Ninja from `python -m pip install ninja`, NASM from the system
install; HAKU_CLANG_CL, HAKU_LLD_LINK and HAKU_NASM override CMake's search.
"""


import json
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(ROOT, "build")

NO_BUILD = False


def find_ninja():
    """Locate ninja; `python -m pip install ninja` installs it beside Python."""
    found = shutil.which("ninja")
    if found:
        return found
    candidate = os.path.join(os.path.dirname(sys.executable), "Scripts",
                             "ninja.exe")
    if os.path.isfile(candidate):
        return candidate
    sys.exit("Ninja not found: `python -m pip install ninja` "
             "(or put ninja on PATH)")


def cmake_configure():
    """Configure the CMake/Ninja tree and return the cmake executable."""
    cmake = find_tool("cmake", [r"C:\Program Files\CMake\bin\cmake.exe",
                                "/usr/bin/cmake", "/usr/local/bin/cmake"],
                      "CMake")
    ninja = find_ninja()
    run([cmake, "-S", ROOT, "-B", BUILD, "-G", "Ninja",
         f"-DCMAKE_MAKE_PROGRAM={ninja}"])
    return cmake


def load_artifacts():
    """Read the per-arch path map CMake writes at configure time."""
    path = os.path.join(BUILD, "artifacts.json")
    if not os.path.isfile(path):
        sys.exit("build/artifacts.json is missing: configure the tree with "
                 "`cmake -S . -B build -G Ninja` (build.py does this when "
                 "--no-build is not given)")
    with open(path, encoding="utf-8") as handle:
        return json.load(handle)


def cmake_build(targets):
    """Build the CMake targets and return the artifact manifest."""
    if not NO_BUILD:
        cmake = cmake_configure()
        run([cmake, "--build", BUILD, "--target"] + list(targets))
    return load_artifacts()


def network_config_path():
    """Write the /etc/network file the boot path applies to the NIC.

    Both headless checks put this in the initramfs, so the static address the
    virtio driver starts with is re-applied through the same parser a real
    /etc/network would use. No DHCP client runs.
    """
    os.makedirs(BUILD, exist_ok=True)
    path = os.path.join(BUILD, "network.conf")
    with open(path, "w", encoding="ascii", newline="\n") as f:
        f.write("# Static addressing for eth0: Haku has no DHCP client.\n"
                "eth0 10.0.2.15/24 gw 10.0.2.2\n")
    return path


os.makedirs(BUILD, exist_ok=True)

# What the shell target runs as PID 1. Alpine's busybox is not built with a
# standalone shell, so an applet is only found through $PATH, and $PATH only
# helps if there is a file to exec: `--install -s /bin` fills /bin with one
# symlink per applet, and every one of those links names the binary
# relatively ("busybox"), so /bin/busybox has to exist first or the whole
# directory dangles. The setup then exports PATH and the check proves the
# whole path -- ash parsing, applet dispatch through $PATH, the syscalls
# behind uname/ls/cat/free, and /proc -- and leaves an interactive shell
# running so PID 1 never exits and the guest never panics on an empty run
# queue.
SHELL_SETUP = ("/disk/busybox mkdir -p /bin; "
               "/disk/busybox ln -s /disk/busybox /bin/busybox; "
               "/disk/busybox --install -s /bin; export PATH=/bin; ")
SHELL_INTERACTIVE_SCRIPT = (
    'sh -c "' + SHELL_SETUP +
    'echo Haku shell: busybox ash, type help or exit; exec sh"')
SHELL_CHECK_SCRIPT = (
    'sh -c "' + SHELL_SETUP +
    'echo SHELL-OK; echo UNAME:$(uname -n); '
    'echo APPS:$(ls /bin | wc -l); '
    'ls /; cat /proc/version; '
    # -i makes ash turn job control on, which runs exactly the sequence the
    # interactive shell does on start-up: dup the controlling terminal above
    # fd 9, read the foreground group, and install it back. Without the
    # kernel's process-group answers this prints "can't access tty". The
    # pipeline that follows forks two children that ash moves into a fresh
    # process group and makes the terminal's foreground group; if setpgid or
    # TIOCSPGRP only accepts the caller's own pid the second child dies with
    # "can't set tty process group" and PIPE-DONE never appears.
    "sh -i -c 'echo SHELL-JOBCTL-OK; echo PIPE-OUT | cat; echo PIPE-DONE'; "
    'echo SHELL-DONE; exec sh"')
# Output the check insists on. A boot that reaches the prompt but cannot run
# an applet still prints SHELL-OK, so the markers alone are not enough: the
# nodename proves uname ran, the applet count proves the links resolve, the
# /proc line proves a file read went through the VFS, the job-control marker
# shows the interactive shell started, and the pipeline markers prove a
# forked foreground pipeline ran to completion.
SHELL_EXPECTED = ["SHELL-BOOT", "SHELL-OK", "UNAME:haku", "HakuKernel",
                  "TERMINAL-CSI-OK", "SHELL-JOBCTL-OK", "PIPE-OUT",
                  "PIPE-DONE", "SHELL-DONE"]

# What `rootfs --check` writes to /etc/rc, the script /INIT hands to `sh -c`.
# The volume holds one busybox binary and FAT12 has no symlinks, so an applet
# is reached through the multiplexer (`/bin/busybox uname`), not through $PATH.
# The checks prove the boot reached ring 3, read /etc/motd and /etc/rc off the
# FAT12 root, dispatched applets, read /proc and listed the root directory.
ROOTFS_CHECK_SCRIPT = (
    'echo ROOTFS-SH-OK; '
    'echo UNAME:$(/bin/busybox uname -n); '
    '/bin/busybox cat /proc/version; '
    '/bin/busybox ls /; '
    'echo ROOTFS-DONE; '
    'exec /bin/busybox sh')
ROOTFS_EXPECTED = ["ROOTFS-MOUNT-OK",   # the kernel chose the FAT12 volume
                   "ROOTFS-INIT-OK",    # /INIT ran as pid 1
                   "ROOTFS-EXEC: /bin/busybox sh -c /etc/rc",
                   "HakuKernel rootfs", # /etc/motd was read and printed
                   "ROOTFS-SH-OK",      # busybox ash parsed /etc/rc
                   "UNAME:haku",        # an applet ran through the multiplexer
                   "HakuKernel",        # /proc/version was read
                   "ROOTFS-DONE"]

# The 64-bit root now supports symlinks on its RAM root, so the shell seeds
# the same applet layout as the 32-bit image: the initramfs carries
# /bin/busybox -> /disk/BUSYBOX, and `--install -s /bin` fills /bin with one
# relative link per applet ("ls" -> "busybox"), which resolves through
# /bin/busybox onto the FAT volume. PATH=/bin:/disk then lets a bare command
# name work exactly like the multiplexer form, and `exec sh` proves the shell
# itself is reachable through /bin. The 1.44 MB FAT12 volume still holds
# only one copy of the 1 MB binary.
X64_SHELL_SETUP = (
    "/disk/busybox --install -s /bin; export PATH=/bin:/disk; ")
X64_SHELL_INTERACTIVE_SCRIPT = (
    'sh -c "' + X64_SHELL_SETUP +
    'echo Haku x86-64 shell: busybox ash, type help or exit; exec sh"')
X64_SHELL_CHECK_SCRIPT = (
    'sh -c "' + X64_SHELL_SETUP +
    'echo X64-SHELL-OK; '
    # Bare applet names below are resolved through PATH=/bin (symlinks that
    # point at "busybox" relative to /bin, on to /disk/BUSYBOX).
    'echo X64-PATH-OK; echo X64-UNAME:$(uname -n); '
    # No nested double quotes: the boot command parser does not nest them,
    # and `ls /bin` here is one applet name per line (no spaces to protect).
    'test $(ls /bin | wc -l) -gt 100 && echo X64-APPS-OK; '
    'cat /HELLO.TXT; '
    'ls /; '
    'ps; echo X64-PS-RAN; '
    "sh -i -c 'echo X64-SHELL-JOBCTL-OK; "
    "echo X64-PIPE-OUT | cat; "
    "echo X64-PIPE-DONE'; "
    'echo X64-SHELL-DONE; exec sh"')
X64_SHELL_EXPECTED = ["HAKU64-INIT-OK", "X64-SHELL-OK", "X64-PATH-OK",
                      "X64-UNAME:haku64", "X64-APPS-OK",
                      "HAKU64-FILE-OK", "X64-PS-RAN",
                      "X64-SHELL-JOBCTL-OK", "X64-PIPE-OUT",
                      "X64-PIPE-DONE", "X64-SHELL-DONE"]
def log(msg):
    print(msg, flush=True)


def wait_for_serial(path, needle, timeout):
    """Poll the serial log until `needle` shows up, or the timeout expires.

    Used instead of a fixed sleep before the keystroke: the kernel prints
    SCHED-WAITQ-OK exactly when pid 1 parks on the console read, so sending
    the key then is deterministic however long the boot took.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(path, errors="replace") as f:
                if needle in f.read():
                    return True
        except OSError:
            pass
        time.sleep(0.05)
    return False


def monitor_cmd(port, cmds, timeout=5):
    """Run HMP commands over the TCP monitor, return the raw transcript."""
    import socket
    out = []
    s = None
    try:
        # QEMU may need a moment to listen (Windows TCP); retry instead
        # of dropping keystrokes that user processes block on.
        for _ in range(12):
            try:
                s = socket.create_connection(("127.0.0.1", port),
                                             timeout=timeout)
                break
            except OSError:
                time.sleep(0.5)
        if s is None:
            raise OSError("monitor never listened")
        s.settimeout(timeout)
        try:
            out.append(s.recv(65536))
        except OSError:
            pass
        for cmd in cmds:
            s.sendall(cmd.encode() + b"\n")
            time.sleep(0.7)
            try:
                while True:
                    chunk = s.recv(65536)
                    if not chunk:
                        break
                    out.append(chunk)
                    if b"(qemu)" in chunk:
                        break
            except OSError:
                pass
        s.close()
    except OSError as e:
        log(f"(monitor unavailable: {e})")
    return b"".join(out)


def _ipv4_checksum(data):
    """Standard IPv4/ICMP checksum over big-endian 16-bit words."""
    if len(data) & 1:
        data += b"\0"
    total = sum((data[i] << 8) | data[i + 1] for i in range(0, len(data), 2))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def _tcp_frame(source, destination, sport, dport, seq, ack, flags, data):
    """One IPv4/TCP frame for the virtio link endpoint (EtherType prefix)."""
    tcp = bytearray(20)
    tcp[0:2] = sport.to_bytes(2, "big")
    tcp[2:4] = dport.to_bytes(2, "big")
    tcp[4:8] = seq.to_bytes(4, "big")
    tcp[8:12] = ack.to_bytes(4, "big")
    tcp[12] = 0x50                       # five 32-bit words, no options
    tcp[13] = flags
    tcp[14:16] = (8192).to_bytes(2, "big")
    pseudo = (source + destination + b"\0\x06" +
              (len(tcp) + len(data)).to_bytes(2, "big"))
    tcp[16:18] = _ipv4_checksum(pseudo + bytes(tcp) + data).to_bytes(2, "big")

    ip = bytearray(20)
    ip[0] = 0x45
    total = len(ip) + len(tcp) + len(data)
    ip[2:4] = total.to_bytes(2, "big")
    ip[4:6] = b"\x12\x34"
    ip[8] = 64
    ip[9] = 6
    ip[12:16] = source
    ip[16:20] = destination
    ip[10:12] = _ipv4_checksum(bytes(ip)).to_bytes(2, "big")
    return b"\x08\0" + bytes(ip) + bytes(tcp) + data


def marker_retransmits(content, marker):
    """True when `marker`'s line reports at least one segment replay."""
    for line in content.splitlines():
        if marker in line and "retransmits=" in line:
            try:
                return int(line.split("retransmits=", 1)[1].split()[0]) >= 1
            except (IndexError, ValueError):
                return False
    return False


def start_virtio_link(port_out=5560, port_in=5561):
    """Host-side endpoint for the guest's virtio-net link self-test.

    QEMU's `socket,udp=` backend hands the test harness a frame as a 2-byte
    EtherType followed by the Layer-2 payload (the MAC addresses are added on
    the way back into the guest). Answering ARP and ICMP here makes the boot
    marker prove a real PCI DMA round-trip without depending on the quirks of
    QEMU's user-mode slirp on a particular host.
    """
    import socket
    import threading

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind(("127.0.0.1", port_out))
    except OSError as e:
        log(f"(virtio link responder unavailable: {e})")
        sock.close()
        return None
    sock.settimeout(0.5)
    guest = ("127.0.0.1", port_in)
    stop = threading.Event()

    def reply_arp(payload):
        if len(payload) < 28 or payload[6:8] != b"\0\1":   # request only
            return None
        sha, sip, tip = payload[8:14], payload[14:18], payload[24:28]
        mac = bytes([0x52, 0x55, tip[0], tip[1], tip[2], tip[3]])
        return (b"\x08\x06" + b"\0\1\x08\0\x06\x04\0\2" + mac + tip +
                sha + sip)

    def reply_icmp(payload):
        if len(payload) < 28 or payload[9] != 1 or payload[12:16] != b"\n\0\2\17":
            return None
        icmp = bytearray(payload[20:])
        if icmp[0] != 8:
            return None
        icmp[0] = 0                    # echo reply
        icmp[2:4] = b"\0\0"
        checksum = _ipv4_checksum(bytes(icmp))
        icmp[4:6] = bytes([checksum >> 8, checksum & 0xFF])
        ip = bytearray(20)
        ip[0] = 0x45
        total = len(ip) + len(icmp)
        ip[2:4] = bytes([total >> 8, total & 0xFF])
        ip[4:6] = b"\x12\x34"
        ip[8] = 64
        ip[9] = 1
        ip[12:16] = payload[12:16]     # guest address
        ip[16:20] = b"\n\0\2\2"        # 10.0.2.2, the virtual router
        ip[10:12] = b"\0\0"
        checksum = _ipv4_checksum(bytes(ip))
        ip[10:12] = bytes([checksum >> 8, checksum & 0xFF])
        return b"\x08\0" + bytes(ip) + bytes(icmp)

    # One minimal TCP server for the link test. The kernel asks for 12 bytes on
    # port 8080; the reply is what the Haku marker checks. The first SYN is
    # dropped on purpose so the guest's retry timer has to send it again: the
    # marker's retransmits= field proves that path, not just the handshake.
    link = {"dropped_syn": False, "peer": None, "server_seq": 0x4000,
            "replied": False}

    def reply_tcp(payload):
        if len(payload) < 40 or (payload[0] >> 4) != 4 or payload[9] != 6:
            return None
        ihl = (payload[0] & 0x0F) * 4
        if ihl < 20 or len(payload) < ihl + 20:
            return None
        tcp = payload[ihl:]
        doff = (tcp[12] >> 4) * 4
        if doff < 20 or len(tcp) < doff:
            return None
        guest, gateway = payload[12:16], payload[16:20]
        sport = int.from_bytes(tcp[0:2], "big")
        dport = int.from_bytes(tcp[2:4], "big")
        if dport != 8080:
            return None
        pseudo = (guest + gateway + b"\0\x06" +
                  len(tcp).to_bytes(2, "big") + tcp)
        if _ipv4_checksum(pseudo) != 0:
            return None                # the guest must compute a real checksum
        seq = int.from_bytes(tcp[4:8], "big")
        flags = tcp[13]
        data = tcp[doff:]

        def reply(server_seq, ack, flag, body=b""):
            # Answers travel the other way: the 10.0.2.2 endpoint is the
            # source and the guest address is the destination.
            return _tcp_frame(gateway, guest, 8080, sport,
                              server_seq, ack, flag, body)

        if flags & 0x02 and not flags & 0x10:          # SYN
            if not link["dropped_syn"]:
                link["dropped_syn"] = True
                return None
            link["peer"] = sport
            link["server_seq"] = 0x4001
            return [reply(0x4000, seq + 1, 0x12)]
        if link["peer"] is None:
            return None
        if flags & 0x01:                                # FIN
            return [reply(link["server_seq"], seq + 1, 0x11)]
        if data:
            ack = seq + len(data)
            if link["replied"]:
                return [reply(link["server_seq"], ack, 0x10)]
            link["replied"] = True
            frames = [reply(link["server_seq"], ack, 0x10),
                      reply(link["server_seq"], ack, 0x18,
                            b"HAKU-TCP-REPLY")]
            link["server_seq"] += len(b"HAKU-TCP-REPLY")
            return frames
        return None

    def serve():
        while not stop.is_set():
            try:
                data, _ = sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 2:
                continue
            payload = data[2:]
            frame = None
            if data[:2] == b"\x08\x06":
                frame = reply_arp(payload)
            elif data[:2] == b"\x08\0" and len(payload) >= 20:
                if payload[9] == 1:
                    frame = reply_icmp(payload)
                elif payload[9] == 6:
                    frame = reply_tcp(payload)
            if frame:
                if isinstance(frame, (list, tuple)):
                    frames = frame
                else:
                    frames = [frame]
                try:
                    for one in frames:
                        sock.sendto(one, guest)
                except OSError:
                    break

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    return stop


def take_screenshot(port, path):
    """Ask QEMU's human monitor for a PPM screenshot (best effort)."""
    blob = monitor_cmd(port, [f"screendump {path}"])
    time.sleep(1.0)
    if os.path.exists(path):
        log(f"screenshot: {path}")
    elif blob:
        log(f"(screendump produced no file; monitor said: {blob[-200:]!r})")


def find_tool(name, fallbacks, label):
    found = shutil.which(name)
    if found:
        return found
    for path in fallbacks:
        if os.path.isfile(path):
            return path
    sys.exit(f"Tool not found: {label}")


def shell_busybox(explicit):
    """Path to a static i386 busybox, fetching one on first use.

    The binary is 1 MiB and belongs to someone else, so it is cached under
    build/ and never committed. `--busybox=PATH` points the build at a local
    copy instead, which is what an offline machine or CI wants.
    """
    if explicit:
        if not os.path.isfile(explicit):
            sys.exit(f"no such busybox: {explicit}")
        return explicit
    cached = os.path.join(BUILD, "busybox")
    if os.path.isfile(cached) and os.path.getsize(cached) > 0:
        return cached
    log("no busybox cached; fetching a static musl build (Alpine x86)")
    rc = subprocess.run([sys.executable,
                         os.path.join(ROOT, "tools", "getbusybox.py"),
                         cached]).returncode
    if rc != 0:
        sys.exit("could not obtain busybox; pass --busybox=PATH")
    return cached


def shell_busybox64(explicit):
    """Path to a static x86-64 busybox, fetching one on first use.

    The x86-64 image has no musl toolchain in this build, so the binary comes
    from Alpine's x86_64 repository. It is cached under build/ and never
    committed; `--busybox64=PATH` points at a local copy for offline runs.
    """
    if explicit:
        if not os.path.isfile(explicit):
            sys.exit(f"no such busybox64: {explicit}")
        return explicit
    cached = os.path.join(BUILD, "busybox64")
    if os.path.isfile(cached) and os.path.getsize(cached) > 0:
        return cached
    log("no x64 busybox cached; fetching a static musl build (Alpine x86_64)")
    rc = subprocess.run([sys.executable,
                         os.path.join(ROOT, "tools", "getbusybox64.py"),
                         cached]).returncode
    if rc != 0:
        sys.exit("could not obtain x64 busybox; pass --busybox64=PATH")
    return cached


def build_shell_image(py, user_elf, busybox, command):
    """FAT12 image holding busybox and, optionally, the boot command line.

    The kernel picks /disk/BUSYBOX over the initramfs when it is present, so
    this image needs no archive: the ramfs root, /dev and /proc are mounted
    either way, and busybox is the whole userland.
    """
    image = os.path.join(BUILD, "haku_shell.img")
    args = [py, os.path.join(ROOT, "tools", "mkfat12.py"),
            user_elf, image, f"BUSYBOX={busybox}"]
    if command is not None:
        cmd_path = os.path.join(BUILD, "init.cmd")
        with open(cmd_path, "w", encoding="ascii", newline="\n") as f:
            f.write(command + "\n")
        args.append(f"INIT.CMD={cmd_path}")
    run(args)
    log(f"shell image ready ({os.path.getsize(image)} bytes, "
        f"busybox {os.path.getsize(busybox)} bytes)")
    return image


def write_rootfs_tar(path, entries):
    """Pack the same tree as a tar so a host can inspect or unpack it.

    Entries are (name, source-or-None); None marks a directory. Timestamps and
    owners are fixed so the archive is byte-identical across builds.
    """
    import tarfile

    with tarfile.open(path, "w", format=tarfile.GNU_FORMAT) as archive:
        for name, source in entries:
            info = tarfile.TarInfo(name)
            info.uid = 0
            info.gid = 0
            info.uname = "root"
            info.gname = "root"
            info.mtime = 0
            if source is None:
                info.type = tarfile.DIRTYPE
                info.mode = 0o755
                archive.addfile(info)
                continue
            info.mode = 0o755 if name in ("INIT", "BIN/BUSYBOX") else 0o644
            info.size = os.path.getsize(source)
            with open(source, "rb") as handle:
                archive.addfile(info, handle)


def build_rootfs_image(py, init_elf, busybox, command):
    """Stage the Linux-shaped tree and pack it as a FAT12 volume plus a tar.

    The volume is what QEMU mounts as /: /INIT is pid 1, /BIN/BUSYBOX the
    whole userland, /ETC/{MOTD,PROFILE,RC} the text /INIT reads, and /DEV,
    /PROC, /TMP the mount points the kernel fills. FAT12 names are 8.3, so
    the tree is upper case here; the filesystem folds case, which is what
    makes /etc/rc and /bin/busybox work from user space. The tar is the same
    tree for a host, so the image can be inspected without QEMU.
    """
    stage = os.path.join(BUILD, "rootfs")
    os.makedirs(stage, exist_ok=True)
    texts = [
        ("ETC/MOTD",
         "HakuKernel rootfs\n"
         "32-bit x86 port, FAT12 root, busybox 1.37\n"
         "applets run as `/bin/busybox APP` (the volume has no symlinks)\n"
         "type `exit` to stop the guest\n"),
        ("ETC/PROFILE",
         "PATH=/bin\n"
         "HOME=/\n"
         "TERM=linux\n"
         "PS1=haku# \n"
         "export PATH HOME TERM PS1\n"),
        ("README.TXT",
         "HakuKernel rootfs tree\n"
         "\n"
         "INIT            pid 1, reads /etc/motd and /etc/rc\n"
         "BIN/BUSYBOX     static musl busybox; every applet is this file\n"
         "ETC/MOTD        banner /INIT prints\n"
         "ETC/PROFILE     login shell environment\n"
         "ETC/RC          boot command, when built with --check or --cmd\n"
         "DEV, PROC       mount points for devfs and procfs\n"
         "TMP             scratch space\n"),
    ]
    if command is not None:
        texts.append(("ETC/RC", command + "\n"))
    entries = []
    for name, text in texts:
        source = os.path.join(stage, name.replace("/", "_").lower())
        with open(source, "w", encoding="ascii", newline="\n") as handle:
            handle.write(text)
        entries.append((name, source))

    image = os.path.join(BUILD, "haku_rootfs.img")
    run([py, os.path.join(ROOT, "tools", "mkfat12.py"), "--empty", image,
         f"INIT={init_elf}", f"BIN/BUSYBOX={busybox}"]
        + [f"{name}={source}" for name, source in entries]
        + [f"--dir={name}" for name in ("DEV", "PROC", "TMP")])
    write_rootfs_tar(os.path.join(BUILD, "haku_rootfs.tar"),
                     [("BIN", None), ("DEV", None), ("ETC", None),
                      ("PROC", None), ("TMP", None),
                      ("INIT", init_elf), ("BIN/BUSYBOX", busybox)]
                     + entries)
    log(f"rootfs image ready ({os.path.getsize(image)} bytes, "
        f"busybox {os.path.getsize(busybox)} bytes)")
    return image


def build_x64_fs(py, image, exec_elf, module_image, romfs_image, init_elf,
                 busybox64, ap64_elf, shell_command=None):
    """Seed the x86-64 disk: a FAT12 volume with the boot archive on it.

    The kernel mounts FAT12 at /disk, reads /disk/INITRD, and unpacks it into
    the RAM filesystem that becomes /. The archive therefore carries what the
    boot tests open by absolute path: HELLO.TXT with the 16-byte marker,
    PATTERN.BIN with three pages of a byte pattern, INIT.ELF (the C program
    built against user/lib64 that the kernel starts first), AP64.ELF (the
    same library linked into a tiny probe the kernel pins to an AP),
    X64MOD.HKM (the
    packed module the loader reads and relocates), ROMFS.HKM (the read-only
    filesystem module the capability test mounts at /rom), and
    etc/banner.txt for the ring-3 initramfs check. USER.ELF stays on the
    FAT12 volume only: it is the program execve() runs, it is deliberately
    larger than one page-cache slot, and execve() streams it from the disk
    rather than through the initramfs. BUSYBOX is there for the same reason —
    a 1 MiB musl binary does not fit the 128 KiB initramfs or RAM root — and is
    the x64 musl probe: the ring-3 test execs `/disk/BUSYBOX echo` to prove a
    real static Linux userland can start on this port. The pattern is the same
    (offset*37+11) & 0xFF formula boot64.c uses to verify it.

    The FAT12 volume keeps its own copies of HELLO.TXT and PATTERN.BIN so the
    kernel can prove that /disk and / reach two different backends. The image
    is rebuilt on every x64 run because the kernel also writes /disk/NOTE.TXT
    into it.
    """
    hello = b"HAKU64-FILE-OK\r\n"
    pattern = bytes(((i * 37 + 11) & 0xFF) for i in range(3 * 4096))
    banner = b"Haku x86-64 initramfs\n/etc/banner.txt\n"
    hello_path = os.path.join(BUILD, "haku64_hello.txt")
    pattern_path = os.path.join(BUILD, "haku64_pattern.bin")
    banner_path = os.path.join(BUILD, "haku64_banner.txt")
    archive = os.path.join(BUILD, "initrd64.cpio")
    with open(hello_path, "wb") as f:
        f.write(hello)
    with open(pattern_path, "wb") as f:
        f.write(pattern)
    with open(banner_path, "wb") as f:
        f.write(banner)
    network_path = network_config_path()

    # cpio "newc" archive. Directories first so the entries below resolve
    # without an intermediate mkdir; the kernel creates parents anyway.
    # /bin/busybox -> /disk/BUSYBOX is the anchor the applet links created by
    # `busybox --install -s /bin` point at ("ls" -> "busybox"); seeding it in
    # the archive also exercises the CPIO symlink entry at boot.
    run([py, os.path.join(ROOT, "tools", "mkcpio.py"), archive,
         "--dir=tmp", "--dir=dev", "--dir=disk", "--dir=bin",
         "--link=bin/busybox=/disk/BUSYBOX",
         f"HELLO.TXT={hello_path}", f"PATTERN.BIN={pattern_path}",
         f"INIT.ELF={init_elf}", f"AP64.ELF={ap64_elf}",
         f"X64MOD.HKM={module_image}", f"ROMFS.HKM={romfs_image}",
         f"etc/banner.txt={banner_path}", f"etc/network={network_path}"])
    if os.path.getsize(archive) > 32 * 4096:
        raise SystemExit("x64 initramfs exceeds the 128 KiB cached-file limit")

    seed = [f"HELLO.TXT={hello_path}", f"PATTERN.BIN={pattern_path}",
            f"INITRD={archive}", f"USER.ELF={exec_elf}",
            f"INIT.ELF={init_elf}", f"AP64.ELF={ap64_elf}",
            f"X64MOD.HKM={module_image}", f"BUSYBOX={busybox64}",
            f"ROMFS.HKM={romfs_image}"]
    if shell_command is not None:
        # The kernel reads this one-line command and makes it PID 1's argv,
        # exactly as the 32-bit shell image does.
        cmd_path = os.path.join(BUILD, "init64.cmd")
        with open(cmd_path, "w", encoding="ascii", newline="\n") as f:
            f.write(shell_command + "\n")
        seed.append(f"INIT.CMD={cmd_path}")
    run([py, os.path.join(ROOT, "tools", "mkfat12.py"), "--empty", image]
        + seed)
    log(f"x64 FAT12 seed disk ready ({os.path.getsize(image)} bytes, "
        f"initramfs {os.path.getsize(archive)} bytes)")


def build_x64(py, memory_mb, smp_cpus, mode, busybox64_path=None,
              boot_command=None, boot_check=False, probe_init=None,
              expectations=None):
    """Build haku64.img through CMake, then boot it when `mode` asks for a run.

    The entry path, memory subsystem, interrupts, per-process address spaces,
    the scheduler, ring-3 entry, the six-argument syscall ABI, the ELF64
    loader, a FAT12 disk, the module loader and its device/filesystem
    capabilities are all 64-bit. `mode` is "build" (compile and lay out the
    images), "run" (boot with a QEMU window), "headless" (boot, capture the
    serial log and assert the marker list), "shell" (boot into busybox, with
    `boot_command` as PID 1's command line) or "probe" (run `probe_init`
    instead of the library self-test as /INIT.ELF and assert `expectations`
    on top of the x64 boot markers).
    """
    art = cmake_build(["haku64"])["x64"]
    img = art["image"]
    serial = os.path.join(BUILD, "serial64.log")
    fs_img = os.path.join(BUILD, "haku64_fs.img")
    busybox64 = shell_busybox64(busybox64_path)
    build_x64_fs(py, fs_img, art["user_exec"], art["module"], art["romfs"],
                 probe_init or art["init_elf"], busybox64, art["ap_elf"],
                 shell_command=boot_command if mode == "shell" else None)

    # 5. boot it when asked. qemu-system-i386 refuses long mode without a
    #    64-bit CPU model, so every x64 boot uses the x86_64 binary;
    #    writethrough keeps the guest's disk writes in the host file when
    #    QEMU is killed.
    qemu = find_tool("qemu-system-x86_64",
                     [r"C:\Program Files\qemu\qemu-system-x86_64.exe"], "QEMU")
    base = [qemu, "-m", str(memory_mb), "-cpu", "qemu64",
            "-smp", str(smp_cpus),
            "-drive", f"file={img},format=raw,if=floppy,index=0",
            "-drive", f"file={fs_img},format=raw,if=ide,"
                      "index=0,media=disk,cache=writethrough",
            "-boot", "order=a", "-no-reboot"]
    link_stop = None
    if mode == "headless":
        # The loopback stack needs no hardware; the virtio-net marker proves
        # the same IPv4 code over a real PCI NIC. A local UDP endpoint answers
        # ARP and ICMP on QEMU's socket backend so the round-trip is
        # deterministic on every host (slirp is not always cooperative).
        link_stop = start_virtio_link()
        if link_stop:
            base += ["-device", "virtio-net-pci,netdev=hn0",
                     "-netdev", "socket,id=hn0,"
                     "udp=127.0.0.1:5560,localaddr=127.0.0.1:5561"]
        # If the endpoint could not bind (another run is using the ports),
        # attach no NIC at all: the kernel then reports HAKU64-VIRTIO-SKIP
        # instead of failing a link nobody is answering.
    if mode == "build":
        log("x64 build ready: haku64.img + build/haku64_fs.img (not booted)")
        return
    if mode == "run":
        log("Booting Haku x86-64 in QEMU (close the window to return)...")
        subprocess.run(base)
        return

    if mode == "shell":
        if not boot_check:
            # Interactive: hand the console to busybox in a QEMU window with
            # the PS/2 keyboard, exactly like `run` does for the 32-bit image.
            log("Booting Haku x86-64 in QEMU (close the window to return)...")
            log("busybox ash is pid 1: type a command at the prompt, exit to stop")
            subprocess.run(base)
            return
        if os.path.exists(serial):
            os.remove(serial)
        proc = subprocess.Popen(base + ["-display", "none",
                                        "-serial", f"file:{serial}"])
        timeout = float(os.environ.get("HAKU_SHELL_TIMEOUT", "300"))
        reached = wait_for_serial(serial, "X64-SHELL-DONE", timeout)
        proc.kill()
        proc.wait()
        with open(serial, errors="replace") as f:
            content = f.read()
        log("--- serial log (x64 shell) ---")
        log(content)
        missing = [m for m in X64_SHELL_EXPECTED if m not in content]
        forbidden = [m for m in ("PANIC", "FAIL", "can't access tty",
                                 "job control turned off",
                                 "can't set tty process group")
                     if m in content]
        if not reached or missing or forbidden:
            sys.exit("X64 SHELL CHECK FAILED: "
                     f"done={reached} missing={missing} forbidden={forbidden}")
        log("X64 SHELL CHECK PASSED: " + ", ".join(X64_SHELL_EXPECTED))
        return

    if os.path.exists(serial):
        os.remove(serial)
    # The human monitor types the key the ring-3 console read blocks on and
    # captures the screen: the framebuffer console only proves itself in the
    # pixels, and the read test only completes when a real scancode arrives
    # through IRQ1. Port 5555 belongs to the 32-bit headless run.
    mon_port = 5556
    ppm = os.path.join(BUILD, "screen64.ppm")
    boot_timeout = float(os.environ.get("HAKU_X64_TIMEOUT", "60"))
    proc = subprocess.Popen(base + ["-display", "none",
                                    "-serial", f"file:{serial}",
                                    "-monitor",
                                    f"tcp:127.0.0.1:{mon_port},"
                                    "server=on,wait=off"])
    def type_after(marker, keys, what):
        """Wait for the guest's READY marker, then inject the keys."""
        if not wait_for_serial(serial, marker, boot_timeout):
            log(f"warning: the ring-3 program never asked for {what}")
            return False
        monitor_cmd(mon_port, keys)
        return True

    # Erase, then commit: the line discipline must deliver "x\n" only after
    # Enter and only after Backspace removed the 'a'.
    type_after("HAKU64-KEY-READY",
               ["sendkey a", "sendkey backspace", "sendkey x", "sendkey ret"],
               "a keystroke line")
    # Ctrl+D on the empty next line is the zero-length EOF read; Ctrl+C is a
    # signal, not a byte, so the read fails with EINTR and the handler runs on
    # the way back to user mode.
    type_after("HAKU64-KEY-EOF-READY", ["sendkey ctrl-d"], "^D")
    type_after("HAKU64-KEY-INTR-READY", ["sendkey ctrl-c"], "^C")
    # Extended keys: seed history, recall it, walk back and forward, then
    # review the scrollback the 80 printed rows pushed out of the grid. The
    # trailing 's' commits a line so the guest's blocked read returns after
    # the PageUp/PageDown keys have been pumped.
    type_after("HAKU64-HIST-READY",
               ["sendkey r", "sendkey e", "sendkey ret"], "history seed")
    type_after("HAKU64-HIST-RECALL-READY",
               ["sendkey up", "sendkey ret"], "history recall")
    type_after("HAKU64-HIST-CYCLE-READY",
               ["sendkey up", "sendkey up", "sendkey down", "sendkey ret"],
               "history cycle")
    if type_after("HAKU64-SCROLL-READY",
                  ["sendkey pgup", "sendkey pgup",
                   "sendkey pgdn", "sendkey pgdn",
                   "sendkey s", "sendkey ret"], "scroll keys"):
        wait_for_serial(serial, "HAKU64-SCROLL-UP: offset=2", boot_timeout)
        wait_for_serial(serial, "HAKU64-SCROLL-DOWN: offset=0", boot_timeout)
    reached = wait_for_serial(serial, "HAKU64-SELFTEST-OK", boot_timeout)
    monitor_cmd(mon_port, [f"screendump {ppm}"])
    proc.kill()
    proc.wait()
    if link_stop:
        link_stop.set()
    with open(serial, errors="replace") as f:
        content = f.read()
    log("--- serial log (x64) ---")
    log(content)
    required = ["HAKU64-BOOT-OK", "HAKU64-E820-OK", "HAKU64-PAGING-OK",
                "HAKU64-PERCPU-OK", "HAKU64-FRAME-OK", "HAKU64-HEAP-OK",
                "HAKU64-TERMINAL-OK: console=",
                "HAKU64-KBD-OK", "HAKU64-TTY-REDRAW-OK", "HAKU64-KEY-OK",
                "HAKU64-GDT-OK",
                "HAKU64-IDT-OK", "HAKU64-EXC-OK", "HAKU64-TIMER-OK",
                f"HAKU64-SMP-OK: cpus={smp_cpus}",
                "HAKU64-SMP-AP-OK cpu=1",
                "HAKU64-SMP-LOCK-OK",
                "HAKU64-SMP-AP-GDT-OK",
                "HAKU64-VM-OK", "HAKU64-PROC-OK",
                "HAKU64-SMP-SCHED-OK", "HAKU64-SMP-TLB-OK",
                "HAKU64-USER-OK",
                "HAKU64-SYSCALL-OK", "HAKU64-ELF-OK", "HAKU64-ELF-RUN-OK",
                "HAKU64-ELF-REJECT-OK", "HAKU64-ABI-OK", "HAKU64-NX-OK",
                "HAKU64-RTC-OK", "HAKU64-SYSCALL64-OK", "HAKU64-FS-OK",
                "HAKU64-VFS-OK", "HAKU64-SYMLINK-OK", "HAKU64-ANSI-OK",
                "HAKU64-INITRAMFS-OK", "HAKU64-DEVFS-OK",
                "HAKU64-PROCFS-OK",
                "HAKU64-USER-DEV-OK", "HAKU64-USER-INITRAMFS-OK",
                "HAKU64-USER-PROCFS-OK",
                "HAKU64-USER-TLS-OK",
                "HAKU64-USER-THREAD-OK",
                "HAKU64-USER-THREAD-JOIN-OK",
                "HAKU64-USER-PTHREAD-OK",
                "HAKU64-USER-DETACH-OK",
                "HAKU64-USER-ROBUST-OK",
                "HAKU64-USER-PIPE-OK",
                "HAKU64-USER-PIPE-SIGPIPE-OK",
                "HAKU64-USER-PIPE-BLOCK-OK",
                "HAKU64-USER-SIGNAL-OK",
                "HAKU64-USER-STOP-OK",
                "HAKU64-USER-TTY-OK",
                "HAKU64-USER-TTY-SIGNAL-OK",
                "HAKU64-USER-TTY-LINE-OK",
                "HAKU64-USER-TTY-EOF-OK",
                "HAKU64-USER-TTY-INTR-OK",
                "HAKU64-HIST-OK", "HAKU64-HIST-RECALL-OK",
                "HAKU64-HIST-CYCLE-OK", "HAKU64-SCROLL-OK",
                "HAKU64-SCROLL-UP: offset=2",
                "HAKU64-SCROLL-DOWN: offset=0",
                "HAKU64-USER-ERRNO-THREAD-OK",
                "HAKU64-USER-THREAD-EXEC-OK",
                "HAKU64-USER-THREAD-EXEC-IMAGE-OK",
                "HAKU64-FILE-OK", "HAKU64-DISK-OK", "HAKU64-FORK-OK",
                "HAKU64-COW-OK",
                "HAKU64-DUP-OK", "HAKU64-EXEC-OK", "HAKU64-EXEC-ARGS",
                "HAKU64-EXEC-LARGE",
                "HAKU64-BUSYBOX-OK",
                "HAKU64-THREAD-OK", "HAKU64-PORT-OK",
                "HAKU64-MODULE-OK", "HAKU64-MODULE-LIB-OK",
                "HAKU64-MODULE-LOAD-OK", "HAKU64-MODULE-REJECT-OK",
                "HAKU64-MODULE-DEV-OK",
                "HAKU64-MODULE-FS-OK", "HAKU64-MODULE-FS-RELEASE-OK",
                "HAKU64-USER-MODULE-OK",
                "HAKU64-MODULE-UNLOAD-OK", "HAKU64-LIBC-OK",
                "HAKU64-NET-OK", "HAKU64-USER-NET-OK",
                "HAKU64-NET-CONFIG-OK",
                "HAKU64-VIRTIO-OK", "HAKU64-NET-TCP-OK",
                "HAKU64-SELFTEST-OK"]
    ap64_markers = ["HAKU64-AP-CPU: running on 1",
                    "HAKU64-AP-TLS-OK", "HAKU64-AP-SIGNAL-OK",
                    "HAKU64-AP-SCHED-OK", "HAKU64-AP-EXIT-OK",
                    "HAKU64-AP-RUN-OK: cpu=1"]
    if smp_cpus >= 2:
        required += ap64_markers
    else:
        required.append("HAKU64-AP-SKIP: one CPU online")
    if smp_cpus == 1:
        # A uniprocessor run reports the two SMP scheduling tests as skipped,
        # and the AP markers cannot appear at all.
        required = [m for m in required if not m.startswith("HAKU64-SMP")]
    if not link_stop:
        # The host-side ARP/ICMP endpoint could not bind, so no NIC was
        # attached and the driver reports absence instead of failing.
        required = [m for m in required
                    if m not in ("HAKU64-VIRTIO-OK", "HAKU64-NET-CONFIG-OK",
                                 "HAKU64-NET-TCP-OK")]
        required.append("HAKU64-VIRTIO-SKIP: no virtio-net PCI device")
    if mode == "probe":
        # The probe replaces the library self-test as /INIT.ELF; only the boot
        # markers, its clean exit and the caller's expectations matter. The
        # disk-write and screendump checks belong to the full headless run.
        required = ["HAKU64-BOOT-OK", "HAKU64-INITRAMFS-OK",
                    "HAKU64-USER-OK", "HAKU64-LIBC-RUN-OK"]
        required += expectations or []
        missing = [m for m in required if m not in content]
        if "HAKU64-FAIL" in content or missing or not reached:
            sys.exit("X64 PROBE CHECK FAILED: "
                     f"done={reached} missing={', '.join(missing)}")
        log("X64 PROBE CHECK PASSED: " + ", ".join(required))
        return
    missing = [marker for marker in required if marker not in content]
    if link_stop and not marker_retransmits(content, "HAKU64-NET-TCP-OK"):
        missing.append("HAKU64-NET-TCP-OK without a retransmission")
    if "HAKU64-FAIL" in content:
        for line in content.splitlines():
            if "HAKU64-FAIL" in line:
                sys.exit(f"X64 CHECK FAILED: {line.strip()}")
    if "HAKU64-FB-OK" in content:
        # The console must have painted glyphs, not just reported the mode. The
        # foreground colour is the proof: the screen is a plain text grid, so a
        # few hundred pixels of it can only come from the font.
        if not os.path.exists(ppm):
            missing.append("framebuffer active but no screendump captured")
        elif not (ppm_count_color(ppm, (0xD0, 0xD0, 0xD0), 200) or
                  ppm_count_color(ppm, (0xAA, 0xAA, 0xAA), 200)):
            # 0xD0D0D0 is the boot foreground; after an SGR reset the
            # foreground is palette index 7, 0xAAAAAA.
            missing.append("no console text in the screendump")
        # The ANSI self-test paints the palette as background swatches just
        # before HAKU64-SELFTEST-OK: each colour is four whole cells, so a
        # few hundred exact pixels can only be the standard palette.
        if os.path.exists(ppm):
            for rgb, label in (((0xAA, 0x00, 0x00), "red"),
                               ((0x00, 0xAA, 0x00), "green"),
                               ((0x00, 0x00, 0xAA), "blue"),
                               ((0xFF, 0x55, 0x55), "bright red")):
                if not ppm_count_color(ppm, rgb, 200):
                    missing.append(f"no ANSI {label} swatch in the screendump")
    elif "HAKU64-FB-SKIP" not in content:
        missing.append("no framebuffer status line in the serial log")
    if missing or not reached:
        sys.exit("X64 CHECK FAILED: missing markers: " + ", ".join(missing))

    # The run created /disk/NOTE.TXT and flushed it through the ATA cache, so
    # a layout check of the host-side image proves the write reached the
    # volume, not just the kernel's page cache. The bytes are compared too:
    # a valid layout that spells the wrong marker would still be a bug.
    check = subprocess.run([py, os.path.join(ROOT, "tools", "lsfat12.py"),
                            "--check", fs_img], capture_output=True, text=True)
    print(check.stdout, end="")
    if check.returncode != 0:
        print(check.stderr, end="")
        sys.exit("X64 CHECK FAILED: the disk image is not valid after the run")
    note = subprocess.run([py, os.path.join(ROOT, "tools", "lsfat12.py"),
                           "--cat", "NOTE.TXT", fs_img], capture_output=True)
    if note.returncode != 0 or note.stdout != b"HAKU64-DISK-OK\r\n":
        sys.exit("X64 CHECK FAILED: /disk/NOTE.TXT did not reach the volume")
    log("X64 CHECK PASSED: " + ", ".join(required))


def run(cmd):
    log("+ " + " ".join(cmd))
    subprocess.run(cmd, check=True)


def ppm_count_color(path, rgb, minimum):
    """True when a binary PPM (P6) holds at least `minimum` pixels of an RGB
    triple. Used to prove the console painted glyphs rather than just
    reporting the mode: one character is already dozens of pixels, so a small
    threshold separates "text drawn" from "a stray pixel"."""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        return False
    fields = []
    index = 2
    while len(fields) < 3 and index < len(data):
        while index < len(data) and data[index:index + 1].isspace():
            index += 1
        if data[index:index + 1] == b"#":
            while index < len(data) and data[index:index + 1] != b"\n":
                index += 1
            continue
        start = index
        while index < len(data) and not data[index:index + 1].isspace():
            index += 1
        fields.append(int(data[start:index]))
    if len(fields) < 3:
        return False
    width, height, _maxval = fields
    pixels = data[index + 1:]
    red, green, blue = rgb
    count = 0
    for offset in range(0, min(len(pixels), width * height * 3) - 2, 3):
        if (pixels[offset] == red and pixels[offset + 1] == green
                and pixels[offset + 2] == blue):
            count += 1
            if count >= minimum:
                return True
    return False


def main():
    global NO_BUILD
    py = sys.executable

    raw_args = sys.argv[1:]
    positionals = [a for a in raw_args if not a.startswith("-")]
    mode = positionals[0] if positionals else "build"

    # x86-64 is the primary image and now owns the shell. --arch=i386 selects
    # the original 32-bit pipeline for comparison; rootfs and probe still run
    # there until their 64-bit counterparts land.
    arch = "x64"
    arch_explicit = False

    if mode == "inspect":
        # Read-only forensics: needs no toolchain, never builds anything.
        rest = [a for a in raw_args if a != "inspect"]
        if not any(a.lower().endswith(".img") for a in rest):
            rest = [os.path.join(BUILD, "haku_fs.img")] + rest
        rc = subprocess.run([sys.executable,
                             os.path.join(ROOT, "tools", "lsfat12.py"),
                             ] + rest).returncode
        sys.exit(rc)

    init_override = None
    expectations = []
    memory_mb = 512
    smp_cpus = 2
    smp_explicit = False
    busybox_path = None
    busybox64_path = None
    boot_command = None
    boot_check = False
    for flag in raw_args:
        if flag == "--fresh":
            continue
        if flag == "--no-build":
            NO_BUILD = True
            continue
        if flag == "--check":
            boot_check = True
            continue
        if flag.startswith("--busybox="):
            busybox_path = flag.split("=", 1)[1]
            continue
        if flag.startswith("--busybox64="):
            busybox64_path = flag.split("=", 1)[1]
            continue
        if flag.startswith("--cmd="):
            boot_command = flag.split("=", 1)[1]
            continue
        if flag.startswith("--init="):
            init_override = flag.split("=", 1)[1]
            continue
        if flag.startswith("--expect="):
            expectations.append(flag.split("=", 1)[1])
            continue
        if flag.startswith("--arch="):
            value = flag.split("=", 1)[1]
            if value not in ("x64", "i386"):
                sys.exit("--arch takes x64 or i386")
            arch = value
            arch_explicit = True
            continue
        if flag.startswith("--memory="):
            # The kernel sizes its direct map and frame pool from E820, so
            # the guest RAM is what it actually gets to use.
            value = flag.split("=", 1)[1]
            if not value.isdigit() or not 16 <= int(value) <= 4096:
                sys.exit("--memory=MB takes 16..4096 "
                         "(the kernel clips its direct map at 1020 MiB)")
            memory_mb = int(value)
            continue
        if flag.startswith("--smp="):
            # The per-CPU scheduler is validated at the default two CPUs; the
            # task table has sixteen slots and each CPU costs an idle task, so
            # more than eight would not fit the kernel's own limit.
            value = flag.split("=", 1)[1]
            if not value.isdigit() or not 1 <= int(value) <= 8:
                sys.exit("--smp=N takes 1..8 (the kernel's CPU limit)")
            smp_cpus = int(value)
            smp_explicit = True
            continue
        if flag.startswith("-"):
            sys.exit(f"unknown flag: {flag} (use --arch=x64|i386, --fresh, "
                     "--memory=MB, --smp=N, --init=PATH, --expect=MARKER, "
                     "--busybox=PATH, --busybox64=PATH, --cmd=TEXT, --check, "
                     "--no-build)")
    fresh = "--fresh" in raw_args
    if len(positionals) > 1:
        sys.exit(f"unexpected argument: {positionals[1]}")
    if mode == "probe":
        if not init_override:
            sys.exit("probe needs --init=PATH: the ELF to run as /init")
        if not os.path.isfile(init_override):
            sys.exit(f"no such file: {init_override}")
        if not expectations:
            sys.exit("probe needs at least one --expect=MARKER")
    elif mode == "shell":
        if boot_command is None:
            boot_command = (SHELL_CHECK_SCRIPT if boot_check
                            else SHELL_INTERACTIVE_SCRIPT)
        elif init_override or expectations:
            sys.exit("--init and --expect do not apply to `shell`")
    elif mode == "rootfs":
        if boot_check and boot_command is None:
            boot_command = ROOTFS_CHECK_SCRIPT
        if init_override or expectations:
            sys.exit("--init and --expect do not apply to `rootfs`")
    elif init_override or expectations:
        sys.exit("--init and --expect only apply to `probe`")
    if boot_check and mode not in ("shell", "rootfs"):
        sys.exit("--check only applies to `shell` and `rootfs`")

    if mode == "x64":
        build_x64(py, memory_mb, smp_cpus, "headless", busybox64_path)
        return

    # x86-64 is the primary image and now owns the shell. --arch=i386 keeps
    # the original 32-bit image for comparison; rootfs stays 32-bit for now.
    if mode == "shell" and arch == "x64":
        # The 32-bit scripts rely on symlinks and /proc/version, which this
        # port does not have. Use the multiplexer-driven equivalents unless
        # the caller supplied --cmd explicitly.
        if boot_command == SHELL_CHECK_SCRIPT:
            boot_command = X64_SHELL_CHECK_SCRIPT
        elif boot_command == SHELL_INTERACTIVE_SCRIPT:
            boot_command = X64_SHELL_INTERACTIVE_SCRIPT
        build_x64(py, memory_mb, smp_cpus, "shell", busybox64_path,
                  boot_command=boot_command, boot_check=boot_check)
        return

    if mode == "probe" and arch == "x64":
        build_x64(py, memory_mb, smp_cpus, "probe", busybox64_path,
                  probe_init=init_override, expectations=expectations)
        return

    if mode in ("probe", "shell", "rootfs"):
        arch = "i386"
    if mode in ("build", "run", "headless") and arch == "x64":
        build_x64(py, memory_mb, smp_cpus, mode, busybox64_path)
        return
    if smp_explicit and arch == "i386" and smp_cpus > 4:
        sys.exit("--smp=N takes 1..4 for the 32-bit image: the boot test "
                 "needs one task slot per AP")

    # Compilation, linking and the bootable images belong to CMake; this
    # half owns the data disks and the QEMU runs.
    art = cmake_build(["haku32"])["i386"]
    img = art["image"]
    user_elf = art["user_elf"]
    filesystem_image = os.path.join(BUILD, "haku_fs.img")
    spare_image = os.path.join(BUILD, "ata_spare.img")
    cpio_script = os.path.join(ROOT, "tools", "mkcpio.py")
    fat12_script = os.path.join(ROOT, "tools", "mkfat12.py")
    qemu = find_tool("qemu-system-i386",
                     [r"C:\Program Files\qemu\qemu-system-i386.exe"], "QEMU")

    if mode == "shell":
        filesystem_image = build_shell_image(py, user_elf,
                                             shell_busybox(busybox_path),
                                             boot_command)
    elif mode == "rootfs":
        filesystem_image = build_rootfs_image(py, art["rootfs_init"],
                                              shell_busybox(busybox_path),
                                              boot_command)

    # The initramfs holds the userland the kernel unpacks into its RAM
    # filesystem at boot: /init is the first program, and the helper programs
    # stay reachable under their old names so the existing tests exercise the
    # RAM filesystem instead of the data disk.
    initramfs_image = os.path.join(BUILD, "initrd.cpio")
    network_path = network_config_path()
    run([py, cpio_script, initramfs_image,
         f"init={init_override or user_elf}", f"HAKU.ELF={user_elf}",
         f"NEXT.ELF={art['exec_target']}", f"CHILD.ELF={art['child']}",
         f"VFORK.ELF={art['vfork_target']}", f"FAULT.ELF={art['fault']}",
         f"LIB.ELF={art['lib']}", f"AP.ELF={art['ap_elf']}",
         f"MODULE.HKM={art['module']}", f"HELLO.HKM={art['hello']}",
         f"ROMFS.HKM={art['romfs']}",
         f"etc/network={network_path}",
         "--dir=dev", "--dir=proc", "--dir=disk"])

    if mode in ("headless", "probe") or fresh or \
            not os.path.isfile(filesystem_image):
        if mode in ("headless", "probe") and os.path.isfile(filesystem_image):
            log(f"{mode}: recreating the data image "
                "(the run mutates the disk)")
        run([py, fat12_script, user_elf, filesystem_image,
             f"NEXT.ELF={art['exec_target']}", f"CHILD.ELF={art['child']}",
             f"FAULT.ELF={art['fault']}", f"LIB.ELF={art['lib']}",
             f"AP.ELF={art['ap_elf']}", f"VFORK.ELF={art['vfork_target']}",
             f"INITRD={initramfs_image}",
             f"MODULE.HKM={art['module']}", f"HELLO.HKM={art['hello']}",
             f"ROMFS.HKM={art['romfs']}"])
        log(f"FAT12 program disk ready "
            f"({os.path.getsize(filesystem_image)} bytes)")
    elif mode not in ("shell", "rootfs"):
        log(f"reusing data image {filesystem_image} "
            f"({os.path.getsize(filesystem_image)} bytes, "
            f"user files preserved; --fresh recreates it)")
        source_mtime = max(os.path.getmtime(entry) for entry in
                           (user_elf, art["exec_target"], art["child"],
                            art["vfork_target"], art["fault"], art["lib"],
                            art["ap_elf"], art["module"], art["hello"],
                            art["romfs"]))
        if source_mtime > os.path.getmtime(filesystem_image):
            log("WARNING: the CMake artifacts are newer than the data image - "
                "test ELFs on disk may be stale; rerun with --fresh")

    with open(spare_image, "wb") as f:
        f.truncate(1474560)

    disk = [qemu, "-m", str(memory_mb),
            "-smp", str(smp_cpus),
            "-drive", f"file={img},format=raw,if=floppy,index=0",
            "-drive", f"file={filesystem_image},format=raw,if=ide,index=0,media=disk",
            "-drive", f"file={spare_image},format=raw,if=ide,index=2,media=disk",
            "-boot", "order=a", "-no-reboot"]
    link_stop = None
    if mode == "headless":
        # Same deterministic PCI-NIC link as the x64 headless check: the
        # local UDP endpoint answers ARP and ICMP for the boot self-test.
        link_stop = start_virtio_link()
        if link_stop:
            disk += ["-device", "virtio-net-pci,netdev=hn0",
                     "-netdev", "socket,id=hn0,"
                     "udp=127.0.0.1:5560,localaddr=127.0.0.1:5561"]
    # CPU exception trace: shows every #GP/#PF/triple-fault with EIP.
    trace = ["-d", "int,cpu_reset", "-D", os.path.join(BUILD, "qemu.log")]
    if mode == "run":
        log("Booting Haku in QEMU (close the window to return)...")
        subprocess.run(disk)
    elif mode in ("shell", "rootfs") and not boot_check:
        if mode == "shell":
            log("Booting the Haku shell in QEMU (close the window to return)...")
            log("busybox ash is pid 1: type a command at the prompt")
        else:
            log("Booting the Haku rootfs in QEMU "
                "(close the window to return)...")
            log("/INIT starts /bin/busybox as pid 1; type exit to stop")
        subprocess.run(disk)
    elif mode in ("shell", "rootfs"):
        name = "shell" if mode == "shell" else "rootfs"
        done_marker, expected = (("SHELL-DONE", SHELL_EXPECTED)
                                 if mode == "shell"
                                 else ("ROOTFS-DONE", ROOTFS_EXPECTED))
        serial = os.path.join(BUILD, "serial.log")
        if os.path.exists(serial):
            os.remove(serial)
        proc = subprocess.Popen(disk + ["-display", "none",
                                        "-serial", f"file:{serial}"])
        reached = wait_for_serial(
            serial, done_marker,
            float(os.environ.get("HAKU_SHELL_TIMEOUT" if mode == "shell"
                                 else "HAKU_ROOTFS_TIMEOUT", "300")))
        proc.kill()
        proc.wait()
        with open(serial, errors="replace") as f:
            content = f.read()
        log(f"--- serial log ({name}) ---")
        log(content)
        missing = [marker for marker in expected if marker not in content]
        applets = None
        if mode == "shell":
            # The applet count is the one thing a marker cannot express: it
            # proves that /bin was filled and that a directory listing came
            # back through getdents, so a boot that reaches the prompt but
            # cannot run anything still fails here.
            applets = re.search(r"APPS:(\d+)", content)
            if not applets or int(applets.group(1)) < 100:
                missing.append("APPS:<count >= 100>")
        if "PANIC" in content or "FAIL" in content:
            for line in content.splitlines():
                if "PANIC" in line or "FAIL" in line:
                    log("  " + line.strip())
                    missing.append("no PANIC/FAIL")
        if mode == "shell":
            if "can't access tty" in content or \
                    "job control turned off" in content:
                missing.append("no tty warning")
            if "can't set tty process group" in content:
                missing.append("no process-group error")
        if missing or not reached:
            sys.exit(f"{name.upper()} CHECK FAILED: missing "
                     + ", ".join(missing))
        if mode == "shell":
            log(f"SHELL CHECK PASSED: busybox ash ran as pid 1, "
                f"{applets.group(1)} applets resolved through $PATH, "
                f"uname and /proc answered, job control enabled, "
                f"a foreground pipeline forked and ran")
        else:
            log("ROOTFS CHECK PASSED: /INIT ran as pid 1 on the FAT12 root, "
                "/etc/motd and /etc/rc were read, busybox parsed the script, "
                "applets ran, and /proc and / listed")
    elif mode in ("headless", "probe"):
        serial = os.path.join(BUILD, "serial.log")
        shot = os.path.join(BUILD, "screen.png")
        ppm = os.path.join(BUILD, "screen.ppm")
        if os.path.exists(serial):
            os.remove(serial)
        # Human monitor on TCP (for screendump now, sendkey later).
        MON_PORT = 5555
        proc = subprocess.Popen(disk + trace + ["-display", "none",
                                                 "-serial", f"file:{serial}",
                                        "-monitor", f"tcp:127.0.0.1:{MON_PORT},server=on,wait=off"])
        try:
            # The initial test process blocks once in read(0, ..., 1).
            # Waiting for the marker that the kernel prints at that moment
            # is deterministic: a fixed sleep lost the keystroke whenever
            # boot ran slower than the guess (a bigger guest RAM, a slower
            # CI runner), which showed up as a whole run of missing USER-*
            # markers. A probe does not read the console, so it gets no
            # keystroke.
            if mode == "headless":
                if not wait_for_serial(
                        serial, "SCHED-WAITQ-OK",
                        float(os.environ.get("HAKU_BOOT_DELAY", "15"))):
                    log("warning: pid 1 never parked on the console read")
                monitor_cmd(MON_PORT, ["sendkey x"])
            proc.wait(timeout=float(
                os.environ.get("HAKU_HEADLESS_TIMEOUT", "30")))
        except subprocess.TimeoutExpired:
            # Still alive: interrogate the CPU state, grab a screenshot, stop it.
            regs = monitor_cmd(MON_PORT, ["info registers", f"screendump {shot}",
                                              f"screendump {ppm}",
                                              "xp /3wx 0x500",
                                              "xp /64wx 0x11240",
                                              "xp /64wx 0x11980"])
            with open(os.path.join(BUILD, "regs.txt"), "wb") as f:
                f.write(regs)
            for line in regs.decode("utf-8", "replace").splitlines():
                if line.startswith(("EIP", "EAX", "CS ", "CR0", "EFL")):
                    log("  " + line.strip())
            if os.path.exists(shot):
                log(f"screenshot: {shot}")
            proc.kill()
            proc.wait()
        if link_stop:
            link_stop.set()
        time.sleep(0.5)
        if not os.path.exists(serial):
            sys.exit("no serial output captured")
        with open(serial, errors="replace") as f:
            content = f.read()
        log("--- serial log ---")
        log(content)
        # Commit-by-commit boot proof: every marker below must be present.
        # `probe` boots a program built elsewhere (a musl binary) and only
        # asserts the boot path plus the markers the caller named.
        # Per-CPU stage: one block per CPU, two CPUs scheduling two tasks,
        # and a TLB shootdown that reaches every other CPU. A uniprocessor
        # run reports the two scheduling tests as skipped and has no AP
        # markers at all, so the list is built from the CPU count.
        smp_markers = ["PERCPU-OK", "SMP-PERCPU-OK"]
        if smp_cpus >= 2:
            smp_markers += [f"SMP-OK cpus={smp_cpus}",
                            "SMP-AP-OK cpu=1",  # trampoline, then per-CPU GDT
                            "SMP-LOCK-OK",      # one lock across CPUs
                            "SMP-AP-GDT-OK",    # AP loaded its own TSS/IDT
                            "SMP-SCHED-OK",     # an AP ran its own task
                            "SMP-TLB-OK",       # shootdown reached every CPU
                            # A ring-3 task pinned to CPU 1: getcpu, TLS,
                            # signal delivery and its exit all run there.
                            "AP-CPU: running on 1", "AP-TLS-OK",
                            "AP-SIGNAL-OK", "AP-SCHED-OK", "AP-EXIT-OK",
                            "AP-RUN-OK: cpu=1"]
        else:
            smp_markers += ["SMP-OK cpus=1", "SMP-LOCK-OK",
                            "SMP-SCHED-SKIP", "SMP-TLB-SKIP",
                            "AP-SKIP: one CPU online"]
        headless_expected = [
            "HAKU-BOOT-OK",  # kernel_main reached
            "IDT-OK",        # 48 IDT gates loaded
            "EXC-03-BP",     # INT3 self-test dispatched through the IDT
            "INT3-RESUMED",  # handler returned, execution resumed
            "KLOG-LEVELS-OK",# leveled logging gates DEBUG at the INFO threshold
            "PAGING-OK",     # 8 MiB identity map, CR0.PG on, R/W probe passed
            "HEAP-OK",       # kmalloc/kfree/krealloc self-test passed
            "E820-OK",       # stage2 INT 15h map handoff verified
            "FRAME-OK",      # frame_alloc/free self-test passed
            "MEM-OK",        # direct map and frame pool sized from E820
            *smp_markers,
            "GDT-OK",        # kernel/user selectors and ring-0 TSS stack loaded
            "ELF-REJECT-OK", # malformed images and W+X segments were rejected
            "ELF-LOAD-OK",   # valid ELF32 PT_LOAD segments loaded to fresh CR3
            "USERMODE-READY",# user stack mapped in its own address space
            "ATA-OK primary-master LBA28",
            "ATA-SCAN-OK devices=2",
            "secondary-master LBA28", # spare disk on the second IDE channel
            "ATA-RECOVERY-OK",   # software reset + reread after a recovery
            "ATA-MULTI-OK",     # second channel device answers sector reads
            "ATA-CACHE-OK",     # repeated sector read served from the cache
            "FAT12-MOUNT-OK",
            "INITRAMFS-UNPACK-OK",
            "INITRAMFS-ROOT: ramfs is /, disk is /disk, /init is pid 1",
            "INIT-READ-OK name=init",
            "USERMODE-ENTER",# iret entered CPL 3
            "SCHED-READY tasks=1 kernel-stack=per-task",
            "SCHED-START pid=1",
            "SCHED-TIMER-OK",
            "SCHED-WAITQ-OK", # blocked read left the run queue; idle ran instead
            "USERMODE-OK",   # ELF32 user image executed POSIX-style syscalls
            "USER-SYSCALL-CHECKS-OK", # EFAULT/EBADF/EINVAL/ENOSYS + flag/fd/whence paths passed
            "USER-READ-OK",  # blocking read copied keyboard input to user memory
            "USER-FILE-IO-OK", # FAT12 create/write/read/seek/close passed
            "USER-FILE-OPS-OK", # unlink/rename/stat/fstat, open-file removed/renamed
            "USER-DUP-OK",   # dup/dup2 share one open file description
            "STDIO-OK",      # standard descriptors 0/1/2 installed on the console
            "USER-STDIO-OK", # stdio redirect via dup2, close, and restore
            "SPAWN-CHILD-RAN",
            "USER-FORK-OK",   # fork/wait4/exit_group round trip
            "USER-COW-OK",    # forked pages are private once either side writes
            "USER-VFORK-OK",  # vfork shares the space; parent wakes on exit/exec
            "VFORK-EXEC-RAN",
            "USER-WAITPID-OK child status=42 reaped",
            "USER-FD-INHERIT-OK", # spawn inherited fd 3; child exit closed it
            "USER-TIME-OK",  # gettimeofday reads ticks; nanosleep blocks until wake
            "USER-MEM-OK",   # brk grows/shrinks; mmap/munmap allocate and release pages
            "USER-DIR-OK",   # subdirectories, paths, and "."/".." resolution
            "USER-USAGE-OK", # getusage reports per-process memory and CPU counters
            "USER-PROT-OK",  # RX/read-only stores, unmapped reads, and freed pages fault
            "CRASH-REPORT-OK", # faulted user frame dumped with registers and CRs
            "EXECVE-OK pid=1", # exec replaced the image and preserved descriptors
            "USER-EXEC-TARGET-OK", # argv/envp stack and image replacement passed
            "USER-SIGNAL-OK", # kill/tkill/tgkill/sigaction/sigprocmask delivery
            "USER-MMAP-OK",  # mmap2/mprotect/mremap/madvise/set_thread_area
            "USER-FUTEX-OK", # futex wait/wake with a timeout
            "USER-THREAD-OK", # clone shares space/files, distinct tid, same pid
            "USER-PTHREAD-OK", # pthread create/join, mutex, condition variable
            "USER-DETACH-OK",  # a detached pthread frees its own pages
            "USER-ROBUST-OK",  # robust mutex EOWNERDEAD/consistent/poison
            "USER-ERRNO-THREAD-OK", # errno is per thread
            "USER-FS-ABI-OK", # openat/getdents64/chdir/pipe/poll/fcntl/termios
            "USER-ERRNO-OK", # error matrix: bad fd/pointer/path/argument
            "USER-INITRAMFS-OK", # ramfs root, long names, symlinks, devfs, procfs
            "SCHED-CONCURRENT-OK", # two tasks doing disk I/O at once
            "USER-LIB-OK",   # C library syscalls/strings/malloc/file I/O
            "USER-MODULE-OK", # init_module/delete_module loaded the demo module
            "HAKU-MODULE-OK", # the module's relocated ring-0 init really ran
            "HAKU-MODULE-EXIT", # delete_module called the module's exit hook
            "MODULE-LOAD-OK name=HAKU-DEMO",
            "MODULE-UNLOAD-OK name=HAKU-DEMO",
            "USER-MODDEV-OK",  # a module registered /dev/hello and it read back
            "HELLO-MODULE-OK",
            "HELLO-LIB-OK",    # the C module's runtime helpers computed correctly
            "USER-ROMFS-OK",   # a module mounted a read-only filesystem at /rom
            "ROMFS-MODULE-OK",
            "USER-EXIT-OK status=0 pid=1",
            "SCHED-REAP-OK",
            "FS-ERRORS-OK",  # missing/invalid/exists/badfd map to distinct errno
            "FS-EROFS-OK",   # read-only mount rejects every mutating path
            "FS-FILE-EDGE-OK", # empty files, exact-sector, span, partial writes
            "FS-CORRUPT-OK", # cut/bad/reserved/cyclic chains + data-full ENOSPC
            "FS-ATA-OK",     # ATA bounds/null transfers rejected
            "FS-STAT-OK",    # stat/fstat metadata: mode/size/nlink/blocks
            "FS-ROLLBACK-OK", # failed writes roll back size/clusters
            "FS-ENOSPC-OK",  # full root directory refused with ENOSPC
            "PIC-OK",        # 8259 remapped to 0x20/0x28
            "PIT-OK",        # 100 Hz timer programmed
            "KBD-OK",        # PS/2 keyboard IRQ1 handler installed
            "TERMINAL-OK",   # terminal/display abstraction selected a backend
            "TERMINAL-CSI-OK", # ESC[6n consumed and answered on stdin
            "ANSI-OK",         # SGR sequences set the 16-colour palette
            "NET-LOOPBACK-OK", # ICMP echo, UDP and TCP over the loopback stack
            "NET-CONFIG-OK",  # /etc/network static addressing applied to eth0
            "NET-VIRTIO-OK",  # ARP and ICMP over a real PCI virtio NIC
            "NET-TCP-OK",     # TCP connect + retransmission over that NIC
            "USER-NET-OK",   # socket syscalls from ring 3 on loopback
            "T+1s",          # hardware timer IRQs arriving
            "T+2s",
            "T+3s",
        ]
        if mode == "probe":
            expected = ["HAKU-BOOT-OK", "INITRAMFS-UNPACK-OK",
                        "INIT-READ-OK name=init", "USERMODE-ENTER"] + expectations
        else:
            expected = headless_expected
        if mode == "headless" and not link_stop:
            # No host-side ARP/ICMP endpoint means no NIC was attached; the
            # kernel reports the device as absent and the run skips the link.
            expected = [m for m in expected
                        if m not in ("NET-VIRTIO-OK", "NET-CONFIG-OK",
                                     "NET-TCP-OK")]
            expected.append("NET-VIRTIO-SKIP: no virtio-net PCI device")
        missing = [m for m in expected if m not in content]
        if mode == "headless" and link_stop and not marker_retransmits(
                content, "NET-TCP-OK"):
            missing.append("NET-TCP-OK without a retransmission")
        if "EXECVE-FAIL" in content:
            missing.append("successful execve did not return an error")
        if "KERNEL PANIC" in content:
            missing.append("kernel panicked during the headless run")
        # The framebuffer console proves itself on the screen: when the
        # graphics mode is live the log's own glyphs must show up in the
        # captured pixels, in the renderer's foreground colour.
        if "FB-OK" in content:
            if not os.path.exists(ppm):
                missing.append("framebuffer active but no screendump captured")
            elif not (ppm_count_color(ppm, (0xD0, 0xD0, 0xD0), 200) or
                      ppm_count_color(ppm, (0xAA, 0xAA, 0xAA), 200)):
                # After the SGR self-test's reset the foreground is
                # palette index 7 (0xAAAAAA) rather than the boot 0xD0D0D0.
                missing.append("no console text in the screendump")
        elif "FB-SKIP" not in content:
            missing.append("no framebuffer status line in the serial log")
        unexpected = [m for m in ("USER-SYSCALL-FAIL",
                                     "FS-ERROR-FAIL",
                                     "FS-EDGE-FAIL",
                                     "FS-CORRUPT-FAIL",
                                     "FS-ATA-FAIL",
                                     "FS-ROLLBACK-FAIL",
                                     "FS-ENOSPC-FAIL",
                                     "MUSL-FAIL",
                                     "ELF-LOAD-FAIL",
                                     "ELF-DISK-FAIL",
                                     "INITRAMFS-FAIL") if m in content]
        if not missing and not unexpected:
            log(("PROBE CHECK PASSED: " if mode == "probe"
                 else "HEADLESS CHECK PASSED: ") + ", ".join(expected))
            if mode == "probe":
                return
            # The guest just ran fault-injection restores and a root-fill
            # against this image: prove on the host side that mirrors,
            # chains, and allocation state are still consistent.
            log("--- post-run filesystem inspection ---")
            chk = subprocess.run(
                [py, os.path.join(ROOT, "tools", "lsfat12.py"),
                 "--check", filesystem_image],
                capture_output=True, text=True)
            print(chk.stdout, end="")
            if chk.returncode != 0:
                print(chk.stderr, end="")
                sys.exit("HEADLESS CHECK FAILED: "
                         "data image inconsistent after run")
        else:
            failures = []
            if missing:
                failures.append("missing markers: " + ", ".join(missing))
            if unexpected:
                failures.append("unexpected markers: " + ", ".join(unexpected))
            log("hint: inspect the disk with "
                "`python build.py inspect [--check] [IMAGE.img]`")
            sys.exit("HEADLESS CHECK FAILED: " + "; ".join(failures))
    elif mode != "build":
        sys.exit(f"unknown mode: {mode} "
                 f"(use: build | run [--fresh] | headless | shell | rootfs | "
                 f"probe | x64 | inspect [...]; --arch=i386 for the 32-bit "
                 f"kernel)")


if __name__ == "__main__":
    main()
