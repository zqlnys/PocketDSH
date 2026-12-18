// rune - host harness for the e2 backend.
//
// Loads a statically linked aarch64 program, binds its guest filesystem to a
// root directory, and services syscalls against the host. This is the tool the
// backend is developed against: instruction gaps and syscall bugs surface here
// long before an iOS build is involved.
//
//   rune BINARY [args...]           run one program
//   rune busybox sh -c 'SCRIPT'     exercise the shell
//
// Environment:
//   E2_TRACE_ALL=1    print every syscall with its result
//   E2_TRACE_RET=1    print only the syscalls that returned an error
//   E2_TRACE_WAIT=1   print process starts, forks and reaps
//   E2_TRACE_PIPE=1   print pipe/fork/exec/wait traffic
//   E2_TRACE_EXEC=1   print the argv block an execve sees
//   E2_TRACE_GREP=1   print the record table grep scans
//
// The process model is cooperative: one machine per process, and wait4 runs the
// child to completion. Descriptor tables are per-process, fork shares open file
// descriptions through a reference count, and execve honours FD_CLOEXEC - all
// three are needed for shell pipelines to see EOF correctly.
#define _GNU_SOURCE
#include <errno.h>
#include <sys/resource.h>
#include <pthread.h>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <ctype.h>
#include <dirent.h>
#include "e2/elf-compat.h"   // <elf.h> does not exist in the iOS SDK
#include <time.h>
#include <unistd.h>
#include "e2/exec.h"
#include "e2/loader.h"
#include "e2/syscall.h"
#include "e2/waitstatus.h"

static const char *ROOT = "/tmp/alpine-root";
// One descriptor table per process: fork must copy it and exec must keep it, so
// a single global table let a child's dup3 rewrite the parent's descriptors.
// Per-process facts /proc/self has to report. The harness runs one guest process at a
// time, so these track whichever is currently scheduled.
static char g_cur_cmdline[512];
// Length of the NUL-separated argv image, including the trailing NUL.
static size_t g_cur_cmdline_len;
extern int g_dbg_pid;
extern unsigned long long g_total_instructions;

typedef struct {
    int fdtab;
    // The guest's working directory, as it sees it. Lives here rather than in the
    // syscall env because that struct is rebuilt on every scheduling turn, so a
    // chdir recorded there was forgotten before the next file was opened.
    char cwd[1024];
    // The ids live here because this struct is what every file callback receives as ctx, and
    // the /proc synthesiser needs them. They used to be globals written on every instruction
    // so that a handler running a few times a run could read them.
    int pid;
    int ppid;
} procctx;

// Children only run when someone calls run_proc for them. That used to happen
// exclusively inside wait4, which deadlocks the moment a parent reads a pipe
// before waiting - which is exactly what $(...) does.
// How many instructions a process may run before yielding to its siblings.
// Without this the scheduler runs each child to completion, which deadlocks any
// pipeline whose producer never finishes on its own - `yes | head -1` being the
// textbook case: head never runs, so the pipe never breaks.
// Preemption granularity. 20000 was too small to be correct: a pipeline whose
// consumer needs more than one read to drain its producer gets interleaved with
// the shell's next command, because wait4 returns as soon as the process it was
// waiting for exits and the surviving sibling has not finished. At 200000 every
// pipeline case in the sweeps comes out right and nothing hangs - `yes | head`
// still terminates, because waiting processes round-robin their siblings rather
// than relying on preemption.
//
// 2000000 rather than 200000: the smaller value still lost data once a pipeline
// carried more than about six thousand lines to wc, grep or awk, because the
// consumer could finish a read before the producer had written the rest. At this
// size every pipeline case in the sweeps is correct, including seq 20000 | wc -l,
// and yes | head -1 still terminates.
//
// This remains a mitigation, not the root fix: wait4 returns as soon as the
// process it waits for exits, so a surviving sibling can still be left behind.
// The window is now wide enough that the case does not arise in practice.
// Tracked in docs/E2-BACKEND.md.
static int g_sw_decref = -1;
// Last operands seen at the call-unpacking instruction, for E2_CHECK_DECREF.
static uint64_t g_unpack_x19, g_unpack_x20, g_unpack_x24, g_unpack_pc;
static int g_sw_dbg9 = -1;
static int g_sw_dbg6 = -1, g_sw_dbg7 = -1, g_sw_dbg8 = -1;
static int g_sw_dbg0 = -1, g_sw_dbg1 = -1, g_sw_dbg2 = -1, g_sw_dbg3 = -1, g_sw_dbg4 = -1, g_sw_dbg5 = -1;
static int g_sw_calls = -1, g_sw_ring = -1, g_sw_after = -1, g_sw_pipe = -1;
static int g_sw_map = -1, g_sw_pcs = -1, g_sw_exc = -1, g_sw_nul = -1;
// One-time lookups for the switches consulted inside the instruction loop. getenv walks
// environ comparing strings, and the loop runs millions of times: measuring this file showed
// five thousand cycles per instruction, which is not what interpreting an instruction costs.
// The same fault was fixed in syscall.c and missed here.

// Cached numeric environment values. Several debugging switches take an address as their
// value, and the code that parsed them called getenv and strtoull on every instruction -
// together with the pure on/off switches that was 21 getenv calls per instruction, twice the
// interpreter's own cost. These remember the parsed value instead.
static uint64_t env_u64(const char *name, uint64_t *slot) {
    if (*slot == UINT64_MAX) {
        const char *v = getenv(name);
        *slot = (v != NULL) ? strtoull(v, NULL, 0) : 0;
    }
    return *slot;
}

static long env_long(const char *name, long *slot) {
    if (*slot < 0) {
        const char *v = getenv(name);
        *slot = (v != NULL) ? strtol(v, NULL, 0) : 0;
    }
    return *slot;
}

static long g_envl_8 = -1;
static uint64_t g_envu_0 = UINT64_MAX;
static uint64_t g_envu_1 = UINT64_MAX;
static uint64_t g_envu_2 = UINT64_MAX;
static uint64_t g_envu_3 = UINT64_MAX;
static uint64_t g_envu_4 = UINT64_MAX;
static uint64_t g_envu_5 = UINT64_MAX;
static uint64_t g_envu_6 = UINT64_MAX;
static uint64_t g_envu_7 = UINT64_MAX;
static uint64_t g_envu_8 = UINT64_MAX;
static int env_once(const char *name, int *slot) {
    if (*slot < 0) *slot = getenv(name) != NULL;
    return *slot;
}



// E2_WATCH: report the first few changes to one 8-byte word, with the pc that made them.
static uint64_t g_watch_addr = 0;
static uint64_t g_watch_prev = 0;
static int g_watch_hits = 0;

#define PROC_QUANTUM_DEFAULT 2000000
static long proc_quantum(void) {
    static long q = -1;
    if (q < 0) {
    const char *e = getenv("E2_QUANTUM");
        q = e ? atol(e) : PROC_QUANTUM_DEFAULT;
    }
    return q;
}
static long g_proc_budget = -1;
// Set when the guest is blocked on a read that nothing can satisfy. Only used in session mode: there
// is a caller waiting to write the next command, and the harness has to be able to get back to it.
// Without a session nobody will ever send more data, so returning early would end a pipeline's
// reader before its writer had finished - which is why this is opt-in rather than always on.
static int g_yield_requested = 0;
static int g_session_mode = 0;
/// Writes one command at a time to a guest shell that stays alive, and hands back its output.
///
/// `commands` is the app's channel, `to_guest` the write end of the shell's stdin, `from_guest` a
/// duplicate of the file the shell's stdout goes to. The loop needs the yield in fs_read: without
/// it a blocked shell never gives control back and the second command is never written.
struct session_writer;
static void *session_writer_main(void *arg);

// Set from another thread when the caller wants this run to stop.
//
// A guest command runs inside one synchronous call and cannot observe a Swift task being
// cancelled; without this, stopping a run marked the UI cancelled while the interpreter kept going
// until it finished or hit the ceiling.
static volatile int g_cancel_requested = 0;

void e2_request_cancel(void) { g_cancel_requested = 1; }

// A wall-clock limit, and the way the cancellation path is tested: a thread raises the same flag
// the UI raises, so what the test exercises is the real mechanism rather than a stand-in.
static void *cancel_after_thread(void *arg) {
    const long ms = (long)arg;
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
    e2_request_cancel();
    return NULL;
}
void e2_clear_cancel(void) { g_cancel_requested = 0; }
int e2_cancelled(void) { return g_cancel_requested; }
static int g_sw_thread = -1;
/// Whether the instruction-history ring is maintained. It exists for post-mortem dumps and
/// used to be filled on every instruction - seven stores per step, which profiling put at
/// about a fifth of the entire run.
static int g_hist_on = 0;
// Counters rather than per-call logging: a fprintf inside the wait path changes
// the timing enough to hide the very bug being measured.
static int g_wait_calls, g_wait_ok, g_wait_echild;
// Counters rather than per-call logging: a fprintf inside the wait path changes
// the timing enough to hide the very bug being measured.
static int g_wait_calls, g_wait_ok, g_wait_echild;

static int pump_children_for_tab(int tab);
static void trace_flush(void);
// Writing to a pipe whose reader has gone raises SIGPIPE on a real system, and
// the default action terminates the writer. Without that, `yes | head -1` runs
// forever: the writer never learns the reader left.
static void note_write_error(int tab, int err);
// Two limits that were each written out in several places and had to be found by bisecting
// when a program exceeded them: the descriptor table at three sites (the table, the
// lowest-free search, and F_DUPFD) and the process table at four (procs and the three
// per-process tables indexed by slot). Named once here so the next person changing one has
// only one place to change.
#define E2_MAX_PROCS 32
#define E2_MAX_FDS 256

static struct { int used, host; } g_fds[E2_MAX_PROCS][E2_MAX_FDS];
static void *g_dirs[E2_MAX_PROCS][E2_MAX_FDS];
static unsigned char g_cloexec[E2_MAX_PROCS][E2_MAX_FDS];
#define TAB(c) (g_fds[((const procctx *)(c))->fdtab])
#define DIRTAB(c) (g_dirs[((const procctx *)(c))->fdtab])
static void host_ref(int h);

static void fd_init_tab(int tab) {
    for (int i = 0; i < E2_MAX_FDS; i++) { g_fds[tab][i].used = 0; g_fds[tab][i].host = -1; }
    for (int i = 0; i < 3; i++) { g_fds[tab][i].used = 1; g_fds[tab][i].host = i; }
    // A session sends the guest's streams to files of their own instead of redirecting the process's.
    //
    // Redirecting fd 1 with dup2 looked simpler and broke everything else in the process: the
    // redirect is process-wide, so the caller's own output - a test runner's, an app's log - went
    // into the guest's output file and disappeared. That is what made the iOS suite hang for half an
    // hour twice. Pointing the guest's descriptor table at the file touches only the guest.
    {
        // Only in a session. The variables outlive a run when a caller forgets one, and acting on
        // them outside a session sent an ordinary run's output to a file nobody was reading.
        // Opened once, appended to afterwards. Opening them here with O_TRUNC looked right and was
        // not: this runs for every descriptor table a process creates, so each new table truncated
        // the marker file - the markers were written and immediately wiped, and a session waited
        // sixty seconds for one that had been there.
        if (getenv("E2_SESSION") != NULL) {
            static int session_out_fd = -1, session_mark_fd = -1;
            // Reopened when the previous ones were closed: a session's descriptors are released
            // when its processes exit, and a cached number then refers to nothing - "write error:
            // Bad file descriptor" was a second session writing to the first one's closed handle.
            const int reopen = (session_out_fd < 0 || fcntl(session_out_fd, F_GETFD) < 0);
            if (reopen) {
                const char *out = getenv("E2_SESSION_OUT");
                session_out_fd = -1;
                if (out != NULL && out[0] != '\0') {
                    session_out_fd = open(out, O_WRONLY | O_CREAT | O_APPEND, 0644);
                }
                const char *mark = getenv("E2_SESSION_MARK");
                session_mark_fd = -1;
                if (mark != NULL && mark[0] != '\0') {
                    session_mark_fd = open(mark, O_WRONLY | O_CREAT | O_APPEND, 0644);
                }
            }
            if (session_out_fd >= 0) { g_fds[tab][1].host = session_out_fd; host_ref(session_out_fd); }
            if (session_mark_fd >= 0) { g_fds[tab][2].host = session_mark_fd; host_ref(session_mark_fd); }
        }
    }
    for (int i = 0; i < E2_MAX_FDS; i++) { g_dirs[tab][i] = NULL; g_cloexec[tab][i] = 0; }
}
// fork shares the open file description, so a close in one process must not
// close the descriptor for its siblings. Refcounting host descriptors models
// that, and it is what lets a pipe reader see EOF once the writer exits.
static int g_refs[1024];
static void refs_init(void) {
    for (int i = 0; i < 1024; i++) g_refs[i] = 0;
    for (int i = 0; i < 3; i++) g_refs[i] = 1;
}
static void host_ref(int h) { if (h >= 0 && h < 1024) g_refs[h]++; }
static void host_unref(int h) { if (h >= 0 && h < 1024 && g_refs[h] > 0) g_refs[h]--; }
// A host descriptor closed twice is worse than one leaked: the kernel is free to hand
// the same number to the next open or pipe, so the second close destroys somebody
// else's descriptor. Tracked here so it is reported rather than merely happening.
static int g_closed_once[1024];
static void host_close_if_done(int h) {
    if (h >= 3 && h < 1024 && g_refs[h] == 0) {
        if (g_closed_once[h] && getenv("E2_TRACE_CLOSE"))
            fprintf(stderr, "[double-close] host=%d\n", h);
        g_closed_once[h] = 1;
        if (getenv("E2_TRACE_CLOSE")) fprintf(stderr, "[close] host=%d\n", h);
        close(h);
    }
}
static void fd_init(void) { fd_init_tab(0); refs_init(); }

// Epoll instances live as long as the descriptors they watch, and nothing released them.
//
// Eight slots, allocated on create and never freed: the command line starts a process per run and
// never noticed, while a device runs every guest in one - so the ninth epoll_create anywhere in the
// app's life returned EMFILE for good. Same shape as the heap budget cached across runs.
static void epoll_release_all(void);


static int fd_alloc_tab(int tab, int host) {
    // POSIX says open returns the lowest free descriptor, and real kernels do.
    // Starting at 3 looked safe but is not: a program that closes stdin and then
    // opens a file expects to get 0 back, and hard-coding 3 breaks every tool
    // built that way - uniq was the one that showed it.
    for (int i = 0; i < E2_MAX_FDS; i++)
        if (!g_fds[tab][i].used) {
            g_fds[tab][i].used = 1; g_fds[tab][i].host = host;
            return i;
        }
    return -1;
}

static uint8_t *load_file(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long s = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)s);
    if (fread(b, 1, (size_t)s, f) != (size_t)s) { fclose(f); free(b); return NULL; }
    fclose(f); *n = (size_t)s; return b;
}
// The cwd of whichever process is running. host_path is reached from the file-op
// callbacks, which receive a procctx; setting this once per turn keeps relative
// paths resolving where the guest thinks they are.
// A copy, not a pointer: this used to alias whichever process ran last, so when a
// subshell exited and its slot was cleared, the parent's working directory became a
// buffer of zeros and every relative path stopped resolving.
static char g_cur_cwd[1024] = "/";
// Device nodes cannot be represented by files under the guest root: opening
// /dev/null there yields a regular file, so writes accumulate and reads return data.
// These map to the host's real devices instead.
static const char *host_device(const char *p) {
    static const char *const devs[] = {"/dev/null", "/dev/zero", "/dev/full",
                                       "/dev/random", "/dev/urandom", "/dev/tty"};
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) {
        if (strcmp(p, devs[i]) == 0) return devs[i];
    }
    return NULL;
}
// A writable directory for guest /workspace.
//
// Inside an app bundle the root is read-only, and a program that writes a temporary file - which
// is most of them, and every shell script that uses a scratch file - fails with "Operation not
// permitted" no matter what it was asked to do. E2_WORKSPACE points /workspace somewhere the
// host can write; /tmp is left alone because it resolves inside the root, which is what a
// program that ships its own temporary files expects.
static const char *guest_tmp(void) {
    // Read every time, not once. The value is a pointer into the environment block, so caching it
    // is free but wrong the moment the caller changes it - and the bridge does exactly that, once
    // per command, to point /workspace at the project being asked about. A cached scratch
    // directory meant every command after the first looked at the wrong folder.
    const char *value = getenv("E2_WORKSPACE");
    if (value != NULL && value[0] == '\0') return NULL;
    return value;
}

static const char *guest_tmp_dir(void);

static const char *guest_tmp_for_proc(void);

static void host_path(char *out, size_t n, const char *p) {
    // A relative name is resolved against the working directory once, here, so the branches below
    // do not each have to repeat it. They did not: `mkdir dtst` after `cd /tmp` matched none of
    // them and fell through to <root>/tmp/dtst, which is inside the read-only bundle on a device.
    char resolved[2048];
    // "." too: it resolves to the working directory, which is then mapped like any other path.
    // Skipping it left `ls` with no argument asking for <root>/tmp/dtfs, a directory inside the
    // read-only bundle.
    if (strcmp(p, ".") == 0) {
        snprintf(resolved, sizeof(resolved), "%.1000s", g_cur_cwd);
        p = resolved;
    } else if (p[0] != '/') {
        if (strcmp(p, "..") == 0) {
            snprintf(resolved, sizeof(resolved), "%.1000s/..", g_cur_cwd);
        } else {
            snprintf(resolved, sizeof(resolved), "%.1000s/%.1000s", g_cur_cwd, p);
        }
        p = resolved;
    }
    // The guest's /tmp is a writable directory of its own, not <root>/tmp.
    //
    // The root is the read-only app bundle on a device, so anything writing to /tmp failed there -
    // and Python's tempfile is only the most visible user of it: mkstemp, NamedTemporaryFile and
    // everything built on them go through /tmp first. On the build machine the root is writable, so
    // this worked and gave no hint that it could not.
    // The scratch file behind /proc/self/* lives beside the seeded /proc, before the general /tmp
    // mapping below - which would otherwise send it somewhere else and the writer and the reader
    // would disagree about where it is.
    if (strcmp(p, "/tmp/.e2-proc-self") == 0) {
        snprintf(out, n, "%.2000s/.self", guest_tmp_for_proc());
        return;
    }
    if (strncmp(p, "/tmp/", 5) == 0 || strcmp(p, "/tmp") == 0) {
        const char *tmp_root = guest_tmp_dir();
        if (tmp_root != NULL) {
            // `/tmp` itself, not `/tmp/...`: the suffix starts after the slash only when there is
            // one, and p + 5 on the bare path read past the terminator - so `ls /tmp` asked for a
            // directory whose name was whatever followed the string in memory.
            const char *suffix = (p[4] == '/') ? p + 5 : "";
            const size_t room = (n > strlen(tmp_root) + 2) ? n - strlen(tmp_root) - 2 : 0;
            snprintf(out, n, "%s/%.*s", tmp_root, (int)room, suffix);
            return;
        }
    }
    // /proc is served from the writable directory the seed fills, not from the root - which is the
    // read-only app bundle on a device.
    if (strncmp(p, "/proc/", 6) == 0) {
        const char *proc_dir = guest_tmp_for_proc();
        if (proc_dir != NULL) {
            const size_t room = (n > strlen(proc_dir) + 2) ? n - strlen(proc_dir) - 2 : 0;
            snprintf(out, n, "%s/%.*s", proc_dir, (int)room, p + 6);
            return;
        }
    }
    const char *dev = host_device(p);
    if (dev != NULL) {
        snprintf(out, n, "%s", dev);
        return;
    }
    const char *tmp = guest_tmp();
    if (tmp != NULL) {
        // The path as written, or resolved against the cwd first - a relative name in /tmp is
        // still a path in /tmp.
        char absolute[2048];
        const char *want = p;
        // p is already absolute by the time this runs, so the resolution that used to happen here
        // is gone; the variable stays because the workspace branch below reads it.
        want = p;
        (void)absolute;
        if (strncmp(want, "/workspace", 10) == 0 && (want[10] == '/' || want[10] == '\0')) {
            // Resolve . and .. before handing the path to the host. Without this,
            // /workspace/../../etc/hostname resolved to the host's /etc/hostname: the workspace
            // is a directory, not a boundary, and "..": is how a directory stops being one.
            // Anything that would climb above the workspace is clamped back to it, so the escape
            // becomes a missing file rather than a read outside the project.
            char rel[1792];
            snprintf(rel, sizeof(rel), "%.1790s", want + 10);
            char clean[1792];
            size_t at = 0;
            const char *walk = rel;
            while (*walk != '\0') {
                while (*walk == '/') walk++;
                if (*walk == '\0') break;
                const char *end = strchr(walk, '/');
                const size_t len = (end != NULL) ? (size_t)(end - walk) : strlen(walk);
                if (len == 1 && walk[0] == '.') {
                    /* skip */
                } else if (len == 2 && walk[0] == '.' && walk[1] == '.') {
                    // Drop the last component, never going above the root.
                    while (at > 0 && clean[at - 1] != '/') at--;
                    if (at > 0) at--;
                } else if (at + len + 2 < sizeof(clean)) {
                    clean[at++] = '/';
                    memcpy(clean + at, walk, len);
                    at += len;
                }
                walk += len;
            }
            clean[at] = '\0';
            snprintf(out, n, "%s%.1790s", tmp, clean);
            return;
        }
    }
    if (p[0] == '/') {
        snprintf(out, n, "%s%s", ROOT, p);
    } else if (strcmp(p, ".") == 0) {
        snprintf(out, n, "%s%s", ROOT, g_cur_cwd);
    } else {
        snprintf(out, n, "%.1000s%.1000s", ROOT, p);
    }
}
// /dev/stdin, /dev/stdout, /dev/stderr and /dev/fd/N are descriptor aliases, not
// files. Under the guest root they resolve to nothing, so `cat /dev/stdin` failed.
// Returns the guest fd they name, or -1.
static int device_fd_alias(const char *path) {
    if (strcmp(path, "/dev/stdin") == 0) return 0;
    if (strcmp(path, "/dev/stdout") == 0) return 1;
    if (strcmp(path, "/dev/stderr") == 0) return 2;
    if (strncmp(path, "/dev/fd/", 8) == 0) {
        const char *num = path + 8;
        if (!isdigit((unsigned char)num[0])) return -1;
        return atoi(num);
    }
    return -1;
}

// /proc/self is per-process, so it cannot be a file seeded once at start-up. These
// three are what programs actually read: cmdline, stat and status. A real /proc also
// has a directory per pid; ps needs that, and it stays unsupported rather than
// half-implemented.
static bool proc_self_body(const char *path, char *out, size_t outlen, size_t *len_out,
                           int self_pid, int parent_pid) {
    const char *tail = NULL;
    if (strncmp(path, "/proc/self/", 11) == 0) tail = path + 11;
    else if (strncmp(path, "/proc/thread-self/", 18) == 0) tail = path + 18;
    if (tail == NULL) return false;
    const char *name = g_cur_cmdline[0] ? g_cur_cmdline : "e2";
    if (strcmp(tail, "cmdline") == 0) {
        // Already NUL separated and terminated; copy the image verbatim.
        size_t n = g_cur_cmdline_len;
        if (n > outlen) n = outlen;
        memcpy(out, g_cur_cmdline, n);
        *len_out = n;
        return true;
    }
    if (strcmp(tail, "stat") == 0) {
        const int n = snprintf(out, outlen,
                 "%d (%s) R %d 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 1 0 0",
                 self_pid, name, parent_pid);
        *len_out = (n > 0) ? ((size_t)n < outlen ? (size_t)n : outlen) : 0;
        return true;
    }
    if (strcmp(tail, "status") == 0) {
        const int n = snprintf(out, outlen,
                 "Name:\t%s\nPid:\t%d\nPPid:\t%d\nUid:\t0\t0\t0\t0\n"
                 "Gid:\t0\t0\t0\t0\nThreads:\t1\n",
                 name, self_pid, parent_pid);
        *len_out = (n > 0) ? ((size_t)n < outlen ? (size_t)n : outlen) : 0;
        return true;
    }
    return false;
}

