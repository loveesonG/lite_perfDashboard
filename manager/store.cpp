#include "manager/store.hpp"
#include "common/sample.hpp"
#include "common/metric_limits.hpp"
#include "common/query.hpp"
#include <algorithm>
#include <type_traits>
#include <utility>
#include <vector>
#include <mysql.h>
#include <errmsg.h>
#include <mysqld_error.h>
#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace lite {
MysqlRuntime::MysqlRuntime() {
    if (mysql_library_init(0, nullptr, nullptr) != 0)
        throw std::runtime_error("MySQL library initialization failed");
}
MysqlRuntime::~MysqlRuntime() { mysql_library_end(); }

namespace {
class ThreadScope {
public:
    ThreadScope() { if (mysql_thread_init()) throw DbError::unavailable; }
    ~ThreadScope() { mysql_thread_end(); }
    ThreadScope(const ThreadScope&) = delete;
    ThreadScope& operator=(const ThreadScope&) = delete;
    ThreadScope(ThreadScope&&) = delete;
    ThreadScope& operator=(ThreadScope&&) = delete;
};
using Connection = std::unique_ptr<MYSQL, decltype(&mysql_close)>;
using Statement = std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)>;

Connection connect(const ManagerConfig& cfg) {
    Connection db(mysql_init(nullptr), mysql_close);
    constexpr unsigned int seconds = 2;
    constexpr unsigned int protocol = MYSQL_PROTOCOL_SOCKET;
    if (!db || mysql_options(db.get(), MYSQL_OPT_PROTOCOL, &protocol) ||
        mysql_options(db.get(), MYSQL_OPT_CONNECT_TIMEOUT, &seconds) ||
        mysql_options(db.get(), MYSQL_OPT_READ_TIMEOUT, &seconds) ||
        mysql_options(db.get(), MYSQL_OPT_WRITE_TIMEOUT, &seconds) ||
        !mysql_real_connect(db.get(), "localhost", cfg.user.c_str(), cfg.password.c_str(),
                            "lite_perf_dashboard", 0, cfg.socket.c_str(), 0) ||
        mysql_autocommit(db.get(), true)) {
        if (db) std::fprintf(stderr, "MySQL connection error=%u\n", mysql_errno(db.get()));
        throw DbError::unavailable;
    }
    return db;
}

[[noreturn]] void fail(MYSQL_STMT* stmt, const char* step, bool sent_insert = false) {
    const auto code = mysql_stmt_errno(stmt);
    std::fprintf(stderr, "MySQL %s error=%u\n", step, code);
    if (code == ER_LOCK_DEADLOCK || code == ER_LOCK_WAIT_TIMEOUT) throw DbError::unavailable;
    // A lost reply to an autocommitting INSERT cannot prove a rollback.
    if (sent_insert && (!code || (code >= CR_MIN_ERROR && code <= CR_MAX_ERROR)))
        throw DbError::unknown_commit;
    if (code == CR_SERVER_LOST || code == CR_SERVER_GONE_ERROR || code == CR_SERVER_LOST_EXTENDED)
        throw DbError::unavailable;
    throw DbError::rejected;
}
Statement prepare(MYSQL* db, std::string_view sql) {
    Statement stmt(mysql_stmt_init(db), mysql_stmt_close);
    if (!stmt) throw DbError::unavailable;
    if (mysql_stmt_prepare(stmt.get(), sql.data(), static_cast<unsigned long>(sql.size())))
        fail(stmt.get(), "prepare");
    return stmt;
}
MYSQL_BIND bind_number(void* data, enum_field_types type, bool is_unsigned = false) {
    MYSQL_BIND value{};
    value.buffer_type = type;
    value.buffer = data;
    value.is_unsigned = is_unsigned;
    return value;
}
MYSQL_BIND bind_text(char* buffer, unsigned long size, unsigned long* length = nullptr) {
    MYSQL_BIND value{};
    value.buffer_type = MYSQL_TYPE_STRING;
    value.buffer = buffer;
    value.buffer_length = size;
    value.length = length;
    return value;
}
MYSQL_BIND input_text(std::string& text) {
    return bind_text(text.data(), static_cast<unsigned long>(text.size()));
}

