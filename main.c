#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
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

typedef struct {
    double up;
    double l1, l5, l15;
    long ncpu;
    double cpu;
    unsigned long long mem_total, mem_avail, mem_used;
    unsigned long long swap_total, swap_free, swap_used;
    int n_procs;
    int zombies;
    Proc procs[MAX_PROCS];
} Snapshot;

static long clk_tck;
static int sort_by_mem;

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

static int collect_snapshot(Snapshot *s, int by_mem)
{
    CpuTimes a, b;
    if (read_cpu_times(&a) != 0) {
        fprintf(stderr, "procview: 读不到 /proc/stat，这里可能不是 Linux？\n");
        return -1;
    }

    static Proc before[MAX_PROCS];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int n_before = collect_procs(before, MAX_PROCS);

    /* 采两次，中间的差才是这段时间的真实 CPU 占用 */
    struct timespec wait = { .tv_sec = 0, .tv_nsec = 250000000L };
    nanosleep(&wait, NULL);

    if (read_cpu_times(&b) != 0) {
        fprintf(stderr, "procview: 读 /proc/stat 失败\n");
        return -1;
    }
    int n_after = collect_procs(s->procs, MAX_PROCS);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    double elapsed = (double)(t1.tv_sec - t0.tv_sec)
                   + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (elapsed <= 0.0)
        elapsed = 0.25;

    double dt = (double)(b.total - a.total);
    double di = (double)(b.idle_all - a.idle_all);
    s->cpu = dt > 0.0 ? (1.0 - di / dt) * 100.0 : 0.0;

    /* 每个进程的 CPU% = 这段时间它用掉的 tick / 这段时间的总 tick × 100（单核口径） */
    int zombies = 0;
    for (int i = 0; i < n_after; i++) {
        Proc *p = &s->procs[i];
        const Proc *old = find_proc(before, n_before, p->pid);
        unsigned long long delta = old ? (p->ticks - old->ticks) : p->ticks;
        p->cpu_pct = (double)delta / ((double)clk_tck * elapsed) * 100.0;
        if (p->state == 'Z')
            zombies++;
    }

    sort_by_mem = by_mem;
    qsort(s->procs, (size_t)n_after, sizeof s->procs[0], cmp_proc);

    s->n_procs = n_after;
    s->zombies = zombies;
    s->up = read_uptime();
    if (read_loadavg(&s->l1, &s->l5, &s->l15) != 0) {
        fprintf(stderr, "procview: 读不到 /proc/loadavg\n");
        return -1;
    }
    if (read_meminfo(&s->mem_total, &s->mem_avail,
                     &s->swap_total, &s->swap_free) != 0) {
        fprintf(stderr, "procview: 读不到 /proc/meminfo\n");
        return -1;
    }
    s->mem_used = s->mem_total >= s->mem_avail ? s->mem_total - s->mem_avail : 0;
    s->swap_used = s->swap_total >= s->swap_free ? s->swap_total - s->swap_free : 0;
    s->ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (s->ncpu < 1)
        s->ncpu = 1;
    return 0;
}

static void print_report(const Snapshot *s, int live)
{
    long up_s = (long)s->up;
    long days = up_s / 86400;
    long hours = (up_s % 86400) / 3600;
    long mins = (up_s % 3600) / 60;

    printf("procview 0.4 — Linux 机器体检");
    if (live)
        printf("    每 1 秒刷新 · 按 q 退出");
    printf("\n--------------------------------\n");
    printf("运行时长   %ld 天 %ld 小时 %ld 分\n", days, hours, mins);
    printf("系统负载   %.2f  %.2f  %.2f   (%ld 核)\n",
           s->l1, s->l5, s->l15, s->ncpu);
    printf("CPU 使用   %.1f%%\n", s->cpu);
    printf("内存       %.1f MiB / %.1f MiB   (%.0f%%)\n",
           (double)s->mem_used / 1024.0, (double)s->mem_total / 1024.0,
           s->mem_total ? (double)s->mem_used * 100.0 / (double)s->mem_total : 0.0);
    printf("交换       %.1f MiB / %.1f MiB\n",
           (double)s->swap_used / 1024.0, (double)s->swap_total / 1024.0);
    printf("进程       %d   僵尸 %d\n", s->n_procs, s->zombies);
    printf("\n");
    printf("%-7s %-5s %6s %10s  %s\n",
           "PID", "状态", "%CPU", "RSS(MiB)", "COMMAND");
    int shown = s->n_procs < 15 ? s->n_procs : 15;
    for (int i = 0; i < shown; i++) {
        const Proc *p = &s->procs[i];
        printf("%-7d %-5c %6.1f %10.1f  %s\n",
               p->pid, p->state, p->cpu_pct,
               (double)p->rss_kb / 1024.0, p->comm);
    }
    if (s->n_procs > shown)
        printf("... 还有 %d 个进程（-s mem 按内存排）\n", s->n_procs - shown);
}

