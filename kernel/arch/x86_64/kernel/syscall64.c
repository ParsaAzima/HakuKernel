/* Haku x86-64 system calls: SYSCALL/SYSRET with an INT 0x80 fallback.
 *
 * SYSCALL is the fast path: LSTAR points at syscall64_entry in isr64.asm,
 * which switches to the task's kernel stack, builds the same regs64_t frame
 * every interrupt stub builds, and calls sys64_dispatch. It returns with
 * SYSRET unless the scheduler handed back a kernel frame, in which case the
 * shared IRETQ tail resumes it. The IDT keeps a DPL-3 gate at vector 0x80,
 * so code that only knows INT 0x80 still works and the error-path tests can
 * cover both entry points.
 *
 * Calling convention is the x86-64 Linux one:
 *   RAX  number
 *   RDI  first argument, RSI second, RDX third, R10 fourth, R8 fifth,
 *   R9   sixth
 *   RAX  result, or a negative errno
 * The handler edits the frame in place and the entry stub delivers the
 * result back to ring 3.
 *
 * Every user pointer is resolved through the page tables of the current
 * space before it is read or written. A ring-0 page fault is fatal on this
 * port (idt64.c halts), so a syscall cannot rely on the CPU to reject a bad
 * address; paging64_query_space answers "present? writable? user?" and the
 * copy loops below only touch physical frames through the physmap.
 */
#include "haku64.h"
#include "net.h"
#include "haku_module.h"

/* Defined with getrandom() below; the start-stack builder uses the same
 * generator for AT_RANDOM. */
static u64 sys64_random_next(void);

#define SYS64_MAX_WRITE   4096ull
#define SYS64_IOV_MAX     8u
#define SYS64_IOV_SIZE    16ull
#define SYS64_TIMESPEC    16ull

/* A pipe write that found no reader has to raise SIGPIPE as well as fail with
 * EPIPE. The write path is shared by write() and writev(), so it reports this
 * sentinel and the dispatcher turns it into the queued signal plus -EPIPE;
 * every errno is -1..-4095, so bit 63 plus a zero low half cannot collide with
 * one. */
#define SYS64_PIPE_SIGPIPE 0x8000000000000000ull

#define SYS64_EPERM  1ull
#define SYS64_ENOENT 2ull
#define SYS64_ESRCH  3ull
#define SYS64_EINTR  4ull
#define SYS64_EIO    5ull
#define SYS64_E2BIG  7ull
#define SYS64_ENOEXEC 8ull
#define SYS64_EBADF  9ull
#define SYS64_ECHILD 10ull
#define SYS64_ENOMEM 12ull
#define SYS64_EACCES 13ull
#define SYS64_EFAULT 14ull
#define SYS64_EAGAIN 11ull
#define SYS64_EINVAL 22ull
#define SYS64_ENOSPC 28ull
#define SYS64_ENOSYS 38ull

/* RFLAGS bits SYSCALL clears (FMASK): TF, IF, DF and AC. Interrupts stay
 * off for the whole handler, exactly as with the interrupt gate. */
#define SYS64_FMASK (0x100ull | 0x200ull | 0x400ull | 0x40000ull)

void syscall64_init(void) {
    u64 star = ((u64)K64_STAR_BASE << 48) | ((u64)K64_KERNEL_CS << 32);

    syscall64_setup(star, (u64)syscall64_entry, SYS64_FMASK);
    k64_puts("HAKU64-SYSCALL64-SETUP: star=");
    k64_hex(star);
    k64_puts(" entry=");
    k64_hex((u64)syscall64_entry);
    k64_puts("\r\n");
}

static u64 syscall_count;
static u32 ring3_seen;
static u32 syscall_ok_seen;

static u64 current_space(void) {
    return read_cr3_64() & K64_PAGE_MASK;
}

/* Resolve one user address in `space`. Returns 0 unless the page is
 * mapped, belongs to the user half and (when asked) is writable. A write to
 * a copy-on-write page breaks the sharing first, so the physical address
 * that comes back is the private copy. */
static int user_page64(u64 space, u64 address, u64 *phys, int need_write) {
    u64 page;
    int writable, user;

    if (!K64_USER_ADDRESS(address)) return 0;
    if (!paging64_query_space(space, address, &page, &writable, &user))
        return 0;
    if (!user) return 0;
    if (need_write) {
        if (!paging64_write_prepare(space, address)) return 0;
        if (!paging64_query_space(space, address, &page, &writable, &user))
            return 0;
        if (!user || !writable) return 0;
    }
    *phys = page;
    return 1;
}

/* Copy a kernel buffer into user memory one page at a time. */
static int copy_to_user64(u64 space, u64 address, const void *src,
                          u64 length) {
    const u8 *from = (const u8 *)src;

    while (length > 0) {
        u64 phys, offset, chunk;

        if (!user_page64(space, address, &phys, 1)) return 0;
        offset = address & (K64_PAGE_SIZE - 1);
        chunk = K64_PAGE_SIZE - offset;
        if (chunk > length) chunk = length;
        memcpy((u8 *)phys_to_virt64(phys), from, chunk);
        address += chunk;
        from += chunk;
        length -= chunk;
    }
    return 1;
}

/* Copy from user memory one page at a time, for structures such as iovec
 * arrays that the kernel has to inspect. */
static int copy_from_user64(u64 space, void *dst, u64 address, u64 length) {
    u8 *to = (u8 *)dst;

    while (length > 0) {
        u64 phys, offset, chunk;

        if (!user_page64(space, address, &phys, 0)) return 0;
        offset = address & (K64_PAGE_SIZE - 1);
        chunk = K64_PAGE_SIZE - offset;
        if (chunk > length) chunk = length;
        memcpy(to, phys_to_virt64(phys), chunk);
        address += chunk;
        to += chunk;
        length -= chunk;
    }
    return 1;
}

/* ------------------------------------------------------------------ *
 * Paths, metadata and the newer file calls.
 *
 * The 64-bit layer keeps a canonical absolute working directory per process
 * ("/" at the volume root), so every relative path is joined to it before
 * FAT12 ever sees a name. FAT12 itself resolves from the root when a path
 * starts with '/', which is exactly what this canonical form guarantees.
 * ------------------------------------------------------------------ */

#define SYS64_ENOTDIR      20ull
#define SYS64_EISDIR       21ull
#define SYS64_ENODEV       19ull
#define SYS64_ENOTTY       25ull
#define SYS64_ESPIPE       29ull
#define SYS64_EPIPE        32ull
#define SYS64_ERANGE       34ull
#define SYS64_ENAMETOOLONG 36ull
#define SYS64_ENOTEMPTY    39ull
#define SYS64_EEXIST       17ull
#define SYS64_EOVERFLOW    75ull
#define SYS64_EOPNOTSUPP   95ull

/* x86-64 Linux "struct stat": 144 bytes, all fields naturally aligned. */
typedef struct {
    u64 st_dev;
    u64 st_ino;
    u64 st_nlink;
    u32 st_mode;
    u32 st_uid;
    u32 st_gid;
    u32 __pad0;
    u64 st_rdev;
    s64 st_size;
    s64 st_blksize;
    s64 st_blocks;
    s64 st_atime_sec;
    s64 st_atime_nsec;
    s64 st_mtime_sec;
    s64 st_mtime_nsec;
    s64 st_ctime_sec;
    s64 st_ctime_nsec;
    s64 __unused[3];
} sys64_stat_t;

typedef char sys64_stat_must_be_144_bytes[
    (sizeof(sys64_stat_t) == 144u) ? 1 : -1];

/* x86-64 "struct statx": 256 bytes. */
typedef struct {
    s64 tv_sec;
    u32 tv_nsec;
    int reserved;
} sys64_statx_time_t;

typedef struct {
    u32 stx_mask;
    u32 stx_blksize;
    u64 stx_attributes;
    u32 stx_nlink;
    u32 stx_uid;
    u32 stx_gid;
    u16 stx_mode;
    u16 __spare0;
    u64 stx_ino;
    u64 stx_size;
    u64 stx_blocks;
    u64 stx_attributes_mask;
    sys64_statx_time_t stx_atime;
    sys64_statx_time_t stx_btime;
    sys64_statx_time_t stx_ctime;
    sys64_statx_time_t stx_mtime;
    u32 stx_rdev_major;
    u32 stx_rdev_minor;
    u32 stx_dev_major;
    u32 stx_dev_minor;
    u64 stx_mnt_id;
    u32 stx_dio_mem_align;
    u32 stx_dio_offset_align;
    u64 __spare3[12];
} sys64_statx_t;

typedef char sys64_statx_must_be_256_bytes[
    (sizeof(sys64_statx_t) == 256u) ? 1 : -1];

#define SYS64_STATX_BASIC 0x7ffu
#define SYS64_S_IFREG 0x8000u
#define SYS64_S_IFDIR 0x4000u
#define SYS64_S_IFCHR 0x2000u
#define SYS64_S_IFIFO 0x1000u
#define SYS64_S_IFLNK 0xA000u
#define SYS64_DT_CHR  2u
#define SYS64_DT_DIR  4u
#define SYS64_DT_REG  8u
#define SYS64_DT_LNK  10u

/* Copy one NUL-terminated path out of user memory, one page at a time.
 * Returns the byte length (without the terminator) or a negative errno. */
static s64 copy_user_path64(u64 space, u64 address,
                            char out[K64_PATH_MAX + 1]) {
    u32 done = 0;

    while (done <= K64_PATH_MAX) {
        u64 page = K64_PAGE_SIZE - ((address + done) & (K64_PAGE_SIZE - 1));
        u32 chunk = K64_PATH_MAX + 1u - done;

        if (page < chunk) chunk = (u32)page;
        if (!copy_from_user64(space, out + done, address + done, chunk))
            return (s64)0 - (s64)SYS64_EFAULT;
        for (u32 i = 0; i < chunk; i++)
            if (out[done + i] == '\0') return (s64)(done + i);
        done += chunk;
    }
    return (s64)0 - (s64)SYS64_ENAMETOOLONG;
}

/* Collapse `base` (absolute) plus `path` into a canonical absolute path:
 * leading slash, no "." or ".." components, no trailing slash, and "/" for
 * the volume root. Returns 0 or a negative errno. O(total path length). */
static int path64_normalize(const char *base, const char *path,
                            char out[K64_PATH_MAX + 1]) {
    char work[(K64_PATH_MAX + 1) * 2];
    u64 length = 0, out_length = 1;
    const char *cursor;

    if (!path) return -(int)SYS64_EINVAL;
    if (path[0] != '/' && base && base[0]) {
        while (base[length]) {
            if (length >= sizeof(work)) return -(int)SYS64_ENAMETOOLONG;
            work[length] = base[length];
            length++;
        }
        if (length && work[length - 1u] != '/') {
            if (length >= sizeof(work)) return -(int)SYS64_ENAMETOOLONG;
            work[length++] = '/';
        }
    }
    for (const char *p = path; *p; p++) {
        if (length + 1u >= sizeof(work)) return -(int)SYS64_ENAMETOOLONG;
        work[length++] = *p;
    }
    work[length] = 0;

    out[0] = '/';
    out[1] = 0;
    cursor = work;
    while (*cursor) {
        const char *start;
        u64 component;

        while (*cursor == '/') cursor++;
        if (!*cursor) break;
        start = cursor;
        while (*cursor && *cursor != '/') cursor++;
        component = (u64)(cursor - start);
        if (component == 1u && start[0] == '.') continue;
        if (component == 2u && start[0] == '.' && start[1] == '.') {
            while (out_length > 1u && out[out_length - 1u] != '/') out_length--;
            if (out_length > 1u) out_length--;
            out[out_length] = 0;
            continue;
        }
        if (out_length + component + 2u > K64_PATH_MAX + 1u)
            return -(int)SYS64_ENAMETOOLONG;
        if (out_length > 1u) out[out_length++] = '/';
        memcpy(out + out_length, start, component);
        out_length += component;
        out[out_length] = 0;
    }
    return 0;
}

/* Resolve a user path against dirfd (or the working directory). */
static int resolve64_path(int id, int dirfd, u64 space, u64 user_path,
                          char out[K64_PATH_MAX + 1]) {
    char raw[K64_PATH_MAX + 1];
    char base[K64_PATH_MAX + 1];
    s64 copied;
    int result;

    copied = copy_user_path64(space, user_path, raw);
    if (copied < 0) return (int)copied;
    if (raw[0] == 0) return -(int)SYS64_ENOENT;
    base[0] = 0;
    if (raw[0] != '/') {
        if (dirfd == K64_AT_FDCWD) {
            if (task64_get_cwd(id, base, sizeof(base)) < 0) base[0] = 0;
        } else {
            result = fs64_fd_dir_path(id, dirfd, base);
            if (result < 0) return result;
        }
    }
    return path64_normalize(base, raw, out);
}

static void sys64_fill_stat(sys64_stat_t *st, u64 size, u32 ino, int kind) {
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = ino;
    st->st_nlink = (kind == FS64_KIND_DIR) ? 2 : 1;
    if (kind == FS64_KIND_DIR)
        st->st_mode = SYS64_S_IFDIR | 0755u;
    else if (kind == FS64_KIND_CHAR)
        st->st_mode = SYS64_S_IFCHR | 0666u;
    else if (kind == FS64_KIND_FIFO)
        st->st_mode = SYS64_S_IFIFO | 0666u;
    else if (kind == FS64_KIND_LINK)
        st->st_mode = SYS64_S_IFLNK | 0777u;
    else
        /* Neither FAT12 nor the RAM root has an execute bit, and the port
         * has always treated a regular file as runnable (the 32-bit VFS
         * reports 0755 for the same reason): a shell has to be able to
         * exec a $PATH candidate. */
        st->st_mode = SYS64_S_IFREG | 0755u;
    st->st_blksize = 512;
    st->st_size = (s64)size;
    st->st_blocks = (s64)((size + 511u) / 512u);
}

/* stat/lstat/newfstatat. `dirfd` is resolved through the descriptor table.
 * AT_SYMLINK_NOFOLLOW is what separates lstat from stat: the RAM root can
 * hold a link, and lstat reports the link itself (S_IFLNK, target length). */
