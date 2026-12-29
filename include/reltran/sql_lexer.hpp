#pragma once

#include "reltran/error.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace reltran::sql {

struct SourceLocation {
  std::size_t line{1};
  std::size_t column{1};
  std::size_t offset{0};
};

enum class TokenType {
  kEof,
  kIdentifier,
  kQuotedIdentifier,
  kIntLiteral,
  kFloatLiteral,
  kStringLiteral,

  // Keywords
  kSelect,
  kFrom,
  kWhere,
  kAs,
  kDistinct,
  kOrder,
  kBy,
  kAsc,
  kDesc,
  kGroup,
  kHaving,
  kInner,
  kLeft,
  kOuter,
  kCross,
  kJoin,
  kOn,
  kLimit,
  kOffset,
  kInsert,
  kInto,
  kValues,
  kUpdate,
  kSet,
  kDelete,
  kCreate,
  kDrop,
  kTable,
  kIndex,
  kUnique,
  kPrimary,
  kKey,
  kNot,
  kNull,
  kAnd,
  kOr,
  kIs,
  kTrue,
  kFalse,
  kIf,
  kExists,
  kExplain,
  kAnalyze,
  kBegin,
  kTransaction,
  kCommit,
  kRollback,
  kCheckpoint,

  // Type keywords
  kBoolean,
  kInt,
  kBigInt,
  kDouble,
  kVarchar,

  // Operators & punctuation
  kPlus,
  kMinus,
  kStar,
  kSlash,
  kPercent,
  kEq,
  kNeq,
  kLt,
  kLe,
  kGt,
  kGe,
  kLParen,
  kRParen,
  kComma,
  kSemicolon,
  kDot,
  kQuestion,
};

struct Token {
  TokenType type{TokenType::kEof};
  std::string text;
  SourceLocation loc;
};

struct LexerLimits {
  std::size_t max_statement_bytes{64U * 1024U};
  std::size_t max_tokens{4096U};
};

/// Tokenizes SQL text into a sequence of Tokens terminated by TokenType::kEof.
[[nodiscard]] Result<std::vector<Token>> Tokenize(std::string_view input,
                                                  LexerLimits limits = {});

[[nodiscard]] std::string_view TokenTypeName(TokenType type) noexcept;

}  // namespace reltran::sql