static void json_print_string(FILE *out, const char *s)
{
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': fputs("\\\"", out); break;
        case '\\': fputs("\\\\", out); break;
        case '\b': fputs("\\b", out); break;
        case '\f': fputs("\\f", out); break;
        case '\n': fputs("\\n", out); break;
        case '\r': fputs("\\r", out); break;
        case '\t': fputs("\\t", out); break;
        default:
            if (*p < 0x20)
                fprintf(out, "\\u%04x", *p);
            else
                fputc(*p, out);
        }
    }
    fputc('"', out);
}

static void write_json(FILE *out, const Snapshot *s)
{
    fprintf(out, "{\n");
    fprintf(out, "  \"uptime_seconds\": %.2f,\n", s->up);
    fprintf(out, "  \"load\": [%.2f, %.2f, %.2f],\n", s->l1, s->l5, s->l15);
    fprintf(out, "  \"cpus\": %ld,\n", s->ncpu);
    fprintf(out, "  \"cpu_percent\": %.2f,\n", s->cpu);
    fprintf(out, "  \"memory\": {\"total_kb\": %llu, \"available_kb\": %llu, \"used_kb\": %llu, \"used_percent\": %.1f},\n",
            s->mem_total, s->mem_avail, s->mem_used,
            s->mem_total ? (double)s->mem_used * 100.0 / (double)s->mem_total : 0.0);
    fprintf(out, "  \"swap\": {\"total_kb\": %llu, \"free_kb\": %llu, \"used_kb\": %llu},\n",
            s->swap_total, s->swap_free, s->swap_used);
    fprintf(out, "  \"processes_total\": %d,\n", s->n_procs);
    fprintf(out, "  \"zombies\": %d,\n", s->zombies);
    fprintf(out, "  \"processes\": [\n");
    for (int i = 0; i < s->n_procs; i++) {
        const Proc *p = &s->procs[i];
        fprintf(out, "    {\"pid\": %d, \"state\": \"%c\", \"cpu_percent\": %.2f, \"rss_kb\": %llu, \"command\": ",
                p->pid, p->state, p->cpu_pct, p->rss_kb);
        json_print_string(out, p->comm);
        fprintf(out, "}%s\n", i + 1 < s->n_procs ? "," : "");
    }
    fprintf(out, "  ]\n}\n");
}

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int run_live(int by_mem)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "procview: --live 需要在终端里运行\n");
        return 1;
    }

    struct termios saved;
    if (tcgetattr(STDIN_FILENO, &saved) != 0) {
        fprintf(stderr, "procview: 读不到终端设置\n");
        return 1;
    }
    struct termios raw = saved;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
        fprintf(stderr, "procview: 进不了实时模式\n");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("\x1b[?25l");
    fflush(stdout);

    static Snapshot snap;
    while (!g_stop) {
        char ch;
        ssize_t r = read(STDIN_FILENO, &ch, 1);
        if (r == 1 && (ch == 'q' || ch == 'Q'))
            break;

        if (collect_snapshot(&snap, by_mem) != 0)
            break;
        printf("\x1b[H\x1b[2J");
        print_report(&snap, 1);
        fflush(stdout);

        /* 等约 1 秒，期间盯着键盘 */
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        int quit = 0;
        while (!g_stop) {
            r = read(STDIN_FILENO, &ch, 1);
            if (r == 1 && (ch == 'q' || ch == 'Q')) {
                quit = 1;
                break;
            }
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double dt = (double)(now.tv_sec - start.tv_sec)
                      + (double)(now.tv_nsec - start.tv_nsec) / 1e9;
            if (dt >= 1.0)
                break;
            struct timespec nap = { .tv_sec = 0, .tv_nsec = 50000000L };
            nanosleep(&nap, NULL);
        }
        if (quit)
            break;
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    printf("\x1b[?25h");
    fflush(stdout);
    return 0;
}

static int send_all(int fd, const char *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n <= 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static void http_send(int fd, int code, const char *reason, const char *ctype,
                      const char *body, size_t len)
{
    char header[512];
    int hlen = snprintf(header, sizeof header,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "\r\n",
        code, reason, ctype, len);
    if (hlen > 0)
        send_all(fd, header, (size_t)hlen);
    if (len > 0)
        send_all(fd, body, len);
}

static char *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0 || sz > 16 * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    *out_len = got;
    return buf;
}

