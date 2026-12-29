#include "reltran/sql_parser.hpp"

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <sstream>

namespace reltran::sql {

namespace {

class Parser {
 public:
  Parser(std::vector<Token> tokens, ParserLimits limits)
      : tokens_(std::move(tokens)), limits_(limits) {}

  Result<std::unique_ptr<Statement>> ParseSingle() {
    if (Check(TokenType::kEof)) {
      return SyntaxError(Current().loc, "empty SQL statement");
    }
    auto stmt = ParseStatementNode();
    if (!stmt.ok()) return stmt.error();
    stmt.value()->param_count = next_param_index_;

    if (Check(TokenType::kSemicolon)) {
      Advance();
    }
    if (!Check(TokenType::kEof)) {
      return SyntaxError(Current().loc,
                         std::string("unexpected trailing token '") + Current().text + "'");
    }
    return stmt;
  }

  Result<std::vector<std::unique_ptr<Statement>>> ParseMultiple() {
    std::vector<std::unique_ptr<Statement>> out;
    while (!Check(TokenType::kEof)) {
      while (Check(TokenType::kSemicolon)) {
        Advance();
      }
      if (Check(TokenType::kEof)) {
        break;
      }
      auto stmt = ParseStatementNode();
      if (!stmt.ok()) return stmt.error();
      out.push_back(std::move(stmt.value()));
      if (Check(TokenType::kSemicolon)) {
        Advance();
      } else if (!Check(TokenType::kEof)) {
        return SyntaxError(Current().loc, "expected ';' or end of input");
      }
    }
    return out;
  }

 private:
  const Token& Current() const noexcept { return tokens_[pos_]; }
  const Token& Peek(std::size_t ahead = 1) const noexcept {
    const std::size_t idx = pos_ + ahead;
    return (idx < tokens_.size()) ? tokens_[idx] : tokens_.back();
  }
  bool Check(TokenType t) const noexcept { return Current().type == t; }
  const Token& Advance() noexcept {
    const Token& tok = tokens_[pos_];
    if (pos_ + 1 < tokens_.size()) {
      ++pos_;
    }
    return tok;
  }
  bool Match(TokenType t) noexcept {
    if (Check(t)) {
      Advance();
      return true;
    }
    return false;
  }

  static Error SyntaxError(SourceLocation loc, std::string_view msg) {
    std::ostringstream out;
    out << "syntax error at line " << loc.line << ", column " << loc.column << ": " << msg;
    return Error(ErrorCode::kInvalidArgument, out.str());
  }

  Status EnterRecursion(SourceLocation loc) {
    if (depth_ >= limits_.max_recursion_depth) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "parser recursion depth exceeds limit at line " +
                             std::to_string(loc.line));
    }
    ++depth_;
    return Status::Ok();
  }

  void LeaveRecursion() noexcept {
    if (depth_ > 0) --depth_;
  }

  template <typename T>
  Result<ExprPtr> MakeExpr(SourceLocation loc, T&& node) {
    if (ast_nodes_ >= limits_.max_ast_nodes) {
      return Result<ExprPtr>::Err(ErrorCode::kResourceExhausted, "AST node count exceeds limit");
    }
    ++ast_nodes_;
    auto ptr = std::make_unique<Expr>();
    ptr->loc = loc;
    ptr->node = std::forward<T>(node);
    return ptr;
  }

  template <typename T>
  Result<std::unique_ptr<Statement>> MakeStmt(SourceLocation loc, T&& node) {
    if (ast_nodes_ >= limits_.max_ast_nodes) {
      return Result<std::unique_ptr<Statement>>::Err(ErrorCode::kResourceExhausted,
                                                     "AST node count exceeds limit");
    }
    ++ast_nodes_;
    auto ptr = std::make_unique<Statement>();
    ptr->loc = loc;
    ptr->node = std::forward<T>(node);
    return ptr;
  }

  Result<std::string> ExpectIdentifier(std::string_view context) {
    if (Check(TokenType::kIdentifier) || Check(TokenType::kQuotedIdentifier)) {
      return Advance().text;
    }
    return SyntaxError(Current().loc, std::string("expected identifier for ") + std::string(context));
  }

  bool IsIdentifierOrAliasStart() const noexcept {
    return Check(TokenType::kIdentifier) || Check(TokenType::kQuotedIdentifier);
  }

