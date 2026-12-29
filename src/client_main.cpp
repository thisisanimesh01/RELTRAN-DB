#include "reltran/client_sdk.hpp"
#include "reltran/version.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace {

std::string FormatValue(const reltran::Value& v) {
  if (v.IsNull()) return "NULL";
  switch (*v.Type()) {
    case reltran::ColumnType::kBoolean:
      return v.AsBool() ? "TRUE" : "FALSE";
    case reltran::ColumnType::kInt32:
      return std::to_string(v.AsInt32());
    case reltran::ColumnType::kInt64:
      return std::to_string(v.AsInt64());
    case reltran::ColumnType::kFloat64: {
      std::ostringstream oss;
      oss << v.AsFloat64();
      return oss.str();
    }
    case reltran::ColumnType::kVarchar:
      return v.AsVarchar();
  }
  return "";
}

std::string JsonEscape(std::string_view s) {
  std::string out = "\"";
  for (const char ch : s) {
    if (ch == '"') out += "\\\"";
    else if (ch == '\\') out += "\\\\";
    else if (ch == '\n') out += "\\n";
    else out.push_back(ch);
  }
  out.push_back('"');
  return out;
}

void PrintJson(const reltran::net::QueryResultPayload& res) {
  std::cout << "{\"columns\":[";
  for (std::size_t i = 0; i < res.column_names.size(); ++i) {
    if (i > 0) std::cout << ',';
    std::cout << JsonEscape(res.column_names[i]);
  }
  std::cout << "],\"rows\":[";
  for (std::size_t r = 0; r < res.rows.size(); ++r) {
    if (r > 0) std::cout << ',';
    std::cout << '[';
    for (std::size_t c = 0; c < res.rows[r].size(); ++c) {
      if (c > 0) std::cout << ',';
      const auto& v = res.rows[r][c];
      if (v.IsNull()) {
        std::cout << "null";
      } else if (*v.Type() == reltran::ColumnType::kBoolean) {
        std::cout << (v.AsBool() ? "true" : "false");
      } else if (*v.Type() == reltran::ColumnType::kInt32 ||
                 *v.Type() == reltran::ColumnType::kInt64 ||
                 *v.Type() == reltran::ColumnType::kFloat64) {
        std::cout << FormatValue(v);
      } else {
        std::cout << JsonEscape(FormatValue(v));
      }
    }
    std::cout << ']';
  }
  std::cout << "],\"affected_rows\":" << res.affected_rows
            << ",\"message\":" << JsonEscape(res.message) << "}\n";
}

void PrintTable(const reltran::net::QueryResultPayload& res) {
  if (!res.explain_text.empty()) {
    std::cout << res.explain_text;
    return;
  }
  if (!res.column_names.empty()) {
    std::vector<std::size_t> widths(res.column_names.size(), 0);
    for (std::size_t i = 0; i < res.column_names.size(); ++i) {
      widths[i] = res.column_names[i].size();
    }
    std::vector<std::vector<std::string>> formatted;
    for (const auto& row : res.rows) {
      std::vector<std::string> frow;
      for (std::size_t i = 0; i < row.size(); ++i) {
        std::string s = FormatValue(row[i]);
        if (i < widths.size()) widths[i] = std::max(widths[i], s.size());
        frow.push_back(std::move(s));
      }
      formatted.push_back(std::move(frow));
    }
    auto sep = [&]() {
      std::cout << '+';
      for (const std::size_t w : widths) std::cout << std::string(w + 2, '-') << '+';
      std::cout << '\n';
    };
    sep();
    std::cout << '|';
    for (std::size_t i = 0; i < res.column_names.size(); ++i) {
      std::cout << ' ' << std::left << std::setw(static_cast<int>(widths[i]))
                << res.column_names[i] << " |";
    }
    std::cout << '\n';
    sep();
    for (const auto& frow : formatted) {
      std::cout << '|';
      for (std::size_t i = 0; i < frow.size(); ++i) {
        std::cout << ' ' << std::left << std::setw(static_cast<int>(widths[i])) << frow[i]
                  << " |";
      }
      std::cout << '\n';
    }
    sep();
    std::cout << "(" << res.rows.size() << " row" << (res.rows.size() == 1 ? "" : "s") << ")\n";
    return;
  }
  if (!res.message.empty()) {
    std::cout << res.message << '\n';
  }
}