using MysqlBool = std::remove_pointer_t<decltype(MYSQL_BIND{}.is_null)>;

// Avoid allocating a maximum-sized buffer per request. Read the exact length
// with the binary protocol, then fetch the BLOB by column on the current row.
struct BlobColumn {
    unsigned long length{};
    MysqlBool is_null{};
    MysqlBool truncated{};
    MYSQL_BIND bind() {
        MYSQL_BIND b{};
        b.buffer_type = MYSQL_TYPE_BLOB;
        b.length = &length;
        b.is_null = &is_null;
        b.error = &truncated;
        return b;
    }
    std::string read(MYSQL_STMT* stmt, unsigned int column) const {
        if (length > max_procfs_bytes) throw DbError::corrupt;
        std::string data(length, '\0');
        if (length) {
            MYSQL_BIND b{};
            b.buffer_type = MYSQL_TYPE_BLOB;
            b.buffer = data.data();
            b.buffer_length = length;
            if (mysql_stmt_fetch_column(stmt, &b, column, 0)) fail(stmt, "fetch procfs blob");
        }
        return data;
    }
};

void check_fetched(MYSQL_STMT* stmt, int result, const BlobColumn& blob) {
    if (result == MYSQL_DATA_TRUNCATED) {
        if (!blob.truncated) throw DbError::corrupt;
    } else if (result != 0) fail(stmt, "fetch");
}

// A duplicate INSERT waited for the competing transaction to commit. With
// autocommit enabled, this SELECT reads a new snapshot on the same connection.
// Do not UPDATE on replay: neither received_at nor the stored sample may change.
std::uint64_t resolve_duplicate(MYSQL* db, const v1::MonitorInfo& s) {
    auto host = s.host_id();
    auto key = s.sample_id();
    std::array params{input_text(host), input_text(key)};
    std::uint64_t id{}, total{}, available{};
    std::int64_t ts{};
    double cpu{};
    std::uint32_t cores{};
    BlobColumn blob;
    std::array columns{bind_number(&id, MYSQL_TYPE_LONGLONG, true), bind_number(&ts, MYSQL_TYPE_LONGLONG),
                       bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&cores, MYSQL_TYPE_LONG, true),
                       bind_number(&total, MYSQL_TYPE_LONGLONG, true), bind_number(&available, MYSQL_TYPE_LONGLONG, true),
                       blob.bind()};
    const auto stmt = prepare(db,
        "SELECT id,ts,cpu_percent,logical_cpu_count,mem_total_bytes,mem_available_bytes,procfs_wire "
        "FROM server_performance WHERE host_id=? AND sample_id=?");
    if (mysql_stmt_bind_param(stmt.get(), params.data()) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "lookup duplicate");
    const int result = mysql_stmt_fetch(stmt.get());
    if (result == MYSQL_NO_DATA) throw DbError::unknown_commit;
    check_fetched(stmt.get(), result, blob);
    if (!id) throw DbError::corrupt;
    // No maps or unknown fields in procfs. Validated order gives canonical bytes.
    if (ts != s.ts_ms() || cpu != s.cpu_percent().value() || cores != s.logical_cpu_count() ||
        total != s.mem_total_bytes() || available != s.mem_available_bytes().value() ||
        (blob.is_null != 0) == s.has_procfs() ||
        (s.has_procfs() && blob.read(stmt.get(), 6) != s.procfs().SerializeAsString()))
        throw DbError::conflict;
    return id;
}
} // namespace