  Result<std::unique_ptr<Statement>> ParseStatementNode() {
    const SourceLocation loc = Current().loc;
    if (const Status s = EnterRecursion(loc); !s.ok()) return s.error();
    struct Guard {
      Parser* p;
      ~Guard() { p->LeaveRecursion(); }
    } guard{this};

    if (Match(TokenType::kCreate)) return ParseCreate(loc);
    if (Match(TokenType::kDrop)) return ParseDrop(loc);
    if (Match(TokenType::kInsert)) return ParseInsert(loc);
    if (Match(TokenType::kUpdate)) return ParseUpdate(loc);
    if (Match(TokenType::kDelete)) return ParseDelete(loc);
    if (Match(TokenType::kSelect)) return ParseSelect(loc);
    if (Match(TokenType::kExplain)) return ParseExplain(loc);
    if (Match(TokenType::kBegin)) {
      (void)Match(TokenType::kTransaction);
      return MakeStmt(loc, BeginStmt{});
    }
    if (Match(TokenType::kCommit)) {
      (void)Match(TokenType::kTransaction);
      return MakeStmt(loc, CommitStmt{});
    }
    if (Match(TokenType::kRollback)) {
      (void)Match(TokenType::kTransaction);
      return MakeStmt(loc, RollbackStmt{});
    }
    if (Match(TokenType::kCheckpoint)) {
      return MakeStmt(loc, CheckpointStmt{});
    }

    return SyntaxError(loc, std::string("unexpected token '") + Current().text + "'");
  }

  Result<std::unique_ptr<Statement>> ParseExplain(SourceLocation loc) {
    ExplainStmt stmt;
    stmt.analyze = Match(TokenType::kAnalyze);
    auto inner = ParseStatementNode();
    if (!inner.ok()) return inner.error();
    stmt.inner = std::move(inner.value());
    return MakeStmt(loc, std::move(stmt));
  }

  Result<std::unique_ptr<Statement>> ParseCreate(SourceLocation loc) {
    if (Match(TokenType::kTable)) {
      CreateTableStmt stmt;
      if (Match(TokenType::kIf)) {
        if (!Match(TokenType::kNot) || !Match(TokenType::kExists)) {
          return SyntaxError(Current().loc, "expected NOT EXISTS after IF");
        }
        stmt.if_not_exists = true;
      }
      auto tname = ExpectIdentifier("table name");
      if (!tname.ok()) return tname.error();
      stmt.table_name = std::move(tname.value());

      if (!Match(TokenType::kLParen)) {
        return SyntaxError(Current().loc, "expected '(' in CREATE TABLE");
      }
      do {
        const SourceLocation cloc = Current().loc;
        auto cname = ExpectIdentifier("column name");
        if (!cname.ok()) return cname.error();

        ColumnDef col;
        col.name = std::move(cname.value());
        col.loc = cloc;

        if (Match(TokenType::kBoolean)) {
          col.type = ColumnType::kBoolean;
        } else if (Match(TokenType::kInt)) {
          col.type = ColumnType::kInt32;
        } else if (Match(TokenType::kBigInt)) {
          col.type = ColumnType::kInt64;
        } else if (Match(TokenType::kDouble)) {
          col.type = ColumnType::kFloat64;
        } else if (Match(TokenType::kVarchar)) {
          col.type = ColumnType::kVarchar;
          if (Match(TokenType::kLParen)) {
            if (!Check(TokenType::kIntLiteral)) {
              return SyntaxError(Current().loc, "expected VARCHAR length");
            }
            const auto len_res = ParseInt64Literal(Advance());
            if (!len_res.ok() || len_res.value() <= 0 || len_res.value() > 65535) {
              return SyntaxError(Current().loc, "invalid VARCHAR length");
            }
            col.max_length = static_cast<std::uint32_t>(len_res.value());
            if (!Match(TokenType::kRParen)) {
              return SyntaxError(Current().loc, "expected ')' after VARCHAR length");
            }
          }
        } else {
          return SyntaxError(Current().loc, "expected column data type");
        }

        // Column constraints
        while (true) {
          if (Match(TokenType::kNot)) {
            if (!Match(TokenType::kNull)) {
              return SyntaxError(Current().loc, "expected NULL after NOT");
            }
            col.not_null = true;
          } else if (Match(TokenType::kPrimary)) {
            if (!Match(TokenType::kKey)) {
              return SyntaxError(Current().loc, "expected KEY after PRIMARY");
            }
            col.primary_key = true;
            col.not_null = true;
            col.unique = true;
          } else if (Match(TokenType::kUnique)) {
            col.unique = true;
          } else {
            break;
          }
        }
        stmt.columns.push_back(std::move(col));
      } while (Match(TokenType::kComma));

      if (!Match(TokenType::kRParen)) {
        return SyntaxError(Current().loc, "expected ')' at end of CREATE TABLE");
      }
      return MakeStmt(loc, std::move(stmt));
    }

    bool unique = Match(TokenType::kUnique);
    if (Match(TokenType::kIndex)) {
      CreateIndexStmt stmt;
      stmt.unique = unique ? true : true;  // Phase 2/3 B+ tree indexes enforce uniqueness
      if (Match(TokenType::kIf)) {
        if (!Match(TokenType::kNot) || !Match(TokenType::kExists)) {
          return SyntaxError(Current().loc, "expected NOT EXISTS after IF");
        }
        stmt.if_not_exists = true;
      }
      auto iname = ExpectIdentifier("index name");
      if (!iname.ok()) return iname.error();
      stmt.index_name = std::move(iname.value());
      if (!Match(TokenType::kOn)) {
        return SyntaxError(Current().loc, "expected ON in CREATE INDEX");
      }
      auto tname = ExpectIdentifier("table name");
      if (!tname.ok()) return tname.error();
      stmt.table_name = std::move(tname.value());
      if (!Match(TokenType::kLParen)) {
        return SyntaxError(Current().loc, "expected '(' in CREATE INDEX");
      }
      auto cname = ExpectIdentifier("column name");
      if (!cname.ok()) return cname.error();
      stmt.column_name = std::move(cname.value());
      if (!Match(TokenType::kRParen)) {
        return SyntaxError(Current().loc, "expected ')' in CREATE INDEX");
      }
      return MakeStmt(loc, std::move(stmt));
    }

    return SyntaxError(Current().loc, "expected TABLE or INDEX after CREATE");
  }

