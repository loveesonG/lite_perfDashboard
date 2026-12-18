#include "common/config.hpp"
#include "common/number.hpp"
#include "common/sample.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <utility>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace lite {
namespace {
using Settings = std::map<std::string, std::string>;
Settings read_settings(std::istream& in) {
    Settings result;
    std::string line;
    while (std::getline(in, line)) {
        if (line.ends_with('\r')) line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const auto sep = line.find('=');
        if (sep == std::string::npos || !sep || sep + 1 == line.size() ||
            line.find('\0') != std::string::npos || line.size() > 4096 ||
            !result.emplace(line.substr(0, sep), line.substr(sep + 1)).second)
            throw std::invalid_argument("invalid or duplicate config entry");
    }
    if (!in.eof() || in.bad()) throw std::runtime_error("cannot read configuration");
    return result;
}
std::string take(Settings& cfg, const char* name) {
    auto item = cfg.extract(name);
    if (!item) throw std::invalid_argument(std::string("missing ") + name);
    return std::move(item.mapped());
}
void finish(const Settings& cfg) {
    if (!cfg.empty()) throw std::invalid_argument("unknown config entry");
}
std::uint32_t number(Settings& cfg, const char* name, std::uint32_t fallback,
                     std::uint32_t low, std::uint32_t high) {
    if (!cfg.contains(name)) return fallback;
    const auto value = decimal<std::uint32_t>(take(cfg, name));
    if (!value || *value < low || *value > high)
        throw std::invalid_argument(std::string("invalid ") + name);
    return *value;
}
std::string loopback(std::string endpoint) {
    // Plain gRPC stays on loopback. Use an authenticated SSH tunnel between hosts.
    constexpr std::string_view prefix = "127.0.0.1:";
    if (!endpoint.starts_with(prefix)) throw std::invalid_argument("loopback endpoint required");
    const auto port = decimal<std::uint16_t>(std::string_view(endpoint).substr(prefix.size()));
    if (!port || !*port || *port == 50051) throw std::invalid_argument("invalid or reserved port");
    return std::string(prefix) + std::to_string(*port);
}
ClientConfig client_settings(Settings& cfg) {
    return {loopback(take(cfg, "endpoint")),
            std::chrono::milliseconds(number(cfg, "deadline_ms", 2000, 1, 60000))};
}
std::string read_password(const std::string& path) {
    struct File {
        int fd;
        ~File() { if (fd >= 0) ::close(fd); }
    };
    const File file{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    struct stat meta{};
    if (file.fd < 0 || ::fstat(file.fd, &meta) != 0 || !S_ISREG(meta.st_mode) ||
        meta.st_uid != ::geteuid() || (meta.st_mode & 0077) != 0 ||
        meta.st_size <= 0 || meta.st_size > 1024)
        throw std::runtime_error("need a private password file owned by this user (mode 0600)");
    std::string secret(static_cast<std::size_t>(meta.st_size), '\0');
    std::size_t done = 0;
    while (done < secret.size()) {
        const auto n = ::read(file.fd, secret.data() + done, secret.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("cannot read password file");
        done += static_cast<std::size_t>(n);
    }
    if (secret.ends_with('\n')) secret.pop_back();
    if (secret.ends_with('\r')) secret.pop_back();
    if (secret.empty() || secret.find_first_of("\r\n\0", 0, 3) != std::string::npos)
        throw std::runtime_error("invalid password file");
    return secret;
}
} // namespace

WorkerConfig parse_worker_config(std::istream& in) {
    auto cfg = read_settings(in);
    WorkerConfig w;
    w.client = client_settings(cfg);
    w.host = take(cfg, "host_id");
    w.ebpf = number(cfg, "ebpf", 0, 0, 1) != 0;
    w.gpu = number(cfg, "gpu", 0, 0, 1) != 0;
    w.interval = std::chrono::milliseconds(number(cfg, "interval_ms", 5000, 100, 86400000));
    w.count = number(cfg, "count", 0, 0, 1000000000);
    if (!valid_host(w.host) || w.client.deadline >= w.interval)
        throw std::invalid_argument("invalid host_id or deadline_ms >= interval_ms");
    w.max_attempts = number(cfg, "max_attempts", 3, 1, 5);
    w.backoff = std::chrono::milliseconds(number(cfg, "backoff_ms", 100, 1, 1000));
    const auto cap = static_cast<std::uint32_t>(w.interval.count() - 1);
    const auto fallback = std::min(cap, static_cast<std::uint32_t>(2 * w.client.deadline.count()));
    w.retry_budget = std::chrono::milliseconds(number(cfg, "retry_budget_ms", fallback, 1, cap));
    finish(cfg);
    return w;
}
WorkerConfig worker_config(const std::string& file) {
    std::ifstream in(file);
    return parse_worker_config(in);
}
ClientConfig client_config(const std::string& file) {
    std::ifstream in(file);
    auto cfg = read_settings(in);
    auto c = client_settings(cfg);
    finish(cfg);
    return c;
}
ManagerConfig manager_config(const std::string& file) {
    std::ifstream in(file);
    auto cfg = read_settings(in);
    ManagerConfig m;
    m.listen = loopback(take(cfg, "listen"));
    m.socket = take(cfg, "db_socket");
    m.user = take(cfg, "db_user");
    const auto path = take(cfg, "db_password_file");
    m.offline_after_ms = number(cfg, "offline_after_ms", 15000, 100, 86400000);
    m.db_pool_size = number(cfg, "db_pool_size", 16, 0, 128);
    m.db_pool_wait_ms = number(cfg, "db_pool_wait_ms", 250, 1, 5000);
    m.db_stmt_cache = number(cfg, "db_stmt_cache", 0, 0, 1) != 0;
    finish(cfg);
    if (m.socket.front() != '/' || m.socket.size() >= sizeof(sockaddr_un::sun_path) ||
        !valid_host(m.user) || m.user == "root" || path.front() != '/')
        throw std::invalid_argument("invalid database settings");
    m.password = read_password(path);
    return m;
}
} // namespace lite