std::uint64_t Store::insert(const v1::MonitorInfo& s) const {
    ThreadScope thread;
    const auto db = connect(config_);
    auto host = s.host_id();
    auto key = s.sample_id();
    auto ts = s.ts_ms();
    auto cpu = s.cpu_percent().value();
    auto cores = s.logical_cpu_count();
    auto total = s.mem_total_bytes();
    auto available = s.mem_available_bytes().value();
    auto bytes = s.has_procfs() ? s.procfs().SerializeAsString() : std::string{};
    auto size = static_cast<unsigned long>(bytes.size());
    MysqlBool is_null = !s.has_procfs();
    MYSQL_BIND blob{};
    blob.buffer_type = MYSQL_TYPE_BLOB;
    blob.buffer = bytes.data();
    blob.buffer_length = size;
    blob.length = &size;
    blob.is_null = &is_null;
    std::array parameters{input_text(host), input_text(key), bind_number(&ts, MYSQL_TYPE_LONGLONG),
                          bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&cores, MYSQL_TYPE_LONG, true),
                          bind_number(&total, MYSQL_TYPE_LONGLONG, true),
                          bind_number(&available, MYSQL_TYPE_LONGLONG, true), blob};
    const auto stmt = prepare(db.get(),
        "INSERT INTO server_performance (host_id,sample_id,ts,received_at,cpu_percent,"
        "logical_cpu_count,mem_total_bytes,mem_available_bytes,procfs_wire) VALUES (?,?,?,UTC_TIMESTAMP(3),?,?,?,?,?)");
    if (mysql_stmt_bind_param(stmt.get(), parameters.data())) fail(stmt.get(), "bind insert");
    if (mysql_stmt_execute(stmt.get())) {
        // Let the unique index arbitrate concurrent writers, not a preflight SELECT.
        if (mysql_stmt_errno(stmt.get()) == ER_DUP_ENTRY) return resolve_duplicate(db.get(), s);
        fail(stmt.get(), "execute insert", true);
    }
    const auto id = mysql_stmt_insert_id(stmt.get());
    if (mysql_stmt_affected_rows(stmt.get()) != 1 || !id) throw DbError::unknown_commit;
    return id;
}

namespace {
struct RecordColumns {
    std::uint64_t id{}, total{}, available{};
    std::int64_t ts{};
    std::uint32_t cores{};
    double cpu{};
    std::array<char, 33> key{};
    unsigned long key_size{};
    BlobColumn blob;
    std::array<MYSQL_BIND, 8> bind() {
        return {bind_number(&id, MYSQL_TYPE_LONGLONG, true),
                bind_text(key.data(), key.size(), &key_size), bind_number(&ts, MYSQL_TYPE_LONGLONG),
                bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&cores, MYSQL_TYPE_LONG, true),
                bind_number(&total, MYSQL_TYPE_LONGLONG, true), bind_number(&available, MYSQL_TYPE_LONGLONG, true),
                blob.bind()};
    }
    v1::Record read(MYSQL_STMT* stmt, int result, const std::string& host) const {
        check_fetched(stmt, result, blob);
        if (id == 0 || key_size != 32) throw DbError::corrupt;
        v1::Record row;
        row.set_record_id(id);
        auto& s = *row.mutable_sample();
        s.set_host_id(host);
        s.set_sample_id(key.data(), key_size);
        s.set_ts_ms(ts);
        s.mutable_cpu_percent()->set_value(cpu);
        s.set_logical_cpu_count(cores);
        s.set_mem_total_bytes(total);
        s.mutable_mem_available_bytes()->set_value(available);
        if (!blob.is_null && !s.mutable_procfs()->ParseFromString(blob.read(stmt, 7))) throw DbError::corrupt;
        if (!valid_sample(s)) throw DbError::corrupt;
        return row;
    }
};

std::uint64_t max_id(MYSQL* db) {
    const auto stmt = prepare(db, "SELECT COALESCE(MAX(id),0) FROM server_performance");
    std::uint64_t upper{};
    auto col = bind_number(&upper, MYSQL_TYPE_LONGLONG, true);
    if (mysql_stmt_execute(stmt.get()) || mysql_stmt_bind_result(stmt.get(), &col) || mysql_stmt_fetch(stmt.get()))
        fail(stmt.get(), "history bound");
    return upper;
}

std::int64_t db_now(MYSQL* db) {
    const auto stmt = prepare(db, "SELECT TIMESTAMPDIFF(MICROSECOND,'1970-01-01 00:00:00',UTC_TIMESTAMP(3)) DIV 1000");
    std::int64_t now{};
    auto col = bind_number(&now, MYSQL_TYPE_LONGLONG);
    if (mysql_stmt_execute(stmt.get()) || mysql_stmt_bind_result(stmt.get(), &col) || mysql_stmt_fetch(stmt.get()))
        fail(stmt.get(), "database clock");
    if (now <= 0) throw DbError::corrupt;
    return now;
}

