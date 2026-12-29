#include "reltran/client_sdk.hpp"

#include <iostream>

int main() {
  reltran::client::ClientConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = 7432;
  cfg.username = "admin";
  cfg.password = "AdminPass!1";

  auto conn_res = reltran::client::ClientConnection::Connect(cfg);
  if (!conn_res.ok()) {
    std::cerr << "Connect failed: " << conn_res.error().message() << '\n';
    return 1;
  }
  auto& conn = conn_res.value();

  auto tx_res = reltran::client::ClientTransaction::Begin(conn);
  if (!tx_res.ok()) return 1;
  (void)conn.Execute("CREATE TABLE IF NOT EXISTS demo (id BIGINT PRIMARY KEY, name VARCHAR(64));");
  (void)tx_res.value().Commit();

  auto q = conn.Execute("SELECT * FROM demo;");
  if (q.ok()) {
    std::cout << "Rows returned: " << q.value().rows.size() << '\n';
  }
  conn.Close();
  return 0;
}
