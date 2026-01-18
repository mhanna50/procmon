#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <signal.h>
#include <termios.h>
#include <fcntl.h>

typedef enum {
    SORT_CPU,
    SORT_MEM
} SortMode;

typedef struct {
    int interval_seconds;      // default 1
    SortMode sort_mode;        // default cpu
    int pid_filter;            // -1 means "no PID filter"
    int top_n;                 // 0 means "no limit"
    char name_filter[128];     // empty string means "no name filter"
} Config;

typedef struct {
    int pid;
    char name[128];
    long rss_kb;
    double cpu_pct;
} ProcInfo;

typedef struct {
    int *pids;
    size_t count;
} PidList;

typedef struct {
    int pid;
    unsigned long long cpu_time;
} CpuSample;

typedef struct {
    CpuSample *items;
    size_t count;
} CpuSampleList;

static int read_proc_cpu_time(int pid, unsigned long long *out);
static int compare_cpu_desc(const void *a, const void *b);
static int compare_mem_desc(const void *a, const void *b);

typedef struct {
    ProcInfo *items;
    size_t count;
    size_t capacity;
} ProcList;

static volatile sig_atomic_t g_stop = 0;
static int g_input_enabled = 0;
static int g_warned_input = 0;
static int g_warned_total_delta = 0;
static struct termios g_orig_term;
static int g_orig_flags = -1;
static int g_term_configured = 0;

static void handle_sigint(int signum) {
    (void)signum;
    g_stop = 1;
}

static void restore_terminal(void) {
    if (!g_term_configured) {
        return;
    }
    tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_term);
    if (g_orig_flags != -1) {
        fcntl(STDIN_FILENO, F_SETFL, g_orig_flags);
    }
    g_term_configured = 0;
}

static int enable_nonblocking_input(void) {
    if (!isatty(STDIN_FILENO)) {
        return 0;
    }

    if (tcgetattr(STDIN_FILENO, &g_orig_term) != 0) {
        return -1;
    }

    struct termios raw = g_orig_term;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
        return -1;
    }

    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags == -1) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_term);
        return -1;
    }
    if (fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) == -1) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_term);
        return -1;
    }

    g_orig_flags = flags;
    g_term_configured = 1;
    return 1;
}

static void pid_list_free(PidList *list) {
    free(list->pids);
    list->pids = NULL;
    list->count = 0;
}

static void cpu_sample_list_free(CpuSampleList *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

static void proc_list_free(ProcList *list) {
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static int proc_list_add(ProcList *list, const ProcInfo *info) {
    if (list->count == list->capacity) {
        size_t new_capacity = (list->capacity == 0) ? 128 : list->capacity * 2;
        ProcInfo *tmp = realloc(list->items, new_capacity * sizeof(*list->items));
        if (!tmp) {
            perror("realloc");
            return 0;
        }
        list->items = tmp;
        list->capacity = new_capacity;
    }

    list->items[list->count] = *info;
    list->count++;
    return 1;
}

static int discover_pids(PidList *out) {
    DIR *dir = opendir("/proc");
    if (!dir) {
        perror("opendir /proc");
        return -1;
    }

    int *pids = NULL;
    size_t count = 0;
    size_t capacity = 0;

    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        char *end = NULL;

        errno = 0;
        long pid = strtol(name, &end, 10);
        if (errno != 0 || end == name || *end != '\0') {
            continue;
        }
        if (pid <= 0 || pid > INT_MAX) {
            continue;
        }

        if (count == capacity) {
            size_t new_capacity = (capacity == 0) ? 128 : capacity * 2;
            int *tmp = realloc(pids, new_capacity * sizeof(*pids));
            if (!tmp) {
                perror("realloc");
                free(pids);
                closedir(dir);
                return -1;
            }
            pids = tmp;
            capacity = new_capacity;
        }

        pids[count++] = (int)pid;
    }

    closedir(dir);
    out->pids = pids;
    out->count = count;
    return 0;
}

static int collect_cpu_samples(const PidList *pids, CpuSampleList *out) {
    CpuSample *items = NULL;
    size_t count = 0;
    size_t capacity = 0;

    for (size_t i = 0; i < pids->count; i++) {
        int pid = pids->pids[i];
        unsigned long long cpu_time = 0;

        if (!read_proc_cpu_time(pid, &cpu_time)) {
            continue;
        }

        if (count == capacity) {
            size_t new_capacity = (capacity == 0) ? 128 : capacity * 2;
            CpuSample *tmp = realloc(items, new_capacity * sizeof(*items));
            if (!tmp) {
                perror("realloc");
                free(items);
                return 0;
            }
            items = tmp;
            capacity = new_capacity;
        }

        items[count].pid = pid;
        items[count].cpu_time = cpu_time;
        count++;
    }

    out->items = items;
    out->count = count;
    return 1;
}

static const CpuSample *find_cpu_sample(const CpuSampleList *list, int pid) {
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].pid == pid) {
            return &list->items[i];
        }
    }
    return NULL;
}