  Result<std::unique_ptr<Statement>> ParseDrop(SourceLocation loc) {
    if (Match(TokenType::kTable)) {
      DropTableStmt stmt;
      if (Match(TokenType::kIf)) {
        if (!Match(TokenType::kExists)) {
          return SyntaxError(Current().loc, "expected EXISTS after IF");
        }
        stmt.if_exists = true;
      }
      auto tname = ExpectIdentifier("table name");
      if (!tname.ok()) return tname.error();
      stmt.table_name = std::move(tname.value());
      return MakeStmt(loc, std::move(stmt));
    }
    if (Match(TokenType::kIndex)) {
      DropIndexStmt stmt;
      if (Match(TokenType::kIf)) {
        if (!Match(TokenType::kExists)) {
          return SyntaxError(Current().loc, "expected EXISTS after IF");
        }
        stmt.if_exists = true;
      }
      auto iname = ExpectIdentifier("index name");
      if (!iname.ok()) return iname.error();
      stmt.index_name = std::move(iname.value());
      return MakeStmt(loc, std::move(stmt));
    }
    return SyntaxError(Current().loc, "expected TABLE or INDEX after DROP");
  }

  Result<std::unique_ptr<Statement>> ParseInsert(SourceLocation loc) {
    if (!Match(TokenType::kInto)) {
      return SyntaxError(Current().loc, "expected INTO after INSERT");
    }
    InsertStmt stmt;
    auto tname = ExpectIdentifier("table name");
    if (!tname.ok()) return tname.error();
    stmt.table_name = std::move(tname.value());

    if (Match(TokenType::kLParen)) {
      do {
        auto cname = ExpectIdentifier("column name");
        if (!cname.ok()) return cname.error();
        stmt.columns.push_back(std::move(cname.value()));
      } while (Match(TokenType::kComma));
      if (!Match(TokenType::kRParen)) {
        return SyntaxError(Current().loc, "expected ')' after INSERT column list");
      }
    }

    if (!Match(TokenType::kValues)) {
      return SyntaxError(Current().loc, "expected VALUES in INSERT");
    }
    do {
      if (!Match(TokenType::kLParen)) {
        return SyntaxError(Current().loc, "expected '(' for VALUES row");
      }
      std::vector<ExprPtr> row;
      do {
        auto e = ParseExpression();
        if (!e.ok()) return e.error();
        row.push_back(std::move(e.value()));
      } while (Match(TokenType::kComma));
      if (!Match(TokenType::kRParen)) {
        return SyntaxError(Current().loc, "expected ')' after VALUES row");
      }
      stmt.values_rows.push_back(std::move(row));
    } while (Match(TokenType::kComma));

    return MakeStmt(loc, std::move(stmt));
  }

