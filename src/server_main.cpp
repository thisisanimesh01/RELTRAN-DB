#include "reltran/auth.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"
#include "reltran/version.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <termios.h>
#include <thread>
#include <unistd.h>

namespace {

std::atomic<bool> g_shutdown_requested{false};

void HandleSignal(int /*sig*/) { g_shutdown_requested.store(true, std::memory_order_release); }

void PrintHelp() {
  std::cout << "Usage: reltran_server [OPTIONS]\n"
            << "Options:\n"
            << "  -h, --help                         Show this help message\n"
            << "  -v, --version                      Show version information\n"
            << "  --host ADDR                        Bind address (default: 127.0.0.1)\n"
            << "  --port PORT                        Listen port (default: 7432, 0=ephemeral)\n"
            << "  --db PATH                          Database file path (default: reltran_server.db)\n"
            << "  --users PATH                       User credential store path (default: <db>.users)\n"
            << "  --init-admin USER                  Initialize admin user (reads RELTRAN_ADMIN_PASSWORD or prompts)\n"
            << "  --max-connections N                Maximum concurrent connections (default: 128)\n"
            << "  --idle-timeout-ms MS               Connection idle timeout in ms (default: 30000)\n"
            << "  --allow-unauthenticated-local-dev  Allow unauthenticated local dev connections (pre-P6-M4)\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  reltran::net::ServerConfig cfg;
  std::string db_path = "reltran_server.db";
  std::string users_path;
  std::string init_admin_user;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      PrintHelp();
      return 0;
    }
    if (arg == "-v" || arg == "--version") {
      std::cout << reltran::BannerString() << " Server\n";
      return 0;
    }
    if (arg == "--host" && i + 1 < argc) {
      cfg.bind_address = argv[++i];
      continue;
    }
    if (arg == "--port" && i + 1 < argc) {
      try {
        const unsigned long p = std::stoul(argv[++i]);
        if (p > 65535UL) {
          std::cerr << "Invalid port\n";
          return 1;
        }
        cfg.port = static_cast<std::uint16_t>(p);
      } catch (...) {
        std::cerr << "Invalid port\n";
        return 1;
      }
      continue;
    }
    if (arg == "--db" && i + 1 < argc) {
      db_path = argv[++i];
      continue;
    }
    if (arg == "--users" && i + 1 < argc) {
      users_path = argv[++i];
      continue;
    }
    if (arg == "--init-admin" && i + 1 < argc) {
      init_admin_user = argv[++i];
      continue;
    }
    if (arg == "--max-connections" && i + 1 < argc) {
      try {
        cfg.max_connections = std::stoull(argv[++i]);
      } catch (...) {
        std::cerr << "Invalid --max-connections\n";
        return 1;
      }
      continue;
    }
    if (arg == "--idle-timeout-ms" && i + 1 < argc) {
      try {
        cfg.idle_timeout = std::chrono::milliseconds(std::stoll(argv[++i]));
      } catch (...) {
        std::cerr << "Invalid --idle-timeout-ms\n";
        return 1;
      }
      continue;
    }
    if (arg == "--allow-unauthenticated-local-dev") {
      cfg.allow_unauthenticated_local_dev = true;
      continue;
    }
    std::cerr << "Unknown or incomplete argument: " << arg << '\n';
    PrintHelp();
    return 1;
  }

  if (const auto vs = cfg.Validate(); !vs.ok()) {
    std::cerr << "Invalid server configuration: " << vs.error().message() << '\n';
    return 1;
  }

  if (users_path.empty()) {
    users_path = db_path + ".users";
  }
  auto auth_mgr = std::make_shared<reltran::auth::AuthManager>(users_path);
  if (const auto ls = auth_mgr->Load(); !ls.ok()) {
    std::cerr << "Failed to load user store: " << ls.error().message() << '\n';
    return 1;
  }
  if (!init_admin_user.empty()) {
    std::string pass;
    if (const char* env_p = std::getenv("RELTRAN_ADMIN_PASSWORD"); env_p != nullptr) {
      pass = env_p;
    } else {
      std::cout << "Enter password for admin '" << init_admin_user << "': " << std::flush;
      termios oldt{};
      const bool is_tty = (::isatty(STDIN_FILENO) != 0);
      if (is_tty && ::tcgetattr(STDIN_FILENO, &oldt) == 0) {
        termios newt = oldt;
        newt.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        (void)::tcsetattr(STDIN_FILENO, TCSANOW, &newt);
      }
      std::getline(std::cin, pass);
      if (is_tty) {
        (void)::tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        std::cout << '\n';
      }
    }
    if (const auto is = auth_mgr->InitializeAdmin(init_admin_user, pass); !is.ok()) {
      std::cerr << "Admin initialization failed: " << is.error().message() << '\n';
      return 1;
    }
    std::cout << "Initialized admin user '" << init_admin_user << "' in " << users_path << '\n';
    return 0;
  }

  if (!cfg.allow_unauthenticated_local_dev && !auth_mgr->HasUsers()) {
    std::cerr << "No users configured in " << users_path
              << ". Run with --init-admin <user> first (or --allow-unauthenticated-local-dev for local dev).\n";
    return 1;
  }

  auto db_res = std::filesystem::exists(db_path)
                    ? reltran::sql::Database::Open(db_path)
                    : reltran::sql::Database::Create(db_path);
  if (!db_res.ok()) {
    std::cerr << "Failed to open database '" << db_path
              << "': " << db_res.error().message() << '\n';
    return 1;
  }

  std::shared_ptr<reltran::sql::Database> shared_db(std::move(db_res.value()));
  reltran::net::DatabaseServer server(shared_db, cfg, auth_mgr);
  if (const auto ss = server.Start(); !ss.ok()) {
    std::cerr << "Failed to start server: " << ss.error().message() << '\n';
    (void)shared_db->Close();
    return 1;
  }

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);

  std::cout << reltran::BannerString() << " listening on " << cfg.bind_address << ":"
            << server.BoundPort() << " (db=" << db_path << ")\n";

  while (!g_shutdown_requested.load(std::memory_order_acquire) && server.IsRunning()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  server.Stop();
  (void)shared_db->Close();
  return 0;
}
