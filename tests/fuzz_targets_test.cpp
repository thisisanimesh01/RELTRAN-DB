#include "reltran/auth.hpp"
#include "reltran/backup.hpp"
#include "reltran/page.hpp"
#include "reltran/schema.hpp"
#include "reltran/slotted_page.hpp"
#include "reltran/sql_parser.hpp"
#include "reltran/wal.hpp"
#include "reltran/wire_protocol.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace reltran;

std::vector<std::byte> MutateBytes(const std::vector<std::byte>& seed,
                                   std::mt19937_64& rng,
                                   std::size_t max_len = 4096U) {
  std::vector<std::byte> out = seed;
  if (out.empty()) {
    out.resize(16);
    for (auto& b : out) b = static_cast<std::byte>(rng() & 0xFFU);
    return out;
  }
  const int op = static_cast<int>(rng() % 5);
  if (op == 0 && !out.empty()) {
    // Flip a random byte
    const std::size_t idx = rng() % out.size();
    out[idx] = static_cast<std::byte>(static_cast<std::uint8_t>(out[idx]) ^
                                        static_cast<std::uint8_t>((rng() % 255) + 1));
  } else if (op == 1 && out.size() > 1) {
    // Truncate
    out.resize((rng() % out.size()) + 1);
  } else if (op == 2 && out.size() < max_len) {
    // Append random bytes
    const std::size_t add = (rng() % 32) + 1;
    for (std::size_t i = 0; i < add && out.size() < max_len; ++i) {
      out.push_back(static_cast<std::byte>(rng() & 0xFFU));
    }
  } else if (op == 3 && out.size() > 4) {
    // Overwrite 4-byte chunk with extreme values (0, 0xFF, etc.)
    const std::size_t idx = rng() % (out.size() - 3);
    const std::uint8_t fill = (rng() % 2 == 0) ? 0xFFU : 0x00U;
    for (std::size_t j = 0; j < 4; ++j) out[idx + j] = static_cast<std::byte>(fill);
  } else if (out.size() > 2) {
    // Swap two bytes
    const std::size_t a = rng() % out.size();
    const std::size_t b = rng() % out.size();
    std::swap(out[a], out[b]);
  }
  return out;
}

std::vector<std::byte> StrToBytes(std::string_view s) {
  std::vector<std::byte> out(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    out[i] = static_cast<std::byte>(static_cast<unsigned char>(s[i]));
  }
  return out;
}

}  // namespace

TEST(FuzzTargetsTest, SqlParserFuzzCampaign) {
  const std::vector<std::string> seeds = {
      "SELECT id, name FROM users WHERE id = 1 ORDER BY id DESC LIMIT 10;",
      "CREATE TABLE t (id BIGINT PRIMARY KEY, name VARCHAR(64) NOT NULL, v DOUBLE);",
      "INSERT INTO t VALUES (1, 'Alice''s', 3.14), (?, ?, ?);",
      "UPDATE t SET v = v + 1 WHERE id = ? AND name IS NOT NULL;",
      "SELECT d.name, COUNT(*) FROM e INNER JOIN d ON e.did = d.id GROUP BY d.name HAVING COUNT(*) > 1;",
      "EXPLAIN ANALYZE SELECT * FROM t WHERE id >= 10;",
      "((((((((((SELECT 1))))))))))",
      "'unterminated string /* comment",
  };
  std::mt19937_64 rng(0x51A10001ULL);
  for (std::size_t i = 0; i < 5000; ++i) {
    const auto& s = seeds[i % seeds.size()];
    const auto mutated = MutateBytes(StrToBytes(s), rng, 2048U);
    std::string sql(mutated.size(), '\0');
    for (std::size_t j = 0; j < mutated.size(); ++j) {
      sql[j] = static_cast<char>(mutated[j]);
    }
    auto res = sql::ParseStatements(sql);
    (void)res;
  }
}

