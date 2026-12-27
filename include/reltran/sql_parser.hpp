#pragma once

#include "reltran/error.hpp"
#include "reltran/sql_ast.hpp"
#include "reltran/sql_lexer.hpp"

#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace reltran::sql {

struct ParserLimits {
  LexerLimits lexer{};
  std::size_t max_recursion_depth{64U};
  std::size_t max_ast_nodes{2048U};
};

/// Parses a single SQL statement (with optional trailing semicolon).
[[nodiscard]] Result<std::unique_ptr<Statement>> ParseStatement(std::string_view sql,
                                                                ParserLimits limits = {});

/// Parses zero or more semicolon-separated SQL statements.
[[nodiscard]] Result<std::vector<std::unique_ptr<Statement>>> ParseStatements(
    std::string_view sql, ParserLimits limits = {});

}  // namespace reltran::sql
