#include "reltran/version.hpp"

#include <gtest/gtest.h>

namespace {

TEST(VersionTest, ReturnsExpectedComponents) {
  constexpr reltran::Version v = reltran::EngineVersion();
  EXPECT_EQ(v.major, 0U);
  EXPECT_EQ(v.minor, 1U);
  EXPECT_EQ(v.patch, 0U);
}

TEST(VersionTest, FormatsVersionString) {
  EXPECT_EQ(reltran::VersionString(), "0.1.0");
  EXPECT_EQ(reltran::BannerString(), "RelTran-DB 0.1.0");
  EXPECT_EQ(reltran::EngineName(), "RelTran-DB");
}

}  // namespace