  Result<std::unique_ptr<Statement>> ParseUpdate(SourceLocation loc) {
    UpdateStmt stmt;
    auto tname = ExpectIdentifier("table name");
    if (!tname.ok()) return tname.error();
    stmt.table_name = std::move(tname.value());

    if (!Match(TokenType::kSet)) {
      return SyntaxError(Current().loc, "expected SET in UPDATE");
    }
    do {
      const SourceLocation aloc = Current().loc;
      auto cname = ExpectIdentifier("column name");
      if (!cname.ok()) return cname.error();
      if (!Match(TokenType::kEq)) {
        return SyntaxError(Current().loc, "expected '=' in UPDATE assignment");
      }
      auto val = ParseExpression();
      if (!val.ok()) return val.error();
      stmt.assignments.push_back(Assignment{std::move(cname.value()), std::move(val.value()), aloc});
    } while (Match(TokenType::kComma));

    if (Match(TokenType::kWhere)) {
      auto w = ParseExpression();
      if (!w.ok()) return w.error();
      stmt.where = std::move(w.value());
    }
    return MakeStmt(loc, std::move(stmt));
  }

  Result<std::unique_ptr<Statement>> ParseDelete(SourceLocation loc) {
    if (!Match(TokenType::kFrom)) {
      return SyntaxError(Current().loc, "expected FROM after DELETE");
    }
    DeleteStmt stmt;
    auto tname = ExpectIdentifier("table name");
    if (!tname.ok()) return tname.error();
    stmt.table_name = std::move(tname.value());

    if (Match(TokenType::kWhere)) {
      auto w = ParseExpression();
      if (!w.ok()) return w.error();
      stmt.where = std::move(w.value());
    }
    return MakeStmt(loc, std::move(stmt));
  }

  Result<TableRef> ParseTableRef() {
    const SourceLocation loc = Current().loc;
    auto tname = ExpectIdentifier("table name");
    if (!tname.ok()) return tname.error();
    TableRef ref;
    ref.table_name = std::move(tname.value());
    ref.loc = loc;
    if (Match(TokenType::kAs)) {
      auto alias = ExpectIdentifier("table alias");
      if (!alias.ok()) return alias.error();
      ref.alias = std::move(alias.value());
    } else if (IsIdentifierOrAliasStart()) {
      ref.alias = Advance().text;
    }
    return ref;
  }

