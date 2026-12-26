#include "reltran/version.hpp"

#include <sstream>

namespace reltran {

std::string VersionString() {
  const Version v = EngineVersion();
  std::ostringstream out;
  out << v.major << '.' << v.minor << '.' << v.patch;
  return out.str();
}

std::string BannerString() {
  std::ostringstream out;
  out << EngineName() << " " << VersionString();
  return out.str();
}

}  // namespace reltran
