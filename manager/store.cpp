#include "manager/store.hpp"
#include "common/sample.hpp"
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
    std::array columns{bind_number(&id, MYSQL_TYPE_LONGLONG, true), bind_number(&ts, MYSQL_TYPE_LONGLONG),
                       bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&cores, MYSQL_TYPE_LONG, true),
                       bind_number(&total, MYSQL_TYPE_LONGLONG, true), bind_number(&available, MYSQL_TYPE_LONGLONG, true)};
    const auto stmt = prepare(db,
        "SELECT id,ts,cpu_percent,logical_cpu_count,mem_total_bytes,mem_available_bytes "
        "FROM server_performance WHERE host_id=? AND sample_id=?");
    if (mysql_stmt_bind_param(stmt.get(), params.data()) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "lookup duplicate");
    const int result = mysql_stmt_fetch(stmt.get());
    if (result == MYSQL_NO_DATA) throw DbError::unknown_commit;
    if (result != 0) fail(stmt.get(), "fetch duplicate");
    if (!id) throw DbError::corrupt;
    // Binary DOUBLE round-trips exactly. A tolerance could accept a different sample.
    if (ts != s.ts_ms() || cpu != s.cpu_percent().value() || cores != s.logical_cpu_count() ||
        total != s.mem_total_bytes() || available != s.mem_available_bytes().value())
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
    std::array parameters{input_text(host), input_text(key), bind_number(&ts, MYSQL_TYPE_LONGLONG),
                          bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&cores, MYSQL_TYPE_LONG, true),
                          bind_number(&total, MYSQL_TYPE_LONGLONG, true),
                          bind_number(&available, MYSQL_TYPE_LONGLONG, true)};
    const auto stmt = prepare(db.get(),
        "INSERT INTO server_performance (host_id,sample_id,ts,received_at,cpu_percent,"
        "logical_cpu_count,mem_total_bytes,mem_available_bytes) VALUES (?,?,?,UTC_TIMESTAMP(3),?,?,?,?)");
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

v1::Record Store::latest(const std::string& host) const {
    ThreadScope thread;
    const auto db = connect(config_);
    auto filter = host;
    auto parameter = input_text(filter);
    std::uint64_t id{}, total{}, available{};
    std::int64_t ts{};
    std::uint32_t cores{};
    double cpu{};
    std::array<char, 33> key{};
    unsigned long key_size{};
    std::array columns{bind_number(&id, MYSQL_TYPE_LONGLONG, true),
                       bind_text(key.data(), key.size(), &key_size), bind_number(&ts, MYSQL_TYPE_LONGLONG),
                       bind_number(&cpu, MYSQL_TYPE_DOUBLE), bind_number(&cores, MYSQL_TYPE_LONG, true),
                       bind_number(&total, MYSQL_TYPE_LONGLONG, true), bind_number(&available, MYSQL_TYPE_LONGLONG, true)};
    const auto stmt = prepare(db.get(),
        "SELECT id,sample_id,ts,cpu_percent,logical_cpu_count,mem_total_bytes,mem_available_bytes "
        "FROM server_performance WHERE host_id=? ORDER BY ts DESC,id DESC LIMIT 1");
    if (mysql_stmt_bind_param(stmt.get(), &parameter) || mysql_stmt_execute(stmt.get()) ||
        mysql_stmt_bind_result(stmt.get(), columns.data())) fail(stmt.get(), "select");
    const int result = mysql_stmt_fetch(stmt.get());
    if (result == MYSQL_NO_DATA) throw DbError::not_found;
    if (result != 0) fail(stmt.get(), "fetch");
    if (id == 0 || key_size != 32) throw DbError::corrupt;
    v1::Record row;
    row.set_record_id(id);
    auto& sample = *row.mutable_sample();
    sample.set_host_id(host);
    sample.set_sample_id(key.data(), key_size);
    sample.set_ts_ms(ts);
    sample.mutable_cpu_percent()->set_value(cpu);
    sample.set_logical_cpu_count(cores);
    sample.set_mem_total_bytes(total);
    sample.mutable_mem_available_bytes()->set_value(available);
    if (!valid_sample(sample)) throw DbError::corrupt;
    return row;
}
} // namespace lite