  Result<std::unique_ptr<Statement>> ParseSelect(SourceLocation loc) {
    SelectStmt stmt;
    stmt.distinct = Match(TokenType::kDistinct);

    do {
      SelectItem item;
      if (Check(TokenType::kStar)) {
        const SourceLocation sloc = Advance().loc;
        auto star = MakeExpr(sloc, StarExpr{std::nullopt});
        if (!star.ok()) return star.error();
        item.expr = std::move(star.value());
      } else {
        auto expr = ParseExpression();
        if (!expr.ok()) return expr.error();
        item.expr = std::move(expr.value());
        if (Match(TokenType::kAs)) {
          auto alias = ExpectIdentifier("column alias");
          if (!alias.ok()) return alias.error();
          item.alias = std::move(alias.value());
        } else if (IsIdentifierOrAliasStart()) {
          item.alias = Advance().text;
        }
      }
      stmt.projections.push_back(std::move(item));
    } while (Match(TokenType::kComma));

    if (Match(TokenType::kFrom)) {
      auto from_ref = ParseTableRef();
      if (!from_ref.ok()) return from_ref.error();
      stmt.from = std::move(from_ref.value());

      while (Check(TokenType::kInner) || Check(TokenType::kLeft) || Check(TokenType::kCross) ||
             Check(TokenType::kJoin)) {
        JoinClause jc;
        if (Match(TokenType::kInner)) {
          jc.type = JoinType::kInner;
          if (!Match(TokenType::kJoin)) {
            return SyntaxError(Current().loc, "expected JOIN after INNER");
          }
        } else if (Match(TokenType::kLeft)) {
          jc.type = JoinType::kLeft;
          (void)Match(TokenType::kOuter);
          if (!Match(TokenType::kJoin)) {
            return SyntaxError(Current().loc, "expected JOIN after LEFT");
          }
        } else if (Match(TokenType::kCross)) {
          jc.type = JoinType::kCross;
          if (!Match(TokenType::kJoin)) {
            return SyntaxError(Current().loc, "expected JOIN after CROSS");
          }
        } else {
          Advance();  // bare JOIN == INNER JOIN
          jc.type = JoinType::kInner;
        }

        auto right_ref = ParseTableRef();
        if (!right_ref.ok()) return right_ref.error();
        jc.right_table = std::move(right_ref.value());

        if (jc.type != JoinType::kCross) {
          if (!Match(TokenType::kOn)) {
            return SyntaxError(Current().loc, "expected ON clause for JOIN");
          }
          auto on_expr = ParseExpression();
          if (!on_expr.ok()) return on_expr.error();
          jc.on_condition = std::move(on_expr.value());
        }
        stmt.joins.push_back(std::move(jc));
      }
    }

    if (Match(TokenType::kWhere)) {
      auto w = ParseExpression();
      if (!w.ok()) return w.error();
      stmt.where = std::move(w.value());
    }

    if (Match(TokenType::kGroup)) {
      if (!Match(TokenType::kBy)) {
        return SyntaxError(Current().loc, "expected BY after GROUP");
      }
      do {
        auto ge = ParseExpression();
        if (!ge.ok()) return ge.error();
        stmt.group_by.push_back(std::move(ge.value()));
      } while (Match(TokenType::kComma));
    }

    if (Match(TokenType::kHaving)) {
      auto h = ParseExpression();
      if (!h.ok()) return h.error();
      stmt.having = std::move(h.value());
    }

    if (Match(TokenType::kOrder)) {
      if (!Match(TokenType::kBy)) {
        return SyntaxError(Current().loc, "expected BY after ORDER");
      }
      do {
        auto oe = ParseExpression();
        if (!oe.ok()) return oe.error();
        bool desc = false;
        if (Match(TokenType::kDesc)) {
          desc = true;
        } else {
          (void)Match(TokenType::kAsc);
        }
        stmt.order_by.push_back(OrderByItem{std::move(oe.value()), desc});
      } while (Match(TokenType::kComma));
    }

    if (Match(TokenType::kLimit)) {
      auto lim = ParseExpression();
      if (!lim.ok()) return lim.error();
      stmt.limit = std::move(lim.value());
    }

    if (Match(TokenType::kOffset)) {
      auto off = ParseExpression();
      if (!off.ok()) return off.error();
      stmt.offset = std::move(off.value());
    }

    return MakeStmt(loc, std::move(stmt));
  }

  // Expression parsing (precedence climbing)
  Result<ExprPtr> ParseExpression() { return ParseOr(); }

  Result<ExprPtr> ParseOr() {
    auto left = ParseAnd();
    if (!left.ok()) return left.error();
    while (Check(TokenType::kOr)) {
      const SourceLocation loc = Advance().loc;
      auto right = ParseAnd();
      if (!right.ok()) return right.error();
      auto bin = MakeExpr(loc, BinaryExpr{BinaryOp::kOr, std::move(left.value()),
                                          std::move(right.value())});
      if (!bin.ok()) return bin.error();
      left = std::move(bin.value());
    }
    return left;
  }

  Result<ExprPtr> ParseAnd() {
    auto left = ParseNot();
    if (!left.ok()) return left.error();
    while (Check(TokenType::kAnd)) {
      const SourceLocation loc = Advance().loc;
      auto right = ParseNot();
      if (!right.ok()) return right.error();
      auto bin = MakeExpr(loc, BinaryExpr{BinaryOp::kAnd, std::move(left.value()),
                                          std::move(right.value())});
      if (!bin.ok()) return bin.error();
      left = std::move(bin.value());
    }
    return left;
  }

  Result<ExprPtr> ParseNot() {
    if (Check(TokenType::kNot)) {
      const SourceLocation loc = Advance().loc;
      if (const Status s = EnterRecursion(loc); !s.ok()) return s.error();
      struct Guard {
        Parser* p;
        ~Guard() { p->LeaveRecursion(); }
      } guard{this};
      auto inner = ParseNot();
      if (!inner.ok()) return inner.error();
      return MakeExpr(loc, UnaryExpr{UnaryOp::kNot, std::move(inner.value())});
    }
    return ParseComparison();
  }