TEST(FuzzTargetsTest, WireProtocolDecoderFuzzCampaign) {
  std::vector<std::vector<std::byte>> seeds;
  {
    auto f1 = net::EncodeFrame(net::WireMessageType::kHandshakeReq, 1,
                               net::EncodeHandshakeReq({1, 1, "fuzz"}));
    if (f1.ok()) seeds.push_back(std::move(f1.value()));
    auto f2 = net::EncodeFrame(net::WireMessageType::kAuthReq, 2,
                               net::EncodeAuthReq({"admin", "Secret!123"}));
    if (f2.ok()) seeds.push_back(std::move(f2.value()));
    auto f3 = net::EncodeFrame(net::WireMessageType::kQueryReq, 3,
                               net::EncodeQueryReq({"SELECT 1;"}));
    if (f3.ok()) seeds.push_back(std::move(f3.value()));
    net::QueryResultPayload qr;
    qr.column_names = {"a", "b"};
    qr.rows = {{Value::Int64(42), Value::Varchar("ok")}, {Value::Null(), Value::Bool(true)}};
    auto qenc = net::EncodeQueryResult(qr);
    if (qenc.ok()) {
      auto f4 = net::EncodeFrame(net::WireMessageType::kQueryResult, 4, qenc.value());
      if (f4.ok()) seeds.push_back(std::move(f4.value()));
    }
    auto f5 = net::EncodeFrame(net::WireMessageType::kExecuteReq, 5,
                               net::EncodeExecuteReq({7, {Value::Int64(1), Value::Float64(2.5)}}));
    if (f5.ok()) seeds.push_back(std::move(f5.value()));
  }

  net::FrameDecoder decoder(65536U);
  std::mt19937_64 rng(0x51A10002ULL);
  for (std::size_t i = 0; i < 5000; ++i) {
    const auto& seed = seeds[i % seeds.size()];
    const auto mutated = MutateBytes(seed, rng, 8192U);
    const auto step = decoder.DecodeOne(mutated);
    if (step.status == net::FrameDecoder::DecodeStatus::kFrameReady) {
      (void)net::DecodeHandshakeReq(step.frame.payload);
      (void)net::DecodeAuthReq(step.frame.payload);
      (void)net::DecodeQueryReq(step.frame.payload);
      (void)net::DecodeQueryResult(step.frame.payload);
      (void)net::DecodeExecuteReq(step.frame.payload);
      (void)net::DecodeErrorResp(step.frame.payload);
      (void)net::DecodeAdminStatsResp(step.frame.payload);
    }
  }
}

TEST(FuzzTargetsTest, WalReaderAndDecoderFuzzCampaign) {
  std::vector<std::vector<std::byte>> seeds;
  WalHeader hdr;
  hdr.db_identity = 0x123456789ABCDEF0ULL;
  hdr.checkpoint_lsn = Lsn(10);
  seeds.push_back(EncodeWalHeader(hdr));

  WalRecord rec;
  rec.lsn = Lsn(11);
  rec.prev_lsn = Lsn(10);
  rec.txn_id = TxnId(1);
  rec.type = WalRecordType::kPageRedo;
  rec.page_id = PageId(3);
  rec.payload = std::vector<std::byte>(64, std::byte{0x42});
  auto renc = EncodeWalRecord(rec);
  if (renc.ok()) seeds.push_back(std::move(renc.value()));

  std::mt19937_64 rng(0x51A10003ULL);
  for (std::size_t i = 0; i < 5000; ++i) {
    const auto mutated = MutateBytes(seeds[i % seeds.size()], rng, 4096U);
    (void)DecodeWalHeader(mutated);
    (void)DecodeWalRecord(mutated);
  }
}

