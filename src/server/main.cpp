#include "server/config.h"
#include "server/http_api.h"
#include "server/service.h"

#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <termios.h>
#include <unistd.h>

namespace {

void usage(const char *program) {
    std::cout << "Usage: " << program << " --config PATH\n"
              << "       " << program << " --config PATH --bootstrap-admin EMAIL\n"
              << "       " << program << " --help\n";
}

std::string read_password() {
    if (!::isatty(STDIN_FILENO))
        throw std::runtime_error("Admin bootstrap requires an interactive terminal");
    termios original{};
    if (::tcgetattr(STDIN_FILENO, &original) != 0)
        throw std::runtime_error("Could not read terminal settings");
    auto hidden = original;
    hidden.c_lflag &= static_cast<tcflag_t>(~ECHO);
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &hidden) != 0)
        throw std::runtime_error("Could not hide terminal input");
    struct Restore {
        termios settings;
        ~Restore() { (void)::tcsetattr(STDIN_FILENO, TCSANOW, &settings); }
    } restore{original};
    std::cerr << "Admin password (12 to 128 bytes): " << std::flush;
    std::string password;
    if (!std::getline(std::cin, password))
        throw std::runtime_error("Could not read admin password");
    std::cerr << '\n';
    return password;
}

} // namespace

int main(int argc, char **argv) {
    try {
        std::filesystem::path config_path;
        std::string admin_email;
        for (int index = 1; index < argc; ++index) {
            const std::string_view argument(argv[index]);
            if (argument == "--help") {
                usage(argv[0]);
                return 0;
            }
            if (argument == "--config" && index + 1 < argc) {
                config_path = argv[++index];
                continue;
            }
            if (argument == "--bootstrap-admin" && index + 1 < argc) {
                admin_email = argv[++index];
                continue;
            }
            usage(argv[0]);
            return 2;
        }
        if (config_path.empty()) {
            usage(argv[0]);
            return 2;
        }

        const sigset_t signals = [] {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGINT);
            sigaddset(&set, SIGTERM);
            return set;
        }();
        if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0)
            throw std::runtime_error("Could not configure shutdown signals");

        // SQLite files, WAL sidecars, local files, and the lock contain private data.
        (void)::umask(0077);

        const auto config = dockbase::server::load_server_config(config_path);
        auto service = dockbase::server::RecordService::open(
            config.database_path, config.file_storage_path, config.max_file_bytes);
        if (!admin_email.empty()) {
            auto result = service->bootstrap_admin(admin_email, read_password());
            if (const auto *failure = std::get_if<dockbase::server::ApiError>(&result))
                throw std::runtime_error(failure->message);
            std::cout << "Dockbase admin created\n";
            return 0;
        }
        dockbase::server::HttpApi api(*service, config);
        if (!api.bind())
            throw std::runtime_error("Could not bind HTTP server to configured address and port");

        std::exception_ptr listener_error;
        std::thread listener([&] {
            try {
                if (!api.listen_after_bind()) {
                    listener_error = std::make_exception_ptr(
                        std::runtime_error("HTTP listener stopped unexpectedly"));
                    (void)::kill(::getpid(), SIGTERM);
                }
            } catch (...) {
                listener_error = std::current_exception();
                (void)::kill(::getpid(), SIGTERM);
            }
        });

        std::cout << "Dockbase server listening at "
                  << (config.tls_certificate.empty() ? "http://" : "https://")
                  << config.bind_address << ':' << config.port
                  << "\nDatabase: " << service->database_path().string() << '\n'
                  << std::flush;

        int received_signal = 0;
        const int wait_error = sigwait(&signals, &received_signal);
        api.stop();
        listener.join();
        if (wait_error != 0)
            throw std::runtime_error("Could not wait for shutdown signal");
        if (listener_error)
            std::rethrow_exception(listener_error);
        std::cout << "Dockbase server stopped\n";
        return 0;
    } catch (const std::exception &failure) {
        std::cerr << "dockbase-server: " << failure.what() << '\n';
        return 1;
    }
}
