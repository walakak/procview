# procview

A zero-dependency Linux machine health inspector written in C — reads `/proc`, prints a compact system summary and a sorted process list straight to the terminal.

用自己的话讲：一台不装任何依赖的 Linux 机器体检仪。编译好就能跑，终端里看这台机器的 CPU、内存、负载、谁最占资源、有没有僵尸进程；也能在浏览器里看实时仪表盘。

![procview 网页仪表盘](docs/screenshot.png)

## 功能（当前 v0.5）

- 系统概览：运行时长、系统负载、CPU 使用率、内存/交换、进程数与僵尸数
- 进程列表：PID、状态、%CPU、RSS、完整命令行
- 排序：默认按 CPU，`-s mem` 按内存
- `--json`：输出一份机器可读的 JSON（系统概览 + 进程数组）
- `--live`：每秒原地重画，像 top 一样滚动，按 `q` 退出
- `--serve [端口]`：内置小 HTTP 服务（默认 18080），提供网页仪表盘和 `/api/stats` JSON 接口
- CPU%/进程按两次采样之间的差值计算，不是静态假数据

## 编译与运行

```bash
make
./procview
./procview -s mem
./procview --json
./procview --live
./procview --serve          # 然后浏览器打开 http://localhost:18080/
```

环境：Linux（在 WSL2 Ubuntu 26.04 上测过）、gcc（C11）、make。零第三方依赖。

## 目录

```
main.c          全部 C 代码（读 /proc、终端界面、JSON、HTTP 服务）
web/index.html  网页仪表盘（原生 HTML/CSS/JS，无依赖）
Makefile        构建
```

## 网页界面

`./procview --serve` 会在本机起一个单线程小 HTTP 服务（默认端口 18080，可换）：

- `GET /` → `web/index.html`：深色仪表盘，卡片显示 CPU/内存/交换/运行时长/进程数，下面是进程表，每 2 秒自动刷新
- `GET /api/stats` → 与 `--json` 相同的 JSON；`?sort=mem` 按内存排

输出示例（终端模式）：

```
procview 0.4 — Linux 机器体检
--------------------------------
运行时长   0 天 0 小时 34 分
系统负载   0.07  0.06  0.00   (6 核)
CPU 使用   0.0%
内存       533.7 MiB / 5928.1 MiB   (9%)
交换       0.0 MiB / 4096.0 MiB
进程       38   僵尸 0

PID     状态   %CPU   RSS(MiB)  COMMAND
1       S        0.0       14.5  /sbin/init
...
```

## 数据来自哪里

| 文件 | 用途 |
| --- | --- |
| `/proc/stat` | 系统 CPU 总时间、进程 utime/stime |
| `/proc/loadavg` | 1/5/15 分钟负载 |
| `/proc/meminfo` | 内存与交换 |
| `/proc/uptime` | 运行时长 |
| `/proc/<pid>/stat` | 进程状态、ticks、RSS |
| `/proc/<pid>/cmdline` | 完整命令行 |

## 路线图

- [x] `--json` 输出，给脚本用
- [x] 每秒自动刷新（像 top 一样）
- [x] 网页前端：卡片 + 进程表，浏览器实时看（`--serve` + `web/index.html`）

## 许可证

MIT © walakak