static int proc_available(void) {
    struct stat st;
    if (stat("/proc", &st) != 0) {
        if (errno == ENOENT) {
            return 0;
        }
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        return 0;
    }
    return 1;
}

static int read_total_cpu_time(unsigned long long *out) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) {
        return 0;
    }

    char line[512];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);

    if (strncmp(line, "cpu ", 4) != 0) {
        return 0;
    }

    unsigned long long total = 0;
    char *p = line + 4;
    while (*p != '\0' && *p != '\n') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0' || *p == '\n') {
            break;
        }
        errno = 0;
        char *end = NULL;
        unsigned long long v = strtoull(p, &end, 10);
        if (errno != 0 || end == p) {
            return 0;
        }
        total += v;
        p = end;
    }

    *out = total;
    return 1;
}

static int read_proc_cpu_time(int pid, unsigned long long *out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);

    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }

    char line[1024];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);

    char *rparen = strrchr(line, ')');
    if (!rparen) {
        return 0;
    }

    char *p = rparen + 2; // skip ") "
    int field = 3; // state is field 3
    unsigned long long utime = 0;
    unsigned long long stime = 0;
    int have_utime = 0;
    int have_stime = 0;

    while (*p != '\0' && *p != '\n') {
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0' || *p == '\n') {
            break;
        }

        char *end = p;
        if (field == 14 || field == 15) {
            errno = 0;
            unsigned long long v = strtoull(p, &end, 10);
            if (errno != 0 || end == p) {
                return 0;
            }
            if (field == 14) {
                utime = v;
                have_utime = 1;
            } else {
                stime = v;
                have_stime = 1;
            }
        } else {
            while (*end != '\0' && *end != '\n' && *end != ' ') {
                end++;
            }
        }

        p = end;
        field++;
        if (field > 15) {
            break;
        }
    }

    if (!have_utime || !have_stime) {
        return 0;
    }

    *out = utime + stime;
    return 1;
}

static int read_proc_name(int pid, char *buf, size_t buf_size) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);

    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }

    if (!fgets(buf, (int)buf_size, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);

    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') {
        buf[len - 1] = '\0';
    }

    return buf[0] != '\0';
}

static int read_proc_rss_kb(int pid, long *out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);

    FILE *f = fopen(path, "r");
    if (!f) {
        return 0;
    }

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            char *p = line + 6;
            while (*p == ' ' || *p == '\t') {
                p++;
            }

            errno = 0;
            char *end = NULL;
            long v = strtol(p, &end, 10);
            if (errno != 0 || end == p) {
                fclose(f);
                return 0;
            }
            *out = v;
            fclose(f);
            return 1;
        }
    }

    fclose(f);
    return 0;
}

static int compare_cpu_desc(const void *a, const void *b) {
    const ProcInfo *pa = (const ProcInfo *)a;
    const ProcInfo *pb = (const ProcInfo *)b;

    if (pa->cpu_pct < 0.0 && pb->cpu_pct < 0.0) {
        if (pa->pid < pb->pid) return -1;
        if (pa->pid > pb->pid) return 1;
        return 0;
    }
    if (pa->cpu_pct < 0.0) return 1;
    if (pb->cpu_pct < 0.0) return -1;
    if (pa->cpu_pct < pb->cpu_pct) return 1;
    if (pa->cpu_pct > pb->cpu_pct) return -1;
    if (pa->pid < pb->pid) return -1;
    if (pa->pid > pb->pid) return 1;
    return 0;
}

static int compare_mem_desc(const void *a, const void *b) {
    const ProcInfo *pa = (const ProcInfo *)a;
    const ProcInfo *pb = (const ProcInfo *)b;

    if (pa->rss_kb < 0 && pb->rss_kb < 0) {
        if (pa->pid < pb->pid) return -1;
        if (pa->pid > pb->pid) return 1;
        return 0;
    }
    if (pa->rss_kb < 0) return 1;
    if (pb->rss_kb < 0) return -1;
    if (pa->rss_kb < pb->rss_kb) return 1;
    if (pa->rss_kb > pb->rss_kb) return -1;
    if (pa->pid < pb->pid) return -1;
    if (pa->pid > pb->pid) return 1;
    return 0;
}