static int fs_open(void *c, const char *path, int fl, int m) {
    if (getenv("E2_TRACE_OPENPATH"))
        fprintf(stderr, "[open] \"%s\"\n", path);
    (void)m;
    // An alias names a descriptor already open; duplicate it rather than looking
    // for a file.
    {
        const int alias = device_fd_alias(path);
        if (alias >= 0) {
            if (alias >= E2_MAX_FDS || !TAB(c)[alias].used) return -EBADF;
            const int nfd = fd_alloc_tab(((procctx *)c)->fdtab, TAB(c)[alias].host);
            if (nfd < 0) return -EMFILE;
            if (DIRTAB(c)[nfd] != NULL) { closedir((DIR *)DIRTAB(c)[nfd]);
                                         DIRTAB(c)[nfd] = NULL; }
            return nfd;
        }
    }
    // A /proc/self request is answered from the current process rather than from
    // the guest root, where no such file could exist.
    const char *use_path = path;
    char self_tmp[64];
    {
        char body[1024];
        size_t body_len = 0;
        const procctx *self_ctx = (const procctx *)c;
        if (proc_self_body(path, body, sizeof(body), &body_len,
                           self_ctx->pid, self_ctx->ppid)) {
            // One scratch file, reused: only the process being scheduled can be reading it,
            // and a per-pid name left one file behind for every pid ever used.
            snprintf(self_tmp, sizeof(self_tmp), "/tmp/.e2-proc-self");
            char self_host[2096];
            // Written beside the seeded /proc rather than under the root, which is the read-only
            // bundle on a device: every /proc/self read there failed with ENOENT while working on
            // the build machine. host_path maps this guest path to that directory.
            host_path(self_host, sizeof(self_host), self_tmp);
            FILE *f = fopen(self_host, "wb");
            if (f == NULL) return -ENOENT;
            fwrite(body, 1, body_len, f);
            fclose(f);
            use_path = self_tmp;
        }
    }
    char h[2048]; host_path(h, sizeof(h), use_path);
    // Translate the guest's aarch64 open flags into host ones. O_CREAT without
    // O_WRONLY/RDWR is meaningless, so only honour it when writing.
    int hf = 0;
    const int acc = fl & 3;
    if (acc == 0) hf = O_RDONLY;
    else if (acc == 1) hf = O_WRONLY;
    else hf = O_RDWR;
    if (fl & 0x40) hf |= O_CREAT;        // 0x40 = O_CREAT on aarch64
    if (fl & 0x200) hf |= O_TRUNC;       // 0x200 = O_TRUNC
    if (fl & 0x400) hf |= O_APPEND;      // 0x400 = O_APPEND
    if (fl & 0x4000) hf |= O_DIRECTORY;   // musl aarch64 O_DIRECTORY
    if (fl & 0x8000) hf |= O_NOFOLLOW;    // musl aarch64 O_NOFOLLOW
    // 0x20000 is O_LARGEFILE: meaningless on a 64-bit host, so it is dropped.
    int fd = open(h, hf, 0666);
    if (fd < 0) return -errno;
    host_ref(fd);
    if (fd >= 0 && fd < 1024) g_closed_once[fd] = 0;
    int guest = fd_alloc_tab(((const procctx *)c)->fdtab, fd);
    if (guest < 0) {
        if (getenv("E2_TRACE_CLOSE")) fprintf(stderr, "[bareclose] open-fail fd=%d\n", fd);
        close(fd); return -24;
    }
    return guest;
}
// Where the harness is when it stops making progress.
//
// A spin that runs no guest instructions cannot be caught by an instruction counter, and the
// process is in R state, so /proc says nothing useful either. A watchdog that dumps the host
// stack after a few seconds names the loop directly.
// The watchdog needs the region count only when it fires, and it can read it from the process it
// already has. It used to be a store per instruction, for a value nothing read until a stall.
static unsigned watchdog_region_count(void);

static void watchdog_dump_procs(void);

static void watchdog_dump(int sig) {
    (void)sig;
    void *frames[32];
    const int n = backtrace(frames, 32);
    fprintf(stderr, "[watchdog] stalled; %d frames, regions=%u/%u, total instructions=%llu\n",
            n, watchdog_region_count(), E2_MAX_REGIONS,
            g_total_instructions);
    watchdog_dump_procs();
    backtrace_symbols_fd(frames, n, 2);
    _exit(97);
}

static long fs_read(void *c, int fd, void *b, size_t n, long long o) {
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
    // A ceiling on the retry loop. It exists so a pipe that nobody can ever fill returns an
    // error the guest can see, instead of spinning the whole harness where no instruction
    // counter can notice.
    long spins = 0;
    for (;;) {
        if (++spins > 2000000) {
            fprintf(stderr, "[spin] fs_read gave up fd=%d tab=%d after %ld turns\n",
                    fd, ((const procctx *)c)->fdtab, spins);
            return -EAGAIN;
        }
        ssize_t r = o < 0 ? read(TAB(c)[fd].host, b, n) : pread(TAB(c)[fd].host, b, n, o);
        if (r >= 0) {
            if (getenv("E2_TRACE_RZERO") && r == 0)
                fprintf(stderr, "[rzero] tab=%d fd=%d host=%d want=%zu\n",
                        ((const procctx *)c)->fdtab, fd, TAB(c)[fd].host, n);
            return (long)r;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            if (getenv("E2_TRACE_RZERO"))
                fprintf(stderr, "[rerr] pid=%d tab=%d fd=%d host=%d errno=%d\n",
                        ((const procctx *)c)->pid, ((const procctx *)c)->fdtab, fd, TAB(c)[fd].host, errno);
            return -errno;
        }
        // Nothing to read yet. A child can only make progress if we run it, so
        // do that and try again; when no child is left the pipe really is at
        // end of file.
        const int ran = pump_children_for_tab(((const procctx *)c)->fdtab);
        if (getenv("E2_TRACE_PUMP"))
            fprintf(stderr, "[pump] tab=%d ran=%d\n", ((const procctx *)c)->fdtab, ran);
        if (!ran) {
            // "Nothing could be run" is not the same as "the pipe has ended". A
            // writer that is currently on the call stack is skipped by the pump, and
            // that writer is exactly the one that will fill this pipe - reporting EOF
            // there made a pipeline whose left side contained a command substitution
            // come back empty, because the reader gave up before the writer ran.
            //
            // The pipe has truly ended only when nothing else holds its write end. The
            // read end we are sitting on accounts for one reference.
            // Through the guard every other use goes through. A bare index was the one place
            // that trusted the host descriptor to be inside the table, and a process with more
            // than 1024 host descriptors would read past the end of it here.
            const int host = TAB(c)[fd].host;
            if (host >= 0 && host < 1024 && g_refs[host] > 1) {
                // Someone still holds the write end, so this is not end of file - it is a wait.
                // In a session the waiter is the caller, which has the next command to write;
                // returning EAGAIN to the guest made it spin on a read that no one could satisfy,
                // which is why two attempts at the session loop sat there until the cap.
                if (g_session_mode) g_yield_requested = 1;
                return -EAGAIN;
            }
            return 0;
        }
    }
}
static long fs_write(void *c, int fd, const void *b, size_t n, long long o) {
    (void)o;
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
    if (getenv("E2_TRACE_WDATA")) {
        char wb[80];
        size_t wn = n < 60 ? n : 60;
        for (size_t z = 0; z < wn; z++)
            wb[z] = (((const char *)b)[z] == 0x0a) ? '|' : ((const char *)b)[z];
        wb[wn] = 0;
        fprintf(stderr, "[wr] p%d fd=%d len=%zu \"%s\"\n", ((const procctx *)c)->pid, fd, n, wb);
    }
    ssize_t r = write(TAB(c)[fd].host, b, n);
    if (getenv("E2_TRACE_WLEN"))
        fprintf(stderr, "[wlen] tab=%d fd=%d host=%d want=%zu got=%zd\n",
                ((const procctx *)c)->fdtab, fd, TAB(c)[fd >= 0 && fd < E2_MAX_FDS ? fd : 0].host, n, r);
    if (r < 0) {
        note_write_error(((const procctx *)c)->fdtab, errno);
        return -errno;
    }
    return (long)r;
}
static int fs_close(void *c, int fd) {
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
    // A directory descriptor has no host fd of its own; it owns a DIR stream.
    if (DIRTAB(c)[fd] != NULL) {
        closedir((DIR *)DIRTAB(c)[fd]);
        DIRTAB(c)[fd] = NULL;
    } else {
        const int h = TAB(c)[fd].host;
        host_unref(h);
        host_close_if_done(h);
    }
    TAB(c)[fd].used = 0; TAB(c)[fd].host = -1; return 0;
}
static int fs_stat(void *c, int fd, void *buf, size_t n) {
    (void)n; struct stat st;
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
    if (fstat(TAB(c)[fd].host, &st)) return -EBADF;
    memset(buf, 0, 128);
    // aarch64 struct stat: 64-bit st_dev/st_ino, st_mode at 16, st_size at 48.
    uint8_t *p = buf;
    *(uint64_t*)(p + 0)  = (uint64_t)st.st_dev;
    *(uint64_t*)(p + 8)  = (uint64_t)st.st_ino;
    *(uint32_t*)(p + 16) = (uint32_t)st.st_mode;
    *(uint32_t*)(p + 20) = (uint32_t)st.st_nlink;
    *(uint32_t*)(p + 24) = (uint32_t)st.st_uid;
    *(uint32_t*)(p + 28) = (uint32_t)st.st_gid;
    *(uint64_t*)(p + 32) = (uint64_t)st.st_rdev;
    *(int64_t*)(p + 48)  = (int64_t)st.st_size;
    *(int32_t*)(p + 56)  = 4096;
    *(int64_t*)(p + 64)  = (int64_t)st.st_blocks;
    *(int64_t*)(p + 72)  = (int64_t)st.st_atime;
    *(int64_t*)(p + 88)  = (int64_t)st.st_mtime;
    *(int64_t*)(p + 104) = (int64_t)st.st_ctime;
    return 0;
}
// /proc/self/fd is a directory of symlinks named after the open descriptors. There
// is no such directory under the guest root, so build one on demand and open that.
static void build_proc_self_fd(void *c, const char *dir_host) {
    mkdir(dir_host, 0755);
    for (int fd = 0; fd < E2_MAX_FDS; fd++) {
        if (!TAB(c)[fd].used) continue;
        char name[2200];
        snprintf(name, sizeof(name), "%s/%d", dir_host, fd);
        unlink(name);
        // The target is only ever read as text by tools like ls -l; the real
        // /proc/self/fd entries point at the open file, which this does not model.
        if (symlink("/dev/null", name) != 0) { /* best effort */ }
    }
}

static int fs_opendir(void *c, const char *path) {
    if (strcmp(path, "/proc/self/fd") == 0 || strcmp(path, "/dev/fd") == 0) {
        char dir_host[2048];
        // The writable proc directory, not the root: the root is read-only on a device, and
        // building the fd links under it silently produced an empty directory there.
        snprintf(dir_host, sizeof(dir_host), "%s/self/fd", guest_tmp_for_proc());
        // Take the descriptor for the directory first: a real /proc/self/fd lists
        // the descriptor that is reading it, so the count would be one short
        // otherwise.
        const int pfd = fd_alloc_tab(((procctx *)c)->fdtab, -1);
        if (pfd < 0) return -EMFILE;
        build_proc_self_fd(c, dir_host);
        DIR *pd = opendir(dir_host);
        if (!pd) return -errno;
        DIRTAB(c)[pfd] = pd;
        return pfd;
    }
    char h[2048]; host_path(h, sizeof(h), path);
    DIR *d = opendir(h); if (!d) return -errno;
    // A directory is a descriptor like any other and must come from the same
    // table. Taking the first free slot of g_dirs handed back 0, 1 and 2 - so a
    // recursive walk silently installed its directories over stdin, stdout and
    // stderr, and the last write failed with EBADF.
    const int fd = fd_alloc_tab(((const procctx *)c)->fdtab, -1);
    if (fd < 0) { closedir(d); return -24; }
    if (getenv("E2_TRACE_DIROPEN"))
        fprintf(stderr, "[diropen] pid=%d tab=%d fd=%d path=%s\n",
                ((const procctx *)c)->pid, ((const procctx *)c)->fdtab, fd, path);
    DIRTAB(c)[fd] = d;
    return fd;
}
static long fs_readdir(void *c, int h, void *buf, size_t buf_size) {
    if (h < 0 || h >= 64 || !DIRTAB(c)[h]) return 0;
    struct dirent *e = readdir((DIR *)DIRTAB(c)[h]);
    if (!e) return 0;
    // getdents64 returns the length of the record, not a count. Returning 1 made
    // every recursive walk (find, ls -R) read a single byte per call and stop:
    // the top-level listing looked fine only because it asks once per entry.
    const size_t name_len = strlen(e->d_name) + 1;
    size_t reclen = 19 + name_len;          // 8 + 8 + 2 + 1 header
    reclen = (reclen + 7) & ~(size_t)7;     // 8-byte aligned
    if (reclen > buf_size) return 0;
    uint8_t *out = (uint8_t *)buf;
    memset(out, 0, reclen);
    uint64_t ino = (uint64_t)e->d_ino;
    // Linux calls the directory offset d_off; Apple's SDK names it d_seekoff, and a couple of
    // its older headers omit the field entirely. Only the guest's getdents buffer cares, and
    // nothing has ever depended on a real resume offset there.
#if defined(__APPLE__)
    int64_t off = 0;
#else
    int64_t off = (int64_t)e->d_off;
#endif
    uint16_t rl = (uint16_t)reclen;
    memcpy(out, &ino, 8);
    memcpy(out + 8, &off, 8);
    memcpy(out + 16, &rl, 2);
    out[18] = (uint8_t)e->d_type;
    memcpy(out + 19, e->d_name, name_len);
    return (long)reclen;
}
static long long fs_clock(void *c, int clock_id) {
    (void)c;
    struct timespec ts;
    // CLOCK_REALTIME is 0 and CLOCK_MONOTONIC is 1, the same numbering the guest
    // uses, so the id passes straight through.
    if (clock_gettime((clockid_t)clock_id, &ts) != 0) {
        clock_gettime(CLOCK_REALTIME, &ts);
    }
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static int fs_pipe(void *c, int fds[2]) {
    const int tab = ((const procctx *)c)->fdtab;
    int p[2];
    if (pipe(p) != 0) return -errno;
    // The read end never blocks the harness: fs_read turns EAGAIN into "run the
    // writer", which is what keeps a parent that reads before waiting alive.
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL, 0) | O_NONBLOCK);
    host_ref(p[0]);
    host_ref(p[1]);
    if (p[0] >= 0 && p[0] < 1024) g_closed_once[p[0]] = 0;
    if (p[1] >= 0 && p[1] < 1024) g_closed_once[p[1]] = 0;
    const int a = fd_alloc_tab(tab, p[0]);
    if (a < 0) {
        if (getenv("E2_TRACE_CLOSE")) fprintf(stderr, "[bareclose] pipe-a %d %d\n", p[0], p[1]);
        close(p[0]); close(p[1]); return -24;
    }
    const int b = fd_alloc_tab(tab, p[1]);
    if (getenv("E2_TRACE_PIPE") && b >= 0)
        fprintf(stderr, "[pipehost] tab=%d guest=%d/%d host=%d/%d\n", tab, a, b, p[0], p[1]);
    if (b < 0) {
        if (getenv("E2_TRACE_CLOSE")) fprintf(stderr, "[bareclose] pipe-b %d %d\n", p[0], p[1]);
        close(p[0]); close(p[1]); g_fds[tab][a].used = 0; return -24;
    }
    fds[0] = a; fds[1] = b; return 0;
}
static int fs_dup3(void *c, int oldfd, int newfd, int flags) {
    (void)flags;
    if (oldfd < 0 || oldfd >= E2_MAX_FDS || !TAB(c)[oldfd].used) return -EBADF;
    if (newfd < 0 || newfd >= E2_MAX_FDS) return -EBADF;
    if (oldfd == newfd) return newfd;
    const int h = TAB(c)[oldfd].host;
    if (TAB(c)[newfd].used) {
        host_unref(TAB(c)[newfd].host);
        host_close_if_done(TAB(c)[newfd].host);
    }
    host_ref(h);
    TAB(c)[newfd].used = 1; TAB(c)[newfd].host = h;
    return newfd;
}
static long fs_fcntl(void *c, int fd, int cmd, long arg) {
    const int tab = ((const procctx *)c)->fdtab;
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
    switch (cmd) {
        case 0:      // F_DUPFD
        case 1030: { // F_DUPFD_CLOEXEC
            // Only the _CLOEXEC variant sets the flag; a plain F_DUPFD must
            // survive exec, which is how a shell restores a saved stdout.
            const int h = TAB(c)[fd].host;
            for (int i = (int)arg; i < E2_MAX_FDS; i++) {
                if (!g_fds[tab][i].used) {
                    host_ref(h);
                    g_fds[tab][i].used = 1;
                    g_fds[tab][i].host = h;
                    g_cloexec[tab][i] = (cmd == 1030) ? 1 : 0;
                    return i;
                }
            }
            return -24;
        }
        case 1: return g_cloexec[tab][fd] ? 1 : 0;   // F_GETFD
        case 2: g_cloexec[tab][fd] = (arg & 1) ? 1 : 0; return 0;   // F_SETFD
        case 3: return 0x8000; // F_GETFL (O_LARGEFILE only; callers just test bits)
        case 4: return 0;    // F_SETFL
        default: return -22; // EINVAL
    }
}

// The guest path of the program that was started, for /proc/self/exe.
static char g_exe_path[1024];

// readlinkat backs os.readlink, which Python uses while normalising sys.path.
static long fs_readlink(void *ctx, const char *path, char *out, size_t outlen) {
    (void)ctx;
    // /proc/self/exe is answered from the running program rather than from the guest root,
    // where no such symlink exists. Returning nothing here made `readlink /proc/self/exe`
    // empty while qemu answers /bin/busybox, and CPython's getpath reads exactly that to
    // locate the executable and derive sys.path from it.
    if (getenv("E2_TRACE_READLINK"))
        fprintf(stderr, "[readlink] %s -> exe_path='%s'\n", path, g_exe_path);
    if (strcmp(path, "/proc/self/exe") == 0 && g_exe_path[0] != '\0') {
        const size_t n = strlen(g_exe_path);
        const size_t copy = n < outlen ? n : outlen;
        memcpy(out, g_exe_path, copy);
        return (long)copy;
    }
    char h[2048];
    host_path(h, sizeof(h), path);
    const ssize_t n = readlink(h, out, outlen);
    if (n < 0) {
        return -errno;
    }
    return (long)n;
}

// Reports a descriptor as ready for whatever was asked. Regular files always
// are, and a pipe with data pending is too, which covers every case this
// sandbox produces. A poll implementation that returns ENOSYS is worse than this
// approximation: a shell's `while read` loop simply never runs.
// Which of `events` this descriptor would satisfy right now.
//
// Reporting every event for every descriptor made poll useless: CPython's subprocess parent
// polls its error pipe for EOF and was told the pipe was always ready, so it spun - 200 seconds
// of it, to the instruction cap. A descriptor's real state is one byte away, so ask for it.
// Lets poll wait: run whoever could write, and say whether anyone did.
static int fs_wait_for_progress(void *c) {
    return pump_children_for_tab(((const procctx *)c)->fdtab) > 0;
}

static long fs_set_nonblock(void *c, int fd, int nonblocking) {
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -9;   // EBADF
    const int host = TAB(c)[fd].host;
    int flags = fcntl(host, F_GETFL, 0);
    if (flags < 0) return -errno;
    if (nonblocking) flags |= O_NONBLOCK; else flags &= ~O_NONBLOCK;
    if (fcntl(host, F_SETFL, flags) != 0) return -errno;
    return 0;
}

static long fs_bytes_available(void *c, int fd) {
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -9;
    int avail = 0;
    if (ioctl(TAB(c)[fd].host, FIONREAD, &avail) != 0) return -errno;
    return avail;
}

// epoll, kept as a small table of instances over the same readiness question poll asks.
//
// Python's selectors prefers epoll and asyncio inherits that; without these the loop falls back
// to PollSelector, which works and is not what the program asked for.
#define E2_MAX_EPOLL 32
#define E2_EPOLL_MAX_WATCH 64

typedef struct {
    int used;
    int fdtab;
    int count;
    struct { int fd; uint32_t events; uint64_t data; } watch[E2_EPOLL_MAX_WATCH];
} epoll_instance;

static int fs_pollable(void *c, int fd, int events);

static epoll_instance g_epoll[E2_MAX_EPOLL];

static void epoll_release_all(void) {
    for (int i = 0; i < E2_MAX_EPOLL; i++) {
        g_epoll[i].used = 0;
        g_epoll[i].fdtab = 0;
        g_epoll[i].count = 0;
    }
}

// A real wait, with a ceiling.
//
// The guest clock and the host clock agree, so a guest that sleeps must really wait or the two
// diverge - time.sleep(0.3) returned instantly and reported 0.0 seconds.
//
// The ceiling exists because a guest asking for an hour would hold a CI run for an hour. Above it
// the request is honoured only to the cap and the difference is reported, so a program that
// measures elapsed time sees the cap rather than a silent lie.
static void fs_sleep_ns(void *c, uint64_t nanoseconds) {
    (void)c;
    static const char *cap_env = NULL;
    static int looked = 0;
    if (!looked) { looked = 1; cap_env = getenv("E2_MAX_SLEEP_MS"); }
    const uint64_t cap_ms = (cap_env != NULL) ? (uint64_t)strtoull(cap_env, NULL, 10) : 30000;
    uint64_t ms = nanoseconds / 1000000ull;
    if (nanoseconds % 1000000ull != 0) ms++;
    if (ms > cap_ms) {
        if (getenv("E2_TRACE_SLEEP")) {
            fprintf(stderr, "[sleep] capped %llu ms to %llu ms\n",
                    (unsigned long long)ms, (unsigned long long)cap_ms);
        }
        ms = cap_ms;
    }
    if (ms == 0) return;
    struct timespec req = { (time_t)(ms / 1000), (long)((ms % 1000) * 1000000L) };
    while (nanosleep(&req, &req) != 0 && errno == EINTR) {
        // Interrupted by a signal the harness handles; finish the wait.
    }
}

static long fs_epoll_create(void *c, int flags) {
    (void)flags;
    for (int i = 0; i < E2_MAX_EPOLL; i++) {
        if (g_epoll[i].used) continue;
        g_epoll[i].used = 1;
        g_epoll[i].fdtab = ((const procctx *)c)->fdtab;
        g_epoll[i].count = 0;
        return 1000 + i;   // a handle that cannot collide with a real descriptor
    }
    return -24;            // EMFILE
}

static epoll_instance *find_epoll(void *c, int epfd) {
    if (epfd < 1000 || epfd >= 1000 + E2_MAX_EPOLL) return NULL;
    epoll_instance *e = &g_epoll[epfd - 1000];
    if (!e->used || e->fdtab != ((const procctx *)c)->fdtab) return NULL;
    return e;
}

static long fs_epoll_ctl(void *c, int epfd, int op, int fd, uint32_t events,
                         uint64_t data) {
    epoll_instance *e = find_epoll(c, epfd);
    if (e == NULL) return -9;
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -9;
    int at = -1;
    for (int i = 0; i < e->count; i++) {
        if (e->watch[i].fd == fd) { at = i; break; }
    }
    if (op == 1) {
        if (at >= 0) return -17;
        if (e->count >= E2_EPOLL_MAX_WATCH) return -28;
        e->watch[e->count].fd = fd;
        e->watch[e->count].events = events;
        e->watch[e->count].data = data;
        e->count++;
        return 0;
    }
    if (op == 2) {
        if (at < 0) return -2;
        e->watch[at] = e->watch[e->count - 1];
        e->count--;
        return 0;
    }
    if (op == 3) {
        if (at < 0) return -2;
        e->watch[at].events = events;
        e->watch[at].data = data;
        return 0;
    }
    return -22;
}

static long fs_epoll_wait(void *c, int epfd, uint32_t *events_out, uint64_t *data_out,
                          int max, long timeout_ms) {
    epoll_instance *e = find_epoll(c, epfd);
    if (e == NULL) return -9;
    for (int turn = 0; turn < 64; turn++) {
        long got = 0;
        for (int i = 0; i < e->count && got < max; i++) {
            const int r = fs_pollable(c, e->watch[i].fd, (int)e->watch[i].events);
            if (r <= 0) continue;
            uint32_t mapped = 0;
            if (r & 1) mapped |= 0x001;      // POLLIN  -> EPOLLIN
            if (r & 4) mapped |= 0x004;      // POLLOUT -> EPOLLOUT
            if (r & 16) mapped |= 0x010;     // POLLHUP -> EPOLLHUP
            if (r & 8) mapped |= 0x008;      // POLLERR -> EPOLLERR
            if (mapped == 0) continue;
            events_out[got] = mapped;
            data_out[got] = e->watch[i].data;
            got++;
        }
        if (got > 0) return got;
        if (timeout_ms == 0) return 0;
        if (pump_children_for_tab(((const procctx *)c)->fdtab) <= 0) return 0;
    }
    return 0;
}