static void handle_client(int fd, const char *webroot)
{
    char req[4096];
    size_t len = 0;
    while (len < sizeof req - 1) {
        ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (n <= 0)
            break;
        len += (size_t)n;
        req[len] = '\0';
        if (strstr(req, "\r\n\r\n"))
            break;
    }
    if (len == 0)
        return;

    char method[8] = {0}, target[512] = {0};
    if (sscanf(req, "%7s %511s", method, target) != 2) {
        const char *msg = "bad request\n";
        http_send(fd, 400, "Bad Request", "text/plain; charset=utf-8", msg, strlen(msg));
        return;
    }
    if (strcmp(method, "GET") != 0) {
        const char *msg = "only GET\n";
        http_send(fd, 405, "Method Not Allowed", "text/plain; charset=utf-8", msg, strlen(msg));
        return;
    }

    char *query = strchr(target, '?');
    int want_mem = 0;
    if (query) {
        *query++ = '\0';
        if (strstr(query, "sort=mem"))
            want_mem = 1;
    }

    if (strcmp(target, "/api/stats") == 0) {
        static Snapshot snap;
        if (collect_snapshot(&snap, want_mem) != 0) {
            const char *msg = "collect failed\n";
            http_send(fd, 500, "Internal Server Error", "text/plain; charset=utf-8", msg, strlen(msg));
            return;
        }
        char *buf = NULL;
        size_t blen = 0;
        FILE *m = open_memstream(&buf, &blen);
        if (!m) {
            const char *msg = "oom\n";
            http_send(fd, 500, "Internal Server Error", "text/plain; charset=utf-8", msg, strlen(msg));
            return;
        }
        write_json(m, &snap);
        fclose(m);
        http_send(fd, 200, "OK", "application/json; charset=utf-8", buf, blen);
        free(buf);
        return;
    }

    if (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0) {
        char path[512];
        snprintf(path, sizeof path, "%s/index.html", webroot);
        size_t flen = 0;
        char *body = read_whole_file(path, &flen);
        if (!body) {
            const char *msg = "index.html not found\n";
            http_send(fd, 404, "Not Found", "text/plain; charset=utf-8", msg, strlen(msg));
            return;
        }
        http_send(fd, 200, "OK", "text/html; charset=utf-8", body, flen);
        free(body);
        return;
    }

    const char *nf = "not found\n";
    http_send(fd, 404, "Not Found", "text/plain; charset=utf-8", nf, strlen(nf));
}

static int run_serve(int port, const char *webroot)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("procview: socket");
        return 1;
    }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0) {
        perror("procview: bind");
        close(srv);
        return 1;
    }
    if (listen(srv, 16) != 0) {
        perror("procview: listen");
        close(srv);
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("procview 0.5 — 网页界面在 http://localhost:%d/（Ctrl+C 退出）\n", port);
    fflush(stdout);

    while (!g_stop) {
        struct sockaddr_in cli;
        socklen_t cl = sizeof cli;
        int fd = accept(srv, (struct sockaddr *)&cli, &cl);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        handle_client(fd, webroot);
        close(fd);
    }
    close(srv);
    return 0;
}

int main(int argc, char **argv)
{
    int by_mem = 0;
    int json = 0;
    int live = 0;
    int serve = 0;
    int port = 18080;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "--live") == 0) {
            live = 1;
        } else if (strcmp(argv[i], "--serve") == 0) {
            serve = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "mem") == 0)
                by_mem = 1;
            else if (strcmp(argv[i], "cpu") != 0) {
                fprintf(stderr, "用法: %s [-s cpu|mem] [--json] [--live] [--serve [端口]]\n", argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "-s") == 0) {
            fprintf(stderr, "用法: %s [-s cpu|mem] [--json] [--live] [--serve [端口]]\n", argv[0]);
            return 2;
        } else {
            fprintf(stderr, "用法: %s [-s cpu|mem] [--json] [--live] [--serve [端口]]\n", argv[0]);
            return 2;
        }
    }

    clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck < 1)
        clk_tck = 100;

    if (serve)
        return run_serve(port, "web");
    if (live)
        return run_live(by_mem);

    static Snapshot snap;
    if (collect_snapshot(&snap, by_mem) != 0)
        return 1;

    if (json)
        write_json(stdout, &snap);
    else
        print_report(&snap, 0);
    return 0;
}