std::string Trim(std::string_view s) {
  std::size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  std::size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

void PrintHelp() {
  std::cout << "Usage: reltran_client [OPTIONS]\n"
            << "Options:\n"
            << "  -h, --help          Show help\n"
            << "  -v, --version       Show version\n"
            << "  --host HOST         Server host (default: 127.0.0.1)\n"
            << "  --port PORT         Server port (default: 7432)\n"
            << "  --user USER         Username (reads RELTRAN_PASSWORD or prompts)\n"
            << "  -c, --command SQL   Execute SQL and exit\n"
            << "  -f, --file PATH     Execute SQL file and exit\n"
            << "  --json              Emit JSON output\n"
            << "  --timeout-ms MS     Request timeout in ms (default: 10000)\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  reltran::client::ClientConfig cfg;
  std::string cmd_sql;
  std::string file_path;
  bool json_mode = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      PrintHelp();
      return 0;
    }
    if (arg == "-v" || arg == "--version") {
      std::cout << reltran::BannerString() << " Client\n";
      return 0;
    }
    if (arg == "--host" && i + 1 < argc) {
      cfg.host = argv[++i];
      continue;
    }
    if (arg == "--port" && i + 1 < argc) {
      try {
        cfg.port = static_cast<std::uint16_t>(std::stoul(argv[++i]));
      } catch (...) {
        std::cerr << "Invalid --port\n";
        return 1;
      }
      continue;
    }
    if (arg == "--user" && i + 1 < argc) {
      cfg.username = argv[++i];
      continue;
    }
    if ((arg == "-c" || arg == "--command") && i + 1 < argc) {
      cmd_sql = argv[++i];
      continue;
    }
    if ((arg == "-f" || arg == "--file") && i + 1 < argc) {
      file_path = argv[++i];
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "--timeout-ms" && i + 1 < argc) {
      try {
        cfg.request_timeout = std::chrono::milliseconds(std::stoll(argv[++i]));
      } catch (...) {
        std::cerr << "Invalid --timeout-ms\n";
        return 1;
      }
      continue;
    }
    std::cerr << "Unknown or incomplete argument: " << arg << '\n';
    return 1;
  }

  if (!cfg.username.empty()) {
    if (const char* env_p = std::getenv("RELTRAN_PASSWORD"); env_p != nullptr) {
      cfg.password = env_p;
    } else {
      std::cout << "Password for " << cfg.username << ": " << std::flush;
      termios oldt{};
      const bool is_tty = (::isatty(STDIN_FILENO) != 0);
      if (is_tty && ::tcgetattr(STDIN_FILENO, &oldt) == 0) {
        termios newt = oldt;
        newt.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        (void)::tcsetattr(STDIN_FILENO, TCSANOW, &newt);
      }
      std::getline(std::cin, cfg.password);
      if (is_tty) {
        (void)::tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        std::cout << '\n';
      }
    }
  }

  auto conn_res = reltran::client::ClientConnection::Connect(cfg);
  if (!conn_res.ok()) {
    std::cerr << "Connection failed: " << conn_res.error().message() << '\n';
    return 1;
  }
  auto& conn = conn_res.value();

  auto run_sql = [&](std::string_view sql) -> bool {
    auto res = conn.Execute(sql);
    if (!res.ok()) {
      std::cerr << "Error [" << reltran::ErrorCodeName(res.error().code())
                << "]: " << res.error().message() << '\n';
      return false;
    }
    if (json_mode) {
      PrintJson(res.value());
    } else {
      PrintTable(res.value());
    }
    return true;
  };

  int exit_code = 0;
  if (!cmd_sql.empty()) {
    if (!run_sql(cmd_sql)) exit_code = 1;
  } else if (!file_path.empty()) {
    std::ifstream ifs(file_path);
    if (!ifs.is_open()) {
      std::cerr << "Failed to open SQL file: " << file_path << '\n';
      return 1;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    if (!run_sql(ss.str())) exit_code = 1;
  } else {
    const bool interactive = (::isatty(STDIN_FILENO) != 0);
    if (interactive) {
      std::cout << "Connected to " << conn.ServerBanner() << " (" << cfg.host << ":" << cfg.port
                << ")\n";
    }
    std::string buffer;
    std::string line;
    while (true) {
      if (interactive) std::cout << (buffer.empty() ? "reltran> " : "      -> ") << std::flush;
      if (!std::getline(std::cin, line)) break;
      const std::string t = Trim(line);
      if (buffer.empty() && !t.empty() && t[0] == '.') {
        if (t == ".exit" || t == ".quit") break;
        if (t == ".ping") {
          const auto ps = conn.Ping();
          std::cout << (ps.ok() ? "pong\n" : ps.error().message() + "\n");
          continue;
        }
        if (t == ".stats") {
          const auto st = conn.AdminStats();
          if (st.ok()) {
            std::cout << st.value() << '\n';
          } else {
            std::cerr << "Error [" << reltran::ErrorCodeName(st.error().code())
                      << "]: " << st.error().message() << '\n';
          }
          continue;
        }
        if (t == ".json on") {
          json_mode = true;
          continue;
        }
        if (t == ".json off") {
          json_mode = false;
          continue;
        }
      }
      buffer += line;
      buffer += '\n';
      if (buffer.find(';') != std::string::npos) {
        if (!run_sql(buffer) && !interactive) exit_code = 1;
        buffer.clear();
      }
    }
    if (!Trim(buffer).empty()) {
      if (!run_sql(buffer) && !interactive) exit_code = 1;
    }
  }

  conn.Close();
  return exit_code;
}