  Result<ExprPtr> ParseComparison() {
    auto left = ParseAdditive();
    if (!left.ok()) return left.error();

    while (true) {
      if (Check(TokenType::kIs)) {
        const SourceLocation loc = Advance().loc;
        const bool is_not = Match(TokenType::kNot);
        if (!Match(TokenType::kNull)) {
          return SyntaxError(Current().loc, "expected NULL after IS [NOT]");
        }
        auto isn = MakeExpr(loc, IsNullExpr{std::move(left.value()), is_not});
        if (!isn.ok()) return isn.error();
        left = std::move(isn.value());
        continue;
      }

      BinaryOp op{};
      if (Check(TokenType::kEq)) {
        op = BinaryOp::kEq;
      } else if (Check(TokenType::kNeq)) {
        op = BinaryOp::kNeq;
      } else if (Check(TokenType::kLt)) {
        op = BinaryOp::kLt;
      } else if (Check(TokenType::kLe)) {
        op = BinaryOp::kLe;
      } else if (Check(TokenType::kGt)) {
        op = BinaryOp::kGt;
      } else if (Check(TokenType::kGe)) {
        op = BinaryOp::kGe;
      } else {
        break;
      }
      const SourceLocation loc = Advance().loc;
      auto right = ParseAdditive();
      if (!right.ok()) return right.error();
      auto bin = MakeExpr(loc, BinaryExpr{op, std::move(left.value()), std::move(right.value())});
      if (!bin.ok()) return bin.error();
      left = std::move(bin.value());
    }
    return left;
  }

  Result<ExprPtr> ParseAdditive() {
    auto left = ParseMultiplicative();
    if (!left.ok()) return left.error();
    while (Check(TokenType::kPlus) || Check(TokenType::kMinus)) {
      const Token tok = Advance();
      const BinaryOp op = (tok.type == TokenType::kPlus) ? BinaryOp::kAdd : BinaryOp::kSub;
      auto right = ParseMultiplicative();
      if (!right.ok()) return right.error();
      auto bin = MakeExpr(tok.loc, BinaryExpr{op, std::move(left.value()), std::move(right.value())});
      if (!bin.ok()) return bin.error();
      left = std::move(bin.value());
    }
    return left;
  }

  Result<ExprPtr> ParseMultiplicative() {
    auto left = ParseUnary();
    if (!left.ok()) return left.error();
    while (Check(TokenType::kStar) || Check(TokenType::kSlash) || Check(TokenType::kPercent)) {
      const Token tok = Advance();
      BinaryOp op = BinaryOp::kMul;
      if (tok.type == TokenType::kSlash) op = BinaryOp::kDiv;
      if (tok.type == TokenType::kPercent) op = BinaryOp::kMod;
      auto right = ParseUnary();
      if (!right.ok()) return right.error();
      auto bin = MakeExpr(tok.loc, BinaryExpr{op, std::move(left.value()), std::move(right.value())});
      if (!bin.ok()) return bin.error();
      left = std::move(bin.value());
    }
    return left;
  }

  Result<ExprPtr> ParseUnary() {
    if (Check(TokenType::kMinus) || Check(TokenType::kPlus)) {
      const Token tok = Advance();
      if (const Status s = EnterRecursion(tok.loc); !s.ok()) return s.error();
      struct Guard {
        Parser* p;
        ~Guard() { p->LeaveRecursion(); }
      } guard{this};
      auto inner = ParseUnary();
      if (!inner.ok()) return inner.error();
      const UnaryOp op = (tok.type == TokenType::kMinus) ? UnaryOp::kNegate : UnaryOp::kPlus;
      return MakeExpr(tok.loc, UnaryExpr{op, std::move(inner.value())});
    }
    return ParsePrimary();
  }

  static Result<std::int64_t> ParseInt64Literal(const Token& tok) {
    std::int64_t val = 0;
    const auto [ptr, ec] =
        std::from_chars(tok.text.data(), tok.text.data() + tok.text.size(), val);
    if (ec != std::errc{} || ptr != tok.text.data() + tok.text.size()) {
      return SyntaxError(tok.loc, "integer literal out of 64-bit signed range");
    }
    return val;
  }

