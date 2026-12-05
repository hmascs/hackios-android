/* SPDX-License-Identifier: GPL-3.0-or-later
 * Owned first-event controller for an explicitly unverified Darling baseline.
 * It dispatches a bounded selector-74 subset without reading guest instructions.
 */
#define _GNU_SOURCE
#include "protocol.h"
#include "first_stop.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/audit.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAP_LIMIT (1024u * 1024u)
#define DYLD_ENTRY_OFFSET UINT64_C(0x151b0)

_Static_assert(sizeof(long) == 8, "native AArch64 ptrace word required");
_Static_assert(sizeof(struct baseline_receipt) <= PIPE_BUF, "atomic receipt size");

static volatile sig_atomic_t active_child = -1;
static volatile sig_atomic_t expired;

struct map_record {
    uint64_t low, high, offset, inode;
    unsigned int dev_major, dev_minor;
    char permissions[5];
};
struct map_checks {
    bool saved, parsed, entry_rx, dyld_zero, main_header, comm_rw, comm_ro, stack_rw, own_rx;
    size_t bytes, lines;
    struct map_record entry, zero, main, comm, stack, own;
};
struct state {
    pid_t child;
    int initial_status, handoff_status, final_status, saved_errno, cleanup_errno;
    int observer_return, task_count;
    bool initial_stop, host_resumed, terminal_seen, reaped;
    bool receipt_received, receipt_valid, handoff_signal, handoff_pc;
    bool own_code_equal, frame_advanced, setup, observer_called;
    siginfo_t handoff_info;
    struct user_pt_regs handoff_frame;
    struct baseline_receipt receipt;
    struct map_checks maps;
    struct first_stop stop;
    const char *reason;
};

static const char *boolean(bool value) { return value ? "true" : "false"; }

static void watchdog(int number) {
    int saved = errno;
    (void)number;
    expired = 1;
    if (active_child > 0) (void)kill((pid_t)active_child, SIGKILL);
    errno = saved;
}

static bool terminal(int status) { return WIFEXITED(status) || WIFSIGNALED(status); }

static int wait_owned(pid_t child, int *status) {
    pid_t got;
    do { got = waitpid(child, status, 0); } while (got < 0 && errno == EINTR);
    if (got != child) {
        if (got >= 0) errno = ECHILD;
        return -1;
    }
    return 0;
}

static bool stopped_as(int status, int number) {
    return WIFSTOPPED(status) && WSTOPSIG(status) == number &&
           ((unsigned int)status >> 16) == 0;
}

static bool contains(const struct map_record *map, uint64_t start, uint64_t bytes) {
    return bytes && map->high > map->low && start >= map->low &&
           start < map->high && bytes <= map->high - start;
}

static bool file_matches(const struct map_record *map, const struct stat *file) {
    return map->dev_major == (unsigned int)major(file->st_dev) &&
           map->dev_minor == (unsigned int)minor(file->st_dev) &&
           map->inode == (uint64_t)file->st_ino;
}

static bool readable_executable(const struct map_record *map) {
    return map->permissions[0] == 'r' && map->permissions[2] == 'x';
}

static bool readable_writable(const struct map_record *map) {
    return map->permissions[0] == 'r' && map->permissions[1] == 'w';
}

