#include "reltran/lru_k_replacer.hpp"

#include <limits>
#include <stdexcept>

namespace reltran {

LruKReplacer::LruKReplacer(std::size_t num_frames, std::size_t k)
    : num_frames_(num_frames), k_(k == 0 ? 1 : k), frames_(num_frames) {}

void LruKReplacer::RecordAccess(FrameId frame_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (frame_id >= num_frames_) {
    return;
  }
  auto& info = frames_[frame_id];
  ++current_timestamp_;
  info.history.push_back(current_timestamp_);
  if (info.history.size() > k_) {
    info.history.pop_front();
  }
}

void LruKReplacer::SetEvictable(FrameId frame_id, bool evictable) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (frame_id >= num_frames_) {
    return;
  }
  auto& info = frames_[frame_id];
  if (info.is_evictable == evictable) {
    return;
  }
  info.is_evictable = evictable;
  if (evictable) {
    ++evictable_count_;
  } else {
    --evictable_count_;
  }
}

void LruKReplacer::Remove(FrameId frame_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (frame_id >= num_frames_) {
    return;
  }
  auto& info = frames_[frame_id];
  if (info.is_evictable) {
    --evictable_count_;
  }
  info.is_evictable = false;
  info.history.clear();
}

std::optional<FrameId> LruKReplacer::Evict() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (evictable_count_ == 0) {
    return std::nullopt;
  }

  std::optional<FrameId> victim_inf;
  std::uint64_t oldest_inf_ts = std::numeric_limits<std::uint64_t>::max();

  std::optional<FrameId> victim_k;
  std::uint64_t oldest_k_ts = std::numeric_limits<std::uint64_t>::max();

  for (FrameId id = 0; id < num_frames_; ++id) {
    const auto& info = frames_[id];
    if (!info.is_evictable) {
      continue;
    }
    if (info.history.size() < k_) {
      const std::uint64_t ts = info.history.empty() ? 0 : info.history.front();
      if (!victim_inf.has_value() || ts < oldest_inf_ts) {
        oldest_inf_ts = ts;
        victim_inf = id;
      }
    } else {
      const std::uint64_t kth_ts = info.history.front();
      if (!victim_k.has_value() || kth_ts < oldest_k_ts) {
        oldest_k_ts = kth_ts;
        victim_k = id;
      }
    }
  }

  const std::optional<FrameId> chosen = victim_inf.has_value() ? victim_inf : victim_k;
  if (chosen.has_value()) {
    auto& info = frames_[*chosen];
    info.is_evictable = false;
    info.history.clear();
    --evictable_count_;
  }
  return chosen;
}

std::size_t LruKReplacer::EvictableCount() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return evictable_count_;
}

}  // namespace reltran