struct HealthColumns {
    std::uint64_t id{}, total{}, available{};
    std::int64_t ts{}, received{};
    double cpu{};
    std::array<char, 65> host{};
    unsigned long host_size{};
    std::array<MYSQL_BIND, 7> bind() {
        return {bind_text(host.data(), host.size(), &host_size), bind_number(&id, MYSQL_TYPE_LONGLONG, true),
                bind_number(&ts, MYSQL_TYPE_LONGLONG), bind_number(&received, MYSQL_TYPE_LONGLONG),
                bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&total, MYSQL_TYPE_LONGLONG, true),
                bind_number(&available, MYSQL_TYPE_LONGLONG, true)};
    }
    v1::HostHealth read(std::int64_t now, std::uint32_t threshold) const {
        if (host_size > 64 || !valid_host(std::string_view(host.data(),host_size)) || !id || ts <= 0 ||
            received <= 0 || !total || available > total || !(cpu >= 0 && cpu <= 100)) throw DbError::corrupt;
        v1::HostHealth h;
        h.set_host_id(host.data(), host_size);
        h.set_record_id(id);
        h.set_sample_ts_ms(ts);
        h.set_last_received_ms(received);
        h.set_cpu_percent(cpu);
        h.set_memory_used_percent(100.0 * (static_cast<double>(total - available) / static_cast<double>(total)));
        h.set_online(is_online(now, received, threshold));
        if (h.online()) h.mutable_score()->set_value(health_score(cpu,h.memory_used_percent()));
        return h;
    }
};

constexpr auto health_fields = "p.host_id,p.id,p.ts,TIMESTAMPDIFF(MICROSECOND,'1970-01-01 00:00:00',p.received_at) DIV 1000,"
                               "p.cpu_percent,p.mem_total_bytes,p.mem_available_bytes ";
} // namespace

v1::Record Store::latest(const std::string& host) const {
    ThreadScope thread;
    const auto db = connect(config_);
    auto filter = host;
    auto parameter = input_text(filter);
    RecordColumns row;
    auto columns = row.bind();
    const auto stmt = prepare(db.get(),
        "SELECT id,sample_id,ts,cpu_percent,logical_cpu_count,mem_total_bytes,mem_available_bytes,procfs_wire "
        "FROM server_performance WHERE host_id=? ORDER BY ts DESC,id DESC LIMIT 1");
    if (mysql_stmt_bind_param(stmt.get(), &parameter) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "select");
    const int result = mysql_stmt_fetch(stmt.get());
    if (result == MYSQL_NO_DATA) throw DbError::not_found;
    return row.read(stmt.get(), result, host);
}

v1::HistoryReply Store::history(const v1::HistoryRequest& request) const {
    ThreadScope thread;
    const auto db = connect(config_);
    auto id_limit = request.has_cursor() ? request.cursor().upper_id() : max_id(db.get());
    auto host = request.host_id();
    auto from = request.from_ms();
    auto to = request.to_ms();
    auto before = request.cursor().ts_ms();
    auto before_id = request.cursor().record_id();
    const auto limit = request.limit() ? request.limit() : history_default;
    auto fetch = limit + 1;
    std::string sql = "SELECT id,sample_id,ts,cpu_percent,logical_cpu_count,mem_total_bytes,mem_available_bytes,procfs_wire "
                      "FROM server_performance WHERE host_id=? AND ts>=? AND id<=?";
    std::array<MYSQL_BIND, 8> params{};
    std::size_t n = 0;
    params[n++] = input_text(host);
    params[n++] = bind_number(&from, MYSQL_TYPE_LONGLONG);
    params[n++] = bind_number(&id_limit, MYSQL_TYPE_LONGLONG, true);
    if (to) {
        sql += " AND ts<?";
        params[n++] = bind_number(&to, MYSQL_TYPE_LONGLONG);
    }
    if (request.has_cursor()) {
        sql += " AND (ts<? OR (ts=? AND id<?))";
        params[n++] = bind_number(&before, MYSQL_TYPE_LONGLONG);
        params[n++] = bind_number(&before, MYSQL_TYPE_LONGLONG);
        params[n++] = bind_number(&before_id, MYSQL_TYPE_LONGLONG, true);
    }
    sql += " ORDER BY ts DESC,id DESC LIMIT ?";
    params[n] = bind_number(&fetch, MYSQL_TYPE_LONG, true);
    RecordColumns row;
    auto columns = row.bind();
    const auto stmt = prepare(db.get(), sql);
    if (mysql_stmt_bind_param(stmt.get(), params.data()) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "history");
    v1::HistoryReply reply;
    for (std::size_t i = 0, bytes = 0;; ++i) {
        const auto result = mysql_stmt_fetch(stmt.get());
        if (result == MYSQL_NO_DATA) break;
        check_fetched(stmt.get(), result, row.blob);
        // Multiple large procfs rows must not exceed the default 4 MiB gRPC receive limit.
        const auto estimate = static_cast<std::size_t>(row.blob.length) + 512;
        if (i == limit || (i && bytes + estimate > 3 * 1024 * 1024)) {
            const auto& last = reply.records(reply.records_size()-1);
            auto& c = *reply.mutable_next_cursor();
            c.set_ts_ms(last.sample().ts_ms());
            c.set_record_id(last.record_id());
            c.set_upper_id(id_limit);
            break;
        }
        *reply.add_records() = row.read(stmt.get(), result, host);
        bytes += estimate;
    }
    return reply;
}