static int proc_path(char *out, size_t capacity, pid_t child, const char *part) {
    int length = snprintf(out, capacity, "/proc/%jd/%s", (intmax_t)child, part);
    if (length < 0 || (size_t)length >= capacity) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

static int dyld_path(const char *main_path, char *out, size_t capacity) {
    const char suffix[] = "/sbin/launchd.ios";
    const char linker[] = "/usr/lib/dyld";
    size_t bytes = strlen(main_path), tail = sizeof(suffix) - 1;
    if (main_path[0] != '/' || bytes <= tail || strcmp(main_path + bytes - tail, suffix)) {
        errno = EINVAL; return -1;
    }
    size_t root = bytes - tail;
    if (root >= capacity || sizeof(linker) > capacity - root) {
        errno = ENAMETOOLONG; return -1;
    }
    memcpy(out, main_path, root);
    memcpy(out + root, linker, sizeof(linker));
    return 0;
}

static int read_receipt(int fd, struct baseline_receipt *receipt) {
    unsigned char *target = (unsigned char *)receipt;
    size_t done = 0;
    while (done < sizeof(*receipt)) {
        ssize_t got = read(fd, target + done, sizeof(*receipt) - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { if (got == 0) errno = EPROTO; return -1; }
        done += (size_t)got;
    }
    unsigned char extra;
    ssize_t got;
    do { got = read(fd, &extra, 1); } while (got < 0 && errno == EINTR);
    if (got > 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        if (got > 0) errno = EPROTO;
        return -1;
    }
    return 0;
}

static bool verify_ptr_munge(pid_t child,const struct baseline_receipt *r) {
    static const char prefix[]="ptr_munge=0x";
    char bytes[sizeof prefix+16];
    uint64_t address=r->table[9];
    if (sizeof bytes>r->stack_high-address) return false;
    for (size_t i=0;i<sizeof bytes;i+=sizeof(long)) {
        errno=0;
        long word=ptrace(PTRACE_PEEKDATA,child,(void *)(uintptr_t)(address+i),NULL);
        if (word==-1 && errno) return false;
        size_t len=sizeof bytes-i;
        memcpy(bytes+i,&word,len<sizeof word?len:sizeof word);
    }
    if (memcmp(bytes,prefix,sizeof prefix-1)) return false;
    bool nonzero=false;
    for (size_t i=sizeof prefix-1;i<sizeof bytes;++i) {
        if (!bytes[i]) return nonzero;
        if (!((bytes[i]>='0' && bytes[i]<='9') || (bytes[i]>='a' && bytes[i]<='f'))) return false;
        nonzero|=bytes[i]!='0';
    }
    return false;
}

static bool valid_receipt(const struct baseline_receipt *r) {
    if (r->magic != BASELINE_MAGIC || !r->entry || !r->main_header || !r->comm_low ||
        r->argc != 1 || r->envc != 1 || r->policy_blocks != 1 ||
        r->elfcalls_initialized != 1 || r->kernfd < 0 || r->kernfd > 9999 ||
        r->lifetime_fd < -1 || r->lifetime_fd > INT_MAX ||
        (r->lifetime_fd == -1 && r->original_pidfd_lifetime_branch != 1) || r->sp % 16 ||
        r->stack_high != GUEST_COMM_RO_BASE || r->stack_low >= r->stack_high || r->sp < r->stack_low || r->sp >= r->stack_high ||
        sizeof(r->table) > r->stack_high - r->sp) return false;
    return r->table[0] == r->main_header && r->table[1] == 1 && r->table[2] != 0 &&
           r->table[3] == 0 && r->table[4] != 0 && r->table[5] == 0 &&
           r->table[6] != 0 && r->table[7] != 0 && r->table[8] != 0 &&
           r->table[9] >= r->sp + sizeof(r->table) && r->table[9] < r->stack_high && r->table[10] == 0;
}

static int write_all(int fd, const void *data, size_t bytes) {
    const unsigned char *source = data;
    size_t done = 0;
    while (done < bytes) {
        ssize_t wrote = write(fd, source + done, bytes - done);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) { if (wrote == 0) errno = EIO; return -1; }
        done += (size_t)wrote;
    }
    return 0;
}

static int parse_map(char *line, struct map_record *map) {
    unsigned long long low, high, offset, inode;
    unsigned int dev_major, dev_minor;
    char permissions[5] = {0};
    int used = 0;
    int fields = sscanf(line, "%llx-%llx %4s %llx %x:%x %llu %n",
                        &low, &high, permissions, &offset, &dev_major, &dev_minor,
                        &inode, &used);
    if (fields != 7 || used <= 0 || high <= low || strlen(permissions) != 4 ||
        (permissions[0] != 'r' && permissions[0] != '-') ||
        (permissions[1] != 'w' && permissions[1] != '-') ||
        (permissions[2] != 'x' && permissions[2] != '-') ||
        (permissions[3] != 'p' && permissions[3] != 's')) {
        errno = EPROTO; return -1;
    }
    *map = (struct map_record){ .low = low, .high = high, .offset = offset,
        .inode = inode, .dev_major = dev_major, .dev_minor = dev_minor };
    memcpy(map->permissions, permissions, sizeof(permissions));
    return 0;
}

static int snapshot_maps(pid_t child, const struct baseline_receipt *r,
                         const struct stat *main_file, const struct stat *dyld_file,
                         const struct stat *own_file, struct map_checks *checks) {
    int input = -1, output = -1, result = -1;
    int saved = 0;
    char path[64];
    char *data = NULL;
    if (proc_path(path, sizeof(path), child, "maps")) goto finish;
    input = open(path, O_RDONLY | O_CLOEXEC);
    if (input < 0) goto finish;
    data = malloc(MAP_LIMIT + 1u);
    if (!data) goto finish;
    while (checks->bytes < MAP_LIMIT) {
        ssize_t got = read(input, data + checks->bytes, MAP_LIMIT - checks->bytes);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) goto finish;
        if (got == 0) break;
        checks->bytes += (size_t)got;
    }
    /* Reject the limit itself rather than reading a byte beyond the budget. */
    if (!checks->bytes || checks->bytes == MAP_LIMIT) { errno = E2BIG; goto finish; }
    data[checks->bytes] = 0;
    if (memchr(data, 0, checks->bytes)) { errno = EPROTO; goto finish; }
    output = open("child.maps", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (output < 0 || write_all(output, data, checks->bytes)) goto finish;
    if (close(output)) { output = -1; goto finish; }
    output = -1;
    checks->saved = true;
    char *line = data;
    while (*line) {
        char *next = strchr(line, '\n');
        if (next) *next = 0;
        struct map_record map;
        if (!*line || parse_map(line, &map)) goto finish;
        ++checks->lines;
        if (contains(&map, r->entry, 1) && readable_executable(&map) &&
            file_matches(&map, dyld_file)) {
            checks->entry_rx = true; checks->entry = map;
        }
        if (map.offset == 0 && file_matches(&map, dyld_file) && map.permissions[0] == 'r') {
            if (checks->dyld_zero) { errno = EPROTO; goto finish; }
            checks->dyld_zero = true; checks->zero = map;
        }
        if (map.low == r->main_header && map.offset == 0 && file_matches(&map, main_file) &&
            map.permissions[0] == 'r' && map.permissions[1] == '-') {
            checks->main_header = true; checks->main = map;
        }
        /* protocol.h carries a commpage address, not an invented byte length. */
        if (contains(&map, r->comm_low, 1) && readable_writable(&map)) {
            checks->comm_rw = true; checks->comm = map;
        }
        if (map.low == GUEST_COMM_RO_BASE && map.high == GUEST_COMM_RO_BASE + GUEST_PAGE_BYTES &&
            !map.inode && !strcmp(map.permissions,"r--p")) checks->comm_ro = true;
        if (contains(&map, r->stack_low, r->stack_high - r->stack_low) && readable_writable(&map)) {
            checks->stack_rw = true; checks->stack = map;
        }
        if (contains(&map, (uintptr_t)baseline_owned_brk, 8) && readable_executable(&map) &&
            map.permissions[1] == '-' && file_matches(&map, own_file)) {
            checks->own_rx = true; checks->own = map;
        }
        if (!next) break;
        line = next + 1;
    }
    checks->parsed = true;
    if (!checks->entry_rx || !checks->dyld_zero || !checks->main_header ||
        !checks->comm_rw || !checks->comm_ro || !checks->stack_rw || !checks->own_rx ||
        checks->zero.low > UINT64_MAX - DYLD_ENTRY_OFFSET ||
        r->entry != checks->zero.low + DYLD_ENTRY_OFFSET) {
        errno = EPROTO; goto finish;
    }
    result = 0;
finish:
    saved = errno;
    if (input >= 0 && close(input) && result == 0) { saved = errno; result = -1; }
    if (output >= 0 && close(output) && result == 0) { saved = errno; result = -1; }
    free(data);
    errno = saved;
    return result;
}

static int single_task(pid_t child, int *count) {
    char path[64];
    if (proc_path(path, sizeof(path), child, "task")) return -1;
    DIR *directory = opendir(path);
    if (!directory) return -1;
    *count = 0;
    errno = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        ++*count;
    }
    int saved = errno;
    if (closedir(directory) && !saved) saved = errno;
    if (saved) { errno = saved; return -1; }
    if (*count != 1) { errno = EPROTO; return -1; }
    return 0;
}

