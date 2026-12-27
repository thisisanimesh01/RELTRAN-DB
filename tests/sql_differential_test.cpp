#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace reltran::sql {
namespace {

class TempDir {
 public:
  explicit TempDir(const std::string& name)
      : path_(std::filesystem::temp_directory_path() / ("reltran_" + name)) {
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  ~TempDir() { std::filesystem::remove_all(path_); }
  [[nodiscard]] std::filesystem::path Path() const { return path_; }
  [[nodiscard]] std::filesystem::path DbPath() const { return path_ / "test.reltran"; }

 private:
  std::filesystem::path path_;
};

std::string FormatCellForCompare(const Value& v) {
  if (v.IsNull()) return "NULL";
  switch (*v.Type()) {
    case ColumnType::kBoolean:
      return v.AsBool() ? "1" : "0";
    case ColumnType::kInt32:
      return std::to_string(v.AsInt32());
    case ColumnType::kInt64:
      return std::to_string(v.AsInt64());
    case ColumnType::kFloat64: {
      std::ostringstream oss;
      oss.precision(6);
      oss << std::fixed << v.AsFloat64();
      return oss.str();
    }
    case ColumnType::kVarchar:
      return v.AsVarchar();
  }
  return "";
}

std::vector<std::vector<std::string>> NormalizeResult(const ExecutionResult& res) {
  std::vector<std::vector<std::string>> out;
  out.reserve(res.rows.size());
  for (const auto& row : res.rows) {
    std::vector<std::string> r;
    r.reserve(row.size());
    for (const auto& c : row) {
      r.push_back(FormatCellForCompare(c));
    }
    out.push_back(std::move(r));
  }
  return out;
}

bool HasSqlite3Cli() {
#if defined(_WIN32)
  return false;
#else
  return std::system("sqlite3 --version > /dev/null 2>&1") == 0;
#endif
}

std::vector<std::vector<std::string>> RunSqlite3Query(const std::filesystem::path& sqlite_db,
                                                      const std::filesystem::path& sql_file,
                                                      const std::string& sql) {
  {
    std::ofstream ofs(sql_file);
    ofs << ".mode list\n.separator |\n.nullvalue NULL\n" << sql << "\n";
  }
  const std::string cmd =
      "sqlite3 \"" + sqlite_db.string() + "\" < \"" + sql_file.string() + "\"";
  std::vector<std::vector<std::string>> rows;
  FILE* pipe = popen(cmd.c_str(), "r");
  EXPECT_NE(pipe, nullptr);
  if (pipe == nullptr) return rows;

  char buf[4096];
  std::string output;
  while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
    output += buf;
  }
  const int rc = pclose(pipe);
  EXPECT_EQ(rc, 0) << "sqlite3 failed on: " << sql;

  std::istringstream iss(output);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::vector<std::string> cols;
    std::size_t start = 0;
    while (true) {
      const std::size_t pos = line.find('|', start);
      std::string cell = (pos == std::string::npos) ? line.substr(start)
                                                    : line.substr(start, pos - start);
      // Normalize floating-point cells from sqlite3 (e.g. "90000.0" -> "90000.000000")
      if (cell.find('.') != std::string::npos) {
        char* endp = nullptr;
        const double dv = std::strtod(cell.c_str(), &endp);
        if (endp != cell.c_str() && *endp == '\0') {
          std::ostringstream oss;
          oss.precision(6);
          oss << std::fixed << dv;
          cell = oss.str();
        }
      }
      cols.push_back(std::move(cell));
      if (pos == std::string::npos) break;
      start = pos + 1;
    }
    rows.push_back(std::move(cols));
  }
  return rows;
}

TEST(SqlDifferentialTest, ExplainAndExplainAnalyzeProduceOperatorAndTimingInfo) {
  TempDir dir("explain");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  ASSERT_TRUE(db.Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT)").ok());
  ASSERT_TRUE(db.Execute("INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)").ok());

  auto exp = db.Execute("EXPLAIN SELECT * FROM t WHERE id = 2");
  ASSERT_TRUE(exp.ok()) << exp.error().message();
  EXPECT_NE(exp.value().explain_text.find("IndexPointScan"), std::string::npos);
  EXPECT_NE(exp.value().explain_text.find("est_rows="), std::string::npos);
  EXPECT_NE(exp.value().explain_text.find("est_cost="), std::string::npos);

  auto exp_a = db.Execute("EXPLAIN ANALYZE SELECT * FROM t WHERE id = 2");
  ASSERT_TRUE(exp_a.ok()) << exp_a.error().message();
  EXPECT_NE(exp_a.value().explain_text.find("actual_rows="), std::string::npos);
  EXPECT_NE(exp_a.value().explain_text.find("actual_ms="), std::string::npos);
  EXPECT_NE(exp_a.value().explain_text.find("Execution time:"), std::string::npos);

  // EXPLAIN ANALYZE on mutating statements is safely rejected
  auto exp_mut = db.Execute("EXPLAIN ANALYZE DELETE FROM t WHERE id = 1");
  EXPECT_FALSE(exp_mut.ok());
}

