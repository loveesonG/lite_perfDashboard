# lite_perfDashboard

一个用 C++20 实现的 Linux 主机性能监控系统。普通用户运行的 Worker 读取真实的 `/proc`，通过 gRPC 把整机 CPU 和内存快照发给 Manager。Manager 将每次有效采样保存为一条 MySQL 记录。查询端只调用 RPC，不需要数据库账号。

**最小验证目标**：在主机 A 连续上报 5 个有效时间窗，在主机 B 查到 5 条对应记录，再从 A 查回第 5 条。首个 CPU 快照只建立基线，不是一次上报。

- [数据流与目录](#数据流与目录)
- [构建与单元测试](#构建与单元测试)
- [准备独立数据库](#准备独立数据库)
- [运行与跨机连接](#运行与跨机连接)
- [配置参考](#配置参考)
- [采样与存储语义](#采样与存储语义)
- [对账与故障验证](#对账与故障验证)
- [排错与边界](#排错与边界)

## 数据流与目录

```text
主机 A                                           主机 B
/proc/stat + /proc/meminfo + sysconf
            │
        lite_worker ── Push ───┐             ┌── lite_manager ── Unix socket ── MySQL
                               ├─ SSH 转发 ──┤        │                    server_performance
        lite_query ─ GetLatest ┘             └────────┘
```

| 文件或目录 | 责任 |
| --- | --- |
| `proto/monitor.proto` | `lite.v1` 的消息、`PushService.Push` 和 `QueryService.GetLatest` |
| `worker/procfs.cpp` | 从输入流解析 CPU 与内存，维护 CPU 相邻窗口 |
| `worker/main.cpp` | 定时采集、生成样本、调用 Push、核对应答 |
| `common/config.cpp` | 严格解析配置，校验端点和密码文件权限 |
| `common/sample.cpp`、`common/rpc.hpp` | 样本校验、采样键、JSON、通道与期限 |
| `manager/main.cpp`、`manager/services.cpp` | 注册同步服务、请求校验、状态码映射与停机 |
| `manager/store.cpp` | 每个请求独占 MySQL 连接；通过预处理语句读写 |
| `client/main.cpp` | 根据主机别名查询最新一条记录 |
| `sql/init.sql`、`config/*.example` | 表结构和不含密钥的示例配置 |
| `tests/` | 采集、协议单测和显式运行的 RPC 集成测试 |

没有共享原有项目的二进制接口。两端使用同一份协议，各自在本机生成和编译桩代码。无需加载内核模块，也不依赖 eBPF、GPU 或特权采集设备。

## 构建与单元测试

要求 Linux、支持 C++20 的编译器、CMake 3.20+、pkg-config、Protobuf、gRPC C++ 与 `grpc_cpp_plugin`。Manager 还需要 MySQL C 客户端开发库。建表使用 MySQL 8.0.16+ 的 `CHECK` 约束。

已验证的组合：Ubuntu 22.04 x86-64、GCC 11.4、CMake 3.22、gRPC 1.30.2、Protobuf 3.12.4、MySQL 8.0.46。这是验证环境，不是所有依赖的最低版本声明。

在**新开发环境**按需安装依赖（已有环境可以跳过）：

```bash
sudo apt-get install build-essential cmake pkg-config libprotobuf-dev protobuf-compiler \
  libgrpc++-dev protobuf-compiler-grpc libmysqlclient-dev
```

MySQL 实例需另外准备。不要在现有生产实例上直接执行本文的演示步骤。以下命令均以仓库根目录为当前目录。

```bash
git clone https://github.com/loveesonG/lite_perfDashboard.git
cd lite_perfDashboard
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

只在 Worker 主机编译客户端时，可省去 `libmysqlclient-dev`：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DLITE_BUILD_MANAGER=OFF
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

`BUILD_TESTING` 默认开启。`collectors` 测试固定样本和 Linux 实机读取；`contract` 测试配置、字段存在性、边界数值和应答匹配。它们不连接数据库。`rpc_probe` 会发出真实请求，故意不注册为自动运行的单测。

## 准备独立数据库

在 **Manager 所在的主机 B** 操作。选择自有、隔离的 MySQL 实例，使用它的 Unix socket。以下假设管理员通过本机 socket 和交互式密码登录；若使用其他认证方式，请按该实例的管理方式执行相同 SQL。

```bash
read -r -p '专用 MySQL socket 的绝对路径: ' DB_SOCKET
test -S "$DB_SOCKET" || { echo '找不到指定的 socket'; exit 1; }
mysql --no-defaults --protocol=SOCKET --socket="$DB_SOCKET" -u root -p \
  -e 'SELECT @@datadir, @@socket, VERSION();'
```

**先确认目录和 socket 属于目标实例**。然后初始化数据库和表：

```bash
mysql --no-defaults --protocol=SOCKET --socket="$DB_SOCKET" -u root -p < sql/init.sql
mysql --no-defaults --protocol=SOCKET --socket="$DB_SOCKET" -u root -p
```

在 MySQL 会话中，为全新的开发实例单独创建最小权限用户。以下随机口令语法需要 MySQL 8.0.18+。将生成的口令保存在本机安全位置，不要复制到源码、工单或日志。已有应用用户时跳过建用户步骤，核对其权限即可。

```sql
CREATE USER 'lite_perf_app'@'localhost' IDENTIFIED BY RANDOM PASSWORD;
GRANT SELECT, INSERT ON lite_perf_dashboard.server_performance TO 'lite_perf_app'@'localhost';
SHOW GRANTS FOR 'lite_perf_app'@'localhost';
```

退出 MySQL 会话后，以**实际运行 Manager 的普通用户**在 Bash 中执行。该示例使用新建的私有目录，不会覆盖已有配置。不要打开 shell 调试跟踪。

```bash
umask 077
LITE_DIR=$(mktemp -d "$HOME/.lite-demo.XXXXXXXX")
read -r -s -p '应用用户口令: ' APP_PASSWORD; printf '\n'
printf '%s\n' "$APP_PASSWORD" > "$LITE_DIR/mysql.key"
unset APP_PASSWORD
chmod 600 "$LITE_DIR/mysql.key"
printf 'listen=127.0.0.1:50052\ndb_socket=%s\ndb_user=lite_perf_app\ndb_password_file=%s/mysql.key\n' \
  "$DB_SOCKET" "$LITE_DIR" > "$LITE_DIR/manager.conf"
printf '本次配置目录：%s\n' "$LITE_DIR"
```

`db_socket` 和 `db_password_file` 必须是绝对路径。密码文件必须是当前运行用户拥有的普通文件，其他用户和组不可读写；不接受符号链接。Manager 不使用数据库 root 账号。数据库名固定为 `lite_perf_dashboard`。

## 运行与跨机连接

### 1. 主机 B：启动 Manager

```bash
./build/lite_manager "$LITE_DIR/manager.conf"
```

`READY port=50052` 表示 RPC 服务已监听，不代表数据库权限正确。实际连接在请求到来时创建；后面的空查询和写入分别验证读、写路径。

### 2. 主机 A：建立受保护通道

示例中的 `lite-manager-host` 是你自己配置的 SSH 主机别名。先独立核验 SSH 主机身份。保持此终端运行，后续命令在另一个终端执行。

```bash
ssh -N -T -o ExitOnForwardFailure=yes \
  -L 127.0.0.1:50052:127.0.0.1:50052 lite-manager-host
```

单机开发时无需转发。程序只接受 `127.0.0.1:端口`；不要把明文 gRPC 端口或 MySQL 暴露到公网。SSH 保护跨主机链路，但本机回环不是按用户隔离的认证边界；只在可信主机验证。多租户生产环境应另设应用层身份认证和授权。

### 3. 主机 A：运行 Worker，然后查询

```bash
./build/lite_worker config/worker.example
./build/lite_query latest --host linux-node-01 --config config/query.example --json
```

示例 Worker 每 5 秒采集一次，默认示例共 5 次上报。刚启动先输出 `warmup`，约 5 秒后才会出现第一条 `push`。正常完成约需 25 秒。不要将示例别名同时分配给多台机器。删除 `--json` 可查看 Protobuf 文本。

成功时 Worker 的标准输出为逐行 JSON。`sample` 是原始样本；`record_id` 是数据库主键；`ack_sample_id` 必须等于 `sample.sample_id`。CLI 的 JSON 含 `record_id` 和完整的 `sample`。出错信息写入标准错误。处理大整数时请使用能精确表示 64 位整数的解析器。

```text
lite_worker WORKER.conf
lite_manager MANAGER.conf
lite_query latest --host HOST --config QUERY.conf [--json]
```

有限次数 Worker 全部成功时退出 0；有失败或提前终止时退出 1；启动失败、配置错误或有限模式连续三次没有有效样本等情况退出 2。查询失败返回非零。用 Ctrl+C 或 SIGTERM 停止自己启动的进程；结束后关闭专用转发。程序不负责启动、停止或删除数据库。

## 配置参考

严格 `key=value`，不在等号两侧加空格，空行及以 `#` 开头的整行注释会跳过；不展开变量，不接受未知键、重复键、空值或数字后缀。把实际配置放在仓库外。

| 文件 | 键 | 含义与默认值 |
| --- | --- | --- |
| Worker、Query | `endpoint` | 必填，回环地址，如 `127.0.0.1:50052` |
| Worker、Query | `deadline_ms` | 默认 2000，范围 1–60000；Worker 要求小于采样周期 |
| Worker | `host_id` | 必填，1–64 个 ASCII 字母、数字、点、下划线或连字符；区分大小写 |
| Worker | `interval_ms` | 采样周期，默认 5000，范围 100–86400000 |
| Worker | `count` | 默认 0 表示持续运行；示例为 5，计入失败上报，不计预热与无效窗口 |
| Manager | `listen` | 必填，回环监听地址；所有端点均拒绝端口 0 和预留的 50051 |
| Manager | `db_socket` | 专用本地 MySQL socket 绝对路径 |
| Manager | `db_user` | 专用应用账号，非 root |
| Manager | `db_password_file` | 私有单行密码文件的绝对路径，建议权限 0600 |

## 采样与存储语义

- **CPU**：仅取 `/proc/stat` 名称恰为 `cpu` 的整机汇总行。读取 `user nice system idle iowait irq softirq steal`，先对相邻 `uint64_t` 计数器做差，再转换为浮点。`guest`、`guest_nice` 已包含在前两项，不重复相加。
- **口径**：`CPU% = 100 × (总增量 − Δidle − Δiowait) / 总增量`。`steal` 计入主机压力。计数回退、总增量为零或缺失快照时不伪造 0%；合法 0% 是有效样本。首帧或丢失快照后的首个成功快照只建立基线。
- **内存**：`MemTotal`、`MemAvailable` 的 kB 乘以 1024 得到字节。不能以 `MemFree` 替代可用量；可用量可以为零。核数由 `sysconf(_SC_NPROCESSORS_ONLN)` 获取。
- **时间**：使用单调时钟调度，错过周期不批量补发。`ts_ms` 是采样窗口结束时的 UTC Unix 毫秒，数据库列为 `ts`。`received_at` 由数据库 UTC 时钟写入。两者的差值包含时钟偏差，不能直接当成网络延迟。
- **字段存在性**：CPU 和可用内存采用 Protobuf 包装类型，缺失不等于零。非有限 CPU、越界值、缺字段、总内存或核数为零、可用量大于总量会被拒绝。
- **持久化**：一帧一条 InnoDB 自动提交语句。每次 RPC 独占连接和语句，作用域结束后释放。只有写入影响一行且获得非零主键才返回成功。`(host_id, sample_id)` 是唯一键；`sample_id` 是发送前生成的 128 位随机数，用 32 个小写十六进制字符表示。
- **最新记录**：按主机过滤后使用 `ORDER BY ts DESC, id DESC LIMIT 1`，与 `(host_id, ts, id)` 索引对应。相同毫秒取较大主键，迟到的旧样本不会覆盖更新采样。自增主键可能有空洞，不可用最大主键代替总行数。

### 失败语义

| 情况 | gRPC 状态 | 行为 |
| --- | --- | --- |
| 非法样本或非法主机名 | `INVALID_ARGUMENT` | 不进入写入路径 |
| 合法主机没有记录 | `NOT_FOUND` | 与数据库故障区分 |
| 重复的主机与采样键 | `ALREADY_EXISTS` | 不插入第二行 |
| 数据库无法连接 | `UNAVAILABLE` | 不返回成功主键 |
| 明确拒写，例如缺少 INSERT 权限 | `INTERNAL` | 不返回成功主键 |
| 写出后连接中断，无法确认提交 | `UNKNOWN` | 不假定已回滚 |
| 客户端超过期限 | `DEADLINE_EXCEEDED` | 数据可能已经提交 |

本版只提供数据库唯一键保护，不自动重发旧帧。RPC 超时不等于数据库没有写入；排查时保留原始 `sample_id`，不要用新键重造同一次采样。Worker 在下一周期继续采集，不依赖上一帧 ACK 推进 CPU 基线。

## 对账与故障验证

每次测试使用全新的主机别名，或在开始前记录基准行数。在隔离数据库的 SQL 会话中执行：

```sql
USE lite_perf_dashboard;
SET @host = 'linux-node-01';
SELECT COUNT(*) AS rows_seen, COUNT(DISTINCT sample_id) AS samples
FROM server_performance WHERE host_id = @host;
SELECT id, sample_id, ts, cpu_percent, logical_cpu_count,
       mem_total_bytes, mem_available_bytes, received_at
FROM server_performance WHERE host_id = @host ORDER BY ts, id;
```

五帧通过条件：5 条成功 ACK、5 个不同样本键、5 条新增记录；逐条比较 ID、时间、CPU、核数和内存。再将 `lite_query` 查回的完整样本与第 5 帧比较。不要只看行数或进程是否存活。

**仅在自己的空白测试库运行以下集成程序。** `ordering` 插入合成记录；不要对持续运行的业务主机别名重复执行。其余故障场景需先按下表准备对应环境。

```bash
./build/rpc_probe config/query.example test-invalid-01 invalid
./build/rpc_probe config/query.example test-order-01 ordering
```

| 验收动作 | 预期 |
| --- | --- |
| `invalid` | 9 种非法帧及非法查询返回 `INVALID_ARGUMENT`，未知主机返回 `NOT_FOUND`，不新增行 |
| `ordering` | 合法零值回读、重复键拒绝、同毫秒排序、迟到旧帧；最终只有 3 条记录 |
| Manager 使用只有 SELECT 的独立测试账号，执行 `rpc_probe config/query.example test-ro-01 denied` | 可以查询；写入返回 `INTERNAL`，无成功主键、无新增行；恢复正常账号后可写 |
| 指向不存在的测试 socket，执行 `rpc_probe config/query.example test-db-01 unavailable` | 查询和写入都返回 `UNAVAILABLE` |
| Worker 连续运行，单独暂停测试 Manager 一个完整周期后恢复 | 失败可见，不重启 Worker 即可继续发送新样本 |

## 排错与边界

- `READY` 之后仍然 `UNAVAILABLE`：先查 SSH 转发和回环端口，再查专用 socket、实例状态及应用账号。不要通过开放公网端口解决。
- `NOT_FOUND`：检查主机别名大小写、是否已经过了首个完整 CPU 时间窗，以及上报是否取得成功 ACK。
- `INTERNAL`：查看 Manager 端数字错误码，例如 MySQL `1142` 表示缺少所需表权限。不要将数据库明文错误、配置或口令回传给远程调用者。
- 使用未插桩的 Ubuntu gRPC 1.30.2 二进制库时，ASan 可能改变 gRPC 头文件中的互斥量布局。仅在确认此组合时为**整个检查构建**增加 `-DGRPC_ASAN_SUPPRESSED` 以对齐 ABI，业务代码仍启用 `-fsanitize=address,undefined`。不要把该宏加入普通 Release。
- 本项目提供主机级 CPU、内存、在线核数及最新记录查询；不是容器配额监控。尚不包含历史分页、排名、持久化离线队列、eBPF、GPU 或 Web 展示。仓库不包含真实端点、运行配置、数据库转储或验收日志。