  Result<ExprPtr> ParsePrimary() {
    const Token& tok = Current();
    if (Match(TokenType::kNull)) {
      return MakeExpr(tok.loc, LiteralExpr{Value::Null()});
    }
    if (Match(TokenType::kQuestion)) {
      return MakeExpr(tok.loc, ParamExpr{next_param_index_++});
    }
    if (Match(TokenType::kTrue)) {
      return MakeExpr(tok.loc, LiteralExpr{Value::Bool(true)});
    }
    if (Match(TokenType::kFalse)) {
      return MakeExpr(tok.loc, LiteralExpr{Value::Bool(false)});
    }
    if (Check(TokenType::kIntLiteral)) {
      const Token num = Advance();
      const auto val = ParseInt64Literal(num);
      if (!val.ok()) return val.error();
      return MakeExpr(num.loc, LiteralExpr{Value::Int64(val.value())});
    }
    if (Check(TokenType::kFloatLiteral)) {
      const Token num = Advance();
      char* end = nullptr;
      const double d = std::strtod(num.text.c_str(), &end);
      if (end != num.text.c_str() + num.text.size()) {
        return SyntaxError(num.loc, "invalid floating-point literal");
      }
      return MakeExpr(num.loc, LiteralExpr{Value::Float64(d)});
    }
    if (Check(TokenType::kStringLiteral)) {
      const Token str = Advance();
      return MakeExpr(str.loc, LiteralExpr{Value::Varchar(str.text)});
    }
    if (Match(TokenType::kLParen)) {
      const SourceLocation lloc = tok.loc;
      if (const Status s = EnterRecursion(lloc); !s.ok()) return s.error();
      struct Guard {
        Parser* p;
        ~Guard() { p->LeaveRecursion(); }
      } guard{this};
      auto inner = ParseExpression();
      if (!inner.ok()) return inner.error();
      if (!Match(TokenType::kRParen)) {
        return SyntaxError(Current().loc, "expected ')'");
      }
      return inner;
    }

    if (Check(TokenType::kIdentifier) || Check(TokenType::kQuotedIdentifier)) {
      const Token id = Advance();
      if (Match(TokenType::kLParen)) {
        FunctionCallExpr fn;
        fn.name = id.text;
        if (!Check(TokenType::kRParen)) {
          do {
            if (Check(TokenType::kStar)) {
              const SourceLocation sloc = Advance().loc;
              auto star = MakeExpr(sloc, StarExpr{std::nullopt});
              if (!star.ok()) return star.error();
              fn.args.push_back(std::move(star.value()));
            } else {
              auto arg = ParseExpression();
              if (!arg.ok()) return arg.error();
              fn.args.push_back(std::move(arg.value()));
            }
          } while (Match(TokenType::kComma));
        }
        if (!Match(TokenType::kRParen)) {
          return SyntaxError(Current().loc, "expected ')' after function arguments");
        }
        return MakeExpr(id.loc, std::move(fn));
      }

      if (Match(TokenType::kDot)) {
        if (Check(TokenType::kStar)) {
          Advance();
          return MakeExpr(id.loc, StarExpr{id.text});
        }
        auto col = ExpectIdentifier("column name after '.'");
        if (!col.ok()) return col.error();
        return MakeExpr(id.loc, ColumnRefExpr{id.text, std::move(col.value())});
      }

      return MakeExpr(id.loc, ColumnRefExpr{std::nullopt, id.text});
    }

    return SyntaxError(tok.loc, std::string("unexpected token '") + tok.text + "' in expression");
  }

  std::vector<Token> tokens_;
  ParserLimits limits_;
  std::size_t pos_{0};
  std::size_t depth_{0};
  std::size_t ast_nodes_{0};
  std::size_t next_param_index_{0};
};

}  // namespace

Result<std::unique_ptr<Statement>> ParseStatement(std::string_view sql, ParserLimits limits) {
  auto toks = Tokenize(sql, limits.lexer);
  if (!toks.ok()) return toks.error();
  Parser parser(std::move(toks.value()), limits);
  return parser.ParseSingle();
}

Result<std::vector<std::unique_ptr<Statement>>> ParseStatements(std::string_view sql,
                                                                ParserLimits limits) {
  auto toks = Tokenize(sql, limits.lexer);
  if (!toks.ok()) return toks.error();
  Parser parser(std::move(toks.value()), limits);
  return parser.ParseMultiple();
}

}  // namespace reltran::sql
