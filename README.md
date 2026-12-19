# lite_perfDashboard · Linux 服务器性能监控系统

## 项目结构

```text
lite_perfDashboard/
├── worker/          # procfs、可选 eBPF 和 GPU 采集、上报和重试
├── manager/         # 接收数据、读写 MySQL、提供查询接口
├── client/          # lite_query 命令行客户端
├── common/          # 配置解析、样本校验、评分规则
├── proto/           # Protobuf 消息与 gRPC 接口
├── config/          # 配置示例
├── sql/             # 建库建表和迁移脚本
├── tests/           # 单元测试及集成测试程序
└── CMakeLists.txt   # 编译入口
```

Worker 默认每 5 秒采集一次主机指标，通过 gRPC 上报给 Manager。Manager 把数据写入 MySQL。使用 `lite_query` 就能查看最新采样、历史记录、健康评分和在线主机排名。

```text
lite_worker ── 上报 ──┐
                      ├── lite_manager ── 本机 MySQL
lite_query  ── 查询 ──┘
```

## 项目技术栈

| 类别 | 技术 | 用途 |
| --- | --- | --- |
| 开发语言 | C++20 | 实现采集端、管理端和命令行查询工具 |
| 指标采集 | Linux procfs、`sysconf` | 获取 CPU、内存、负载、磁盘、网络和软中断数据 |
| 可选采集 | libbpf、NVIDIA NVML | 统计内核事件和读取显卡传感器 |
| 进程通信 | gRPC、Protocol Buffers | 定义消息和接口，传输采样数据与查询结果 |
| 独立压测 | C++ 并发客户端、Python 3 | 启动临时实例、测量 Push 延迟和吞吐、对账 |
| 数据存储 | MySQL、InnoDB | 保存采样记录，按主机和时间检索数据 |
| 跨机连接 | OpenSSH | 通过 SSH 端口转发连接远端 Manager |
| 编译与测试 | CMake、pkg-config、CTest | 查找依赖、编译程序、运行单元测试 |

## 环境依赖要求

- **操作系统**：Ubuntu 22.04，使用 Bash 执行下方命令。
- **编译器**：支持 C++20 的 GCC 或 Clang，已验证 GCC 11.4。
- **构建工具**：CMake 3.20 及以上、Make、pkg-config。
- **通信依赖**：gRPC C++ 和 Protobuf 开发库，以及 `protoc`、`grpc_cpp_plugin`。
- **数据库**：MySQL 8.0.18 及以上、MySQL 客户端和开发库。仅管理主机需要安装，纯采集端不需要。
- **采集权限**：基础采集只需普通用户能读取 `/proc`，无需加载内核模块。
- **可选依赖**：GPU 需要 NVIDIA 驱动和 `libnvidia-ml.so.1`；eBPF 需要 Clang、libbpf 和内核跟踪权限。独立压测需要 Python 3、MySQL 服务端和客户端。首次运行不用启用这些扩展。
- **多机部署**：采集端需要 OpenSSH 客户端，并能通过 SSH 登录管理主机。单机运行不需要 SSH。

## 1. 安装依赖并编译