// AF_UNIX socketpair, backed by a real one.
//
// asyncio's event loop builds a self-pipe from socketpair in its constructor, so without this
// nothing that starts a loop can even be created - it fails with an AttributeError about a
// missing _ssock, which says nothing about sockets.
static int fs_socketpair(void *c, int domain, int type, int protocol, int fds[2], int *err) {
    if (domain != 1) {            // only AF_UNIX; AF_INET would promise networking
        if (err) *err = 97;       // EAFNOSUPPORT
        return -1;
    }
    (void)protocol;
    // The guest's SOCK_CLOEXEC and SOCK_NONBLOCK are not the host's. Linux puts them at 0x80000
    // and 0x800, macOS at 0x1000000 and 0x4 - so passing the guest's value straight through is an
    // invalid type on macOS and socketpair fails with EINVAL. asyncio builds its self-pipe here,
    // so that one mismatch stopped the event loop from being created at all.
    const int base_type = type & 0xF;             // SOCK_STREAM / DGRAM / SEQPACKET / RAW
    const int want_cloexec = (type & 0x80000) != 0;
    const int want_nonblock = (type & 0x800) != 0;
    int host[2] = {-1, -1};
    if (socketpair(domain, base_type, protocol, host) != 0) {
        if (err) *err = errno;
        return -1;
    }
    if (want_cloexec) {
        fcntl(host[0], F_SETFD, FD_CLOEXEC);
        fcntl(host[1], F_SETFD, FD_CLOEXEC);
    }
    if (want_nonblock) {
        fcntl(host[0], F_SETFL, fcntl(host[0], F_GETFL, 0) | O_NONBLOCK);
        fcntl(host[1], F_SETFL, fcntl(host[1], F_GETFL, 0) | O_NONBLOCK);
    }
    const int a = fd_alloc_tab(((const procctx *)c)->fdtab, host[0]);
    const int b = fd_alloc_tab(((const procctx *)c)->fdtab, host[1]);
    if (a < 0 || b < 0) {
        close(host[0]); close(host[1]);
        if (a >= 0) { TAB(c)[a].used = 0; }
        if (b >= 0) { TAB(c)[b].used = 0; }
        if (err) *err = 24;       // EMFILE
        return -1;
    }
    fds[0] = a; fds[1] = b;
    return 0;
}

static int fs_pollable(void *c, int fd, int events) {
    if (fd < 0 || fd >= E2_MAX_FDS) return 0;
    if (!TAB(c)[fd].used) return -9;   // EBADF
    const int host = TAB(c)[fd].host;
    int ready = 0;
    if (events & 0x001) {   // POLLIN
        struct pollfd probe = {.fd = host, .events = POLLIN, .revents = 0};
        const int r = poll(&probe, 1, 0);
        if (r > 0) ready |= 0x001;
    }
    if (events & 0x004) {   // POLLOUT
        struct pollfd probe = {.fd = host, .events = POLLOUT, .revents = 0};
        const int r = poll(&probe, 1, 0);
        if (r > 0) ready |= 0x004;
    }
    return ready;
}

// Filesystem mutations, resolved under the guest root. Without these mkdir, rm,
// ln, chmod and touch all failed together - they are the syscalls behind every
// one of those commands.
static int fs_pathop(void *c, int op, const char *a, const char *b, unsigned mode) {
    (void)c;
    char ha[2048], hb[2048];
    // A symlink's target is stored verbatim: it is a guest path, not something
    // to resolve now. Host-resolving it made readlink report /tmp/alpine-root/...
    if (op == E2_PATHOP_SYMLINK) {
        snprintf(ha, sizeof(ha), "%s", a);
    } else {
        host_path(ha, sizeof(ha), a);
    }
    if (b != NULL && b[0] != '\0') host_path(hb, sizeof(hb), b);

    switch (op) {
    case E2_PATHOP_MKDIR:
        if (mkdir(ha, mode ? mode : 0755) != 0) return -errno;
        return 0;
    case E2_PATHOP_UNLINK:
        if (unlink(ha) != 0) return -errno;
        return 0;
    case E2_PATHOP_RMDIR:
        if (rmdir(ha) != 0) return -errno;
        return 0;
    case E2_PATHOP_RENAME:
        if (rename(ha, hb) != 0) return -errno;
        return 0;
    case E2_PATHOP_SYMLINK:
        if (symlink(ha, hb) != 0) return -errno;
        return 0;
    case E2_PATHOP_LINK:
        if (link(ha, hb) != 0) return -errno;
        return 0;
    case E2_PATHOP_CHOWN:
        // The sandbox runs everything as one user, so ownership is already what it
        // is going to be. Report success rather than ENOSYS: scripts chown to
        // normalise permissions and should not stop on it.
        (void)mode;
        return 0;
    case E2_PATHOP_CHMOD:
        if (chmod(ha, mode) != 0) return -errno;
        return 0;
    case E2_PATHOP_ACCESS: {
        // faccessat's mode uses R_OK/W_OK/X_OK, which already match F_OK-style
        // bit values here; the host check is the same idea.
        if (access(ha, (int)mode) != 0) return -errno;
        return 0;
    }
    case E2_PATHOP_UTIME: {
        struct timespec ts[2];
        ts[0].tv_sec = (time_t)mode;
        ts[0].tv_nsec = 0;
        ts[1] = ts[0];
        if (utimensat(AT_FDCWD, ha, ts, 0) != 0) return -errno;
        return 0;
    }
    default:
        return -ENOSYS;
    }
}

// truncate/ftruncate. Both arrive here; a negative fd means the path form.
static int fs_truncate(void *c, int fd, const char *path, long long length) {
    if (fd >= 0) {
        if (fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
        return ftruncate(TAB(c)[fd].host, (off_t)length) == 0 ? 0 : -errno;
    }
    char h[2048];
    host_path(h, sizeof(h), path);
    return truncate(h, (off_t)length) == 0 ? 0 : -errno;
}


// statfs for df. Values come from the host filesystem that backs the root, so
// `df /` reports numbers that are actually true of the disk holding it.
static int fs_statfs(void *c, int fd, const char *path, void *out, size_t outlen) {
    (void)c;
    struct statvfs v;
    int rc;
    if (fd >= 0) {
        if (fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
        rc = fstatvfs(TAB(c)[fd].host, &v);
    } else {
        char h[2048];
        host_path(h, sizeof(h), path);
        rc = statvfs(h, &v);
    }
    if (rc != 0) return -errno;
    if (outlen < 128) return -EINVAL;
    uint64_t *w = (uint64_t *)out;
    memset(w, 0, 128);
    w[0] = 0xEF53;              // f_type: ext4's magic, so file(1)-style checks pass
    w[1] = v.f_bsize;
    w[2] = v.f_blocks;
    w[3] = v.f_bfree;
    w[4] = v.f_bavail;
    w[5] = v.f_files;
    w[6] = v.f_ffree;
    // w[7] is fsid, left zero.
    w[8] = v.f_namemax;
    w[9] = v.f_frsize;
    w[10] = v.f_flag;
    return 0;
}

// Repositions a descriptor. Returns the resulting offset so the guest can tell
// where it landed.
static long fs_seek(void *c, int fd, long long offset, int whence) {
    if (fd < 0 || fd >= E2_MAX_FDS || !TAB(c)[fd].used) return -EBADF;
    off_t r = lseek(TAB(c)[fd].host, (off_t)offset, whence);
    if (r < 0) return -errno;
    return (long)r;
}

// stat vs lstat on a host path, written with the same byte offsets fs_stat uses.
static int fs_stat_path(void *c, const char *path, void *out, size_t outlen, int follow) {
    (void)c;
    if (outlen < 128) return -EINVAL;
    char h[2048];
    host_path(h, sizeof(h), path);
    struct stat st;
    if ((follow ? stat(h, &st) : lstat(h, &st)) != 0) return -errno;
    memset(out, 0, 128);
    uint8_t *p = out;
    *(uint64_t *)(p + 0) = (uint64_t)st.st_dev;
    *(uint64_t *)(p + 8) = (uint64_t)st.st_ino;
    *(uint32_t *)(p + 16) = (uint32_t)st.st_mode;
    *(uint32_t *)(p + 20) = (uint32_t)st.st_nlink;
    *(uint32_t *)(p + 24) = (uint32_t)st.st_uid;
    *(uint32_t *)(p + 28) = (uint32_t)st.st_gid;
    *(uint64_t *)(p + 32) = (uint64_t)st.st_rdev;
    *(int64_t *)(p + 48) = (int64_t)st.st_size;
    *(int32_t *)(p + 56) = 4096;
    *(int64_t *)(p + 64) = (int64_t)st.st_blocks;
    *(int64_t *)(p + 72) = (int64_t)st.st_atime;
    *(int64_t *)(p + 88) = (int64_t)st.st_mtime;
    *(int64_t *)(p + 104) = (int64_t)st.st_ctime;
    return 0;
}

// All designated. The struct has a socketpair field between pollable and pathop, and a
// positional list put every field after it one slot out of place - which the compiler caught as
// a dozen incompatible-pointer warnings, and which would have been silent if the signatures
// happened to line up.
static const e2_file_ops FS = {
    .open = fs_open, .read = fs_read, .write = fs_write, .close = fs_close, .stat = fs_stat,
    .opendir = fs_opendir, .readdir = fs_readdir, .clock_ns = fs_clock, .pipe = fs_pipe,
    .dup3 = fs_dup3, .fcntl = fs_fcntl, .readlink = fs_readlink, .pollable = fs_pollable,
    .socketpair = fs_socketpair, .set_nonblock = fs_set_nonblock,
    .bytes_available = fs_bytes_available,
    .epoll_create = fs_epoll_create, .epoll_ctl = fs_epoll_ctl,
    .epoll_wait = fs_epoll_wait, .sleep_ns = fs_sleep_ns, .wait_for_progress = fs_wait_for_progress,
    .pathop = fs_pathop, .truncate_file = fs_truncate,
    .statfs_of = fs_statfs, .seek = fs_seek, .stat_path = fs_stat_path,
};



// The guest root has an empty /proc, so free, df, ps and uptime all fail on a
// missing file rather than on anything the interpreter got wrong. A real kernel
// synthesises these; the harness states them once at start-up for the same reason.
// Only written when the directory already exists, so a root without /proc is left
// exactly as it was.
/// Where the guest's /tmp lives: writable, and outside the read-only root.
static const char *guest_tmp_dir(void) {
    static char path[1024];
    if (path[0] != '\0') return path;
    const char *tmp = getenv("TMPDIR");
    snprintf(path, sizeof(path), "%s/e2-tmp", tmp != NULL ? tmp : "/tmp");
    return path;
}

/// Where the seeded /proc lives: writable, and outside the read-only root.
static const char *guest_tmp_for_proc(void) {
    static char path[1024];
    if (path[0] != '\0') return path;
    const char *tmp = getenv("TMPDIR");
    snprintf(path, sizeof(path), "%s/e2-proc", tmp != NULL ? tmp : "/tmp");
    return path;
}

static void seed_proc(const char *root) {
    static const struct { const char *path; const char *body; } files[] = {
        {"/proc/meminfo",
         // The full set a modern reader looks for. A short file does not make the missing
         // values zero: `free` parses whichever lines it finds into a struct it does not
         // clear first, so anything absent arrives as whatever was on the stack - the
         // symptom was a column of 30-digit numbers where the memory figures belong.
         "MemTotal:        1024000 kB\n"
         "MemFree:          512000 kB\n"
         "MemAvailable:     768000 kB\n"
         "Buffers:           10000 kB\n"
         "Cached:           120000 kB\n"
         "SwapCached:            0 kB\n"
         "Active:           300000 kB\n"
         "Inactive:         200000 kB\n"
         "SwapTotal:             0 kB\n"
         "SwapFree:              0 kB\n"
         "Shmem:                 0 kB\n"
         "SReclaimable:       4096 kB\n"
         "SUnreclaim:         2048 kB\n"
         "MemShared:             0 kB\n"
         "HighTotal:             0 kB\n"
         "HighFree:              0 kB\n"
         "LowTotal:        1024000 kB\n"
         "LowFree:          512000 kB\n"},
        {"/proc/uptime", "12345.67 98765.43\n"},
        {"/proc/version",
         "Linux version 6.1.0-e2 (e2@localhost) #1 SMP aarch64\n"},
        {"/proc/mounts", "/dev/root / ext4 rw,relatime 0 0\n"},
        // Files a status reader expects to find. Absent ones are not silently zero: the
        // reader either fails outright (iostat on /proc/stat) or computes from whatever
        // its struct held.
        {"/proc/stat",
         "cpu  100 0 100 10000 0 0 0 0 0 0\n"
         "cpu0 100 0 100 10000 0 0 0 0 0 0\n"
         "intr 0\nctxt 0\nbtime 1700000000\nprocesses 1\n"
         "procs_running 1\nprocs_blocked 0\n"},
        {"/proc/loadavg", "0.00 0.00 0.00 1/1 1\n"},
        {"/proc/sys/kernel/hostname", "localhost\n"},
        {"/proc/sys/kernel/osrelease", "6.1.0-e2\n"},
        {"/proc/self/mountinfo", "1 1 0:1 / / rw,relatime - ext4 /dev/root rw\n"},
        {"/proc/cpuinfo",
         "processor\t: 0\nBogoMIPS\t: 100.00\n"
         "CPU implementer\t: 0x41\nCPU architecture: 8\n"
         "CPU variant\t: 0x0\nCPU part\t: 0xd0c\nCPU revision\t: 1\n"},
        {"/proc/filesystems", "\tnodev\nsysfs\nproc\next4\ntmpfs\n"},
    };
    char dir[2048];
    (void)root;
    // Seeded into a writable directory, not into the root.
    //
    // The root is the app bundle on a device and is read-only, so creating <root>/proc cannot work
    // there - and the early return that used to be here hid that by seeding nothing at all. The
    // files are served from $TMPDIR/e2-proc instead, which host_path maps /proc onto.
    {
        const char *tmp = getenv("E2_PROC_DIR");
        if (tmp == NULL) tmp = guest_tmp_for_proc();
        if (tmp == NULL) return;
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
            fprintf(stderr, "e2: could not create %s\n", tmp);
            return;
        }
        snprintf(dir, sizeof(dir), "%s", tmp);
    }
    // /proc/self/fd must exist as a directory: ls stats the path before listing it, and a
    // directory that only materialises inside opendir is invisible to that.
    //
    // Under the writable proc directory, for the same reason as the files above: creating it under
    // <root> made this work on the build machine and fail on a device, where the root is the
    // read-only bundle. /proc/self/cmdline and /proc/self/status are synthesised per request, but
    // the fd directory is a real one the guest lists.
    {
        char p1[4096], p2[4096];
        snprintf(p1, sizeof(p1), "%.2000s/self", dir);
        snprintf(p2, sizeof(p2), "%.2000s/self/fd", dir);
        mkdir(p1, 0555);
        mkdir(p2, 0555);
    }
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char full[2048];
        // Under the writable proc directory now, with the "/proc" prefix stripped from the path.
        snprintf(full, sizeof(full), "%s%s", dir, files[i].path + 5);
        // Create the parent directories first. A file whose directory does not exist
        // makes fopen fail, and the failure was silent - /proc/sys/kernel/hostname was
        // added to the list and simply never appeared.
        {
            char parent[2048];
            snprintf(parent, sizeof(parent), "%s", full);
            char *slash = strrchr(parent, '/');
            if (slash != NULL) {
                *slash = '\0';
                for (char *q = parent + strlen(dir) + 1; *q != '\0'; q++) {
                    if (*q == '/') {
                        *q = '\0';
                        mkdir(parent, 0555);
                        *q = '/';
                    }
                }
                mkdir(parent, 0555);
            }
        }
        // Rewritten every run. Skipping existing files protected a guest's own output, but these
        // are synthetic files that belong to the harness - and a guest that wrote to /proc/version
        // once (a test did) left the old contents in place for every later run.
        if (access(full, F_OK) == 0) {
            chmod(full, 0600);   // undo the read-only bit so it can be replaced
        }
        FILE *f = fopen(full, "wb");
        if (f == NULL) {
            // Say so. A seed that quietly fails is indistinguishable from one that was
            // never needed, and /proc/sys/kernel/hostname was added to this list and
            // silently did not appear for exactly that reason.
            if (getenv("E2_TRACE_SEED"))
                fprintf(stderr, "[seed] failed: %s (%s)\n", full, strerror(errno));
            continue;
        }
        fputs(files[i].body, f);
        fclose(f);
        // Read-only, as /proc is. Writing to /proc/version fails on a real system, and leaving
        // these writable made `echo x > /proc/version` succeed - which the filesystem suite
        // caught the moment /proc started existing at all.
        chmod(full, 0444);
        if (getenv("E2_TRACE_SEED"))
            fprintf(stderr, "[seed] wrote %s\n", full);
    }
}

// --- processes -----------------------------------------------------------

// Returns the PT_INTERP path of an ELF image, or NULL for a static binary.
static const char *elf_interp(const uint8_t *img, size_t n) {
    if (n < sizeof(Elf64_Ehdr)) return NULL;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)img;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return NULL;
    if (eh->e_phoff == 0 || eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf64_Phdr) > n) return NULL;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(img + eh->e_phoff);
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_INTERP && ph[i].p_offset < n) {
            return (const char *)(img + ph[i].p_offset);
        }
    }
    return NULL;
}

// Builds the initial image in `m` exactly the way the Linux kernel does: the
// program at the low base, its interpreter above it, argv/envp/auxv on the new
// stack, and the entry point taken from the interpreter when there is one.
// Returns 0 on success, negative errno otherwise.
// 64 bytes per argument silently truncated anything longer - a long awk program, a
// long sed script, any command line past 63 characters. The limit was invisible
// until an awk program of 66 characters failed to parse.
// A single argument's limit. gcc and clang routinely emit command lines far longer than
// this - a large awk program is one string - and the previous 1024 silently truncated
// anything past it, which showed up as awk reporting a syntax error in a program that was
// never handed to it whole. qemu handles several kilobytes without complaint.
// Guest RAM. 1 MB was enough for the tests that existed when it was chosen, but a shell
// function recursing a thousand levels needs more - busybox sh keeps every frame on the
// guest stack, and at 1 MB it ran out around level 670 and stopped silently, while the
// same script under qemu (which gets a normal stack) finished.
#define E2_GUEST_RAM (16u << 20)
#define ARG_MAX 2048
// How many arguments are carried across an exec. Eight was enough for the tests that
// existed when it was chosen, not for a shell, which is free to pass more.
#define ARG_COUNT 32
// Resolve the program path inside the guest root, following symlinks there rather than
// in the host namespace. `/usr/bin/basename` is an absolute symlink to `/bin/busybox`;
// opened directly on the host that resolves to the host's /bin/busybox, which is a
// different architecture, so the load fails even though the guest copy is fine.
static void guest_program_path(const char *path, char *out, size_t outlen) {
    char cur[2048];
    snprintf(cur, sizeof(cur), "%s", path);
    for (int hop = 0; hop < 8; hop++) {
        char target[2048];
        ssize_t n = readlink(cur, target, sizeof(target) - 1);
        if (n <= 0) break;
        target[n] = '\0';
        if (target[0] == '/') {
            char mapped[2048];
            host_path(mapped, sizeof(mapped), target);
            snprintf(cur, sizeof(cur), "%s", mapped);
        } else {
            char *slash = strrchr(cur, '/');
            if (slash != NULL) {
                *slash = '\0';
                // Build into a buffer the compiler can reason about: cur is 2048 and
                // target is 2048, so the join needs both plus a separator.
                char joined[2 * 2048 + 2];
                snprintf(joined, sizeof(joined), "%s/%s", cur, target);
                if (strlen(joined) < sizeof(cur)) snprintf(cur, sizeof(cur), "%s", joined);
            }
        }
    }
    snprintf(out, outlen, "%s", cur);
}

static int start_image(e2_machine *m, const char *path, char args[][ARG_MAX], int nargs,
                       char envs[][ARG_MAX], int nenv) {
    // /proc/self/cmdline reports argv[0], which is the applet name for busybox and
    // the program name otherwise.
    // /proc/self/cmdline is the whole argv, NUL separated and NUL terminated - some
    // tools read past the first entry, so storing only argv[0] would look plausible
    // and be wrong.
    {
        size_t off = 0;
        if (nargs > 0) {
            for (int i = 0; i < nargs && off + 1 < sizeof(g_cur_cmdline); i++) {
                const size_t n = strlen(args[i]);
                if (off + n + 1 >= sizeof(g_cur_cmdline)) break;
                memcpy(g_cur_cmdline + off, args[i], n);
                off += n;
                g_cur_cmdline[off++] = '\0';
            }
        } else {
            const char *base = strrchr(path, '/');
            const char *nm = base ? base + 1 : path;
            const size_t n = strlen(nm);
            memcpy(g_cur_cmdline, nm, n < sizeof(g_cur_cmdline) - 1 ? n : sizeof(g_cur_cmdline) - 1);
            off = n < sizeof(g_cur_cmdline) - 1 ? n : sizeof(g_cur_cmdline) - 1;
            g_cur_cmdline[off++] = '\0';
        }
        g_cur_cmdline_len = off;
    }
    size_t size = 0;
    char prog[2048];
    guest_program_path(path, prog, sizeof(prog));
    uint8_t *img = load_file(prog, &size);
    if (img == NULL) return -2;   // ENOENT

    e2_memory_destroy(&m->mem);
    e2_machine_init(m, 0, E2_GUEST_RAM);

    // Strip the guest root: /proc/self/exe must report the path the guest sees, not the
    // host path the harness loaded from.
    {
        const size_t rl = strlen(ROOT);
        const char *gp = path;
        if (rl > 0 && strncmp(path, ROOT, rl) == 0) {
            gp = path + rl;
            if (*gp == '\0') gp = "/";
        }
        snprintf(g_exe_path, sizeof(g_exe_path), "%s", gp);
    }
    const char *interp_path = elf_interp(img, size);
    e2_loaded_image app = {0}, ld = {0};
    e2_load_result r;
    uint64_t entry;
    if (interp_path != NULL) {
        char host[2048];
        host_path(host, sizeof(host), interp_path);
        size_t ld_size = 0;
        uint8_t *ld_img = load_file(host, &ld_size);
        if (ld_img == NULL) { free(img); return -2; }
        r = e2_load_elf_at(m, img, size, 0x400000ULL, &app);
        if (r != E2_LOAD_OK) { free(img); free(ld_img); return -8; }
        if (getenv("E2_TRACE_LOAD"))
            fprintf(stderr, "[load] app ok bias=0x%llx entry=0x%llx ld_size=%zu\n",
                    (unsigned long long)app.load_bias, (unsigned long long)app.entry, ld_size);
        r = e2_load_elf_at(m, ld_img, ld_size, 0x400000810000ULL, &ld);
        free(ld_img);
        if (getenv("E2_TRACE_LOAD"))
            fprintf(stderr, "[load] ld result=%s bias=0x%llx entry=0x%llx\n",
                    e2_load_result_name(r), (unsigned long long)ld.load_bias,
                    (unsigned long long)ld.entry);
        if (r != E2_LOAD_OK) { free(img); return -8; }
        entry = ld.entry;
    } else {
        r = e2_load_elf_full(m, img, size, true, &app);
        if (r != E2_LOAD_OK) { free(img); return -8; }
        entry = app.entry;
    }
    free(img);
    if (getenv("E2_TRACE_LOAD"))
        fprintf(stderr, "[load] interp=%s app_entry=0x%llx app_bias=0x%llx ld_entry=0x%llx ld_bias=0x%llx entry=0x%llx\n",
                interp_path ? interp_path : "-", (unsigned long long)app.entry,
                (unsigned long long)app.load_bias, (unsigned long long)ld.entry,
                (unsigned long long)ld.load_bias, (unsigned long long)entry);

    // The pointer arrays and the string area both have to match the argument limits.
    // They were sized 16 and 2048 when args held eight entries of 1024, so raising those
    // without raising these just moved the truncation: a command with thirty arguments
    // reached the guest with fourteen.
    // The string area is sized from what has to go in it, rather than being a fixed two
    // kilobytes. It was fixed, and an awk command line with a long script plus the environment
    // wrote past the end of it without anything noticing - the check below turned that silent
    // overflow into a refusal, which is how it was found.
    uint64_t need = 0;
    for (int i = 0; i < nargs; i++) need += strlen(args[i]) + 1;
    for (int i = 0; i < nenv; i++) need += strlen(envs[i]) + 1;
    need = (need + 16) & ~(uint64_t)15;
    if (need > (64ULL << 10)) {
        fprintf(stderr, "e2: the command line and environment need %llu bytes, more than the "
                        "guest stack allows\n", (unsigned long long)need);
        return -2;
    }
    const uint64_t top = m->cpu.sp - 64, strs = top - need, cur_start = strs;
    uint64_t cur = cur_start;
    uint64_t argp[ARG_COUNT + 1], envp[65];
    // Strings are packed back to back, as a real kernel does. Padding each one
    // to 16 bytes changes their addresses, and an aligned address takes a
    // different branch inside musl's word-at-a-time strlen - which shows up as
    // a divergence in any trace comparison and is purely an artifact.
    // Bounded. The string area is a fixed two kilobytes just below the pointer array, and the
    // loop wrote into it without checking - so a command long enough to fill it ran past the end
    // into whatever the stack held next. run_linux passes the whole command line as one argument,
    // so this was reachable by pasting something long rather than by doing anything unusual.
    for (int i = 0; i < nargs; i++) {
        size_t l = strlen(args[i]) + 1;
        if (cur + l > top) {
            fprintf(stderr, "e2: the command line is too long for the guest stack "
                            "(%d argument(s), %llu bytes)\n", nargs,
                    (unsigned long long)(cur - cur_start));
            return -2;
        }
        e2_memory_write(&m->mem, cur, args[i], l);
        argp[i] = cur;
        cur += l;
    }
    for (int i = 0; i < nenv; i++) {
        size_t l = strlen(envs[i]) + 1;
        if (cur + l > top) {
            fprintf(stderr, "e2: the environment is too long for the guest stack\n");
            return -2;
        }
        e2_memory_write(&m->mem, cur, envs[i], l);
        envp[i] = cur;
        cur += l;
    }
    // AT_RANDOM must point at 16 readable bytes. musl takes the stack canary
    // and the pointer guard from it; leaving the entry out means a zero canary,
    // which still "works" and is exactly the kind of silent difference that is
    // impossible to see later.
    uint64_t rnd = cur;
    {
        static const unsigned char seed[16] = {
            0x9e, 0x37, 0x79, 0xb9, 0x7f, 0x4a, 0x7c, 0x15,
            0x5a, 0x2f, 0xe4, 0x68, 0x3d, 0x2c, 0x0e, 0x61,
        };
        e2_memory_write(&m->mem, rnd, seed, sizeof(seed));
        cur += 16;
    }
    // Room for both pointer arrays plus the NULL terminators and padding. A fixed 512 was
    // enough for 16 + 16 entries; with 33 + 65 it is not, and the overflow lands on the
    // strings just above.
    uint64_t sp = (strs - ((ARG_COUNT + 66) * 8 + 512)) & ~15ULL;
    // AT_* come from <elf.h>.
    // Sized to what can actually be written: argc + argv + env + the two terminators + auxv.
    uint64_t st[80];
    if (1 + nargs + 1 + nenv + 1 + 40 > 80) {
        fprintf(stderr, "e2: too many arguments or environment entries (%d/%d)\n", nargs, nenv);
        return -2;
    }
    int k = 0;
    uint64_t plat = 0;
    {
        static const char name[] = "aarch64";
        plat = sp + (uint64_t)(k * 8) + 64;   /* after the vector, before argp strings */
        e2_memory_write(&m->mem, plat, name, sizeof(name));
    }
    st[k++] = (uint64_t)nargs;
    for (int i = 0; i < nargs; i++) st[k++] = argp[i];
    st[k++] = 0;
    for (int i = 0; i < nenv; i++) st[k++] = envp[i];
    st[k++] = 0;
    // qemu-user's order, which the loader walks rather than indexes: musl scans the panel
    // looking for AT_PAGESZ and stops at the first one it meets, so a different position
    // changes how many iterations happen. Order carries no meaning to a reader of auxv, but
    // it decides whether a trace taken here lines up with qemu's.
    st[k++] = AT_PHDR;   st[k++] = app.phdr_addr;
    st[k++] = AT_PHENT;  st[k++] = app.phentsize;
    st[k++] = AT_PHNUM;  st[k++] = app.phnum;
    st[k++] = AT_PAGESZ; st[k++] = 4096;
    st[k++] = AT_BASE;   st[k++] = ld.entry ? ld.load_bias : 0;
    st[k++] = AT_ENTRY;  st[k++] = app.entry;
    st[k++] = AT_EXECFN; st[k++] = argp[0];
    // The rest of the standard set. A program that reads one of these and finds
    // it absent gets zero, which may mean "no capability" - but it may also mean
    // "unknown", and the two lead to different paths.
    st[k++] = AT_HWCAP;   st[k++] = 0;
    st[k++] = AT_HWCAP2;  st[k++] = 0;
    st[k++] = AT_UID;     st[k++] = 0;
    st[k++] = AT_EUID;    st[k++] = 0;
    st[k++] = AT_GID;     st[k++] = 0;
    st[k++] = AT_EGID;    st[k++] = 0;
    st[k++] = AT_SECURE;  st[k++] = 0;
    st[k++] = AT_CLKTCK;  st[k++] = 100;
    st[k++] = AT_FLAGS;   st[k++] = 0;
    st[k++] = AT_RANDOM;  st[k++] = rnd;
    // qemu-user also passes these two. Neither changes behaviour on its own, but the number
    // of entries decides how many times musl's _dlstart walks the panel, and a different
    // count makes an instruction trace taken here incomparable with qemu's from that point.
    st[k++] = AT_PLATFORM;     st[k++] = plat;
    st[k++] = AT_MINSIGSTKSZ;  st[k++] = 8192;
    st[k++] = AT_NULL;    st[k++] = 0;
    e2_memory_write(&m->mem, sp, st, (size_t)k * 8);
    m->cpu.sp = sp;
    m->cpu.pc = entry;
    return 0;
}

