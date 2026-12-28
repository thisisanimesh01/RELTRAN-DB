#include "reltran/database.hpp"
#include "reltran/version.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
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

void PrintResult(const reltran::sql::ExecutionResult& res) {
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
    formatted.reserve(res.rows.size());
    for (const auto& row : res.rows) {
      std::vector<std::string> frow;
      frow.reserve(row.size());
      for (std::size_t i = 0; i < row.size(); ++i) {
        std::string s = FormatValue(row[i]);
        if (i < widths.size()) {
          widths[i] = std::max(widths[i], s.size());
        }
        frow.push_back(std::move(s));
      }
      formatted.push_back(std::move(frow));
    }

    auto print_sep = [&]() {
      std::cout << '+';
      for (const std::size_t w : widths) {
        std::cout << std::string(w + 2, '-') << '+';
      }
      std::cout << '\n';
    };

    print_sep();
    std::cout << '|';
    for (std::size_t i = 0; i < res.column_names.size(); ++i) {
      std::cout << ' ' << std::left << std::setw(static_cast<int>(widths[i]))
                << res.column_names[i] << " |";
    }
    std::cout << '\n';
    print_sep();
    for (const auto& frow : formatted) {
      std::cout << '|';
      for (std::size_t i = 0; i < frow.size(); ++i) {
        std::cout << ' ' << std::left << std::setw(static_cast<int>(widths[i])) << frow[i]
                  << " |";
      }
      std::cout << '\n';
    }
    print_sep();
    std::cout << "(" << res.rows.size() << " row" << (res.rows.size() == 1 ? "" : "s") << ")\n";
    return;
  }
  if (!res.message.empty()) {
    std::cout << res.message << '\n';
  }
}

void PrintHelp() {
  std::cout << "Usage: reltran [OPTIONS] [database_file]\n"
            << "Options:\n"
            << "  -h, --help          Show this help message\n"
            << "  -v, --version       Show version information\n"
            << "  -c, --command SQL   Execute SQL command(s) and exit\n"
            << "  -f, --file PATH     Execute SQL file and exit\n"
            << "  --backup DB DIR     Create a consistent backup of DB into DIR\n"
            << "  --restore DIR DEST  Restore backup from DIR to DEST database\n\n"
            << "Interactive commands:\n"
            << "  .help               Show interactive commands\n"
            << "  .tables             List tables in the database\n"
            << "  .flush              Flush dirty pages to disk\n"
            << "  .backup DIR         Backup open database to DIR\n"
            << "  .version            Show RelTran-DB version\n"
            << "  .exit / .quit       Flush, close, and exit\n";
}

std::string Trim(std::string_view s) {
  std::size_t start = 0;
  while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
  std::size_t end = s.size();
  while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
  return std::string(s.substr(start, end - start));
}

bool ExecuteAndPrint(reltran::sql::Database& db, std::string_view sql) {
  auto res = db.ExecuteScript(sql);
  if (!res.ok()) {
    std::cerr << "Error [" << reltran::ErrorCodeName(res.error().code())
              << "]: " << res.error().message() << '\n';
    return false;
  }
  for (const auto& r : res.value()) {
    PrintResult(r);
  }
  return true;
}

}  // namespace

