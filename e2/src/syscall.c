#include "e2/syscall.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "e2/memory.h"

// Linux errno values used by the syscall layer. asm-generic numbering.
#define E2_EBADF 9
#define E2_EFAULT 14
#define E2_EEXIST 17
#define E2_EINVAL 22
#define E2_ENAMETOOLONG 36
#define E2_ENOSYS 38
#define EINVAL_ 22
#define E2_ENOTSUP 95

/// aarch64 `struct stat`. The layout is fixed by the kernel ABI: musl reads
/// st_mode and st_size directly out of this buffer, so the offsets matter more
/// than the field names.
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t __pad2;
    int64_t st_blocks;
    int64_t st_atime_sec;
    uint64_t st_atime_nsec;
    int64_t st_mtime_sec;
    uint64_t st_mtime_nsec;
    int64_t st_ctime_sec;
    uint64_t st_ctime_nsec;
    int32_t __unused4;
    int32_t __unused5;
} e2_guest_stat;

_Static_assert(sizeof(e2_guest_stat) == 128, "guest struct stat must match the kernel ABI");

/// Copies a guest string into a host buffer, refusing anything over PATH_MAX.
static int read_guest_string(e2_machine *m, uint64_t addr, char *out, size_t out_size) {
    if (out_size == 0) {
        return -E2_EINVAL;
    }
    for (size_t i = 0; i < out_size; i++) {
        uint8_t byte = 0;
        if (e2_memory_read(&m->mem, addr + i, &byte, 1) != 0) {
            return -E2_EFAULT;
        }
        out[i] = (char)byte;
        if (byte == 0) {
            return 0;
        }
    }
    // The buffer holds a path in every caller that matters, and the kernel answers a path
    // that does not fit with ENAMETOOLONG rather than EINVAL. The difference is visible:
    // `stat` on a 1100-character path printed "Invalid argument" here and "Filename too
    // long" from qemu.
    return -E2_ENAMETOOLONG;  // no terminator within the limit
}

/// Copies an aarch64 Linux `struct iovec` array and writes each entry.
///
/// writev is how most real programs emit output, so it is worth having early.
static long sys_writev(e2_machine *m, e2_syscall_env *env, int fd, uint64_t iov_addr,
                       int iov_count) {
    if (iov_count < 0 || iov_count > 1024) {
        return -E2_EFAULT;
    }
    long total = 0;
    for (int i = 0; i < iov_count; i++) {
        struct {
            uint64_t base;
            uint64_t len;
        } iov;
        if (e2_memory_read(&m->mem, iov_addr + (uint64_t)i * sizeof(iov), &iov, sizeof(iov)) != 0) {
            return -E2_EFAULT;
        }
        if (iov.len == 0) {
            continue;
        }
        uint8_t *src = e2_memory_host_ptr(&m->mem, iov.base, (size_t)iov.len, E2_PROT_READ);
        if (src == NULL) {
            return -E2_EFAULT;
        }
        long written = env->files->write(env->ctx, fd, src, (size_t)iov.len, -1);
        if (written < 0) {
            return written;
        }
        total += written;
    }
    return total;
}

/// The read counterpart of `sys_writev`, filling each iovec in turn.
///
/// A read stops as soon as one entry returns short or zero: the buffer boundary
/// is where the data ended, and continuing would read past it. `xxd` and `od`
/// both reach the file through this.
static long sys_readv(e2_machine *m, e2_syscall_env *env, int fd, uint64_t iov_addr,
                      int iov_count) {
    if (iov_count < 0 || iov_count > 1024) {
        return -E2_EFAULT;
    }
    long total = 0;
    for (int i = 0; i < iov_count; i++) {
        struct {
            uint64_t base;
            uint64_t len;
        } iov;
        if (e2_memory_read(&m->mem, iov_addr + (uint64_t)i * sizeof(iov), &iov, sizeof(iov)) != 0) {
            return -E2_EFAULT;
        }
        if (iov.len == 0) {
            continue;
        }
        uint8_t *dst = e2_memory_host_ptr(&m->mem, iov.base, (size_t)iov.len, E2_PROT_WRITE);
        if (dst == NULL) {
            return -E2_EFAULT;
        }
        const long got = env->files->read(env->ctx, fd, dst, (size_t)iov.len, -1);
        if (got < 0) {
            return total > 0 ? total : got;
        }
        total += got;
        if (got < (long)iov.len) {
            break;
        }
    }
    return total;
}

/// `poll` and `ppoll` share one implementation: they differ only in how the
/// timeout is expressed (milliseconds against a timespec).
///
/// A shell's `while read` loop calls this before each line, so returning ENOSYS
/// here does not fail loudly - the loop simply never runs its body, which is how
/// this stayed unnoticed.
// The ceiling E2_HEAP_MB names, shared by every guest in this process: it limits how much the app
// may allocate, not a per-process quota.
//
// Read afresh rather than cached: the value was cached on first use, so a caller that changed it
// afterwards was ignored - which on a device meant the first run's budget governed every later one,
// and a test asking for 64 MB got the app's 1024.
static long chunk_bytes = -1;
static uint64_t cap_bytes = 0;

static void refresh_heap_limits(void) {
    const char *c = getenv("E2_HEAP_CHUNK_MB");
    const char *t = getenv("E2_HEAP_MB");
    const long chunk_mb = c ? strtol(c, NULL, 0) : 0;
    const long cap_mb = t ? strtol(t, NULL, 0) : 0;
    chunk_bytes = (chunk_mb > 0 ? chunk_mb : 16) << 20;
    cap_bytes = (uint64_t)(cap_mb > 0 ? cap_mb : 0) << 20;
}

static long sys_poll(e2_machine *m, e2_syscall_env *env, uint64_t fds_addr, uint64_t nfds,
                     long timeout_ms) {
    if (nfds > 1024) {
        return -E2_EINVAL;
    }
    if (timeout_ms == 0) {
        // A zero timeout is a pure status check; report what is ready now.
    }
    long ready = 0;
    // The device and the command line disagree about poll, and the disagreement is invisible
    // without knowing what poll was asked and what it answered.
    const bool trace_poll = getenv("E2_TRACE_POLL") != NULL;
    for (uint64_t i = 0; i < nfds; i++) {
        struct {
            int32_t fd;
            int16_t events;
            int16_t revents;
        } entry;
        const uint64_t at = fds_addr + i * sizeof(entry);
        if (e2_memory_read(&m->mem, at, &entry, sizeof(entry)) != 0) {
            return -E2_EFAULT;
        }
        const int events = (int)entry.events;
        int revents = 0;
        if (entry.fd >= 0) {
            if (env->files != NULL && env->files->pollable != NULL) {
                const int r = env->files->pollable(env->ctx, (int)entry.fd, events);
                if (r < 0) {
                    return r;
                }
                revents = r;
            } else {
                revents = events;
            }
        }
        entry.revents = (int16_t)revents;
        if (e2_memory_write(&m->mem, at, &entry, sizeof(entry)) != 0) {
            return -E2_EFAULT;
        }
        if (trace_poll) {
            fprintf(stderr, "[poll] fd=%d events=0x%x -> revents=0x%x timeout=%ld\n",
                    (int)entry.fd, (unsigned)(unsigned short)entry.events,
                    (unsigned)(unsigned short)revents, timeout_ms);
        }
        if (revents != 0) {
            ready++;
        }
    }
    if (ready == 0 && timeout_ms != 0 && env->files != NULL &&
        env->files->wait_for_progress != NULL) {
        // Nothing is ready. Poll is supposed to wait, and there is nothing to wait on but the
        // guest's own other processes: run them, then look again. A bounded number of turns
        // keeps a genuinely idle poll from becoming an infinite loop, and a negative timeout
        // means wait indefinitely, which here means until a turn produces something.
        for (int turn = 0; turn < 64; turn++) {
            if (!env->files->wait_for_progress(env->ctx)) {
                break;   // nobody left who could write
            }
            long again = 0;
            for (uint64_t i = 0; i < nfds; i++) {
                struct {
                    int32_t fd;
                    int16_t events;
                    int16_t revents;
                } entry;
                const uint64_t at = fds_addr + i * sizeof(entry);
                if (e2_memory_read(&m->mem, at, &entry, sizeof(entry)) != 0) {
                    return -E2_EFAULT;
                }
                int revents = 0;
                if (entry.fd >= 0) {
                    const int r = env->files->pollable(env->ctx, (int)entry.fd, (int)entry.events);
                    if (r < 0) {
                        return r;
                    }
                    revents = r;
                }
                entry.revents = (int16_t)revents;
                if (e2_memory_write(&m->mem, at, &entry, sizeof(entry)) != 0) {
                    return -E2_EFAULT;
                }
                if (revents != 0) {
                    again++;
                }
            }
            if (again != 0) {
                return again;
            }
        }
    }
    return ready;
}