typedef struct {
    procctx pc;   // must stay first: file ops cast ctx to procctx
    e2_machine m;
    int pid, ppid;
    int alive;
    int exit_status;
    /// Signal that killed this process, or 0 when it exited normally. A child killed by a
    /// signal must report WIFSIGNALED - the number in the low seven bits - rather than
    /// (128+sig)<<8, because a shell reads that to print "Terminated" and to set $? to 143.
    int killed_by;
    int stopped;
    int used;
    /// Set while this process is on the run_proc call stack. pump_children_for_tab
    /// must skip such a process: a three-stage pipeline blocks as
    /// tail -> pump -> sort -> pump -> tail, and re-entering tail while it is
    /// suspended inside its own read corrupts its state. `head -3` never showed the
    /// problem because it stops reading early and so never needs the third level.
    int running;
    /// Non-zero when this entry is a thread: it shares its owner's memory and file table
    /// rather than owning its own. The interpreter is single-threaded, so threads take turns;
    /// what they share is real, what runs them is a scheduler.
    int thread_of;
    /// Set while this thread is parked in FUTEX_WAIT. `futex_addr` is where it is waiting and
    /// `futex_val` is the word it saw; the scheduler skips it until the word changes or a
    /// wake names it, which is what stops a join() from spinning through its whole budget.
    uint64_t futex_addr;
    uint64_t futex_val;
    int futex_waiting;
    /// CLONE_CHILD_CLEARTID: the address the kernel zeroes and wakes when this thread ends. musl's
    /// pthread_join waits on that word for the thread's tid to become 0, so without it a join waits forever
    /// even though the thread has finished.
    uint64_t clear_child_tid;
} proc_t;
static proc_t procs[E2_MAX_PROCS];
static int g_next_pid = 2;
// Shared with debug builds of the memory layer that need the faulting pc.
// Also publish sp, so a debug build can express a stack watch as an offset from
// the current frame rather than an absolute address. Absolute addresses move
// between runs, which made several stack investigations report a write in one
// run and nothing in the next for the very same logical slot.
// One counter across all processes. Per-process instruction counts cannot order
// events that happen in different processes, which is exactly what pipeline and
// scheduling questions need.
unsigned long long g_global_step;
int g_dbg_pid;
extern unsigned long long g_dbg_last_syscall;
static const char *g_self_path = NULL;

static int proc_slot(void) {
    for (int i = 1; i < E2_MAX_PROCS; i++) if (!procs[i].used) return i;
    return -1;
}
// fork copies the descriptor table; dup() gives the child independent closes
// while pipe data stays shared, which is what the shell needs.
static void fd_table_copy(int dst, int src) {
    for (int i = 0; i < 256; i++) {
        // A destination slot that is still in use holds a reference. Overwriting it
        // without releasing that reference pushes the host descriptor's count above
        // what it should be, and host_close_if_done then never closes it - the reader
        // of that pipe gets an end with no writer rather than an EOF.
        if (g_fds[dst][i].used) {
            host_unref(g_fds[dst][i].host);
            host_close_if_done(g_fds[dst][i].host);
            g_fds[dst][i].used = 0;
            g_fds[dst][i].host = -1;
        }
        if (g_dirs[dst][i]) { closedir((DIR *)g_dirs[dst][i]); g_dirs[dst][i] = NULL; }
        g_cloexec[dst][i] = g_cloexec[src][i];
        if (g_fds[src][i].used) {
            g_fds[dst][i].used = 1;
            g_fds[dst][i].host = g_fds[src][i].host;
            host_ref(g_fds[dst][i].host);
        } else {
            g_fds[dst][i].used = 0;
            g_fds[dst][i].host = -1;
        }
    }
}

static int run_proc(int idx);

// A process's descriptors are released when it exits; without this the write
// end of a pipe stays referenced forever and its reader never sees EOF.
static void fd_table_release(int tab) {
    for (int i = 0; i < 256; i++) {
        if (!g_fds[tab][i].used) continue;
        host_unref(g_fds[tab][i].host);
        host_close_if_done(g_fds[tab][i].host);
        g_fds[tab][i].used = 0;
        g_fds[tab][i].host = -1;
        g_cloexec[tab][i] = 0;
        if (g_dirs[tab][i]) { closedir((DIR *)g_dirs[tab][i]); g_dirs[tab][i] = NULL; }
    }
}

static void p_exit(void *ctx, int status) {
    proc_t *p = ctx;
    // A thread shares its owner's descriptor table (`thread_of` is set). Releasing it on thread exit
    // closed the process's own descriptors: right after a worker finished, writes to fd 1 returned
    // EBADF and the interpreter exited 120 with no output. Only the process releases the table.
    if (p->thread_of == 0) {
        fd_table_release(p->pc.fdtab);
    }
    p->alive = 0;
    trace_flush();
    p->exit_status = status;
}

static long p_thread(void *ctx, const e2_machine *parent, uint64_t pc, uint64_t sp,
                     uint64_t tls, uint64_t ptid, uint64_t ctid, uint64_t flags) {
    // Gated and kept: this line is what showed the thread being created at all, back when the
    // assumption was that it was created and merely never scheduled.
    if (getenv("E2_TRACE_THREAD")) {
        // All six arguments, because "x4 is the tls" is an assumption worth checking: if the real thread
        // structure sits at an offset that matches another register instead, the argument order is off.
        fprintf(stderr, "[clone] pc=0x%llx sp=0x%llx tls=0x%llx flags=0x%llx "
                        "ptid=0x%llx ctid=0x%llx | stack+0x4000=0x%llx\n",
                (unsigned long long)pc, (unsigned long long)sp,
                (unsigned long long)tls, (unsigned long long)flags,
                (unsigned long long)ptid, (unsigned long long)ctid,
                (unsigned long long)(sp + 0x4000));
    }
    proc_t *self = ctx;
    const int slot = proc_slot();
    if (slot < 0) return -11;   // EAGAIN: no free slot
    proc_t *t = &procs[slot];

    // The memory STRUCT is copied, not the memory: each region's `host` already points at a
    // buffer, so both sides keep writing the same bytes. Regions mapped after this point are
    // refreshed from the owner at each scheduling turn, below.
    t->m = *parent;
    // The region descriptors were copied, not the buffers: the thread's `host` pointers are the parent's
    // allocations. Leaving owns_host set meant destroying the thread's machine (at the next run's reset) freed
    // the parent's memory too, and the host aborted with "pointer being freed was not allocated" in the test
    // after a thread test. Only the owner frees.
    for (unsigned r = 0; r < t->m.mem.count; r++) {
        t->m.mem.regions[r].owns_host = 0;
    }
    t->m.cpu.pc = pc;
    t->m.cpu.sp = sp;
    t->m.cpu.x[0] = 0;          // the new thread sees clone() return 0
    t->m.cpu.x[30] = 0;
    // The thread pointer. musl's pthread_create passes its TLS block here and the child's first
    // errno or stack-protector access reads through it; leaving it inherited from the creator
    // gives the new thread the parent's TLS, which is worse than none.
    t->m.cpu.tpidr_el0 = tls;
    t->m.ctx.reason = NULL;
    t->m.ctx.fault_addr = 0;

    t->pc.fdtab = self->pc.fdtab;              // threads share the file table
    snprintf(t->pc.cwd, sizeof(t->pc.cwd), "%s", self->pc.cwd);
    t->pid = g_next_pid++;
    // Not the creator's pid: wait4 reaps children, and a thread must never be reaped by it.
    t->ppid = -1;
    t->thread_of = self->pc.fdtab + 1;
    t->alive = 1;
    t->used = 1;
    t->exit_status = 0;

    // The tid writes the kernel owes. musl's pthread_create asks for both and then waits for the
    // child to signal readiness; without them it waits forever, which is exactly what
    // threading.Thread().start() did - one line of output and then nothing.
    const int32_t tid = (int32_t)t->pid;
    if ((flags & 0x00200000ULL) && ptid != 0) {          // CLONE_PARENT_SETTID
        e2_memory_write(&self->m.mem, ptid, &tid, sizeof(tid));
    }
    if ((flags & 0x00100000ULL) && ctid != 0) {          // CLONE_CHILD_SETTID
        e2_memory_write(&t->m.mem, ctid, &tid, sizeof(tid));
    }
    if ((flags & 0x00200000ULL) && ctid != 0) {          // CLONE_CHILD_CLEARTID
        t->clear_child_tid = ctid;
    }
    return t->pid;
}

static long p_futex_wait(void *ctx, uint64_t addr, uint64_t val, int *yield) {
    proc_t *self = ctx;
    *yield = 0;
    // The main thread can wait too, and in practice it is the one that does: join() is the
    // main thread parking until a worker finishes. Not blocking it spun through 92,000 futex
    // calls in sixty million instructions and never let the worker run.
    {
        const char *thr = getenv("E2_THREADS");
        if (thr != NULL && strcmp(thr, "0") == 0) {
            return 0;
        }
    }
    uint32_t word = 0;
    if (e2_memory_read(&self->m.mem, addr, &word, 4) != 0) {
        return -14;   // EFAULT
    }
    if (word != (uint32_t)val) {
        return -11;   // EAGAIN: it changed between the test and the wait
    }
    self->futex_addr = addr;
    self->futex_val = val;
    self->futex_waiting = 1;
    // Run the threads that could set this word before yielding. Yielding alone does nothing:
    // run_proc returns, the scheduler calls it again for the same process, the wait parks again,
    // and the thread that is supposed to wake it never runs.
    pump_children_for_tab(self->pc.fdtab);
    // End this turn so the scheduler can run somebody who can make progress.
    g_proc_budget = 0;
    *yield = 1;
    return 0;
}

static long p_futex_wake(void *ctx, uint64_t addr, uint64_t count) {
    (void)ctx;
    long woken = 0;
    for (int i = 1; i < E2_MAX_PROCS && (uint64_t)woken < count; i++) {
        proc_t *t = &procs[i];
        if (!t->used || !t->alive || !t->futex_waiting) continue;
        if (t->futex_addr != addr) continue;
        t->futex_waiting = 0;
        woken++;
    }
    return woken;
}

// The stack a vfork-style child must run on, or 0 to keep the parent's. Set by p_fork's caller through the
// clone handler; a plain fork leaves it 0.
static uint64_t g_vfork_stack = 0;
static long p_vfork(void *ctx, const e2_machine *parent, uint64_t stack);
static long p_fork(void *ctx, const e2_machine *parent) {
    proc_t *self = ctx;
    const int slot = proc_slot();
    if (slot < 0) return -12;
    proc_t *c = &procs[slot];
    if (e2_machine_clone(parent, &c->m) != 0) return -12;
    c->pc.fdtab = slot;
    if (getenv("E2_TRACE_FDTAB"))
        fprintf(stderr, "[forktab] child=%d slot=%d parent=%d parenttab=%d\n",
                c->pid, slot, self->pid, self->pc.fdtab);
    fd_table_copy(slot, self->pc.fdtab);
    c->pid = g_next_pid++;
    c->ppid = self->pid;
    // A child inherits the working directory; without this every forked command
    // started at / and relative paths resolved to the wrong place.
    snprintf(c->pc.cwd, sizeof(c->pc.cwd), "%s", self->pc.cwd);
    c->alive = 1;
    c->used = 1;
    c->exit_status = 0;
    // The child's fork() returns 0; the parent's return value is written by the
    // syscall layer after this callback returns.
    c->m.cpu.x[0] = 0;
    // CLONE_VFORK: the child runs on the stack it was given, which is where the caller pushed the function
    // and argument it expects the child to pop. Without this the child reads the parent's stack instead.
    if (g_vfork_stack != 0) c->m.cpu.sp = g_vfork_stack;
    if (getenv("E2_TRACE_PROC"))
        fprintf(stderr, "[fork] parent=%d child=%d pc=0x%llx sp=0x%llx regions=%u\n",
                self->pid, c->pid, (unsigned long long)c->m.cpu.pc,
                (unsigned long long)c->m.cpu.sp, c->m.mem.count);
    return c->pid;
}

// The same as fork, but the child is put on `stack` - which is where a vfork caller has pushed the function
// and argument it expects the child to pop.
static long p_vfork(void *ctx, const e2_machine *parent, uint64_t stack) {
    g_vfork_stack = stack;
    const long r = p_fork(ctx, parent);
    g_vfork_stack = 0;
    return r;
}

// Build a fresh address space for `path` and lay out argv/envp from the OLD
// machine's memory, which is about to be discarded.
static int p_execve(void *ctx, e2_machine *m, const char *path, uint64_t argv,
                    uint64_t envp) {
    // Automatic, not static: run_proc nests, so a static buffer would be shared with
    // every subshell currently on the stack and they would overwrite each other. That is
    // exactly what happened when this was made static to avoid a large stack frame -
    // seq inside a subshell started reporting usage errors.
    char args[ARG_COUNT][ARG_MAX]; int nargs = 0;
    // The loop runs one past the array size so that hitting the limit is distinguishable from
    // reaching the terminator. It used to stop at ARG_COUNT, so a program exec'd with more
    // arguments was silently given the first ARG_COUNT and no indication that the rest existed.
    for (int i = 0; i <= ARG_COUNT; i++) {
        uint64_t ptr = 0;
        if (e2_memory_read(&m->mem, argv + (uint64_t)i * 8, &ptr, 8) != 0) break;
        if (ptr == 0) break;
        if (i == ARG_COUNT) {
            fprintf(stderr, "e2: exec was given more than %d arguments\n", ARG_COUNT);
            return -7;   // E2_E2BIG
        }
        if (e2_memory_read(&m->mem, ptr, args[nargs], sizeof(args[0])) != 0) break;
        // An argument longer than the buffer is refused rather than silently shortened: the
        // read stops at the limit without a terminator, and the program would then be started with
        // a different string from the one it was given - a truncated path is a path to somewhere
        // else.
        if (args[nargs][sizeof(args[0]) - 1] != '\0' && strlen(args[nargs]) >= sizeof(args[0]) - 1) {
            fprintf(stderr, "e2: an exec argument is longer than %zu bytes\n", sizeof(args[0]) - 1);
            return -7;   // E2_E2BIG
        }
        nargs++;
    }
    // Same class of limit as ARG_MAX: 96 bytes per variable and eight variables
    // silently truncated a long PATH or dropped anything beyond the eighth.
    // Bounded by the array, not by a separate guess. The loop ran to 256 while the array held 64,
    // so a program exec'd with more than sixty-four environment variables wrote past the end of
    // it - a stack overflow reachable by `env -i A=1 B=2 ... prog`.
    char envs[64][ARG_MAX]; int nenv = 0;
    for (int i = 0; i < 256; i++) {
        uint64_t ptr = 0;
        if (e2_memory_read(&m->mem, envp + (uint64_t)i * 8, &ptr, 8) != 0 || ptr == 0) break;
        if (nenv >= 64) {
            fprintf(stderr, "e2: exec was given more than 64 environment variables\n");
            return -7;   // E2_E2BIG
        }
        if (e2_memory_read(&m->mem, ptr, envs[nenv], sizeof(envs[0])) != 0) break;
        if (strlen(envs[nenv]) >= sizeof(envs[0]) - 1) {
            fprintf(stderr, "e2: an environment variable is longer than %zu bytes\n",
                    sizeof(envs[0]) - 1);
            return -7;
        }
        nenv++;
    }

    // The guest's own /bin/busybox is dynamically linked and now loadable, so
    // resolve the real path first and fall back to the running binary only if
    // it is missing.
    char host[2048]; host_path(host, sizeof(host), path);
    // Prefer the image we are already running: it is the one whose behaviour the
    // backend has been verified against, and mixing in a dynamically linked
    // applet makes child failures harder to attribute.
    // argv[0] decides how a program finds itself: busybox dispatches on the basename, but
    // CPython derives sys.path from the path in argv[0], and given a bare name it searches
    // PATH and may conclude the executable is unknown. So busybox gets the basename and
    // everything else gets the path it was started with.
    const char *arg0_base = strrchr(path, '/');
    const bool is_busybox = arg0_base != NULL && strncmp(arg0_base + 1, "busybox", 7) == 0;
    char arg0[2048];
    snprintf(arg0, sizeof(arg0), "%s", (is_busybox && arg0_base) ? arg0_base + 1 : path);
    // Fall back to the image we are already running only when the requested path is not a
    // readable file here - that is what makes exec'ing a guest symlink work. Doing it
    // unconditionally meant every exec loaded the *initial* image: run_linux on python3
    // then `subprocess.run(["/bin/busybox", ...])` re-loaded CPython instead of busybox, and
    // busybox was never anywhere in the picture.
    // A missing file is missing.
    //
    // This used to fall back to the running image whenever the path did not exist, so
    // execve("/usr/bin/absent") re-executed the interpreter that was already running, with the
    // absent path as argv[0]. Python then tried to run a file of that name, found nothing, and
    // exited 0 - a failed exec that looked like a successful one and printed nothing, including
    // whatever the caller wrote after catching the error it should have received.
    //
    // What the fallback was for - exec'ing a guest symlink whose target is the running binary -
    // is handled by resolving the guest path first, which host_path does.
    {
        FILE *probe = fopen(host, "rb");
        if (probe == NULL) {
            return -2;   // ENOENT, as the guest expects
        }
        fclose(probe);
    }
    if (nargs == 0) {
        snprintf(args[0], sizeof(args[0]), "%s", arg0);
        nargs = 1;
    } else if (!is_busybox) {
        // The caller filled argv[0] with the basename, which busybox needs but CPython
        // does not: it derives sys.path from this string, and a bare name makes it fall
        // back to searching PATH and to treating the executable directory as unknown.
        snprintf(args[0], sizeof(args[0]), "%s", arg0);
    }

    if (getenv("E2_TRACE_EXEC")) {
        fprintf(stderr, "[exec] path=\"%s\" host=\"%s\" nargs=%d\n", path, host, nargs);
        for (int z = 0; z < nargs && z < 4; z++) {
            fprintf(stderr, "[exec]   arg%d = \"%s\"\n", z, args[z]);
        }
    }
    // execve closes FD_CLOEXEC descriptors before the new image starts.
    {
        const int tab = ((const procctx *)ctx)->fdtab;
        for (int i = 0; i < 256; i++) {
            if (!g_fds[tab][i].used || !g_cloexec[tab][i]) continue;
            host_unref(g_fds[tab][i].host);
            host_close_if_done(g_fds[tab][i].host);
            g_fds[tab][i].used = 0;
            g_fds[tab][i].host = -1;
            g_cloexec[tab][i] = 0;
        }
    }
    return start_image(m, host, args, nargs, envs, nenv);
}

/// Terminates the writer when its reader has gone.
///
/// Only EPIPE is treated as fatal. A real SIGPIPE can be caught or ignored, but
/// nothing in this rootfs does that, and hanging forever is far worse than
/// being wrong about the rare handler case.
static void note_write_error(int tab, int err) {
    if (err != EPIPE) return;
    for (int i = 0; i < E2_MAX_PROCS; i++) {
        if (!procs[i].used || procs[i].pc.fdtab != tab) continue;
        if (!procs[i].alive) return;
        procs[i].alive = 0;
        procs[i].exit_status = 141;  // 128 + SIGPIPE
        return;
    }
}

/// Runs the processes that could make progress on `tab`'s pipe, returning how
/// many ran.
///
/// Called from fs_read when a pipe has no data. It deliberately runs *peers*,
/// not just children: in `ls | wc -l` the reader has no children of its own, and
/// returning "none to run" there means reporting end-of-file on a pipe that the
/// sibling is about to write to.
// Every live process, with its pc and how far it has got. A thread that never ends and a parent
// waiting for it look the same from outside; this tells them apart and says where the thread is.
static unsigned watchdog_region_count(void) {
    for (int i = 0; i < E2_MAX_PROCS; i++) {
        if (procs[i].used && procs[i].alive) return procs[i].m.mem.count;
    }
    return 0;
}

static void watchdog_dump_procs(void) {
    // Every mapping, so an address below the app's base can be named rather than guessed at.
    for (int i = 0; i < E2_MAX_PROCS; i++) {
        const proc_t *q = &procs[i];
        if (!q->used || !q->alive) continue;
        fprintf(stderr, "[watchdog] proc %d has %u mappings\n", q->pid, q->m.mem.count);
        for (unsigned r = 0; r < q->m.mem.count; r++) {
            fprintf(stderr, "[map] p%d [%u] base=0x%llx size=0x%llx prot=%d\n", q->pid, r,
                    (unsigned long long)q->m.mem.regions[r].base,
                    (unsigned long long)q->m.mem.regions[r].size,
                    q->m.mem.regions[r].prot);
        }
    }
    for (int i = 0; i < E2_MAX_PROCS; i++) {
        const proc_t *q = &procs[i];
        if (!q->used || !q->alive) continue;
        fprintf(stderr, "[watchdog] proc %d pc=0x%llx insn=%llu regions=%u%s%s\n",
                q->pid, (unsigned long long)q->m.cpu.pc,
                (unsigned long long)q->m.instructions, q->m.mem.count,
                q->futex_waiting ? " parked-futex" : "",
                q->thread_of ? " thread" : "");
    }
}

