#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_PROCS 4096

typedef struct {
    unsigned long long user, nice, sys, idle, iowait, irq, softirq, steal;
    unsigned long long total, idle_all;
} CpuTimes;

typedef struct {
    int pid;
    char comm[128];
    char state;
    unsigned long long ticks;   /* utime + stime */
    unsigned long long rss_kb;
    double cpu_pct;
} Proc;

static long clk_tck;

static int read_cpu_times(CpuTimes *t)
{
    FILE *f = fopen("/proc/stat", "r");
    if (!f)
        return -1;
    char line[512];
    if (!fgets(line, sizeof line, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    memset(t, 0, sizeof *t);
    int n = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &t->user, &t->nice, &t->sys, &t->idle,
                   &t->iowait, &t->irq, &t->softirq, &t->steal);
    if (n < 4)
        return -1;

    t->idle_all = t->idle + t->iowait;
    t->total = t->user + t->nice + t->sys + t->idle
             + t->iowait + t->irq + t->softirq + t->steal;
    return 0;
}

static double read_uptime(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    double up = 0.0;
    if (f) {
        if (fscanf(f, "%lf", &up) != 1)
            up = 0.0;
        fclose(f);
    }
    return up;
}

static int read_loadavg(double *l1, double *l5, double *l15)
{
    FILE *f = fopen("/proc/loadavg", "r");
    if (!f)
        return -1;
    int n = fscanf(f, "%lf %lf %lf", l1, l5, l15);
    fclose(f);
    return n == 3 ? 0 : -1;
}

static int read_meminfo(unsigned long long *total, unsigned long long *avail,
                        unsigned long long *swap_total, unsigned long long *swap_free)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return -1;
    char line[256];
    int got_total = 0, got_avail = 0, got_swap_total = 0, got_swap_free = 0;
    while (fgets(line, sizeof line, f)) {
        char key[64];
        unsigned long long val;
        if (sscanf(line, "%63[^:]: %llu", key, &val) != 2)
            continue;
        if (strcmp(key, "MemTotal") == 0) { *total = val; got_total = 1; }
        else if (strcmp(key, "MemAvailable") == 0) { *avail = val; got_avail = 1; }
        else if (strcmp(key, "SwapTotal") == 0) { *swap_total = val; got_swap_total = 1; }
        else if (strcmp(key, "SwapFree") == 0) { *swap_free = val; got_swap_free = 1; }
    }
    fclose(f);
    return (got_total && got_avail && got_swap_total && got_swap_free) ? 0 : -1;
}

static int read_proc_info(int pid, Proc *p)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[1024];
    if (!fgets(line, sizeof line, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    char *lp = strchr(line, '(');
    char *rp = strrchr(line, ')');
    if (!lp || !rp || rp <= lp)
        return -1;

    size_t n = (size_t)(rp - lp - 1);
    if (n >= sizeof p->comm)
        n = sizeof p->comm - 1;
    memcpy(p->comm, lp + 1, n);
    p->comm[n] = '\0';

    /* '(' 之后的字段：state 是第 1 个，utime/stime 是第 12/13 个，rss 是第 22 个 */
    char *save = NULL;
    char *tok = strtok_r(rp + 1, " ", &save);
    int idx = 0, got = 0;
    unsigned long long utime = 0, stime = 0, rss_pages = 0;
    while (tok) {
        if (idx == 0) { p->state = tok[0]; got++; }
        else if (idx == 11) { utime = strtoull(tok, NULL, 10); got++; }
        else if (idx == 12) { stime = strtoull(tok, NULL, 10); got++; }
        else if (idx == 21) { rss_pages = strtoull(tok, NULL, 10); got++; }
        tok = strtok_r(NULL, " ", &save);
        idx++;
    }
    if (got < 4)
        return -1;

    /* 优先用完整命令行（/proc/<pid>/cmdline），stat 里的 comm 只有 15 个字 */
    snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
    FILE *cf = fopen(path, "rb");
    if (cf) {
        char cmd[128];
        size_t clen = fread(cmd, 1, sizeof cmd - 1, cf);
        fclose(cf);
        while (clen > 0 && cmd[clen - 1] == '\0')
            clen--;
        for (size_t i = 0; i < clen; i++)
            if (cmd[i] == '\0')
                cmd[i] = ' ';
        cmd[clen] = '\0';
        if (clen > 0)
            snprintf(p->comm, sizeof p->comm, "%s", cmd);
    }

    long page_kb = sysconf(_SC_PAGESIZE) / 1024;
    p->pid = pid;
    p->ticks = utime + stime;
    p->rss_kb = rss_pages * (unsigned long long)page_kb;
    p->cpu_pct = 0.0;
    return 0;
}

static int collect_procs(Proc *out, int max)
{
    DIR *d = opendir("/proc");
    if (!d)
        return 0;
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && count < max) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        int pid = atoi(e->d_name);
        if (pid <= 0)
            continue;
        if (read_proc_info(pid, &out[count]) == 0)
            count++;
    }
    closedir(d);
    return count;
}