static int host_signal_map(pid_t child, uint64_t pc, const struct stat *main_file,
                           const struct stat *dyld_file, struct map_record *actual) {
    char path[64], line[4096];
    if (proc_path(path,sizeof(path),child,"maps")) return -1;
    FILE *stream=fopen(path,"r");
    if (!stream) return -1;
    size_t bytes=0;
    int found=0;
    while (fgets(line,sizeof(line),stream)) {
        bytes+=strlen(line);
        if (bytes>=MAP_LIMIT || !strchr(line,'\n')) { errno=E2BIG; found=-1; break; }
        struct map_record map;
        if (parse_map(line,&map)) { found=-1; break; }
        if (contains(&map,pc,1)) {
            if (!readable_executable(&map) || !map.inode ||
                file_matches(&map,main_file) || file_matches(&map,dyld_file)) {
                errno=EPROTO; found=-1; break;
            }
            *actual=map; found=1; break;
        }
    }
    if (ferror(stream)) found=-1;
    int saved=errno;
    if (fclose(stream) && found==1) { saved=errno; found=-1; }
    errno=found==0 ? EPROTO : saved;
    return found==1 ? 0 : -1;
}

static int compare_owned_code(pid_t child) {
    if ((uintptr_t)baseline_owned_brk > UINTPTR_MAX - 4 ||
        (uintptr_t)baseline_owned_resume != (uintptr_t)baseline_owned_brk + 4) {
        errno = EPROTO; return -1;
    }
    /* Only our exported host-ELF BRK and following MOV are read, never guest code. */
    unsigned char local[8];
    memcpy(local, baseline_owned_brk, sizeof(local));
    errno = 0;
    long remote = ptrace(PTRACE_PEEKDATA, child, (void *)(uintptr_t)baseline_owned_brk, NULL);
    if (remote == -1 && errno) return -1;
    if (memcmp(local, &remote, sizeof(local))) { errno = EPROTO; return -1; }
    return 0;
}

