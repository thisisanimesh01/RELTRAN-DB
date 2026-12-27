#pragma once

#include "reltran/buffer_pool.hpp"
#include "reltran/error.hpp"
#include "reltran/schema.hpp"
#include "reltran/types.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace reltran {

/// Disk-backed B+ tree index mapping unique int64_t keys to RecordId values.
/// Supported indexed column types: INT32 and INT64 (mapped to int64_t).
/// Duplicate keys are explicitly rejected with ErrorCode::kAlreadyExists.
/// All page access flows through BufferPoolManager.
class BTreeIndex {
 public:
  [[nodiscard]] static bool IsSupportedKeyType(ColumnType type) noexcept {
    return type == ColumnType::kInt32 || type == ColumnType::kInt64;
  }

  [[nodiscard]] static Result<std::int64_t> ExtractKey(const Value& val);

  [[nodiscard]] static Result<BTreeIndex> Create(BufferPoolManager& bpm);
  [[nodiscard]] static Result<BTreeIndex> Open(BufferPoolManager& bpm, PageId root_page_id);

  [[nodiscard]] Result<RecordId> Get(std::int64_t key) const;
  [[nodiscard]] Result<std::vector<std::pair<std::int64_t, RecordId>>> RangeScan(
      std::int64_t low, std::int64_t high) const;

  Status Insert(std::int64_t key, RecordId value);
  Status Remove(std::int64_t key);

  /// Deallocates all pages owned by this B+ tree via BufferPoolManager::DeletePage.
  Status Drop();

  /// Verifies all B+ tree structural, ordering, depth, and leaf-chain invariants.
  Status VerifyInvariants() const;

  [[nodiscard]] PageId RootPageId() const noexcept { return root_page_id_; }

 private:
  BTreeIndex(BufferPoolManager& bpm, PageId root_page_id) noexcept
      : bpm_(&bpm), root_page_id_(root_page_id) {}

  struct LeafEntry {
    std::int64_t key;
    RecordId value;
  };

  struct LeafNode {
    std::uint16_t max_keys{0};
    PageId next_leaf{PageId::Invalid()};
    std::vector<LeafEntry> entries;
  };

  struct InternalNode {
    std::uint16_t max_keys{0};
    PageId leftmost_child{PageId::Invalid()};
    std::vector<std::pair<std::int64_t, PageId>> entries;
  };

  struct PathStep {
    PageId page_id;
    std::size_t child_index;
  };

  [[nodiscard]] Result<LeafNode> ReadLeaf(PageId pid) const;
  Status WriteLeaf(PageId pid, const LeafNode& node);
  [[nodiscard]] Result<InternalNode> ReadInternal(PageId pid) const;
  Status WriteInternal(PageId pid, const InternalNode& node);

  [[nodiscard]] std::uint16_t LeafMaxKeys() const noexcept;
  [[nodiscard]] std::uint16_t InternalMaxKeys() const noexcept;

  [[nodiscard]] Result<PageId> FindLeafPath(std::int64_t key,
                                            std::vector<PathStep>* path_out) const;
  Status InsertIntoParent(std::vector<PathStep>& path, std::int64_t key, PageId right_child);
  Status HandleInternalUnderflow(std::vector<PathStep>& path);

  BufferPoolManager* bpm_;
  PageId root_page_id_;
};

}  // namespace reltran
