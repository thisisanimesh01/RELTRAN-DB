#include "reltran/database.hpp"
#include "reltran/tcp_server.hpp"
#include "reltran/version.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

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
            << "  --max-connections N                Maximum concurrent connections (default: 128)\n"
            << "  --idle-timeout-ms MS               Connection idle timeout in ms (default: 30000)\n"
            << "  --allow-unauthenticated-local-dev  Allow unauthenticated local dev connections (pre-P6-M4)\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  reltran::net::ServerConfig cfg;
  std::string db_path = "reltran_server.db";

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

  auto db_res = std::filesystem::exists(db_path)
                    ? reltran::sql::Database::Open(db_path)
                    : reltran::sql::Database::Create(db_path);
  if (!db_res.ok()) {
    std::cerr << "Failed to open database '" << db_path
              << "': " << db_res.error().message() << '\n';
    return 1;
  }

  reltran::net::TcpServerCallbacks cbs;
  reltran::net::TcpServer* server_ptr = nullptr;
  cbs.on_data = [&server_ptr, allow_dev = cfg.allow_unauthenticated_local_dev](
                    reltran::net::ConnectionId cid,
                    const std::vector<std::byte>& in_buf,
                    std::size_t& consumed) -> bool {
    if (!allow_dev) {
      return false;  // Refuse unauthenticated traffic unless explicitly opted in.
    }
    consumed = in_buf.size();
    if (server_ptr != nullptr) {
      (void)server_ptr->Send(cid, std::vector<std::byte>(in_buf.begin(), in_buf.end()));
    }
    return true;
  };

  reltran::net::TcpServer server(cfg, std::move(cbs));
  server_ptr = &server;
  if (const auto ss = server.Start(); !ss.ok()) {
    std::cerr << "Failed to start server: " << ss.error().message() << '\n';
    (void)db_res.value()->Close();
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
  server.Wait();
  (void)db_res.value()->Close();
  return 0;
}