#include "dispatch.inc"

/* Patched dyld (v2 layout) only: point the image word the rewritten MRS stubs
 * read at the guest TSD base. The word starts at 0 and is rewritten by
 * dyld_tsd_value_update() as soon as the guest publishes its cthread self.
 * Gated by BASELINE_TSD_PATCH so a clean dyld image is never touched. */
static int write_tsd_value(pid_t child, const struct map_record *text, uint64_t value) {
    const char *root = getenv("__mldr_DYLD_ROOT_PATH");
    if (!root) return 0;
    char marker[PATH_MAX];
    if ((size_t)snprintf(marker, sizeof marker, "%s/.tsd-patch", root) >= sizeof marker) { errno = ENAMETOOLONG; return -1; }
    if (access(marker, R_OK)) return 0;   /* clean image: never touch it */
    if (!text || text->offset != 0 || !readable_executable(text)) { errno = EINVAL; return -1; }
    uintptr_t at = (uintptr_t)(text->low + 0x7c8a0u);
    errno = 0;
    if (ptrace(PTRACE_POKEDATA, child, (void *)at, (void *)value)) return -1;
    errno = 0;
    long back = ptrace(PTRACE_PEEKDATA, child, (void *)at, NULL);
    if (errno || (uint64_t)back != value) { errno = EPROTO; return -1; }
    dyld_tsd_value_addr = at;
    printf("{\"event\":\"dyld_tsd_value_word_ready\",\"at\":%" PRIuPTR ",\"value\":%" PRIu64 ",\"readback\":%" PRIu64 ",\"stub_uses_tpidr_el0\":false}\n",
           at, value, (uint64_t)back);
    return 0;
}

static void cleanup(struct state *s) {
    if (s->child > 0 && !s->terminal_seen) {
        if (kill(s->child, SIGKILL) && errno != ESRCH) s->cleanup_errno = errno;
        if (wait_owned(s->child, &s->final_status)) {
            if (!s->cleanup_errno) s->cleanup_errno = errno;
        } else if (terminal(s->final_status)) {
            s->terminal_seen = true;
        } else if (!s->cleanup_errno) {
            s->cleanup_errno = EPROTO;
        }
    }
    s->reaped = s->child > 0 && s->terminal_seen;
    if (s->reaped) {
        alarm(0);
        active_child = -1;
    }
}

static void print_map(const char *name, const struct map_record *map) {
    printf("\"%s\":{\"low\":%" PRIu64 ",\"high\":%" PRIu64
           ",\"offset\":%" PRIu64 ",\"device_major\":%u,\"device_minor\":%u"
           ",\"inode\":%" PRIu64 ",\"permissions\":\"%s\"}", name,
           map->low, map->high, map->offset, map->dev_major, map->dev_minor,
           map->inode, map->permissions);
}