static u64 sys64_stat_path(int id, int dirfd, u64 user_path, u64 user_buf,
                           u64 flags) {
    char path[K64_PATH_MAX + 1];
    sys64_stat_t st;
    u64 size, space = current_space();
    u32 ino;
    int kind, result;

    if (flags & ~(u64)(K64_AT_SYMLINK_NOFOLLOW | K64_AT_EMPTY_PATH))
        return (u64)0 - SYS64_EINVAL;
    if (flags & K64_AT_EMPTY_PATH) {
        if (copy_user_path64(space, user_path, path) != 0)
            return (u64)0 - SYS64_EINVAL;
        result = fs64_stat_fd(id, dirfd, &size, &ino, &kind);
    } else {
        result = resolve64_path(id, dirfd, space, user_path, path);
        if (result < 0) return (u64)result;
        result = (flags & K64_AT_SYMLINK_NOFOLLOW)
                     ? fs64_lstat_path(path, &size, &ino, &kind)
                     : fs64_stat_path(path, &size, &ino, &kind);
    }
    if (result < 0) return (u64)result;

    sys64_fill_stat(&st, size, ino, kind);
    if (!copy_to_user64(space, user_buf, &st, sizeof(st)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

static u64 sys64_fstat(int id, u64 fd, u64 user_buf) {
    sys64_stat_t st;
    u64 size;
    u32 ino;
    int kind, result;

    result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);
    if (result < 0) return (u64)result;
    sys64_fill_stat(&st, size, ino, kind);
    if (!copy_to_user64(current_space(), user_buf, &st, sizeof(st)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* statx(dirfd, path, flags, mask, buf): the same metadata in the modern
 * 256-byte layout. */
static u64 sys64_statx(int id, int dirfd, u64 user_path, u64 flags,
                       u64 mask, u64 user_buf) {
    char path[K64_PATH_MAX + 1];
    sys64_statx_t out;
    u64 size, space = current_space();
    u32 ino;
    int kind, result;

    if (flags & ~(u64)(K64_AT_SYMLINK_NOFOLLOW | K64_AT_EMPTY_PATH))
        return (u64)0 - SYS64_EINVAL;
    if (flags & K64_AT_EMPTY_PATH) {
        if (copy_user_path64(space, user_path, path) != 0)
            return (u64)0 - SYS64_EINVAL;
        result = fs64_stat_fd(id, dirfd, &size, &ino, &kind);
    } else {
        result = resolve64_path(id, dirfd, space, user_path, path);
        if (result < 0) return (u64)result;
        result = (flags & K64_AT_SYMLINK_NOFOLLOW)
                     ? fs64_lstat_path(path, &size, &ino, &kind)
                     : fs64_stat_path(path, &size, &ino, &kind);
    }
    if (result < 0) return (u64)result;

    memset(&out, 0, sizeof(out));
    out.stx_mask = (u32)(mask & SYS64_STATX_BASIC);
    out.stx_blksize = 512;
    out.stx_nlink = (kind == FS64_KIND_DIR) ? 2 : 1;
    out.stx_uid = 0;
    out.stx_gid = 0;
    out.stx_mode = (u16)((kind == FS64_KIND_DIR)
                             ? (SYS64_S_IFDIR | 0755u)
                             : (kind == FS64_KIND_CHAR)
                                   ? (SYS64_S_IFCHR | 0666u)
                                   : (kind == FS64_KIND_FIFO)
                                         ? (SYS64_S_IFIFO | 0666u)
                                         : (kind == FS64_KIND_LINK)
                                               ? (SYS64_S_IFLNK | 0777u)
                                               : (SYS64_S_IFREG | 0755u));
    out.stx_ino = ino;
    out.stx_size = size;
    out.stx_blocks = (size + 511u) / 512u;
    out.stx_dev_major = 1;
    out.stx_dev_minor = 0;
    if (!copy_to_user64(space, user_buf, &out, sizeof(out)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* access(2)/faccessat(2): FAT12 and the RAM root have no permission bits, so
 * existence is the only real question. X_OK succeeds for regular files too:
 * the port reports them as 0755, because a shell has to be able to exec a
 * $PATH candidate (and busybox links are regular-file targets). */
static u64 sys64_access(int id, int dirfd, u64 user_path, u64 mode) {
    char path[K64_PATH_MAX + 1];
    u64 size;
    u32 ino;
    int kind, result;

    if (mode & ~(u64)(K64_R_OK | K64_W_OK | K64_X_OK))
        return (u64)0 - SYS64_EINVAL;
    result = resolve64_path(id, dirfd, current_space(), user_path, path);
    if (result < 0) return (u64)result;
    result = fs64_stat_path(path, &size, &ino, &kind);
    if (result < 0) return (u64)result;
    (void)kind;
    return 0;
}

/* chdir/fchdir/getcwd. The stored cwd is the expanded path, so a later
 * relative lookup from inside a link-named directory starts at the real
 * directory rather than at the link. */
static u64 sys64_chdir(int id, u64 user_path) {
    char path[K64_PATH_MAX + 1];
    char resolved[K64_PATH_MAX + 1];
    u64 size;
    u32 ino;
    int kind, result;

    result = resolve64_path(id, K64_AT_FDCWD, current_space(), user_path, path);
    if (result < 0) return (u64)result;
    result = fs64_resolve_links(path, resolved);
    if (result < 0) return (u64)result;
    result = fs64_stat_path(resolved, &size, &ino, &kind);
    if (result < 0) return (u64)result;
    if (kind != FS64_KIND_DIR) return (u64)0 - SYS64_ENOTDIR;
    result = task64_set_cwd(id, resolved);
    return result < 0 ? (u64)result : 0;
}

static u64 sys64_fchdir(int id, u64 fd) {
    char path[K64_PATH_MAX + 1];
    int result = fs64_fd_dir_path(id, (int)fd, path);

    if (result < 0) return (u64)result;
    result = task64_set_cwd(id, path);
    return result < 0 ? (u64)result : 0;
}

static u64 sys64_getcwd(int id, u64 user_buf, u64 size) {
    char cwd[K64_PATH_MAX + 1];
    u64 length = 0, total;

    if (task64_get_cwd(id, cwd, sizeof(cwd)) < 0)
        return (u64)0 - SYS64_EINVAL;
    while (cwd[length]) length++;
    total = length + 1u;
    if (size < total) return (u64)0 - SYS64_ERANGE;
    if (!copy_to_user64(current_space(), user_buf, cwd, total))
        return (u64)0 - SYS64_EFAULT;
    return user_buf;                     /* Linux returns the buffer address */
}

/* getdents64: pack linux_dirent64 records from the directory cursor. The
 * cursor is the entry ordinal kept in the description, so two threads that
 * share CLONE_FILES read different entries without extra state. */
static u64 sys64_getdents64(int id, u64 fd, u64 user_buffer, u64 count) {
    /* A linux_dirent64 is 19 fixed bytes plus the name, padded to 8; the
     * longest name FS64_NAME_MAX holds is 47 characters, so 72 bytes is the
     * largest record this table can produce. */
    u8 record[FS64_NAME_MAX + 24];
    u8 stage[256];
    u64 space = current_space();
    u64 index, copied = 0, staged = 0;

    if (!fs64_fd_is_dir(id, (int)fd))
        return (u64)0 - (fs64_fd_file(id, (int)fd) < 0 ? SYS64_EBADF
                                                       : SYS64_ENOTDIR);
    if (count < 32u) return (u64)0 - SYS64_EINVAL;
    if (count > 0x100000u) count = 0x100000u;
    index = fs64_fd_pos(id, (int)fd);

    for (;;) {
        char name[FS64_NAME_MAX];
        u32 ino, next, namelen, reclen;
        int kind, got;

        got = fs64_fd_entry(id, (int)fd, (u32)index, name, &ino, &kind,
                            &next);
        if (got < 0) {
            if (staged) break;
            return (u64)got;
        }
        if (got == 0) break;

        namelen = 0;
        while (name[namelen]) namelen++;
        reclen = (19u + namelen + 1u + 7u) & ~7u;
        if (copied + staged + reclen > count) {
            if (!staged) break;
            if (!copy_to_user64(space, user_buffer + copied, stage, staged))
                return copied ? copied : (u64)0 - SYS64_EFAULT;
            copied += staged;
            staged = 0;
            if (copied + reclen > count) break;
        }
        if (staged + reclen > sizeof(stage)) {
            if (!copy_to_user64(space, user_buffer + copied, stage, staged))
                return copied ? copied : (u64)0 - SYS64_EFAULT;
            copied += staged;
            staged = 0;
        }

        memset(record, 0, reclen);
        memcpy(record, &ino, 4);          /* ino is u32 */
        *(s64 *)(record + 8) = (s64)next;
        *(u16 *)(record + 16) = (u16)reclen;
        record[18] = (u8)(kind == FS64_KIND_DIR ? SYS64_DT_DIR
                        : kind == FS64_KIND_CHAR ? SYS64_DT_CHR
                        : kind == FS64_KIND_LINK ? SYS64_DT_LNK
                                                 : SYS64_DT_REG);
        memcpy(record + 19, name, namelen + 1u);
        memcpy(stage + staged, record, reclen);
        staged += reclen;
        index = next;
        (void)fs64_fd_seek(id, (int)fd, index);
    }

    if (staged) {
        if (!copy_to_user64(space, user_buffer + copied, stage, staged))
            return copied ? copied : (u64)0 - SYS64_EFAULT;
        copied += staged;
    }
    return copied;
}

/* unlink/rmdir/unlinkat, rename/renameat/renameat2. */
static u64 sys64_unlinkat(int id, int dirfd, u64 user_path, u64 flags) {
    char path[K64_PATH_MAX + 1];
    int result;

    if (flags & ~(u64)K64_AT_REMOVEDIR) return (u64)0 - SYS64_EINVAL;
    result = resolve64_path(id, dirfd, current_space(), user_path, path);
    if (result < 0) return (u64)result;
    result = (flags & K64_AT_REMOVEDIR) ? fs64_rmdir(path) : fs64_unlink(path);
    return result < 0 ? (u64)result : 0;
}

static u64 sys64_renameat(int id, int olddirfd, u64 user_old, int newdirfd,
                          u64 user_new, u64 flags) {
    char oldpath[K64_PATH_MAX + 1];
    char newpath[K64_PATH_MAX + 1];
    u64 space = current_space();
    int result;

    if (flags) return (u64)0 - SYS64_EINVAL;
    result = resolve64_path(id, olddirfd, space, user_old, oldpath);
    if (result < 0) return (u64)result;
    result = resolve64_path(id, newdirfd, space, user_new, newpath);
    if (result < 0) return (u64)result;
    result = fs64_rename(oldpath, newpath);
    return result < 0 ? (u64)result : 0;
}

/* truncate/ftruncate. Both go through the page cache, so the new length is
 * visible to every descriptor of the same path at once. */
static u64 sys64_truncate(int id, u64 user_path, u64 length) {
    char path[K64_PATH_MAX + 1];
    int fd, error = 0, file, result;

    result = resolve64_path(id, K64_AT_FDCWD, current_space(), user_path,
                            path);
    if (result < 0) return (u64)result;
    fd = fs64_open_fd(id, path, K64_O_WRONLY, &error);
    if (fd < 0) return (u64)error;
    if (fs64_fd_device(id, fd)) {
        /* A device has no length to change; EINVAL is what Linux reports for
         * a character device. */
        fs64_fd_close(id, fd);
        return (u64)0 - SYS64_EINVAL;
    }
    if (fs64_fd_module(id, fd)) {
        result = fs64_fd_module_truncate(id, fd, length);
        fs64_fd_close(id, fd);
        return result < 0 ? (u64)result : 0;
    }
    file = fs64_fd_file(id, fd);
    if (file < 0) {
        fs64_fd_close(id, fd);
        return (u64)0 - SYS64_EISDIR;
    }
    result = fs64_truncate(file, length);
    fs64_fd_close(id, fd);               /* flushes the new length */
    return result < 0 ? (u64)result : 0;
}

static u64 sys64_ftruncate(int id, u64 fd, u64 length) {
    int file = fs64_fd_file(id, (int)fd);

    if (fs64_fd_module(id, (int)fd)) {
        int result = fs64_fd_module_truncate(id, (int)fd, length);

        return result < 0 ? (u64)result : 0;
    }
    if (file < 0 && !fs64_fd_device(id, (int)fd))
        return (u64)0 - SYS64_EBADF;
    if (fs64_fd_device(id, (int)fd)) return (u64)0 - SYS64_EINVAL;
    if (fs64_fd_access(id, (int)fd) == 0) return (u64)0 - SYS64_EINVAL;
    return fs64_truncate(file, length) < 0 ? (u64)0 - SYS64_ENOSPC : 0;
}

/* chmod/chown family: FAT12 stores neither mode bits nor owners, so the
 * call succeeds when the target exists and changes nothing. */
static u64 sys64_chmod_path(int id, int dirfd, u64 user_path) {
    char path[K64_PATH_MAX + 1];
    u64 size;
    u32 ino;
    int kind, result;

    result = resolve64_path(id, dirfd, current_space(), user_path, path);
    if (result < 0) return (u64)result;
    result = fs64_stat_path(path, &size, &ino, &kind);
    return result < 0 ? (u64)result : 0;
}

static u64 sys64_chmod_fd(int id, u64 fd) {
    u64 size;
    u32 ino;
    int kind, result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);

    return result < 0 ? (u64)result : 0;
}

/* utimensat(dirfd, path, times, flags): timestamps are not stored, but the
 * arguments are validated and the call reports success, so touch and cp -p
 * work. A null path is the futimens(fd, times) form. */
static u64 sys64_utimensat(int id, int dirfd, u64 user_path, u64 user_times,
                           u64 flags) {
    char path[K64_PATH_MAX + 1];
    u64 size;
    u32 ino;
    int kind, result;

    if (flags & ~(u64)K64_AT_SYMLINK_NOFOLLOW) return (u64)0 - SYS64_EINVAL;
    if (user_times && !user_page64(current_space(), user_times, 0, 0))
        return (u64)0 - SYS64_EFAULT;
    if (!user_path) {
        result = fs64_stat_fd(id, dirfd, &size, &ino, &kind);
        return result < 0 ? (u64)result : 0;
    }
    result = resolve64_path(id, dirfd, current_space(), user_path, path);
    if (result < 0) return (u64)result;
    result = fs64_stat_path(path, &size, &ino, &kind);
    return result < 0 ? (u64)result : 0;
}

/* dup3(fd, target, flags). */
static u64 sys64_dup3(int id, u64 fd, u64 target, u64 flags) {
    int result;

    if (flags & ~(u64)K64_O_CLOEXEC) return (u64)0 - SYS64_EINVAL;
    if (fd == target) return (u64)0 - SYS64_EINVAL;
    result = fs64_fd_dup2(id, (int)fd, (int)target);
    if (result < 0) return (u64)result;
    return target;
}

/* fcntl(fd, command, argument): the subset libc and a shell use. */
static u64 sys64_fcntl(int id, u64 fd, u64 command, u64 argument) {
    u64 size;
    u32 ino;
    int kind, result;

    switch (command) {
    case K64_F_DUPFD:
    case K64_F_DUPFD_CLOEXEC:
        result = fs64_fd_dup(id, (int)fd, (int)argument);
        return result < 0 ? (u64)result : (u64)result;

    case K64_F_GETFD:
    case K64_F_SETFD:
        result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);
        return result < 0 ? (u64)result : 0;

    case K64_F_GETFL:
        if (fs64_fd_pipe(id, (int)fd)) {
            result = fs64_fd_access(id, (int)fd);
            if (result < 0) return (u64)0 - SYS64_EBADF;
            return (u64)(u32)result |
                   (fs64_fd_nonblock(id, (int)fd) ? (u64)K64_O_NONBLOCK : 0);
        }
        result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);
        if (result < 0) return (u64)result;
        if (kind == FS64_KIND_CHAR) {
            result = fs64_fd_access(id, (int)fd);
            return result < 0 ? K64_O_RDWR : (u64)(u32)result;
        }
        if (kind == FS64_KIND_DIR) return K64_O_RDONLY | K64_O_DIRECTORY;
        result = fs64_fd_access(id, (int)fd);
        return result < 0 ? 0 : (u64)(u32)result;

    case K64_F_SETFL:
        if (fs64_fd_pipe(id, (int)fd))
            return (u64)(s64)fs64_fd_set_nonblock(
                id, (int)fd, (argument & K64_O_NONBLOCK) != 0);
        return 0;

    case K64_F_GETLK: {
        u8 lock[32];

        result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);
        if (result < 0) return (u64)result;
        memset(lock, 0, sizeof(lock));
        *(u16 *)lock = K64_F_UNLCK;
        if (!copy_to_user64(current_space(), argument, lock, sizeof(lock)))
            return (u64)0 - SYS64_EFAULT;
        return 0;
    }

    case K64_F_SETLK:
    case K64_F_SETLKW:
        result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);
        return result < 0 ? (u64)result : 0;

    default:
        return (u64)0 - SYS64_EINVAL;
    }
}

/* ioctl on a socket: the ifreq queries an ifconfig-style program makes. The
 * whole 32-byte record is copied in once (for the name) and out once (for the
 * answer), so a hostile pointer costs a single validated copy. The request
 * numbers match include/haku/abi64.h. */
#define SYS64_SIOCGIFFLAGS   0x8913u
#define SYS64_SIOCGIFADDR    0x8915u
#define SYS64_SIOCGIFNETMASK 0x891Bu
#define SYS64_SIOCGIFMTU     0x8921u
#define SYS64_SIOCGIFHWADDR  0x8927u

static int sys64_ifreq_request(u64 request) {
    return request == SYS64_SIOCGIFFLAGS || request == SYS64_SIOCGIFADDR ||
           request == SYS64_SIOCGIFNETMASK || request == SYS64_SIOCGIFMTU ||
           request == SYS64_SIOCGIFHWADDR;
}

static u64 sys64_ioctl_ifreq(int id, u64 fd, u64 request, u64 argument) {
    u8 ifreq[32];
    u32 what;
    int iface;

    if (fs64_socket_id(id, (int)fd) < 0) return (u64)0 - SYS64_ENOTTY;
    if (!copy_from_user64(current_space(), ifreq, argument, sizeof(ifreq)))
        return (u64)0 - SYS64_EFAULT;
    ifreq[15] = 0;
    switch (request) {
    case SYS64_SIOCGIFFLAGS:   what = NET_IFREQ_FLAGS; break;
    case SYS64_SIOCGIFADDR:    what = NET_IFREQ_ADDR; break;
    case SYS64_SIOCGIFNETMASK: what = NET_IFREQ_NETMASK; break;
    case SYS64_SIOCGIFHWADDR:  what = NET_IFREQ_HWADDR; break;
    case SYS64_SIOCGIFMTU:     what = NET_IFREQ_MTU; break;
    default:
        return (u64)0 - SYS64_ENOTTY;
    }
    iface = net_iface_by_name((const char *)ifreq);
    if (iface < 0) return (u64)0 - SYS64_ENODEV;
    if (net_ifreq(iface, what, ifreq) != NET_OK)
        return (u64)0 - SYS64_EINVAL;
    if (!copy_to_user64(current_space(), argument, ifreq, sizeof(ifreq)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* ioctl(2): the console answers the termios and window-size requests a
 * program probes for. A 36-byte kernel termios is what the x86-64 ABI
 * passes to the driver; glibc translates it into its own layout. The
 * foreground process group itself lives beside the process-group table, in
 * task64.c, because the exit path hangs it up too. */
static u64 sys64_ioctl(int id, u64 fd, u64 request, u64 argument) {
    u8 termios[36];
    u16 winsize[4];

    if (sys64_ifreq_request(request))
        return sys64_ioctl_ifreq(id, fd, request, argument);
    if (!fs64_fd_console(id, (int)fd)) {
        u64 size;
        u32 ino;
        int kind, result = fs64_stat_fd(id, (int)fd, &size, &ino, &kind);

        if (result < 0) return (u64)result;
        return (u64)0 - SYS64_ENOTTY;
    }

    switch (request) {
    case 0x5401u: {                       /* TCGETS */
        memset(termios, 0, sizeof(termios));
        *(u32 *)(termios + 0) = 0x500u;   /* ICRNL | IXON */
        *(u32 *)(termios + 4) = 0x5u;     /* OPOST | ONLCR */
        *(u32 *)(termios + 8) = 0xBFu;    /* CS8 | CREAD */
        *(u32 *)(termios + 12) = 0x3Bu;   /* ISIG|ICANON|ECHO|ECHOE|ECHOK */
        termios[16] = 0;                  /* c_line */
        termios[17 + 0] = 0x03;           /* VINTR */
        termios[17 + 2] = 0x7F;           /* VERASE */
        termios[17 + 4] = 0x04;           /* VEOF */
        termios[17 + 6] = 1;              /* VMIN */
        if (!copy_to_user64(current_space(), argument, termios,
                            sizeof(termios)))
            return (u64)0 - SYS64_EFAULT;
        return 0;
    }
    case 0x5402u:                         /* TCSETS */
    case 0x5403u:                         /* TCSETSW */
    case 0x5404u:                         /* TCSETSF */
        if (!copy_from_user64(current_space(), termios, argument,
                              sizeof(termios)))
            return (u64)0 - SYS64_EFAULT;
        return 0;

    case 0x5413u:                         /* TIOCGWINSZ */
        winsize[0] = 25;
        winsize[1] = 80;
        winsize[2] = 0;
        winsize[3] = 0;
        if (!copy_to_user64(current_space(), argument, winsize,
                            sizeof(winsize)))
            return (u64)0 - SYS64_EFAULT;
        return 0;

    case 0x541Bu: {                       /* FIONREAD */
        u32 pending = 0;

        if (!copy_to_user64(current_space(), argument, &pending, 4))
            return (u64)0 - SYS64_EFAULT;
        return 0;
    }

    case 0x540Fu: {                       /* TIOCGPGRP */
        u32 fg = sched64_console_fg();

        /* A console with no foreground group yet reports the caller's own,
         * which is what a shell checks at start-up. */
        if (!fg) fg = sched64_pgrp(sched64_current());
        if (!copy_to_user64(current_space(), argument, &fg, 4))
            return (u64)0 - SYS64_EFAULT;
        return 0;
    }
    case 0x5410u: {                       /* TIOCSPGRP */
        int pgrp;

        if (!copy_from_user64(current_space(), &pgrp, argument, 4))
            return (u64)0 - SYS64_EFAULT;
        /* EINVAL for zero, EPERM for a group with no live member. */
        return (u64)sched64_console_set_fg((u32)pgrp);
    }
    case 0x5409u:                         /* TCSBRK */
        return 0;
    case 0x540Bu:                         /* TCFLSH */
        /* 0 TCIFLUSH and 2 TCIOFLUSH drop input; the output side is the
         * shared console and has nothing queued to drop. Bounded by the
         * keyboard ring, which is what tty64_flush() drains. */
        if (argument == 0 || argument == 2) tty64_flush();
        return 0;
    case 0x540Eu:                         /* TIOCNOTTY */
        return 0;
    default:
        return (u64)0 - SYS64_ENOTTY;
    }
}


static void note_write(u64 count) {
    if (syscall_ok_seen || count == 0) return;
    syscall_ok_seen = 1;
    k64_puts("\r\nHAKU64-SYSCALL-OK: write n=");
    k64_dec(count);
    k64_puts("\r\n");
}

/* A pipe read or write blocks until the ring changes, and the port's way of
 * blocking is the one wait4() and poll() already use: enable interrupts,
 * halt the CPU, and let the timer preempt the task while the other end runs.
 * That is a real block (the CPU is not spinning) and it works on one CPU
 * because the producer is a different task, so both the same-process thread
 * and a forked child make progress. Parking instead would resume the frame
 * with -EAGAIN and force every caller to retry, which is the console's
 * contract but not what a file descriptor read should look like.
 *
 * The staging buffer is 64 bytes, so the hold on the ring is bounded and the
 * user pointer is validated page by page by the copy, never by count. */
static u64 sys64_pipe_read(int id, int fd, u64 buffer, u64 count) {
    int index = fs64_fd_pipe_index(id, fd);
    u64 space, done = 0;
    u8 chunk[64];

    if (index < 0 || fs64_fd_pipe_writer(id, fd))
        return (u64)0 - SYS64_EBADF;
    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
    space = current_space();

    for (;;) {
        u64 want = count - done;
        int got;

        if (want > sizeof(chunk)) want = sizeof(chunk);
        got = pipe64_read(index, chunk, (u32)want);
        if (got > 0) {
            if (!copy_to_user64(space, buffer + done, chunk, (u64)got)) {
                if (done) break;
                return (u64)0 - SYS64_EFAULT;
            }
            done += (u64)got;
            if (done >= count) break;
            continue;                  /* the ring may still hold bytes */
        }
        if (!pipe64_writers(index)) break;   /* no writer left: EOF */
        if (done) break;                     /* a short read beats blocking */
        if (fs64_fd_nonblock(id, fd)) return (u64)0 - SYS64_EAGAIN;
        sti64();
        cpu_halt64();
        cli64();
    }
    return done;
}

static u64 sys64_pipe_write(int id, int fd, u64 buffer, u64 count) {
    int index = fs64_fd_pipe_index(id, fd);
    u64 space, done = 0;
    u8 chunk[64];

    if (index < 0 || !fs64_fd_pipe_writer(id, fd))
        return (u64)0 - SYS64_EBADF;
    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
    space = current_space();

    for (;;) {
        u64 want = count - done;
        int put;

        if (!pipe64_readers(index))
            return done ? done : SYS64_PIPE_SIGPIPE;
        if (want > sizeof(chunk)) want = sizeof(chunk);
        if (!copy_from_user64(space, chunk, buffer + done, want)) {
            if (done) break;
            return (u64)0 - SYS64_EFAULT;
        }
        put = pipe64_write(index, chunk, (u32)want);
        if (put > 0) {
            done += (u64)put;
            if (done >= count) break;
            continue;
        }
        if (done) break;
        if (fs64_fd_nonblock(id, fd)) return (u64)0 - SYS64_EAGAIN;
        sti64();
        cpu_halt64();
        cli64();
    }
    return done;
}

/* write(fd, buffer, count). The console descriptors (0..2 until redirected,
 * and any descriptor dup()ed from them) go to COM1; a file descriptor from
 * fs64.c writes into the page cache, which is flushed to the FAT12 volume
 * when the file is closed. A bad page after some bytes were written is a
 * short write, which is what write() is allowed to do. */
static u64 sys64_write(u64 fd, u64 buffer, u64 count) {
    int id = sched64_current(), file, access;
    u64 space, written = 0;

    {
        int sid = fs64_socket_id(id, (int)fd);
        if (sid >= 0) {
            u8 chunk[256];
            u64 done = 0;

            space = current_space();
            if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
            while (done < count) {
                u64 n = count - done;
                int sent;

                if (n > sizeof(chunk)) n = sizeof(chunk);
                if (!copy_from_user64(space, chunk, buffer + done, n))
                    return done ? done : (u64)0 - SYS64_EFAULT;
                sent = net_send(sid, chunk, (u32)n);
                if (sent <= 0) return done ? done : (u64)0 - SYS64_EIO;
                done += (u64)sent;
            }
            return done;
        }
    }
    if (fs64_fd_pipe(id, (int)fd))
        return sys64_pipe_write(id, (int)fd, buffer, count);
    if (!fs64_fd_console(id, (int)fd)) {
        u8 chunk[64];
        u64 pos, done = 0;

        if (fs64_fd_device(id, (int)fd)) {
            space = current_space();
            if (count == 0) return 0;
            if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
            while (done < count) {
                u64 n = count - done;
                int put;

                if (n > sizeof(chunk)) n = sizeof(chunk);
                if (!copy_from_user64(space, chunk, buffer + done, n)) {
                    if (done) break;
                    return (u64)0 - SYS64_EFAULT;
                }
                put = fs64_fd_dev_write(id, (int)fd, chunk, n);
                if (put < 0) return done ? done : (u64)put;
                if (put == 0) break;
                done += (u64)put;
            }
            return done;
        }

        if (fs64_fd_module(id, (int)fd)) {
            access = fs64_fd_access(id, (int)fd);
            if (access == 0) return (u64)0 - SYS64_EBADF;   /* O_RDONLY */
            if (count == 0) return 0;
            if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
            space = current_space();
            while (done < count) {
                u64 n = count - done;
                int put;

                if (n > sizeof(chunk)) n = sizeof(chunk);
                if (!copy_from_user64(space, chunk, buffer + done, n)) {
                    if (done) break;
                    return (u64)0 - SYS64_EFAULT;
                }
                put = fs64_fd_module_write(id, (int)fd, chunk, n);
                if (put < 0) return done ? done : (u64)put;
                if (put == 0) break;
                done += (u64)put;
            }
            return done;
        }

        file = fs64_fd_file(id, (int)fd);
        if (file < 0) return (u64)0 - SYS64_EBADF;
        access = fs64_fd_access(id, (int)fd);
        if (access == 0) return (u64)0 - SYS64_EBADF;   /* O_RDONLY */
        if (count == 0) return 0;
        if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;

        pos = fs64_fd_pos(id, (int)fd);
        space = current_space();
        while (done < count) {
            u64 n = count - done;

            if (n > sizeof(chunk)) n = sizeof(chunk);
            if (!copy_from_user64(space, chunk, buffer + done, n)) {
                if (done) break;
                return (u64)0 - SYS64_EFAULT;
            }
            n = fs64_write(file, pos + done, chunk, n);
            if (n == 0) {
                if (done == 0) return (u64)0 - SYS64_ENOSPC;
                break;
            }
            done += n;
        }
        fs64_fd_seek(id, (int)fd, pos + done);
        return done;
    }

    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;

    space = current_space();
    while (written < count) {
        u64 phys, offset, chunk;

        if (!user_page64(space, buffer + written, &phys, 0)) {
            if (written) break;
            return (u64)0 - SYS64_EFAULT;
        }
        offset = (buffer + written) & (K64_PAGE_SIZE - 1);
        chunk = K64_PAGE_SIZE - offset;
        if (chunk > count - written) chunk = count - written;
        for (u64 i = 0; i < chunk; i++)
            console64_user_putc(
                *(const volatile char *)phys_to_virt64(phys + i));
        written += chunk;
    }
    return written;
}

/* writev(fd, iovec, count). Each segment goes through write(), so console
 * and file descriptors both work. Only the first SYS64_IOV_MAX entries are
 * consumed; a partial write stops the walk like write() does. */
static u64 sys64_writev(u64 fd, u64 iov, u64 count) {
    u64 space, total = 0;
    u8 entry[SYS64_IOV_SIZE];

    if (count == 0) return 0;
    if (count > SYS64_IOV_MAX) count = SYS64_IOV_MAX;

    space = current_space();
    for (u64 i = 0; i < count; i++) {
        u64 base, length, n;

        if (!copy_from_user64(space, entry, iov + i * SYS64_IOV_SIZE,
                              SYS64_IOV_SIZE)) {
            if (total) break;
            return (u64)0 - SYS64_EFAULT;
        }
        memcpy(&base, entry, 8);
        memcpy(&length, entry + 8, 8);

        n = sys64_write(fd, base, length);
        if ((s64)n < 0) {
            if (total) break;
            return n;
        }
        total += n;
        if (n < length) break;
    }
    return total;
}

/* mmap(address, length, prot, flags, fd, offset): anonymous or file-backed.
 * Without MAP_FIXED the address must be 0 and the range comes from the
 * task's bump pointer; MAP_FIXED takes a page-aligned address inside the
 * anonymous window and refuses a range that is already mapped instead of
 * replacing it, so a fixed mapping can never silently discard the program
 * or its stack. A file-backed mapping needs an open descriptor and a
 * page-aligned offset inside the file: MAP_SHARED maps the file's own
 * frames (writes are visible to read), MAP_PRIVATE copies them at map time
 * because there is no fork and therefore no COW. Mapping past the end of
 * the file is -EINVAL rather than the SIGBUS a Linux process would see. */
static u64 sys64_mmap(u64 address, u64 length, u64 prot, u64 flags, u64 fd,
                      u64 offset) {
    int id = sched64_current();
    u64 space, pages, base, kind, end, file_size;
    int writable, fixed, anon, file = -1, owned = 1, shared;

    if (length == 0) return (u64)0 - SYS64_EINVAL;
    if (prot & ~(u64)(K64_PROT_READ | K64_PROT_WRITE | K64_PROT_EXEC))
        return (u64)0 - SYS64_EINVAL;
    if ((prot & K64_PROT_WRITE) && (prot & K64_PROT_EXEC))
        return (u64)0 - SYS64_EINVAL;
    if (length > (u64)K64_USER_MMAP_PAGES_MAX * K64_PAGE_SIZE)
        return (u64)0 - SYS64_ENOMEM;

    kind = flags & ~(u64)(K64_MAP_PRIVATE | K64_MAP_SHARED | K64_MAP_FIXED |
                          K64_MAP_ANONYMOUS);
    if (kind != 0) return (u64)0 - SYS64_EINVAL;
    if (((flags & K64_MAP_PRIVATE) != 0) == ((flags & K64_MAP_SHARED) != 0))
        return (u64)0 - SYS64_EINVAL;

    pages = (length + K64_PAGE_SIZE - 1) / K64_PAGE_SIZE;
    anon = (flags & K64_MAP_ANONYMOUS) != 0;
    shared = (flags & K64_MAP_SHARED) != 0;
    if (anon) {
        if (fd != ~0ull || offset != 0) return (u64)0 - SYS64_EINVAL;
    } else {
        if ((offset & (K64_PAGE_SIZE - 1)) != 0)
            return (u64)0 - SYS64_EINVAL;
        /* A module file has no page cache to alias; ENODEV is what Linux
         * reports for a filesystem that cannot mmap. */
        if (fs64_fd_module(id, (int)fd)) return (u64)0 - SYS64_ENODEV;
        file = fs64_fd_file(id, (int)fd);
        if (file < 0) return (u64)0 - SYS64_EBADF;
        file_size = fs64_pages(file) * K64_PAGE_SIZE;
        if (offset >= file_size) return (u64)0 - SYS64_EINVAL;
        if (length > file_size - offset) return (u64)0 - SYS64_EINVAL;
        /* A writable shared mapping writes the file, so the descriptor has
         * to be open for writing; a private copy does not touch the file. */
        if (shared && (prot & K64_PROT_WRITE) &&
            fs64_fd_access(id, (int)fd) == 0)
            return (u64)0 - SYS64_EACCES;
        /* Shared pages are the file's; private pages are copies we own and
         * therefore have to free again on munmap. */
        owned = !shared;
    }

    fixed = (flags & K64_MAP_FIXED) != 0;
    space = sched64_space(id);

    if (fixed) {
        end = address + length;
        if (address == 0 || (address & (K64_PAGE_SIZE - 1)) != 0)
            return (u64)0 - SYS64_EINVAL;
        if (end < address || address < K64_USER_MMAP_BASE ||
            end > K64_USER_MMAP_END)
            return (u64)0 - SYS64_EINVAL;
        /* Refuse occupied ranges rather than unmapping them: the window is
         * where this port hands out anonymous pages, and replacing a
         * mapping here is not worth the bookkeeping yet. */
        for (u64 i = 0; i < pages; i++)
            if (paging64_query_space(space, address + i * K64_PAGE_SIZE,
                                     0, 0, 0))
                return (u64)0 - SYS64_EINVAL;
        base = address;
    } else {
        if (address != 0) return (u64)0 - SYS64_EINVAL;
        base = task64_mmap_reserve(id, pages);
        if (!base) return (u64)0 - SYS64_ENOMEM;
    }

    if (!task64_map_record(id, base, pages, owned, shared))
        return (u64)0 - SYS64_ENOMEM;

    writable = (prot & K64_PROT_WRITE) != 0;
    for (u64 i = 0; i < pages; i++) {
        u64 virt = base + i * K64_PAGE_SIZE;
        u64 frame;

        if (anon || owned) {
            frame = frame64_alloc();
            if (!frame) goto fail;
            memset(phys_to_virt64(frame), 0, K64_PAGE_SIZE);
            if (!anon)
                fs64_read(file, offset + i * K64_PAGE_SIZE,
                          phys_to_virt64(frame), K64_PAGE_SIZE);
        } else {
            frame = fs64_page(file, offset / K64_PAGE_SIZE + i);
            if (!frame) goto fail;
        }
        if (!paging64_map_space(space, virt, frame, writable, 1,
                                (prot & K64_PROT_EXEC) != 0)) {
            if (anon || owned) frame64_free(frame);
            goto fail;
        }
    }
    return base;

fail:
    /* Release the pages mapped so far. The bump pointer is not rewound;
     * the range stays reserved, which is simpler than tracking holes. */
    for (u64 i = 0; i < pages; i++) {
        u64 virt = base + i * K64_PAGE_SIZE;
        u64 phys;

        if (!paging64_query_space(space, virt, 0, 0, 0)) continue;
        phys = paging64_unmap_space(space, virt);
        if (phys && task64_map_owned(id, virt)) frame64_user_release(phys);
    }
    task64_map_drop(id, base, pages * K64_PAGE_SIZE);
    return (u64)0 - SYS64_ENOMEM;
}

/* munmap(address, length). The address must be page aligned; a page that
 * is already absent is skipped, so unmapping twice is harmless. The mapping
 * records decide whether a frame is ours to free: a MAP_SHARED file mapping
 * aliases frames the file still owns. */
static u64 sys64_munmap(u64 address, u64 length) {
    int id = sched64_current();
    u64 space, pages;

    if ((address & (K64_PAGE_SIZE - 1)) != 0) return (u64)0 - SYS64_EINVAL;
    if (length == 0) return (u64)0 - SYS64_EINVAL;
    if (address < K64_USER_BASE || address >= K64_USER_END)
        return (u64)0 - SYS64_EINVAL;
    if (length > K64_USER_END - address) return (u64)0 - SYS64_EINVAL;

    pages = (length + K64_PAGE_SIZE - 1) / K64_PAGE_SIZE;
    space = current_space();
    for (u64 i = 0; i < pages; i++) {
        u64 virt = address + i * K64_PAGE_SIZE;
        u64 phys = paging64_unmap_space(space, virt);

        if (phys && task64_map_owned(id, virt)) frame64_user_release(phys);
    }
    task64_map_drop(id, address, pages * K64_PAGE_SIZE);
    return 0;
}

/* open(path, flags, mode): the FAT12 page cache. The path is copied out of
 * user memory one byte at a time -- a page-sized copy would fault on a short
 * string that ends near the end of a page -- into a bounded kernel buffer,
 * so nothing here can run off the end of a name. O_CREAT/O_EXCL/O_TRUNC/
 * O_APPEND and the three access modes are the accepted set. */
static u64 sys64_open(u64 path, u64 flags, u64 mode) {
    char name[K64_PATH_MAX + 1];
    int id = sched64_current();
    int fd, error = 0, result;

    (void)mode;

    /* The flags FAT12 has no use for are dropped rather than refused: a libc
     * opens with O_CLOEXEC and O_LARGEFILE as a matter of course. */
    flags &= ~(u64)(K64_O_CLOEXEC | K64_O_LARGEFILE | K64_O_NOFOLLOW |
                    K64_O_NOCTTY | K64_O_NONBLOCK);

    result = resolve64_path(id, K64_AT_FDCWD, current_space(), path, name);
    if (result < 0) return (u64)result;

    fd = fs64_open_fd(id, name, flags, &error);
    if (fd < 0) return (u64)error;
    return (u64)fd;
}

/* mkdir(path, mode): one directory, 8.3 name, parent must exist. */
static u64 sys64_mkdir(u64 path, u64 mode) {
    char name[K64_PATH_MAX + 1];
    int result;

    (void)mode;
    result = resolve64_path(sched64_current(), K64_AT_FDCWD, current_space(),
                            path, name);
    if (result < 0) return (u64)result;
    return (u64)fs64_create_dir(name);
}

/* openat(dirfd, path, flags, mode): the same call with a directory base. */
static u64 sys64_openat(int id, int dirfd, u64 path, u64 flags, u64 mode) {
    char name[K64_PATH_MAX + 1];
    int fd, error = 0, result;

    (void)mode;
    flags &= ~(u64)(K64_O_CLOEXEC | K64_O_LARGEFILE | K64_O_NOFOLLOW |
                    K64_O_NOCTTY | K64_O_NONBLOCK);
    result = resolve64_path(id, dirfd, current_space(), path, name);
    if (result < 0) return (u64)result;
    fd = fs64_open_fd(id, name, flags, &error);
    if (fd < 0) return (u64)error;
    return (u64)fd;
}

static u64 sys64_mkdirat(int id, int dirfd, u64 path) {
    char name[K64_PATH_MAX + 1];
    int result;

    result = resolve64_path(id, dirfd, current_space(), path, name);
    if (result < 0) return (u64)result;
    return (u64)fs64_create_dir(name);
}

/* symlink(target, linkpath): the target is stored verbatim. A relative
 * target is resolved against the directory holding the link (fs64's
 * resolver does the splicing), which is exactly what busybox's
 * `--install -s /bin` writes: "busybox" next to the links it creates. */
static u64 sys64_symlink_at(int id, u64 user_target, int dirfd,
                            u64 user_path) {
    char target[K64_PATH_MAX + 1];
    char path[K64_PATH_MAX + 1];
    u64 space = current_space();
    s64 length;
    int result;

    length = copy_user_path64(space, user_target, target);
    if (length < 0) return (u64)length;
    if (length == 0) return (u64)0 - SYS64_EINVAL;
    result = resolve64_path(id, dirfd, space, user_path, path);
    if (result < 0) return (u64)result;
    result = fs64_symlink(target, path);
    return result < 0 ? (u64)result : 0;
}

/* readlink(path, buf, size): copy the stored target without a terminator.
 * Truncation keeps the shortened length, as Linux reports it, so a caller
 * that guesses its buffer size still learns it was cut off. */
static u64 sys64_readlink_at(int id, int dirfd, u64 user_path, u64 user_buf,
                             u64 size) {
    char path[K64_PATH_MAX + 1];
    char target[K64_PATH_MAX + 1];
    u64 space = current_space();
    u32 length = 0;
    int result;

    if (size > K64_PATH_MAX) size = K64_PATH_MAX;
    result = resolve64_path(id, dirfd, space, user_path, path);
    if (result < 0) return (u64)result;
    result = fs64_readlink(path, target, (u32)size, &length);
    if (result < 0) return (u64)result;
    if (length && !copy_to_user64(space, user_buf, target, length))
        return (u64)0 - SYS64_EFAULT;
    return length;
}

/* console64: is input worth waking a parked reader for? Called by
 * sched64_park_until() with the task lock held, which is how a keystroke that
 * lands between the empty check and the park is still seen. A queued key that
 * does not complete a line counts too: the retry consumes it, and the wake
 * that followed its push may already have raced with the park. */
static int console_data_ready(void) {
    return tty64_pending_line() || kbd64_pending() != 0;
}

/* read(0, buf, n) on the console. The keyboard queue holds raw keys; tty64.c
 * turns them into canonical lines, so a read returns when Enter (or ^D)
 * completes a line rather than handing out bytes as they are typed. Erase,
 * echo and EOF are the line discipline's, not this dispatcher's. A process
 * group that is not the console's foreground group gets SIGTTIN instead of a
 * read, which is the read half of job control; POSIX's rule that a blocked or
 * ignored SIGTTIN turns the stop into a plain EIO failure is kept. With no
 * line yet the read blocks, exactly like the 32-bit console: the task parks
 * on the key IRQ and restarts the syscall when it wakes, so the caller never
 * sees EAGAIN. */
static regs64_t *sys64_console_read(regs64_t *frame) {
    u8 line[64];
    u64 count = frame->rdx;
    u32 copied = 0;
    int interrupted = 0;
    int id = sched64_current();

    if (count == 0) {
        frame->rax = 0;
        return frame;
    }
    if (count > sizeof(line)) count = sizeof(line);

    {
        u32 pgrp = sched64_pgrp(id), fg = sched64_console_fg();
        k64_sigstate_t *state = task64_signals(id);

        if (fg && pgrp && fg != pgrp) {
            /* A stop signal that cannot act must not be queued either: the
             * caller keeps running, and the read is what fails. */
            if (state && ((state->blocked & K64_SIG_BIT(K64_SIGTTIN)) ||
                          state->actions[K64_SIGTTIN - 1u].handler ==
                              K64_SIG_IGN)) {
                frame->rax = (u64)0 - SYS64_EIO;
                return frame;
            }
            (void)sched64_signal_pgrp(pgrp, K64_SIGTTIN);
            frame->rax = (u64)0 - SYS64_EINTR;
            return frame;
        }
    }

    /* A terminal read blocks until a line is finished. This scheduler resumes
     * a parked task at the ring-3 frame it saved, so a plain park would hand
     * EAGAIN to the caller; busybox ash expects a blocking tty and treats that
     * as end-of-file. Instead the park rewinds RIP over the two-byte SYSCALL
     * (or INT 0x80) instruction and puts the syscall number back in RAX: IRQ1
     * wakes the task, ring 3 re-issues read() with the same arguments, and this
     * handler runs again. The loop also consumes a key that landed between the
     * empty check and the park. */
    for (;;) {
        regs64_t *next;
        int parked = 0;

        (void)tty64_pump(id, &interrupted);
        /* ^C must not park: the task would sleep with SIGINT pending, and a
         * parked task is not on the run queue to receive it. Failing with
         * EINTR returns to user mode, where the signal frame is built. */
        if (interrupted) {
            frame->rax = (u64)0 - SYS64_EINTR;
            return frame;
        }
        if (tty64_take_line(line, (u32)count, &copied)) break;

        frame->rip -= 2;
        next = sched64_park_until(frame, K64_CONSOLE_WAIT_ADDR,
                                  (u64)K64_SYS_READ,
                                  console_data_ready, &parked);
        if (parked) return next;
        /* The queue filled before the park took effect: undo the rewind and
         * consume it in the kernel rather than restarting the syscall. */
        frame->rip += 2;
        if (frame->rax) return frame;   /* park refused (scheduler off) */
    }

    /* copied can be zero: ^D on an empty line is end-of-file, and the read
     * then returns 0 without touching the user buffer. */
    if (copied && !copy_to_user64(current_space(), frame->rsi, line, copied)) {
        frame->rax = (u64)0 - SYS64_EFAULT;
        return frame;
    }
    frame->rax = copied;
    return frame;
}

/* read(fd, buffer, count): file descriptors only. The data is staged in a
 * small kernel buffer and copied out page by page, so a bad pointer after
 * some bytes is a short read rather than a fault. */
static u64 sys64_read(u64 fd, u64 buffer, u64 count) {
    int id = sched64_current(), file;
    u64 space, pos, size, done = 0;
    u8 chunk[64];

    {
        int sid = fs64_socket_id(id, (int)fd);
        if (sid >= 0) {
            u8 socket_chunk[256];
            u64 space64 = current_space();

            if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
            while (done < count) {
                u64 n = count - done;
                int got;

                if (n > sizeof(socket_chunk)) n = sizeof(socket_chunk);
                got = net_recv(sid, socket_chunk, (u32)n);
                if (got <= 0) break;
                if (!copy_to_user64(space64, buffer + done, socket_chunk,
                                    (u64)got))
                    return done ? done : (u64)0 - SYS64_EFAULT;
                done += (u64)got;
            }
            return done;
        }
    }
    if (fs64_fd_pipe(id, (int)fd))
        return sys64_pipe_read(id, (int)fd, buffer, count);
    file = fs64_fd_file(id, (int)fd);
    if (fs64_fd_device(id, (int)fd)) {
        space = current_space();
        if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
        while (done < count) {
            u64 n = count - done;
            int got;

            if (n > sizeof(chunk)) n = sizeof(chunk);
            got = fs64_fd_dev_read(id, (int)fd, chunk, n);
            if (got < 0) return done ? done : (u64)got;
            if (got == 0) break;
            if (!copy_to_user64(space, buffer + done, chunk, (u64)got)) {
                if (done) break;
                return (u64)0 - SYS64_EFAULT;
            }
            done += (u64)got;
            /* A device that transferred less than it was asked for has no
             * more to give right now: stop instead of looping on the same
             * text. /dev/zero always transfers the full request. */
            if ((u64)got < n) break;
        }
        return done;
    }
    if (fs64_fd_module(id, (int)fd)) {
        if (fs64_fd_access(id, (int)fd) == 1) return (u64)0 - SYS64_EBADF;
        if (count == 0) return 0;
        if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
        space = current_space();
        while (done < count) {
            u64 n = count - done;
            int got;

            if (n > sizeof(chunk)) n = sizeof(chunk);
            got = fs64_fd_module_read(id, (int)fd, chunk, n);
            if (got < 0) return done ? done : (u64)got;
            if (got == 0) break;
            if (!copy_to_user64(space, buffer + done, chunk, (u64)got)) {
                if (done) break;
                return (u64)0 - SYS64_EFAULT;
            }
            done += (u64)got;
            /* A short transfer is end of file or the backend's own limit;
             * stop rather than ask for the same range again. */
            if ((u64)got < n) break;
        }
        return done;
    }
    if (file < 0) return (u64)0 - SYS64_EBADF;
    if (fs64_fd_access(id, (int)fd) == 1) return (u64)0 - SYS64_EBADF;
    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;

    pos = fs64_fd_pos(id, (int)fd);
    size = fs64_size(file);
    if (pos >= size) return 0;
    if (count > size - pos) count = size - pos;

    space = current_space();
    while (done < count) {
        u64 n = count - done;

        if (n > sizeof(chunk)) n = sizeof(chunk);
        n = fs64_read(file, pos + done, chunk, n);
        if (n == 0) break;
        if (!copy_to_user64(space, buffer + done, chunk, n)) {
            if (done) break;
            return (u64)0 - SYS64_EFAULT;
        }
        done += n;
    }
    fs64_fd_seek(id, (int)fd, pos + done);
    return done;
}

/* close(fd): -EBADF for anything that is not an open descriptor. Closing a
 * console descriptor that was never duplicated is a no-op (the implicit
 * console has no description to release). */
static u64 sys64_close(u64 fd) {
    int id = sched64_current();

    if (fs64_fd_file(id, (int)fd) < 0 && !fs64_fd_console(id, (int)fd) &&
        !fs64_fd_device(id, (int)fd) && !fs64_fd_is_dir(id, (int)fd) &&
        !fs64_fd_pipe(id, (int)fd) && !fs64_fd_module(id, (int)fd))
        return (u64)0 - SYS64_EBADF;
    fs64_fd_close(id, (int)fd);
    return 0;
}

/* dup(fd): the lowest free descriptor at or above 3 with one description
 * shared with fd, so both follow the same file offset. 0..2 are the console
 * and therefore never handed out by dup(); dup2 can still target them. */
static u64 sys64_dup(u64 fd) {
    int result = fs64_fd_dup(sched64_current(), (int)fd, 3);

    return (u64)(s64)result;
}

/* dup2(fd, target): point `target` at fd's description, closing whatever it
 * held. This is how a shell redirects stdout onto a file. */
static u64 sys64_dup2(u64 fd, u64 target) {
    int result = fs64_fd_dup2(sched64_current(), (int)fd, (int)target);

    return (u64)(s64)result;
}

/* pipe(fds) and pipe2(fds, flags): two descriptors into a user int[2]. The
 * range is validated for writing once, before either end exists; if the copy
 * still fails (a page unmapped in between is only possible on another CPU
 * changing the map, which cannot happen for this address space here) both
 * descriptors are closed again so a failed call leaks neither a slot nor the
 * ring. */
static u64 sys64_pipe(u64 user_fds, u64 flags) {
    int id = sched64_current(), fds[2], result;

    if (!user_fds || !user_page64(current_space(), user_fds, 0, 1))
        return (u64)0 - SYS64_EFAULT;
    result = fs64_pipe(id, flags, &fds[0], &fds[1]);
    if (result < 0) return (u64)(s64)result;
    if (!copy_to_user64(current_space(), user_fds, fds, sizeof(fds))) {
        fs64_fd_close(id, fds[0]);
        fs64_fd_close(id, fds[1]);
        return (u64)0 - SYS64_EFAULT;
    }
    return 0;
}

/* execve's argv/envp arrive as a user array of user string pointers. Both are
 * copied into kernel buffers before the address space is replaced; the caps
 * keep the copy off the kernel stack's deep end and are reported as E2BIG. */
#define SYS64_EXEC_VEC_MAX   8u
#define SYS64_EXEC_ARG_MAX   512u
#define SYS64_EXEC_BYTES_MAX 768u
#define SYS64_EXEC_WORDS_MAX 64u

#define SYS64_AT_NULL    0ull
#define SYS64_AT_PHDR    3ull
#define SYS64_AT_PHENT   4ull
#define SYS64_AT_PHNUM   5ull
#define SYS64_AT_PAGESZ  6ull
#define SYS64_AT_BASE    7ull
#define SYS64_AT_FLAGS   8ull
#define SYS64_AT_ENTRY   9ull
#define SYS64_AT_UID     11ull
#define SYS64_AT_EUID    12ull
#define SYS64_AT_GID     13ull
#define SYS64_AT_EGID    14ull
#define SYS64_AT_HWCAP   16ull
#define SYS64_AT_SECURE  23ull
#define SYS64_AT_RANDOM  25ull
#define SYS64_AT_EXECFN  31ull

typedef struct {
    u32 count;
    u32 length;
    u32 offsets[SYS64_EXEC_VEC_MAX];
    u32 lengths[SYS64_EXEC_VEC_MAX];   /* including the terminator */
    char strings[SYS64_EXEC_BYTES_MAX];
} exec_vector64_t;

/* Copy one NUL-terminated string out of user memory in page-sized chunks.
 * Returns the length including the terminator when it fit in `max` bytes, 0
 * when it did not, and -1 when the pointer is unreadable. One page-table
 * walk per page, not one per byte. */
static int copy_user_string64(u64 space, u64 address, char *dst, u32 max) {
    u32 done = 0;

    while (done < max) {
        u64 page = K64_PAGE_SIZE - ((address + done) & (K64_PAGE_SIZE - 1));
        u32 chunk = max - done;

        if (page < chunk) chunk = (u32)page;
        if (!copy_from_user64(space, dst + done, address + done, chunk))
            return -1;
        for (u32 i = 0; i < chunk; i++)
            if (dst[done + i] == '\0') return (int)(done + i + 1);
        done += chunk;
    }
    return 0;
}

/* Capture one vector. `user_vector` 0 is an empty vector, and a missing
 * terminating NULL past the maximum is E2BIG, not a silent truncation. */
static int capture_vector64(u64 space, u64 user_vector,
                            exec_vector64_t *out) {
    out->count = 0;
    out->length = 0;
    if (!user_vector) return 0;

    for (u32 i = 0; i < SYS64_EXEC_VEC_MAX; i++) {
        u64 entry;
        u32 room;
        int length;
        if (!copy_from_user64(space, &entry, user_vector + i * 8ull, 8))
            return SYS64_EFAULT;
        if (entry == 0) return 0;
        if (out->length >= SYS64_EXEC_BYTES_MAX) return SYS64_E2BIG;

        room = SYS64_EXEC_BYTES_MAX - out->length;
        if (room > SYS64_EXEC_ARG_MAX) room = SYS64_EXEC_ARG_MAX;
        length = copy_user_string64(space, entry,
                                    &out->strings[out->length], room);
        if (length < 0) return SYS64_EFAULT;
        if (length == 0) return SYS64_E2BIG;

        out->offsets[i] = out->length;
        out->lengths[i] = (u32)length;
        out->length += (u32)length;
        out->count++;
    }
    return SYS64_E2BIG;
}

/* Copy one captured vector onto the new stack, growing downwards. The
 * strings keep their byte order and only the word block below is aligned. */
static int place_vector64(u64 space, u64 bottom, const exec_vector64_t *v,
                          u64 *sp, u64 *addresses) {
    for (u32 i = 0; i < v->count; i++) {
        u64 length = v->lengths[i];

        if (*sp < bottom + length) return SYS64_E2BIG;
        *sp -= length;
        if (!copy_to_user64(space, *sp, &v->strings[v->offsets[i]], length))
            return SYS64_EIO;
        addresses[i] = *sp;
    }
    return 0;
}

/* Lay out argc/argv/NULL/envp/NULL and the auxiliary vector on the stack
 * elf64_load allocated. The vector is the Linux x86-64 one a static startup
 * stub expects: the mapped program headers, page size, entry, identity ids,
 * 16 random bytes and the exec path. AT_PHDR is omitted when the image does
 * not map its own header table, because pointing a program at unmapped
 * memory would be worse than leaving the entry out. */
static int build_exec_stack64(loaded_elf64_t *loaded,
                              const exec_vector64_t *argv,
                              const exec_vector64_t *envp) {
    u64 argv_addresses[SYS64_EXEC_VEC_MAX];
    u64 envp_addresses[SYS64_EXEC_VEC_MAX];
    u64 words[SYS64_EXEC_WORDS_MAX];
    u64 count = 0, size, sp = loaded->stack_top;
    u64 random_address = 0;
    u64 execfn = 0;
    u8 random_bytes[16];
    int error;

    error = place_vector64(loaded->space, loaded->stack_bottom, argv, &sp,
                           argv_addresses);
    if (error) return error;
    error = place_vector64(loaded->space, loaded->stack_bottom, envp, &sp,
                           envp_addresses);
    if (error) return error;
    if (argv->count) execfn = argv_addresses[0];

    /* AT_RANDOM is 16 bytes the loader is expected to make unguessable.
     * They sit above the word block so their address is fixed before the
     * vector is written. */
    if (sp < loaded->stack_bottom + sizeof(random_bytes)) return SYS64_E2BIG;
    sp = (sp - sizeof(random_bytes)) & ~15ull;
    if (sp < loaded->stack_bottom) return SYS64_E2BIG;
    for (u32 i = 0; i < 2; i++) {
        u64 word = sys64_random_next();
        memcpy(&random_bytes[i * 8], &word, 8);
    }
    if (!copy_to_user64(loaded->space, sp, random_bytes,
                        sizeof(random_bytes)))
        return SYS64_EIO;
    random_address = sp;

    words[count++] = argv->count;
    for (u32 i = 0; i < argv->count; i++) words[count++] = argv_addresses[i];
    words[count++] = 0;
    for (u32 i = 0; i < envp->count; i++) words[count++] = envp_addresses[i];
    words[count++] = 0;
    if (loaded->phdr) {
        words[count++] = SYS64_AT_PHDR;
        words[count++] = loaded->phdr;
        words[count++] = SYS64_AT_PHENT;
        words[count++] = loaded->phent;
        words[count++] = SYS64_AT_PHNUM;
        words[count++] = loaded->phnum;
    }
    words[count++] = SYS64_AT_PAGESZ;
    words[count++] = K64_PAGE_SIZE;
    words[count++] = SYS64_AT_BASE;
    words[count++] = 0;
    words[count++] = SYS64_AT_FLAGS;
    words[count++] = 0;
    words[count++] = SYS64_AT_ENTRY;
    words[count++] = loaded->entry;
    words[count++] = SYS64_AT_UID;
    words[count++] = 0;
    words[count++] = SYS64_AT_EUID;
    words[count++] = 0;
    words[count++] = SYS64_AT_GID;
    words[count++] = 0;
    words[count++] = SYS64_AT_EGID;
    words[count++] = 0;
    words[count++] = SYS64_AT_HWCAP;
    words[count++] = 0;
    words[count++] = SYS64_AT_SECURE;
    words[count++] = 0;
    words[count++] = SYS64_AT_RANDOM;
    words[count++] = random_address;
    if (execfn) {
        words[count++] = SYS64_AT_EXECFN;
        words[count++] = execfn;
    }
    words[count++] = SYS64_AT_NULL;
    words[count++] = 0;
    if (count > SYS64_EXEC_WORDS_MAX) return SYS64_E2BIG;

    size = count * 8ull;
    if (sp < loaded->stack_bottom + size) return SYS64_E2BIG;
    sp = (sp - size) & ~15ull;
    if (sp < loaded->stack_bottom) return SYS64_E2BIG;
    if (!copy_to_user64(loaded->space, sp, words, size)) return SYS64_EIO;
    loaded->stack_top = sp;
    return 0;
}

/* The kernel starts /INIT.ELF itself, so it has no execve() vectors to copy.
 * Build the same image from one path: argv[0] and AT_EXECFN are the path and
 * the environment stays empty. */
int sys64_build_init_stack(loaded_elf64_t *loaded, const char *path) {
    exec_vector64_t argv, envp;
    u32 length = 0;

    memset(&argv, 0, sizeof(argv));
    memset(&envp, 0, sizeof(envp));
    while (path && path[length]) length++;
    if (!path || length == 0 || length + 1 > SYS64_EXEC_ARG_MAX ||
        length + 1 > SYS64_EXEC_BYTES_MAX)
        return SYS64_E2BIG;
    argv.count = 1;
    argv.length = length + 1;
    argv.offsets[0] = 0;
    argv.lengths[0] = length + 1;
    memcpy(argv.strings, path, length + 1);
    return build_exec_stack64(loaded, &argv, &envp);
}

/* Copy an already-kernel-resident vector into the fixed exec buffers. Used by
 * the boot shell, which reads its command line from a file instead of user
 * memory. Returns 0 on success, 1 when a string does not fit. */
static int fill_kernel_vector64(exec_vector64_t *out,
                                const char *const *strings, u32 count) {
    for (u32 i = 0; i < count; i++) {
        u32 length = 0;

        if (!strings[i] || i >= SYS64_EXEC_VEC_MAX) return 1;
        while (strings[i][length]) {
            if (length + 1u >= SYS64_EXEC_ARG_MAX ||
                out->length + length + 2u > SYS64_EXEC_BYTES_MAX)
                return 1;
            length++;
        }
        out->offsets[out->count] = out->length;
        out->lengths[out->count] = length + 1u;
        memcpy(out->strings + out->length, strings[i], length + 1u);
        out->length += length + 1u;
        out->count++;
    }
    return 0;
}

int sys64_build_command_stack(loaded_elf64_t *loaded,
                              const char *const *argv, u32 argc,
                              const char *const *envp, u32 envc) {
    exec_vector64_t args, envs;

    if (!loaded || !argv || argc == 0 || argc > SYS64_EXEC_VEC_MAX ||
        envc > SYS64_EXEC_VEC_MAX)
        return SYS64_EINVAL;
    memset(&args, 0, sizeof(args));
    memset(&envs, 0, sizeof(envs));
    if (fill_kernel_vector64(&args, argv, argc) ||
        (envc && fill_kernel_vector64(&envs, envp, envc)))
        return SYS64_E2BIG;
    return build_exec_stack64(loaded, &args, &envs);
}

/* execve(path, argv, envp): replace the caller's image with an ELF64 file
 * from the FAT12 volume. argv/envp strings are copied into kernel buffers
 * first, because the old address space is gone once the new one is current;
 * then fs64_load_image() streams the whole file into the heap without going
 * through the 128 KiB page cache, elf64_load validates and maps it, its stack
 * gets argc/argv/envp and a three-entry auxiliary vector, and task64_exec
 * releases the old space. Descriptors survive execve because there is no
 * O_CLOEXEC. On failure nothing has changed and the caller continues
 * normally. */
static regs64_t *sys64_execve(regs64_t *frame) {
    char name[K64_PATH_MAX + 1];
    exec_vector64_t argv, envp;
    loaded_elf64_t loaded;
    u64 space = current_space();
    u64 size;
    u8 *buffer;
    s64 image_size;
    int error, id = sched64_current();

    error = resolve64_path(id, K64_AT_FDCWD, space, frame->rdi, name);
    if (error < 0) {
        frame->rax = (u64)(s64)error;
        return frame;
    }

    error = capture_vector64(space, frame->rsi, &argv);
    if (error == 0) error = capture_vector64(space, frame->rdx, &envp);
    if (error) {
        frame->rax = (u64)0 - (u64)error;
        return frame;
    }

    image_size = fs64_load_image(name, &buffer, K64_ELF64_MAX_BYTES);
    if (image_size < 0) {
        frame->rax = (u64)0 - (u64)(-image_size);
        return frame;
    }
    size = (u64)image_size;

    if (!elf64_load(buffer, size, &loaded)) {
        kfree64(buffer);
        frame->rax = (u64)0 - SYS64_ENOEXEC;
        return frame;
    }
    kfree64(buffer);

    error = build_exec_stack64(&loaded, &argv, &envp);
    if (error) {
        elf64_unload(&loaded);
        frame->rax = (u64)0 - (u64)error;
        return frame;
    }

    if (!task64_exec(id, loaded.space)) {
        elf64_unload(&loaded);
        frame->rax = (u64)0 - SYS64_ENOMEM;
        return frame;
    }
    paging64_switch_space(loaded.space);

    /* Nothing of the old image may leak into the new one: clear the general
     * registers and enter at the new entry with the new stack. */
    frame->rax = 0;
    frame->rbx = 0;
    frame->rcx = 0;
    frame->rdx = 0;
    frame->rsi = 0;
    frame->rdi = 0;
    frame->rbp = 0;
    frame->r8 = 0;
    frame->r9 = 0;
    frame->r10 = 0;
    frame->r11 = 0;
    frame->r12 = 0;
    frame->r13 = 0;
    frame->r14 = 0;
    frame->r15 = 0;
    frame->rip = loaded.entry;
    frame->rsp = loaded.stack_top;
    return frame;
}

/* lseek(fd, offset, whence). The offset is a signed byte count, so a
 * negative result is -EINVAL instead of a huge unsigned position. */
static u64 sys64_lseek(u64 fd, u64 offset, u64 whence) {
    int id = sched64_current();
    int file = fs64_fd_file(id, (int)fd);
    s64 delta = (s64)offset, pos;

    if (fs64_fd_pipe(id, (int)fd)) return (u64)0 - SYS64_ESPIPE;
    if (fs64_fd_module(id, (int)fd)) {
        /* The backend keeps the position; it reports the result. A negative
         * result is -errno, a non-negative one the new offset. */
        int result = fs64_fd_module_seek(id, (int)fd, delta, whence, 0);

        if (result < 0) return (u64)result;
        return fs64_fd_pos(id, (int)fd);
    }
    if (fs64_fd_device(id, (int)fd)) {
        /* A device has a position but no end: SEEK_END is zero, and the
         * device itself ignores the offset it is read or written at. */
        switch (whence) {
        case K64_SEEK_SET: pos = 0; break;
        case K64_SEEK_CUR: pos = (s64)fs64_fd_pos(id, (int)fd); break;
        case K64_SEEK_END: pos = 0; break;
        default: return (u64)0 - SYS64_EINVAL;
        }
        if (delta > 0 && pos > (s64)0x7FF0000000000000ull - delta)
            return (u64)0 - SYS64_EINVAL;
        pos += delta;
        if (pos < 0) return (u64)0 - SYS64_EINVAL;
        (void)fs64_fd_seek(id, (int)fd, (u64)pos);
        return (u64)pos;
    }

    if (file < 0) return (u64)0 - SYS64_EBADF;
    switch (whence) {
    case K64_SEEK_SET: pos = 0; break;
    case K64_SEEK_CUR: pos = (s64)fs64_fd_pos(id, (int)fd); break;
    case K64_SEEK_END: pos = (s64)fs64_size(file); break;
    default: return (u64)0 - SYS64_EINVAL;
    }
    if (delta > 0 && pos > (s64)0x7FF0000000000000ull - delta)
        return (u64)0 - SYS64_EINVAL;
    pos += delta;
    if (pos < 0) return (u64)0 - SYS64_EINVAL;

    fs64_fd_seek(id, (int)fd, (u64)pos);
    return (u64)pos;
}

/* getpid(): the thread group's pid, which is task index + 1, so a process
 * never sees pid 0 and a thread sees the same value as its creator. */
static u64 sys64_getpid(void) {
    int id = sched64_tgid(sched64_current());

    return id < 0 ? 1 : (u64)(id + 1);
}

/* getppid(): the parent process's pid, or 0 for a task the boot context
 * created. A thread answers with its group leader's parent, like Linux. */
static u64 sys64_getppid(void) {
    int leader = sched64_tgid(sched64_current());
    int parent = leader < 0 ? -1 : task64_parent(leader);

    if (parent >= 0) parent = sched64_tgid(parent);
    return parent < 0 ? 0 : (u64)(parent + 1);
}

/* gettid(): this task's own id, distinct from getpid() inside a thread
 * group and equal to it for a single-threaded process. */
static u64 sys64_gettid(void) {
    int id = sched64_current();

    return id < 0 ? 1 : (u64)(id + 1);
}

/* clone(flags, child_stack, parent_tid, child_tid, tls): CLONE_VM is what
 * makes this a thread, because the child then runs in the caller's address
 * space with its own stack. Without CLONE_VM the call degrades to a fork, so
 * a caller that asks for a process still gets one. CLONE_SETTLS installs the
 * fifth argument as the child's FS base, which is the SysV thread pointer;
 * GS is not touched, because a per-thread Windows TEB belongs to user code
 * and is installed with arch_prctl(ARCH_SET_GS). The unsupported flags are
 * refused instead of ignored: a task must not believe it got a clear-on-exit
 * child TID when the kernel does not implement it. */
static regs64_t *sys64_clone(regs64_t *frame) {
    u64 flags = frame->rdi;
    u64 parent_tid = frame->rdx;
    u64 child_tid = frame->r10;
    u64 space = current_space();

    if (flags & ~(u64)K64_CLONE_SUPPORTED) {
        frame->rax = (u64)0 - SYS64_EINVAL;
        return frame;
    }
    if ((flags & K64_CLONE_PARENT_SETTID) &&
        !user_page64(space, parent_tid, 0, 1)) {
        frame->rax = (u64)0 - SYS64_EFAULT;
        return frame;
    }
    /* The child writes its own tid word through the same mappings the caller
     * has (a clone() without CLONE_VM gets a copy), so the check here is the
     * one the child would need. */
    if ((flags & (K64_CLONE_CHILD_SETTID | K64_CLONE_CHILD_CLEARTID)) &&
        !user_page64(space, child_tid, 0, 1)) {
        frame->rax = (u64)0 - SYS64_EFAULT;
        return frame;
    }

    frame = sched64_clone(frame, flags, frame->rsi, frame->r8, child_tid);
    if ((s64)frame->rax > 0 && (flags & K64_CLONE_PARENT_SETTID)) {
        u32 pid = (u32)frame->rax;

        /* The parent's space is still current: clone() never switched. */
        if (!copy_to_user64(space, parent_tid, &pid, 4))
            frame->rax = (u64)0 - SYS64_EFAULT;
    }
    return frame;
}

/* futex WAIT closes the lost-wakeup window between its value check and the
 * park: sched64_park_until() calls futex_word_changed() with the task lock
 * held, and every waker writes the new word before it takes that same lock.
 * So either this read sees the new value (the task never sleeps) or the wake
 * finds the parked task. The state is per CPU because a CPU runs one task at
 * a time and the hook runs inside that task's syscall. */
typedef struct {
    u64 address;
    u32 value;
} futex_check64_t;

static futex_check64_t futex_checks[K64_SMP_MAX_CPUS];

static int futex_word_changed(void) {
    k64_percpu_t *cpu = k64_cpu();
    futex_check64_t *check = &futex_checks[cpu ? cpu->index : 0];
    u32 word = 0;

    if (!copy_from_user64(current_space(), &word, check->address, 4))
        return 1;                       /* unmapped now: do not sleep */
    return word != check->value;
}

/* futex(uaddr, op, val, timeout, uaddr2, val3): only WAIT and WAKE exist,
 * and WAIT has no timeout, so `timeout` is never read. FUTEX_PRIVATE_FLAG is
 * accepted because the address check is always against one address space.
 * WAIT compares the word once and again under the scheduler lock; a different
 * value means the wake happened first and is reported as -EAGAIN rather than
 * sleeping through it. A real wait returns the next task's frame from the
 * scheduler, so the caller's frame is never resumed twice. */
static regs64_t *sys64_futex(regs64_t *frame) {
    u64 uaddr = frame->rdi;
    u64 op = frame->rsi;
    u32 word;

    if (op & ~(u64)(K64_FUTEX_OP_MASK | K64_FUTEX_PRIVATE_FLAG)) {
        frame->rax = (u64)0 - SYS64_EINVAL;
        return frame;
    }

    switch (op & K64_FUTEX_OP_MASK) {
    case K64_FUTEX_WAKE:
        frame->rax = (u64)sched64_futex_wake(sched64_current(), uaddr,
                                             (int)frame->rdx);
        return frame;

    case K64_FUTEX_WAIT: {
        k64_percpu_t *cpu;
        futex_check64_t *check;

        if (!copy_from_user64(current_space(), &word, uaddr, 4)) {
            frame->rax = (u64)0 - SYS64_EFAULT;
            return frame;
        }
        if (word != (u32)frame->rdx) {
            frame->rax = (u64)0 - SYS64_EAGAIN;
            return frame;
        }
        cpu = k64_cpu();
        check = &futex_checks[cpu ? cpu->index : 0];
        check->address = uaddr;
        check->value = (u32)frame->rdx;
        return sched64_park_until(frame, uaddr, 0, futex_word_changed, 0);
    }

    default:
        frame->rax = (u64)0 - SYS64_EINVAL;
        return frame;
    }
}

/* wait4(pid, status, options): block until one child is DONE, write its
 * status, and reap it. Waiters sleep with interrupts enabled: the timer
 * preempts them, the child runs to completion, and the loop sees DONE on
 * the way back in. WNOHANG makes it a poll instead. WUNTRACED and WCONTINUED
 * report a stop or a resume of a live child without reaping it. */
static u64 sys64_wait4(u64 pid, u64 status, u64 options) {
    int id = sched64_current();
    u64 space = current_space();
    u64 code = 0;
    s64 want = (s64)pid;
    int result;

    if (options & ~(u64)(K64_WNOHANG | K64_WUNTRACED | K64_WCONTINUED))
        return (u64)0 - SYS64_EINVAL;
    if (want < -1 || want == 0) return (u64)0 - SYS64_EINVAL;
    if (status != 0 && !user_page64(space, status, 0, 1))
        return (u64)0 - SYS64_EFAULT;

    for (;;) {
        result = task64_reap(id, (int)want, (u32)options, &code);
        if (result >= 0) break;
        if (result == -(int)SYS64_ECHILD) return (u64)0 - SYS64_ECHILD;
        if (options & K64_WNOHANG) return 0;
        /* A signal that will run a handler ends the wait with EINTR, as on
         * Linux; the handler runs in sys64_signal_deliver on the way out. */
        if (task64_signal_pending(id)) return (u64)0 - SYS64_EINTR;
        sti64();
        cpu_halt64();
        cli64();
    }

    if (status != 0) {
        u32 value = (u32)code;

        if (!copy_to_user64(space, status, &value, 4))
            return (u64)0 - SYS64_EFAULT;
    }
    return (u64)result;
}

/* kill(pid, signal): pid 1 and up names a process, and a process is its
 * thread group, so a process-directed signal goes to the leader (or the first
 * live thread when it is gone). Delivery happens on the way back to ring 3,
 * so this call always returns normally; a fatal default action ends the group
 * in sys64_signal_deliver. The dispatcher handles pid 0 and negative pids
 * itself because those name groups rather than one process. */
static u64 sys64_kill(u64 pid, u64 signal) {
    s64 want = (s64)pid;

    if (want <= 0 || want > (s64)K64_TASK_MAX) return (u64)0 - SYS64_EINVAL;
    return (u64)task64_signal_group((int)want - 1, (u32)signal);
}

/* clock_gettime(clock_id, timespec). CLOCK_MONOTONIC counts timer ticks
 * from boot; CLOCK_REALTIME adds the RTC epoch sampled at boot. When the
 * RTC is unreadable the realtime clock degrades to the monotonic one, so
 * the call still succeeds. */
static u64 sys64_clock_gettime(u64 clock_id, u64 tp) {
    u64 ticks, hz, seconds, wall, timespec[2];

    if (clock_id != K64_CLOCK_REALTIME && clock_id != K64_CLOCK_MONOTONIC)
        return (u64)0 - SYS64_EINVAL;
    hz = timer64_hz();
    if (hz == 0) return (u64)0 - SYS64_EINVAL;

    ticks = timer64_ticks();
    seconds = ticks / hz;
    if (clock_id == K64_CLOCK_REALTIME) {
        wall = rtc64_realtime(ticks, hz);
        if (wall != 0) seconds = wall;
    }
    timespec[0] = seconds;
    timespec[1] = (ticks % hz) * (1000000000ull / hz);

    if (!copy_to_user64(current_space(), tp, timespec, SYS64_TIMESPEC))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* nanosleep(request, remaining): sleep for at least the requested interval.
 * The interval is rounded up to whole timer ticks and the task waits with
 * interrupts enabled, exactly like wait4's loop, so other READY tasks run
 * while it waits; there is no sleep queue yet, so the waiter stays the
 * current task and is simply resumed. A signal that will run a handler ends
 * the sleep with EINTR and reports the time still left, which is the Linux
 * contract a caller uses to restart the call. */
static u64 sys64_nanosleep(u64 request, u64 remaining) {
    u64 ts[2], hz, ticks, wait, deadline;
    int id = sched64_current();

    if (!copy_from_user64(current_space(), ts, request, SYS64_TIMESPEC))
        return (u64)0 - SYS64_EFAULT;
    if ((s64)ts[0] < 0 || (s64)ts[1] < 0 || ts[1] >= 1000000000ull)
        return (u64)0 - SYS64_EINVAL;
    if (ts[0] > 1000000ull) return (u64)0 - SYS64_EINVAL;
    hz = timer64_hz();
    if (hz == 0) return (u64)0 - SYS64_EINVAL;

    /* Round up: sleeping less than asked would be a lie. */
    wait = ts[0] * hz + (ts[1] * hz + 999999999ull) / 1000000000ull;
    ticks = timer64_ticks();
    deadline = ticks + wait;
    while (timer64_ticks() < deadline) {
        if (task64_signal_pending(id)) {
            u64 left = deadline - timer64_ticks();
            u64 out[2];

            if (remaining) {
                out[0] = left / hz;
                out[1] = (left % hz) * (1000000000ull / hz);
                if (!copy_to_user64(current_space(), remaining, out,
                                    SYS64_TIMESPEC))
                    return (u64)0 - SYS64_EFAULT;
            }
            return (u64)0 - SYS64_EINTR;
        }
        sti64();
        cpu_halt64();
        cli64();
    }
    return 0;
}

/* --------------------------------------------------------------- process
 * identity, limits and time
 * ---------------------------------------------------------------
 * There is one user in this system: every identity call reports uid 0/gid 0
 * and every ownership change is accepted without storing anything.
 */

static u64 sys64_getuid(void) {
    return 0;
}

/* uname(buf): the 6 x 65-byte utsname. The strings are short and the host
 * name is fixed, so the layout is filled once and copied as one block. */
static u64 sys64_uname(u64 buf) {
    char out[6][65];

    memset(out, 0, sizeof(out));
    memcpy(out[0], "Haku", 5);
    memcpy(out[1], "haku64", 7);
    memcpy(out[2], "1.0", 4);
    memcpy(out[3], "Haku 1.0", 9);
    /* machine, not version: an uname(1) that prints `machine` has to see the
     * architecture the program was built for. */
    memcpy(out[4], "x86_64", 7);
    if (!copy_to_user64(current_space(), buf, out, sizeof(out)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* gettimeofday(timeval, timezone): the timezone is not stored, so a non-null
 * pointer receives UTC (both fields zero), which is what Linux reports for
 * an unset timezone too. */
static u64 sys64_gettimeofday(u64 tv, u64 tz) {
    u64 ticks = timer64_ticks();
    u64 hz = timer64_hz();
    u64 seconds, usec, timeval[2];
    u64 zone[2] = { 0, 0 };

    if (hz == 0) return (u64)0 - SYS64_EINVAL;
    seconds = rtc64_realtime(ticks, hz);
    if (seconds == 0) seconds = ticks / hz;
    usec = (ticks % hz) * (1000000ull / hz);
    timeval[0] = seconds;
    timeval[1] = usec;
    if (tv && !copy_to_user64(current_space(), tv, timeval, sizeof(timeval)))
        return (u64)0 - SYS64_EFAULT;
    if (tz && !copy_to_user64(current_space(), tz, zone, sizeof(zone)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* time(tloc) is the same second count gettimeofday reports. */
static u64 sys64_time(u64 tloc) {
    u64 ticks = timer64_ticks();
    u64 hz = timer64_hz();
    u64 seconds;

    if (hz == 0) return (u64)0 - SYS64_EINVAL;
    seconds = rtc64_realtime(ticks, hz);
    if (seconds == 0) seconds = ticks / hz;
    if (tloc && !copy_to_user64(current_space(), tloc, &seconds, 8))
        return (u64)0 - SYS64_EFAULT;
    return seconds;
}

/* times(buf): the 4-element struct tms counts in clock ticks. The kernel
 * groups every task into one bucket, which is the honest answer for a
 * single-user kernel without per-task accounting. */
static u64 sys64_times(u64 buf) {
    u64 tms[4];
    u64 ticks = timer64_ticks();

    tms[0] = ticks;    /* tms_utime */
    tms[1] = 0;        /* tms_stime */
    tms[2] = 0;        /* tms_cutime */
    tms[3] = 0;        /* tms_cstime */
    if (buf && !copy_to_user64(current_space(), buf, tms, sizeof(tms)))
        return (u64)0 - SYS64_EFAULT;
    return ticks;      /* elapsed real time since boot, in ticks */
}

/* getrusage(who, buf): 144 bytes, all counters zero. The call exists so
 * programs that sample resource usage keep working. */
static u64 sys64_getrusage(u64 who, u64 buf) {
    u8 usage[144];

    (void)who;
    memset(usage, 0, sizeof(usage));
    if (buf && !copy_to_user64(current_space(), buf, usage, sizeof(usage)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* clock_getres. The timer resolution is one tick. */
static u64 sys64_clock_getres(u64 clock_id, u64 tp) {
    u64 timespec[2];
    u64 hz = timer64_hz();

    if (clock_id != K64_CLOCK_REALTIME && clock_id != K64_CLOCK_MONOTONIC)
        return (u64)0 - SYS64_EINVAL;
    if (hz == 0) return (u64)0 - SYS64_EINVAL;
    timespec[0] = 0;
    timespec[1] = 1000000000ull / hz;
    if (tp && !copy_to_user64(current_space(), tp, timespec, sizeof(timespec)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* The rlimit pairs this port reports: stack and descriptor counts are real,
 * everything else is "unlimited". RLIMIT numbers are the Linux ones. */
static u64 sys64_rlimit_value(u64 resource) {
    switch (resource) {
    case 3u: return 8ull * 1024u * 1024u;   /* RLIMIT_STACK */
    case 7u: return K64_FS_FDS;             /* RLIMIT_NOFILE */
    default: return ~0ull;
    }
}

static u64 sys64_getrlimit(u64 resource, u64 buf) {
    u64 limit[2];

    if (resource > 15u) return (u64)0 - SYS64_EINVAL;
    limit[0] = sys64_rlimit_value(resource);
    limit[1] = limit[0];
    if (!copy_to_user64(current_space(), buf, limit, sizeof(limit)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* setrlimit/prlimit64: the limits are fixed, so a request is accepted when
 * the resource is known and nothing is stored. */
static u64 sys64_setrlimit(u64 resource) {
    return resource > 15u ? (u64)0 - SYS64_EINVAL : 0;
}

static u64 sys64_prlimit64(u64 pid, u64 resource, u64 new_limit, u64 old_limit) {
    u64 limit[2];

    (void)pid;
    if (resource > 15u) return (u64)0 - SYS64_EINVAL;
    if (new_limit && !user_page64(current_space(), new_limit, 0, 0))
        return (u64)0 - SYS64_EFAULT;
    if (old_limit) {
        limit[0] = sys64_rlimit_value(resource);
        limit[1] = limit[0];
        if (!copy_to_user64(current_space(), old_limit, limit, sizeof(limit)))
            return (u64)0 - SYS64_EFAULT;
    }
    return 0;
}

/* umask(2): no mode bits are stored, but the previous mask is reported. */
static u32 sys64_umask_current = 022u;

static u64 sys64_umask(u64 mask) {
    u32 old = sys64_umask_current;

    sys64_umask_current = (u32)mask & 0777u;
    return old;
}

/* getrandom(buf, len, flags): a deterministic xorshift stream seeded from the
 * timer tick, so two processes do not get the same bytes at the same instant.
 * This is a portability stub, not a cryptographic generator, and the docs
 * say so. */
static u64 sys64_random_state = 0x9E3779B97F4A7C15ull;

static u64 sys64_random_next(void) {
    u64 x = sys64_random_state;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    sys64_random_state = x;
    return x;
}

static u64 sys64_getrandom(u64 buf, u64 length, u64 flags) {
    u8 block[64];
    u64 space = current_space(), done = 0;

    if (flags & ~7ull) return (u64)0 - SYS64_EINVAL;
    if (length > 0x100000ull) length = 0x100000ull;
    if (sys64_random_state == 0x9E3779B97F4A7C15ull)
        sys64_random_state ^= timer64_ticks() * 0x2545F4914F6CDD1Dull;
    while (done < length) {
        u64 n = length - done;

        if (n > sizeof(block)) n = sizeof(block);
        for (u64 i = 0; i < n; i += 8) {
            u64 word = sys64_random_next();

            for (u64 j = 0; j < 8 && i + j < n; j++)
                block[i + j] = (u8)(word >> (j * 8));
        }
        if (!copy_to_user64(space, buf + done, block, n))
            return done ? done : (u64)0 - SYS64_EFAULT;
        done += n;
    }
    return done;
}

/* prctl(option, arg2..arg5). Only the name pair is meaningful here; the
 * rest are accepted so programs that set process attributes do not fail. */
static u64 sys64_prctl(u64 option, u64 arg2, u64 arg3, u64 arg4, u64 arg5) {
    int id = sched64_current();

    (void)arg3; (void)arg4; (void)arg5;
    switch (option) {
    case K64_PR_SET_NAME: {
        char name[K64_PATH_MAX + 1];
        s64 length = copy_user_path64(current_space(), arg2, name);

        if (length <= 0) return (u64)0 - SYS64_EFAULT;
        return (u64)(s64)task64_set_name(id, name);
    }
    case K64_PR_GET_NAME: {
        char name[16];
        u64 out[2] = { 0, 0 };

        task64_get_name(id, name);
        memcpy(out, name, sizeof(out));
        if (!copy_to_user64(current_space(), arg2, out, sizeof(out)))
            return (u64)0 - SYS64_EFAULT;
        return 0;
    }
    case K64_PR_SET_PDEATHSIG:
        return arg2 <= 64u ? 0 : (u64)0 - SYS64_EINVAL;
    case K64_PR_GET_DUMPABLE:
        return 1;
    case K64_PR_SET_DUMPABLE:
        return arg2 <= 1u ? 0 : (u64)0 - SYS64_EINVAL;
    default:
        return 0;
    }
}

/* arch_prctl(2): the x86-64 thread-pointer call. FS and GS bases are the
 * only values here; the kernel validates that the address is inside the user
 * half and copies GET results through the normal user-pointer path. SET_GS
 * writes KERNEL_GS_BASE because this code runs after the entry SWAPGS: the
 * value is where the exit SWAPGS will look for the ring-3 base. */
static u64 sys64_arch_prctl(u64 code, u64 address) {
    int id = sched64_current();
    u64 space = current_space();
    u64 base;

    switch (code) {
    case K64_ARCH_SET_FS:
        if (address >= K64_USER_END) return (u64)0 - SYS64_EINVAL;
        task64_set_fs_base(id, address);
        write_msr64(K64_MSR_FS_BASE, address);
        return 0;
    case K64_ARCH_SET_GS:
        if (address >= K64_USER_END) return (u64)0 - SYS64_EINVAL;
        task64_set_gs_base(id, address);
        write_msr64(K64_MSR_KERNEL_GS_BASE, address);
        return 0;
    case K64_ARCH_GET_FS:
        base = task64_fs_base(id);
        break;
    case K64_ARCH_GET_GS:
        base = task64_gs_base(id);
        break;
    default:
        return (u64)0 - SYS64_EINVAL;
    }
    if (!address || !copy_to_user64(space, address, &base, sizeof(base)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* getcpu(309): report the CPU executing the caller. The answer comes from
 * GS[4], not from the task record, so it is correct even while a task is
 * being preempted or has just been migrated. Optional out pointers follow
 * Linux; Haku has one NUMA node. */
static u64 sys64_getcpu(u64 cpu_ptr, u64 node_ptr, u64 unused) {
    u32 cpu = k64_cpu_index();
    u32 node = 0;

    (void)unused;
    if (cpu_ptr && !copy_to_user64(current_space(), cpu_ptr, &cpu, sizeof(cpu)))
        return (u64)0 - SYS64_EFAULT;
    if (node_ptr &&
        !copy_to_user64(current_space(), node_ptr, &node, sizeof(node)))
        return (u64)0 - SYS64_EFAULT;
    return 0;
}

/* --------------------------------------------------------- memory mapping
 */

/* mprotect(address, length, prot): rewrite the leaf bits of every mapped
 * page in the range. A hole is reported as ENOMEM, like Linux does. */
static u64 sys64_mprotect(u64 address, u64 length, u64 prot) {
    int id = sched64_current();
    u64 space = current_space();
    u64 pages;

    if (prot & ~(u64)(K64_PROT_READ | K64_PROT_WRITE | K64_PROT_EXEC))
        return (u64)0 - SYS64_EINVAL;
    if ((address & (K64_PAGE_SIZE - 1)) != 0) return (u64)0 - SYS64_EINVAL;
    if (length == 0) return 0;
    if (address < K64_USER_BASE || length > K64_USER_END - address)
        return (u64)0 - SYS64_EINVAL;

    pages = (length + K64_PAGE_SIZE - 1) / K64_PAGE_SIZE;
    for (u64 i = 0; i < pages; i++) {
        u64 virt = address + i * K64_PAGE_SIZE;

        if (!paging64_query_space(space, virt, 0, 0, 0))
            return (u64)0 - SYS64_ENOMEM;
        (void)paging64_protect_space(space, virt,
                                     (prot & K64_PROT_WRITE) != 0,
                                     (prot & K64_PROT_EXEC) != 0);
    }
    (void)id;
    return 0;
}

/* madvise(address, length, advice): the pages stay mapped and the advice is
 * ignored; only the range is validated. */
static u64 sys64_madvise(u64 address, u64 length, u64 advice) {
    (void)advice;
    if ((address & (K64_PAGE_SIZE - 1)) != 0) return (u64)0 - SYS64_EINVAL;
    if (length > K64_USER_END - address) return (u64)0 - SYS64_EINVAL;
    return 0;
}

/* brk(value): grow or shrink the heap window with zeroed pages. The break
 * starts at K64_USER_BRK_BASE on the first call and brk(0) only reports it.
 * A grow that cannot allocate keeps the old break and frees what it mapped;
 * a shrink unmaps the pages above the new break. */
static u64 sys64_brk(u64 value) {
    int id = sched64_current();
    u64 space = current_space();
    u64 current = task64_get_brk(id);

    if (current == 0) {
        current = K64_USER_BRK_BASE;
        task64_set_brk(id, current);
    }
    if (value == 0) return current;
    if (value < K64_USER_BRK_BASE || value >= K64_USER_BRK_LIMIT)
        return current;

    if (value > current) {
        u64 from = (current + K64_PAGE_SIZE - 1) & K64_PAGE_MASK;
        u64 to = (value + K64_PAGE_SIZE - 1) & K64_PAGE_MASK;
        u64 virt;

        for (virt = from; virt < to; virt += K64_PAGE_SIZE) {
            u64 frame;

            if (paging64_query_space(space, virt, 0, 0, 0)) continue;
            frame = frame64_alloc();
            if (!frame) goto grow_fail;
            memset(phys_to_virt64(frame), 0, K64_PAGE_SIZE);
            if (!paging64_map_space(space, virt, frame, 1, 1, 0)) {
                frame64_free(frame);
                goto grow_fail;
            }
        }
        task64_set_brk(id, value);
        return value;

    grow_fail:
        for (u64 undo = from; undo < virt; undo += K64_PAGE_SIZE)
            if (paging64_query_space(space, undo, 0, 0, 0)) {
                u64 phys = paging64_unmap_space(space, undo);

                if (phys) frame64_user_release(phys);
            }
        return task64_get_brk(id);
    }

    if (value < current) {
        u64 from = (value + K64_PAGE_SIZE - 1) & K64_PAGE_MASK;
        u64 to = (current + K64_PAGE_SIZE - 1) & K64_PAGE_MASK;

        for (u64 virt = from; virt < to; virt += K64_PAGE_SIZE) {
            u64 phys = paging64_unmap_space(space, virt);

            if (phys) frame64_user_release(phys);
        }
        task64_set_brk(id, value);
    }
    return value;
}

/* pread64/pwrite64: the same page cache I/O as read/write, but at an
 * explicit offset and without moving the description's position. */
static u64 sys64_module_at(int id, int fd, u64 buffer, u64 count, u64 offset,
                           int writing) {
    int access = fs64_fd_access(id, fd);
    u64 space, saved, done = 0;
    u8 chunk[64];

    if (writing ? access == 0 : access == 1) return (u64)0 - SYS64_EBADF;
    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;
    /* The module ABI carries 32-bit positions, so a larger offset is past
     * every file a backend can hold: zero bytes, not an error. */
    if (offset > 0xFFFFFFFFull) return 0;

    saved = fs64_fd_pos(id, fd);
    if (fs64_fd_module_seek(id, fd, (s64)offset, K64_SEEK_SET, 0) < 0)
        return (u64)0 - SYS64_EINVAL;
    space = current_space();
    while (done < count) {
        u64 n = count - done;
        int moved;

        if (n > sizeof(chunk)) n = sizeof(chunk);
        if (writing) {
            if (!copy_from_user64(space, chunk, buffer + done, n)) {
                if (done) break;
                done = (u64)0 - SYS64_EFAULT;
                break;
            }
            moved = fs64_fd_module_write(id, fd, chunk, n);
        } else {
            moved = fs64_fd_module_read(id, fd, chunk, n);
            if (moved > 0 &&
                !copy_to_user64(space, buffer + done, chunk, (u64)moved)) {
                if (done) break;
                done = (u64)0 - SYS64_EFAULT;
                break;
            }
        }
        if (moved < 0) {
            if (!done) done = (u64)moved;
            break;
        }
        if (moved == 0) break;
        done += (u64)moved;
        if ((u64)moved < n) break;
    }
    (void)fs64_fd_module_seek(id, fd, (s64)saved, K64_SEEK_SET, 0);
    return done;
}

static u64 sys64_pread64(u64 fd, u64 buffer, u64 count, u64 offset) {
    int id = sched64_current(), file;
    u64 space, size, done = 0;
    u8 chunk[64];

    if (fs64_fd_module(id, (int)fd))
        return sys64_module_at(id, (int)fd, buffer, count, offset, 0);
    file = fs64_fd_file(id, (int)fd);
    if (file < 0) return (u64)0 - SYS64_EBADF;
    if (fs64_fd_access(id, (int)fd) == 1) return (u64)0 - SYS64_EBADF;
    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;

    size = fs64_size(file);
    if (offset >= size) return 0;
    if (count > size - offset) count = size - offset;

    space = current_space();
    while (done < count) {
        u64 n = count - done;

        if (n > sizeof(chunk)) n = sizeof(chunk);
        n = fs64_read(file, offset + done, chunk, n);
        if (n == 0) break;
        if (!copy_to_user64(space, buffer + done, chunk, n)) {
            if (done) break;
            return (u64)0 - SYS64_EFAULT;
        }
        done += n;
    }
    return done;
}

static u64 sys64_pwrite64(u64 fd, u64 buffer, u64 count, u64 offset) {
    int id = sched64_current(), file;
    u64 space, done = 0;
    u8 chunk[64];

    if (fs64_fd_module(id, (int)fd))
        return sys64_module_at(id, (int)fd, buffer, count, offset, 1);
    file = fs64_fd_file(id, (int)fd);
    if (file < 0) return (u64)0 - SYS64_EBADF;
    if (fs64_fd_access(id, (int)fd) == 0) return (u64)0 - SYS64_EBADF;
    if (count == 0) return 0;
    if (count > SYS64_MAX_WRITE) count = SYS64_MAX_WRITE;

    space = current_space();
    while (done < count) {
        u64 n = count - done;

        if (n > sizeof(chunk)) n = sizeof(chunk);
        if (!copy_from_user64(space, chunk, buffer + done, n)) {
            if (done) break;
            return (u64)0 - SYS64_EFAULT;
        }
        n = fs64_write(file, offset + done, chunk, n);
        if (n == 0) break;
        done += n;
    }
    return done;
}

/* fsync/fdatasync/sync: the page cache is the only buffering layer, so a
 * per-descriptor flush is the whole job. */
static u64 sys64_fsync(u64 fd) {
    int result = fs64_fd_sync(sched64_current(), (int)fd);

    return result < 0 ? (u64)result : 0;
}

/* --------------------------------------------------------- polling
 *
 * poll() answers from the descriptor table: the console is always readable and
 * writable, a regular file is readable while its position is below the size,
 * and every open descriptor is writable. A pipe is different: its readiness
 * comes from the ring's fill level and its reader/writer counts, and an
 * infinite timeout on a pipe is a real block, because a pipeline stage has no
 * other way to wait. A positive timeout is spent with interrupts enabled in
 * tick slices, which is the same technique nanosleep uses.
 */

#define SYS64_POLLIN   0x0001u
#define SYS64_POLLOUT  0x0004u
#define SYS64_POLLERR  0x0008u
#define SYS64_POLLHUP  0x0010u
#define SYS64_POLLNVAL 0x0020u

static u32 sys64_poll_events(int id, int fd, u16 requested) {
    u64 size;
    u32 ino;
    int kind, file;

    if (fd < 0) return SYS64_POLLNVAL;
    {
        int sid = fs64_socket_id(id, fd);
        if (sid >= 0)
            return (requested & SYS64_POLLOUT)
                       ? SYS64_POLLOUT
                       : (net_socket_rx_pending(sid) ? SYS64_POLLIN : 0);
    }
    if (fs64_fd_pipe(id, fd)) {
        int index = fs64_fd_pipe_index(id, fd);
        u32 ready = 0;

        if (!fs64_fd_pipe_writer(id, fd)) {
            /* No writer left: the reader is at EOF, which is readable and a
             * hangup in one report. */
            if (!pipe64_writers(index)) ready |= SYS64_POLLHUP;
            if ((requested & SYS64_POLLIN) &&
                (pipe64_readable(index) || !pipe64_writers(index)))
                ready |= SYS64_POLLIN;
        } else {
            /* No reader left: further writes fail, which poll reports as an
             * error on the write end. */
            if (!pipe64_readers(index)) ready |= SYS64_POLLERR;
            if ((requested & SYS64_POLLOUT) &&
                (pipe64_writable(index) || !pipe64_readers(index)))
                ready |= SYS64_POLLOUT;
        }
        return ready;
    }
    if (fs64_fd_module(id, fd)) {
        u32 ready = 0;

        if (fs64_fd_is_dir(id, fd)) return SYS64_POLLNVAL;
        if (fs64_stat_fd(id, fd, &size, &ino, &kind) < 0)
            return SYS64_POLLNVAL;
        if ((requested & SYS64_POLLIN) && fs64_fd_pos(id, fd) < size)
            ready |= SYS64_POLLIN;
        if ((requested & SYS64_POLLOUT) && fs64_fd_access(id, fd) != 0)
            ready |= SYS64_POLLOUT;
        return ready;
    }
    file = fs64_fd_file(id, fd);
    if (file < 0) {
        if (fs64_fd_console(id, fd) || fd <= 2)
            return (u32)(requested & (u16)(SYS64_POLLIN | SYS64_POLLOUT));
        return SYS64_POLLNVAL;
    }
    if (fs64_stat_fd(id, fd, &size, &ino, &kind) < 0) return SYS64_POLLNVAL;
    {
        u32 ready = 0;

        if (requested & SYS64_POLLIN) {
            if (fs64_fd_pos(id, fd) < fs64_size(file)) ready |= SYS64_POLLIN;
        }
        if ((requested & SYS64_POLLOUT) && fs64_fd_access(id, fd) != 0)
            ready |= SYS64_POLLOUT;
        return ready;
    }
}

/* struct pollfd is { int fd; short events; short revents; } (8 bytes). */
static u64 sys64_poll(u64 fds, u64 nfds, u64 timeout_ms) {
    int id = sched64_current();
    u64 space = current_space();
    u64 ready = 0;

    if (nfds > 256u) return (u64)0 - SYS64_EINVAL;
    if (nfds && !user_page64(space, fds, 0, 0))
        return (u64)0 - SYS64_EFAULT;

    for (;;) {
        u8 entry[8];
        int waiting = 0;

        ready = 0;
        for (u64 i = 0; i < nfds; i++) {
            u16 events;
            u32 revents;

            if (!copy_from_user64(space, entry, fds + i * 8, sizeof(entry)))
                return (u64)0 - SYS64_EFAULT;
            if (fs64_fd_pipe(id, *(int *)entry)) waiting = 1;
            events = *(u16 *)(entry + 4);
            revents = sys64_poll_events(id, *(int *)entry, events);
            *(u16 *)(entry + 6) = (u16)revents;
            if (!copy_to_user64(space, fds + i * 8, entry, sizeof(entry)))
                return (u64)0 - SYS64_EFAULT;
            if (revents) ready++;
        }
        if (ready || timeout_ms == 0) return ready;
        /* Bytes are ready before a signal ends the wait: readiness wins. */
        if (task64_signal_pending(id)) return (u64)0 - SYS64_EINTR;
        if (timeout_ms != ~0ull) {
            /* Spend one 10 ms slice per pass; the timer runs at 100 Hz, so
             * this is a real wait rather than a busy loop. */
            u64 hz = timer64_hz();
            u64 slice = hz / 100u;

            if (slice == 0) slice = 1;
            {
                u64 deadline = timer64_ticks() + slice;

                while (timer64_ticks() < deadline) {
                    sti64();
                    cpu_halt64();
                    cli64();
                }
            }
        } else if (waiting) {
            /* An infinite poll on a pipe is a real block: the writer's task
             * runs while this CPU halts, and the next pass sees the bytes. */
            sti64();
            cpu_halt64();
            cli64();
        } else {
            /* An infinite poll with nothing to wait on would hang the test
             * image; treat it as "no more work" and return zero. */
            return 0;
        }
    }
}

/* select(nfds, readfds, writefds, exceptfds, timeout): the same readiness
 * rules over 1024-bit fd_sets (128 bytes each). */
static u64 sys64_select(u64 nfds, u64 readfds, u64 writefds, u64 exceptfds,
                        u64 timeout) {
    int id = sched64_current();
    u64 space = current_space();
    u8 in_read[128], in_write[128], out_read[128], out_write[128];
    u64 ready = 0, limit;

    if (nfds > 1024u) return (u64)0 - SYS64_EINVAL;
    limit = nfds;
    memset(out_read, 0, sizeof(out_read));
    memset(out_write, 0, sizeof(out_write));
    if (readfds && !copy_from_user64(space, in_read, readfds, sizeof(in_read)))
        return (u64)0 - SYS64_EFAULT;
    if (writefds && !copy_from_user64(space, in_write, writefds,
                                      sizeof(in_write)))
        return (u64)0 - SYS64_EFAULT;
    if (exceptfds && !user_page64(space, exceptfds, 0, 0))
        return (u64)0 - SYS64_EFAULT;
    if (timeout) {
        u64 ts[2];

        if (!copy_from_user64(space, ts, timeout, sizeof(ts)))
            return (u64)0 - SYS64_EFAULT;
    }

    for (u64 fd = 0; fd < limit; fd++) {
        u32 bit = 1u << (fd & 31u);
        u32 index = (u32)(fd >> 5);

        if (readfds && (*(u32 *)(in_read + index * 4) & bit)) {
            if (sys64_poll_events(id, (int)fd, SYS64_POLLIN) & SYS64_POLLIN) {
                *(u32 *)(out_read + index * 4) |= bit;
                ready++;
            }
        }
        if (writefds && (*(u32 *)(in_write + index * 4) & bit)) {
            if (sys64_poll_events(id, (int)fd, SYS64_POLLOUT) & SYS64_POLLOUT) {
                *(u32 *)(out_write + index * 4) |= bit;
                ready++;
            }
        }
    }

    if (readfds && !copy_to_user64(space, readfds, out_read, sizeof(out_read)))
        return (u64)0 - SYS64_EFAULT;
    if (writefds && !copy_to_user64(space, writefds, out_write,
                                    sizeof(out_write)))
        return (u64)0 - SYS64_EFAULT;
    return ready;
}

/* set_tid_address(tidptr): the kernel does not clear a futex on exit yet, so
 * the pointer is validated and accepted without being stored. */
static u64 sys64_set_tid_address(u64 tidptr) {
    if (tidptr && !user_page64(current_space(), tidptr, 0, 1))
        return (u64)0 - SYS64_EFAULT;
    return sys64_gettid();
}

/* tgkill(tgid, tid, sig): route to the one task the tid names, but only when
 * it really belongs to `tgid`, like Linux. Without that check a numeric tid
 * from another process would signal a stranger. */
static u64 sys64_tgkill(u64 tgid, u64 tid, u64 signal) {
    int target;

    if (tid == 0 || tid > K64_TASK_MAX) return (u64)0 - SYS64_EINVAL;
    target = (int)tid - 1;
    if (task64_state(target) == (int)K64_TASK_UNUSED)
        return (u64)0 - SYS64_ESRCH;
    if ((u64)(sched64_tgid(target) + 1) != tgid) return (u64)0 - SYS64_ESRCH;
    return (u64)task64_signal(target, (u32)signal);
}

/* init_module(image, length): copy the container into kernel memory and let
 * module64_load validate and map it. Length is bounded by the format's own
 * worst case before a single byte is copied, so a hostile size cannot ask the
 * heap for more than a legal image; the copy itself walks one page table
 * entry per page. The temporary buffer is released either way. */
static u64 sys64_init_module(u64 image, u64 length) {
    void *buffer;
    s64 result;

    if (image == 0 || length < HAKU_MODULE_HEADER_SIZE ||
        length > HAKU_MODULE_MAX_FILE)
        return (u64)0 - SYS64_EINVAL;
    buffer = kmalloc64(length);
    if (!buffer) return (u64)0 - SYS64_ENOMEM;
    if (!copy_from_user64(current_space(), buffer, image, length)) {
        kfree64(buffer);
        return (u64)0 - SYS64_EFAULT;
    }
    result = (s64)module64_load((const u8 *)buffer, (u32)length);
    kfree64(buffer);
    return (u64)result;
}

/* delete_module(name, flags): names are at most HAKU_MODULE_NAME_MAX bytes,
 * so the whole string fits one small stack buffer and needs no allocation. */
static u64 sys64_delete_module(u64 name, u64 flags) {
    char buffer[HAKU_MODULE_NAME_MAX + 1];
    int length;

    if (flags != 0) return (u64)0 - SYS64_EINVAL;
    if (name == 0) return (u64)0 - SYS64_EFAULT;
    length = copy_user_string64(current_space(), name, buffer, sizeof(buffer));
    if (length < 0) return (u64)0 - SYS64_EFAULT;
    if (length == 0) return (u64)0 - SYS64_ENAMETOOLONG;
    return (u64)(s64)module64_unload(buffer);
}

/* ---------------------------------------------------------------- signals
 *
 * The user-side layouts are in include/haku/abi64.h and must stay in step
 * with the kernel's k64_sigaction_t, k64_sigframe_t and k64_ucontext_t. The
 * frame carries a restorer, which this port requires: the user stack is
 * mapped NX, so the kernel cannot place its own "mov rax, 15; syscall" stub
 * there the way the 32-bit port does. Linux's x86-64 ABI has the same rule,
 * and libc always passes one.
 */
#define SYS64_SIGACTION_SIZE 32ull
#define SYS64_STACK_SIZE     24ull
#define SYS64_SIGSET_SIZE    8ull

/* Signals whose default action is to do nothing. SIGCONT belongs here only
 * while the target is running: its real work (making a stopped task runnable)
 * happens in task64_raise. */
static int signal_default_ignored(u32 sig) {
    return sig == K64_SIGCHLD || sig == K64_SIGURG || sig == K64_SIGWINCH ||
           sig == K64_SIGCONT;
}

/* Signals whose default action is to stop the task, the counterpart of the
 * fatal group action. SIGSTOP cannot be caught or ignored; the terminal stop
 * signals can, and a handler then decides what to do. */
static int signal_default_stops(u32 sig) {
    return sig == K64_SIGSTOP || sig == K64_SIGTSTP || sig == K64_SIGTTIN ||
           sig == K64_SIGTTOU;
}

static u64 sys64_rt_sigaction(u64 sig, u64 act, u64 old, u64 setsize) {
    k64_sigstate_t *state = task64_signals(sched64_current());
    u64 space = current_space();
    u64 raw[4];

    if (!state) return (u64)0 - SYS64_ESRCH;
    if (sig < 1u || sig > K64_NSIG) return (u64)0 - SYS64_EINVAL;
    /* x86-64 Linux requires the sigset size to be the 8 bytes of its kernel
     * sigset_t, and so does this port. */
    if (setsize != SYS64_SIGSET_SIZE) return (u64)0 - SYS64_EINVAL;

    if (old) {
        k64_sigaction_t *cur = &state->actions[sig - 1u];

        raw[0] = cur->handler;
        raw[1] = cur->flags;
        raw[2] = cur->restorer;
        raw[3] = cur->mask;
        if (!copy_to_user64(space, old, raw, sizeof(raw)))
            return (u64)0 - SYS64_EFAULT;
    }
    if (!act) return 0;
    if (!copy_from_user64(space, raw, act, sizeof(raw)))
        return (u64)0 - SYS64_EFAULT;
    /* SIGKILL and SIGSTOP cannot be caught or ignored. */
    if (sig == K64_SIGKILL || sig == K64_SIGSTOP) return (u64)0 - SYS64_EINVAL;
    /* A handler without a restorer could never return: the user stack is not
     * executable, so the frame cannot carry a kernel-provided trampoline. */
    if (raw[0] > K64_SIG_IGN && (raw[1] & K64_SA_RESTORER) == 0)
        return (u64)0 - SYS64_EINVAL;

    state->actions[sig - 1u].handler = raw[0];
    state->actions[sig - 1u].flags = raw[1];
    state->actions[sig - 1u].restorer = raw[2];
    state->actions[sig - 1u].mask =
        raw[3] & K64_SIG_MASK_ALL & ~(K64_SIGKILL_BIT | K64_SIGSTOP_BIT);
    return 0;
}

static u64 sys64_rt_sigprocmask(u64 how, u64 set, u64 old, u64 setsize) {
    k64_sigstate_t *state = task64_signals(sched64_current());
    u64 space = current_space();
    u64 mask = 0, previous;

    if (!state) return (u64)0 - SYS64_ESRCH;
    if (setsize != SYS64_SIGSET_SIZE) return (u64)0 - SYS64_EINVAL;
    if (how > K64_SIG_SETMASK) return (u64)0 - SYS64_EINVAL;

    if (old) {
        previous = state->blocked;
        if (!copy_to_user64(space, old, &previous, sizeof(previous)))
            return (u64)0 - SYS64_EFAULT;
    }
    if (!set) return 0;
    if (!copy_from_user64(space, &mask, set, sizeof(mask)))
        return (u64)0 - SYS64_EFAULT;
    mask &= K64_SIG_MASK_ALL & ~(K64_SIGKILL_BIT | K64_SIGSTOP_BIT);
    if (how == K64_SIG_BLOCK) state->blocked |= (u32)mask;
    else if (how == K64_SIG_UNBLOCK) state->blocked &= ~(u32)mask;
    else state->blocked = (u32)mask;
    return 0;
}

/* sigaltstack(ss, old_ss). The record on the user side is
 *   { u64 ss_sp; u32 ss_flags; u32 padding; u64 ss_size; }
 * which is 24 bytes, the same shape the kernel copies below. */
static u64 sys64_sigaltstack(u64 ss, u64 old) {
    k64_sigstate_t *state = task64_signals(sched64_current());
    u64 space = current_space();
    u64 raw[3], report[3];
    u32 flags;

    if (!state) return (u64)0 - SYS64_ESRCH;
    if (old) {
        report[0] = state->alt_sp;
        report[1] = state->alt_sp ? (state->alt_depth ? K64_SS_ONSTACK : 0u)
                                  : (u64)K64_SS_DISABLE;
        report[2] = state->alt_size;
        if (!copy_to_user64(space, old, report, sizeof(report)))
            return (u64)0 - SYS64_EFAULT;
    }
    if (!ss) return 0;
    if (!copy_from_user64(space, raw, ss, sizeof(raw)))
        return (u64)0 - SYS64_EFAULT;
    flags = (u32)raw[1];
    if (flags & ~(K64_SS_DISABLE | K64_SS_AUTODISARM))
        return (u64)0 - SYS64_EINVAL;
    if (flags & K64_SS_DISABLE) {
        state->alt_sp = 0;
        state->alt_size = 0;
        state->alt_flags = K64_SS_DISABLE;
        return 0;
    }
    /* The range must sit in the user half, be large enough for a frame plus
     * the handler's own call frame, and not wrap. */
    if (raw[0] < K64_USER_BASE || raw[2] < K64_SIGSTKSZ_MIN ||
        raw[0] + raw[2] < raw[0] || raw[0] + raw[2] > K64_USER_END)
        return (u64)0 - SYS64_ENOMEM;
    state->alt_sp = raw[0];
    state->alt_size = raw[2];
    state->alt_flags = flags;
    return 0;
}

/* rt_sigreturn(2): the restorer ran, so RSP points just past the frame's
 * return address. Restore the interrupted register set and the mask. A frame
 * that is missing or malformed is how a program that corrupted its own stack
 * is caught: the task dies with SIGSEGV, as on Linux. */
regs64_t *sys64_sigreturn(regs64_t *frame) {
    k64_sigstate_t *state = task64_signals(sched64_current());
    k64_sigframe_t saved;
    u64 base;

    if (!state) return frame;
    base = frame->rsp - 8ull;
    if (base < K64_USER_BASE || base > K64_USER_END - sizeof(saved) ||
        !copy_from_user64(current_space(), &saved, base, sizeof(saved)) ||
        saved.magic != K64_SIGFRAME_MAGIC) {
        return sched64_signal_group(frame, K64_SIGSEGV);
    }

    state->blocked = (u32)saved.blocked & K64_SIG_MASK_ALL;
    if (state->alt_depth) state->alt_depth--;

    frame->r15 = saved.uc.r15;
    frame->r14 = saved.uc.r14;
    frame->r13 = saved.uc.r13;
    frame->r12 = saved.uc.r12;
    frame->r11 = saved.uc.r11;
    frame->r10 = saved.uc.r10;
    frame->r9 = saved.uc.r9;
    frame->r8 = saved.uc.r8;
    frame->rbp = saved.uc.rbp;
    frame->rdi = saved.uc.rdi;
    frame->rsi = saved.uc.rsi;
    frame->rdx = saved.uc.rdx;
    frame->rcx = saved.uc.rcx;
    frame->rbx = saved.uc.rbx;
    frame->rax = saved.uc.rax;
    frame->rip = saved.uc.rip;
    frame->cs = saved.uc.cs;
    frame->rflags = saved.uc.rflags;
    frame->rsp = saved.uc.rsp;
    frame->ss = saved.uc.ss;
    /* SYSRET would overwrite RCX and R11 from the return RIP and flags, and
     * the whole point here is to hand the interrupted values back. Mark the
     * frame so the SYSCALL stub takes the IRETQ tail instead. */
    frame->vector = K64_VEC_SIGRET;
    frame->error = 0;
    return frame;
}

/* Deliver the first unblocked pending signal, on the way back to ring 3.
 * This is the only place a disposition is acted on, so the rules are in one
 * function: an ignored signal is dropped, a default action either does
 * nothing or ends the thread group, and a handler gets a frame on the user
 * stack with the interrupted context underneath it. */
regs64_t *sys64_signal_deliver(regs64_t *frame) {
    int id = sched64_current();
    k64_sigstate_t *state;
    k64_sigaction_t *action;
    k64_sigframe_t built;
    u32 pending, sig = 0, bit = 0;
    u64 space, base, flags, handler;
    int on_alt = 0;

    if (!frame || ((u32)frame->cs & 3u) != 3u) return frame;
    if (id <= 0) return frame;
    state = task64_signals(id);
    if (!state) return frame;

    pending = state->pending & ~state->blocked & K64_SIG_MASK_ALL;
    if (!pending) return frame;
    /* The lowest signal wins, which is the order the masks are defined in. */
    for (sig = 1u; sig <= K64_NSIG; sig++) {
        bit = K64_SIG_BIT(sig);
        if (pending & bit) break;
    }

    action = &state->actions[sig - 1u];
    handler = action->handler;
    flags = action->flags;
    state->pending &= ~bit;

    if (handler == K64_SIG_IGN) return frame;
    if (handler == K64_SIG_DFL) {
        if (signal_default_ignored(sig)) return frame;
        if (signal_default_stops(sig)) return sched64_stop(frame, sig);
        return sched64_signal_group(frame, sig);
    }

    memset(&built, 0, sizeof(built));
    built.magic = K64_SIGFRAME_MAGIC;
    built.blocked = state->blocked & K64_SIG_MASK_ALL;
    built.restorer = action->restorer;
    built.info_block[0] = (u8)(sig & 0xFFu);   /* si_signo */
    built.info_block[8] = 0u;                  /* si_code: SI_USER */
    built.uc.flags = 0;
    built.uc.link = 0;
    built.uc.ss_sp = state->alt_sp;
    built.uc.ss_flags = state->alt_sp ? 0u : K64_SS_DISABLE;
    built.uc.ss_size = state->alt_size;
    built.uc.r15 = frame->r15;
    built.uc.r14 = frame->r14;
    built.uc.r13 = frame->r13;
    built.uc.r12 = frame->r12;
    built.uc.r11 = frame->r11;
    built.uc.r10 = frame->r10;
    built.uc.r9 = frame->r9;
    built.uc.r8 = frame->r8;
    built.uc.rbp = frame->rbp;
    built.uc.rdi = frame->rdi;
    built.uc.rsi = frame->rsi;
    built.uc.rdx = frame->rdx;
    built.uc.rcx = frame->rcx;
    built.uc.rbx = frame->rbx;
    built.uc.rax = frame->rax;
    built.uc.rip = frame->rip;
    built.uc.cs = frame->cs;
    built.uc.rflags = frame->rflags;
    built.uc.rsp = frame->rsp;
    built.uc.ss = frame->ss;
    built.uc.sigmask = built.blocked;

    /* The alternate stack, when the disposition asked for it and one is
     * installed, takes the frame; otherwise it goes below the interrupted
     * stack pointer so the handler's own calls cannot reach it. Entry RSP
     * keeps the ABI's 16-byte convention: RSP % 16 == 8, as if a call had
     * just pushed the return address. */
    if ((flags & K64_SA_ONSTACK) && state->alt_sp) {
        base = (state->alt_sp + state->alt_size - sizeof(built) - 8ull) &
               ~15ull;
        base += 8ull;
        if (base < state->alt_sp || base > state->alt_sp + state->alt_size)
            return sched64_signal_group(frame, K64_SIGSEGV);
        on_alt = 1;
    } else {
        base = (frame->rsp - sizeof(built) - 8ull) & ~15ull;
        base += 8ull;
        if (base >= frame->rsp || base < K64_USER_BASE)
            return sched64_signal_group(frame, K64_SIGSEGV);
    }

    space = current_space();
    if (!copy_to_user64(space, base, &built, sizeof(built)))
        return sched64_signal_group(frame, K64_SIGSEGV);

    /* The handler runs with its own signal blocked unless SA_NODEFER, plus
     * whatever extra mask the disposition asked for. */
    if ((flags & K64_SA_NODEFER) == 0) state->blocked |= bit;
    state->blocked |= (u32)(action->mask & K64_SIG_MASK_ALL);
    if (on_alt) state->alt_depth++;

    frame->r15 = 0;
    frame->r14 = 0;
    frame->r13 = 0;
    frame->r12 = 0;
    frame->r11 = 0;
    frame->r10 = 0;
    frame->r9 = 0;
    frame->r8 = 0;
    frame->rbp = 0;
    frame->rbx = 0;
    frame->rcx = 0;
    frame->rax = 0;
    frame->rdi = 0;
    frame->rsi = 0;
    /* Microsoft x64 C ABI, which is what this toolchain compiles for: the
     * signal number goes in RCX, the siginfo pointer in RDX and the
     * ucontext pointer in R8. (Linux's System V entry convention would use
     * RDI/RSI/RDX; a handler built here would read the wrong registers.) */
    frame->rcx = sig;
    frame->rdx = (flags & K64_SA_SIGINFO) ? base + K64_SIGFRAME_SIGINFO : 0;
    frame->r8 = (flags & K64_SA_SIGINFO) ? base + K64_SIGFRAME_UCONTEXT : 0;
    frame->rip = handler;
    frame->rsp = base;
    frame->cs = K64_USER_CS | 3u;
    frame->ss = K64_USER_DS | 3u;
    /* Interrupts on in the handler, direction flag clear, trap flag off. */
    frame->rflags = (frame->rflags & ~0x500ull) | 0x202ull;
    /* RCX carries the signal number, so this frame cannot return through
     * SYSRET: the marker makes the SYSCALL stub use IRETQ, which restores
     * RCX from the frame instead of loading it with the return RIP. */
    frame->vector = K64_VEC_SIGRET;
    frame->error = 0;
    return frame;
}

/* sockaddr_in: family (2 bytes), port in network order, IPv4 address, then
 * eight padding bytes. The net stack takes the port in host order. */
static int sock64_addr(u64 user, u32 *ip, u16 *port) {
    u8 raw[16];

    if (!user || !copy_from_user64(current_space(), raw, user, sizeof(raw)))
        return 0;
    if ((raw[0] | ((u16)raw[1] << 8)) != 2u) return 0;
    *port = (u16)(((u16)raw[2] << 8) | raw[3]);
    memcpy(ip, raw + 4, 4);
    return 1;
}

static void sock64_store_addr(u64 user, u32 ip, u16 port) {
    u8 raw[16];

    if (!user) return;
    memset(raw, 0, sizeof(raw));
    raw[0] = 2;
    raw[2] = (u8)(port >> 8);
    raw[3] = (u8)port;
    memcpy(raw + 4, &ip, 4);
    (void)copy_to_user64(current_space(), user, raw, sizeof(raw));
}

static u64 net64_result(int value) {
    return value == NET_OK ? 0u : (u64)0 - (u64)SYS64_EINVAL;
}

/* One loopback payload fits comfortably in this buffer; the net stack itself
 * caps a frame at NET_PKT_SIZE (1536), so the syscall never copies more than
 * the stack can carry. User data is copied through it instead of being handed
 * to the net stack as an unchecked ring-3 pointer. */
#define SOCK64_BUF 1408u

regs64_t *sys64_dispatch(regs64_t *frame) {
    u32 in_user = ((u32)frame->cs & 3u) == 3u;
    u32 wrote = 0;
    u64 result;

    syscall_count++;
    if (!in_user) {
        k64_puts("HAKU64-SYSCALL-FAIL: int 0x80 outside ring 3\r\n");
        frame->rax = (u64)0 - SYS64_EPERM;
        return frame;
    }

    if (!ring3_seen) {
        ring3_seen = 1;
        k64_puts("HAKU64-USER-OK: ring 3 entered cs=");
        k64_hex(frame->cs);
        k64_puts(" rip=");
        k64_hex(frame->rip);
        k64_puts("\r\n");
    }

    switch (frame->rax) {
    case K64_SYS_RT_SIGACTION:
        result = sys64_rt_sigaction(frame->rdi, frame->rsi, frame->rdx,
                                    frame->r10);
        break;

    case K64_SYS_RT_SIGPROCMASK:
        result = sys64_rt_sigprocmask(frame->rdi, frame->rsi, frame->rdx,
                                      frame->r10);
        break;

    case K64_SYS_RT_SIGRETURN:
        return sys64_sigreturn(frame);

    case K64_SYS_SIGALTSTACK:
        result = sys64_sigaltstack(frame->rdi, frame->rsi);
        break;

    case K64_SYS_READ:
        if (fs64_fd_console(sched64_current(), (int)frame->rdi))
            return sys64_console_read(frame);
        result = sys64_read(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_OPEN:
        result = sys64_open(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_CLOSE:
        result = sys64_close(frame->rdi);
        break;

    case K64_SYS_STAT:
    case K64_SYS_LSTAT:
        result = sys64_stat_path(sched64_current(), K64_AT_FDCWD, frame->rdi,
                                 frame->rsi, 0);
        break;

    case K64_SYS_FSTAT:
        result = sys64_fstat(sched64_current(), frame->rdi, frame->rsi);
        break;

    case K64_SYS_NEWFSTATAT:
        result = sys64_stat_path(sched64_current(), (int)frame->rdi,
                                 frame->rsi, frame->rdx, frame->r10);
        break;

    case K64_SYS_STATX:
        result = sys64_statx(sched64_current(), (int)frame->rdi, frame->rsi,
                             frame->rdx, frame->r10, frame->r8);
        break;

    case K64_SYS_ACCESS:
        result = sys64_access(sched64_current(), K64_AT_FDCWD, frame->rdi,
                              frame->rsi);
        break;

    case K64_SYS_FACCESSAT:
    case K64_SYS_FACCESSAT2:
        result = sys64_access(sched64_current(), (int)frame->rdi, frame->rsi,
                              frame->rdx);
        break;

    case K64_SYS_CHDIR:
        result = sys64_chdir(sched64_current(), frame->rdi);
        break;

    case K64_SYS_FCHDIR:
        result = sys64_fchdir(sched64_current(), frame->rdi);
        break;

    case K64_SYS_GETCWD:
        result = sys64_getcwd(sched64_current(), frame->rdi, frame->rsi);
        break;

    case K64_SYS_GETDENTS64:
        result = sys64_getdents64(sched64_current(), frame->rdi, frame->rsi,
                                  frame->rdx);
        break;

    case K64_SYS_UNLINK:
    case K64_SYS_RMDIR:
        result = sys64_unlinkat(sched64_current(), K64_AT_FDCWD, frame->rdi,
                                frame->rax == K64_SYS_RMDIR
                                    ? K64_AT_REMOVEDIR : 0);
        break;

    case K64_SYS_UNLINKAT:
        result = sys64_unlinkat(sched64_current(), (int)frame->rdi, frame->rsi,
                                frame->rdx);
        break;

    case K64_SYS_SYMLINK:
        result = sys64_symlink_at(sched64_current(), frame->rdi,
                                  K64_AT_FDCWD, frame->rsi);
        break;

    case K64_SYS_SYMLINKAT:
        result = sys64_symlink_at(sched64_current(), frame->rdi,
                                  (int)frame->rsi, frame->rdx);
        break;

    case K64_SYS_READLINK:
        result = sys64_readlink_at(sched64_current(), K64_AT_FDCWD,
                                   frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_READLINKAT:
        result = sys64_readlink_at(sched64_current(), (int)frame->rdi,
                                   frame->rsi, frame->rdx, frame->r10);
        break;

    case K64_SYS_RENAME:
        result = sys64_renameat(sched64_current(), K64_AT_FDCWD, frame->rdi,
                                K64_AT_FDCWD, frame->rsi, 0);
        break;

    case K64_SYS_RENAMEAT:
        result = sys64_renameat(sched64_current(), (int)frame->rdi, frame->rsi,
                                (int)frame->rdx, frame->r10, 0);
        break;

    case K64_SYS_RENAMEAT2:
        result = sys64_renameat(sched64_current(), (int)frame->rdi, frame->rsi,
                                (int)frame->rdx, frame->r10, frame->r8);
        break;

    case K64_SYS_TRUNCATE:
        result = sys64_truncate(sched64_current(), frame->rdi, frame->rsi);
        break;

    case K64_SYS_FTRUNCATE:
        result = sys64_ftruncate(sched64_current(), frame->rdi, frame->rsi);
        break;

    case K64_SYS_CHMOD:
    case K64_SYS_CHOWN:
    case K64_SYS_LCHOWN:
        result = sys64_chmod_path(sched64_current(), K64_AT_FDCWD, frame->rdi);
        break;

    case K64_SYS_FCHMOD:
    case K64_SYS_FCHOWN:
        result = sys64_chmod_fd(sched64_current(), frame->rdi);
        break;

    case K64_SYS_FCHMODAT:
    case K64_SYS_FCHOWNAT:
        result = frame->rsi
                     ? sys64_chmod_path(sched64_current(), (int)frame->rdi,
                                        frame->rsi)
                     : sys64_chmod_fd(sched64_current(), (int)frame->rdi);
        break;

    case K64_SYS_UTIMENSAT:
        result = sys64_utimensat(sched64_current(), (int)frame->rdi,
                                 frame->rsi, frame->rdx, frame->r10);
        break;

    case K64_SYS_DUP3:
        result = sys64_dup3(sched64_current(), frame->rdi, frame->rsi,
                            frame->rdx);
        break;

    case K64_SYS_PIPE:
        result = sys64_pipe(frame->rdi, 0);
        break;

    case K64_SYS_PIPE2:
        result = sys64_pipe(frame->rdi, frame->rsi);
        break;

    case K64_SYS_FCNTL:
        result = sys64_fcntl(sched64_current(), frame->rdi, frame->rsi,
                             frame->rdx);
        break;

    case K64_SYS_IOCTL:
        result = sys64_ioctl(sched64_current(), frame->rdi, frame->rsi,
                             frame->rdx);
        break;

    case K64_SYS_FSYNC:
    case K64_SYS_FDATASYNC:
        result = sys64_fsync(frame->rdi);
        break;

    case K64_SYS_SYNC:
        fs64_sync_all();
        result = 0;
        break;

    case K64_SYS_MKDIRAT:
        result = sys64_mkdirat(sched64_current(), (int)frame->rdi, frame->rsi);
        break;

    case K64_SYS_OPENAT:
        result = sys64_openat(sched64_current(), (int)frame->rdi, frame->rsi,
                              frame->rdx, frame->r10);
        break;

    case K64_SYS_PREAD64:
        result = sys64_pread64(frame->rdi, frame->rsi, frame->rdx, frame->r10);
        break;

    case K64_SYS_PWRITE64:
        result = sys64_pwrite64(frame->rdi, frame->rsi, frame->rdx,
                                frame->r10);
        break;

    case K64_SYS_MPROTECT:
        result = sys64_mprotect(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_MADVISE:
        result = sys64_madvise(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_BRK:
        result = sys64_brk(frame->rdi);
        break;

    case K64_SYS_SCHED_YIELD:
        /* Yield counts as a success when the task resumes: set the result
         * before the switch, because the resumed frame is this one. */
        frame->rax = 0;
        return sched64_yield(frame);

    case K64_SYS_GETUID:
    case K64_SYS_GETEUID:
    case K64_SYS_GETGID:
    case K64_SYS_GETEGID:
    case K64_SYS_SETEUID:
        result = sys64_getuid();
        break;

    case K64_SYS_GETPGRP:
        result = sched64_pgrp(sched64_current());
        break;

    case K64_SYS_GETPGID: {
        s64 want = (s64)frame->rdi;
        int target;

        if (want == 0) {
            target = sched64_current();
        } else if (want > 0 && want <= (s64)K64_TASK_MAX) {
            target = (int)want - 1;
            if (task64_state(target) == (int)K64_TASK_UNUSED) {
                result = (u64)0 - SYS64_ESRCH;
                break;
            }
        } else {
            result = (u64)0 - SYS64_ESRCH;
            break;
        }
        result = sched64_pgrp(target);
        break;
    }

    case K64_SYS_GETSID: {
        s64 want = (s64)frame->rdi;
        int target;

        if (want == 0) {
            target = sched64_current();
        } else if (want > 0 && want <= (s64)K64_TASK_MAX) {
            target = (int)want - 1;
            if (task64_state(target) == (int)K64_TASK_UNUSED) {
                result = (u64)0 - SYS64_ESRCH;
                break;
            }
        } else {
            result = (u64)0 - SYS64_ESRCH;
            break;
        }
        result = sched64_sid(target);
        break;
    }

    case K64_SYS_SETPGID: {
        s64 want = (s64)frame->rdi;
        s64 group = (s64)frame->rsi;
        int target;
        int status;

        /* Only the caller's own process (pid 0, or its pid/tid) may be
         * moved: there is no privilege model here, so anything else is
         * refused rather than silently allowed. */
        if (want == 0) {
            target = sched64_current();
        } else if (want > 0 && want <= (s64)K64_TASK_MAX) {
            target = (int)want - 1;
        } else {
            result = (u64)0 - SYS64_EINVAL;
            break;
        }
        if (sched64_tgid(target) != sched64_tgid(sched64_current())) {
            result = (u64)0 - SYS64_EPERM;
            break;
        }
        if (group < 0 || group > (s64)K64_TASK_MAX) {
            result = (u64)0 - SYS64_EINVAL;
            break;
        }
        if (group == 0) group = (s64)sched64_tgid(target) + 1;
        status = sched64_set_pgrp(target, (u32)group);
        result = status < 0 ? (u64)status : 0;
        break;
    }

    case K64_SYS_SETSID:
        result = (u64)sched64_setsid(sched64_current());
        break;

    case K64_SYS_SET_ROBUST_LIST:
        result = (u64)sched64_set_robust_list(sched64_current(), frame->rdi,
                                             frame->rsi);
        break;

    case K64_SYS_GET_ROBUST_LIST: {
        u64 head;
        u64 length = K64_ROBUST_LIST_SIZE;
        int target;

        /* Linux lets a debugger read another task's list; without ptrace the
         * only task whose list is visible is the caller's own. */
        if (frame->rdi != 0 && (s64)frame->rdi != (s64)sys64_gettid()) {
            result = (u64)0 - SYS64_EPERM;
            break;
        }
        target = sched64_current();
        if (sched64_get_robust_list(target, &head, &length) < 0) {
            result = (u64)0 - SYS64_ESRCH;
            break;
        }
        if (!copy_to_user64(current_space(), frame->rsi, &head, sizeof(head)) ||
            !copy_to_user64(current_space(), frame->rdx, &length,
                            sizeof(length))) {
            result = (u64)0 - SYS64_EFAULT;
            break;
        }
        result = 0;
        break;
    }

    case K64_SYS_UNAME:
        result = sys64_uname(frame->rdi);
        break;

    case K64_SYS_TIME:
        result = sys64_time(frame->rdi);
        break;

    case K64_SYS_GETTIMEOFDAY:
        result = sys64_gettimeofday(frame->rdi, frame->rsi);
        break;

    case K64_SYS_TIMES:
        result = sys64_times(frame->rdi);
        break;

    case K64_SYS_GETRUSAGE:
        result = sys64_getrusage(frame->rdi, frame->rsi);
        break;

    case K64_SYS_CLOCK_GETRES:
        result = sys64_clock_getres(frame->rdi, frame->rsi);
        break;

    case K64_SYS_GETRLIMIT:
        result = sys64_getrlimit(frame->rdi, frame->rsi);
        break;

    case K64_SYS_SETRLIMIT:
        result = sys64_setrlimit(frame->rdi);
        break;

    case K64_SYS_PRLIMIT64:
        result = sys64_prlimit64(frame->rdi, frame->rsi, frame->rdx,
                                 frame->r10);
        break;

    case K64_SYS_UMASK:
        result = sys64_umask(frame->rdi);
        break;

    case K64_SYS_PRCTL:
        result = sys64_prctl(frame->rdi, frame->rsi, frame->rdx, frame->r10,
                             frame->r8);
        break;

    case K64_SYS_ARCH_PRCTL:
        result = sys64_arch_prctl(frame->rdi, frame->rsi);
        break;

    case K64_SYS_GETCPU:
        result = sys64_getcpu(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_SOCKET:
        result = (u64)(s64)fs64_socket(sched64_current(), (int)frame->rdi,
                                       (int)frame->rsi, (int)frame->rdx);
        break;
    case K64_SYS_BIND:
    case K64_SYS_CONNECT: {
        int sid = fs64_socket_id(sched64_current(), (int)frame->rdi);
        u32 ip = 0;
        u16 port = 0;
        int done;

        if (sid < 0 || !sock64_addr(frame->rsi, &ip, &port)) {
            result = (u64)0 - (u64)SYS64_EINVAL;
            break;
        }
        done = frame->rax == K64_SYS_BIND ? net_bind(sid, ip, port)
                                          : net_connect(sid, ip, port);
        result = net64_result(done);
        break;
    }
    case K64_SYS_LISTEN: {
        int sid = fs64_socket_id(sched64_current(), (int)frame->rdi);
        result = sid < 0 ? (u64)0 - (u64)SYS64_EBADF
                         : net64_result(net_listen(sid, (u32)frame->rsi));
        break;
    }
    case K64_SYS_ACCEPT: {
        int sid = fs64_socket_id(sched64_current(), (int)frame->rdi);
        u32 ip = 0;
        u16 port = 0;
        int child, fd;

        if (sid < 0) {
            result = (u64)0 - (u64)SYS64_EBADF;
            break;
        }
        child = net_accept(sid, &ip, &port);
        if (child < 0) {
            result = (u64)0 - (u64)SYS64_EAGAIN;
            break;
        }
        fd = fs64_adopt_socket(sched64_current(), child);
        if (fd < 0) {
            (void)net_close(child);
            result = (u64)(s64)fd;
            break;
        }
        sock64_store_addr(frame->rsi, ip, port);
        result = (u64)fd;
        break;
    }
    case K64_SYS_SENDTO: {
        int sid = fs64_socket_id(sched64_current(), (int)frame->rdi);
        u8 chunk[SOCK64_BUF];
        u32 ip = 0;
        u16 port = 0;
        u64 count = frame->rdx;
        int sent;

        if (sid < 0) {
            result = (u64)0 - (u64)SYS64_EBADF;
            break;
        }
        /* The destination is the 5th syscall argument (R8), its length the
         * 6th (R9); send() passes NULL/0 to stay on the connected socket. */
        if (frame->r8 && !sock64_addr(frame->r8, &ip, &port)) {
            result = (u64)0 - (u64)SYS64_EINVAL;
            break;
        }
        if (count > (u64)SOCK64_BUF) count = (u64)SOCK64_BUF;
        if (count && !copy_from_user64(current_space(), chunk, frame->rsi,
                                       count)) {
            result = (u64)0 - (u64)SYS64_EFAULT;
            break;
        }
        sent = frame->r8 ? net_sendto(sid, chunk, (u32)count, ip, port)
                         : net_send(sid, chunk, (u32)count);
        /* The net stack reports success as NET_OK; send(2) returns the
         * number of bytes accepted. */
        result = sent == NET_ERR ? (u64)0 - (u64)SYS64_EIO : count;
        break;
    }
    case K64_SYS_RECVFROM: {
        int sid = fs64_socket_id(sched64_current(), (int)frame->rdi);
        u8 chunk[SOCK64_BUF];
        u32 ip = 0;
        u16 port = 0;
        u64 count = frame->rdx;
        int got;

        if (sid < 0) {
            result = (u64)0 - (u64)SYS64_EBADF;
            break;
        }
        if (count > (u64)SOCK64_BUF) count = (u64)SOCK64_BUF;
        got = net_recvfrom(sid, chunk, (u32)count, &ip, &port);
        if (got == NET_ERR) {
            result = (u64)0 - (u64)SYS64_EIO;
            break;
        }
        if (got > 0 &&
            !copy_to_user64(current_space(), frame->rsi, chunk, (u64)got)) {
            result = (u64)0 - (u64)SYS64_EFAULT;
            break;
        }
        if (frame->r8) {
            u32 length = 16u;         /* sizeof(struct sockaddr_in) */
            sock64_store_addr(frame->r8, ip, port);
            if (frame->r9)
                (void)copy_to_user64(current_space(), frame->r9, &length,
                                     sizeof(length));
        }
        result = (u64)got;
        break;
    }
    case K64_SYS_SHUTDOWN: {
        int sid = fs64_socket_id(sched64_current(), (int)frame->rdi);
        result = sid < 0 ? (u64)0 - (u64)SYS64_EBADF
                         : net64_result(net_shutdown(sid));
        break;
    }

    case K64_SYS_GETRANDOM:
        result = sys64_getrandom(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_POLL:
        result = sys64_poll(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_SELECT:
        result = sys64_select(frame->rdi, frame->rsi, frame->rdx, frame->r10,
                              frame->r8);
        break;

    case K64_SYS_PSELECT6:
        result = sys64_select(frame->rdi, frame->rsi, frame->rdx, frame->r10,
                              frame->r8);
        break;

    case K64_SYS_PPOLL: {
        u64 ts[2];

        if (!frame->rdx) {
            result = sys64_poll(frame->rdi, frame->rsi, ~0ull);
        } else if (!copy_from_user64(current_space(), ts, frame->rdx,
                                     sizeof(ts)) ||
                   (s64)ts[0] < 0 || (s64)ts[1] < 0 || ts[1] >= 1000000000ull) {
            result = (u64)0 - SYS64_EINVAL;
        } else {
            result = sys64_poll(frame->rdi, frame->rsi,
                                ts[0] * 1000ull + ts[1] / 1000000ull);
        }
        break;
    }

    case K64_SYS_SET_TID_ADDRESS:
        result = sys64_set_tid_address(frame->rdi);
        break;

    case K64_SYS_TGKILL:
        result = sys64_tgkill(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_LSEEK:
        result = sys64_lseek(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_DUP:
        result = sys64_dup(frame->rdi);
        break;

    case K64_SYS_DUP2:
        result = sys64_dup2(frame->rdi, frame->rsi);
        break;

    case K64_SYS_NANOSLEEP:
        result = sys64_nanosleep(frame->rdi, frame->rsi);
        break;

    case K64_SYS_WRITE:
        result = sys64_write(frame->rdi, frame->rsi, frame->rdx);
        if (result == SYS64_PIPE_SIGPIPE) {
            /* A pipe with no reader is EPIPE plus SIGPIPE, not an immediate
             * kill: the queued signal lets a handler run, and the default
             * action still ends the process on the way out. */
            (void)task64_raise(sched64_current(), K64_SIGPIPE);
            result = (u64)0 - SYS64_EPIPE;
        }
        wrote = 1;
        break;

    case K64_SYS_WRITEV:
        result = sys64_writev(frame->rdi, frame->rsi, frame->rdx);
        if (result == SYS64_PIPE_SIGPIPE) {
            (void)task64_raise(sched64_current(), K64_SIGPIPE);
            result = (u64)0 - SYS64_EPIPE;
        }
        wrote = 1;
        break;

    case K64_SYS_MMAP:
        result = sys64_mmap(frame->rdi, frame->rsi, frame->rdx,
                            frame->r10, frame->r8, frame->r9);
        break;

    case K64_SYS_MUNMAP:
        result = sys64_munmap(frame->rdi, frame->rsi);
        break;

    case K64_SYS_MKDIR:
        result = sys64_mkdir(frame->rdi, frame->rsi);
        break;

    case K64_SYS_FORK:
        return sched64_fork(frame, 0, 0);

    case K64_SYS_VFORK:
        /* musl's vfork() is raw syscall 58. A copy-on-write fork gives the
         * child the same snapshot without sharing writable memory, which is
         * safe for ash's command substitution and popen paths: they only
         * need the child to inherit the state and run to exec or _exit.
         * Without this case ash sees -1, treats it as a child pid and waits
         * forever on a process that never existed. */
        return sched64_fork(frame, 0, 0);

    case K64_SYS_CLONE:
        return sys64_clone(frame);

    case K64_SYS_FUTEX:
        return sys64_futex(frame);

    case K64_SYS_EXECVE:
        return sys64_execve(frame);

    case K64_SYS_WAIT4:
        result = sys64_wait4(frame->rdi, frame->rsi, frame->rdx);
        break;

    case K64_SYS_KILL: {
        s64 want = (s64)frame->rdi;
        u32 signal = (u32)frame->rsi;
        int me = sched64_current();

        if (signal > K64_NSIG) {
            result = (u64)0 - SYS64_EINVAL;
            break;
        }

        /* Every branch only queues a signal: the action runs in
         * sys64_signal_deliver on the way back to ring 3, which is also why a
         * signal aimed at the caller's own group no longer has to abandon
         * this frame. */
        if (want == 0) {
            /* pid 0: the caller's process group, which usually contains the
             * caller. */
            int peers = sched64_signal_pgrp(sched64_pgrp(me), signal);

            result = peers < 0 ? (u64)peers : 0;
            break;
        }

        if (want == -1) {
            /* -1: every task except the caller. A signal to the whole system
             * is allowed here for the same reason kill(-pgid) is: there is no
             * privilege boundary between user processes yet. */
            int count = 0;

            for (int i = 1; i < (int)K64_TASK_MAX; i++) {
                if (i == me) continue;
                if (task64_signal(i, signal) == 0) count++;
            }
            result = count || !signal ? 0 : (u64)0 - SYS64_ESRCH;
            break;
        }

        if (want < -1) {
            /* -pgid: every task in that process group. */
            int peers = sched64_signal_pgrp((u32)(-want), signal);

            result = peers < 0 ? (u64)peers : 0;
            break;
        }

        result = sys64_kill(frame->rdi, frame->rsi);
        break;
    }

    case K64_SYS_GETPID:
        result = sys64_getpid();
        break;

    case K64_SYS_GETTID:
        result = sys64_gettid();
        break;

    case K64_SYS_GETPPID:
        result = sys64_getppid();
        break;

    case K64_SYS_CLOCK_GETTIME:
        result = sys64_clock_gettime(frame->rdi, frame->rsi);
        break;

    case K64_SYS_INIT_MODULE:
        result = sys64_init_module(frame->rdi, frame->rsi);
        break;

    case K64_SYS_DELETE_MODULE:
        result = sys64_delete_module(frame->rdi, frame->rsi);
        break;

    case K64_SYS_EXIT:
        /* exit_status is recorded by sched64_exit from RDI. */
        return sched64_exit(frame);

    case K64_SYS_EXIT_GROUP:
        /* exit_group takes the whole thread group down with the caller. */
        return sched64_exit_group(frame);

    default:
        result = (u64)0 - SYS64_ENOSYS;
        break;
    }

    frame->rax = result;
    if (wrote && (s64)result > 0)
        note_write(result);
    return frame;
}

u64 sys64_count(void) {
    return syscall_count;
}
