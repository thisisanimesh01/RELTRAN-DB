# RelTran-DB SQL Reference

This document describes the SQL subset implemented in RelTran-DB as of Phase 3.

## Supported Data Types

| SQL Type | Storage Type | Notes |
| --- | --- | --- |
| `BOOLEAN`, `BOOL` | `kBoolean` | `TRUE` / `FALSE` / `NULL` |
| `INT`, `INTEGER` | `kInt32` | 32-bit signed integer |
| `BIGINT` | `kInt64` | 64-bit signed integer (also supported for `PRIMARY KEY` / `UNIQUE` B+ tree indexes) |
| `DOUBLE`, `FLOAT` | `kFloat64` | IEEE 754 64-bit floating point (`NaN` rejected) |
| `VARCHAR(N)`, `TEXT` | `kVarchar` | Variable-length UTF-8 string |

## Supported Statements

- **DDL**:
  - `CREATE TABLE [IF NOT EXISTS] name (col type [NOT NULL] [PRIMARY KEY] [UNIQUE], ...)`
  - `DROP TABLE [IF EXISTS] name`
  - `CREATE [UNIQUE] INDEX [IF NOT EXISTS] idx ON table(col)`
  - `DROP INDEX [IF EXISTS] idx`
- **DML**:
  - `INSERT INTO table [(col1, ...)] VALUES (v1, ...), ...`
  - `UPDATE table SET col = expr, ... [WHERE cond]`
  - `DELETE FROM table [WHERE cond]`
- **Queries**:
  - `SELECT [DISTINCT] proj1 [AS alias], ... FROM table [alias] [(INNER | LEFT [OUTER] | CROSS) JOIN ...] [WHERE cond] [GROUP BY ...] [HAVING cond] [ORDER BY expr [ASC | DESC], ...] [LIMIT n] [OFFSET m]`
  - `EXPLAIN SELECT ...`
  - `EXPLAIN ANALYZE SELECT ...`

## Expressions, Functions, and Three-Valued Logic

- Arithmetic: `+`, `-`, `*`, `/`, `%`, unary `+`/`-` with checked signed integer overflow and division-by-zero rejection.
- Comparison: `=`, `!=`/`<>`, `<`, `<=`, `>`, `>=`, `IS NULL`, `IS NOT NULL`.
- Logical: `AND`, `OR`, `NOT` using SQL three-valued logic (`TRUE`, `FALSE`, `UNKNOWN`). `WHERE` and `HAVING` filter out `FALSE` and `UNKNOWN`.
- Aggregates: `COUNT(*)`, `COUNT(expr)`, `SUM(expr)`, `AVG(expr)`, `MIN(expr)`, `MAX(expr)`.
- Scalar functions: `ABS(x)`, `LOWER(s)`, `UPPER(s)`, `LENGTH(s)`.

## Unsupported SQL Features (Current Scope)

- Subqueries, CTEs (`WITH`), `UNION`/`INTERSECT`/`EXCEPT`, `RIGHT`/`FULL OUTER` joins, `LIKE`, `IN`, `BETWEEN`, `CASE`, window functions, multi-column indexes, non-unique indexes with `NULL` or duplicate keys (B+ tree currently stores unique `int64_t` keys), and transactional `BEGIN`/`COMMIT`/`ROLLBACK` (deferred to Phases 4 and 5).
- `EXPLAIN` and `EXPLAIN ANALYZE` are restricted to `SELECT` statements.

## Local SQL CLI (`reltran`)

```bash
./reltran [OPTIONS] [database_file]
  -h, --help          Show help
  -v, --version       Show version
  -c, --command SQL   Execute SQL and exit
  -f, --file PATH     Execute SQL file and exit
```

Interactive dot-commands: `.help`, `.tables`, `.flush`, `.version`, `.exit`, `.quit`.
