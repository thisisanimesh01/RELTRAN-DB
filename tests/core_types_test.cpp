#include "reltran/checked_math.hpp"
#include "reltran/config.hpp"
#include "reltran/error.hpp"
#include "reltran/logger.hpp"
#include "reltran/types.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace {

using namespace reltran;

TEST(TypesTest, StrongIdsAreDistinctTypes) {
  static_assert(!std::is_same_v<PageId, TableId>);
  static_assert(!std::is_same_v<PageId, IndexId>);
  static_assert(!std::is_same_v<TxnId, Lsn>);
  static_assert(!std::is_convertible_v<std::uint32_t, PageId>);
  static_assert(!std::is_convertible_v<PageId, TableId>);

  const PageId p1(42);
  const PageId p2(42);
  const PageId p3(43);
  EXPECT_TRUE(p1.IsValid());
  EXPECT_FALSE(PageId::Invalid().IsValid());
  EXPECT_EQ(p1, p2);
  EXPECT_LT(p1, p3);

  std::unordered_set<PageId> pages;
  pages.insert(p1);
  pages.insert(p3);
  EXPECT_EQ(pages.size(), 2U);

  const RecordId rid{PageId(1), SlotId(2)};
  EXPECT_TRUE(rid.IsValid());
  EXPECT_FALSE((RecordId{PageId::Invalid(), SlotId(0)}).IsValid());
}

TEST(ErrorTest, StatusAndResultBehaveCorrectly) {
  const Status ok = Status::Ok();
  EXPECT_TRUE(ok.ok());
  EXPECT_EQ(ok.code(), ErrorCode::kOk);

  const Status err = Status::Err(ErrorCode::kIoError, "disk read failed", EIO);
  EXPECT_FALSE(err.ok());
  EXPECT_EQ(err.code(), ErrorCode::kIoError);
  EXPECT_NE(err.error().ToString().find("IO_ERROR"), std::string::npos);

  Result<int> r_ok(123);
  ASSERT_TRUE(r_ok.ok());
  EXPECT_EQ(r_ok.value(), 123);

  Result<int> r_err = Result<int>::Err(ErrorCode::kNotFound, "missing key");
  EXPECT_FALSE(r_err.ok());
  EXPECT_EQ(r_err.code(), ErrorCode::kNotFound);
}

TEST(CheckedMathTest, DetectsOverflowAndOutOfRange) {
  const auto u_ok = CheckedAdd<std::uint32_t>(10, 20);
  ASSERT_TRUE(u_ok.ok());
  EXPECT_EQ(u_ok.value(), 30U);

  const auto u_ovf = CheckedAdd<std::uint32_t>(std::numeric_limits<std::uint32_t>::max(), 1U);
  EXPECT_EQ(u_ovf.code(), ErrorCode::kOverflow);

  const auto u_sub_ovf = CheckedSub<std::uint64_t>(5, 6);
  EXPECT_EQ(u_sub_ovf.code(), ErrorCode::kOverflow);

  const auto s_mul_ovf = CheckedMul<std::int32_t>(std::numeric_limits<std::int32_t>::min(), -1);
  EXPECT_EQ(s_mul_ovf.code(), ErrorCode::kOverflow);

  const auto s_mul_ok = CheckedMul<std::int32_t>(-100, 200);
  ASSERT_TRUE(s_mul_ok.ok());
  EXPECT_EQ(s_mul_ok.value(), -20000);

  const auto cast_neg = CheckedCast<std::uint32_t, std::int32_t>(-1);
  EXPECT_EQ(cast_neg.code(), ErrorCode::kOutOfRange);

  const auto cast_big = CheckedCast<std::int16_t, std::uint32_t>(70000U);
  EXPECT_EQ(cast_big.code(), ErrorCode::kOutOfRange);

  const auto cast_ok = CheckedCast<std::uint16_t, std::int32_t>(65535);
  ASSERT_TRUE(cast_ok.ok());
  EXPECT_EQ(cast_ok.value(), 65535U);
}

TEST(ConfigTest, ValidatesConfigAndIdentifiers) {
  DatabaseConfig cfg;
  EXPECT_TRUE(ValidateConfig(cfg).ok());

  DatabaseConfig bad_page = cfg;
  bad_page.page_size = 3000;
  EXPECT_EQ(ValidateConfig(bad_page).code(), ErrorCode::kInvalidArgument);

  DatabaseConfig too_much_mem = cfg;
  too_much_mem.buffer_pool_pages = 1000000U;
  EXPECT_EQ(ValidateConfig(too_much_mem).code(), ErrorCode::kResourceExhausted);

  EXPECT_TRUE(ValidateIdentifier("users_1").ok());
  EXPECT_FALSE(ValidateIdentifier("").ok());
  EXPECT_FALSE(ValidateIdentifier("1bad").ok());
  EXPECT_FALSE(ValidateIdentifier("bad-name").ok());
  EXPECT_FALSE(ValidatePath(std::filesystem::path("")).ok());
}

TEST(LoggerTest, RespectsLevelFilteringAndCustomSink) {
  std::vector<std::string> captured;
  auto& logger = Logger::Instance();
  logger.SetLevel(LogLevel::kWarn);
  logger.SetSink([&](LogLevel level, std::string_view comp, std::string_view msg) {
    captured.push_back(std::string(LogLevelName(level)) + ":" + std::string(comp) + ":" +
                       std::string(msg));
  });

  logger.Log(LogLevel::kInfo, "disk", "ignored");
  logger.Log(LogLevel::kError, "disk", "boom");
  logger.ResetDefaultSink();
  logger.SetLevel(LogLevel::kInfo);

  ASSERT_EQ(captured.size(), 1U);
  EXPECT_EQ(captured[0], "ERROR:disk:boom");
}

}  // namespace
