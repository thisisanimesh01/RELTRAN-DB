#pragma once

#include "reltran/error.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/types.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace reltran {

/// Disk-backed B+ tree index mapping unique int64_t keys to RecordId values.
/// Built over PageManager using PageType::kBTreeInternal and PageType::kBTreeLeaf.
class BTreeIndex {
 public:
  [[nodiscard]] static Result<BTreeIndex> Create(PageManager& pm);
  [[nodiscard]] static Result<BTreeIndex> Open(PageManager& pm, PageId root_page_id);

  [[nodiscard]] Result<RecordId> Get(std::int64_t key) const;
  [[nodiscard]] Result<std::vector<std::pair<std::int64_t, RecordId>>> RangeScan(
      std::int64_t low, std::int64_t high) const;

  Status Insert(std::int64_t key, RecordId value);
  Status Remove(std::int64_t key);

  /// Verifies all B+ tree structural, ordering, depth, and leaf-chain invariants.
  Status VerifyInvariants() const;

  [[nodiscard]] PageId RootPageId() const noexcept { return root_page_id_; }

 private:
  BTreeIndex(PageManager& pm, PageId root_page_id) noexcept
      : pm_(&pm), root_page_id_(root_page_id) {}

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
    std::vector<std::pair<std::int64_t, PageId>> entries;  // (separator_key, right_child)
  };

  struct PathStep {
    PageId page_id;
    std::size_t child_index;  // 0 = leftmost_child, k+1 = entries[k].second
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

  PageManager* pm_;
  PageId root_page_id_;
};

}  // namespace reltran