int main(int argc, char* argv[]) {
  std::string db_path = "reltran.db";
  std::string command_sql;
  std::string file_path;
  bool has_db_arg = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--version" || arg == "-v") {
      std::cout << reltran::BannerString() << '\n';
      return 0;
    }
    if (arg == "--help" || arg == "-h") {
      PrintHelp();
      return 0;
    }
    if ((arg == "-c" || arg == "--command") && i + 1 < argc) {
      command_sql = argv[++i];
      continue;
    }
    if ((arg == "-f" || arg == "--file") && i + 1 < argc) {
      file_path = argv[++i];
      continue;
    }
    if (arg == "--backup" && i + 2 < argc) {
      const std::filesystem::path src_db = argv[++i];
      const std::filesystem::path dst_dir = argv[++i];
      auto db_r = reltran::sql::Database::Open(src_db);
      if (!db_r.ok()) {
        std::cerr << "Backup open failed: " << db_r.error().message() << '\n';
        return 1;
      }
      if (const auto bs = db_r.value()->Backup(dst_dir); !bs.ok()) {
        std::cerr << "Backup failed: " << bs.error().message() << '\n';
        (void)db_r.value()->Close();
        return 1;
      }
      (void)db_r.value()->Close();
      std::cout << "Backup created at " << dst_dir << '\n';
      return 0;
    }
    if (arg == "--restore" && i + 2 < argc) {
      const std::filesystem::path src_dir = argv[++i];
      const std::filesystem::path dst_db = argv[++i];
      if (const auto rs = reltran::sql::Database::Restore(src_dir, dst_db); !rs.ok()) {
        std::cerr << "Restore failed: " << rs.error().message() << '\n';
        return 1;
      }
      std::cout << "Database restored to " << dst_db << '\n';
      return 0;
    }
    if (!arg.empty() && arg[0] != '-' && !has_db_arg) {
      db_path = std::string(arg);
      has_db_arg = true;
      continue;
    }
    std::cerr << "Unknown or incomplete argument: " << arg << '\n';
    PrintHelp();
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
  auto& db = *db_res.value();

  int exit_code = 0;
  if (!command_sql.empty()) {
    if (!ExecuteAndPrint(db, command_sql)) exit_code = 1;
  } else if (!file_path.empty()) {
    std::ifstream ifs(file_path);
    if (!ifs.is_open()) {
      std::cerr << "Failed to open SQL file: " << file_path << '\n';
      (void)db.Close();
      return 1;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    if (!ExecuteAndPrint(db, ss.str())) exit_code = 1;
  } else {
    const bool interactive = (::isatty(STDIN_FILENO) != 0);
    if (interactive) {
      std::cout << reltran::BannerString() << " SQL CLI\n"
                << "Database: " << db_path << "\n"
                << "Type .help for commands, .exit to quit.\n";
    }
    std::string buffer;
    std::string line;
    while (true) {
      if (interactive) {
        std::cout << (buffer.empty() ? "reltran> " : "      -> ") << std::flush;
      }
      if (!std::getline(std::cin, line)) {
        break;
      }
      const std::string trimmed = Trim(line);
      if (buffer.empty() && !trimmed.empty() && trimmed[0] == '.') {
        if (trimmed == ".exit" || trimmed == ".quit") {
          break;
        }
        if (trimmed == ".help") {
          PrintHelp();
          continue;
        }
        if (trimmed == ".version") {
          std::cout << reltran::BannerString() << '\n';
          continue;
        }
        if (trimmed == ".flush") {
          if (const auto s = db.Flush(); !s.ok()) {
            std::cerr << "Flush failed: " << s.error().message() << '\n';
          } else {
            std::cout << "Flushed.\n";
          }
          continue;
        }
        if (trimmed.rfind(".backup ", 0) == 0) {
          const std::string dir = Trim(trimmed.substr(8));
          if (const auto s = db.Backup(dir); !s.ok()) {
            std::cerr << "Backup failed: " << s.error().message() << '\n';
          } else {
            std::cout << "Backup created at " << dir << '\n';
          }
          continue;
        }
        if (trimmed == ".tables") {
          const auto tables = db.Engine().GetCatalog().ListTables();
          for (const auto& t : tables) {
            std::cout << t.name << '\n';
          }
          continue;
        }
        std::cerr << "Unknown dot-command: " << trimmed << '\n';
        continue;
      }
      buffer += line;
      buffer += '\n';
      if (buffer.find(';') != std::string::npos) {
        if (!ExecuteAndPrint(db, buffer) && !interactive) {
          exit_code = 1;
        }
        buffer.clear();
      }
    }
    if (!Trim(buffer).empty()) {
      if (!ExecuteAndPrint(db, buffer) && !interactive) {
        exit_code = 1;
      }
    }
  }

  if (const auto s = db.Flush(); !s.ok()) {
    std::cerr << "Flush error: " << s.error().message() << '\n';
    exit_code = 1;
  }
  if (const auto s = db.Close(); !s.ok()) {
    std::cerr << "Close error: " << s.error().message() << '\n';
    exit_code = 1;
  }
  return exit_code;
}
