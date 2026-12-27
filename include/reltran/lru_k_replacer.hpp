#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <vector>

namespace reltran {

using FrameId = std::size_t;

/// Scan-resistant LRU-K page replacement policy.
/// Evicts the evictable frame with the largest backward K-distance; frames with
/// fewer than K accesses have +inf backward K-distance and are evicted first in FIFO order.
class LruKReplacer {
 public:
  LruKReplacer(std::size_t num_frames, std::size_t k = 2);

  void RecordAccess(FrameId frame_id);
  void SetEvictable(FrameId frame_id, bool evictable);
  void Remove(FrameId frame_id);

  [[nodiscard]] std::optional<FrameId> Evict();
  [[nodiscard]] std::size_t EvictableCount() const noexcept;

 private:
  struct FrameInfo {
    std::deque<std::uint64_t> history;
    bool is_evictable{false};
  };

  std::size_t num_frames_;
  std::size_t k_;
  std::uint64_t current_timestamp_{0};
  std::size_t evictable_count_{0};
  std::vector<FrameInfo> frames_;
  mutable std::mutex mutex_;
};

}  // namespace reltran