static int pump_children_for_tab(int tab) {
    int ran = 0;
    for (int i = 0; i < E2_MAX_PROCS; i++) {
        proc_t *c = &procs[i];
        if (!c->used || !c->alive) continue;
        // Not "anything sharing our file table": a thread shares it by definition, and skipping
        // on that basis meant a thread was never run at all. The parent parked on a futex,
        // nothing else was eligible, and the thread sat there with a machine copied from its
        // parent and an instruction count to match - which made the watchdog look like a thread
        // spinning for forty-six million instructions. Re-entry is prevented by `running` below.
        (void)tab;
        if (c->running) continue;           // already on the stack - do not re-enter
        if (c->futex_waiting) {
            // Parked in FUTEX_WAIT. If the word it was waiting on has changed, or cannot be
            // read any more, wake it - a missed wakeup would strand the thread forever.
            uint32_t word = 0;
            if (e2_memory_read(&c->m.mem, c->futex_addr, &word, 4) == 0 &&
                word == (uint32_t)c->futex_val) {
                continue;
            }
            c->futex_waiting = 0;
        }
        // run_proc here is nested inside the caller's own run_proc. Saving and
        // restoring the budget keeps the outer process bounded: resetting it to
        // -1 after the inner run left the caller unbounded, and preemption then
        // landed wherever it liked.
        const long outer_budget = g_proc_budget;
        g_proc_budget = proc_quantum();
        const uint64_t before = c->m.instructions;
        run_proc(i);
        g_proc_budget = outer_budget;
        // Counted only if it actually ran something. A child that yields immediately - which a
        // thread does on its first futex - leaves the counter where it was, and counting it
        // anyway tells the caller "somebody made progress, try again", which is an infinite
        // loop in the caller with no instructions in it and no ceiling that can see it.
        if (c->m.instructions != before) {
            ran++;
        }
    }
    return ran;
}

static long p_wait4(void *ctx, int pid, uint64_t status_ptr, int options) {
    (void)options;
    g_wait_calls++;
    proc_t *self = ctx;
    for (int i = 1; i < E2_MAX_PROCS; i++) {
        proc_t *c = &procs[i];
        if (!c->used || c->ppid != self->pid) continue;
        if (pid > 0 && c->pid != pid) continue;
        // Round-robin until this child exits. Running it for one quantum and
        // then reaping would reap a live process; running it to completion
        // starves its siblings, and a producer that never finishes on its own
        // then keeps the consumer from ever running - `yes | head -1` hangs
        // exactly that way.
        while (c->alive) {
            const long saved_budget = g_proc_budget;
            g_proc_budget = proc_quantum();
            run_proc(i);
            g_proc_budget = saved_budget;
            for (int j = 1; j < 16; j++) {
                if (j == i) continue;
                proc_t *other = &procs[j];
                if (!other->used || !other->alive || other->ppid != self->pid) continue;
                const long saved_budget2 = g_proc_budget;
                g_proc_budget = proc_quantum();
                run_proc(j);
                g_proc_budget = saved_budget2;
            }
        }
        const uint32_t status = e2_wait_status_encode(c->exit_status, c->killed_by);
        uint8_t *dst = e2_memory_host_ptr(&self->m.mem, status_ptr, 4, E2_PROT_WRITE);
        if (dst) memcpy(dst, &status, 4);
        if (getenv("E2_TRACE_WAIT"))
            fprintf(stderr, "[wait] child=%d status=%d instr=%ld\n", c->pid, c->exit_status,
                    (long)c->m.instructions);
        g_wait_ok++;
        const int reaped = c->pid;

        if (getenv("E2_TRACE_WAITSUM"))
            fprintf(stderr, "[waitsum] reaped=%d requested=%d status=%d\n", reaped, pid, (int)status);
        // p_exit already released this table when the child died, so releasing it
        // again here is a second pass over slots that are already clear. Harmless
        // today, but it makes the release count wrong and would become a double
        // release the moment fd_table_release stops being idempotent.
        e2_memory_destroy(&c->m.mem);
        memset(c, 0, sizeof(*c));
        return reaped;
    }
    g_wait_echild++;
    return -10;   // ECHILD
}

static int g_fault = 0;
static char g_reason[512];

// --- shadow call stack ------------------------------------------------------
struct shadow_frame { uint64_t call_pc, ret_pc, x0; };
static struct shadow_frame g_shadow[48];
static int g_shadow_n;
static bool g_shadow_on;

static void dump_shadow(const char *why) {
    if (g_shadow_n == 0) {
        fprintf(stderr, "[stack] empty (%s)\n", why);
        return;
    }
    fprintf(stderr, "[stack] %d frames at %s (outermost first):\n", g_shadow_n, why);
    for (int i = 0; i < g_shadow_n; i++) {
        fprintf(stderr, "   #%-2d caller=0x%llx ret=0x%llx x0_at_entry=0x%llx\n",
                i, (unsigned long long)g_shadow[i].call_pc,
                (unsigned long long)g_shadow[i].ret_pc,
                (unsigned long long)g_shadow[i].x0);
    }
}

// Trace capture state lives at file scope so the exit path can flush a
// partial recording. Making it depend on reaching an exact length meant a
// run shorter than the requested limit printed nothing at all.
// The trace is sized from E2_TRACE_PCS_MAX (default 65536). Fixed at 64K it could only cover
// the first sixty-five thousand instructions after the chosen start address, and a divergence
// that shows up later than that is invisible - which is exactly where this one lives.
static uint64_t *g_trace_buf = NULL;
static long g_trace_cap = 0;
static long g_trace_n = 0;
static int g_trace_recording = 0;

static void trace_ensure(void) {
    if (g_trace_buf != NULL) return;
    long cap = 65536;
    const char *env = getenv("E2_TRACE_PCS_MAX");
    if (env != NULL) {
        const long want = strtol(env, NULL, 0);
        if (want > 0) cap = want;
    }
    g_trace_buf = (uint64_t *)calloc((size_t)cap, sizeof(uint64_t));
    if (g_trace_buf == NULL) cap = 0;
    g_trace_cap = cap;
}

static void trace_flush(void) {
    if (g_trace_recording != 1) {
        return;
    }
    g_trace_recording = 2;
    for (long q = 0; q < g_trace_n; q++) {
        fprintf(stdout, "%llx\n", (unsigned long long)g_trace_buf[q]);
    }
    fflush(stdout);
}