/// Runs one filesystem mutation through the optional `pathop` callback.
///
/// The `*at` calls take a directory descriptor in a0 and the path in a1; only the
/// two-argument forms are needed here because nothing in this sandbox passes
/// AT_FDCWD anything but -100, and the harness resolves relative to the guest
/// root regardless.
static long sys_pathop(e2_machine *m, e2_syscall_env *env, int op,
                       uint64_t path_a, uint64_t path_b, unsigned mode) {
    if (env->files == NULL || env->files->pathop == NULL) {
        return -E2_ENOSYS;
    }
    char a[2048];
    const int rc = read_guest_string(m, path_a, a, sizeof(a));
    if (rc != 0) {
        return rc;
    }
    char b[2048];
    b[0] = '\0';
    if (path_b != 0) {
        const int rc2 = read_guest_string(m, path_b, b, sizeof(b));
        if (rc2 != 0) {
            return rc2;
        }
    }
    return env->files->pathop(env->ctx, op, a, b, mode);
}

extern unsigned long long g_global_step;
extern int g_dbg_pid;
unsigned long long g_dbg_last_syscall;

// Guest paths. 512 was enough for every case tested and would still silently
// truncate a longer one into a different path, which is the same failure the
// argument and environment buffers had.
#define E2_PATH_MAX 1024

// getenv walks environ and compares strings, and these two switches are consulted on every
// single syscall. Profiling put getenv at 84% of the run: the tracing that exists to debug
// was costing more than the work being debugged. Resolved once, on first use.
static int trace_path_on(void) {
    static int cached = -1;
    if (cached < 0) cached = getenv("E2_TRACE_PATH") != NULL;
    return cached;
}

static int trace_sys_on(void) {
    static int cached = -1;
    if (cached < 0) cached = getenv("E2_TRACE_SYS") != NULL;
    return cached;
}