static void print_help(const char *prog) {
    printf("Usage: %s [options]\n", prog);
    printf("\n");
    printf("Options:\n");
    printf("  --help            Show this help message\n");
    printf("  --interval=N      Refresh interval in seconds (default: 1)\n");
    printf("  --sort=cpu|mem    Sort by cpu or mem (default: cpu)\n");
    printf("  --top=N           Limit output to the top N processes\n");
    printf("  --limit=N         Alias for --top\n");
    printf("  --pid=N           Filter to a specific PID\n");
    printf("  --name=SUBSTR     Filter by process name substring\n");
    printf("\n");
    printf("Examples:\n");
    printf("  %s --help\n", prog);
    printf("  %s --interval=2 --sort=cpu\n", prog);
    printf("  %s --sort=mem --top=10\n", prog);
    printf("  %s --sort=mem --name=chrome\n", prog);
}

static void print_header(const Config *cfg) {
    printf("procmon | interval=%ds | sort=%s",
           cfg->interval_seconds,
           (cfg->sort_mode == SORT_CPU) ? "cpu" : "mem");
    if (cfg->top_n > 0) {
        printf(" | top=%d", cfg->top_n);
    }
    if (cfg->pid_filter != -1) {
        printf(" | pid=%d", cfg->pid_filter);
    }
    if (cfg->name_filter[0] != '\0') {
        printf(" | name=%s", cfg->name_filter);
    }
    if (g_input_enabled) {
        printf(" | q to quit");
    }
    printf("\n");
}

static int parse_int(const char *s, int *out) {
    // strtol is safer than atoi because it can detect errors
    char *end = NULL;
    long v = strtol(s, &end, 10);

    // If end == s, no digits were found. If *end != '\0', extra junk exists.
    if (end == s || *end != '\0') return 0;

    // Basic range guard for "int"
    if (v < -2147483648L || v > 2147483647L) return 0;

    *out = (int)v;
    return 1;
}

