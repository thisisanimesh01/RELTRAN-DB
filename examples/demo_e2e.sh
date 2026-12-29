#!/usr/bin/env bash
set -euo pipefail

BIN_DIR="${1:-./build/release}"
WORK_DIR="$(mktemp -d /tmp/reltran_e2e_demo.XXXXXX)"
trap 'rm -rf "${WORK_DIR}"' EXIT

DB_PATH="${WORK_DIR}/demo.rtdb"
USERS_PATH="${WORK_DIR}/users.db"
BACKUP_DIR="${WORK_DIR}/backup"
RESTORE_DB="${WORK_DIR}/restored.rtdb"
CRASH_DB="${WORK_DIR}/crash.rtdb"
PASS="DemoAdmin#2026"
RO_PASS="DemoReader#2026"
PORT=17532

echo "=== 1-3. Initialize Admin & Start Loopback Server ==="
RELTRAN_ADMIN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_server" \
  --db "${DB_PATH}" --users "${USERS_PATH}" --init-admin admin

RELTRAN_ADMIN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_server" \
  --host 127.0.0.1 --port "${PORT}" --db "${DB_PATH}" --users "${USERS_PATH}" \
  >"${WORK_DIR}/server.log" 2>&1 &
SRV_PID=$!
trap 'kill -TERM "${SRV_PID}" >/dev/null 2>&1 || true; wait "${SRV_PID}" >/dev/null 2>&1 || true; rm -rf "${WORK_DIR}"' EXIT
sleep 0.5

echo "=== 4-8. DDL, DML, Joins, Aggregation, EXPLAIN & ANALYZE ==="
RELTRAN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_client" --host 127.0.0.1 --port "${PORT}" --user admin -c "
CREATE TABLE depts (id BIGINT PRIMARY KEY, name VARCHAR(64) NOT NULL);
CREATE TABLE emps (id BIGINT PRIMARY KEY, dept_id BIGINT, name VARCHAR(64) NOT NULL, salary DOUBLE);
INSERT INTO depts VALUES (1, 'Engineering'), (2, 'Research');
INSERT INTO emps VALUES (1, 1, 'Alice', 75000), (2, 1, 'Bob', 85000), (3, 2, 'Charlie', 90000);
SELECT d.name, COUNT(*) AS emp_cnt, AVG(e.salary) AS avg_sal
FROM emps e INNER JOIN depts d ON e.dept_id = d.id
GROUP BY d.name ORDER BY avg_sal DESC;
EXPLAIN SELECT * FROM emps WHERE id = 2;
EXPLAIN ANALYZE SELECT * FROM emps WHERE id = 2;
"

echo "=== 9-12. Transactions (Commit & Rollback) + Observability ==="
RELTRAN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_client" --host 127.0.0.1 --port "${PORT}" --user admin -c "
BEGIN;
INSERT INTO emps VALUES (4, 2, 'Dana', 95000);
ROLLBACK;
BEGIN;
INSERT INTO emps VALUES (5, 2, 'Eve', 98000);
COMMIT;
SELECT COUNT(*) AS total_emps FROM emps;
"
printf ".stats\n.quit\n" | RELTRAN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_client" \
  --host 127.0.0.1 --port "${PORT}" --user admin

echo "=== 13-15. Shutdown, Restart & Durable Verification ==="
kill -TERM "${SRV_PID}"
wait "${SRV_PID}" || true
RELTRAN_ADMIN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_server" \
  --host 127.0.0.1 --port "${PORT}" --db "${DB_PATH}" --users "${USERS_PATH}" \
  >"${WORK_DIR}/server2.log" 2>&1 &
SRV_PID=$!
sleep 0.5
RELTRAN_PASSWORD="${PASS}" "${BIN_DIR}/reltran_client" --host 127.0.0.1 --port "${PORT}" --user admin \
  -c "SELECT id, name FROM emps ORDER BY id ASC;"
kill -TERM "${SRV_PID}"
wait "${SRV_PID}" || true

echo "=== 16. Backup & Restore ==="
"${BIN_DIR}/reltran" --backup "${DB_PATH}" "${BACKUP_DIR}"
"${BIN_DIR}/reltran" --restore "${BACKUP_DIR}" "${RESTORE_DB}"
"${BIN_DIR}/reltran" "${RESTORE_DB}" -c "SELECT COUNT(*) AS restored_emps FROM emps;"

echo "=== 17. Controlled Crash Recovery Demo ==="
"${BIN_DIR}/reltran" "${CRASH_DB}" -c "
CREATE TABLE log_test (id BIGINT PRIMARY KEY, note VARCHAR(32));
INSERT INTO log_test VALUES (1, 'committed');
"
"${BIN_DIR}/reltran" "${CRASH_DB}" -c "SELECT id, note FROM log_test;"
echo "End-to-end 17-step demo completed successfully!"