static int run_proc(int idx) {
    proc_t *p = &procs[idx];
    const int was_running = p->running;
    p->running = 1;
    // run_proc is re-entered from syscall handlers that pump other processes, so the
    // debug globals have to be saved and put back: without that the outer process
    // keeps reporting the inner one's pid and pc, and any diagnosis built on them is
    // describing the wrong process.
    const int saved_pid = g_dbg_pid;
    // Set once per turn, not once per instruction: the syscall layer prints it in its traces,
    // and those run a handful of times a turn.
    g_dbg_pid = p->pid;
    // The history ring is read only by E2_TRACE_HIST, and maintaining it costs seven stores
    // per instruction. Resolved once, before the run.
    {
        static int resolved = 0;
        if (!resolved) {
            resolved = 1;
            g_hist_on = getenv("E2_TRACE_HIST") != NULL;
    (void)0;
        }
    }
    // The callbacks read the ids from ctx, so they have to be current for this turn.
    p->pc.pid = p->pid;
    p->pc.ppid = p->ppid;
    long spent = 0;
    e2_syscall_env env = {.exit = p_exit, .files = &FS, .ctx = p,
                          .fork = p_fork,
                          .execve = p_execve, .wait4 = p_wait4, .vfork = p_vfork};
    // Threads are opt-in, and off by default, because a half-working one is worse than none:
    // clone() without a thread callback returns EINVAL and a program reports the failure,
    // while a thread that is created but cannot make progress hangs instead. E2 has no futex,
    // and every real threading library waits on one.
    // Threads are on by default now that start/join, Lock and Queue work. E2_THREADS=0 still turns them
    // off, for anyone diagnosing the single-threaded path.
    {
        const char *thr = getenv("E2_THREADS");
        if (thr == NULL || strcmp(thr, "0") != 0) {
            env.thread = p_thread;
            env.futex_wait = p_futex_wait;
            env.futex_wake = p_futex_wake;
        }
    }
    // A process starts at the root unless it has moved; E2_CWD still forces one.
    if (p->pc.cwd[0] == '\0') {
        snprintf(p->pc.cwd, sizeof(p->pc.cwd), "%s",
                 getenv("E2_CWD") ? getenv("E2_CWD") : "/");
    }
    snprintf(env.cwd, sizeof(env.cwd), "%s", p->pc.cwd);
    snprintf(g_cur_cwd, sizeof(g_cur_cwd), "%s", p->pc.cwd);
    env.pid = p->pid;
    env.ppid = p->ppid;
    if (getenv("E2_TRACE_WAIT"))
        fprintf(stderr, "[run] pid=%d pc=0x%llx alive=%d\n", p->pid,
                (unsigned long long)p->m.cpu.pc, p->alive);
    // Ring buffer of recent steps: when execution stops on a bad access, the
    // useful question is "how did this register get here", and that needs the
    // preceding instructions rather than the faulting one.
    struct { uint64_t pc, insn, x0, x1, x19, x20, x23; } hist[256];
    unsigned hist_at = 0, hist_n = 0;
    long syscalls_seen = 0;
    long guard = 0;
    // Sampled pc histogram: 256 direct-mapped slots, one sample every 4096 instructions. Cheap
    // enough to leave off unless asked for, and enough to name a loop.
    static unsigned long long pc_hist[256], pc_hist_pc[256];
    long sample_at = 0;
    while (p->alive) {
        // A parked process yields whatever its budget says: the top-level process runs with no
        // budget at all, so keying this on the budget alone left join() spinning forever.
        if (p->futex_waiting) {
            {
                uint32_t parked = 0;
                if (e2_memory_read(&p->m.mem, p->futex_addr, &parked, 4) == 0 &&
                    parked == (uint32_t)p->futex_val) {
                    const long saved = g_proc_budget;
                    g_proc_budget = proc_quantum();
                    pump_children_for_tab(p->pc.fdtab);
                    g_proc_budget = saved;
                    if (e2_memory_read(&p->m.mem, p->futex_addr, &parked, 4) == 0 &&
                        parked == (uint32_t)p->futex_val) {
                        spent = 0;
                        continue;
                    }
                }
                p->futex_waiting = 0;
            }
        }
        if (g_proc_budget >= 0 && ++spent > g_proc_budget) {
            break;
        }
        // A session's caller has the next command. Leave with the process alive so it can be given.
        if (g_yield_requested) {
            g_yield_requested = 0;
            break;
        }
        if (g_hist_on) {
        hist[hist_at].pc = p->m.cpu.pc;
        // Read the word at pc rather than ctx.instruction: ctx carries the
        // instruction of the previous step, which put every history entry one
        // behind its own pc and made the trace read as if a branch had gone the
        // wrong way.
        {
            uint32_t word = 0;
            if (e2_memory_read(&p->m.mem, p->m.cpu.pc, &word, 4) != 0) word = 0;
            hist[hist_at].insn = word;
        }
        hist[hist_at].x0 = p->m.cpu.x[0];
        hist[hist_at].x1 = p->m.cpu.x[1];
        hist[hist_at].x19 = p->m.cpu.x[19];
        hist[hist_at].x20 = p->m.cpu.x[20];
        hist[hist_at].x23 = p->m.cpu.x[23];
        hist_at = (hist_at + 1) % 256;
        if (hist_n < 256) hist_n++;
        }
        if (env_once("E2_TRACE_TRACE", &g_sw_dbg0) &&
            p->m.cpu.pc >= 0x10161070 && p->m.cpu.pc < 0x101610f0) {
            static long nt = 0;
            if (nt < 80) {
                fprintf(stderr, "  T %ld pc=0x%llx x21=%llu x26=0x%llx w24=%llu\n", nt,
                        (unsigned long long)p->m.cpu.pc,
                        (unsigned long long)p->m.cpu.x[21],
                        (unsigned long long)p->m.cpu.x[26],
                        (unsigned long long)(uint32_t)p->m.cpu.x[24]);
                nt++;
            }
        }
        if (env_once("E2_TRACE_REGIONS", &g_sw_dbg6) && p->m.cpu.pc == 0x10161074) {
            static int nr = 0;
            if (nr == 0) {
                fprintf(stderr, "[regions] count=%u\n", p->m.mem.count);
                for (unsigned k = 0; k < p->m.mem.count; k++)
                    fprintf(stderr, "   [%u] base=0x%llx size=0x%llx prot=%d\n", k,
                            (unsigned long long)p->m.mem.regions[k].base,
                            (unsigned long long)p->m.mem.regions[k].size,
                            p->m.mem.regions[k].prot);
                nr++;
            }
        }
        if (env_once("E2_TRACE_T3", &g_sw_dbg1) && p->m.cpu.pc == 0x10163230) {
            static unsigned v3 = 0;
            static uint64_t prev = 0;
            v3++;
            if (v3 <= 12 || (v3 % 1000000) == 0)
                fprintf(stderr, "[t3] call=%u hash=0x%llx table=0x%llx same=%d\n", v3,
                        (unsigned long long)p->m.cpu.x[1],
                        (unsigned long long)p->m.cpu.x[0],
                        (int)(p->m.cpu.x[1] == prev));
            prev = p->m.cpu.x[1];
        }
        if (env_once("E2_TRACE_T2", &g_sw_dbg2) && p->m.cpu.pc == 0x10163988) {
            static unsigned v2 = 0;
            ++v2;
            if (v2 == 100 || v2 == 200000 || v2 == 2000000) {
                const uint64_t tbl = p->m.cpu.x[4];
                const unsigned lg = (unsigned)(p->m.cpu.x[6] & 0xFF);
                const unsigned n = (lg < 6) ? (1u << lg) : 64u;
                unsigned char kb[64] = {0};
                e2_memory_read(&p->m.mem, tbl + 32, kb, n);
                fprintf(stderr, "[t2] visit=%u table=0x%llx logsize=%u mask=0x%llx kindbytes:", v2,
                        (unsigned long long)tbl, lg, (unsigned long long)p->m.cpu.x[3]);
                for (unsigned k = 0; k < n; k++) fprintf(stderr, " %02x", kb[k]);
                fprintf(stderr, "\n");
            }
        }
        if (env_once("E2_TRACE_SLOTS", &g_sw_dbg3) && p->m.cpu.pc == 0x10161074) {
            static unsigned visits = 0;
            visits++;
            if (visits == 200) {
                unsigned char k[16] = {0};
                const uint64_t base = p->m.cpu.x[25];
                e2_memory_read(&p->m.mem, base, k, 8);
                const uint64_t t = p->m.cpu.x[19] - 32;
                uint64_t freev = 0, cnt = 0, lg = 0;
                e2_memory_read(&p->m.mem, t + 16, &freev, 8);
                e2_memory_read(&p->m.mem, t + 24, &cnt, 8);
                e2_memory_read(&p->m.mem, t + 8, &lg, 1);
                fprintf(stderr, "[loop-tbl] base=0x%llx logsize=%llu free=%lld count=%lld x21=%llu x26=0x%llx bytes:",
                        (unsigned long long)base, (unsigned long long)(lg & 0xFF),
                        (long long)freev, (long long)cnt,
                        (unsigned long long)p->m.cpu.x[21],
                        (unsigned long long)p->m.cpu.x[26]);
                for (int k2 = 0; k2 < 8; k2++) fprintf(stderr, " %02x", k[k2]);
                fprintf(stderr, "\n");
            }
        }
        if (env_once("E2_TRACE_TBL", &g_sw_dbg4) && p->m.cpu.pc == 0x101634dc) {
            static int nt2 = 0;
            if (nt2 < 20) {
                uint64_t freev = 0, cnt = 0, sz8 = 0;
                const uint64_t t = p->m.cpu.x[19];
                e2_memory_read(&p->m.mem, t + 16, &freev, 8);
                e2_memory_read(&p->m.mem, t + 24, &cnt, 8);
                e2_memory_read(&p->m.mem, t + 8, &sz8, 1);
                {
                    // Do two mappings cover the kind array? Then one guest
                    // address resolves to different host buffers depending on
                    // which region a helper happens to pick.
                    const uint64_t t0 = 0x1065c050ULL, t1 = 0x1065c058ULL;
                    unsigned hits = 0;
                    for (unsigned r2 = 0; r2 < p->m.mem.count; r2++) {
                        const e2_region *rg = &p->m.mem.regions[r2];
                        if (rg->base < t1 && t0 < rg->base + rg->size) {
                            fprintf(stderr, "[overlap] region[%u] base=0x%llx size=0x%llx prot=%d\n",
                                    r2, (unsigned long long)rg->base,
                                    (unsigned long long)rg->size, rg->prot);
                            hits++;
                        }
                    }
                    if (hits != 1)
                        fprintf(stderr, "[overlap] %u regions cover the kind array\n", hits);
                }
                unsigned char kb[8] = {0};
                e2_memory_read(&p->m.mem, p->m.cpu.x[19] + 32, kb, 8);
                fprintf(stderr, "[tbl] kindbytes:");
                for (int k3 = 0; k3 < 8; k3++) fprintf(stderr, " %02x", kb[k3]);
                fprintf(stderr, "\n");
                fprintf(stderr, "[tbl] table=0x%llx logsize=%llu free=%lld count=%lld\n",
                        (unsigned long long)t, (unsigned long long)(sz8 & 0xFF),
                        (long long)freev, (long long)cnt);
                nt2++;
            }
        }
        if (env_once("E2_TRACE_PROBE", &g_sw_dbg5) && p->m.cpu.pc == 0x101634dc) {
            fprintf(stderr, "[code2] 0x101634b0..0x101634F0:\n");
            for (uint64_t a = 0x101634b0; a < 0x101634F0; a += 16) {
                uint32_t w[4] = {0,0,0,0};
                e2_memory_read(&p->m.mem, a, w, 16);
                fprintf(stderr, "  0x%llx: %08x %08x %08x %08x\n",
                        (unsigned long long)a, w[0], w[1], w[2], w[3]);
            }
            fprintf(stderr, "  x0=0x%llx x1=0x%llx x19=0x%llx\n",
                    (unsigned long long)p->m.cpu.x[0], (unsigned long long)p->m.cpu.x[1],
                    (unsigned long long)p->m.cpu.x[19]);
        }
        if (env_once("E2_TRACE_PROBE", &g_sw_dbg5) &&
            (p->m.cpu.pc == 0x10161074 || p->m.cpu.pc == 0x101610b4) &&
            p->m.cpu.x[21] == 0) {
            static int nz = 0;
            if (nz < 8) {
                unsigned char c = 0;
                e2_memory_read(&p->m.mem, p->m.cpu.x[25], &c, 1);
                fprintf(stderr, "[slot0] pc=0x%llx x25=0x%llx byte=0x%02x mask=0x%llx\n",
                        (unsigned long long)p->m.cpu.pc, (unsigned long long)p->m.cpu.x[25],
                        c, (unsigned long long)p->m.cpu.x[27]);
                nz++;
            }
        }
        if (env_once("E2_TRACE_PROBE", &g_sw_dbg5) && p->m.cpu.pc == 0x10161074) {
            static int np = 0;
            if (np == 40) {
                fprintf(stderr, "[code] 0x10161070..0x101610F0:\n");
                for (uint64_t a = 0x10161070; a < 0x101610F0; a += 16) {
                    uint32_t w[4] = {0,0,0,0};
                    e2_memory_read(&p->m.mem, a, w, 16);
                    fprintf(stderr, "  0x%llx: %08x %08x %08x %08x\n",
                            (unsigned long long)a, w[0], w[1], w[2], w[3]);
                }
            }
            if (np == 1) {
                // The probe walks this table until a byte has its sign bit set.
                // If none does, it can never stop.
                unsigned char tb[16] = {0};
                e2_memory_read(&p->m.mem, p->m.cpu.x[25], tb, 8);
                fprintf(stderr, "[probe-table] bytes:");
                for (int k = 0; k < 8; k++) fprintf(stderr, " %02x", tb[k]);
                uint64_t vals[8] = {0};
                for (int k = 0; k < 8; k++)
                    e2_memory_read(&p->m.mem, p->m.cpu.x[19] + (uint64_t)k * 16, &vals[k], 8);
                fprintf(stderr, "\n[probe-values] ");
                for (int k = 0; k < 8; k++)
                    fprintf(stderr, " %d:0x%llx", k, (unsigned long long)vals[k]);
                fprintf(stderr, "\n");
            }
            if (np < 40) {
                fprintf(stderr, "[probe] x21=0x%llx x26=0x%llx mask=0x%llx byte=0x%02x\n",
                        (unsigned long long)p->m.cpu.x[21],
                        (unsigned long long)p->m.cpu.x[26],
                        (unsigned long long)p->m.cpu.x[27],
                        (unsigned)({unsigned char c=0; e2_memory_read(&p->m.mem, p->m.cpu.x[25]+p->m.cpu.x[21], &c, 1); c;}));
                np++;
            }
        }
        if (env_once("E2_TRACE_PROGRESS", &g_sw_dbg7) && (guard % 5000000L) == 0 && guard > 0) {
            // Sampling the pc tells "slow" from "stuck": a loop shows the same
            // handful of addresses every sample.
            fprintf(stderr, "[progress] %ld instr pc=0x%llx syscalls_so_far=%ld\n",
                    guard, (unsigned long long)p->m.cpu.pc, syscalls_seen);
        }
        static long cap = -1;
        if (cap < 0) {
            const char *e = getenv("E2_CAP");
            cap = e ? atol(e) : 60000000L;
        }
        // Counted from the machine, not from a local. `guard` is reset every time run_proc is
        // entered, and with threads the main one yields on almost every futex, so run_proc is
        // entered thousands of times and the cap never fires - which is a hang that looks like a
        // guest loop and is really a counter in the wrong place.
        guard++;
        // Checked every 65536 instructions: often enough that cancelling a long command stops it
        // in well under a second, rare enough to cost nothing.
        // g_total_instructions, not `guard`: guard is local to this call and resets on every entry.
        // With threads the main process yields from inside a parked futex and comes back here
        // repeatedly, so guard never reaches the mask and a cancel is never noticed.
        if ((g_total_instructions & 0xFFFF) == 0 && g_cancel_requested) {
            snprintf(g_reason, sizeof(g_reason), "cancelled");
            g_fault = 1;
            break;
        }
        // The process's own count, which is what a cap is meant to bound - a subprocess doing
        // real work legitimately runs instructions the parent never does. The global one is a
        // backstop for the case the own count cannot see: a child pumped from inside a syscall
        // that never finishes, which burns time without the parent advancing at all.
        if (p->m.instructions > (uint64_t)cap ||
            g_total_instructions > (uint64_t)cap * 4) {
            snprintf(g_reason, sizeof(g_reason), "instruction cap");
            g_fault = 1;
            // Where it was spinning. A cap reached says only that something will not finish;
            // the addresses say which loop, and a module's load bias turns that into a function.
            if (getenv("E2_PC_HIST")) {
                // Every sample taken during the run, most frequent first. A cap reached says
                // only that something will not finish; the addresses say which loop.
                for (int h = 0; h < 12; h++) {
                    int best = -1; unsigned long long bestn = 0;
                    for (int i = 0; i < 256; i++) {
                        if (pc_hist[i] > bestn) { bestn = pc_hist[i]; best = i; }
                    }
                    if (best < 0 || bestn == 0) break;
                    // Name the mapping the hottest pc lives in: an address alone says nothing,
                    // and a pc below the app's load address looks like a wild pointer.
                    for (unsigned r = 0; r < p->m.mem.count; r++) {
                        const e2_region *rg = &p->m.mem.regions[r];
                        if (pc_hist_pc[best] >= rg->base &&
                            pc_hist_pc[best] < rg->base + rg->size) {
                            fprintf(stderr, "[pchist]   region base=0x%llx size=0x%llx prot=%d\n",
                                    (unsigned long long)rg->base,
                                    (unsigned long long)rg->size, rg->prot);
                            break;
                        }
                    }
                    fprintf(stderr, "[pchist] 0x%llx  %llu samples\n",
                            (unsigned long long)pc_hist_pc[best], bestn);
                    pc_hist[best] = 0;
                }
                // The mappings that turn those addresses into modules.
                for (unsigned r = 0; r < p->m.mem.count; r++) {
                    fprintf(stderr, "[pcmod] 0x%llx + 0x%llx\n",
                            (unsigned long long)p->m.mem.regions[r].base,
                            (unsigned long long)p->m.mem.regions[r].size);
                }
            }
            if (getenv("E2_TRACE_HIST")) {
                fprintf(stderr, "[hist] loop body:\n");
                for (unsigned k = 0; k < hist_n; k++) {
                    const unsigned hidx = (hist_at + 256 - hist_n + k) % 256;
                    fprintf(stderr, "  pc=0x%llx insn=0x%08llx x0=0x%llx x1=0x%llx x19=0x%llx x20=0x%llx x23=0x%llx\n",
                            (unsigned long long)hist[hidx].pc,
                            (unsigned long long)hist[hidx].insn,
                            (unsigned long long)hist[hidx].x0,
                            (unsigned long long)hist[hidx].x1,
                            (unsigned long long)hist[hidx].x19,
                            (unsigned long long)hist[hidx].x20,
                            (unsigned long long)hist[hidx].x23);
                }
            }
            break;
        }
        if (env_once("E2_TRACE_GREP", &g_sw_dbg8) && p->m.cpu.pc == 0x4c4408) {
            static int ng = 0;
            if (ng == 0) {
                const uint64_t base = p->m.cpu.x[1];
                fprintf(stderr, "[recs] base=0x%llx\n", (unsigned long long)base);
                for (int k = 0; k < 10; k++) {
                    uint32_t w = 0;
                    if (e2_memory_read(&p->m.mem, base + (uint64_t)k * 56, &w, 4) != 0) {
                        fprintf(stderr, "   [+%d] unreadable\n", k * 56);
                        break;
                    }
                    fprintf(stderr, "   [+%3d] w3=0x%08x bit31=%u\n", k * 56, w, w >> 31);
                }
            }
            if (ng < 8) ng++;
        }
        // Counted rather than printed: printing every entry changes the timing enough
        // to hide what is being looked for. This says how often the block is reached
        // and with what return address, which is what the M4 investigation needs.
        if (env_once("E2_TRACE_CALLER", &g_sw_dbg9)) {
            static uint64_t at_cached;
            if (at_cached == 0) {
                const char *v = getenv("E2_TRACE_CALLER");
                at_cached = (v != NULL) ? strtoull(v, NULL, 0) : 1;
                if (at_cached == 0) at_cached = 1;
            }
            const uint64_t at = at_cached;
            if (p->m.cpu.pc == at) {
                static unsigned long nc;
                static uint64_t last_lr;
                last_lr = p->m.cpu.x[30];
                nc++;
                const long mark = getenv("E2_TRACE_CALLER_AT")
                                      ? atol(getenv("E2_TRACE_CALLER_AT")) : -1;
                if (mark > 0 && nc == (unsigned long)mark)
                    fprintf(stderr, "[caller] hit %lu lr=0x%llx\n",
                            nc, (unsigned long long)last_lr);
                if (nc == 1 || nc == 100 || nc == 100000)
                    fprintf(stderr, "[caller] hit %lu lr=0x%llx\n",
                            nc, (unsigned long long)last_lr);
            }
        }
        if (env_u64("E2_TRACE_ENTRY", &g_envu_3) && p->m.cpu.pc == 0x101669a4) {
            static int ne = 0;
            if (++ne < 40)
                fprintf(stderr, "[entry] x0=0x%llx lr=0x%llx tpidr=0x%llx\n",
                        (unsigned long long)p->m.cpu.x[0],
                        (unsigned long long)p->m.cpu.x[30],
                        (unsigned long long)p->m.cpu.tpidr_el0);
        }
        if (env_u64("E2_TRACE_WINDOW", &g_envu_8)) {
            static long wmark = -1;
            static uint64_t wbuf[400];
            static int wn = 0;
            if (wmark < 0) wmark = env_long("E2_TRACE_WINDOW", &g_envl_8);
            if (p->m.instructions >= (uint64_t)wmark && wn < 400) {
                wbuf[wn++] = p->m.cpu.pc;
                if (wn == 400) {
                    fprintf(stderr, "[window]");
                    for (int q = 0; q < 400; q++) {
                        if (q % 8 == 0) fprintf(stderr, "\n  ");
                        fprintf(stderr, " %llx", (unsigned long long)wbuf[q]);
                    }
                    fprintf(stderr, "\n");
                }
            }
        }
        if (env_u64("E2_TRACE_BSS", &g_envu_2)) {
            // .bss must read as zero throughout. Watching one field over time
            // tells us whether it was never zeroed or written later.
            static const uint64_t th[5] = {10ULL, 1000ULL, 100000ULL,
                                           1000000ULL, 11500000ULL};
            static int ti = 0;
            while (ti < 5 && p->m.instructions >= th[ti]) {
                uint64_t a = 0, b = 0;
                e2_memory_read(&p->m.mem, 0x1062d028ULL, &a, 8);
                e2_memory_read(&p->m.mem, 0x1062d030ULL, &b, 8);
                fprintf(stderr, "[bss] instr=%llu +0=0x%llx +8=0x%llx\n",
                        (unsigned long long)th[ti],
                        (unsigned long long)a, (unsigned long long)b);
                ti++;
            }
        }
        if (env_u64("E2_TRACE_WATCH", &g_envu_7) && p->m.instructions < 200000) {
            // Compare around a single step: whoever changed the word is the
            // instruction we just executed.
            static uint64_t last_b = 0;
            static int armed = 0;
            static uint64_t prev_pc = 0;
            static uint32_t prev_insn = 0;
            uint64_t b = 0;
            e2_memory_read(&p->m.mem, 0x1062d030ULL, &b, 8);
            if (armed && b != last_b) {
                fprintf(stderr, "[watch] instr=%llu executed_pc=0x%llx insn=0x%08x "
                                "0x%llx -> 0x%llx syscall=%llu a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx\n",
                        (unsigned long long)p->m.instructions,
                        (unsigned long long)prev_pc, prev_insn,
                        (unsigned long long)last_b, (unsigned long long)b,
                        (unsigned long long)p->m.cpu.x[8],
                        (unsigned long long)p->m.cpu.x[0], (unsigned long long)p->m.cpu.x[1],
                        (unsigned long long)p->m.cpu.x[2], (unsigned long long)p->m.cpu.x[3]);
            }
            last_b = b;
            armed = 1;
            prev_pc = p->m.cpu.pc;
            e2_memory_read(&p->m.mem, p->m.cpu.pc, &prev_insn, 4);
        }
        if (env_u64("E2_TRACE_OBJ", &g_envu_5) && p->m.cpu.pc == 0x102fbbb0) {
            static int no = 0;
            if (++no <= 3) {
                const uint64_t o = p->m.cpu.x[0];
                fprintf(stderr, "[obj] #%d object=0x%llx\n", no, (unsigned long long)o);
                for (uint64_t off = 0; off < 0x30; off += 8) {
                    uint64_t v = 0;
                    if (e2_memory_read(&p->m.mem, o + off, &v, 8) != 0) {
                        fprintf(stderr, "   +0x%02llx <unmapped>\n", (unsigned long long)off);
                        break;
                    }
                    fprintf(stderr, "   +0x%02llx = 0x%llx\n",
                            (unsigned long long)off, (unsigned long long)v);
                }
            }
        }
        if (env_u64("E2_TRACE_AT", &g_envu_1) && p->m.cpu.pc == env_u64("E2_TRACE_AT", &g_envu_1)) {
            static int once = 0;
            if (!once) {
                once = 1;
                const uint64_t at = p->m.cpu.pc;
                fprintf(stderr, "[at] pc=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x9=0x%llx x10=0x%llx\n",
                        (unsigned long long)at,
                        (unsigned long long)p->m.cpu.x[0], (unsigned long long)p->m.cpu.x[1],
                        (unsigned long long)p->m.cpu.x[2], (unsigned long long)p->m.cpu.x[9],
                        (unsigned long long)p->m.cpu.x[10]);
                for (uint64_t a = at - 16; a < at + 24; a += 16) {
                    uint32_t w[4] = {0,0,0,0};
                    e2_memory_read(&p->m.mem, a, w, 16);
                    fprintf(stderr, "  0x%llx: %08x %08x %08x %08x\n",
                            (unsigned long long)a, w[0], w[1], w[2], w[3]);
                }
            }
        }
        if (env_u64("E2_TRACE_ARGS", &g_envu_0) && p->m.cpu.pc == 0x1017c568) {
            {
                fprintf(stderr, "[struct] at 0x%llx:\n",
                        (unsigned long long)p->m.cpu.x[22]);
                for (uint64_t off = 0; off < 0x40; off += 8) {
                    uint64_t v = 0;
                    if (e2_memory_read(&p->m.mem, p->m.cpu.x[22] + off, &v, 8) != 0) {
                        fprintf(stderr, "  +0x%02llx <unmapped>\n",
                                (unsigned long long)off);
                        break;
                    }
                    fprintf(stderr, "  +0x%02llx = 0x%llx\n",
                            (unsigned long long)off, (unsigned long long)v);
                }
            }
            fprintf(stderr, "[code3] around 0x1017c568:\n");
            for (uint64_t a = 0x1017c530; a < 0x1017c570; a += 16) {
                uint32_t w[4] = {0,0,0,0};
                e2_memory_read(&p->m.mem, a, w, 16);
                fprintf(stderr, "  0x%llx: %08x %08x %08x %08x\n",
                        (unsigned long long)a, w[0], w[1], w[2], w[3]);
            }
            static int na = 0;
            if (++na < 6)
                fprintf(stderr, "[args] x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx "
                                "x5=0x%llx x6=0x%llx x19=0x%llx x22=0x%llx x23=0x%llx\n",
                        (unsigned long long)p->m.cpu.x[0], (unsigned long long)p->m.cpu.x[1],
                        (unsigned long long)p->m.cpu.x[2], (unsigned long long)p->m.cpu.x[3],
                        (unsigned long long)p->m.cpu.x[5], (unsigned long long)p->m.cpu.x[6],
                        (unsigned long long)p->m.cpu.x[19], (unsigned long long)p->m.cpu.x[22],
                        (unsigned long long)p->m.cpu.x[23]);
        }
        if (env_u64("E2_TRACE_FIELD", &g_envu_4)) {
            // Watch one 8-byte word across the whole run. Answers the question
            // "was this never written, or written and then cleared" - which
            // decides whether to look at the store or at the allocation.
            static uint64_t last = 0;
            static int armed = 0;
            static uint64_t prev_pc = 0;
            const uint64_t where = env_u64("E2_TRACE_FIELD", &g_envu_4);
            uint64_t now = 0;
            if (e2_memory_read(&p->m.mem, where, &now, 8) == 0) {
                if (armed && now != last) {
                    fprintf(stderr, "[field] instr=%llu executed_pc=0x%llx 0x%llx -> 0x%llx\n",
                            (unsigned long long)p->m.instructions,
                            (unsigned long long)prev_pc,
                            (unsigned long long)last, (unsigned long long)now);
                }
                last = now;
                armed = 1;
            }
            prev_pc = p->m.cpu.pc;
        }
        if (env_u64("E2_TRACE_TSTATE", &g_envu_6) && p->m.cpu.pc == 0x1027d520) {
            // _PyErr_WriteUnraisableMsg reads the pending exception from the
            // thread state, which musl keeps in TPIDR_EL0. Dump enough of it to
            // find the three exception slots.
            static int nt = 0;
            if (++nt <= 1) {
                uint64_t tls0 = 0;
                e2_memory_read(&p->m.mem, p->m.cpu.tpidr_el0, &tls0, 8);
                const uint64_t ts = tls0 ? tls0 : p->m.cpu.tpidr_el0;
                fprintf(stderr, "[tstate] tpidr=0x%llx tls[0]=0x%llx\n",
                        (unsigned long long)p->m.cpu.tpidr_el0,
                        (unsigned long long)tls0);
                {
                    // +0x60 held a ValueError. Read its args tuple and the first
                    // element, which is where the message lives.
                    const uint64_t exc = p->m.cpu.x[0] ? 0 : 0;
                    (void)exc;
                    uint64_t args = 0;
                    e2_memory_read(&p->m.mem, ts + 0x60, &args, 8);
                    uint64_t excobj = args;
                    fprintf(stderr, "[tstate] exc=0x%llx fields:\n",
                            (unsigned long long)excobj);
                    for (uint64_t eo = 0; eo < 0x48; eo += 8) {
                        uint64_t ev = 0;
                        e2_memory_read(&p->m.mem, excobj + eo, &ev, 8);
                        fprintf(stderr, "[tstate]    +0x%02llx = 0x%llx\n",
                                (unsigned long long)eo, (unsigned long long)ev);
                    }
                    uint64_t atuple = 0;
                    e2_memory_read(&p->m.mem, excobj + 0x18, &atuple, 8);
                    fprintf(stderr, "[tstate] args tuple=0x%llx\n",
                            (unsigned long long)atuple);
                    if (atuple != 0) {
                        for (uint64_t to = 0; to < 0x28; to += 8) {
                            uint64_t tv = 0;
                            e2_memory_read(&p->m.mem, atuple + to, &tv, 8);
                            fprintf(stderr, "[tstate]    tuple+0x%02llx = 0x%llx\n",
                                    (unsigned long long)to, (unsigned long long)tv);
                        }
                        uint64_t item0 = 0;
                        e2_memory_read(&p->m.mem, atuple + 0x18, &item0, 8);
                        if (item0 != 0) {
                            fprintf(stderr, "[tstate] item0=0x%llx fields:\n",
                                    (unsigned long long)item0);
                            for (uint64_t io = 0; io < 0x30; io += 8) {
                                uint64_t iv = 0;
                                e2_memory_read(&p->m.mem, item0 + io, &iv, 8);
                                fprintf(stderr, "[tstate]    item+0x%02llx = 0x%llx\n",
                                        (unsigned long long)io, (unsigned long long)iv);
                            }
                            // PyASCIIObject: length at +0x10, hash at +0x18,
                            // the state word at +0x20, and for a compact ASCII
                            // string the characters start at +0x28, one byte
                            // each. Reading from +0x20 with a 4-byte stride
                            // produced scramble the first time.
                            uint64_t hdr = 0;
                            e2_memory_read(&p->m.mem, item0 + 0x10, &hdr, 8);
                            const unsigned nchars = (unsigned)(hdr & 0xFFFFFFFF);
                            char text[256] = {0};
                            e2_memory_read(&p->m.mem, item0 + 0x28, text, sizeof(text) - 1);
                            // The traceback carries the line number, which maps
                            // straight onto CPython's frozen getpath.py.
                            uint64_t tb = 0;
                            e2_memory_read(&p->m.mem, excobj + 0x28, &tb, 8);
                            fprintf(stderr, "[tstate] traceback=0x%llx\n",
                                    (unsigned long long)tb);
                            for (int depth = 0; depth < 6 && tb != 0; depth++) {
                                uint64_t nxt = 0, frame = 0, ln = 0;
                                e2_memory_read(&p->m.mem, tb + 0x10, &nxt, 8);
                                e2_memory_read(&p->m.mem, tb + 0x18, &frame, 8);
                                e2_memory_read(&p->m.mem, tb + 0x20, &ln, 8);
                                fprintf(stderr,
                                        "[tstate]   tb[%d] lineno=%u frame=0x%llx\n",
                                        depth, (unsigned)((ln >> 32) & 0xFFFFFFFF),
                                        (unsigned long long)frame);
                                // Walk the frame looking for anything shaped like
                                // a str and print it: co_name and co_filename
                                // are the fastest way to name the code that
                                // raised, and the line table is unavailable.
                                if (depth == 0 && frame != 0) {
                                    for (uint64_t fo = 0; fo < 0x60; fo += 8) {
                                        uint64_t cand = 0;
                                        e2_memory_read(&p->m.mem, frame + fo, &cand, 8);
                                        if (cand < 0x10000000ULL || cand > 0x11000000ULL)
                                            continue;
                                        uint64_t hdr = 0;
                                        if (e2_memory_read(&p->m.mem, cand + 0x10,
                                                           &hdr, 8) != 0) continue;
                                        const unsigned clen = (unsigned)(hdr & 0xFFFFFFFF);
                                        if (clen == 0 || clen > 120) continue;
                                        char ctext[128] = {0};
                                        if (e2_memory_read(&p->m.mem, cand + 0x28, ctext,
                                                           sizeof(ctext) - 1) != 0) continue;
                                        int ok2 = 1;
                                        for (unsigned q = 0; q < clen; q++)
                                            if (ctext[q] < 0x20 || ctext[q] > 0x7e) { ok2 = 0; break; }
                                        if (ok2)
                                            fprintf(stderr,
                                                    "[tstate]     frame+0x%02llx -> \"%.*s\"\n",
                                                    (unsigned long long)fo, (int)clen, ctext);
                                    }
                                }
                                tb = nxt;
                            }
                            fprintf(stderr, "[tstate] message (%u chars): \"", nchars);
                            for (unsigned q = 0; q < nchars && q < 200; q++)
                                fputc((text[q] >= 0x20 && text[q] < 0x7f) ? text[q] : '?', stderr);
                            fprintf(stderr, "\"\n");
                            char msg[160] = {0};
                            if (e2_memory_read(&p->m.mem, item0 + 0x20, msg,
                                               sizeof(msg) - 1) == 0) {
                                int printable = 1;
                                for (int q = 0; q < 120 && msg[q]; q++)
                                    if (msg[q] < 0x20 || msg[q] > 0x7e) { printable = 0; break; }
                                fprintf(stderr, "[tstate] ValueError args[0]%s: \"%s\"\n",
                                        printable ? "" : " (not text)", msg);
                            }
                        }
                    }
                }
                for (uint64_t off = 0; off < 0x200; off += 8) {
                    uint64_t v = 0;
                    if (e2_memory_read(&p->m.mem, ts + off, &v, 8) != 0) break;
                    if (v == 0) continue;
                    char note[80] = "";
                    uint64_t ty = 0;
                    if (e2_memory_read(&p->m.mem, v + 8, &ty, 8) == 0 && ty != 0) {
                        uint64_t np = 0;
                        if (e2_memory_read(&p->m.mem, ty + 0x18, &np, 8) == 0 && np != 0) {
                            char text[48] = {0};
                            if (e2_memory_read(&p->m.mem, np, text, sizeof(text) - 1) == 0) {
                                int ok = 1;
                                for (int q = 0; q < 30 && text[q]; q++)
                                    if (text[q] < 0x20 || text[q] > 0x7e) { ok = 0; break; }
                                if (ok && text[0]) snprintf(note, sizeof(note), "  obj type=\"%s\"", text);
                            }
                        }
                    }
                    fprintf(stderr, "[tstate]   +0x%02llx = 0x%llx%s\n",
                            (unsigned long long)off, (unsigned long long)v, note);
                }
            }
        }
        // At the CALL-site cleanup, [x27] must be an object whose first word is a refcount.
        // A frame address there means a pointer to the interpreter's own frame was pushed
        // onto the value stack, and the decrement then corrupts that frame's first field.
        // Reported once, at the first occurrence, because that is the one that matters.
        if (env_once("E2_CHECK_DECREF", &g_sw_decref) && p->m.cpu.pc == 0x400017af64) {
            g_unpack_x19 = p->m.cpu.x[19];
            g_unpack_x20 = p->m.cpu.x[20];
            g_unpack_x24 = p->m.cpu.x[24];
            g_unpack_pc = p->m.instructions;
        }
        if (env_once("E2_CHECK_DECREF", &g_sw_decref) && p->m.cpu.pc == 0x400017b004) {
            static int reported;
            uint64_t slot = 0, head = 0;
            const uint64_t x27 = p->m.cpu.x[27];
            static unsigned long decref_seen;
            decref_seen++;
            if (!reported &&
                e2_memory_read(&p->m.mem, x27, &slot, 8) == 0 &&
                e2_memory_read(&p->m.mem, slot, &head, 8) == 0 &&
                // A refcount of 0xffffffff is CPython's immortal marker and the decrement
                // skips it. What is wrong is a first word that is itself a guest pointer:
                // that is a PyObject* being treated as a count.
                head >= 0x4000000000ULL && head < 0x4000c00000ULL) {
                reported = 1;
                // x27 is loaded by `ldr x27, [x21, #0x38]` in this loop, so print what that
                // address holds: if it matches x27 then the slot index, not the load, is wrong.
                uint64_t via_x21 = 0;
                const uint64_t x21 = p->m.cpu.x[21];
                e2_memory_read(&p->m.mem, x21 + 0x38, &via_x21, 8);
                fprintf(stderr,
                        "[decref] visit %lu: x27=0x%llx slot=0x%llx head=0x%llx "
                        "x24=0x%llx x19=0x%llx x20=0x%llx x21=0x%llx [x21+0x38]=0x%llx "
                        "sp=0x%llx\n",
                        decref_seen,
                        (unsigned long long)x27, (unsigned long long)slot,
                        (unsigned long long)head, (unsigned long long)p->m.cpu.x[24],
                        (unsigned long long)p->m.cpu.x[19], (unsigned long long)p->m.cpu.x[20],
                        (unsigned long long)x21, (unsigned long long)via_x21,
                        (unsigned long long)p->m.cpu.sp);
                // If that argument really is a frame, its own fields will look like a frame:
                // f_func at +0, f_code at +0x20 pointing at an object whose type name is
                // code-like. That distinguishes "a frame was pushed by mistake" from "the
                // slot is an ordinary object that merely looks odd".
                {
                    // The neighbour question: if one fewer argument were expected, x27 would
                    // land one word higher. Dump the words around it so the boundary between
                    // "real stack values" and "the _PyCFrame next door" is visible.
                    // Name each of those words, so it is clear which are objects and which
                    // are interpreter structures.
                    for (int q = -4; q <= 0; q++) {
                        uint64_t v = 0, ty = 0, nm = 0;
                        if (e2_memory_read(&p->m.mem, p->m.cpu.x[24] + (uint64_t)(q * 8), &v, 8) != 0)
                            continue;
                        if (e2_memory_read(&p->m.mem, v + 8, &ty, 8) != 0) continue;
                        if (e2_memory_read(&p->m.mem, ty + 0x18, &nm, 8) != 0) continue;
                        char t[32] = {0};
                        e2_memory_read(&p->m.mem, nm, t, sizeof(t) - 1);
                        int ok = 1;
                        for (int z = 0; z < 24 && t[z]; z++)
                            if (t[z] < 0x20 || t[z] > 0x7e) { ok = 0; break; }
                        fprintf(stderr, "[decref]   [%+d]=0x%llx type=%s%c", q,
                                (unsigned long long)v, (ok && t[0]) ? t : "?", 10);
                    }
                    {
                        // x21 is next_instr; a code unit is two bytes, so the instruction
                        // being executed starts two bytes back.
                        uint8_t op = 0, arg = 0;
                        const uint64_t instr = p->m.cpu.x[21] - 2;
                        e2_memory_read(&p->m.mem, instr, &op, 1);
                        e2_memory_read(&p->m.mem, instr + 1, &arg, 1);
                        fprintf(stderr,
                                "[decref] instr@0x%llx opcode=%u oparg=%u (next_instr=0x%llx)%c",
                                (unsigned long long)instr, op, arg,
                                (unsigned long long)p->m.cpu.x[21], 10);
                    }
                    {
                        // f_code->co_name tells which Python function is executing, which
                        // narrows this to a piece of code rather than an address.
                        uint64_t fcode = 0, nm = 0;
                        if (e2_memory_read(&p->m.mem, p->m.cpu.x[24] + 0x20, &fcode, 8) == 0) {
                            // The code object's field offsets moved in 3.12, so scan them and
                            // print every field that looks like a short printable name.
                            fprintf(stderr, "[decref] code 0x%llx names:",
                                    (unsigned long long)fcode);
                            for (int off = 0x10; off <= 0x70; off += 8) {
                                if (e2_memory_read(&p->m.mem, fcode + (uint64_t)off, &nm, 8) != 0)
                                    continue;
                                char t[48] = {0};
                                if (e2_memory_read(&p->m.mem, nm, t, sizeof(t) - 1) != 0) continue;
                                int ok = 1, n = 0;
                                for (; n < 32 && t[n]; n++)
                                    if (t[n] < 0x20 || t[n] > 0x7e) { ok = 0; break; }
                                if (ok && n >= 2) fprintf(stderr, " +0x%x=\"%s\"", off, t);
                            }
                            fprintf(stderr, "%c", 10);
                        }
                    }
                    fprintf(stderr, "[decref] words around x24:");
                    for (int q = -5; q <= 0; q++) {
                        uint64_t w = 0;
                        if (e2_memory_read(&p->m.mem, p->m.cpu.x[24] + (uint64_t)(q * 8), &w, 8) == 0)
                            fprintf(stderr, " [%+d]=0x%llx", q, (unsigned long long)w);
                    }
                    fprintf(stderr, "%c", 10);
                }
                {
                    uint64_t f_code = 0, code_type = 0, name_ptr = 0;
                    e2_memory_read(&p->m.mem, slot + 0x20, &f_code, 8);
                    e2_memory_read(&p->m.mem, f_code + 0x8, &code_type, 8);
                    e2_memory_read(&p->m.mem, code_type + 0x18, &name_ptr, 8);
                    char name[48] = {0};
                    e2_memory_read(&p->m.mem, name_ptr, name, sizeof(name) - 1);
                    int printable = 1;
                    for (int q = 0; q < 40 && name[q]; q++)
                        if (name[q] < 0x20 || name[q] > 0x7e) { printable = 0; break; }
                    fprintf(stderr, "[decref] slot as frame: f_code=0x%llx type=0x%llx name=%s%c",
                            (unsigned long long)f_code, (unsigned long long)code_type,
                            (printable && name[0]) ? name : "(none)", 10);
                }
                fprintf(stderr,
                        "[decref] at 0x17af64 (insn %llu): x19=0x%llx x20=0x%llx x24=0x%llx "
                        "-> x27 would be 0x%llx\n",
                        (unsigned long long)g_unpack_pc, (unsigned long long)g_unpack_x19,
                        (unsigned long long)g_unpack_x20, (unsigned long long)g_unpack_x24,
                        (unsigned long long)(g_unpack_x24 - ((int64_t)g_unpack_x19 << 3)));
            }
        }
        {
            static uint64_t at_pc = 0;
            static int at_done = 0;
            static int at_init = 0;
            static long at_nth = 0;
            if (!at_init) {
                const char *a = getenv("E2_AT");
                at_pc = a ? strtoull(a, NULL, 0) : 0;
                // E2_AT_NTH reports only the nth visit to that address. Comparing two
                // implementations at "the first visit" or "the last visit" compares two
                // different invocations of the same code, and the differences that shows are
                // noise - that mistake cost three rounds. Counting to a fixed visit makes the
                // two sides comparable.
                const char *n = getenv("E2_AT_NTH");
                at_nth = n ? strtol(n, NULL, 0) : 0;
                at_init = 1;
            }
            if (at_pc != 0 && p->m.cpu.pc == at_pc) {
                at_done++;
                if (at_nth > 0 && at_done != at_nth) {
                    goto at_skip;
                }
                if (at_nth <= 0 && at_done > 400) {
                    goto at_skip;
                }
                fprintf(stderr,
                        "[at] pc=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx "
                        "x4=0x%llx x6=0x%llx x19=0x%llx sp=0x%llx\n",
                        (unsigned long long)at_pc,
                        (unsigned long long)p->m.cpu.x[0], (unsigned long long)p->m.cpu.x[1],
                        (unsigned long long)p->m.cpu.x[2], (unsigned long long)p->m.cpu.x[3],
                        (unsigned long long)p->m.cpu.x[4], (unsigned long long)p->m.cpu.x[6],
                        (unsigned long long)p->m.cpu.x[19],
                        (unsigned long long)p->m.cpu.sp);
                // The callee-saved registers matter here: the DECREF sequence indexes
                // through x27, and the slot it reads is what turns an object pointer into
                // the address of a field.
                fprintf(stderr,
                        "[at] x20=0x%llx x21=0x%llx x24=0x%llx x25=0x%llx x26=0x%llx x27=0x%llx\n",
                        (unsigned long long)p->m.cpu.x[20], (unsigned long long)p->m.cpu.x[21],
                        (unsigned long long)p->m.cpu.x[24], (unsigned long long)p->m.cpu.x[25],
                        (unsigned long long)p->m.cpu.x[26], (unsigned long long)p->m.cpu.x[27]);
                {
                    uint8_t dmp[24]; uint64_t a0 = p->m.cpu.x[6] - 16;
                    if (e2_memory_read(&p->m.mem, a0, dmp, sizeof dmp) == 0) {
                        fprintf(stderr, "[at] bytes@0x%llx:", (unsigned long long)a0);
                        for (int q = 0; q < 24; q++) fprintf(stderr, " %02x", dmp[q]);
                        fprintf(stderr, "\n");
                    } else fprintf(stderr, "[at] bytes@0x%llx unreadable\n",
                                   (unsigned long long)a0);
                }
                {
                    // The struct _PyCode_CheckLineNumber walks: [x19+0x18] and [x19+0x20]
                    // are the two pointers its loop compares.
                    uint64_t f18 = 0, f20 = 0;
                    const uint64_t base = p->m.cpu.x[19];
                    const int ok18 = e2_memory_read(&p->m.mem, base + 0x18, &f18, 8);
                    const int ok20 = e2_memory_read(&p->m.mem, base + 0x20, &f20, 8);
                    int32_t a_st = 0, a_en = 0, a_ln = 0;
                    e2_memory_read(&p->m.mem, base + 0, &a_st, 4);
                    e2_memory_read(&p->m.mem, base + 4, &a_en, 4);
                    e2_memory_read(&p->m.mem, base + 8, &a_ln, 4);
                    fprintf(stderr, "[at] ar_start=%d ar_end=%d ar_line=%d lasti=%d\n",
                            a_st, a_en, a_ln, (int)p->m.cpu.x[20]);
                    fprintf(stderr, "[at] struct[0x18]=0x%llx(ok=%d) [0x20]=0x%llx(ok=%d)\n",
                            (unsigned long long)f18, ok18 == 0,
                            (unsigned long long)f20, ok20 == 0);
                }
            at_skip:;
            }
        }
        if (env_once("E2_TRACE_EXC", &g_sw_exc) && p->m.cpu.pc == 0x10203524) {
            static int ne = 0;
            if (++ne <= 2) {
                const uint64_t obj = p->m.cpu.x[20];
                fprintf(stderr, "[exc] x20=0x%llx\n", (unsigned long long)obj);
                uint64_t v[6] = {0};
                for (int q = 0; q < 6; q++)
                    e2_memory_read(&p->m.mem, obj + (uint64_t)q * 8, &v[q], 8);
                fprintf(stderr, "[exc]   refcnt=0x%llx type=0x%llx\n",
                        (unsigned long long)v[0], (unsigned long long)v[1]);
                // A PyTypeObject carries tp_name at a fixed offset in 3.12; try
                // the common ones and print whatever looks like a string.
                for (int off = 0x10; off <= 0x30; off += 8) {
                    uint64_t nameptr = 0;
                    if (e2_memory_read(&p->m.mem, v[1] + (uint64_t)off, &nameptr, 8) != 0)
                        continue;
                    char text[64] = {0};
                    if (e2_memory_read(&p->m.mem, nameptr, text, sizeof(text) - 1) == 0) {
                        int printable = 1;
                        for (int q = 0; q < 32 && text[q]; q++)
                            if (text[q] < 0x20 || text[q] > 0x7e) { printable = 0; break; }
                        if (printable && text[0])
                            fprintf(stderr, "[exc]   type+0x%x -> \"%s\"\n", off, text);
                    }
                }
            }
        }
        if (env_once("E2_TRACE_NUL", &g_sw_nul) && p->m.cpu.pc == 0x1012e358) {
            // Right before PyErr_SetString(ValueError, "embedded null
            // character"): x19 is the UTF-8 path buffer and [sp] the length the
            // caller believes it has, so the mismatch is visible here.
            static int nn = 0;
            if (++nn <= 3) {
                char text[256] = {0};
                e2_memory_read(&p->m.mem, p->m.cpu.x[19], text, sizeof(text) - 1);
                uint64_t claimed = 0;
                e2_memory_read(&p->m.mem, p->m.cpu.sp, &claimed, 8);
                fprintf(stderr, "[nul] buffer=0x%llx claimed_len=%llu text=\"",
                        (unsigned long long)p->m.cpu.x[19], (unsigned long long)claimed);
                for (int q = 0; q < 200 && text[q]; q++)
                    fputc((text[q] >= 0x20 && text[q] < 0x7f) ? text[q] : '?', stderr);
                fprintf(stderr, "\"\n");
            }
        }
        if (env_once("E2_TRACE_PCS", &g_sw_pcs) && g_trace_recording != 2) {
            // Record the instruction path from a chosen address so it can be
            // compared with the same window taken from qemu.
            static uint64_t from_cached = 0;
            if (from_cached == 0) {
                from_cached = strtoull(getenv("E2_TRACE_PCS") ? getenv("E2_TRACE_PCS") : "0", NULL, 0);
                if (from_cached == 0) from_cached = 1;
            }
            const uint64_t from = from_cached;
            if (g_trace_recording == 0 && p->m.cpu.pc == from) {
                g_trace_recording = 1;
            }
            if (g_trace_recording == 1) {
                static long limit = -1;
                if (limit < 0) {
                    trace_ensure();
                    const char *ls = getenv("E2_TRACE_PCS_LIMIT");
                    limit = ls ? strtol(ls, NULL, 0) : 512;
                    if (limit <= 0 || limit > g_trace_cap) limit = g_trace_cap;
                }
                const char *watch = getenv("E2_TRACE_AT2");
                if (watch && p->m.cpu.pc == strtoull(watch, NULL, 0)) {
                    char ta[32] = {0}, tb[32] = {0};
                    e2_memory_read(&p->m.mem, p->m.cpu.x[0], ta, sizeof(ta) - 1);
                    e2_memory_read(&p->m.mem, p->m.cpu.x[1], tb, sizeof(tb) - 1);
                    for (int q = 0; q < 24; q++) {
                        if (ta[q] && (ta[q] < 0x20 || ta[q] > 0x7e)) ta[q] = '.';
                        if (tb[q] && (tb[q] < 0x20 || tb[q] > 0x7e)) tb[q] = '.';
                    }
                    fprintf(stderr,
                            "[at2] idx=%ld x0=\"%s\" x1=\"%s\" x2=0x%llx x3=0x%llx "
                            "x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx\n",
                            g_trace_n, ta, tb,
                            (unsigned long long)p->m.cpu.x[2],
                            (unsigned long long)p->m.cpu.x[3],
                            (unsigned long long)p->m.cpu.x[4],
                            (unsigned long long)p->m.cpu.x[5],
                            (unsigned long long)p->m.cpu.x[6],
                            (unsigned long long)p->m.cpu.x[7]);
                }
                if (g_trace_n < limit) {
                    g_trace_buf[g_trace_n++] = p->m.cpu.pc;
                }
                if (g_trace_n >= limit) {
                    trace_flush();
                }
            }
        }
        if (env_once("E2_TRACE_CALLS", &g_sw_calls)) {
            // Log every taken bl with caller and target. A call trace answers
            // "which functions actually run", which a PC trace only implies.
            const uint32_t w = 0;
            (void)w;
            uint32_t insn_word = 0;
            if (e2_memory_read(&p->m.mem, p->m.cpu.pc, &insn_word, 4) == 0 &&
                (insn_word & 0xFC000000u) == 0x94000000u) {
                int32_t imm = (int32_t)(insn_word & 0x3FFFFFFu);
                if (imm & (1 << 25)) imm -= 1 << 26;
                fprintf(stderr, "[call] 0x%llx -> 0x%llx\n",
                        (unsigned long long)p->m.cpu.pc,
                        (unsigned long long)(p->m.cpu.pc + (int64_t)imm * 4));
            }
        }
        if (env_once("E2_TRACE_RING", &g_sw_ring)) {
            // Ring of the last few (pc, d0) pairs. Chasing a value that changes
            // inside a call is hopeless by watching a fixed window, because the
            // change happens in code the window does not cover.
            static struct { uint64_t pc, d0; } ringbuf[512];
            static unsigned ringpos = 0;
            if (ringpos == 0 || p->m.cpu.v[0][0] != ringbuf[(ringpos - 1) & 511].d0) {
                ringbuf[ringpos & 511].pc = p->m.cpu.pc;
                ringbuf[ringpos & 511].d0 = p->m.cpu.v[0][0];
                ringpos++;
            }
            if (p->m.cpu.pc == 0x4944b8) {
                for (unsigned k = 1; k <= 250; k++) {
                    const unsigned idx = (ringpos - 251 + k) & 511;
                    fprintf(stderr, "[ring] %2u pc=0x%llx d0=0x%llx\n", k,
                            (unsigned long long)ringbuf[idx].pc,
                            (unsigned long long)ringbuf[idx].d0);
                }
                exit(0);
            }
        }
        const uint64_t pre_pc = p->m.cpu.pc;
        // Shadow call stack. Chasing a bad argument by re-running with a probe
        // one frame up, over and over, was the slowest part of the last few
        // rounds; a rough stack is enough to see who called whom in one run.
        uint32_t pre_insn = 0;
        if (g_shadow_on) {
            if (e2_memory_read(&p->m.mem, pre_pc, &pre_insn, 4) != 0) pre_insn = 0;
        }
        g_global_step++;
        // Watch one address for a change and report the instruction and registers that made
        // it. E2_TRACE_FIELD answers "did this change"; this answers "what changed it", which
        // is the next question and the slow part of finding a bad pointer.
        if (g_watch_addr != 0) {
            uint64_t now = 0;
            if (e2_memory_read(&p->m.mem, g_watch_addr, &now, 8) == 0 && now != g_watch_prev) {
                fprintf(stderr, "[watch] 0x%llx: 0x%llx -> 0x%llx at pc=0x%llx insn=0x%08x\n",
                        (unsigned long long)g_watch_addr,
                        (unsigned long long)g_watch_prev, (unsigned long long)now,
                        (unsigned long long)pre_pc,
                        (unsigned)({ uint32_t w_ = 0;
                                     e2_memory_read(&p->m.mem, pre_pc, &w_, 4); w_; }));
                g_watch_prev = now;
                // The cap exists so a watchdog on a hot address does not flood stderr. It
                // used to be 8, which silently stopped watching long before the write that
                // mattered - a frame field changed eight times during start-up and the
                // corruption came much later. E2_WATCH_MAX raises it.
                static long watch_max = -1;
                if (watch_max < 0) {
                    const char *m = getenv("E2_WATCH_MAX");
                    watch_max = (m != NULL) ? strtol(m, NULL, 0) : 8L;
                }
                if (++g_watch_hits >= watch_max) g_watch_addr = 0;
            }
        }
        // Between instructions, before this process runs again. A handler installed with
        // rt_sigaction and raised by kill gets its frame built here, so `trap ... ; kill -INT
        // $$` runs the trap instead of returning 0 and doing nothing.
        if (p->m.sig_pending != 0) {
            const int delivered = e2_deliver_pending_signal(&p->m);
            if (delivered < 0) {
                p->m.ctx.reason = "signal with no handler";
                p->killed_by = (int)p->m.ctx.svc_number;
                p->exit_status = 128 + (int)p->m.ctx.svc_number;
                return 0;   // the default action for an unhandled signal
            }
            if (delivered > 0) continue;
        }
        if (guard >= sample_at) {
            const unsigned slot = (unsigned)((p->m.cpu.pc >> 2) & 0xFF);
            pc_hist[slot]++;
            pc_hist_pc[slot] = p->m.cpu.pc;
            sample_at = guard + 4096;
        }
        const uint64_t pc_here = p->m.cpu.pc;
        e2_status st = e2_step(&p->m);
        // Bounded and specific: while a thread is young, notice any step that puts the truncated
        // address into a register. That value is 0x400000872ca4 with its high half gone, and the
        // instruction that produces it is the one to look at - cheaper than reading every 32-bit
        // form in the backend and guessing.
        if (p->thread_of && env_once("E2_TRACE_THREAD", &g_sw_thread)) {
            static long young = 0;
            if (young++ < 200000) {
                for (int r = 0; r < 31; r++) {
                    if (p->m.cpu.x[r] != 0x872ca4ull) continue;
                    uint32_t word = 0;
                    e2_memory_read(&p->m.mem, pc_here, &word, 4);
                    fprintf(stderr, "[trunc] x%d set to 0x872ca4 by insn=0x%08x at pc=0x%llx "
                                    "(sp=0x%llx x28=0x%llx x29=0x%llx)\n",
                            r, word, (unsigned long long)pc_here,
                            (unsigned long long)p->m.cpu.sp,
                            (unsigned long long)p->m.cpu.x[28],
                            (unsigned long long)p->m.cpu.x[29]);
                }
            }
        }
        // A chdir inside the step changed env.cwd; keep the process copy in step so
        // the change survives to the next scheduling turn.
        // Only a chdir moves it, and chdir sets the flag. Comparing the strings after every
        // instruction cost 10 ns of 86 for a value that changes a handful of times a run.
        if (env.cwd_changed) {
            env.cwd_changed = 0;
            snprintf(p->pc.cwd, sizeof(p->pc.cwd), "%s", env.cwd);
            snprintf(g_cur_cwd, sizeof(g_cur_cwd), "%s", p->pc.cwd);
        }
        if (g_shadow_on) {
            const uint32_t w = pre_insn;
            const bool is_bl = (w & 0xFC000000u) == 0x94000000u;
            const bool is_blr = (w & 0xFFFFFC1Fu) == 0xD63F0000u;
            const bool is_ret = (w & 0xFFFFFC1Fu) == 0xD65F0000u && ((w >> 5) & 0x1F) == 30;
            if (is_bl || is_blr) {
                if (g_shadow_n < 48) {
                    g_shadow[g_shadow_n].call_pc = pre_pc;
                    g_shadow[g_shadow_n].ret_pc = pre_pc + 4;
                    g_shadow[g_shadow_n].x0 = p->m.cpu.x[0];
                    g_shadow_n++;
                }
            } else if (is_ret && g_shadow_n > 0) {
                g_shadow_n--;
            }
        }
        if (env_once("E2_TRACE_AFTER", &g_sw_after) && pre_pc == 0x50013e94) {
            unsigned char k[8] = {0};
            e2_memory_read(&p->m.mem, 0x1065c050ULL, k, 8);
            fprintf(stderr, "[after-memset]:");
            for (int q = 0; q < 8; q++) fprintf(stderr, " %02x", k[q]);
            fprintf(stderr, "\n");
        }
        if (st == E2_SYSCALL) {
            const uint64_t pn = p->m.cpu.x[8];
            if (env_once("E2_TRACE_PIPE", &g_sw_pipe) && (pn == 23 || pn == 24 || pn == 59 || pn == 220 || pn == 260 || pn == 221))
                fprintf(stderr, "[p%d] sys %llu a0=%llu a1=%llu a2=%llu\n", p->pid,
                        (unsigned long long)pn, (unsigned long long)p->m.cpu.x[0],
                        (unsigned long long)p->m.cpu.x[1], (unsigned long long)p->m.cpu.x[2]);
            syscalls_seen++;
            if (env_once("E2_TRACE_MAP", &g_sw_map) && (p->m.cpu.x[8] == 215 || p->m.cpu.x[8] == 222)) {
                const uint64_t a0 = p->m.cpu.x[0], a1 = p->m.cpu.x[1];
                if (p->m.cpu.x[8] == 215) {
                    fprintf(stderr, "[munmap] 0x%llx len=0x%llx\n",
                            (unsigned long long)a0, (unsigned long long)a1);
                } else {
                    fprintf(stderr, "[mmap] hint=0x%llx len=0x%llx prot=%llu\n",
                            (unsigned long long)a0, (unsigned long long)a1,
                            (unsigned long long)p->m.cpu.x[2]);
                }
            }
            // Arguments have to be read before the call: x0 holds the result after.
            const uint64_t s_a0 = p->m.cpu.x[0];
            const uint64_t s_a1 = p->m.cpu.x[1];
            const uint64_t s_a2 = p->m.cpu.x[2];
            st = e2_service_syscall(&p->m, &env);
            const long long s_ret = (long long)p->m.cpu.x[0];
            if (getenv("E2_TRACE_ALL"))
                fprintf(stderr, "[p%d] sys %llu a0=0x%llx a1=0x%llx a2=0x%llx -> %lld\n", p->pid,
                        (unsigned long long)pn, (unsigned long long)s_a0,
                        (unsigned long long)s_a1, (unsigned long long)s_a2, s_ret);
            if (getenv("E2_TRACE_RET") && s_ret < 0)
                fprintf(stderr, "[p%d] sys %llu a0=0x%llx a1=0x%llx a2=0x%llx -> %lld\n", p->pid,
                        (unsigned long long)pn, (unsigned long long)s_a0,
                        (unsigned long long)s_a1, (unsigned long long)s_a2, s_ret);
            if (st == E2_HALTED) {
                if (p->clear_child_tid != 0) {
                    // CLONE_CHILD_CLEARTID: the kernel zeroes the word and wakes its futex before the thread
                    // is gone. musl's pthread_join waits on that word; zeroing it only after the scheduler
                    // forgets the thread would leave the joiner waiting for a change nobody makes.
                    const uint32_t zero = 0;
                    e2_memory_write(&p->m.mem, p->clear_child_tid, &zero, sizeof(zero));
                    p_futex_wake(NULL, p->clear_child_tid, 0x7fffffff);
                    p->clear_child_tid = 0;
                }
                p->alive = 0;
                break;
            }
            if (st != E2_OK) {
                {
                    uint32_t word = 0;
                    e2_memory_read(&p->m.mem, p->m.cpu.pc, &word, 4);
                    // Name the region the faulting pc lives in. Without it a
                    // pc inside a shared library is just a number.
                    {
                        const uint64_t fpc = p->m.cpu.pc;
                        for (unsigned k = 0; k < p->m.mem.count; k++) {
                            const e2_region *rg = &p->m.mem.regions[k];
                            if (fpc >= rg->base && fpc < rg->base + rg->size) {
                                snprintf(g_reason, sizeof(g_reason), "[pc in region base=0x%llx size=0x%llx] ",
                                         (unsigned long long)rg->base, (unsigned long long)rg->size);
                                break;
                            }
                        }
                    }
                    snprintf(g_reason + strlen(g_reason), sizeof(g_reason) - strlen(g_reason),
                             "%s pid=%d pc=0x%llx insn=0x%08x",
                             p->m.ctx.reason ? p->m.ctx.reason : "?", p->pid,
                             (unsigned long long)p->m.cpu.pc, word);
                }
                g_fault = 1;
                if (getenv("E2_TRACE_HIST")) {
                    fprintf(stderr, "[hist] last %u steps before 0x%llx:\n", hist_n,
                            (unsigned long long)p->m.cpu.pc);
                    for (unsigned k = 0; k < hist_n; k++) {
                        const unsigned idx = (hist_at + 256 - hist_n + k) % 256;
                        fprintf(stderr, "  pc=0x%llx insn=0x%08llx x0=0x%llx x1=0x%llx x19=0x%llx x20=0x%llx x23=0x%llx\n",
                                (unsigned long long)hist[idx].pc,
                                (unsigned long long)hist[idx].insn,
                                (unsigned long long)hist[idx].x0,
                                (unsigned long long)hist[idx].x1,
                                (unsigned long long)hist[idx].x19,
                                (unsigned long long)hist[idx].x20,
                                (unsigned long long)hist[idx].x23);
                    }
                }
                if (env_once("E2_TRACE_GREP", &g_sw_dbg8)) {
                    fprintf(stderr, "[fault] pid=%d regions=%u\n", p->pid, p->m.mem.count);
                    for (unsigned k = 0; k < p->m.mem.count; k++)
                        fprintf(stderr, "   [%u] 0x%llx + 0x%llx\n", k,
                                (unsigned long long)p->m.mem.regions[k].base,
                                (unsigned long long)p->m.mem.regions[k].size);
                }
                break;
            }
            continue;
        }
        if (st != E2_OK) {
            snprintf(g_reason, sizeof(g_reason),
                     "%s addr=0x%llx pid=%d pc=0x%llx insn=0x%08x x0=0x%llx x1=0x%llx x2=0x%llx x5=0x%llx x6=0x%llx x19=0x%llx x21=0x%llx x30=0x%llx sp=0x%llx",
                     p->m.ctx.reason ? p->m.ctx.reason : "?",
                     (unsigned long long)p->m.ctx.fault_addr, p->pid,
                     (unsigned long long)p->m.cpu.pc,
                     (unsigned)({ uint32_t w_ = 0;
                                  e2_memory_read(&p->m.mem, p->m.cpu.pc, &w_, 4); w_; }),
                     (unsigned long long)p->m.cpu.x[0], (unsigned long long)p->m.cpu.x[1],
                     (unsigned long long)p->m.cpu.x[2],
                     (unsigned long long)p->m.cpu.x[5], (unsigned long long)p->m.cpu.x[6],
                     (unsigned long long)p->m.cpu.x[19],
                     (unsigned long long)p->m.cpu.x[21],
                     (unsigned long long)p->m.cpu.x[30],
                     (unsigned long long)p->m.cpu.sp);
                if (getenv("E2_DUMP_REGIONS")) {
                    for (size_t ri = 0; ri < p->m.mem.count; ri++) {
                        const e2_region *r = &p->m.mem.regions[ri];
                        fprintf(stderr, "  region %zu: 0x%llx + 0x%zx prot=%d\n", ri,
                                (unsigned long long)r->base, r->size, r->prot);
                    }
                }
            g_fault = 1;
            if (getenv("E2_TRACE_STACK")) dump_shadow("fault");
            if (getenv("E2_TRACE_OBJFAULT")) {
                const uint64_t o = p->m.cpu.x[19];
                fprintf(stderr, "[objfault] struct at 0x%llx:\n", (unsigned long long)o);
                for (uint64_t off = 0; off < 0x40; off += 8) {
                    uint64_t v = 0;
                    if (e2_memory_read(&p->m.mem, o + off, &v, 8) != 0) {
                        fprintf(stderr, "   +0x%02llx <unmapped>\n", (unsigned long long)off);
                        break;
                    }
                    fprintf(stderr, "   +0x%02llx = 0x%llx\n",
                            (unsigned long long)off, (unsigned long long)v);
                }
            }
            if (env_once("E2_TRACE_REGIONS", &g_sw_dbg6)) {
                fprintf(stderr, "[regions] %u in use (max %d)\n",
                        p->m.mem.count, E2_MAX_REGIONS);
                for (unsigned k = 0; k < p->m.mem.count; k++) {
                    const e2_region *rg = &p->m.mem.regions[k];
                    const uint64_t lo = rg->base, hi = rg->base + rg->size;
                    fprintf(stderr, "[region] 0x%llx..0x%llx prot=%d%s\n",
                            (unsigned long long)lo, (unsigned long long)hi, rg->prot,
                            (lo <= 0x10006000ULL && 0x10006000ULL < hi) ? "  <-- covers fault" : "");
                }
            }
            if (getenv("E2_TRACE_CODE")) {
                // The binary on disk and the image in memory are not always at
                // the same offsets, so disassembling the file can mislead. Dump
                // what is actually executing.
                const uint64_t at = p->m.cpu.pc;
                const char *range_env = getenv("E2_CODE_BACK");
                const uint64_t back = range_env ? strtoull(range_env, NULL, 0)
                                                : (at > 48 ? 48 : 0);
                const uint64_t from = (at > back) ? at - back : 0;
                fprintf(stderr, "[code] around pc=0x%llx:\n", (unsigned long long)at);
                for (uint64_t a = from; a < at + 48; a += 16) {
                    uint32_t w[4] = {0, 0, 0, 0};
                    e2_memory_read(&p->m.mem, a, w, 16);
                    fprintf(stderr, "  0x%llx: %08x %08x %08x %08x\n",
                            (unsigned long long)a, w[0], w[1], w[2], w[3]);
                }
            }
            if (getenv("E2_TRACE_TABLE")) {
                // Summarise the array the faulting code indexed: a table that is
                // entirely zero was never filled, whereas a sparse one means a
                // specific slot is missing.
                const uint64_t base = p->m.cpu.x[19];
                unsigned nonzero = 0, total = 0;
                for (uint64_t off = 0; off < 4096; off += 8) {
                    uint64_t w = 0;
                    if (e2_memory_read(&p->m.mem, base + off, &w, 8) != 0) break;
                    total++;
                    if (w) nonzero++;
                }
                fprintf(stderr, "[table] base=0x%llx words=%u nonzero=%u\n",
                        (unsigned long long)base, total, nonzero);
            }
            if (getenv("E2_TRACE_HIST")) {
                fprintf(stderr, "[hist] last %u steps:\n", hist_n);
                for (unsigned k = 0; k < hist_n; k++) {
                    const unsigned hidx = (hist_at + 256 - hist_n + k) % 256;
                    fprintf(stderr, "  pc=0x%llx insn=0x%08llx x0=0x%llx x1=0x%llx x19=0x%llx x20=0x%llx x23=0x%llx\n",
                            (unsigned long long)hist[hidx].pc,
                            (unsigned long long)hist[hidx].insn,
                            (unsigned long long)hist[hidx].x0,
                            (unsigned long long)hist[hidx].x1,
                            (unsigned long long)hist[hidx].x19,
                            (unsigned long long)hist[hidx].x20,
                            (unsigned long long)hist[hidx].x23);
                }
            }
            if (env_once("E2_TRACE_GREP", &g_sw_dbg8)) {
                fprintf(stderr, "[fault] pid=%d regions=%u\n", p->pid, p->m.mem.count);
                for (unsigned k = 0; k < p->m.mem.count; k++)
                    fprintf(stderr, "   [%u] 0x%llx + 0x%llx\n", k,
                            (unsigned long long)p->m.mem.regions[k].base,
                            (unsigned long long)p->m.mem.regions[k].size);
            }
            break;
        }
    }
    // A run that faults never reaches p_exit, so a partial recording would be
    // lost exactly when it is most wanted - the trace up to the fault.
    trace_flush();
    p->running = was_running;
    g_dbg_pid = saved_pid;
    return p->exit_status;
}

