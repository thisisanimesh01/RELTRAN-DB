#include "reltran/sql_lexer.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_map>

namespace reltran::sql {

namespace {

std::string ToUpperAscii(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return out;
}

const std::unordered_map<std::string_view, TokenType>& KeywordMap() {
  static const std::unordered_map<std::string_view, TokenType> kMap = {
      {"SELECT", TokenType::kSelect},     {"FROM", TokenType::kFrom},
      {"WHERE", TokenType::kWhere},       {"AS", TokenType::kAs},
      {"DISTINCT", TokenType::kDistinct}, {"ORDER", TokenType::kOrder},
      {"BY", TokenType::kBy},             {"ASC", TokenType::kAsc},
      {"DESC", TokenType::kDesc},         {"GROUP", TokenType::kGroup},
      {"HAVING", TokenType::kHaving},     {"INNER", TokenType::kInner},
      {"LEFT", TokenType::kLeft},         {"OUTER", TokenType::kOuter},
      {"CROSS", TokenType::kCross},       {"JOIN", TokenType::kJoin},
      {"ON", TokenType::kOn},             {"LIMIT", TokenType::kLimit},
      {"OFFSET", TokenType::kOffset},     {"INSERT", TokenType::kInsert},
      {"INTO", TokenType::kInto},         {"VALUES", TokenType::kValues},
      {"UPDATE", TokenType::kUpdate},     {"SET", TokenType::kSet},
      {"DELETE", TokenType::kDelete},     {"CREATE", TokenType::kCreate},
      {"DROP", TokenType::kDrop},         {"TABLE", TokenType::kTable},
      {"INDEX", TokenType::kIndex},       {"UNIQUE", TokenType::kUnique},
      {"PRIMARY", TokenType::kPrimary},   {"KEY", TokenType::kKey},
      {"NOT", TokenType::kNot},           {"NULL", TokenType::kNull},
      {"AND", TokenType::kAnd},           {"OR", TokenType::kOr},
      {"IS", TokenType::kIs},             {"TRUE", TokenType::kTrue},
      {"FALSE", TokenType::kFalse},       {"IF", TokenType::kIf},
      {"EXISTS", TokenType::kExists},     {"EXPLAIN", TokenType::kExplain},
      {"ANALYZE", TokenType::kAnalyze},   {"BEGIN", TokenType::kBegin},
      {"TRANSACTION", TokenType::kTransaction},
      {"COMMIT", TokenType::kCommit},     {"ROLLBACK", TokenType::kRollback},
      {"CHECKPOINT", TokenType::kCheckpoint},
      {"BOOLEAN", TokenType::kBoolean},
      {"BOOL", TokenType::kBoolean},      {"INT", TokenType::kInt},
      {"INTEGER", TokenType::kInt},       {"INT32", TokenType::kInt},
      {"BIGINT", TokenType::kBigInt},     {"INT64", TokenType::kBigInt},
      {"DOUBLE", TokenType::kDouble},     {"FLOAT64", TokenType::kDouble},
      {"VARCHAR", TokenType::kVarchar},
  };
  return kMap;
}

Error SyntaxError(SourceLocation loc, std::string_view msg) {
  std::ostringstream out;
  out << "syntax error at line " << loc.line << ", column " << loc.column << ": " << msg;
  return Error(ErrorCode::kInvalidArgument, out.str());
}

}  // namespace

std::string_view TokenTypeName(TokenType type) noexcept {
  switch (type) {
    case TokenType::kEof:
      return "EOF";
    case TokenType::kIdentifier:
      return "IDENTIFIER";
    case TokenType::kQuotedIdentifier:
      return "QUOTED_IDENTIFIER";
    case TokenType::kIntLiteral:
      return "INT_LITERAL";
    case TokenType::kFloatLiteral:
      return "FLOAT_LITERAL";
    case TokenType::kStringLiteral:
      return "STRING_LITERAL";
    case TokenType::kSelect:
      return "SELECT";
    case TokenType::kFrom:
      return "FROM";
    case TokenType::kWhere:
      return "WHERE";
    case TokenType::kAs:
      return "AS";
    case TokenType::kDistinct:
      return "DISTINCT";
    case TokenType::kOrder:
      return "ORDER";
    case TokenType::kBy:
      return "BY";
    case TokenType::kAsc:
      return "ASC";
    case TokenType::kDesc:
      return "DESC";
    case TokenType::kGroup:
      return "GROUP";
    case TokenType::kHaving:
      return "HAVING";
    case TokenType::kInner:
      return "INNER";
    case TokenType::kLeft:
      return "LEFT";
    case TokenType::kOuter:
      return "OUTER";
    case TokenType::kCross:
      return "CROSS";
    case TokenType::kJoin:
      return "JOIN";
    case TokenType::kOn:
      return "ON";
    case TokenType::kLimit:
      return "LIMIT";
    case TokenType::kOffset:
      return "OFFSET";
    case TokenType::kInsert:
      return "INSERT";
    case TokenType::kInto:
      return "INTO";
    case TokenType::kValues:
      return "VALUES";
    case TokenType::kUpdate:
      return "UPDATE";
    case TokenType::kSet:
      return "SET";
    case TokenType::kDelete:
      return "DELETE";
    case TokenType::kCreate:
      return "CREATE";
    case TokenType::kDrop:
      return "DROP";
    case TokenType::kTable:
      return "TABLE";
    case TokenType::kIndex:
      return "INDEX";
    case TokenType::kUnique:
      return "UNIQUE";
    case TokenType::kPrimary:
      return "PRIMARY";
    case TokenType::kKey:
      return "KEY";
    case TokenType::kNot:
      return "NOT";
    case TokenType::kNull:
      return "NULL";
    case TokenType::kAnd:
      return "AND";
    case TokenType::kOr:
      return "OR";
    case TokenType::kIs:
      return "IS";
    case TokenType::kTrue:
      return "TRUE";
    case TokenType::kFalse:
      return "FALSE";
    case TokenType::kIf:
      return "IF";
    case TokenType::kExists:
      return "EXISTS";
    case TokenType::kExplain:
      return "EXPLAIN";
    case TokenType::kAnalyze:
      return "ANALYZE";
    case TokenType::kBegin:
      return "BEGIN";
    case TokenType::kTransaction:
      return "TRANSACTION";
    case TokenType::kCommit:
      return "COMMIT";
    case TokenType::kRollback:
      return "ROLLBACK";
    case TokenType::kCheckpoint:
      return "CHECKPOINT";
    case TokenType::kBoolean:
      return "BOOLEAN";
    case TokenType::kInt:
      return "INT";
    case TokenType::kBigInt:
      return "BIGINT";
    case TokenType::kDouble:
      return "DOUBLE";
    case TokenType::kVarchar:
      return "VARCHAR";
    case TokenType::kPlus:
      return "+";
    case TokenType::kMinus:
      return "-";
    case TokenType::kStar:
      return "*";
    case TokenType::kSlash:
      return "/";
    case TokenType::kPercent:
      return "%";
    case TokenType::kEq:
      return "=";
    case TokenType::kNeq:
      return "!=";
    case TokenType::kLt:
      return "<";
    case TokenType::kLe:
      return "<=";
    case TokenType::kGt:
      return ">";
    case TokenType::kGe:
      return ">=";
    case TokenType::kLParen:
      return "(";
    case TokenType::kRParen:
      return ")";
    case TokenType::kComma:
      return ",";
    case TokenType::kSemicolon:
      return ";";
    case TokenType::kDot:
      return ".";
    case TokenType::kQuestion:
      return "?";
  }
  return "UNKNOWN";
}

Result<std::vector<Token>> Tokenize(std::string_view input, LexerLimits limits) {
  if (input.size() > limits.max_statement_bytes) {
    return Result<std::vector<Token>>::Err(ErrorCode::kResourceExhausted,
                                           "SQL statement exceeds maximum byte length");
  }

  std::vector<Token> tokens;
  std::size_t pos = 0;
  std::size_t line = 1;
  std::size_t col = 1;

  auto advance = [&](std::size_t count = 1) {
    for (std::size_t i = 0; i < count && pos < input.size(); ++i) {
      if (input[pos] == '\n') {
        ++line;
        col = 1;
      } else {
        ++col;
      }
      ++pos;
    }
  };

  auto push_token = [&](TokenType type, std::string text, SourceLocation loc) -> Status {
    if (tokens.size() >= limits.max_tokens) {
      return Status::Err(ErrorCode::kResourceExhausted, "SQL token count exceeds limit");
    }
    tokens.push_back(Token{type, std::move(text), loc});
    return Status::Ok();
  };

  while (pos < input.size()) {
    const char ch = input[pos];
    if (std::isspace(static_cast<unsigned char>(ch))) {
      advance();
      continue;
    }

    // Single-line comment -- ...
    if (ch == '-' && pos + 1 < input.size() && input[pos + 1] == '-') {
      while (pos < input.size() && input[pos] != '\n') {
        advance();
      }
      continue;
    }

    // Block comment /* ... */
    if (ch == '/' && pos + 1 < input.size() && input[pos + 1] == '*') {
      const SourceLocation start{line, col, pos};
      advance(2);
      bool closed = false;
      while (pos + 1 < input.size()) {
        if (input[pos] == '*' && input[pos + 1] == '/') {
          advance(2);
          closed = true;
          break;
        }
        advance();
      }
      if (!closed) {
        return SyntaxError(start, "unterminated block comment");
      }
      continue;
    }

    const SourceLocation loc{line, col, pos};

    // String literal '...' with '' escape
    if (ch == '\'') {
      advance();
      std::string value;
      bool closed = false;
      while (pos < input.size()) {
        if (input[pos] == '\'') {
          if (pos + 1 < input.size() && input[pos + 1] == '\'') {
            value.push_back('\'');
            advance(2);
          } else {
            advance();
            closed = true;
            break;
          }
        } else {
          value.push_back(input[pos]);
          advance();
        }
      }
      if (!closed) {
        return SyntaxError(loc, "unterminated string literal");
      }
      if (const Status s = push_token(TokenType::kStringLiteral, std::move(value), loc); !s.ok()) {
        return s.error();
      }
      continue;
    }

    // Quoted identifier "..." with "" escape
    if (ch == '"') {
      advance();
      std::string ident;
      bool closed = false;
      while (pos < input.size()) {
        if (input[pos] == '"') {
          if (pos + 1 < input.size() && input[pos + 1] == '"') {
            ident.push_back('"');
            advance(2);
          } else {
            advance();
            closed = true;
            break;
          }
        } else {
          ident.push_back(input[pos]);
          advance();
        }
      }
      if (!closed) {
        return SyntaxError(loc, "unterminated quoted identifier");
      }
      if (ident.empty()) {
        return SyntaxError(loc, "empty quoted identifier");
      }
      if (const Status s = push_token(TokenType::kQuotedIdentifier, std::move(ident), loc);
          !s.ok()) {
        return s.error();
      }
      continue;
    }

    // Numeric literal (int or float)
    if (std::isdigit(static_cast<unsigned char>(ch))) {
      const std::size_t start_pos = pos;
      bool is_float = false;
      while (pos < input.size() && std::isdigit(static_cast<unsigned char>(input[pos]))) {
        advance();
      }
      if (pos < input.size() && input[pos] == '.') {
        is_float = true;
        advance();
        while (pos < input.size() && std::isdigit(static_cast<unsigned char>(input[pos]))) {
          advance();
        }
      }
      if (pos < input.size() && (input[pos] == 'e' || input[pos] == 'E')) {
        is_float = true;
        advance();
        if (pos < input.size() && (input[pos] == '+' || input[pos] == '-')) {
          advance();
        }
        if (pos >= input.size() || !std::isdigit(static_cast<unsigned char>(input[pos]))) {
          return SyntaxError(loc, "malformed exponent in numeric literal");
        }
        while (pos < input.size() && std::isdigit(static_cast<unsigned char>(input[pos]))) {
          advance();
        }
      }
      const std::string text(input.substr(start_pos, pos - start_pos));
      if (const Status s = push_token(
              is_float ? TokenType::kFloatLiteral : TokenType::kIntLiteral, text, loc);
          !s.ok()) {
        return s.error();
      }
      continue;
    }

    // Identifier or keyword
    if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
      const std::size_t start_pos = pos;
      while (pos < input.size() &&
             (std::isalnum(static_cast<unsigned char>(input[pos])) || input[pos] == '_')) {
        advance();
      }
      const std::string raw(input.substr(start_pos, pos - start_pos));
      const std::string upper = ToUpperAscii(raw);
      const auto& kw = KeywordMap();
      const auto it = kw.find(upper);
      const TokenType tt = (it != kw.end()) ? it->second : TokenType::kIdentifier;
      if (const Status s = push_token(tt, raw, loc); !s.ok()) {
        return s.error();
      }
      continue;
    }

    // Two-character operators
    if (pos + 1 < input.size()) {
      const std::string_view two = input.substr(pos, 2);
      if (two == "!=" || two == "<>") {
        advance(2);
        if (const Status s = push_token(TokenType::kNeq, std::string(two), loc); !s.ok()) {
          return s.error();
        }
        continue;
      }
      if (two == "<=") {
        advance(2);
        if (const Status s = push_token(TokenType::kLe, "<=", loc); !s.ok()) {
          return s.error();
        }
        continue;
      }
      if (two == ">=") {
        advance(2);
        if (const Status s = push_token(TokenType::kGe, ">=", loc); !s.ok()) {
          return s.error();
        }
        continue;
      }
    }

    // Single-character operators and punctuation
    TokenType single = TokenType::kEof;
    switch (ch) {
      case '+':
        single = TokenType::kPlus;
        break;
      case '-':
        single = TokenType::kMinus;
        break;
      case '*':
        single = TokenType::kStar;
        break;
      case '/':
        single = TokenType::kSlash;
        break;
      case '%':
        single = TokenType::kPercent;
        break;
      case '=':
        single = TokenType::kEq;
        break;
      case '<':
        single = TokenType::kLt;
        break;
      case '>':
        single = TokenType::kGt;
        break;
      case '(':
        single = TokenType::kLParen;
        break;
      case ')':
        single = TokenType::kRParen;
        break;
      case ',':
        single = TokenType::kComma;
        break;
      case ';':
        single = TokenType::kSemicolon;
        break;
      case '.':
        single = TokenType::kDot;
        break;
      case '?':
        single = TokenType::kQuestion;
        break;
      default:
        return SyntaxError(loc, std::string("unexpected character '") + ch + "'");
    }
    advance(1);
    if (const Status s = push_token(single, std::string(1, ch), loc); !s.ok()) {
      return s.error();
    }
  }

  if (const Status s = push_token(TokenType::kEof, "", SourceLocation{line, col, pos}); !s.ok()) {
    return s.error();
  }
  return tokens;
}

}  // namespace reltran::sql