TEST(SqlDifferentialTest, ReproducibleDepartmentsAndEmployeesDemo) {
  TempDir dir("demo");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  const std::string setup_sql = R"(
    CREATE TABLE departments (
        id BIGINT PRIMARY KEY,
        name VARCHAR(100)
    );
    CREATE TABLE employees (
        id BIGINT PRIMARY KEY,
        department_id BIGINT,
        name VARCHAR(100),
        salary DOUBLE
    );
    INSERT INTO departments VALUES
        (1, 'Engineering'),
        (2, 'Research');
    INSERT INTO employees VALUES
        (1, 1, 'Alice', 75000),
        (2, 1, 'Bob', 85000),
        (3, 2, 'Charlie', 90000);
  )";
  ASSERT_TRUE(db.ExecuteScript(setup_sql).ok());

  auto q1 = db.Execute(R"(
    SELECT d.name, COUNT(*) AS employee_count,
           AVG(e.salary) AS average_salary
    FROM employees e
    INNER JOIN departments d
        ON e.department_id = d.id
    GROUP BY d.name
    ORDER BY average_salary DESC
  )");
  ASSERT_TRUE(q1.ok()) << q1.error().message();
  ASSERT_EQ(q1.value().rows.size(), 2U);
  EXPECT_EQ(q1.value().rows[0][0].AsVarchar(), "Research");
  EXPECT_EQ(q1.value().rows[0][1].AsInt64(), 1);
  EXPECT_DOUBLE_EQ(q1.value().rows[0][2].AsFloat64(), 90000.0);
  EXPECT_EQ(q1.value().rows[1][0].AsVarchar(), "Engineering");
  EXPECT_EQ(q1.value().rows[1][1].AsInt64(), 2);
  EXPECT_DOUBLE_EQ(q1.value().rows[1][2].AsFloat64(), 80000.0);

  auto q2 = db.Execute("EXPLAIN SELECT * FROM employees WHERE id = 2");
  ASSERT_TRUE(q2.ok());
  EXPECT_NE(q2.value().explain_text.find("IndexPointScan"), std::string::npos);
}

TEST(SqlDifferentialTest, DifferentialTestAgainstSqliteOracle) {
  if (!HasSqlite3Cli()) {
    GTEST_SKIP() << "sqlite3 CLI not available in environment";
  }

  TempDir dir("diff_sqlite");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto db = std::move(db_res.value());

  const std::filesystem::path sqlite_db = dir.Path() / "oracle.sqlite";
  const std::filesystem::path sql_file = dir.Path() / "cmd.sql";

  const std::string setup = R"(
    CREATE TABLE departments (
        id BIGINT PRIMARY KEY,
        name VARCHAR(100)
    );
    CREATE TABLE employees (
        id BIGINT PRIMARY KEY,
        emp_code BIGINT UNIQUE,
        department_id BIGINT,
        name VARCHAR(100),
        salary DOUBLE
    );
    INSERT INTO departments VALUES (1, 'Engineering'), (2, 'Research'), (3, 'Ops');
    INSERT INTO employees VALUES
        (1, 101, 1, 'Alice', 75000),
        (2, 102, 1, 'Bob', 85000),
        (3, 103, 2, 'Charlie', 90000),
        (4, 104, NULL, 'Diana', NULL),
        (5, 105, 1, 'Eve', 85000);
  )";

  auto setup_res = db->ExecuteScript(setup);
  ASSERT_TRUE(setup_res.ok()) << setup_res.error().message();
  (void)RunSqlite3Query(sqlite_db, sql_file, setup);

  struct QueryCase {
    std::string sql;
    bool ordered;
  };

  const std::vector<QueryCase> cases = {
      {"SELECT id, name, salary FROM employees ORDER BY id", true},
      {"SELECT id, name FROM employees WHERE emp_code = 103", true},
      {"SELECT id, name FROM employees WHERE id >= 2 AND id <= 4 ORDER BY id", true},
      {"SELECT id, name FROM employees WHERE salary IS NULL ORDER BY id", true},
      {"SELECT id, name FROM employees WHERE department_id = 1 AND salary > 75000 ORDER BY id", true},
      {"SELECT DISTINCT salary FROM employees ORDER BY salary DESC", true},
      {"SELECT d.name, COUNT(*), COUNT(e.salary), SUM(e.salary), AVG(e.salary), MIN(e.salary), "
       "MAX(e.salary) FROM departments d LEFT JOIN employees e ON d.id = e.department_id "
       "GROUP BY d.name ORDER BY d.name",
       true},
      {"SELECT e.name, d.name FROM employees e LEFT JOIN departments d ON e.department_id = d.id "
       "ORDER BY e.id",
       true},
      {"SELECT e.name, d.name FROM employees e INNER JOIN departments d ON e.department_id = d.id",
       false},
  };

  for (const auto& tc : cases) {
    auto r_res = db->Execute(tc.sql);
    ASSERT_TRUE(r_res.ok()) << tc.sql << " -> " << r_res.error().message();
    auto got = NormalizeResult(r_res.value());
    auto expected = RunSqlite3Query(sqlite_db, sql_file, tc.sql);
    if (!tc.ordered) {
      std::sort(got.begin(), got.end());
      std::sort(expected.begin(), expected.end());
    }
    EXPECT_EQ(got, expected) << "Mismatch for query: " << tc.sql;
  }

  // Test UPDATE, DELETE, and reopen persistence parity
  const std::string mutations = R"(
    UPDATE employees SET salary = 95000 WHERE id = 2;
    DELETE FROM employees WHERE id = 4;
  )";
  ASSERT_TRUE(db->ExecuteScript(mutations).ok());
  (void)RunSqlite3Query(sqlite_db, sql_file, mutations);

  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->Close().ok());
  auto reopened = Database::Open(dir.DbPath());
  ASSERT_TRUE(reopened.ok());

  const std::string post_q =
      "SELECT id, department_id, name, salary FROM employees ORDER BY id";
  auto post_res = reopened.value()->Execute(post_q);
  ASSERT_TRUE(post_res.ok());
  EXPECT_EQ(NormalizeResult(post_res.value()), RunSqlite3Query(sqlite_db, sql_file, post_q));
}

}  // namespace
}  // namespace reltran::sql