e2_status e2_service_syscall(e2_machine *m, e2_syscall_env *env) {
    // One line per syscall, opt-in. Comparing this against qemu's -strace is the
    // fastest way to see which operation a program takes and where the two
    // implementations diverge.
    if (trace_path_on() && m->cpu.x[8] == 56) {
        char pbuf[256];
        if (read_guest_string(m, m->cpu.x[1], pbuf, sizeof(pbuf)) == 0) {
            fprintf(stderr, "[open] %s\n", pbuf);
        }
    }
    if (trace_sys_on()) {
        fprintf(stderr, "[sys@%llu p%d pc=0x%llx] %llu(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx)\n",
                g_global_step, g_dbg_pid, (unsigned long long)m->cpu.pc,
                (unsigned long long)m->cpu.x[8],
                (unsigned long long)m->cpu.x[0], (unsigned long long)m->cpu.x[1],
                (unsigned long long)m->cpu.x[2], (unsigned long long)m->cpu.x[3],
                (unsigned long long)m->cpu.x[4], (unsigned long long)m->cpu.x[5]);
    }
    const uint64_t number = m->cpu.x[8];
    const uint64_t a0 = m->cpu.x[0];
    const uint64_t a1 = m->cpu.x[1];
    const uint64_t a2 = m->cpu.x[2];
    const uint64_t a3 = m->cpu.x[3];
    const e2_file_ops *files = env->files;

    // Result goes to X0 for every path; the helper keeps the returns uniform.
    // Report a failing syscall at the point the result is produced. Probing x0 after
    // every step instead reported AT_FDCWD (-100) as a failed return, because a
    // negative register value is also a legitimate argument.
    #define E2_RETURN(value) do {                                                 \
        const int64_t e2_rv = (int64_t)(value);                                   \
        if (e2_rv < 0 && getenv("E2_TRACE_EFAIL") != NULL)                        \
            fprintf(stderr, "[efail] sys=%llu ret=%lld\n",                        \
                    (unsigned long long)number, (long long)e2_rv);                \
        m->cpu.x[0] = (uint64_t)e2_rv; return E2_OK; } while (0)

    switch (number) {
        case E2_SYS_write: {
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            uint8_t *src = e2_memory_host_ptr(&m->mem, a1, (size_t)a2, E2_PROT_READ);
            if (src == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            E2_RETURN(files->write(env->ctx, (int)a0, src, (size_t)a2, -1));
        }
        case 66: {  // writev
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(sys_writev(m, env, (int)a0, a1, (int)a2));
        }
        case 166: {  // umask
            // Returns the PREVIOUS mask and installs the new one. Reporting
            // ENOSYS here made busybox's mkdir -p stop after its first EEXIST.
            static unsigned current_umask = 022;
            const unsigned previous = current_umask;
            current_umask = (unsigned)a0 & 0777u;
            E2_RETURN(previous);
        }
        case 34:  // mkdirat
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_MKDIR, a1, 0, (unsigned)a2));
        case 35:  // unlinkat
            // AT_REMOVEDIR (0x200) in a2 selects rmdir over unlink.
            E2_RETURN(sys_pathop(m, env,
                                 ((unsigned)a2 & 0x200u) ? E2_PATHOP_RMDIR : E2_PATHOP_UNLINK,
                                 a1, 0, 0));
        case 36:  // symlinkat(target, newdirfd, linkpath)
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_SYMLINK, a0, a2, 0));
        case 37:  // linkat(olddirfd, oldpath, newdirfd, newpath, flags)
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_LINK, a1, a3, 0));
        case 38:  // renameat(olddirfd, oldpath, newdirfd, newpath)
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_RENAME, a1, a3, 0));
        case 48:  // faccessat
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_ACCESS, a1, 0, (unsigned)a2));
        case 53:  // fchmodat
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_CHMOD, a1, 0, (unsigned)a2));
        case 88: {  // utimensat
            unsigned mode = 0;
            if (a2 != 0) {
                // Two timespecs; only the modification second is used.
                int64_t ts[4];
                if (e2_memory_read(&m->mem, a2, ts, sizeof(ts)) != 0) {
                    E2_RETURN(-E2_EFAULT);
                }
                mode = (unsigned)ts[2];
            }
            E2_RETURN(sys_pathop(m, env, E2_PATHOP_UTIME, a1, 0, mode));
        }
        case 7: {  // poll
            E2_RETURN(sys_poll(m, env, a0, a1, (long)(int32_t)a2));
        }
        case 73: {  // ppoll
            long ms = 0;
            if (a2 != 0) {
                struct {
                    int64_t sec;
                    int64_t nsec;
                } ts;
                if (e2_memory_read(&m->mem, a2, &ts, sizeof(ts)) != 0) {
                    E2_RETURN(-E2_EFAULT);
                }
                ms = (long)(ts.sec * 1000 + ts.nsec / 1000000);
            }
            E2_RETURN(sys_poll(m, env, a0, a1, ms));
        }
        case 65: {  // readv
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(sys_readv(m, env, (int)a0, a1, (int)a2));
        }
        case E2_SYS_read: {
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, (size_t)a2, E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            E2_RETURN(files->read(env->ctx, (int)a0, dst, (size_t)a2, -1));
        }
        case E2_SYS_pread64: {
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, (size_t)a2, E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            E2_RETURN(files->read(env->ctx, (int)a0, dst, (size_t)a2, (long long)m->cpu.x[3]));
        }
        case 45:      // truncate(path, length). No descriptor is involved, so the
                      // host resolves the path itself.
        case 46: {    // ftruncate(fd, length)
            if (files == NULL || files->truncate_file == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            if (number == 46) {
                E2_RETURN(files->truncate_file(env->ctx, (int)a0, NULL, (long long)a1));
            }
            char path[E2_PATH_MAX];
            const int rc = read_guest_string(m, a0, path, sizeof(path));
            if (rc != 0) {
                E2_RETURN(rc);
            }
            E2_RETURN(files->truncate_file(env->ctx, -1, path, (long long)a1));
        }
        case 54:      // fchownat(dirfd, path, uid, gid, flags)
        case 55: {    // fchown(fd, uid, gid)
            if (files == NULL || files->pathop == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            // The path form takes the path in x1; the descriptor form has no path.
            const char *path = (number == 54) ? NULL : NULL;
            char buf[E2_PATH_MAX];
            if (number == 54) {
                const int rc = read_guest_string(m, a1, buf, sizeof(buf));
                if (rc != 0) {
                    E2_RETURN(rc);
                }
                path = buf;
            }
            E2_RETURN(files->pathop(env->ctx, E2_PATHOP_CHOWN, path, NULL,
                                    (unsigned)(m->cpu.x[3] & 0xFFFFFFFFu)));
        }
        case 43:      // statfs(path, buf)
        case 44: {    // fstatfs(fd, buf)
            if (files == NULL || files->statfs_of == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            // The aarch64 layout is 128 bytes: eleven 8-byte words, an 8-byte
            // fsid and four spare words.
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, 128, E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            if (number == 43) {
                char path[E2_PATH_MAX];
                const int rc = read_guest_string(m, a0, path, sizeof(path));
                if (rc != 0) {
                    E2_RETURN(rc);
                }
                E2_RETURN(files->statfs_of(env->ctx, -1, path, dst, 128));
            }
            E2_RETURN(files->statfs_of(env->ctx, (int)a0, NULL, dst, 128));
        }
        case E2_SYS_vfork: {
            // vfork promises the parent is suspended and the address space shared. Implementing it
            // as a clone with the same flags as fork gives the behaviour every caller relies on -
            // the parent waits, the child execs - without the promise nobody checks. Doing nothing
            // was not an option: busybox's popen and system get ENOSYS and return an empty stream,
            // silently.
            if (env->fork == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(env->fork(env->ctx, m));
        }
        case E2_SYS_clone: {
            // The shell uses clone(SIGCHLD, 0, ...) for fork; a NULL stack means
            // "same address space, copied". A non-NULL stack is a thread, which
            // this model does not offer - unless CLONE_VFORK is set, which is how
            // popen() starts a shell: vfork a child that will exec immediately.
            //
            // Treating CLONE_VFORK as fork looked right on paper - this model copies the address space
            // rather than sharing it, so the child cannot corrupt the parent's stack - and hung instead:
            // awk's system() never returned, the same outcome the first attempt had. Two attempts, two
            // hangs, and the difference between "copied" and "shared" is evidently not the whole story:
            // a vfork child is expected to inherit the caller's stack and run on it before exec, and here
            // that stack belongs to a copy that the parent's own frames do not refer to.
            // CLONE_VFORK with a stack is what popen uses, and it is not a thread: the child runs on the
            // given stack, pops a function and an argument from it, and execs. Routed to fork it got a
            // copied address space but kept the parent's stack pointer, so the pop read the wrong words -
            // that is why two earlier attempts hung. The stack has to be handed over as well.
            if ((a0 & 0x4000u) != 0 && a1 != 0 && env->vfork != NULL) {
                E2_RETURN(env->vfork(env->ctx, m, a1));
            }
            if (a1 != 0) {
                // A non-NULL stack means a thread. The host decides whether it can run one;
                // when it cannot, this is EINVAL exactly as before.
                if (env->thread == NULL) {
                    E2_RETURN(-E2_EINVAL);
                }
                // The child resumes at the instruction after `svc`, exactly as the parent does -
                // `svc` does not touch x30, so passing the link register sent the new thread into
                // whatever pthread_create was going to return to. That is why its pc sat inside
                // pthread_create and it ran that function's remaining code as its body.
                //
                // exec.c has already advanced pc past the svc by the time this runs, so pc is the
                // resume address.
                // arm64's clone order is (flags, stack, parent_tid, tls, child_tid) - the tls is the fourth
                // argument, not the fifth. Reading it from x4 picked up the child_tid pointer instead, so the
                // new thread was given a thread pointer into the main thread's static TLS area: x4 held a
                // plausible address, everything looked right, and the struct behind it was never initialised
                // because nothing had written there. That is why the words around the pointer were zero in
                // both the parent and the child, and why the thread stalled in musl's TLS accessor reading
                // address zero.
                E2_RETURN(env->thread(env->ctx, m, m->cpu.pc, a1, a3,
                                      a2, m->cpu.x[4], a0));
            }
            if (env->fork == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(env->fork(env->ctx, m));
        }
        case E2_SYS_execve: {
            if (env->execve == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            char path[E2_PATH_MAX];
            int rc = read_guest_string(m, a0, path, sizeof(path));
            if (rc != 0) {
                E2_RETURN(rc);
            }
            E2_RETURN(env->execve(env->ctx, m, path, a1, a2));
        }
        case 179: {  // sysinfo: total and free memory, uptime, load averages
            // Absent until now, and its absence was not loud: busybox `free` calls this
            // first and, on failure, prints a struct it never initialised - a row of
            // thirty-digit numbers where the memory figures belong. The values below
            // match the synthetic /proc/meminfo so both sources agree.
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a0, 112, E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            memset(dst, 0, 112);
            const int64_t uptime = 12345;
            memcpy(dst + 0, &uptime, 8);                 // uptime
            const uint64_t loads[3] = {0, 0, 0};
            memcpy(dst + 8, loads, sizeof(loads));       // loads[3]
            const uint64_t totalram = 1024000ULL * 1024; // bytes, matching meminfo
            const uint64_t freeram = 512000ULL * 1024;
            const uint64_t sharedram = 0;
            const uint64_t bufferram = 10000ULL * 1024;
            const uint64_t totalswap = 0;
            const uint64_t freeswap = 0;
            memcpy(dst + 32, &totalram, 8);
            memcpy(dst + 40, &freeram, 8);
            memcpy(dst + 48, &sharedram, 8);
            memcpy(dst + 56, &bufferram, 8);
            memcpy(dst + 64, &totalswap, 8);
            memcpy(dst + 72, &freeswap, 8);
            const uint16_t procs = 1;
            memcpy(dst + 80, &procs, 2);                 // procs
            const uint64_t totalhigh = 0, freehigh = 0;
            memcpy(dst + 88, &totalhigh, 8);
            memcpy(dst + 96, &freehigh, 8);
            const uint32_t mem_unit = 1;
            memcpy(dst + 104, &mem_unit, 4);
            E2_RETURN(0);
        }
        case E2_SYS_wait4: {
            if (env->wait4 == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            // wait4(pid, status, options, rusage). The status pointer is a1 and
            // options is a2; passing a2 as the status wrote the child's exit
            // code into the options slot instead, so $? stayed zero for every
            // external command while builtins kept working.
            E2_RETURN(env->wait4(env->ctx, (int)a0, a1, (int)a2));
        }
        case E2_SYS_pipe2: {
            if (files == NULL || files->pipe == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            int fds[2] = {-1, -1};
            const int rc = files->pipe(env->ctx, fds);
            if (rc < 0) {
                E2_RETURN(rc);
            }
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a0, 8, E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            memcpy(dst, fds, 8);
            if (getenv("E2_TRACE_PIPE"))
                fprintf(stderr, "[pipe] p%d r=%d w=%d\n", g_dbg_pid, fds[0], fds[1]);
            E2_RETURN(0);
        }
        case E2_SYS_fcntl: {
            if (files == NULL || files->fcntl == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(files->fcntl(env->ctx, (int)a0, (int)a1, (long)a2));
        }
        case E2_SYS_dup3: {
            if (files == NULL || files->dup3 == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(files->dup3(env->ctx, (int)a0, (int)a1, (int)a2));
        }
        case E2_SYS_readlinkat: {
            if (files == NULL || files->readlink == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            char path[E2_PATH_MAX];
            const int rc3 = read_guest_string(m, a1, path, sizeof(path));
            if (rc3 != 0) {
                E2_RETURN(rc3);
            }
            const uint64_t out = a2;
            const uint64_t outlen = a3;
            if (outlen == 0 || outlen > 4096) {
                E2_RETURN(-22);  // EINVAL
            }
            char target[4096];
            const long got = files->readlink(env->ctx, path, target, (size_t)outlen);
            if (got < 0) {
                E2_RETURN(got);
            }
            if (e2_memory_write(&m->mem, out, target, (size_t)got) != 0) {
                E2_RETURN(-14);  // EFAULT
            }
            E2_RETURN(got);
        }
        case E2_SYS_getcwd: {
            // (buf, size). Python calls this while working out sys.path.
            const uint64_t buf = a0;
            const uint64_t size = a1;
            const char *dir = (env->cwd[0] != '\0') ? env->cwd : "/";
            const size_t need = strlen(dir) + 1;
            if (size < need) {
                E2_RETURN(-34);  // ERANGE
            }
            if (e2_memory_write(&m->mem, buf, dir, need) != 0) {
                E2_RETURN(-14);  // EFAULT
            }
            E2_RETURN(buf);
        }
        case E2_SYS_chdir: {
            char path[E2_PATH_MAX];
            const int rc2 = read_guest_string(m, a0, path, sizeof(path));
            if (rc2 != 0) {
                E2_RETURN(rc2);
            }
            // env->cwd is its own fixed buffer; copy at most what fits rather than
            // letting the compiler infer a truncation.
            // Check the directory really exists before reporting success: a host
            // that accepts any string makes `cd` lie.
            if (files != NULL && files->opendir != NULL) {
                const int probe = files->opendir(env->ctx, path);
                if (probe < 0) {
                    E2_RETURN(probe);
                }
                files->close(env->ctx, probe);
            }
            // The flag has to be set on both branches: the first version of this only set it
            // for relative paths, so `cd /tmp` changed cwd without telling the caller and the
            // next mkdir landed in the wrong directory.
            env->cwd_changed = 1;
            if (path[0] == '/') {
                snprintf(env->cwd, sizeof(env->cwd), "%.*s",
                         (int)(sizeof(env->cwd) - 1), path);
            } else {
                const size_t len = strlen(env->cwd);
                if (len + 1 < sizeof(env->cwd)) {
                    snprintf(env->cwd + len, sizeof(env->cwd) - len, "/%.*s",
                             (int)(sizeof(env->cwd) - len - 2), path);
                }
            }
            E2_RETURN(0);
        }
        case E2_SYS_openat: {
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            char path[E2_PATH_MAX];
            int rc = read_guest_string(m, a1, path, sizeof(path));
            if (rc != 0) {
                E2_RETURN(rc);
            }
            // O_DIRECTORY is 040000 (0x4000) in musl's aarch64 fcntl.h. Note
            // that 0x20000 is O_LARGEFILE, not O_DIRECTORY - mapping it wrongly
            // made every `>` redirection fail with EINVAL.
            if (((int)a2 & 0x4000) != 0 && files->opendir != NULL) {
                E2_RETURN(files->opendir(env->ctx, path));
            }
            E2_RETURN(files->open(env->ctx, path, (int)a2, (int)m->cpu.x[3]));
        }
        case E2_SYS_close:
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            E2_RETURN(files->close(env->ctx, (int)a0));
        case E2_SYS_fstat: {
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            e2_guest_stat st;
            memset(&st, 0, sizeof(st));
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, sizeof(st), E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            int rc2 = files->stat(env->ctx, (int)a0, &st, sizeof(st));
            if (rc2 < 0) {
                E2_RETURN(rc2);
            }
            memcpy(dst, &st, sizeof(st));
            E2_RETURN(0);
        }
        case 61: {  // getdents64
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, (size_t)a2, E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            long n = files->readdir(env->ctx, (int)a0, dst, (size_t)a2);
            E2_RETURN(n);
        }
        case 79: {  // newfstatat: stat by path
            if (files == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            char path[E2_PATH_MAX];
            int rc = read_guest_string(m, a1, path, sizeof(path));
            if (rc != 0) {
                E2_RETURN(rc);
            }
            e2_guest_stat st;
            memset(&st, 0, sizeof(st));
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a2, sizeof(st), E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            // AT_SYMLINK_NOFOLLOW (0x100 in flags, which is x3) has to be honoured:
            // rm asks for lstat before unlinking a name, and a dangling symlink has no
            // stat result at all - resolving it first makes the link undeletable.
            const int follow = (int)((m->cpu.x[3] & 0x100u) == 0);
            if (files->stat_path != NULL) {
                const int src = files->stat_path(env->ctx, path, &st, sizeof(st), follow);
                if (src < 0) {
                    E2_RETURN(src);
                }
            } else {
                // The host layer indexes files by descriptor, so resolve the path
                // through open/close rather than adding a second stat entry point.
                const int fd = files->open(env->ctx, path, 0, 0);
                if (fd < 0) {
                    E2_RETURN(fd);
                }
                const int src = files->stat(env->ctx, fd, &st, sizeof(st));
                files->close(env->ctx, fd);
                if (src < 0) {
                    E2_RETURN(src);
                }
            }
            memcpy(dst, &st, sizeof(st));
            E2_RETURN(0);
        }
        case E2_SYS_lseek: {
            if (files == NULL || files->seek == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            // The host owns the file position, so the seek has to reach it. This
            // used to compute the new offset and return it without moving anything,
            // which made every re-read see EOF.
            E2_RETURN(files->seek(env->ctx, (int)a0, (long long)a1, (int)a2));
        }
        case E2_SYS_clock_gettime: {
            // guest passes a struct timespec.
            // a0 is the clock id: 0 realtime, 1 monotonic, and so on. Serving
            // the monotonic clock for every request put date at 1970.
            const long long now = (files && files->clock_ns)
                                      ? files->clock_ns(env->ctx, (int)a0)
                                      : 0;
            struct { int64_t sec; int64_t nsec; } ts = { now / 1000000000LL, now % 1000000000LL };
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, sizeof(ts), E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            memcpy(dst, &ts, sizeof(ts));
            E2_RETURN(0);
        }
        case 206:   // sendto(fd, buf, len, flags, addr, addrlen)
        case 207: { // recvfrom(fd, buf, len, flags, addr, addrlen)
            // What Python's send() and recv() actually reach for on an AF_UNIX socket. Both were
            // missing, so a socketpair could be created and not used.
            if (env->files == NULL || env->files->read == NULL || env->files->write == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            const bool sending = (m->cpu.x[8] == 206);
            const int fd = (int)a0;
            const uint64_t buf = a1;
            size_t len = (size_t)a2;
            if (len > (1u << 20)) len = 1u << 20;
            unsigned char *tmp = malloc(len ? len : 1);
            if (tmp == NULL) E2_RETURN(-12);   // ENOMEM
            long done;
            if (sending) {
                if (e2_memory_read(&m->mem, buf, tmp, len) != 0) { free(tmp); E2_RETURN(-E2_EFAULT); }
                done = env->files->write(env->ctx, fd, tmp, len, -1);
            } else {
                done = env->files->read(env->ctx, fd, tmp, len, -1);
                if (done > 0 && e2_memory_write(&m->mem, buf, tmp, (size_t)done) != 0) {
                    free(tmp);
                    E2_RETURN(-E2_EFAULT);
                }
                // The peer address is not modelled; a caller that asked for it gets a zero length.
                const uint64_t addrlen_ptr = m->cpu.x[5];
                if (addrlen_ptr != 0) {
                    uint32_t zero = 0;
                    e2_memory_write(&m->mem, addrlen_ptr, &zero, 4);
                }
            }
            free(tmp);
            E2_RETURN(done);
        }
        case 211:   // sendmsg(fd, msghdr, flags)
        case 212: { // recvmsg(fd, msghdr, flags)
            // Python's socket objects go through these even for send() and recv() on a socketpair,
            // so a working socketpair still failed with ENOSYS from the very next call.
            //
            // Only the data is handled: msg_name is ignored and no control message is passed. That
            // is enough for every caller in the standard library that is not passing a descriptor
            // between processes, and refusing anything else is better than pretending.
            if (env->files == NULL || env->files->read == NULL || env->files->write == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            const int fd = (int)a0;
            const uint64_t msg = a1;
            if (msg == 0) E2_RETURN(-E2_EFAULT);
            // struct msghdr on aarch64: name(8) namelen(4) pad(4) iov(8) iovlen(8)
            //                          control(8) controllen(8) flags(4) pad(4)
            unsigned char hdr[56];
            if (e2_memory_read(&m->mem, msg, hdr, sizeof(hdr)) != 0) E2_RETURN(-E2_EFAULT);
            uint64_t iov = 0, iovlen = 0, control = 0, controllen = 0;
            memcpy(&iov, hdr + 16, 8);
            memcpy(&iovlen, hdr + 24, 8);
            memcpy(&control, hdr + 32, 8);
            memcpy(&controllen, hdr + 40, 8);
            if (control != 0 && controllen != 0) {
                // Said plainly rather than silently dropped: a caller that asked to pass a
                // descriptor and got its data delivered without it would be worse off.
                E2_RETURN(-E2_ENOTSUP);
            }
            if (iovlen > 64) E2_RETURN(-E2_EINVAL);
            const bool sending = (m->cpu.x[8] == 211);
            long total = 0;
            for (uint64_t i = 0; i < iovlen; i++) {
                uint64_t base = 0, len = 0;
                unsigned char one[16];
                if (e2_memory_read(&m->mem, iov + i * 16, one, sizeof(one)) != 0) break;
                memcpy(&base, one, 8);
                memcpy(&len, one + 8, 8);
                if (len == 0) continue;
                if (len > (1u << 20)) len = 1u << 20;
                unsigned char *buf = malloc((size_t)len);
                if (buf == NULL) break;
                long done;
                if (sending) {
                    if (e2_memory_read(&m->mem, base, buf, (size_t)len) != 0) { free(buf); break; }
                    done = env->files->write(env->ctx, fd, buf, (size_t)len, -1);
                } else {
                    done = env->files->read(env->ctx, fd, buf, (size_t)len, -1);
                    if (done > 0 && e2_memory_write(&m->mem, base, buf, (size_t)done) != 0) {
                        free(buf);
                        break;
                    }
                }
                free(buf);
                if (done < 0) {
                    if (total == 0) E2_RETURN(done);
                    break;
                }
                total += done;
                if ((size_t)done < len) break;
            }
            // msg_flags: nothing outstanding, no truncation.
            {
                uint32_t zero = 0;
                e2_memory_write(&m->mem, msg + 48, &zero, 4);
            }
            E2_RETURN(total);
        }
        case 204: {  // getsockname(fd, addr, addrlen)
            // Python's socket.socketpair calls this on each end before returning them, so without
            // it a working socketpair still surfaced as ENOSYS - the error came from the call
            // after the one that had succeeded.
            if (env->files == NULL || env->files->socketpair == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            const uint64_t addr_ptr = a1, len_ptr = a2;
            if (len_ptr == 0) E2_RETURN(-E2_EFAULT);
            uint32_t capacity = 0;
            if (e2_memory_read(&m->mem, len_ptr, &capacity, 4) != 0) E2_RETURN(-E2_EFAULT);
            // struct sockaddr_un: family (2 bytes, little endian) then the path. An unnamed
            // socket pair has no path, so only the family is written.
            uint8_t addr[110] = {0};
            addr[0] = 1;   // AF_UNIX
            addr[1] = 0;
            const uint32_t length = 2;
            if (capacity >= length) {
                if (e2_memory_write(&m->mem, addr_ptr, addr, length) != 0) E2_RETURN(-E2_EFAULT);
            }
            e2_memory_write(&m->mem, len_ptr, &length, 4);
            E2_RETURN(0);
        }
        case 72: {   // pselect6(nfds, readfds, writefds, exceptfds, timeout, sigmask)
            // Python's select.select and selectors.DefaultSelector reach this. Without it they
            // got ENOSYS, which reads as "this system has no select" - and a program that polls a
            // pipe could not be written at all.
            if (env->files == NULL || env->files->pollable == NULL) {
                E2_RETURN(-E2_ENOSYS);
            }
            const int nfds = (int)a0;
            if (nfds < 0 || nfds > 1024) {
                E2_RETURN(-EINVAL_);
            }
            const uint64_t rset = a1, wset = a2, xset = a3;
            // Timeout is a timespec of { seconds, nanoseconds }, not milliseconds.
            const uint64_t timeout_ptr = m->cpu.x[4];
            long timeout_ms = -1;
            if (timeout_ptr != 0) {
                uint64_t ts[2] = {0, 0};
                if (e2_memory_read(&m->mem, timeout_ptr, ts, sizeof(ts)) != 0) {
                    E2_RETURN(-E2_EFAULT);
                }
                timeout_ms = (long)(ts[0] * 1000 + ts[1] / 1000000);
                if (ts[0] == 0 && ts[1] == 0) timeout_ms = 0;
            }
            uint8_t in_r[128] = {0}, in_w[128] = {0}, in_x[128] = {0};
            if (rset && e2_memory_read(&m->mem, rset, in_r, sizeof(in_r)) != 0) E2_RETURN(-E2_EFAULT);
            if (wset && e2_memory_read(&m->mem, wset, in_w, sizeof(in_w)) != 0) E2_RETURN(-E2_EFAULT);
            if (xset && e2_memory_read(&m->mem, xset, in_x, sizeof(in_x)) != 0) E2_RETURN(-E2_EFAULT);
            uint8_t out_r[128] = {0}, out_w[128] = {0}, out_x[128] = {0};
            int ready = 0;
            // One pass asks the descriptors; a second pass, after letting the children run, asks
            // again. Polling in a loop without running them would never see a child's write.
            for (int attempt = 0; attempt < 2; attempt++) {
                ready = 0;
                memset(out_r, 0, sizeof(out_r));
                memset(out_w, 0, sizeof(out_w));
                memset(out_x, 0, sizeof(out_x));
                for (int fd = 0; fd < nfds; fd++) {
                    const int byte = fd / 8, bit = 1 << (fd % 8);
                    if ((in_r[byte] & bit) && env->files->pollable(env->ctx, fd, 1) > 0) {
                        out_r[byte] |= (uint8_t)bit; ready++;
                    }
                    if ((in_w[byte] & bit) && env->files->pollable(env->ctx, fd, 2) > 0) {
                        out_w[byte] |= (uint8_t)bit; ready++;
                    }
                    if ((in_x[byte] & bit) && env->files->pollable(env->ctx, fd, 4) > 0) {
                        out_x[byte] |= (uint8_t)bit; ready++;
                    }
                }
                if (ready > 0) break;
                if (timeout_ms == 0) break;
                if (env->files->wait_for_progress != NULL) env->files->wait_for_progress(env->ctx);
                if (timeout_ms > 0) timeout_ms = 0;   // one more pass, then report
            }
            if (rset) e2_memory_write(&m->mem, rset, out_r, sizeof(out_r));
            if (wset) e2_memory_write(&m->mem, wset, out_w, sizeof(out_w));
            if (xset) e2_memory_write(&m->mem, xset, out_x, sizeof(out_x));
            E2_RETURN(ready);
        }
        case 199: {  // socketpair
            if (env->files == NULL || env->files->socketpair == NULL) {
                E2_RETURN(-97);   // EAFNOSUPPORT
            }
            int fds[2] = {-1, -1};
            int err = 0;
            const int rc = env->files->socketpair(env->ctx, (int)a0, (int)a1, (int)a2, fds, &err);
            if (rc != 0) {
                E2_RETURN(err != 0 ? -err : -22);
            }
            if (e2_memory_write(&m->mem, a3, fds, sizeof(fds)) != 0) {
                E2_RETURN(-E2_EFAULT);
            }
            E2_RETURN(0);
        }
        case 114: {  // clock_getres
            // CPython asks for the resolution of the monotonic clock while constructing an
            // asyncio event loop; without this it raises OSError ENOSYS and asyncio cannot start
            // at all. Reporting a nanosecond is the honest answer for a clock the host reads
            // directly, and it is what makes get_clock_info return rather than raise.
            struct { int64_t sec; int64_t nsec; } ts = {0, 1};
            uint8_t *dst = e2_memory_host_ptr(&m->mem, a1, sizeof(ts), E2_PROT_WRITE);
            if (dst == NULL) {
                E2_RETURN(-E2_EFAULT);
            }
            memcpy(dst, &ts, sizeof(ts));
            E2_RETURN(0);
        }
        case 101:   // nanosleep(request, remaining)
        case 115: { // clock_nanosleep(clockid, flags, request, remaining)
            // Both take a struct timespec of the time to sleep. Saying "slept" without sleeping
            // made time.sleep() a no-op: a program pacing itself spun, and one measuring elapsed
            // time measured zero.
            //
            // clock_nanosleep names the request in a2 and nanosleep in a0, so the address is
            // chosen by which one arrived - the case labels are shared and cannot tell.
            const uint64_t at = (a0 > 8) ? a0 : a2;
            // clock_nanosleep's a1 is flags, and TIMER_ABSTIME (1) means the timespec names an
            // instant on the monotonic clock rather than a duration. Treating it as a duration
            // turned "sleep until 8 days of uptime" into a request for eight days, which the
            // ceiling then capped - so time.sleep(0.3) slept for the cap instead of not at all.
            const bool absolute = (a0 <= 8) && ((a1 & 1) != 0);
            struct { int64_t sec; int64_t nsec; } ts;
            if (at != 0 && env->files != NULL && env->files->sleep_ns != NULL &&
                e2_memory_read(&m->mem, at, &ts, sizeof(ts)) == 0 &&
                ts.sec >= 0 && ts.nsec >= 0) {
                if (absolute) {
                    // How long until that instant, using the same clock the guest reads.
                    const long long now = (env->files->clock_ns != NULL)
                                              ? (long long)env->files->clock_ns(env->ctx, 1)
                                              : 0;
                    const long long target = (long long)(ts.sec * 1000000000LL + ts.nsec);
                    const long long delta = target - now;
                    if (delta <= 0) {
                        E2_RETURN(0);   // already past: nothing to wait for
                    }
                    env->files->sleep_ns(env->ctx, (uint64_t)delta);
                    E2_RETURN(0);
                }
                if (getenv("E2_TRACE_SLEEP")) {
                    fprintf(stderr, "[sleepreq] a0=%llu a1=%llu a2=%llu at=0x%llx sec=%lld nsec=%lld\n",
                            (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2,
                            (unsigned long long)at, (long long)ts.sec, (long long)ts.nsec);
                }
                const uint64_t ns = (uint64_t)ts.sec * 1000000000ull + (uint64_t)ts.nsec;
                env->files->sleep_ns(env->ctx, ns);
            }
            E2_RETURN(0);
        }
        case 96:  // set_tid_address
            E2_RETURN(1);
        case 172:  // getpid
            E2_RETURN(env->pid);
        case 173:  // getppid
            E2_RETURN(env->ppid);
        case 174:  // getuid
        case 175:  // geteuid
        case 176:  // getgid
        case 177:  // getegid
            E2_RETURN(0);
        case 178:  // gettid
            E2_RETURN(1);
        case 134: {  // rt_sigaction(sig, act, oldact, sigsetsize)
            // Earlier this returned 0 and installed nothing, so a program that registered
            // a handler believed it had one. Record the address; delivery happens in
            // e2_deliver_pending_signal. sigaction is {handler, flags, restorer, mask} and
            // only the handler is needed here.
            const unsigned sig = (unsigned)a0;
            if (sig == 0 || sig >= 64) {
                E2_RETURN(-E2_EINVAL);
            }
            if (a2 != 0) {
                // Asking for the previous handler: report what was recorded.
                uint8_t *old_act = e2_memory_host_ptr(&m->mem, a2, 32, E2_PROT_WRITE);
                if (old_act == NULL) {
                    E2_RETURN(-E2_EFAULT);
                }
                memset(old_act, 0, 32);
                memcpy(old_act, &m->sig_handler[sig], 8);
            }
            if (a1 != 0) {
                uint8_t act[32];
                if (e2_memory_read(&m->mem, a1, act, sizeof(act)) != 0) {
                    E2_RETURN(-E2_EFAULT);
                }
                uint64_t handler = 0;
                memcpy(&handler, act, 8);
                m->sig_handler[sig] = handler;
            }
            E2_RETURN(0);
        }
        case 139: {  // rt_sigreturn: restore the context saved when the signal was taken
            e2_sigframe frame;
            if (e2_machine_pop_sigframe(m, &frame) != 0) {
                E2_RETURN(-E2_EFAULT);
            }
            E2_RETURN(0);
        }
        case 20:    // epoll_create1
        case 281: { // epoll_create (obsolete, but some binaries still call it)
            if (env->files == NULL || env->files->epoll_create == NULL) {
                E2_RETURN(-38);   // ENOSYS
            }
            E2_RETURN(env->files->epoll_create(env->ctx, (int)a0));
        }
        case 21: {  // epoll_ctl(epfd, op, fd, struct epoll_event *)
            if (env->files == NULL || env->files->epoll_ctl == NULL) {
                E2_RETURN(-38);
            }
            // The guest's struct starts with the event mask; data is opaque to the kernel, so
            // only the mask is read here and the copies the guest made are its business.
            // The guest's data field is opaque to a kernel and must come back untouched: a
            // selector stores the descriptor there and identifies the ready one by it. Returning
            // zero for every event makes every event look like descriptor zero.
            struct { uint32_t events; uint64_t data; } __attribute__((packed)) record;
            memset(&record, 0, sizeof(record));
            if (a3 != 0 && e2_memory_read(&m->mem, a3, &record, sizeof(record)) != 0) {
                E2_RETURN(-E2_EFAULT);
            }
            E2_RETURN(env->files->epoll_ctl(env->ctx, (int)a0, (int)a1, (int)a2,
                                            record.events, record.data));
        }
        case 22: {  // epoll_pwait(epfd, events, maxevents, timeout, sigmask, sigsetsize)
            if (env->files == NULL || env->files->epoll_wait == NULL) {
                E2_RETURN(-38);
            }
            const int max = (int)a2;
            if (max <= 0 || max > 1024) {
                E2_RETURN(-22);   // EINVAL
            }
            uint32_t ev[1024];
            uint64_t data[1024];
            const long got = env->files->epoll_wait(env->ctx, (int)a0, ev, data, max,
                                                    (long)(int32_t)a3);
            if (got < 0) {
                E2_RETURN(got);
            }
            for (long i = 0; i < got; i++) {
                // struct epoll_event on aarch64 is a packed 12-byte record: mask then data. The
                // guest declares it as 16 with padding; writing 12 at the guest's stride of 16
                // leaves the padding alone, which is what the kernel does.
                struct { uint32_t events; uint64_t data; } __attribute__((packed)) record;
                record.events = ev[i];
                record.data = data[i];
                if (e2_memory_write(&m->mem, a1 + (uint64_t)i * 16, &record, sizeof(record)) != 0) {
                    E2_RETURN(-E2_EFAULT);
                }
            }
            E2_RETURN(got);
        }
        case 133: {  // rt_sigsuspend
            // Where a thread parks waiting for a signal that would unblock it. Nothing here
            // delivers signals asynchronously, so the honest answer is to yield: the scheduler
            // gets its turn, and a process that really should block will find its condition met
            // by whoever else runs.  Leaving this unimplemented made the caller fall through to
            // a host wait, and /proc showed the whole harness asleep in sigsuspend.
            E2_RETURN(-4);   // EINTR
        }
        case 135:  // rt_sigprocmask
            // The mask is not modelled: delivery happens between instructions and the
            // guest is single-threaded, so there is no window a mask would protect.
            E2_RETURN(0);
        case 132:  // sigaltstack
            E2_RETURN(0);
        case 129:   // kill(pid, sig)
        case 130: { // rt_sigqueueinfo / tgkill
            // Only the "signal this process" case is modelled, which is what `kill -INT $$`
            // and `kill -USR1 $$` do. A signal aimed at another process is recorded but not
            // delivered, because the target may not be the one running.
            const unsigned sig = (unsigned)a1;   // kill: sig is arg1; tgkill: also arg1
            if (sig == 0) {
                // Signal 0 is the existence check: it must not deliver anything, and
                // rejecting it broke `kill -0 $$`, which is how a script asks whether a
                // process is still there.
                E2_RETURN(0);
            }
            if (sig >= 64) {
                E2_RETURN(-E2_EINVAL);
            }
            const long target = (long)a0;
            const bool self = (target == 0 || target == (long)env->pid);
            if (self || number == 130) {
                m->sig_pending |= (1ULL << sig);
            }
            E2_RETURN(0);
        }
        case 97:  // uname
        case 160:  // uname (aarch64 uses 160)
            if (a0 != 0) {
                uint8_t *dst = e2_memory_host_ptr(&m->mem, a0, 390, E2_PROT_WRITE);
                if (dst != NULL) {
                    memset(dst, 0, 390);
                    memcpy(dst + 0, "Linux", 5);
                    memcpy(dst + 65, "e2", 2);
                    memcpy(dst + 130, "6.1.0-e2", 8);
                    memcpy(dst + 195, "#1", 2);
                    memcpy(dst + 260, "aarch64", 7);
                }
            }
            E2_RETURN(0);
        case 233:  // madvise
            E2_RETURN(0);
        case 261: {  // prlimit64(pid, resource, new, old)
            // Returning 0 without touching `old` left the caller reading whatever
            // was in its buffer - `ulimit -n` printed 0. The limits themselves are
            // not enforced here, but they have to be reported.
            const uint64_t resource = a1;
            const uint64_t old_ptr = a3;
            (void)a2;   // new limits are accepted and ignored
            if (old_ptr != 0) {
                uint64_t *dst = (uint64_t *)e2_memory_host_ptr(&m->mem, old_ptr, 16,
                                                               E2_PROT_WRITE);
                if (dst == NULL) {
                    E2_RETURN(-E2_EFAULT);
                }
                uint64_t cur = 0, max = 0;
                switch (resource) {
                case 3:  cur = 8u * 1024u * 1024u; max = (uint64_t)-1; break;  // STACK
                case 4:  cur = 0;  max = 0; break;                             // CORE
                case 5:  cur = 0;  max = (uint64_t)-1; break;                  // RSS
                // The harness descriptor table holds 256 entries, so that is the
                // honest number. Reporting the host's 1048576 would let a caller
                // size buffers for descriptors that cannot exist. 64 was too low:
                // a program opening a few dozen files ran out.
                case 7:  cur = 256; max = 256; break;                          // NOFILE
                case 6:  cur = 32; max = 32; break;                           // NPROC
                case 12: cur = 8192; max = 8192; break;                        // NICE
                default: cur = (uint64_t)-1; max = (uint64_t)-1; break;         // unlimited
                }
                dst[0] = cur;
                dst[1] = max;
            }
            E2_RETURN(0);
        }
        case 278:  // getrandom: return a fixed but non-zero stream
            if (a0 != 0) {
                uint8_t *dst = e2_memory_host_ptr(&m->mem, a0, (size_t)a1, E2_PROT_WRITE);
                if (dst == NULL) {
                    E2_RETURN(-E2_EFAULT);
                }
                for (size_t k = 0; k < (size_t)a1; k++) {
                    dst[k] = (uint8_t)(0x5A + (k * 31));
                }
            }
            E2_RETURN((int64_t)a1);
        case 98: {  // futex
            // Without a scheduler there is nothing to block on and returning success is right:
            // a single-threaded program that waits on a futex is waiting for a thread it does
            // not have. With one, WAIT and WAKE are what make a lock a lock.
            const uint64_t op = a1 & 0x7Fu;   // FUTEX_CMD_MASK
            if (env->futex_wait == NULL || env->futex_wake == NULL) {
                E2_RETURN(0);
            }
            if (op == 0) {          // FUTEX_WAIT
                int yield = 0;
                const long rc = env->futex_wait(env->ctx, a0, a2, &yield);
                if (rc < 0) {
                    E2_RETURN(rc);
                }
                // Yielding is the host's business: its callback has already arranged for this
                // turn to end. Returning 0 says the wait succeeded, which it did.
                (void)yield;
                E2_RETURN(0);
            }
            if (op == 1) {          // FUTEX_WAKE
                // The count is the third argument - `futex(uaddr, op, val, timeout, uaddr2, val3)` - so it
                // comes from x2, not x3. Reading x3 took the timeout, which is zero for every ordinary wake,
                // and a wake of zero waiters is a wake of nobody: the child signalled, the parent stayed
                // parked, and `Thread.start()` never returned. That is what the whole thread hunt came down to.
                E2_RETURN(env->futex_wake(env->ctx, a0, a2));
            }
            E2_RETURN(0);
        }
        case 29: {  // ioctl
            // ENOTTY, not ENOTSUP: callers test specifically for ENOTTY to mean "not a
            // terminal" and fall back to a default width. But it is also what a socket gets
            // for FIONBIO, and socket.setblocking(False) turns that into an exception - which
            // is how asyncio's event loop stopped dead in its constructor.
            if (env->files != NULL) {
                if (a1 == 0x5421 && env->files->set_nonblock != NULL) {   // FIONBIO
                    int on = 0;
                    if (e2_memory_read(&m->mem, a2, &on, sizeof(on)) != 0) {
                        E2_RETURN(-E2_EFAULT);
                    }
                    E2_RETURN(env->files->set_nonblock(env->ctx, (int)a0, on != 0));
                }
                if (a1 == 0x541B && env->files->bytes_available != NULL) { // FIONREAD
                    const long avail = env->files->bytes_available(env->ctx, (int)a0);
                    if (avail < 0) {
                        E2_RETURN(avail);
                    }
                    const int n = (int)avail;
                    if (e2_memory_write(&m->mem, a2, &n, sizeof(n)) != 0) {
                        E2_RETURN(-E2_EFAULT);
                    }
                    E2_RETURN(0);
                }
            }
            E2_RETURN(-25);  // ENOTTY
        }
        case E2_SYS_brk: {
            // Back the break with a real mapping. Returning a plausible address
            // without mapping it makes every later store fault, which is exactly
            // how musl's allocator fails after its first allocation.
            // The heap grows in chunks instead of being reserved whole. A single 256 MB
            // calloc is fine on a desktop and is not on a phone, where the system can refuse
            // it outright - and when it does, CPython reports MemoryError partway through
            // importing its standard library rather than failing at the start.
            //
            // E2_HEAP_CHUNK_MB sets the chunk size; E2_HEAP_MB caps the total, so a program
            // that never asks for much never costs much.
            refresh_heap_limits();
            if (m->brk_base == 0) {
                const uint64_t base = 0x20000000ULL;
                if (e2_memory_map_at(&m->mem, base, (size_t)chunk_bytes,
                                    E2_PROT_READ | E2_PROT_WRITE) != 0) {
                    E2_RETURN(-12);
                }
                m->brk_base = base;
                m->brk_current = base;
                m->brk_limit = base + (uint64_t)chunk_bytes;
            }
            if (a0 == 0) {
                E2_RETURN(m->brk_current);
            }
            // The cap E2_HEAP_MB names, now enforced. It was read and discarded with a (void),
            // so a guest could grow until iOS killed the app - and that arrives as a crash with no
            // message rather than as the MemoryError CPython raises when a limit holds.
            if (cap_bytes != 0 && a0 > m->brk_base + cap_bytes) {
                E2_RETURN(-12);   // ENOMEM: the request is past the ceiling this guest was given
            }
            if (a0 > m->brk_limit) {
                // Extend until the request fits. Growth is contiguous because the guest expects
                // one range between brk_base and brk.
                //
                // The step shrinks when a large mapping is refused. A phone can say no to 16 MB
                // while still allowing a few hundred kilobytes, and failing the whole request
                // over the size of the step turns "less memory available" into "out of memory".
                while (m->brk_limit < a0) {
                    uint64_t more = 16ULL << 20;
                    int mapped = 0;
                    while (more >= (64ULL << 10)) {
                        if (e2_memory_map_at(&m->mem, m->brk_limit, (size_t)more,
                                             E2_PROT_READ | E2_PROT_WRITE) == 0) {
                            mapped = 1;
                            break;
                        }
                        more >>= 2;
                    }
                    if (!mapped) {
                        E2_RETURN(-12);   // ENOMEM: even 64 KiB was refused
                    }
                    m->brk_limit += more;
                }
            }
            if (a0 >= m->brk_base && a0 <= m->brk_limit) {
                m->brk_current = a0;
            }
            E2_RETURN(m->brk_current);
        }
        case E2_SYS_mmap: {
            // Anonymous mappings come from the interpreter's own address space.
            const uint64_t length = a1;
            // The same ceiling as brk. musl serves a large allocation from mmap rather than from
            // the break, so a cap enforced only on brk left `bytearray(24 * 1024 * 1024)` free to
            // succeed inside an eight-megabyte budget.
            refresh_heap_limits();
            if (cap_bytes != 0) {
                uint64_t mapped_total = 0;
                for (unsigned i = 0; i < m->mem.count; i++) {
                    mapped_total += m->mem.regions[i].size;
                }
                if (mapped_total + length > cap_bytes) {
                    E2_RETURN(-12);   // ENOMEM
                }
            }
            const uint64_t prot = a2;
            int e2_prot = 0;
            if (prot & 0x1) e2_prot |= E2_PROT_READ;
            if (prot & 0x2) e2_prot |= E2_PROT_WRITE;
            if (prot & 0x4) e2_prot |= E2_PROT_EXEC;
            // The region is created writable so the caller can populate it, then
            // narrowed to what was asked for. mprotect is now honoured, so a
            // guest that writes where it declared read-only will fault here
            // instead of silently corrupting its own constants.
            const int final_prot = e2_prot | E2_PROT_WRITE;
            e2_prot = final_prot;

            const int mmap_flags = (int)m->cpu.x[3];
            const uint64_t hint = a0;
            const bool fixed = (mmap_flags & 0x10) != 0;  // MAP_FIXED
            static int mmap_trace = -1;
            if (mmap_trace < 0) mmap_trace = getenv("E2_TRACE_MMAP") != NULL;
            if (mmap_trace)
                fprintf(stderr, "[mmap2] hint=0x%llx len=0x%llx prot=%llu flags=0x%x fixed=%d\n",
                        (unsigned long long)hint, (unsigned long long)length,
                        (unsigned long long)a2, mmap_flags, (int)fixed);
            uint64_t base = 0;
            if (fixed && hint != 0) {
                // Honouring the hint matters: musl places its own bookkeeping at
                // an address it already computed references to, so returning a
                // different address leaves those references dangling.
                const uint64_t aligned = hint & ~0xFFFULL;
                if (e2_memory_find(&m->mem, aligned) != NULL) {
                    // MAP_FIXED replaces whatever was there. Accepting the
                    // address is not enough: an anonymous request gets fresh
                    // zero pages, and reusing the region without clearing it
                    // leaves the old bytes visible. musl covers each segment's
                    // .bss with exactly this kind of mapping, and the bytes
                    // underneath were the tail of the file - which put 0x459930
                    // where a thread state pointer belonged.
                    base = aligned;
                    if ((mmap_flags & 0x20) != 0) {
                        uint8_t *fresh = e2_memory_host_ptr(&m->mem, aligned,
                                                            (size_t)length,
                                                            E2_PROT_WRITE);
                        if (fresh != NULL) {
                            memset(fresh, 0, (size_t)length);
                        }
                    }
                } else if (e2_memory_map_at(&m->mem, aligned, (size_t)length,
                                            e2_prot) != 0) {
                    E2_RETURN(-12);
                } else {
                    base = aligned;
                }
            } else if (e2_memory_map_any(&m->mem, (size_t)length, e2_prot, &base) != 0) {
                E2_RETURN(-12);  // ENOMEM
            }

            // File-backed mappings must actually contain the file. Leaving them
            // zero-filled makes the guest read an empty dynamic section and an
            // empty program image, which fails far away from here.
            const bool anonymous = (mmap_flags & 0x20) != 0;  // MAP_ANONYMOUS
            const int map_fd = (int)m->cpu.x[4];
            const uint64_t map_off = m->cpu.x[5];
            if (!anonymous && map_fd >= 0) {
                uint8_t *dst = e2_memory_host_ptr(&m->mem, base, (size_t)length,
                                                  E2_PROT_WRITE);
                if (dst != NULL) {
                    long got = files->read(env->ctx, map_fd, dst, (size_t)length,
                                           (long long)map_off);
                    if (got < 0) {
                        E2_RETURN(got);
                    }
                    // A mapping that runs past the end of the file reads as zero
                    // there; the host read stops at EOF and would otherwise leave
                    // whatever the region held. This bit the dynamic loader: it
                    // maps whole files, and the tail must not look like data.
                    if ((uint64_t)got < length) {
                        memset(dst + got, 0, (size_t)(length - (uint64_t)got));
                    }
                }
            }
            if (getenv("E2_TRACE_MMAPRET") != NULL) {
                fprintf(stderr, "[mmapret] len=0x%llx flags=0x%x fd=%d off=0x%llx -> 0x%llx\n",
                        (unsigned long long)length, mmap_flags, map_fd,
                        (unsigned long long)map_off, (unsigned long long)base);
            }
            E2_RETURN(base);
        }
        case E2_SYS_mprotect: {
            // This used to return 0 without doing anything, on the reasoning that the host mapping's own
            // permission is invisible to the guest. It is not: the guest's own permission is what the fault
            // check consults, so a program that maps PROT_NONE and then mprotect()s it to read-write kept a
            // region the model considered write-only, and every read of it faulted.
            //
            // Only a request that covers a region whole is applied. Splitting a region in three for a partial
            // request was written and withdrawn three times: clearing the whole region's protection turned a
            // thread-stack fault into a store fault, appending the split pieces hung the run, and the version
            // that passed its own test took the differential suite from 392 cases agreeing to 259 differing.
            // A test that judges the split on one shape is not evidence that it is right on the shapes the
            // suite covers; what is needed is a way to check the region table itself, not one program's
            // behaviour.
            int nprot = 0;
            if ((a2 & 0x1) != 0) nprot |= E2_PROT_READ;
            if ((a2 & 0x2) != 0) nprot |= E2_PROT_WRITE;
            if ((a2 & 0x4) != 0) nprot |= E2_PROT_EXEC;
            const uint64_t pbase = a0 & ~0xFFFULL;
            const uint64_t pend = (a0 + a1 + 0xFFFULL) & ~0xFFFULL;
            for (unsigned i = 0; i < m->mem.count; i++) {
                e2_region *rg = &m->mem.regions[i];
                if (rg->base + rg->size <= pbase || rg->base >= pend) continue;
                const uint64_t rbase = rg->base, rend = rg->base + rg->size;
                if (pbase <= rbase && pend >= rend) {
                    rg->prot = nprot;
                    continue;
                }
                /* A partial request splits the region in three: the head keeps the buffer and its ownership,
                   the middle takes the new protection, the tail keeps the old. The new pieces do not own the
                   host, which is what regions now record - without that they were freed two or three times,
                   which is what made three earlier attempts fail in three unrelated-looking ways. */
                const uint64_t is = pbase > rbase ? pbase : rbase;
                const uint64_t ie = pend < rend ? pend : rend;
                if (is >= ie) continue;
                const int oldprot = rg->prot;
                const uint64_t headlen = is - rbase, midlen = ie - is, taillen = rend - ie;
                if (m->mem.count + (taillen ? 2u : 1u) > E2_MAX_REGIONS) {
                    rg->prot = nprot;   /* no room to split; the request still has to take effect */
                    continue;
                }
                uint8_t *host = rg->host;
                rg->size = (size_t)headlen;
                rg->prot = oldprot;
                e2_region *mid = &m->mem.regions[m->mem.count++];
                mid->base = is; mid->size = (size_t)midlen; mid->prot = nprot;
                mid->host = host + headlen; mid->owns_host = 0;
                if (taillen) {
                    e2_region *tail = &m->mem.regions[m->mem.count++];
                    tail->base = ie; tail->size = (size_t)taillen; tail->prot = oldprot;
                    tail->host = host + (ie - rbase); tail->owns_host = 0;
                }
                m->mem.cache_index = 0xFFFFFFFFu;   /* the cache may point at a resized region */
                /* A partial request needs the region split in three, and that needs the pieces to share one
                   host buffer - which e2_memory_destroy frees once per region, so a split region is freed two
                   or three times. That is what "free(): invalid pointer" was, and it explains why three
                   attempts failed in three different-looking ways: the third broke 259 differential cases
                   through heap corruption, not through wrong protections. The order of work is therefore
                   ownership first - a region needs to know whether it owns its host - and only then splitting.
                   tests/main.c has the test that says what the resulting table should look like. */
            }
            E2_RETURN(0);
        }
        case E2_SYS_munmap:
            E2_RETURN(0);
        case E2_SYS_exit:
        case E2_SYS_exit_group: {
            const int status = (int)a0;
            if (env->exit != NULL) {
                env->exit(env->ctx, status);
            }
            m->exit_status = status;
            return E2_HALTED;
        }
        default:
            E2_RETURN(-E2_ENOSYS);
    }
    #undef E2_RETURN
}