int main(int argc, char *argv[]) {
    Config cfg;
    cfg.interval_seconds = 1;
    cfg.sort_mode = SORT_CPU;
    cfg.pid_filter = -1;
    cfg.top_n = 0;
    cfg.name_filter[0] = '\0';

    // Parse args
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0) {
            print_help(argv[0]);
            return 0;
        }

        // --interval=N
        if (strncmp(arg, "--interval=", 11) == 0) {
            const char *value = arg + 11;
            int n = 0;
            if (!parse_int(value, &n) || n <= 0) {
                fprintf(stderr, "Error: --interval must be a positive integer. Got: %s\n", value);
                return 1;
            }
            cfg.interval_seconds = n;
            continue;
        }

        // --sort=cpu|mem
        if (strncmp(arg, "--sort=", 7) == 0) {
            const char *value = arg + 7;
            if (strcmp(value, "cpu") == 0) {
                cfg.sort_mode = SORT_CPU;
            } else if (strcmp(value, "mem") == 0) {
                cfg.sort_mode = SORT_MEM;
            } else {
                fprintf(stderr, "Error: --sort must be cpu or mem. Got: %s\n", value);
                return 1;
            }
            continue;
        }

        // --top=N or --limit=N
        if (strncmp(arg, "--top=", 6) == 0 || strncmp(arg, "--limit=", 8) == 0) {
            const char *value = (arg[2] == 't') ? (arg + 6) : (arg + 8);
            int n = 0;
            if (!parse_int(value, &n) || n <= 0) {
                fprintf(stderr, "Error: --top/--limit must be a positive integer. Got: %s\n", value);
                return 1;
            }
            cfg.top_n = n;
            continue;
        }

        // --pid=N
        if (strncmp(arg, "--pid=", 6) == 0) {
            const char *value = arg + 6;
            int pid = 0;
            if (!parse_int(value, &pid) || pid <= 0) {
                fprintf(stderr, "Error: --pid must be a positive integer. Got: %s\n", value);
                return 1;
            }
            cfg.pid_filter = pid;
            continue;
        }

        // --name=SUBSTR
        if (strncmp(arg, "--name=", 7) == 0) {
            const char *value = arg + 7;

            if (value[0] == '\0') {
                fprintf(stderr, "Error: --name cannot be empty.\n");
                return 1;
            }

            // Copy safely into fixed buffer
            snprintf(cfg.name_filter, sizeof(cfg.name_filter), "%s", value);
            continue;
        }

        // Unknown option
        fprintf(stderr, "Error: Unknown option: %s\n", arg);
        fprintf(stderr, "Try: %s --help\n", argv[0]);
        return 1;
    }

    int proc_ok = proc_available();
    if (proc_ok == 0) {
        fprintf(stderr, "Error: /proc is not available. This tool requires Linux /proc.\n");
        fprintf(stderr, "Run it in a Linux VM, container, or WSL on Windows.\n");
        return 1;
    } else if (proc_ok < 0) {
        perror("stat /proc");
        return 1;
    }

    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);
    int input_mode = enable_nonblocking_input();
    if (input_mode > 0) {
        g_input_enabled = 1;
        atexit(restore_terminal);
    } else if (input_mode < 0 && !g_warned_input) {
        fprintf(stderr, "Warning: failed to enable non-blocking input; use Ctrl+C to quit.\n");
        g_warned_input = 1;
    }

    while (!g_stop) {
        unsigned long long total1 = 0;
        if (!read_total_cpu_time(&total1)) {
            fprintf(stderr, "Error: failed to read /proc/stat\n");
            return 1;
        }

        PidList list1 = {0};
        if (discover_pids(&list1) != 0) {
            fprintf(stderr, "Error: failed to read /proc\n");
            return 1;
        }

        CpuSampleList samples = {0};
        if (!collect_cpu_samples(&list1, &samples)) {
            fprintf(stderr, "Error: failed to read process CPU times\n");
            pid_list_free(&list1);
            return 1;
        }
        pid_list_free(&list1);

        unsigned int remaining = sleep((unsigned int)cfg.interval_seconds);
        if (g_stop || remaining != 0) {
            cpu_sample_list_free(&samples);
            break;
        }

        unsigned long long total2 = 0;
        if (!read_total_cpu_time(&total2)) {
            fprintf(stderr, "Error: failed to read /proc/stat\n");
            cpu_sample_list_free(&samples);
            return 1;
        }

        PidList list2 = {0};
        if (discover_pids(&list2) != 0) {
            fprintf(stderr, "Error: failed to read /proc\n");
            cpu_sample_list_free(&samples);
            return 1;
        }

        unsigned long long total_delta = (total2 > total1) ? (total2 - total1) : 0;
        if (total_delta == 0 && !g_warned_total_delta) {
            fprintf(stderr, "Warning: total CPU delta is 0; CPU%% may be unavailable.\n");
            g_warned_total_delta = 1;
        }

        ProcList procs = {0};
        for (size_t i = 0; i < list2.count; i++) {
            int pid = list2.pids[i];
            if (cfg.pid_filter != -1 && pid != cfg.pid_filter) {
                continue;
            }

            ProcInfo info;
            info.pid = pid;
            info.name[0] = '\0';
            info.rss_kb = -1;
            info.cpu_pct = -1.0;

            if (!read_proc_name(pid, info.name, sizeof(info.name))) {
                snprintf(info.name, sizeof(info.name), "?");
            }

            if (cfg.name_filter[0] != '\0') {
                if (strcmp(info.name, "?") == 0 || strstr(info.name, cfg.name_filter) == NULL) {
                    continue;
                }
            }

            if (!read_proc_rss_kb(pid, &info.rss_kb)) {
                info.rss_kb = -1;
            }

            unsigned long long cpu_time2 = 0;
            if (total_delta > 0 && read_proc_cpu_time(pid, &cpu_time2)) {
                const CpuSample *prev = find_cpu_sample(&samples, pid);
                if (prev && cpu_time2 >= prev->cpu_time) {
                    unsigned long long proc_delta = cpu_time2 - prev->cpu_time;
                    info.cpu_pct = (double)proc_delta * 100.0 / (double)total_delta;
                }
            }

            if (!proc_list_add(&procs, &info)) {
                fprintf(stderr, "Error: failed to store process list\n");
                proc_list_free(&procs);
                pid_list_free(&list2);
                cpu_sample_list_free(&samples);
                return 1;
            }
        }

        if (cfg.sort_mode == SORT_MEM) {
            qsort(procs.items, procs.count, sizeof(*procs.items), compare_mem_desc);
        } else {
            qsort(procs.items, procs.count, sizeof(*procs.items), compare_cpu_desc);
        }

        size_t limit = procs.count;
        if (cfg.top_n > 0 && (size_t)cfg.top_n < limit) {
            limit = (size_t)cfg.top_n;
        }

        printf("\033[H\033[J");
        print_header(&cfg);
        printf("%-7s %-24s %7s %s\n", "PID", "NAME", "CPU%", "MEM_KB");
        if (limit == 0) {
            printf("%s\n", "No processes matched filters.");
        } else {
            for (size_t i = 0; i < limit; i++) {
                const ProcInfo *info = &procs.items[i];
                if (info->cpu_pct >= 0.0) {
                    printf("%-7d %-24.24s %7.2f ", info->pid, info->name, info->cpu_pct);
                } else {
                    printf("%-7d %-24.24s %7s ", info->pid, info->name, "N/A");
                }

                if (info->rss_kb >= 0) {
                    printf("%ld\n", info->rss_kb);
                } else {
                    printf("%s\n", "N/A");
                }
            }
        }
        fflush(stdout);

        pid_list_free(&list2);
        cpu_sample_list_free(&samples);
        proc_list_free(&procs);

        if (g_input_enabled) {
            char ch = 0;
            ssize_t n = read(STDIN_FILENO, &ch, 1);
            if (n > 0 && (ch == 'q' || ch == 'Q')) {
                g_stop = 1;
            }
        }
    }

    return 0;
}
