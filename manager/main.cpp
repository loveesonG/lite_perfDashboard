#include "manager/services.hpp"
#include "common/metric_limits.hpp"
#include <grpcpp/grpcpp.h>
#include <chrono>
#include <csignal>
#include <iostream>
#include <pthread.h>
#include <stdexcept>
#include <utility>

int main(int argc, char** argv) try {
    if (argc != 2) throw std::invalid_argument("usage: lite_manager MANAGER.conf");
    auto config = lite::manager_config(argv[1]);
    const auto endpoint = config.listen;
    sigset_t stops;
    ::sigemptyset(&stops);
    ::sigaddset(&stops, SIGTERM);
    ::sigaddset(&stops, SIGINT);
#ifdef LITE_POOL_METRICS
    ::sigaddset(&stops, SIGUSR1);
#endif
    if (::pthread_sigmask(SIG_BLOCK, &stops, nullptr) != 0)
        throw std::runtime_error("cannot block shutdown signals");

    // Reverse destruction order keeps MySQL and both service objects alive until shutdown.
    lite::MysqlRuntime mysql;
    const lite::Store store(std::move(config));
    lite::PushService push(store);
    lite::QueryService query(store);
    grpc::ServerBuilder builder;
    builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
    // Leave room for the bounded host ID, sample key and scalar fields.
    builder.SetMaxReceiveMessageSize(static_cast<int>(lite::max_procfs_bytes) + 512);
    int port = 0;
    builder.AddListeningPort(endpoint, grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&push);
    builder.RegisterService(&query);
    auto server = builder.BuildAndStart();
    if (!server || !port) throw std::runtime_error("cannot start Manager");
    std::cout << "READY port=" << port << std::endl;
    int signo{};
    int result{};
    for (;;) {
        result = ::sigwait(&stops, &signo);
#ifdef LITE_POOL_METRICS
        if (!result && signo == SIGUSR1) {
            store.print_pool_stats();
            continue;
        }
#endif
        break;
    }
    server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(5));
    server->Wait();
    if (result != 0) throw std::runtime_error("signal wait failed");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}