**第一次使用，先在一台 Ubuntu 主机上完成下面 4 步。** 准备两个 Bash 终端，用同一个普通用户进入项目根目录，确认能看到 `CMakeLists.txt` 和 `sql/init.sql`。接入其他主机见 [多机部署](#多机部署)。

```bash
sudo apt update
sudo apt install -y build-essential cmake pkg-config \
    libprotobuf-dev protobuf-compiler libgrpc++-dev protobuf-compiler-grpc \
    mysql-server mysql-client libmysqlclient-dev
sudo systemctl start mysql

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DLITE_BUILD_MANAGER=ON
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

编译后，`build/` 目录下有 `lite_manager`、`lite_worker` 和 `lite_query`。三项单元测试不需要数据库账号。

## 2. 创建数据库、表和用户

**终端 1**：在项目根目录登录本机 MySQL。如果 Ubuntu 用系统账号认证，直接执行 `sudo mysql`。

```bash
sudo mysql -u root -p
```

在 `mysql>` 下执行：

```sql
SELECT @@socket, @@datadir;
```

确认这是你要用的开发实例。下面的命令供**首次安装**使用；已有项目库和账号时，先核对表结构与权限，不要重复建用户。`init.sql` 不会升级已有表。

```sql
SOURCE sql/init.sql;
CREATE USER 'lite_perf_app'@'localhost' IDENTIFIED BY RANDOM PASSWORD;
GRANT SELECT, INSERT ON lite_perf_dashboard.server_performance TO 'lite_perf_app'@'localhost';
SHOW TABLES FROM lite_perf_dashboard;
```

看到 `server_performance` 就说明表已建好。**记下 `@@socket` 的路径和 `CREATE USER` 返回的随机密码**，然后在 `mysql>` 输入 `\q` 退出。下一步用的是应用密码，不是 root 密码。

## 3. 生成运行配置

**终端 1**：退出 MySQL 后，把下面整段粘贴到 Bash。先粘贴上一步 `@@socket` 的值，再输入 `lite_perf_app` 的密码（输入时不显示字符）。命令会在个人目录生成三份配置，不用改源码。

```bash
(
  set -e
  umask 077
  DIR="$HOME/.lite-demo"
  read -r -p 'MySQL socket 绝对路径: ' DB_SOCKET
  [[ "$DB_SOCKET" = /* && -S "$DB_SOCKET" ]] || { echo '找不到该 socket，请核对路径'; exit 1; }
  read -r -s -p 'lite_perf_app 密码: ' PASSWORD
  printf '\n'
  [[ -n "$PASSWORD" ]] || { echo '密码不能为空'; exit 1; }
  mkdir "$DIR"
  printf '%s\n' "$PASSWORD" > "$DIR/mysql.key"
  unset PASSWORD
  chmod 600 "$DIR/mysql.key"

  cat > "$DIR/manager.conf" <<EOF
listen=127.0.0.1:50053
db_socket=$DB_SOCKET
db_user=lite_perf_app
db_password_file=$DIR/mysql.key
offline_after_ms=15000
EOF

  cat > "$DIR/worker.conf" <<EOF
endpoint=127.0.0.1:50053
host_id=node-01
interval_ms=5000
count=3
EOF

  cat > "$DIR/query.conf" <<EOF
endpoint=127.0.0.1:50053
EOF
)
```

`db_socket` 是 MySQL 启动时创建的通信文件，例如 `/var/run/mysqld/mysqld.sock`。不用自己在 `/run` 下建目录。`mysql.key` 是刚才保存密码的文件，只有运行 Manager 的用户可以读写。

配置只需生成一次。若 `.lite-demo` 已存在，命令会停止，避免覆盖旧文件。之后直接使用现有配置，或按上面的内容修改对应文件。

## 4. 快速开始

### 终端 1：启动 Manager

```bash
./build/lite_manager "$HOME/.lite-demo/manager.conf"
```

看到 `READY port=50053` 后保持运行。它只表示端口已监听，接下来用 Worker 验证能否写库。

### 终端 2：上报 3 次，再查回最后一条记录

```bash
./build/lite_worker "$HOME/.lite-demo/worker.conf" && \
./build/lite_query latest --host node-01 --config "$HOME/.lite-demo/query.conf" --json
```

- 启动时先看到 `warmup`。这是采集计数器初值，不写库。
- 约 5 秒后开始输出 `push`。正常情况下共 3 条，每条都有 `"ok":true` 和 `record_id`。
- 约 15 秒后 Worker 自动退出，紧接着输出查询结果。**最后一次上报和查询结果的 `record_id`、`sample.sample_id` 一致，且 `host_id` 为 `node-01`，就跑通了。**

要持续监控，把 `worker.conf` 中的 `count=3` 改为 `count=0`，单独启动 Worker，另开终端查询。停止时先在 Worker 终端按 `Ctrl+C`，再停止 Manager。

## 查询数据

在项目根目录执行。查询端访问 Manager，不需要数据库账号。去掉 `--json` 可查看文本输出。

```bash
Q="$HOME/.lite-demo/query.conf"

# 最新一次采样，包含逐核 CPU、磁盘、网卡等明细
./build/lite_query latest --host node-01 --config "$Q" --json

# 最近两条历史记录
./build/lite_query history --host node-01 --limit 2 --config "$Q" --json

# 在线状态、CPU、内存和健康分数
./build/lite_query health --host node-01 --config "$Q" --json

# 在线主机前 10 名，以及在线、离线主机总数
./build/lite_query ranking --limit 10 --config "$Q" --json
```

**为什么还能查到数据，排名却空了？** 示例 Worker 上报 3 次就退出。最后一次入库超过 15 秒，主机会离线，历史记录仍保留。重新启动 Worker，下一次成功上报后就会恢复在线。

### 按时间查询和翻页

```bash
# 最近一小时，时间参数为 Unix 毫秒
FROM=$(date -d '1 hour ago' +%s%3N)
TO=$(date +%s%3N)
./build/lite_query history --host node-01 --from-ms "$FROM" --to-ms "$TO" \
    --limit 2 --config "$Q" --json
```

如果 `next_cursor` 不是 `null`，复制它的值，不带双引号。在同一终端执行：

```bash
read -r -p 'next_cursor: ' CURSOR
./build/lite_query history --host node-01 --from-ms "$FROM" --to-ms "$TO" \
    --limit 2 --cursor "$CURSOR" --config "$Q" --json
```

- 历史记录按采样时间从新到旧排列，同一毫秒内先返回主键较大的记录。时间范围含起点、不含终点，省略任一端即不限制该端。
- 默认每页 50 条，最多 200 条。数据较大时可能提前分页，以 `next_cursor` 为准。翻页时保持主机和时间范围不变。

### 健康评分和离线判断

```text
内存使用率 = (总内存 - 可用内存) / 总内存 × 100
健康分数   = 100 - (整机 CPU 使用率 + 内存使用率) / 2
```

两项使用率都按百分数计算。例如 CPU 使用率 20%、内存使用率 60%，得分就是 60。分数越高，当前资源压力越低。排名按分数降序，同分按 `host_id` 升序，默认 20 名，最多 100 名。

`latest` 看最新**采样时间**，`health` 看最新**入库时间**。超过离线阈值才算离线。离线主机不返回分数，也不参与排名；在线零分仍有效。

## 多机部署

管理主机保持 Manager 运行。下面在第二台 Linux 主机上接入 `node-02`，两台机器使用同一份源码。**不要把管理主机的密码文件复制到采集端。**

### 1. 在第二台主机编译 Worker 和查询端

```bash
sudo apt update
sudo apt install -y build-essential cmake pkg-config openssh-client \
    libprotobuf-dev protobuf-compiler libgrpc++-dev protobuf-compiler-grpc
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DLITE_BUILD_MANAGER=OFF
cmake --build build -j2
```

### 2. 在第二台主机建立 SSH 转发

确认可以通过 SSH 登录管理主机并核对主机身份。在终端 1 执行，按提示输入管理主机的 `用户名@地址`，保持连接：

```bash
read -r -p '管理主机 SSH 登录地址: ' MANAGER_SSH
ssh -NT -o ExitOnForwardFailure=yes \
    -L 127.0.0.1:50053:127.0.0.1:50053 "$MANAGER_SSH"
```

Worker 连接本机 `50053`，SSH 将请求转到管理主机的 `50053`。不用开放 MySQL 端口，也不要把 `endpoint` 改成公网 IP。
认证成功后终端将保持静默，请勿关闭，另开终端继续操作。

可以通过以下命令验证：
```bash
cd ~/lhx/workspace/perfDashboard
ss -ltnp 'sport = :50053'
```
如果出现 127.0.0.1:50053 且监听进程为 ssh，说明本地转发监听已经建立。

### 3. 在第二台主机启动 Worker

终端 2 进入项目根目录，执行：

```bash
mkdir -p "$HOME/.lite-demo"
cat > "$HOME/.lite-demo/node-02.conf" <<EOF
endpoint=127.0.0.1:50053
host_id=node-02
count=0
EOF
./build/lite_worker "$HOME/.lite-demo/node-02.conf"
```

看到首次上报成功后，回到**管理主机**查询：

```bash
./build/lite_query latest --host node-02 --config "$HOME/.lite-demo/query.conf" --json
./build/lite_query ranking --config "$HOME/.lite-demo/query.conf" --json
```

要同时看到两台主机，在管理主机也持续运行 `node-01` 的 Worker。以后每增加一台采集端，重复上述操作并换一个 `host_id`。停止时先停止 Worker，再关闭 SSH 转发。

## 监控指标

| 指标 | 数据来源 | 采集内容 |
| --- | --- | --- |
| CPU | `/proc/stat`、`sysconf` | 整机与逐核使用率、在线逻辑核数 |
| 内存 | `/proc/meminfo` | 总量、可用量，单位 B |
| 系统负载 | `/proc/loadavg` | 1、5、15 分钟平均负载，不是百分比 |
| 磁盘 | `/proc/diskstats` | 每个设备的读写 B/s、读写 IOPS |
| 网络 | `/proc/net/dev` | 每个接口的收发 B/s、收发包数/s |
| 软中断 | `/proc/softirqs` | 各类软中断每秒发生次数，按核求差后汇总 |
| eBPF | Linux raw tracepoint | 整机调度切换、任务创建（含线程）、TCP 重传跟踪点的事件次数/s，不是包数或字节数 |
| GPU | NVIDIA NVML | 按 UUID 读取利用率（%）、总显存、已用显存和驱动保留显存（B，已用不含保留）、温度（°C）和功耗（W） |

速率按两次读取之间的实际时间计算。新增设备或计数器重置后需要重新预热，缺测不填零。磁盘可能同时列出整盘和分区，网卡包含回环和虚拟接口，不能直接相加作为整机吞吐。

## 可选采集

先跑通基础链路。已有部署先更新 Manager 和查询端，再给 Worker 开启新指标。复用 `procfs_wire`，不需要改表。不要用旧版 Manager 接收带新字段的样本。

- **GPU**：在采集主机确认 `nvidia-smi` 能读到显卡，在 `worker.conf` 中加入 `gpu=1`，重新启动 Worker。无需 CUDA 开发包。仅报告可读的传感器，按 UUID 排序，最多支持 64 张卡。驱动缺少 `nvmlDeviceGetMemoryInfo_v2` 时省略显存字段，避免把驱动保留量计入已用量。
- **eBPF**：在采集主机执行下面的编译命令，并在 `worker.conf` 中加入 `ebpf=1`。程序只统计三个事件，不改 TC，不采集报文内容。退出时释放跟踪点。

```bash
sudo apt install -y clang libbpf-dev xxd
cmake -S . -B build-events -DCMAKE_BUILD_TYPE=Release -DLITE_BUILD_MANAGER=OFF -DLITE_ENABLE_EBPF=ON
cmake --build build-events --target lite_worker -j2
sudo ./build-events/lite_worker "$HOME/.lite-demo/worker.conf" # 选取主机对应的配置文件
```

运行 eBPF 需要管理员为可信 Worker 授予内核要求的权限（通常为 `CAP_BPF`、`CAP_PERFMON`）。未编译、权限不足或跟踪点不全时，跳过整组内核指标；无驱动或无可读显卡时跳过 GPU。基础采集继续，启动时不可用的库或跟踪点在修复后需重启 Worker。用 `latest --json` 或 `history --json` 查看 `sample.procfs.ebpf` 和 `sample.procfs.gpus`。缺失与实测零值不同，二者不参与健康评分。

## 独立性能压测

在有 MySQL 的测试机上，以普通用户从项目根目录运行。脚本在 `/tmp` 创建独立数据目录，禁用 MySQL 网络和二进制日志，使用随机回环端口启动临时 Manager。无需提供数据库密码或现有配置。测试仍会消耗本机 CPU 和磁盘资源。

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release -DLITE_BUILD_BENCHMARK=ON
cmake --build build-bench --target lite_manager push_bench -j2
python3 tests/benchmark.py build-bench 1200
```

每档并发 1、2、4、8、16，共用一个 gRPC 通道，每线程一次只发一条。每档先预热 32 条，再发送指定总数（16 的倍数，最多 20000）。合成帧含全部指标；不重试。每行 JSON 输出成功吞吐 `qps`、成功请求的延迟分位数（毫秒）、状态码和 SQL 对账结果。`exact=true` 表示主机、样本 ID 和入库 ID 逐条匹配；最后的 `stopped=true` 表示临时服务已退出。结果不包含实际采集、跨机传输或历史查询耗时。

### 同条件对比短连接与连接池

```bash
python3 tests/pool_compare.py build-bench --requests 4800 --pairs 4
```

同一套带统计的 Manager 和客户端交替跑两种模式，A 为短连接，B 为最多 16 个连接。每轮重新创建临时数据库，每个并发档先预热再取计数器基线。逐档输出 JSON，`created` 是计时区间内新建的业务连接数，另用 MySQL 的 `Connections` 增量核对；`acquire_us` 是每请求从开始申请到可用的平均微秒数（包括排队、存活检查和必要的建连），`release_us` 是归还或关闭的平均微秒数。`connect_us` 仅统计实际建连的平均耗时，无建连时为 `null`。这些是线程耗时，不是 CPU 时间。对比各档多轮中位数，不要把短测峰值当作持续容量。

### 对比 INSERT 预编译语句复用

```bash
python3 tests/pool_compare.py build-bench --statement --requests 4800 --pairs 4
```

两组都用 16 个连接、等待上限 250 毫秒。A 每次写入重新预编译，B 每条连接只在第一次写入时预编译。`stmt_hits` 是复用次数，`stmt_setup_us` 是每请求获取语句的平均微秒数（含必要的初始化和预编译，不含参数绑定、执行和关闭）。`mysql_stmt` 记录计时窗口内 MySQL 实际的预编译、执行、关闭和自动重编译次数。预热后已存在的语句可继续复用，关闭连接时才释放。

## 配置说明

`config/` 下的 `.example` 使用 `50052`端口，本文的演示命令使用 `50053`端口，用户配置时选定一个固定端口用，不要混用。配置一行一个 `key=value`，等号两侧不加空格。手写路径时填绝对路径，程序不会展开 `~` 或 `$HOME`。

| 组件 | 参数 | 说明 |
| --- | --- | --- |
| Manager | `listen` | 必填，监听 `127.0.0.1:端口` |
| Manager | `db_socket`、`db_user`、`db_password_file` | 必填，本机 MySQL socket 路径、非 root 用户、密码文件路径 |
| Manager | `offline_after_ms` | 默认 15000 毫秒 |
| Manager | `db_pool_size` | 读写共用的连接上限，默认 16，按需建立；1–128 启用，0 恢复每次请求新建连接 |
| Manager | `db_pool_wait_ms` | 池满时最多排队的毫秒数，默认 250，范围 1–5000；不含建连和 SQL 时间 |
| Manager | `db_stmt_cache` | 默认 0；设为 1 后每个池连接最多保留一个 INSERT 语句，关闭连接池时无效，不缓存查询结果 |
| Worker、Query | `endpoint` | 必填，本机 Manager 或 SSH 转发地址 |
| Worker、Query | `deadline_ms` | 单次请求超时，默认 2000 毫秒；Worker 要求小于采样周期 |
| Worker | `host_id` | 必填，区分大小写，1–64 个英文字母、数字、点、下划线或连字符 |
| Worker | `ebpf`、`gpu` | 各自默认 0，设为 1 开启对应采集 |
| Worker | `interval_ms`、`count` | 默认每 5000 毫秒采集一次；`count` 默认 0，持续运行，正数表示上报次数 |
| Worker | `max_attempts`、`backoff_ms`、`retry_budget_ms` | 默认最多尝试 3 次，初始退避上限 100 毫秒；默认周期和超时下，每帧总预算 4000 毫秒 |

每次采样在 `lite_perf_dashboard.server_performance` 中保存一行。`procfs_wire` 保存扩展指标，用 `latest` 或 `history` 即可读取。同一主机重发相同样本不会重复写入，也不会刷新在线时间；同一个样本 ID 携带不同内容会被拒绝。重试耗尽后继续下一周期，不会在重启后补发。

## 常见问题

| 现象 | 处理方法 |
| --- | --- |
| `SOURCE` 找不到文件 | 退出 MySQL，在含有 `sql/init.sql` 的项目根目录重新登录 |
| 找不到 `mysql.sock` | 在目标 MySQL 执行 `SELECT @@socket;`，把实际路径填入 `db_socket`。使用系统账号认证时，也可以直接在终端执行 `sudo mysql -e "SELECT @@socket;"` |
| `need a private password file` | 用创建密码文件的用户启动 Manager，执行 `chmod 600 "$HOME/.lite-demo/mysql.key"`，不要使用符号链接 |
| `cannot start Manager` | 用 `ss -ltn 'sport = :50053'` 检查端口。若已占用，统一更换监听、客户端和转发端口，避开保留端口 `50051` |
| `grpc_code=14` | 先检查 Manager 和 SSH 转发，再检查 MySQL 服务、socket 路径和账号 |
| `NOT_FOUND` | 核对 `host_id` 和大小写，确认 Worker 已出现首条成功的 `push` |
| `grpc_code=12` | 查询端调用了 Manager 不支持的接口。用同一份源码重新编译并启动两端 |
