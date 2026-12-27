# RelTran-DB Query Engine Architecture

## Pipeline Overview

```
SQL Text -> SqlLexer -> SqlParser (AST) -> SemanticBinder (BoundStatement)
  -> QueryPlanner (LogicalPlan / PhysicalPlan) -> PhysicalOperator Tree -> ExecutionResult
```

1. **Lexer & Parser (`sql_lexer.hpp`, `sql_parser.hpp`)**:
   - Tokenizes keywords, quoted/unquoted identifiers, integers, floats, single-quoted strings with `''` escaping, `--` and `/* */` comments, and source locations.
   - Recursive-descent + precedence-climbing parser with explicit limits on statement bytes, token count, recursion depth, and AST node count.
2. **Semantic Binder & 3VL (`sql_binder.hpp`, `sql_types.hpp`)**:
   - Resolves tables, aliases, wildcards (`*`, `t.*`), column types, aggregate placement, and `GROUP BY`/`ORDER BY` validity.
   - Evaluates expressions with checked arithmetic and SQL three-valued logic (`TriBool`).
3. **Query Planner & Optimizer (`query_planner.hpp`)**:
   - **Constant folding**: Simplifies constant expressions and boolean identities (`TRUE AND x -> x`, `FALSE AND x -> FALSE`).
   - **Scan elimination**: Replaces provably false `WHERE` predicates with `Empty` (`Values(0 rows)`).
   - **Predicate pushdown**: Pushes single-table `WHERE` conjuncts to base scans while preserving `LEFT JOIN` NULL-extension semantics (never pushing `WHERE` predicates onto the nullable right side of a `LEFT JOIN`).
   - **Index selection**: Selects `IndexPointScan` (`col = const`) or `IndexRangeScan` (`col >/>=/</<= const`) on eligible `INT32`/`INT64` B+ tree indexes.
   - **Join selection & ordering**: Selects `HashJoin` for compatible equality join keys (falling back to `NestedLoopJoin` otherwise) and orders pure `INNER JOIN` tables by estimated cardinality.
4. **Volcano Physical Operators (`query_executor.hpp`, `query_operators_ext.hpp`)**:
   - `Init()` / `Next()` / `Close()` iterator model with per-operator row count and nanosecond timing instrumentation for `EXPLAIN ANALYZE`.
   - Operators: `Values`, `SeqScan`, `IndexPointScan`, `IndexRangeScan`, `Filter`, `Projection`, `Offset`, `Limit`, `Distinct`, `Sort` (deterministic: `NULL` first in `ASC`, last in `DESC`), `HashAggregate`, `NestedLoopJoin`, and `HashJoin` (bounded by `QueryLimits::max_materialized_rows`).