static void emit(const struct state *s, int status) {
    bool raw_valid = s->observer_called && s->observer_return == 0 &&
                     (s->stop.kind == STOP_SYSCALL || s->stop.kind == STOP_SIGNAL);
    bool syscall_valid = raw_valid && s->stop.kind == STOP_SYSCALL;
    bool signal_valid = raw_valid && s->stop.kind == STOP_SIGNAL;
    printf("{\"event\":\"baseline_first_event\",\"reason\":\"%s\",\"exit_code\":%d,"
           "\"child_pid\":%jd,\"setup\":%s,\"initial_stop\":%s,\"host_resumed\":%s,"
           "\"initial_wait_status\":%d,\"handoff_wait_status\":%d,\"saved_errno\":%d,"
           "\"receipt_received\":%s,\"receipt_valid\":%s,\"handoff_signal\":%s,"
           "\"handoff_pc\":%s,\"handoff_si_code\":%d,\"own_code_equal\":%s,"
           "\"own_code_bytes_compared\":%u,\"pc_only_advanced\":%s,\"task_count\":%d,",
           s->reason, status, (intmax_t)s->child, boolean(s->setup), boolean(s->initial_stop),
           boolean(s->host_resumed), s->initial_status, s->handoff_status, s->saved_errno,
           boolean(s->receipt_received), boolean(s->receipt_valid), boolean(s->handoff_signal),
           boolean(s->handoff_pc), s->handoff_info.si_code, boolean(s->own_code_equal),
           s->own_code_equal ? 8u : 0u, boolean(s->frame_advanced), s->task_count);
    printf("\"receipt\":{\"entry\":%" PRIu64 ",\"sp\":%" PRIu64 ",\"main_header\":%" PRIu64
           ",\"comm_low\":%" PRIu64 ",\"stack_low\":%" PRIu64 ",\"stack_high\":%" PRIu64
           ",\"argc\":%" PRIu64 ",\"envc\":%" PRIu64 ",\"policy_blocks\":%" PRIu64
           ",\"elfcalls_initialized\":%" PRIu64 ",\"kernfd\":%" PRId64
           ",\"lifetime_fd\":%" PRId64 "},", s->receipt.entry, s->receipt.sp,
           s->receipt.main_header, s->receipt.comm_low, s->receipt.stack_low, s->receipt.stack_high,
           s->receipt.argc, s->receipt.envc, s->receipt.policy_blocks, s->receipt.elfcalls_initialized,
           s->receipt.kernfd, s->receipt.lifetime_fd);
    printf("\"original_pidfd_lifetime_branch\":%" PRIu64 ",", s->receipt.original_pidfd_lifetime_branch);
    printf("\"maps\":{\"saved\":%s,\"parsed\":%s,\"bytes\":%zu,\"lines\":%zu,"
           "\"entry_rx\":%s,\"dyld_zero\":%s,\"main_header\":%s,\"comm_rw\":%s,"
           "\"comm_ro\":%s,\"stack_rw\":%s,\"own_rx\":%s,", boolean(s->maps.saved), boolean(s->maps.parsed),
           s->maps.bytes, s->maps.lines, boolean(s->maps.entry_rx), boolean(s->maps.dyld_zero),
           boolean(s->maps.main_header), boolean(s->maps.comm_rw), boolean(s->maps.comm_ro), boolean(s->maps.stack_rw),
           boolean(s->maps.own_rx));
    print_map("entry_vma", &s->maps.entry); putchar(',');
    print_map("dyld_zero_vma", &s->maps.zero); putchar(',');
    print_map("main_header_vma", &s->maps.main); putchar(',');
    print_map("comm_vma", &s->maps.comm); putchar(',');
    print_map("stack_vma", &s->maps.stack); putchar(',');
    print_map("own_brk_vma", &s->maps.own); printf("},");
    printf("\"first\":{\"called\":%s,\"return\":%d,\"kind\":%d,\"api_errno\":%d,"
           "\"wait_status\":%d,\"raw_valid\":%s,\"pc\":%" PRIu64 ",\"sp\":%" PRIu64
           ",\"raw_x16\":%" PRIu64 ",\"raw_x8\":%" PRIu64
           ",\"syscall_info_valid\":%s,\"arm_system_call\":%d,\"linux_nr\":%" PRIu64
           ",\"linux_arguments\":[", boolean(s->observer_called), s->observer_return,
           (int)s->stop.kind, s->stop.api_errno, s->stop.wait_status, boolean(raw_valid),
           (uint64_t)s->stop.raw.pc, (uint64_t)s->stop.raw.sp,
           (uint64_t)s->stop.raw.regs[16], (uint64_t)s->stop.raw.regs[8], boolean(syscall_valid),
           s->stop.syscall_number, s->stop.linux_nr);
    for (unsigned int i = 0; i < 6; ++i) printf("%s%" PRIu64, i ? "," : "", s->stop.linux_arguments[i]);
    printf("],\"signal_valid\":%s,\"signal\":%d,\"si_code\":%d,\"si_addr\":%" PRIuPTR
           ",\"pc_in_extent\":%s,\"previous_word_in_extent\":%s},"
           "\"timeout\":%s,\"final_wait_status\":%d,\"final_status_valid\":%s,"
           "\"cleanup_errno\":%d,\"reaped\":%s,\"initial_observer_guest_requests_resumed\":0,"
           "\"boot_verified\":false,\"compatibility_unverified\":true}\n", boolean(signal_valid),
           s->stop.signal_number, s->stop.signal.si_code, (uintptr_t)s->stop.signal.si_addr,
           boolean(s->stop.pc_in_extent != 0), boolean(s->stop.previous_word_in_extent != 0),
           boolean(expired != 0), s->final_status, boolean(s->reaped), s->cleanup_errno,
           boolean(s->reaped));
}