static const Proc *find_proc(const Proc *arr, int n, int pid)
{
    for (int i = 0; i < n; i++)
        if (arr[i].pid == pid)
            return &arr[i];
    return NULL;
}

static int sort_by_mem;

static void json_print_string(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", stdout); break;
        case '\\': fputs("\\\\", stdout); break;
        case '\b': fputs("\\b", stdout); break;
        case '\f': fputs("\\f", stdout); break;
        case '\n': fputs("\\n", stdout); break;
        case '\r': fputs("\\r", stdout); break;
        case '\t': fputs("\\t", stdout); break;
        default:
            if (*p < 0x20)
                printf("\\u%04x", *p);
            else
                putchar(*p);
        }
    }
    putchar('"');
}

static int cmp_proc(const void *a, const void *b)
{
    const Proc *pa = a, *pb = b;
    if (sort_by_mem) {
        if (pb->rss_kb > pa->rss_kb) return 1;
        if (pb->rss_kb < pa->rss_kb) return -1;
    } else {
        if (pb->cpu_pct > pa->cpu_pct) return 1;
        if (pb->cpu_pct < pa->cpu_pct) return -1;
    }
    return pa->pid < pb->pid ? -1 : (pa->pid > pb->pid ? 1 : 0);
}

int main(int argc, char **argv)
{
    int by_mem = 0;
    int json = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "mem") == 0)
                by_mem = 1;
            else if (strcmp(argv[i], "cpu") != 0) {
                fprintf(stderr, "用法: %s [-s cpu|mem] [--json]\n", argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "-s") == 0) {
            fprintf(stderr, "用法: %s [-s cpu|mem] [--json]\n", argv[0]);
            return 2;
        } else {
            fprintf(stderr, "用法: %s [-s cpu|mem] [--json]\n", argv[0]);
            return 2;
        }
    }

    clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck < 1)
        clk_tck = 100;

    CpuTimes a, b;
    if (read_cpu_times(&a) != 0) {
        fprintf(stderr, "procview: 读不到 /proc/stat，这里可能不是 Linux？\n");
        return 1;
    }

    static Proc before[MAX_PROCS], after[MAX_PROCS];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int n_before = collect_procs(before, MAX_PROCS);

    /* 采两次，中间的差才是这段时间的真实 CPU 占用 */
    struct timespec wait = { .tv_sec = 0, .tv_nsec = 250000000L };
    nanosleep(&wait, NULL);

    if (read_cpu_times(&b) != 0) {
        fprintf(stderr, "procview: 读 /proc/stat 失败\n");
        return 1;
    }
    int n_after = collect_procs(after, MAX_PROCS);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    double elapsed = (double)(t1.tv_sec - t0.tv_sec)
                   + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (elapsed <= 0.0)
        elapsed = 0.25;

    double dt = (double)(b.total - a.total);
    double di = (double)(b.idle_all - a.idle_all);
    double cpu = dt > 0.0 ? (1.0 - di / dt) * 100.0 : 0.0;

    /* 每个进程的 CPU% = 这段时间它用掉的 tick / 这段时间的总 tick × 100（单核口径） */
    int zombies = 0;
    for (int i = 0; i < n_after; i++) {
        Proc *p = &after[i];
        const Proc *old = find_proc(before, n_before, p->pid);
        unsigned long long delta = old ? (p->ticks - old->ticks) : p->ticks;
        p->cpu_pct = (double)delta / ((double)clk_tck * elapsed) * 100.0;
        if (p->state == 'Z')
            zombies++;
    }

    sort_by_mem = by_mem;
    qsort(after, (size_t)n_after, sizeof after[0], cmp_proc);

    double up = read_uptime();
    long up_s = (long)up;
    long days = up_s / 86400;
    long hours = (up_s % 86400) / 3600;
    long mins = (up_s % 3600) / 60;

    double l1 = 0.0, l5 = 0.0, l15 = 0.0;
    if (read_loadavg(&l1, &l5, &l15) != 0) {
        fprintf(stderr, "procview: 读不到 /proc/loadavg\n");
        return 1;
    }

    unsigned long long mem_total = 0, mem_avail = 0, swap_total = 0, swap_free = 0;
    if (read_meminfo(&mem_total, &mem_avail, &swap_total, &swap_free) != 0) {
        fprintf(stderr, "procview: 读不到 /proc/meminfo\n");
        return 1;
    }
    unsigned long long mem_used = mem_total >= mem_avail ? mem_total - mem_avail : 0;
    unsigned long long swap_used = swap_total >= swap_free ? swap_total - swap_free : 0;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1)
        ncpu = 1;

    if (json) {
        printf("{\n");
        printf("  \"uptime_seconds\": %.2f,\n", up);
        printf("  \"load\": [%.2f, %.2f, %.2f],\n", l1, l5, l15);
        printf("  \"cpus\": %ld,\n", ncpu);
        printf("  \"cpu_percent\": %.2f,\n", cpu);
        printf("  \"memory\": {\"total_kb\": %llu, \"available_kb\": %llu, \"used_kb\": %llu, \"used_percent\": %.1f},\n",
               mem_total, mem_avail, mem_used,
               mem_total ? (double)mem_used * 100.0 / (double)mem_total : 0.0);
        printf("  \"swap\": {\"total_kb\": %llu, \"free_kb\": %llu, \"used_kb\": %llu},\n",
               swap_total, swap_free, swap_used);
        printf("  \"processes_total\": %d,\n", n_after);
        printf("  \"zombies\": %d,\n", zombies);
        printf("  \"processes\": [\n");
        for (int i = 0; i < n_after; i++) {
            Proc *p = &after[i];
            printf("    {\"pid\": %d, \"state\": \"%c\", \"cpu_percent\": %.2f, \"rss_kb\": %llu, \"command\": ",
                   p->pid, p->state, p->cpu_pct, p->rss_kb);
            json_print_string(p->comm);
            printf("}%s\n", i + 1 < n_after ? "," : "");
        }
        printf("  ]\n}\n");
        return 0;
    }

    printf("procview 0.3 — Linux 机器体检\n");
    printf("--------------------------------\n");
    printf("运行时长   %ld 天 %ld 小时 %ld 分\n", days, hours, mins);
    printf("系统负载   %.2f  %.2f  %.2f   (%ld 核)\n", l1, l5, l15, ncpu);
    printf("CPU 使用   %.1f%%\n", cpu);
    printf("内存       %.1f MiB / %.1f MiB   (%.0f%%)\n",
           (double)mem_used / 1024.0, (double)mem_total / 1024.0,
           mem_total ? (double)mem_used * 100.0 / (double)mem_total : 0.0);
    printf("交换       %.1f MiB / %.1f MiB\n",
           (double)swap_used / 1024.0, (double)swap_total / 1024.0);
    printf("进程       %d   僵尸 %d\n", n_after, zombies);
    printf("\n");
    printf("%-7s %-5s %6s %10s  %s\n",
           "PID", "状态", "%CPU", "RSS(MiB)", "COMMAND");
    int shown = n_after < 15 ? n_after : 15;
    for (int i = 0; i < shown; i++) {
        Proc *p = &after[i];
        printf("%-7d %-5c %6.1f %10.1f  %s\n",
               p->pid, p->state, p->cpu_pct,
               (double)p->rss_kb / 1024.0, p->comm);
    }
    if (n_after > shown)
        printf("... 还有 %d 个进程（-s mem 按内存排）\n", n_after - shown);
    return 0;
}