v1::HealthReply Store::health(const std::string& host) const {
    ThreadScope thread;
    const auto db = connect(config_);
    auto filter = host;
    auto param = input_text(filter);
    HealthColumns row;
    auto columns = row.bind();
    const auto stmt = prepare(db.get(), std::string("SELECT ") + health_fields +
        "FROM server_performance p WHERE p.host_id=? ORDER BY p.received_at DESC,p.id DESC LIMIT 1");
    if (mysql_stmt_bind_param(stmt.get(), &param) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "health");
    const auto result = mysql_stmt_fetch(stmt.get());
    if (result == MYSQL_NO_DATA) throw DbError::not_found;
    if (result) fail(stmt.get(), "health fetch");
    v1::HealthReply reply;
    // The statement has consumed its only result; release it before reading the clock.
    mysql_stmt_free_result(stmt.get());
    reply.set_as_of_ms(db_now(db.get()));
    reply.set_offline_after_ms(config_.offline_after_ms);
    *reply.mutable_host() = row.read(reply.as_of_ms(), reply.offline_after_ms());
    return reply;
}

v1::RankingReply Store::ranking(std::uint32_t limit) const {
    ThreadScope thread;
    const auto db = connect(config_);
    v1::RankingReply reply;
    reply.set_as_of_ms(db_now(db.get()));
    reply.set_offline_after_ms(config_.offline_after_ms);
    HealthColumns row;
    auto columns = row.bind();
    const auto stmt = prepare(db.get(), std::string("SELECT ") + health_fields +
        "FROM (SELECT DISTINCT host_id FROM server_performance) h "
        "JOIN server_performance p ON p.id=(SELECT t.id FROM server_performance t "
        "WHERE t.host_id=h.host_id ORDER BY t.received_at DESC,t.id DESC LIMIT 1)");
    if (mysql_stmt_execute(stmt.get()) || mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "ranking");
    std::vector<v1::HostHealth> top;
    top.reserve(limit);
    for (;;) {
        const auto result = mysql_stmt_fetch(stmt.get());
        if (result == MYSQL_NO_DATA) break;
        if (result) fail(stmt.get(), "ranking fetch");
        auto item = row.read(reply.as_of_ms(), reply.offline_after_ms());
        if (!item.online()) {
            reply.set_offline_count(reply.offline_count()+1);
            continue;
        }
        reply.set_online_count(reply.online_count()+1);
        const auto pos = std::lower_bound(top.begin(), top.end(), item, ranks_before);
        if (static_cast<std::size_t>(pos - top.begin()) < limit) {
            if (top.size() == limit) {
                std::move_backward(pos, top.end()-1, top.end());
                *pos = std::move(item);
            } else top.insert(pos, std::move(item));
        }
    }
    for (auto& item : top) *reply.add_hosts() = std::move(item);
    return reply;
}
} // namespace lite