int main(int argc, char **argv, char **envp) {
    setvbuf(stdout,NULL,_IONBF,0);
    struct state s = { .child = -1, .observer_return = -2, .task_count = -1,
                       .reason = "configuration" };
    s.stop.syscall_number = -1;
    int pipefd[2] = {-1, -1};
    int faultfd[2] = {-1, -1};
    char linker[PATH_MAX];
    struct stat main_file, dyld_file, own_file;
    struct sigaction action = { .sa_handler = watchdog };
    if (argc != 2 || !argv || !argv[0] || argv[0][0] != '/' || !argv[1] ||
        dyld_path(argv[1], linker, sizeof(linker))) goto finish;
    s.reason = "input_stat";
    /* proot may expose its execution helper through /proc/self/exe.  The runner
     * supplies this exact absolute ELF path; authenticate its inode in the child
     * mapping and compare the owned code bytes before allowing the handoff. */
    if (stat(argv[1], &main_file) || stat(linker, &dyld_file) || stat(argv[0], &own_file)) goto finish;
    if (!S_ISREG(main_file.st_mode) || !S_ISREG(dyld_file.st_mode) || !S_ISREG(own_file.st_mode)) {
        errno = EINVAL; goto finish;
    }
    s.reason = "cache_source_identity";
    if (prepare_cache_sources(argv[1])) goto finish;
    s.reason = "watchdog_install";
    if (sigemptyset(&action.sa_mask) || sigaction(SIGALRM, &action, NULL)) goto finish;
    s.reason = "receipt_pipe";
    if (pipe2(pipefd, O_NONBLOCK | O_CLOEXEC)) goto finish;
    s.reason = "fault_pipe";
    if (pipe2(faultfd, O_NONBLOCK | O_CLOEXEC)) goto finish;
    { int flags = fcntl(faultfd[0], F_GETFL, 0); if (flags >= 0) (void)fcntl(faultfd[0], F_SETFL, flags & ~O_NONBLOCK); }
    s.reason = "prepare_callback_stack_and_sources";
    if (prepare_callback()) goto finish;
    s.reason = "fork";
    s.child = fork();
    if (s.child < 0) goto finish;
    if (s.child == 0) {
        (void)close(pipefd[0]);
        (void)close(faultfd[0]);
        baseline_receipt_fd = pipefd[1];
        baseline_fault_fd = faultfd[1];
        if (ptrace(PTRACE_TRACEME, 0, NULL, NULL)) _exit(70);
        if (raise(SIGSTOP)) _exit(71);
        int returned = baseline_worker(argc, argv, envp);
        _exit(returned ? returned : 72);
    }
    (void)close(pipefd[1]); pipefd[1] = -1;
    (void)close(faultfd[1]); faultfd[1] = -1;
    active_child = (sig_atomic_t)s.child;
    expired = 0;
    alarm(600);   /* experiment wall clock; recorded as child_seconds */
    s.reason = "initial_wait";
    if (wait_owned(s.child, &s.initial_status)) goto finish;
    if (terminal(s.initial_status)) {
        s.terminal_seen = true; s.final_status = s.initial_status; goto finish;
    }
    ++baseline_stops;
    s.initial_stop = stopped_as(s.initial_status, SIGSTOP);
    if (!s.initial_stop) { errno = EPROTO; goto finish; }
    s.reason = "initial_ptrace_options";
    if (ptrace(PTRACE_SETOPTIONS, s.child, NULL,
               (void *)(uintptr_t)(PTRACE_O_EXITKILL | PTRACE_O_TRACESYSGOOD
#ifdef EXPERIMENT_THREADS
               | PTRACE_O_TRACECLONE
#endif
               ))) goto finish;
    s.reason = "host_initialization_resume";
    if (expired) { errno = ETIMEDOUT; goto finish; }
    if (ptrace(PTRACE_CONT, s.child, NULL, NULL)) goto finish;
    s.host_resumed = true;
    s.reason = "handoff_wait";
    unsigned host_signals=0;
    for (;;) {
        if (wait_owned(s.child, &s.handoff_status)) goto finish;
        ++baseline_stops;
        if (terminal(s.handoff_status)) {
            s.terminal_seen = true; s.final_status = s.handoff_status; goto finish;
        }
        if (!stopped_as(s.handoff_status,SIGSYS)) break;
        struct user_pt_regs host_frame;
        siginfo_t host_info={0};
        struct map_record host_map={0};
        s.reason="pre_entry_host_signal";
        if (read_native_frame(s.child,&host_frame) ||
            ptrace(PTRACE_GETSIGINFO,s.child,NULL,&host_info)) goto finish;
        bool eligible=host_info.si_signo==SIGSYS && host_info.si_code==1 &&
            host_info.si_arch==AUDIT_ARCH_AARCH64 &&
            host_info.si_syscall>=0 && host_info.si_syscall<512 &&
            host_frame.regs[8]==(uint64_t)host_info.si_syscall &&
            host_frame.pc==(uintptr_t)host_info.si_call_addr &&
            !host_signal_map(s.child,host_frame.pc,&main_file,&dyld_file,&host_map);
        printf("{\"event\":\"pre_entry_host_signal\",\"signal\":%d,\"si_code\":%d,\"si_syscall\":%d,\"si_arch\":%u,\"call_addr\":%" PRIuPTR ",\"pc\":%" PRIu64 ",\"raw_x8\":%" PRIu64 ",\"eligible\":%s,\"forwarded\":%s,",
            host_info.si_signo,host_info.si_code,host_info.si_syscall,host_info.si_arch,
            (uintptr_t)host_info.si_call_addr,(uint64_t)host_frame.pc,(uint64_t)host_frame.regs[8],
            boolean(eligible),boolean(eligible && !expired && host_signals<32));
        print_map("host_pc_vma",&host_map); printf("}\n");
        if (!eligible || expired || host_signals>=32) { errno=EPROTO; goto finish; }
        ++host_signals;
        /* Established host-signal transparency only, before authenticated BRK.
         * No SETSIGINFO, frame edit, metadata cancellation, replay or suppression. */
        if (ptrace(PTRACE_CONT,s.child,NULL,(void *)(uintptr_t)SIGSYS)) goto finish;
        s.reason="handoff_wait";
    }
    s.handoff_signal = stopped_as(s.handoff_status, SIGTRAP);
    if (!s.handoff_signal) { errno = EPROTO; goto finish; }
    s.reason = "owned_brk_authentication";
    if (read_native_frame(s.child, &s.handoff_frame) ||
        ptrace(PTRACE_GETSIGINFO, s.child, NULL, &s.handoff_info)) goto finish;
    /* A trace-step stop at this address is not the worker's built-in BRK. */
    s.handoff_signal = s.handoff_info.si_signo == SIGTRAP &&
                       s.handoff_info.si_code == TRAP_BRKPT;
    s.handoff_pc = s.handoff_frame.pc == (uintptr_t)baseline_owned_brk;
    if (!s.handoff_signal || !s.handoff_pc) { errno = EPROTO; goto finish; }
    s.reason = "receipt_read";
    if (read_receipt(pipefd[0], &s.receipt)) goto finish;
    s.receipt_received = true;
    s.receipt_valid = valid_receipt(&s.receipt);
    if (!s.receipt_valid) { errno = EPROTO; goto finish; }
    s.reason="ptr_munge_readback";
    if (!verify_ptr_munge(s.child,&s.receipt)) { errno=EPROTO;goto finish; }
    puts("{\"event\":\"guest_apple_ptr_munge_verified\",\"nonzero\":true}");
    s.reason = "same_run_maps";
    if (snapshot_maps(s.child, &s.receipt, &main_file, &dyld_file, &own_file, &s.maps)) goto finish;
    s.reason = "guest_commpage_readback";
    const unsigned offsets[]={GUEST_COMM_USER_SHIFT64,GUEST_COMM_KERNEL_SHIFT};
    unsigned shifts[2];
    for (unsigned i=0;i<2;++i) {
        unsigned off=offsets[i];
        errno=0;
        long word=ptrace(PTRACE_PEEKDATA,s.child,(void *)(uintptr_t)(GUEST_COMM_RO_BASE+(off&~7u)),NULL);
        if (word==-1 && errno) goto finish;
        shifts[i]=((uint64_t)word>>((off&7u)*8))&0xffu;
        if (shifts[i]!=GUEST_PAGE_SHIFT) { errno=EPROTO;goto finish; }
    }
    printf("{\"event\":\"guest_commpage_verified\",\"base\":%" PRIu64 ",\"user_shift64\":%u,\"kernel_shift\":%u,\"read_only\":true}\n",
        GUEST_COMM_RO_BASE,shifts[0],shifts[1]);
    /* The v2 stubs take the TSD base from this word, not from TPIDR_EL0. It
     * starts as NULL because the guest has not published cthread_self yet; the
     * dispatcher rewrites it on the platform selector's code 2. */
    s.reason = "dyld_tsd_value";
    if (write_tsd_value(s.child, &s.maps.zero, 0)) goto finish;
    s.reason = "single_thread_handoff";
    if (single_task(s.child, &s.task_count)) goto finish;
    s.reason = "owned_code_compare";
    if (compare_owned_code(s.child)) goto finish;
    s.own_code_equal = true;
    s.reason = "save_original_host_tls";
    if (dispatch_tls(s.child,original_host_tls,&original_host_tls_length)) goto finish;
    s.reason = "advance_owned_brk_only";
    if (expired) { errno = ETIMEDOUT; goto finish; }
    struct user_pt_regs advanced = s.handoff_frame;
    advanced.pc = (uintptr_t)baseline_owned_resume;
    if (write_native_frame(s.child, &advanced)) goto finish;
    s.frame_advanced = true;
    s.setup = true;
    s.reason = "observe_first_event";
    if (expired) { errno = ETIMEDOUT; goto finish; }
    struct executable_extent extent = { s.maps.entry.low, s.maps.entry.high - s.maps.entry.low };
    s.observer_called = true;
    s.observer_return = observe_first_stop(s.child, &extent, 1, &s.stop);
    if (s.observer_return < 0) goto finish;
    if (s.stop.kind == STOP_EXIT) {
        s.terminal_seen = true; s.final_status = s.stop.wait_status;
    }
    if (s.stop.kind==STOP_EXIT || s.stop.kind==STOP_WAIT_EVENT) { s.reason="first_event_not_dispatchable"; goto finish; }
    s.reason = "dispatch_mprotect";
    dispatch_fault_fd = faultfd[0];
    if (dispatch_mprotect(&s,&main_file,&dyld_file,&own_file)) goto finish;
    s.reason = "dispatch_finished";
finish:
    if (strcmp(s.reason, "dispatch_finished")) s.saved_errno = errno;
    cleanup(&s);
    if (pipefd[0] >= 0) (void)close(pipefd[0]);
    if (faultfd[0] >= 0) (void)close(faultfd[0]);
    if (pipefd[1] >= 0) (void)close(pipefd[1]);
    if (expired) s.reason = "watchdog";
    int result = expired ? 124 : (s.setup && s.observer_called && s.observer_return == 0 &&
                                 s.reaped && !s.cleanup_errno && dispatch_ok ? 0 : 2);
    printf("{\"event\":\"native_dispatch_summary\",\"reason\":\"%s\",\"completed\":%u,\"stops\":%u,\"callback_host_signals\":%u,\"exit_code\":%d,\"next_event_retained\":%s,\"boot_verified\":false}\n",dispatch_reason,dispatch_completed,dispatch_stops,callback_signals,result,boolean(dispatch_ok));
    emit(&s, result);
    return result;
}
