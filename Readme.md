# lite_perfDashboard

一个用 C++20 实现的 Linux 主机性能监控系统。普通用户 Worker 通过 gRPC 上报整机与逐核 CPU、系统负载、内存、磁盘、网卡和软中断指标。Manager 将每次有效采样保存为一条 MySQL 记录，查询端不需要数据库账号。

**v0.3.0 双机验收目标**：两台 Linux 主机用不同别名，同时采集并上报到同一 Manager。各取得 6 条 ACK，与 SQL 行逐条对账，并从两端分别查回两个别名的最后一帧。首个计数器快照仅预热。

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
/proc/stat、meminfo、loadavg、diskstats、net/dev、softirqs + sysconf
            │
        lite_worker ── Push ───┐             ┌── lite_manager ── Unix socket ── MySQL
                               ├─ SSH 转发 ──┤        │                    server_performance
        lite_query ─ GetLatest ┘             └────────┘
```

| 文件或目录 | 责任 |
| --- | --- |
| `proto/monitor.proto` | `lite.v1` 的消息、`PushService.Push` 和 `QueryService.GetLatest` |
| `worker/procfs.cpp` | 解析 procfs，按实例键维护相邻窗口、计算差分 |
| `worker/main.cpp` | 定时采集、生成样本、输出每帧最终结果与各次调用状态 |
| `worker/retry.hpp`、`worker/retry.cpp` | 单帧发送、应答核对、错误分类、指数退避与时间预算 |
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

`BUILD_TESTING` 默认开启。`collectors` 测试固定样本和 Linux 实机读取；`contract` 测试配置、字段存在性、边界数值和应答匹配；`retry` 使用虚拟时钟检验重试次数、期限截断、退避、中断和错误分类。三组单测不连接数据库。`rpc_probe`、`replay_test`、`ack_loss_server` 会发送或转发真实请求，只供手工集成验证，不注册进 CTest。使用 `-DBUILD_TESTING=OFF` 可去掉测试程序。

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

**从 v0.2 升级**：备份并验证专用库，停写后由 schema owner 在目标 socket 上只运行一次 `sql/migrate_v003.sql`。新安装只运行 `sql/init.sql`，不要再跑迁移。`init.sql` 不修改现有表。旧行保留 `procfs_wire=NULL`，不回填。先启动 v0.3 Manager 并核对旧行可读，再切换 Worker；旧 Worker 可继续上报，旧 Manager 会忽略新指标，所以不要先升 Worker。应用权限仍只需 `SELECT, INSERT`。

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
| Worker | `count` | 默认 0 表示持续运行；示例为 5，按逻辑帧计数，包含最终失败的帧，不计预热、无效窗口及额外尝试 |
| Worker | `max_attempts` | 默认 3，范围 1–5，包括首次调用；设为 1 关闭重试 |
| Worker | `backoff_ms` | 初始退避上限，默认 100，范围 1–1000，单位毫秒 |
| Worker | `retry_budget_ms` | 每帧全部调用和等待的总预算，范围 1 至 `interval_ms - 1`；省略时取 `min(interval_ms - 1, 2 × deadline_ms)`，示例显式指定 4000 |
| Manager | `listen` | 必填，回环监听地址；所有端点均拒绝端口 0 和预留的 50051 |
| Manager | `db_socket` | 专用本地 MySQL socket 绝对路径 |
| Manager | `db_user` | 专用应用账号，非 root |
| Manager | `db_password_file` | 私有单行密码文件的绝对路径，建议权限 0600 |

## 采样与存储语义

- **CPU**：`/proc/stat` 的 `cpu` 行独立计算整机值；逐核按实际 `cpuN` 编号匹配，允许编号不连续。读取 `user nice system idle iowait irq softirq steal`，先对相邻 `uint64_t` 计数器做差，再转浮点；不重复加 `guest`、`guest_nice`。热插拔后的新核必须预热。
- **口径**：`CPU% = 100 × (总增量 − Δidle − Δiowait) / 总增量`。`steal` 计入主机压力。计数回退、总增量为零或缺失快照时不伪造 0%；合法 0% 是有效样本。首帧或丢失快照后的首个成功快照只建立基线。
- **内存**：`MemTotal`、`MemAvailable` 的 kB 乘以 1024 得到字节。不能以 `MemFree` 替代可用量；可用量可以为零。核数由 `sysconf(_SC_NPROCESSORS_ONLN)` 获取。
- **负载**：`/proc/loadavg` 的 1、5、15 分钟负载原值，不除以核数，不是百分比。
- **磁盘**：`/proc/diskstats` 按 `(major, minor)` 和设备名匹配；内核计数扇区按 512 B 换算。返回读写 B/s 与完成操作次数/s。包括整盘和分区，不能直接求和为主机总吞吐。
- **网卡**：`/proc/net/dev` 按接口名匹配，分别输出 RX/TX B/s 与包/s，包括 `lo`；不把桥接、虚拟设备和物理接口简单相加。
- **软中断**：`/proc/softirqs` 按类型及 CPU 编号匹配；先对逐核整数计数做差，再求和除以经过秒数，得到每类型事件/s。不是 CPU 时间，也不是硬件中断。
- **缺失**：各类速率使用对应 procfs 读取结束的实际单调时钟间隔。新出现、消失、计数回退或读失败的项不填零；可恢复后重新预热。列表为空表示无有效项；`load` 缺省表示读不到，零负载仍会输出。`procfs` 缺省只用于旧样本。
- **时间**：使用单调时钟调度，错过周期不批量补发。`ts_ms` 是采样窗口结束时的 UTC Unix 毫秒，数据库列为 `ts`。`received_at` 由数据库 UTC 时钟写入。两者的差值包含时钟偏差，不能直接当成网络延迟。
- **字段存在性**：CPU 和可用内存采用 Protobuf 包装类型，缺失不等于零。非有限 CPU、越界值、缺字段、总内存或核数为零、可用量大于总量会被拒绝。
- **持久化**：每次 RPC 独占 MySQL 连接和语句，作用域结束后释放。首次写入采用单条 InnoDB 自动提交 INSERT，检查影响行数为一且主键非零。`(host_id, sample_id)` 是唯一键；`sample_id` 是发送前生成的 128 位随机数，用 32 个小写十六进制字符表示。
- **最新记录**：按主机过滤后使用 `ORDER BY ts DESC, id DESC LIMIT 1`，与 `(host_id, ts, id)` 索引对应。相同毫秒取较大主键，迟到的旧样本不会覆盖更新采样。自增主键可能有空洞，不可用最大主键代替总行数。

### v0.2.0：同一帧如何安全重试

**超时不等于回滚。** 例如数据库已提交第 4 帧，但 Worker 没收到成功应答。Worker 不重新采集、不重算时间、不换 `sample_id`，而是用原样本发起下一次 Push。Manager 仍先执行参数化 INSERT，由唯一索引裁决并发写入。只有遇到重复键，才在同一连接上用完整的 `(host_id, sample_id)` 查询已提交的记录。

- `ts`、CPU 数值、在线核数、总内存、可用内存和整个 `procfs` 指标一致时，返回原来的 `record_id`。CPU 用二进制 DOUBLE 精确比较；`procfs` 以排序后的 Protobuf 字节精确比较。其 BLOB 与基础字段由同一条 INSERT 写入，不会独立提交。同一 `sample_id` 在不同主机下相互独立。逐指标 SQL 检索不在本阶段范围内。
- 任一业务字段不同，拒绝冲突请求。两种情况都不执行 UPDATE，不改原始数据或 `received_at`，不需要 UPDATE 权限。遇到重复键却查不到对应行时也不返回假成功。
- v0.1.0 已有该唯一键；v0.2 引入重放支持。v0.3 升级顺序是迁移专用库、启用新版 Manager、再启用新版 Worker。不要向 v0.1 Manager 依赖重放；必要时用 `max_attempts=1` 过渡。

每帧结束时间取“开始发送时刻 + 总预算”和“下一个采样时间点”中较早的一个，使用单调时钟计时。每次调用都新建 `ClientContext`，期限不超过 `deadline_ms` 或剩余时间。退避上限从 `backoff_ms` 起逐次翻倍，最多 1000 ms；实际等待在上限的一半（向上取整）到上限之间随机取整。若退避后不足 1 ms，不再等待重发。库级自动重试关闭，等待连接也消耗本次期限。

例如示例配置中，第一次调用若耗尽 2000 ms，退避 50–100 ms 后，第二次最多还剩约 1900–1950 ms。**3 是次数上限，不保证一定调用 3 次**。预算限制的是发起新调用和设置的期限，不是强制中断服务端 SQL 或保证进程实时调度。收到停止信号可以中断退避，已发出的同步 RPC 按自身期限收尾。

每个逻辑帧仅输出一条 `push`。`attempt` 是帧序号，`rpc_attempts` 是本帧的调用次数，`rpc_codes` 按顺序保留底层状态码，`grpc_code` 是核对应答后的最终结果。例如 `attempt=1, rpc_attempts=2, rpc_codes=[4,0], grpc_code=0, ok=true` 表示首帧超时后恢复，按成功计一次。错误 ACK 可能出现 `rpc_codes=[0]` 但 `grpc_code=15`。如果开始发送前已错过周期，可能出现零次调用、空状态列表和最终超时。

### 失败语义

| 情况 | gRPC 状态 | Worker 行为 |
| --- | --- | --- |
| 首次写入或同键同内容 | `OK` | 核对非零主键及样本键后结束该帧 |
| 非法样本或非法主机名 | `INVALID_ARGUMENT` | 不重试，不写库 |
| 合法主机没有记录 | `NOT_FOUND` | 查询结果，与数据库故障区分 |
| 同键但内容不同 | `ALREADY_EXISTS` | 不重试，不改旧行 |
| 数据库不可用、死锁或锁等待超时 | `UNAVAILABLE` | 预算内重试 |
| 明确拒写，例如缺少 INSERT 权限 | `INTERNAL` | 不重试，不返回成功主键 |
| 无法确认提交 | `UNKNOWN` | 仅在 `error_details` 等于 `lite.v1.commit_unknown` 时重试，其他 `UNKNOWN` 不重试 |
| 调用超时 | `DEADLINE_EXCEEDED` | 可能已经提交，在预算内原样重试 |
| RPC 成功但 ACK 的主键为零或样本键不符 | `DATA_LOSS` | 本地判失败，不重试，不输出成功主键 |

其余错误不自动重试。总预算或次数耗尽后，不再尝试该帧，下一周期继续采集。CPU 基线不依赖 ACK。**保证的是唯一键对应的记录保留期间至多一行业务数据，不保证每帧必达。** 进程退出或网络长期中断可能丢帧；没有跨进程的持久化重发队列。排障时用原始主机和样本键查库，不用新键重造同一次采样。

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

双机验收时两台 Worker 使用不同 `host_id`，并配置 `count=6`、`interval_ms=3000`；远端使用 SSH 回环转发，Manager 所在主机直接走回环。不要求启动在完全相同的毫秒，但应检查同一数据库时钟下两组 `received_at` 首末区间实际相交、对应帧接收时间相近。逐主机核对 6 个样本键、6 条 ACK 和 6 条新增 SQL 行；对 `HEX(procfs_wire)` 按 `lite.v1.ProcfsMetrics` 解码比对，或用 `protoc --encode=lite.v1.ProcfsMetrics` 从日志中的指标重编码对账。从两端分别查询两个别名，确认各自最后一帧（含所有指标）。不要只比行数。

**仅在自己的空白测试库运行以下集成程序。** `ordering` 和 `replay_test` 会插入合成记录。首次运行使用全新的主机别名；仅 `repeat` 模式需要已有测试记录。其余故障场景先按下表准备对应环境。

```bash
./build/rpc_probe config/query.example test-invalid-01 invalid
./build/rpc_probe config/query.example test-order-01 ordering
./build/replay_test config/query.example test-race-01
./build/lite_query latest --host test-race-01 --config config/query.example --json
./build/replay_test config/query.example test-race-01 repeat
```

| 验收动作 | 预期 |
| --- | --- |
| `invalid` | 9 种非法帧及非法查询返回 `INVALID_ARGUMENT`，未知主机返回 `NOT_FOUND`，不新增行 |
| `ordering` | 合法零值回读、相同重放返回原主键、冲突被拒绝、同毫秒排序和迟到旧帧；共 3 行 |
| `replay_test` | 8 个并发相同请求共享一个主键；逐一修改 11 处（含各指标组与存在性）均被拒绝；相同键可由 `-other` 主机独立使用；`-race` 的两种内容各发 4 次，4 次成功、4 次冲突。三个主机合计 3 行 |
| `replay_test ... repeat` | 读回并重发指定测试主机的最新样本，返回原主键；用上面的 SQL 分别在重放前后核对 `received_at` 和整行内容不变 |
| Manager 使用只有 SELECT 的独立测试账号，执行 `rpc_probe config/query.example test-ro-01 denied` | 可以查询；写入返回 `INTERNAL`，无成功主键、无新增行；恢复正常账号后可写 |
| 指向不存在的测试 socket，执行 `rpc_probe config/query.example test-db-01 unavailable` | 查询和写入都返回 `UNAVAILABLE` |
| Worker 连续运行，单独暂停测试 Manager 一个完整周期后恢复 | 失败可见，不重启 Worker 即可继续发送新样本 |

### 可控复现：已提交但第一次 ACK 丢失

保持隔离的 Manager 和转发运行。在主机 A 的第一个终端启动一次性测试代理。它只在本机随机端口监听，限定一个测试主机名。第一次收到真实 Manager 的成功应答后，代理打印 `COMMITTED`，但不把应答交给 Worker；收到完全相同的第二次请求后再次转发，检查原主键并输出 `REPLAY`。生产程序没有故障注入开关。

```bash
./build/ack_loss_server config/query.example test-ack-01
```

在 A 的另一个终端执行下面的命令，输入刚才 `READY port=` 后的数字。代理只等 35 秒，超时后重新启动，并换用未测试过的主机名。配置中的 `endpoint` 指向代理，代理的 `QUERY.conf` 则指向真实 Manager 的转发端口，二者不能混用。

```bash
read -r -p '测试代理端口: ' PORT
[[ "$PORT" =~ ^[0-9]{1,5}$ ]] || exit 1
CONF=$(mktemp) || exit 1
printf 'endpoint=127.0.0.1:%s\nhost_id=test-ack-01\ninterval_ms=5000\ndeadline_ms=2000\ncount=1\nmax_attempts=3\nretry_budget_ms=4000\n' "$PORT" > "$CONF"
./build/lite_worker "$CONF"
./build/lite_query latest --host test-ack-01 --config config/query.example --json
```

通过条件：代理两次打印的 `record_id` 和 `sample_id` 相同，Worker 仅输出一帧，`rpc_codes` 为 `[4,0]`、`ok` 为 `true`，查询主键与之相同。用前面的 SQL 将 `@host` 改为 `test-ack-01`，确认仅一行。这里第一次超时来自 Worker 自己的真实期限，不是伪造一个失败码；若上游本身没能在第一次期限内确认写入，本次实验不能算通过。

## 排错与边界

- `READY` 之后仍然 `UNAVAILABLE`：先查 SSH 转发和回环端口，再查专用 socket、实例状态及应用账号。不要通过开放公网端口解决。
- `NOT_FOUND`：检查主机别名大小写、是否已经过了首个完整 CPU 时间窗，以及上报是否取得成功 ACK。
- `INTERNAL`：查看 Manager 端数字错误码，例如 MySQL `1142` 表示缺少所需表权限。不要将数据库明文错误、配置或口令回传给远程调用者。
- 使用未插桩的 Ubuntu gRPC 1.30.2 二进制库时，ASan 可能改变 gRPC 头文件中的互斥量布局。仅在确认此组合时为**整个检查构建**增加 `-DGRPC_ASAN_SUPPRESSED` 以对齐 ABI，业务代码仍启用 `-fsanitize=address,undefined`。不要把该宏加入普通 Release。
- 本项目提供主机级 procfs 指标及最新记录查询，不做容器配额监控。尚不包含历史分页、排名、持久化离线队列、eBPF、GPU 或 Web 展示。仓库不包含真实端点、运行配置、数据库转储或验收日志。
