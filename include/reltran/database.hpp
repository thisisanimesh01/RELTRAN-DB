#pragma once

#include "reltran/config.hpp"
#include "reltran/error.hpp"
#include "reltran/schema.hpp"
#include "reltran/sql_binder.hpp"
#include "reltran/storage_engine.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace reltran::sql {

struct ExecutionResult {
  std::vector<std::string> column_names;
  std::vector<std::vector<Value>> rows;
  std::size_t affected_rows{0};
  std::string message;
  std::string explain_text;
};

/// High-level SQL database session facade coordinating parsing, semantic binding,
/// DDL/DML execution, and query execution over StorageEngine.
class Database {
 public:
  [[nodiscard]] static Result<std::unique_ptr<Database>> Create(
      const std::filesystem::path& db_path,
      std::uint32_t page_size = kDefaultPageSize,
      std::size_t buffer_pool_pages = 1024);

  [[nodiscard]] static Result<std::unique_ptr<Database>> Open(
      const std::filesystem::path& db_path,
      std::size_t buffer_pool_pages = 1024);

  [[nodiscard]] Result<ExecutionResult> Execute(std::string_view sql);
  [[nodiscard]] Result<std::vector<ExecutionResult>> ExecuteScript(std::string_view sql);

  Status Flush() { return engine_->Flush(); }
  Status Close() { return engine_->Close(); }

  [[nodiscard]] StorageEngine& Engine() noexcept { return *engine_; }
  [[nodiscard]] const StorageEngine& Engine() const noexcept { return *engine_; }

 private:
  explicit Database(std::unique_ptr<StorageEngine> engine) : engine_(std::move(engine)) {}

  [[nodiscard]] Result<ExecutionResult> ExecuteBound(const BoundStatement& stmt);

  std::unique_ptr<StorageEngine> engine_;
};

}  // namespace reltran::sql