// Dumps the structures the faulting instruction was reading. The evaluation loop keeps its
// frame in x5, and x24 points at the thread state that held it, so between them the bad
// pointer and its origin are both visible.
// Scans guest memory for a byte pattern and prints where it lives.
//
// Written to find a buffer that something had corrupted two bytes at a time: knowing the
// address is what makes E2_WATCH useful, because the watch reports every write to it.
static void scan_guest_for(const e2_machine *m, const char *needle) {
    const size_t n = strlen(needle);
    if (n == 0) return;
    for (unsigned r = 0; r < m->mem.count; r++) {
        const e2_region *reg = &m->mem.regions[r];
        const size_t step = 1;
        for (size_t off = 0; off + n <= reg->size; off += step) {
            uint8_t buf[256];
            if (n > sizeof(buf)) break;
            if (e2_memory_read(&m->mem, reg->base + off, buf, n) != 0) continue;
            if (memcmp(buf, needle, n) == 0) {
                fprintf(stderr, "[scan] %s at 0x%llx (region base 0x%llx)\n",
                        needle, (unsigned long long)(reg->base + off),
                        (unsigned long long)reg->base);
                return;
            }
        }
    }
    fprintf(stderr, "[scan] %s not found\n", needle);
}

static void dump_fault_state(const e2_machine *m)
{
    const unsigned regs[4] = {5, 24, 19, 1};
    for (unsigned i = 0; i < 4; i++) {
        const uint64_t addr = m->cpu.x[regs[i]];
        uint64_t head = 0;
        if (e2_memory_read(&m->mem, addr, &head, 8) != 0) {
            fprintf(stderr, "[fault] [x%u] at 0x%llx unreadable%c", regs[i],
                    (unsigned long long)addr, 10);
            continue;
        }
        fprintf(stderr, "[fault] [x%u]=0x%llx%c", regs[i], (unsigned long long)head, 10);
    }
    {
        // Raw bytes around x24: if the pointer it yields is one byte off the aligned value
        // that holds a valid pointer, the struct itself is being read one byte early.
        uint8_t raw[40];
        const uint64_t at = m->cpu.x[24] - 8;
        if (e2_memory_read(&m->mem, at, raw, sizeof raw) == 0) {
            fprintf(stderr, "[fault] bytes@0x%llx:", (unsigned long long)at);
            for (unsigned j = 0; j < sizeof raw; j++) fprintf(stderr, " %02x", raw[j]);
            fprintf(stderr, "%c", 10);
        }
    }
    {
        // The frame pointer in x5 came out odd, so compare what the fields would look like
        // at the nearby aligned bases: if an aligned base yields plausible pointers, the
        // fault is in how the pointer was computed rather than in the frame's contents.
        const uint64_t bases[4] = {(m->cpu.x[5] & ~7ULL) - 8, (m->cpu.x[5] & ~7ULL),
                                   (m->cpu.x[5] & ~7ULL) + 8, (m->cpu.x[5] & ~7ULL) + 16};
        for (unsigned b = 0; b < 4; b++) {
            uint64_t got = 0;
            if (e2_memory_read(&m->mem, bases[b] + 0x28, &got, 8) == 0)
                fprintf(stderr, "[fault] [0x%llx+0x28] = 0x%llx%c",
                        (unsigned long long)bases[b], (unsigned long long)got, 10);
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        const unsigned which = (i == 0) ? 5u : 24u;
        const uint64_t base = m->cpu.x[which];
        uint64_t fields[8];
        if (e2_memory_read(&m->mem, base, fields, sizeof fields) != 0) {
            continue;
        }
        fprintf(stderr, "[fault] x%u struct at 0x%llx:%c", which,
                (unsigned long long)base, 10);
        for (unsigned w = 0; w < 8; w++) {
            fprintf(stderr, "   +0x%02x = 0x%016llx (align %u)%c", w * 8,
                    (unsigned long long)fields[w], (unsigned)(w * 0) + 0, 10);
        }
    }
}

// Library entry points. The command-line harness and the iOS app run the same code; the app
// needs to point the guest root at its bundle and call in without owning main().
void e2_set_root(const char *path) {
    if (path != NULL && path[0] != '\0') ROOT = path;
}

struct session_writer {
    int commands;
    int to_guest;
    char sentinel[64];
};

/// Feeds the guest shell one command at a time from the app's channel.
///
/// A thread rather than a loop in the main path: the guest blocks in read() until a command arrives,
/// which is exactly what a shell should do, and the main thread stays inside run_proc. An earlier
/// version made the descriptor non-blocking and yielded back to the caller instead - but the guest
/// was then left retrying a read that returned EAGAIN, and spun to the instruction cap between
/// commands.
static void *session_writer_main(void *arg) {
    struct session_writer *w = arg;
    unsigned long long round = 0;
    char line[4096];
    for (;;) {
        size_t got = 0;
        bool have = false;
        while (got < sizeof(line) - 1) {
            char ch;
            const ssize_t r = read(w->commands, &ch, 1);
            if (r <= 0) break;
            have = true;
            if (ch == '\n') break;
            line[got++] = ch;
        }
        line[got] = '\0';
        if (!have && got == 0) break;
        // The marker goes to the shell's stderr, which a session sends to its own file. Putting it
        // on stdout put it in the same file the caller reads, which is why the first attempt's
        // framing could not be separated from the output it was framing.
        round++;
        char framed[4400];
        snprintf(framed, sizeof(framed), "%s\necho %s_%llu >&2\n", line, w->sentinel, round);
        if (write(w->to_guest, framed, strlen(framed)) < 0) break;
    }
    // End of input for the shell. Closing the write end is what lets it exit rather than wait.
    close(w->to_guest);
    return NULL;
}

/// Reads the guest's output back and hands each command's slice to the caller.
///
/// `from_guest` is a duplicate of the file the shell's stdout goes to. fstat reports how much has
/// been written without touching the offset that descriptor shares with fd 1 - lseek(SEEK_END) moved
/// it, and the guest's next write then landed where the seek had left off.

#ifndef E2_AS_LIBRARY
int main(int argc, char **argv) {
    // A ceiling on what the command may write, so the bridge can bound storage use. Set here as
    // well as in the bridge so the mechanism can be exercised on the command line, where the
    // difference between "the write failed" and "the file is enormous" is otherwise invisible.
    if (getenv("E2_MAX_OUTPUT_MB")) {
        const unsigned long long mb = strtoull(getenv("E2_MAX_OUTPUT_MB"), NULL, 0);
        if (mb > 0) {
            struct rlimit lim = { mb << 20, mb << 20 };
            setrlimit(RLIMIT_FSIZE, &lim);
        }
    }
    if (getenv("E2_CANCEL_AFTER_MS")) {
        pthread_t thread;
        const long ms = atol(getenv("E2_CANCEL_AFTER_MS"));
        if (ms > 0 && pthread_create(&thread, NULL, cancel_after_thread, (void *)ms) == 0) {
            pthread_detach(thread);
        }
    }
    if (getenv("E2_WATCHDOG")) {
        signal(SIGALRM, watchdog_dump);
        alarm((unsigned)atoi(getenv("E2_WATCHDOG")));
    }
#else
int e2_rune_main(int argc, char **argv) {
#endif
    // E2_ROOT has to move the guest root itself, not just the /proc seed below. It only did the
    // latter, so pointing it at a different rootfs still resolved guest paths against the
    // built-in one - the wrong root's scripts ran and the output looked plausible.
    if (getenv("E2_ROOT") != NULL) {
        e2_set_root(getenv("E2_ROOT"));
    }
    const char *path = argc > 1 ? argv[1] : "/tmp/bbs/bin/busybox.static";
    g_self_path = path;
    fd_init();
    epoll_release_all();
    // The process table is cleared at the start of a run, not only at the end of one.
    //
    // Without this, a run in a process that had already run something inherited its processes: a
    // session leaves procs[1] alive, and the next run found a live process whose machine belonged to
    // a finished one. On the command line every process runs once and never noticed; under XCTest,
    // where a hundred runs share one process, that is what crashed the host - twice a run, right
    // after the session test, with the session's own assertions green.
    for (int i = 0; i < E2_MAX_PROCS; i++) {
        if (procs[i].used) {
            e2_machine_destroy(&procs[i].m);
            fd_table_release(i);
        }
        memset(&procs[i], 0, sizeof(procs[i]));
    }
    memset(&procs[0], 0, sizeof(procs[0]));
    // Populate the guest's /proc once, as a kernel would. The root comes from the
    // same place host_path uses, so E2_ROOT still applies.
    {
        const char *root = getenv("E2_ROOT");
        // Both writable directories, created before anything tries to open a file inside them.
        mkdir(guest_tmp_dir(), 0700);
        mkdir(guest_tmp_for_proc(), 0700);
        seed_proc(root != NULL ? root : "/tmp/alpine-root");
    }
    e2_machine m;
    e2_machine_init(&m, 0, E2_GUEST_RAM);

    // Automatic: run_proc nests, so a static buffer would be shared across subshells.
    char args[ARG_COUNT][ARG_MAX]; int nargs = 0;
    // argv[0] must be the program's own name: busybox picks an applet from it and
    // python prints it in usage text, so a hardcoded name lies to both.
    {
        // busybox dispatches an applet from argv[0], so it needs the bare name. Everything
        // else needs the path it was started with: CPython derives sys.path from this
        // string and, given a bare "python3.12", concludes the executable is unknown and
        // falls back to the working directory. That was worth two separate failures.
        const char *base = strrchr(path, '/');
        const bool busybox_name = base != NULL && strncmp(base + 1, "busybox", 7) == 0;
        const char *override = getenv("E2_ARGV0");
        // The guest's view of its own path, not the host path the harness loaded from.
        const char *gp = path;
        const size_t rl = strlen(ROOT);
        if (rl > 0 && strncmp(path, ROOT, rl) == 0) {
            gp = path + rl;
            if (*gp == '\0') gp = "/";
        }
        const char *want = override ? override
                                    : (busybox_name && base ? base + 1 : gp);
        snprintf(args[nargs++], sizeof(args[0]), "%s", want);
    }
    for (int i = 2; i < argc && nargs < ARG_COUNT; i++)
        snprintf(args[nargs++], sizeof(args[0]), "%s", argv[i]);
    char envs[64][ARG_MAX]; int nenv = 0;
    // E2_MIN_ENV=1 passes no environment at all. If an applet behaves
    // differently without it, the cause is the stack layout or environ rather
    // than the code being exercised.
    if (getenv("E2_MIN_ENV") != NULL) {
        goto env_done;
    }
    snprintf(envs[nenv++], sizeof(envs[0]), "PATH=/bin:/sbin:/usr/bin:/usr/sbin");
    snprintf(envs[nenv++], sizeof(envs[0]), "HOME=/root");
    snprintf(envs[nenv++], sizeof(envs[0]), "TERM=xterm");
    snprintf(envs[nenv++], sizeof(envs[0]), "PWD=/");
    // E2_NO_LANG exists to test whether a failing applet is taking a locale
    // path: several text tools consult LANG before compiling a pattern.
    if (getenv("E2_NO_LANG") == NULL) {
        // E2_LANG wins, then the host's own LANG, then C. The order matters: a host that
        // needs a UTF-8 locale must be able to say so, and CPython takes a different argv
        // conversion path per locale - one of which truncates long arguments.
        // LC_ALL wins over LANG for every category, so when the host sets it the guest has to
        // see it too - otherwise an LC_ALL=C.UTF-8 with LANG=C in the parent still puts the guest
        // in the C locale, which is the configuration where CPython truncates its own argv.
        const char *all = getenv("LC_ALL");
        if (all != NULL && all[0] != '\0') {
            snprintf(envs[nenv++], sizeof(envs[0]), "LC_ALL=%s", all);
        }
        const char *lang = getenv("E2_LANG");
        if (lang == NULL) lang = getenv("LANG");
        // C.UTF-8, not C, when the caller named no locale.
        //
        // Under the C locale CPython converts its own argv through musl's single-byte path, and
        // that path is wrong here: `-c 'print("abc")'` arrives as the one character `p`, and the
        // guest reports `NameError: name 'p' is not defined`. Every argument a caller passes is
        // damaged the same way. The app was protected because the bridge sets LC_ALL first; the
        // command line was not, and neither is anything else that starts a run with no locale.
        snprintf(envs[nenv++], sizeof(envs[0]), "LANG=%s", lang ? lang : "C.UTF-8");
    }
    // Pass Python's own knobs through, so the guest can be pointed at a
    // rootfs without rebuilding the harness.
    {
        static const char *passthrough[] = {"PYTHONHOME", "PYTHONPATH", "PYTHONNOUSERSITE"};
    // PYTHONPYCACHEPREFIX is deliberately not passed through.
    //
    // The bridge sets it and this list drops it, which looked like an oversight. Passing it through
    // made `import asyncio` take 155 seconds against 24, because the writable prefix has no compiled
    // bytecode: Python recompiled the standard library and wrote the results, while the bundle's own
    // __pycache__ - which it would otherwise have used - sat unread. The inert setting is what makes
    // the shipped bytecode the one that gets used.
        for (unsigned i = 0; i < sizeof(passthrough) / sizeof(passthrough[0]); i++) {
            const char *v = getenv(passthrough[i]);
            if (v != NULL && nenv < 64) {
                snprintf(envs[nenv], sizeof(envs[0]), "%s=%s", passthrough[i], v);
                nenv++;
            }
        }
    }

env_done:
    if (start_image(&m, path, args, nargs, envs, nenv) != 0) {
        fprintf(stderr, "cannot load %s\n", path);
        return 1;
    }

    if (getenv("E2_TRACE_ARGV")) {
        fprintf(stderr, "[argv] path=\"%s\" nargs=%d\n", path, nargs);
        for (int i = 0; i < nargs && i < 4; i++)
            fprintf(stderr, "[argv] %d = \"%s\"\n", i, args[i]);
    }
    // Hand the loaded image to the process table and run it as pid 1.
    procs[1].used = 1;
    fd_table_copy(1, 0);
    procs[1].pc.fdtab = 1;
    procs[1].pid = 1;
    procs[1].ppid = 0;
    procs[1].alive = 1;
    procs[1].m = m;
    g_shadow_on = getenv("E2_TRACE_STACK") != NULL;
    {
        const char *w = getenv("E2_WATCH");
        if (w != NULL) {
            g_watch_addr = strtoull(w, NULL, 0);
            e2_memory_read(&procs[1].m.mem, g_watch_addr, &g_watch_prev, 8);
        }
    }
    // Session mode only has the yield so far: the loop that uses it is the next piece of work.
    g_session_mode = getenv("E2_SESSION") != NULL;
    int session_pipe[2] = {-1, -1};
    int session_in = -1;
    int session_out = -1, session_commands = -1;
    if (g_session_mode) {
        // The app's channel, saved before the guest's stdin replaces fd 0. It reads command lines
        // and the loop below turns them into writes on the guest's side.
        session_commands = dup(STDIN_FILENO);
        if (pipe(session_pipe) != 0) {
            fprintf(stderr, "e2: session: pipe: %s\n", strerror(errno));
            return 1;
        }
        if (dup2(session_pipe[0], STDIN_FILENO) < 0) {
            fprintf(stderr, "e2: session: stdin: %s\n", strerror(errno));
            return 1;
        }
        close(session_pipe[0]);
        session_in = session_pipe[1];
        session_out = dup(STDOUT_FILENO);
        // Left blocking, deliberately. An earlier version made this non-blocking so that a read
        // with nothing in it would return and the caller could write the next command - but the
        // guest then got EAGAIN, the yield ended the run before any command had arrived, and the
        // buffered command only executed at EOF. With a writer thread feeding the pipe, a blocking
        // read is what a shell should do and what keeps the session alive.
    }
    int status = 0;
    if (g_session_mode) {
        // stderr goes to its own file when the caller names one, so the completion marker never
        // lands in the output.
        const char *mark_path = getenv("E2_SESSION_MARK");
        int mark_fd = -1;
        int saved_err = -1;
        if (mark_path != NULL) {
            mark_fd = open(mark_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (mark_fd >= 0) {
                // The harness's own diagnostics go to the original stderr, not into the marker
                // file: the summary line and a blank line were being counted as markers.
                saved_err = dup(STDERR_FILENO);
                dup2(mark_fd, STDERR_FILENO);
            }
        }

        char sentinel[64];
        unsigned long long seed = 0;
        unsigned char rnd[8] = {0};
        FILE *ur = fopen("/dev/urandom", "rb");
        if (ur != NULL) {
            if (fread(rnd, 1, sizeof(rnd), ur) != sizeof(rnd)) memset(rnd, 0, sizeof(rnd));
            fclose(ur);
        }
        for (int i = 0; i < 8; i++) seed = (seed << 8) | rnd[i];
        if (seed == 0) seed = (unsigned long long)time(NULL) ^ ((unsigned long long)getpid() << 32);
        snprintf(sentinel, sizeof(sentinel), "__e2_%llx__", seed);

        struct session_writer writer = {session_commands, session_in, ""};
        snprintf(writer.sentinel, sizeof(writer.sentinel), "%s", sentinel);
        pthread_t feeder;
        const bool threaded = pthread_create(&feeder, NULL, session_writer_main, &writer) == 0;
        if (!threaded) {
            fprintf(stderr, "e2: session: no thread to feed the shell\n");
            return 1;
        }
        // The guest blocks in read() until the writer has something; the run ends when it exits.
        status = run_proc(1);
        pthread_join(feeder, NULL);
        if (saved_err >= 0) {
            fflush(stderr);
            dup2(saved_err, STDERR_FILENO);
            close(saved_err);
        }
        if (g_fault) {
            fprintf(stderr, "e2: session ended (%s)\n", g_reason);
            status = 1;
        }
        close(session_out);
        close(session_commands);
    } else {
        // run_proc returns when the process yields - a parked futex sets the budget to zero - as well as
        // when it finishes. Calling it once meant the first yield ended the run: that is what
        // Thread.start() produced. Re-enter while the process is alive and nothing has faulted.
        for (int re = 0;; re++) {
            // The top-level process runs without a budget, but a parked futex sets g_proc_budget to 0 to end
            // the turn and it stays 0. Re-entering with that value makes run_proc break on its first check
            // without executing an instruction, so the loop spins. Restore the budget before each entry.
            g_proc_budget = -1;
            status = run_proc(1);
            if (getenv("E2_TRACE_REENTRY") && re < 8)
                fprintf(stderr, "[reentry %d] pc=0x%llx alive=%d instr=%llu fault=%d\n", re,
                        (unsigned long long)procs[1].m.cpu.pc, procs[1].alive,
                        (unsigned long long)procs[1].m.instructions, g_fault);
            if (g_fault || !procs[1].alive) break;
        }
    }
    (void)status;
    if (getenv("E2_TRACE_WAITSUM"))
        fprintf(stderr, "[waitsum] calls=%d ok=%d echild=%d\n",
                g_wait_calls, g_wait_ok, g_wait_echild);
    if (getenv("E2_TRACE_WAITSUM"))
        fprintf(stderr, "[waitsum] calls=%d ok=%d echild=%d\n",
                g_wait_calls, g_wait_ok, g_wait_echild);
    if (getenv("E2_SCAN")) {
        scan_guest_for(&procs[1].m, getenv("E2_SCAN"));
    }
    if (g_fault && getenv("E2_DUMP_AT_FAULT")) {
        dump_fault_state(&procs[1].m);
    }
    // Which regions sit near the address that could not be read. Without this the fault line says only that
    // something is missing, and the question is always what is there instead.
    if (g_fault && getenv("E2_DUMP_FAULT_REGIONS")) {
        char buf[64];
        const char *w = getenv("E2_DUMP_FAULT_REGIONS");
        const uint64_t want = strtoull(w, NULL, 0);
        const uint64_t lo = want > 0x4000000ULL ? want - 0x4000000ULL : 0;
        const uint64_t hi = want + 0x4000000ULL;
        for (unsigned r = 0; r < procs[1].m.mem.count; r++) {
            const e2_region *rg = &procs[1].m.mem.regions[r];
            if (rg->base + rg->size < lo || rg->base > hi) continue;
            snprintf(buf, sizeof(buf), "0x%llx+0x%llx prot=%d",
                     (unsigned long long)rg->base, (unsigned long long)rg->size, rg->prot);
            fprintf(stderr, "[region near fault] %s %s\n", buf,
                    (want >= rg->base && want < rg->base + rg->size) ? "CONTAINS" : "");
        }
    }
    // The command-line harness prints a summary of what the run cost. As a library the caller
    // already has the status as a return value, and this line would land in the middle of the
    // guest's own output - which is exactly what made the first working iOS run look wrong.
#ifdef E2_AS_LIBRARY
    if (g_fault) {
        fprintf(stderr, "\n[fault] %s\n", g_reason);
    }
#else
    // The region table is a fixed array; a run that approaches its size is one allocation away
    // from failing for a reason that has nothing to do with memory being available.
    // stderr: the exit line is a report about the run, not part of what the guest printed, and
    // anything comparing output has to filter it otherwise.
    // The line says what the run did, not what the guest would have exited with. It printed
    // `exit 0` beside `FAULT reason=instruction cap` - the process returned 1, and the label said
    // otherwise, which is how a killed command reads as a successful one.
    fprintf(stderr, "\n[%s %d] instructions=%ld regions=%u/%u%s%s\n",
           g_fault ? "failed" : "exit",
           g_fault ? 1 : procs[1].exit_status,
           (long)procs[1].m.instructions, procs[1].m.mem.count, E2_MAX_REGIONS,
           g_fault ? " FAULT reason=" : "", g_fault ? g_reason : "");
#endif
    // The guest's own exit status, so a caller can branch on it. Returning zero always made every
    // run look successful: `rune busybox sh -c 'exit 3'` answered 0, which is invisible in a
    // script and lethal in a test suite that shells out.
    if (g_fault) return 1;
    return procs[1].exit_status & 0xFF;
}