TEST(FuzzTargetsTest, PageSlottedAndTupleDeserializerFuzzCampaign) {
  Page base_page(kDefaultPageSize);
  base_page.SetType(PageType::kHeap);
  auto sp = SlottedPage::Initialize(base_page, PageType::kHeap);
  Schema schema({
      Column{"id", ColumnType::kInt64, false, 0},
      Column{"name", ColumnType::kVarchar, true, 64},
      Column{"flag", ColumnType::kBoolean, true, 0},
  });
  std::vector<Value> row = {Value::Int64(7), Value::Varchar("hello"), Value::Bool(true)};
  auto enc = schema.EncodeTuple(row);
  ASSERT_TRUE(enc.ok());
  (void)sp.Insert(enc.value());
  std::vector<std::byte> page_seed(base_page.RawData().begin(), base_page.RawData().end());

  std::mt19937_64 rng(0x51A10004ULL);
  for (std::size_t i = 0; i < 5000; ++i) {
    const auto mutated_page = MutateBytes(page_seed, rng, kDefaultPageSize);
    if (mutated_page.size() == kDefaultPageSize) {
      Page p(kDefaultPageSize);
      std::memcpy(p.RawData().data(), mutated_page.data(), kDefaultPageSize);
      (void)p.ValidateAndLoadHeader(PageId(0));
      auto osp = SlottedPage::Open(p);
      if (osp.ok()) {
        (void)osp.value().Get(SlotId(0));
      }
    }
    const auto mutated_tup = MutateBytes(enc.value(), rng, 512U);
    (void)schema.DecodeTuple(mutated_tup);
    const auto mutated_sch = MutateBytes(schema.Serialize().value(), rng, 512U);
    (void)Schema::Deserialize(mutated_sch);
  }
}

TEST(FuzzTargetsTest, CredentialStoreParserFuzzCampaign) {
  const auto dir = std::filesystem::temp_directory_path() / "reltran_fuzz_cred";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto path = dir / "fuzz.users";

  const std::vector<std::string> seeds = {
      "# RelTran-DB credential store v1\nadmin:admin:100000:"
      "000102030405060708090a0b0c0d0e0f:"
      "000102030405060708090a0b0c0d0e0f000102030405060708090a0b0c0d0e0f\n",
      "user1:read_only:10000:aabb:ccdd\n",
  };

  std::mt19937_64 rng(0x51A10005ULL);
  for (std::size_t i = 0; i < 5000; ++i) {
    const auto mutated = MutateBytes(StrToBytes(seeds[i % seeds.size()]), rng, 2048U);
    {
      std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
      ofs.write(reinterpret_cast<const char*>(mutated.data()),
                static_cast<std::streamsize>(mutated.size()));
    }
    auth::AuthManager mgr(path);
    (void)mgr.Load();
  }
  std::filesystem::remove_all(dir);
}

TEST(FuzzTargetsTest, BackupManifestParserFuzzCampaign) {
  const auto dir = std::filesystem::temp_directory_path() / "reltran_fuzz_backup";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  const std::string seed =
      "format_version=1\ndb_identity=12345\npage_size=4096\nnum_pages=4\n"
      "checkpoint_lsn=10\ndb_file_size=16384\ndb_crc32c=11223344\n"
      "wal_file_size=32\nwal_crc32c=55667788\n";
  {
    std::ofstream d(dir / "data.rtdb", std::ios::binary);
    d << "dummy";
    std::ofstream w(dir / "data.rtdb.wal", std::ios::binary);
    w << "dummy";
  }

  std::mt19937_64 rng(0x51A10006ULL);
  for (std::size_t i = 0; i < 5000; ++i) {
    const auto mutated = MutateBytes(StrToBytes(seed), rng, 2048U);
    {
      std::ofstream m(dir / "backup.manifest", std::ios::binary | std::ios::trunc);
      m.write(reinterpret_cast<const char*>(mutated.data()),
              static_cast<std::streamsize>(mutated.size()));
    }
    (void)BackupManager::VerifyBackup(dir);
  }
  std::filesystem::remove_all(dir);
}
