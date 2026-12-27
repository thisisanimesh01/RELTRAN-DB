#include "reltran/slotted_page.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace reltran;

std::vector<std::byte> ToBytes(std::string_view s) {
  std::vector<std::byte> out(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    out[i] = static_cast<std::byte>(s[i]);
  }
  return out;
}

std::string FromBytes(std::span<const std::byte> b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

TEST(SlottedPageTest, InsertGetUpdateDeleteAndCompact) {
  Page page(kDefaultPageSize);
  page.Reset(PageId(1), PageType::kHeap);
  SlottedPage sp = SlottedPage::Initialize(page, PageType::kHeap);

  const auto s0 = sp.Insert(ToBytes("alpha"));
  const auto s1 = sp.Insert(ToBytes("bravo_longer"));
  const auto s2 = sp.Insert(ToBytes("charlie"));
  ASSERT_TRUE(s0.ok() && s1.ok() && s2.ok());
  EXPECT_EQ(sp.LiveRecordCount(), 3U);

  EXPECT_EQ(FromBytes(sp.Get(s0.value()).value()), "alpha");
  EXPECT_EQ(FromBytes(sp.Get(s1.value()).value()), "bravo_longer");
  EXPECT_EQ(FromBytes(sp.Get(s2.value()).value()), "charlie");

  // Shrink update in-place.
  ASSERT_TRUE(sp.Update(s1.value(), ToBytes("bravo")).ok());
  EXPECT_EQ(FromBytes(sp.Get(s1.value()).value()), "bravo");

  // Delete s0 and verify kNotFound.
  ASSERT_TRUE(sp.Delete(s0.value()).ok());
  EXPECT_EQ(sp.Get(s0.value()).error().code(), ErrorCode::kNotFound);
  EXPECT_EQ(sp.LiveRecordCount(), 2U);

  // Inserting a new record reuses deleted slot 0.
  const auto reused = sp.Insert(ToBytes("delta"));
  ASSERT_TRUE(reused.ok());
  EXPECT_EQ(reused.value(), s0.value());
  EXPECT_EQ(FromBytes(sp.Get(s0.value()).value()), "delta");

  // Grow update triggers relocation / compaction cleanly.
  ASSERT_TRUE(sp.Update(s1.value(), ToBytes("bravo_much_longer_record_value")).ok());
  EXPECT_EQ(FromBytes(sp.Get(s1.value()).value()), "bravo_much_longer_record_value");
  EXPECT_EQ(FromBytes(sp.Get(s2.value()).value()), "charlie");

  // Finalize and reopen via SlottedPage::Open.
  ASSERT_TRUE(page.FinalizeHeader().ok());
  ASSERT_TRUE(page.ValidateAndLoadHeader(PageId(1)).ok());
  auto reopened = SlottedPage::Open(page);
  ASSERT_TRUE(reopened.ok());
  EXPECT_EQ(FromBytes(reopened.value().Get(s1.value()).value()),
            "bravo_much_longer_record_value");
}

TEST(SlottedPageTest, ReclaimsDeadSpaceOnFullPageInsert) {
  Page page(512);  // Small 512-byte page (488-byte payload).
  page.Reset(PageId(1), PageType::kHeap);
  SlottedPage sp = SlottedPage::Initialize(page, PageType::kHeap);

  const std::vector<std::byte> chunk(100, std::byte{0x41});
  std::vector<SlotId> slots;
  for (int i = 0; i < 4; ++i) {
    auto res = sp.Insert(chunk);
    ASSERT_TRUE(res.ok());
    slots.push_back(res.value());
  }
  // 5th 100-byte record should fail (400 + headers > 488).
  EXPECT_EQ(sp.Insert(chunk).error().code(), ErrorCode::kResourceExhausted);

  // Delete two records (200 bytes dead space); inserting 180-byte record must auto-compact.
  ASSERT_TRUE(sp.Delete(slots[0]).ok());
  ASSERT_TRUE(sp.Delete(slots[2]).ok());
  const std::vector<std::byte> big_chunk(180, std::byte{0x42});
  auto big_res = sp.Insert(big_chunk);
  ASSERT_TRUE(big_res.ok());
  EXPECT_EQ(sp.Get(big_res.value()).value().size(), 180U);
}

TEST(SlottedPageTest, RejectsAtomicUpdateFailureWhenOutOfSpace) {
  Page page(512);
  page.Reset(PageId(1), PageType::kHeap);
  SlottedPage sp = SlottedPage::Initialize(page, PageType::kHeap);

  const auto s0 = sp.Insert(ToBytes(std::string(200, 'A')));
  const auto s1 = sp.Insert(ToBytes(std::string(200, 'B')));
  ASSERT_TRUE(s0.ok() && s1.ok());

  // Growing s0 to 300 bytes cannot fit; existing s0 must remain intact.
  EXPECT_EQ(sp.Update(s0.value(), ToBytes(std::string(300, 'C'))).code(),
            ErrorCode::kResourceExhausted);
  EXPECT_EQ(FromBytes(sp.Get(s0.value()).value()), std::string(200, 'A'));
}

TEST(SlottedPageTest, SupportsMax64KiBPageSizeWithoutOffsetOverflow) {
  Page page(kMaxPageSize);
  page.Reset(PageId(1), PageType::kHeap);
  SlottedPage sp = SlottedPage::Initialize(page, PageType::kHeap);

  const std::string big(32000, 'M');
  const auto s0 = sp.Insert(ToBytes(big));
  const auto s1 = sp.Insert(ToBytes(big));
  ASSERT_TRUE(s0.ok() && s1.ok());
  EXPECT_EQ(FromBytes(sp.Get(s0.value()).value()), big);
  EXPECT_EQ(FromBytes(sp.Get(s1.value()).value()), big);
  ASSERT_TRUE(page.FinalizeHeader().ok());
  ASSERT_TRUE(page.ValidateAndLoadHeader(PageId(1)).ok());
}

}  // namespace
