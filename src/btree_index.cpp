#include "reltran/btree_index.hpp"

#include "reltran/page.hpp"
#include "reltran/serialization.hpp"

#include <algorithm>
#include <optional>

namespace reltran {

namespace {
constexpr std::size_t kNodeHeaderSize = 8;
constexpr std::size_t kLeafEntrySize = 14;
constexpr std::size_t kInternalEntrySize = 12;
}  // namespace

Result<std::int64_t> BTreeIndex::ExtractKey(const Value& val) {
  if (val.IsNull()) {
    return Result<std::int64_t>::Err(ErrorCode::kInvalidArgument,
                                     "NULL values are not supported as B+ tree keys");
  }
  const auto t = val.Type();
  if (t == ColumnType::kInt32) {
    return static_cast<std::int64_t>(val.AsInt32());
  }
  if (t == ColumnType::kInt64) {
    return val.AsInt64();
  }
  return Result<std::int64_t>::Err(ErrorCode::kInvalidArgument,
                                   "unsupported column type for B+ tree index");
}

std::uint16_t BTreeIndex::LeafMaxKeys() const noexcept {
  const std::size_t payload = bpm_->PageSize() - Page::kHeaderSize;
  return static_cast<std::uint16_t>((payload - kNodeHeaderSize) / kLeafEntrySize);
}

std::uint16_t BTreeIndex::InternalMaxKeys() const noexcept {
  const std::size_t payload = bpm_->PageSize() - Page::kHeaderSize;
  return static_cast<std::uint16_t>((payload - kNodeHeaderSize) / kInternalEntrySize);
}

Result<BTreeIndex> BTreeIndex::Create(BufferPoolManager& bpm) {
  auto guard_res = bpm.NewPage(PageType::kBTreeLeaf);
  if (!guard_res.ok()) return guard_res.error();
  PageGuard guard = std::move(guard_res.value());
  const PageId root_pid = guard.Id();
  guard.Drop();

  BTreeIndex tree(bpm, root_pid);
  LeafNode root;
  root.max_keys = tree.LeafMaxKeys();
  root.next_leaf = PageId::Invalid();
  if (const Status s = tree.WriteLeaf(tree.root_page_id_, root); !s.ok()) {
    return s.error();
  }
  return tree;
}

Result<BTreeIndex> BTreeIndex::Open(BufferPoolManager& bpm, PageId root_page_id) {
  if (!root_page_id.IsValid()) {
    return Result<BTreeIndex>::Err(ErrorCode::kInvalidArgument, "invalid B+ tree root_page_id");
  }
  auto guard_res = bpm.FetchPageRead(root_page_id);
  if (!guard_res.ok()) return guard_res.error();
  const PageType ptype = guard_res.value().GetPage().Type();
  if (ptype != PageType::kBTreeLeaf && ptype != PageType::kBTreeInternal) {
    return Result<BTreeIndex>::Err(ErrorCode::kCorruptedData, "invalid B+ tree root PageType");
  }
  return BTreeIndex(bpm, root_page_id);
}

Result<BTreeIndex::LeafNode> BTreeIndex::ReadLeaf(PageId pid) const {
  auto guard_res = bpm_->FetchPageRead(pid);
  if (!guard_res.ok()) return guard_res.error();
  ReadPageGuard guard = std::move(guard_res.value());
  const Page& p = guard.GetPage();

  if (p.Type() != PageType::kBTreeLeaf) {
    return Result<LeafNode>::Err(ErrorCode::kCorruptedData, "expected kBTreeLeaf page");
  }
  BinaryReader r(p.Payload());
  const auto num = r.ReadU16();
  const auto maxk = r.ReadU16();
  const auto next = r.ReadU32();
  if (!num.ok() || !maxk.ok() || !next.ok()) {
    return Result<LeafNode>::Err(ErrorCode::kCorruptedData, "truncated B+ tree leaf header");
  }
  if (num.value() > maxk.value() || maxk.value() > LeafMaxKeys()) {
    return Result<LeafNode>::Err(ErrorCode::kCorruptedData, "corrupted B+ tree leaf key count");
  }

  LeafNode node;
  node.max_keys = maxk.value();
  node.next_leaf = PageId(next.value());
  node.entries.reserve(num.value());
  for (std::uint16_t i = 0; i < num.value(); ++i) {
    const auto k = r.ReadI64();
    const auto pid_val = r.ReadU32();
    const auto slot_val = r.ReadU16();
    if (!k.ok() || !pid_val.ok() || !slot_val.ok()) {
      return Result<LeafNode>::Err(ErrorCode::kCorruptedData, "truncated B+ tree leaf entry");
    }
    node.entries.push_back(
        LeafEntry{k.value(), RecordId{PageId(pid_val.value()), SlotId(slot_val.value())}});
  }
  return node;
}

Status BTreeIndex::WriteLeaf(PageId pid, const LeafNode& node) {
  auto guard_res = bpm_->FetchPageWrite(pid);
  if (!guard_res.ok()) return Status(guard_res.error());
  WritePageGuard guard = std::move(guard_res.value());

  Page& p = guard.GetPage();
  p.Reset(pid, PageType::kBTreeLeaf);
  SpanWriter w(p.Payload());
  if (const Status s = w.WriteU16(static_cast<std::uint16_t>(node.entries.size())); !s.ok()) return s;
  if (const Status s = w.WriteU16(node.max_keys); !s.ok()) return s;
  if (const Status s = w.WriteU32(node.next_leaf.value()); !s.ok()) return s;
  for (const auto& e : node.entries) {
    if (const Status s = w.WriteI64(e.key); !s.ok()) return s;
    if (const Status s = w.WriteU32(e.value.page_id.value()); !s.ok()) return s;
    if (const Status s = w.WriteU16(e.value.slot_id.value()); !s.ok()) return s;
  }
  guard.MarkDirty();
  return Status::Ok();
}

Result<BTreeIndex::InternalNode> BTreeIndex::ReadInternal(PageId pid) const {
  auto guard_res = bpm_->FetchPageRead(pid);
  if (!guard_res.ok()) return guard_res.error();
  ReadPageGuard guard = std::move(guard_res.value());
  const Page& p = guard.GetPage();

  if (p.Type() != PageType::kBTreeInternal) {
    return Result<InternalNode>::Err(ErrorCode::kCorruptedData, "expected kBTreeInternal page");
  }
  BinaryReader r(p.Payload());
  const auto num = r.ReadU16();
  const auto maxk = r.ReadU16();
  const auto child0 = r.ReadU32();
  if (!num.ok() || !maxk.ok() || !child0.ok()) {
    return Result<InternalNode>::Err(ErrorCode::kCorruptedData,
                                     "truncated B+ tree internal header");
  }
  if (num.value() > maxk.value() || maxk.value() > InternalMaxKeys()) {
    return Result<InternalNode>::Err(ErrorCode::kCorruptedData,
                                     "corrupted B+ tree internal key count");
  }

  InternalNode node;
  node.max_keys = maxk.value();
  node.leftmost_child = PageId(child0.value());
  node.entries.reserve(num.value());
  for (std::uint16_t i = 0; i < num.value(); ++i) {
    const auto k = r.ReadI64();
    const auto rchild = r.ReadU32();
    if (!k.ok() || !rchild.ok()) {
      return Result<InternalNode>::Err(ErrorCode::kCorruptedData,
                                       "truncated B+ tree internal entry");
    }
    node.entries.emplace_back(k.value(), PageId(rchild.value()));
  }
  return node;
}

Status BTreeIndex::WriteInternal(PageId pid, const InternalNode& node) {
  auto guard_res = bpm_->FetchPageWrite(pid);
  if (!guard_res.ok()) return Status(guard_res.error());
  WritePageGuard guard = std::move(guard_res.value());

  Page& p = guard.GetPage();
  p.Reset(pid, PageType::kBTreeInternal);
  SpanWriter w(p.Payload());
  if (const Status s = w.WriteU16(static_cast<std::uint16_t>(node.entries.size())); !s.ok()) return s;
  if (const Status s = w.WriteU16(node.max_keys); !s.ok()) return s;
  if (const Status s = w.WriteU32(node.leftmost_child.value()); !s.ok()) return s;
  for (const auto& [k, rchild] : node.entries) {
    if (const Status s = w.WriteI64(k); !s.ok()) return s;
    if (const Status s = w.WriteU32(rchild.value()); !s.ok()) return s;
  }
  guard.MarkDirty();
  return Status::Ok();
}

Result<PageId> BTreeIndex::FindLeafPath(std::int64_t key,
                                        std::vector<PathStep>* path_out) const {
  if (path_out != nullptr) {
    path_out->clear();
  }
  PageId cur = root_page_id_;
  while (true) {
    PageType ptype = PageType::kInvalid;
    {
      auto guard_res = bpm_->FetchPageRead(cur);
      if (!guard_res.ok()) return guard_res.error();
      ptype = guard_res.value().GetPage().Type();
    }
    if (ptype == PageType::kBTreeLeaf) {
      return cur;
    }
    if (ptype != PageType::kBTreeInternal) {
      return Result<PageId>::Err(ErrorCode::kCorruptedData, "unexpected PageType in B+ tree");
    }
    const auto node_res = ReadInternal(cur);
    if (!node_res.ok()) return node_res.error();
    const auto& node = node_res.value();

    const auto it = std::upper_bound(
        node.entries.begin(), node.entries.end(), key,
        [](std::int64_t k, const auto& entry) { return k < entry.first; });
    const std::size_t idx = static_cast<std::size_t>(it - node.entries.begin());
    const PageId next_pid = (idx == 0) ? node.leftmost_child : node.entries[idx - 1].second;

    if (path_out != nullptr) {
      path_out->push_back(PathStep{cur, idx});
    }
    cur = next_pid;
  }
}

Result<RecordId> BTreeIndex::Get(std::int64_t key) const {
  const auto leaf_pid = FindLeafPath(key, nullptr);
  if (!leaf_pid.ok()) return leaf_pid.error();

  const auto leaf_res = ReadLeaf(leaf_pid.value());
  if (!leaf_res.ok()) return leaf_res.error();
  const auto& entries = leaf_res.value().entries;

  const auto it = std::lower_bound(
      entries.begin(), entries.end(), key,
      [](const LeafEntry& e, std::int64_t k) { return e.key < k; });
  if (it == entries.end() || it->key != key) {
    return Result<RecordId>::Err(ErrorCode::kNotFound, "key not found in B+ tree");
  }
  return it->value;
}

Result<std::vector<std::pair<std::int64_t, RecordId>>> BTreeIndex::RangeScan(
    std::int64_t low, std::int64_t high) const {
  std::vector<std::pair<std::int64_t, RecordId>> out;
  if (low > high) {
    return out;
  }
  const auto leaf_pid = FindLeafPath(low, nullptr);
  if (!leaf_pid.ok()) return leaf_pid.error();

  PageId cur = leaf_pid.value();
  while (cur.IsValid()) {
    const auto leaf_res = ReadLeaf(cur);
    if (!leaf_res.ok()) return leaf_res.error();
    const auto& leaf = leaf_res.value();

    for (const auto& e : leaf.entries) {
      if (e.key < low) continue;
      if (e.key > high) return out;
      out.emplace_back(e.key, e.value);
    }
    cur = leaf.next_leaf;
  }
  return out;
}

Status BTreeIndex::Insert(std::int64_t key, RecordId value) {
  std::vector<PathStep> path;
  const auto leaf_pid_res = FindLeafPath(key, &path);
  if (!leaf_pid_res.ok()) return Status(leaf_pid_res.error());
  const PageId leaf_pid = leaf_pid_res.value();

  auto leaf_res = ReadLeaf(leaf_pid);
  if (!leaf_res.ok()) return Status(leaf_res.error());
  LeafNode leaf = std::move(leaf_res.value());

  const auto it = std::lower_bound(
      leaf.entries.begin(), leaf.entries.end(), key,
      [](const LeafEntry& e, std::int64_t k) { return e.key < k; });
  if (it != leaf.entries.end() && it->key == key) {
    return Status::Err(ErrorCode::kAlreadyExists, "duplicate key in B+ tree");
  }
  leaf.entries.insert(it, LeafEntry{key, value});

  if (leaf.entries.size() <= leaf.max_keys) {
    return WriteLeaf(leaf_pid, leaf);
  }

  // Split leaf into left (leaf_pid) and right (new_leaf_pid).
  auto right_guard_res = bpm_->NewPage(PageType::kBTreeLeaf);
  if (!right_guard_res.ok()) return Status(right_guard_res.error());
  const PageId right_pid = right_guard_res.value().Id();
  right_guard_res.value().Drop();

  const std::size_t mid = leaf.entries.size() / 2;
  LeafNode right_leaf;
  right_leaf.max_keys = leaf.max_keys;
  right_leaf.next_leaf = leaf.next_leaf;
  right_leaf.entries.assign(leaf.entries.begin() + static_cast<std::ptrdiff_t>(mid),
                            leaf.entries.end());

  leaf.entries.resize(mid);
  leaf.next_leaf = right_pid;

  if (const Status s = WriteLeaf(leaf_pid, leaf); !s.ok()) return s;
  if (const Status s = WriteLeaf(right_pid, right_leaf); !s.ok()) return s;

  const std::int64_t promoted_key = right_leaf.entries.front().key;
  return InsertIntoParent(path, promoted_key, right_pid);
}

Status BTreeIndex::InsertIntoParent(std::vector<PathStep>& path,
                                    std::int64_t key,
                                    PageId right_child) {
  if (path.empty()) {
    auto root_guard_res = bpm_->NewPage(PageType::kBTreeInternal);
    if (!root_guard_res.ok()) return Status(root_guard_res.error());
    const PageId new_root_pid = root_guard_res.value().Id();
    root_guard_res.value().Drop();

    InternalNode new_root;
    new_root.max_keys = InternalMaxKeys();
    new_root.leftmost_child = root_page_id_;
    new_root.entries.emplace_back(key, right_child);
    if (const Status s = WriteInternal(new_root_pid, new_root); !s.ok()) return s;
    root_page_id_ = new_root_pid;
    return Status::Ok();
  }

  const PathStep parent_step = path.back();
  path.pop_back();

  auto parent_res = ReadInternal(parent_step.page_id);
  if (!parent_res.ok()) return Status(parent_res.error());
  InternalNode parent = std::move(parent_res.value());

  parent.entries.insert(parent.entries.begin() + static_cast<std::ptrdiff_t>(parent_step.child_index),
                        std::make_pair(key, right_child));

  if (parent.entries.size() <= parent.max_keys) {
    return WriteInternal(parent_step.page_id, parent);
  }

  auto right_guard_res = bpm_->NewPage(PageType::kBTreeInternal);
  if (!right_guard_res.ok()) return Status(right_guard_res.error());
  const PageId right_pid = right_guard_res.value().Id();
  right_guard_res.value().Drop();

  const std::size_t mid = parent.entries.size() / 2;
  const std::int64_t promoted_key = parent.entries[mid].first;

  InternalNode right_node;
  right_node.max_keys = parent.max_keys;
  right_node.leftmost_child = parent.entries[mid].second;
  right_node.entries.assign(parent.entries.begin() + static_cast<std::ptrdiff_t>(mid + 1),
                            parent.entries.end());

  parent.entries.resize(mid);

  if (const Status s = WriteInternal(parent_step.page_id, parent); !s.ok()) return s;
  if (const Status s = WriteInternal(right_pid, right_node); !s.ok()) return s;

  return InsertIntoParent(path, promoted_key, right_pid);
}

Status BTreeIndex::Remove(std::int64_t key) {
  std::vector<PathStep> path;
  const auto leaf_pid_res = FindLeafPath(key, &path);
  if (!leaf_pid_res.ok()) return Status(leaf_pid_res.error());
  const PageId leaf_pid = leaf_pid_res.value();

  auto leaf_res = ReadLeaf(leaf_pid);
  if (!leaf_res.ok()) return Status(leaf_res.error());
  LeafNode leaf = std::move(leaf_res.value());

  const auto it = std::lower_bound(
      leaf.entries.begin(), leaf.entries.end(), key,
      [](const LeafEntry& e, std::int64_t k) { return e.key < k; });
  if (it == leaf.entries.end() || it->key != key) {
    return Status::Err(ErrorCode::kNotFound, "key not found in B+ tree");
  }
  leaf.entries.erase(it);

  const std::size_t min_keys = leaf.max_keys / 2;
  if (path.empty() || leaf.entries.size() >= min_keys) {
    return WriteLeaf(leaf_pid, leaf);
  }

  const PathStep parent_step = path.back();
  auto parent_res = ReadInternal(parent_step.page_id);
  if (!parent_res.ok()) return Status(parent_res.error());
  InternalNode parent = std::move(parent_res.value());

  const std::size_t cidx = parent_step.child_index;

  if (cidx > 0) {
    const PageId left_pid = (cidx == 1) ? parent.leftmost_child : parent.entries[cidx - 2].second;
    auto left_res = ReadLeaf(left_pid);
    if (!left_res.ok()) return Status(left_res.error());
    LeafNode left = std::move(left_res.value());
    if (left.entries.size() > min_keys) {
      leaf.entries.insert(leaf.entries.begin(), left.entries.back());
      left.entries.pop_back();
      parent.entries[cidx - 1].first = leaf.entries.front().key;
      if (const Status s = WriteLeaf(left_pid, left); !s.ok()) return s;
      if (const Status s = WriteLeaf(leaf_pid, leaf); !s.ok()) return s;
      return WriteInternal(parent_step.page_id, parent);
    }
  }

  if (cidx < parent.entries.size()) {
    const PageId right_pid = parent.entries[cidx].second;
    auto right_res = ReadLeaf(right_pid);
    if (!right_res.ok()) return Status(right_res.error());
    LeafNode right = std::move(right_res.value());
    if (right.entries.size() > min_keys) {
      leaf.entries.push_back(right.entries.front());
      right.entries.erase(right.entries.begin());
      parent.entries[cidx].first = right.entries.front().key;
      if (const Status s = WriteLeaf(leaf_pid, leaf); !s.ok()) return s;
      if (const Status s = WriteLeaf(right_pid, right); !s.ok()) return s;
      return WriteInternal(parent_step.page_id, parent);
    }
  }

  if (cidx > 0) {
    const PageId left_pid = (cidx == 1) ? parent.leftmost_child : parent.entries[cidx - 2].second;
    auto left_res = ReadLeaf(left_pid);
    if (!left_res.ok()) return Status(left_res.error());
    LeafNode left = std::move(left_res.value());

    left.entries.insert(left.entries.end(), leaf.entries.begin(), leaf.entries.end());
    left.next_leaf = leaf.next_leaf;
    if (const Status s = WriteLeaf(left_pid, left); !s.ok()) return s;
    if (const Status s = bpm_->DeletePage(leaf_pid); !s.ok()) return s;

    parent.entries.erase(parent.entries.begin() + static_cast<std::ptrdiff_t>(cidx - 1));
    if (const Status s = WriteInternal(parent_step.page_id, parent); !s.ok()) return s;
  } else {
    const PageId right_pid = parent.entries[0].second;
    auto right_res = ReadLeaf(right_pid);
    if (!right_res.ok()) return Status(right_res.error());
    LeafNode right = std::move(right_res.value());

    leaf.entries.insert(leaf.entries.end(), right.entries.begin(), right.entries.end());
    leaf.next_leaf = right.next_leaf;
    if (const Status s = WriteLeaf(leaf_pid, leaf); !s.ok()) return s;
    if (const Status s = bpm_->DeletePage(right_pid); !s.ok()) return s;

    parent.entries.erase(parent.entries.begin());
    if (const Status s = WriteInternal(parent_step.page_id, parent); !s.ok()) return s;
  }

  return HandleInternalUnderflow(path);
}

Status BTreeIndex::HandleInternalUnderflow(std::vector<PathStep>& path) {
  if (path.empty()) {
    return Status::Ok();
  }
  const PathStep cur_step = path.back();
  path.pop_back();

  auto cur_res = ReadInternal(cur_step.page_id);
  if (!cur_res.ok()) return Status(cur_res.error());
  InternalNode cur = std::move(cur_res.value());

  if (path.empty()) {
    if (cur.entries.empty()) {
      const PageId new_root = cur.leftmost_child;
      if (const Status s = bpm_->DeletePage(cur_step.page_id); !s.ok()) return s;
      root_page_id_ = new_root;
    }
    return Status::Ok();
  }

  const std::size_t min_keys = cur.max_keys / 2;
  if (cur.entries.size() >= min_keys) {
    return Status::Ok();
  }

  const PathStep parent_step = path.back();
  auto parent_res = ReadInternal(parent_step.page_id);
  if (!parent_res.ok()) return Status(parent_res.error());
  InternalNode parent = std::move(parent_res.value());
  const std::size_t cidx = parent_step.child_index;

  if (cidx > 0) {
    const PageId left_pid = (cidx == 1) ? parent.leftmost_child : parent.entries[cidx - 2].second;
    auto left_res = ReadInternal(left_pid);
    if (!left_res.ok()) return Status(left_res.error());
    InternalNode left = std::move(left_res.value());

    if (left.entries.size() > min_keys) {
      cur.entries.insert(cur.entries.begin(),
                         std::make_pair(parent.entries[cidx - 1].first, cur.leftmost_child));
      cur.leftmost_child = left.entries.back().second;
      parent.entries[cidx - 1].first = left.entries.back().first;
      left.entries.pop_back();

      if (const Status s = WriteInternal(left_pid, left); !s.ok()) return s;
      if (const Status s = WriteInternal(cur_step.page_id, cur); !s.ok()) return s;
      return WriteInternal(parent_step.page_id, parent);
    }
  }

  if (cidx < parent.entries.size()) {
    const PageId right_pid = parent.entries[cidx].second;
    auto right_res = ReadInternal(right_pid);
    if (!right_res.ok()) return Status(right_res.error());
    InternalNode right = std::move(right_res.value());

    if (right.entries.size() > min_keys) {
      cur.entries.emplace_back(parent.entries[cidx].first, right.leftmost_child);
      parent.entries[cidx].first = right.entries.front().first;
      right.leftmost_child = right.entries.front().second;
      right.entries.erase(right.entries.begin());

      if (const Status s = WriteInternal(cur_step.page_id, cur); !s.ok()) return s;
      if (const Status s = WriteInternal(right_pid, right); !s.ok()) return s;
      return WriteInternal(parent_step.page_id, parent);
    }
  }

  if (cidx > 0) {
    const PageId left_pid = (cidx == 1) ? parent.leftmost_child : parent.entries[cidx - 2].second;
    auto left_res = ReadInternal(left_pid);
    if (!left_res.ok()) return Status(left_res.error());
    InternalNode left = std::move(left_res.value());

    left.entries.emplace_back(parent.entries[cidx - 1].first, cur.leftmost_child);
    left.entries.insert(left.entries.end(), cur.entries.begin(), cur.entries.end());
    if (const Status s = WriteInternal(left_pid, left); !s.ok()) return s;
    if (const Status s = bpm_->DeletePage(cur_step.page_id); !s.ok()) return s;

    parent.entries.erase(parent.entries.begin() + static_cast<std::ptrdiff_t>(cidx - 1));
    if (const Status s = WriteInternal(parent_step.page_id, parent); !s.ok()) return s;
  } else {
    const PageId right_pid = parent.entries[0].second;
    auto right_res = ReadInternal(right_pid);
    if (!right_res.ok()) return Status(right_res.error());
    InternalNode right = std::move(right_res.value());

    cur.entries.emplace_back(parent.entries[0].first, right.leftmost_child);
    cur.entries.insert(cur.entries.end(), right.entries.begin(), right.entries.end());
    if (const Status s = WriteInternal(cur_step.page_id, cur); !s.ok()) return s;
    if (const Status s = bpm_->DeletePage(right_pid); !s.ok()) return s;

    parent.entries.erase(parent.entries.begin());
    if (const Status s = WriteInternal(parent_step.page_id, parent); !s.ok()) return s;
  }

  return HandleInternalUnderflow(path);
}

Status BTreeIndex::Drop() {
  if (!root_page_id_.IsValid()) {
    return Status::Ok();
  }
  std::vector<PageId> to_delete;
  auto collect = [&](auto& self, PageId pid) -> Status {
    PageType ptype = PageType::kInvalid;
    {
      auto guard_res = bpm_->FetchPage(pid);
      if (!guard_res.ok()) return Status(guard_res.error());
      ptype = guard_res.value().GetPage().Type();
    }
    if (ptype == PageType::kBTreeInternal) {
      const auto int_res = ReadInternal(pid);
      if (!int_res.ok()) return Status(int_res.error());
      if (const Status s = self(self, int_res.value().leftmost_child); !s.ok()) return s;
      for (const auto& [_, child] : int_res.value().entries) {
        if (const Status s = self(self, child); !s.ok()) return s;
      }
    }
    to_delete.push_back(pid);
    return Status::Ok();
  };
  if (const Status s = collect(collect, root_page_id_); !s.ok()) return s;
  for (const PageId pid : to_delete) {
    if (const Status s = bpm_->DeletePage(pid); !s.ok()) return s;
  }
  root_page_id_ = PageId::Invalid();
  return Status::Ok();
}

Status BTreeIndex::VerifyInvariants() const {
  std::optional<std::size_t> leaf_depth;
  std::vector<std::int64_t> all_keys;
  PageId first_leaf = PageId::Invalid();

  auto check = [&](auto& self, PageId pid, std::size_t depth, bool is_root,
                   std::optional<std::int64_t> min_bound,
                   std::optional<std::int64_t> max_bound) -> Status {
    PageType ptype = PageType::kInvalid;
    {
      auto guard_res = bpm_->FetchPage(pid);
      if (!guard_res.ok()) return Status(guard_res.error());
      ptype = guard_res.value().GetPage().Type();
    }

    if (ptype == PageType::kBTreeLeaf) {
      if (!leaf_depth.has_value()) {
        leaf_depth = depth;
      } else if (*leaf_depth != depth) {
        return Status::Err(ErrorCode::kCorruptedData, "B+ tree leaves at unequal depths");
      }
      if (!first_leaf.IsValid()) {
        first_leaf = pid;
      }
      const auto leaf_res = ReadLeaf(pid);
      if (!leaf_res.ok()) return Status(leaf_res.error());
      const auto& leaf = leaf_res.value();

      if (!is_root && leaf.entries.size() < leaf.max_keys / 2) {
        return Status::Err(ErrorCode::kCorruptedData, "B+ tree leaf underflow");
      }
      for (std::size_t i = 0; i < leaf.entries.size(); ++i) {
        const std::int64_t k = leaf.entries[i].key;
        if (i > 0 && leaf.entries[i - 1].key >= k) {
          return Status::Err(ErrorCode::kCorruptedData, "B+ tree leaf keys not strictly sorted");
        }
        if (min_bound.has_value() && k < *min_bound) {
          return Status::Err(ErrorCode::kCorruptedData, "B+ tree leaf key < min_bound");
        }
        if (max_bound.has_value() && k >= *max_bound) {
          return Status::Err(ErrorCode::kCorruptedData, "B+ tree leaf key >= max_bound");
        }
        all_keys.push_back(k);
      }
      return Status::Ok();
    }

    if (ptype == PageType::kBTreeInternal) {
      const auto int_res = ReadInternal(pid);
      if (!int_res.ok()) return Status(int_res.error());
      const auto& node = int_res.value();

      if (!is_root && node.entries.size() < node.max_keys / 2) {
        return Status::Err(ErrorCode::kCorruptedData, "B+ tree internal node underflow");
      }
      if (is_root && node.entries.empty()) {
        return Status::Err(ErrorCode::kCorruptedData, "B+ tree internal root has 0 keys");
      }
      for (std::size_t i = 1; i < node.entries.size(); ++i) {
        if (node.entries[i - 1].first >= node.entries[i].first) {
          return Status::Err(ErrorCode::kCorruptedData, "B+ tree internal keys not sorted");
        }
      }

      if (const Status s =
              self(self, node.leftmost_child, depth + 1, false, min_bound, node.entries[0].first);
          !s.ok()) {
        return s;
      }
      for (std::size_t i = 0; i < node.entries.size(); ++i) {
        const auto next_max =
            (i + 1 < node.entries.size()) ? std::optional<std::int64_t>(node.entries[i + 1].first)
                                          : max_bound;
        if (const Status s = self(self, node.entries[i].second, depth + 1, false,
                                  node.entries[i].first, next_max);
            !s.ok()) {
          return s;
        }
      }
      return Status::Ok();
    }

    return Status::Err(ErrorCode::kCorruptedData, "unexpected PageType during B+ tree verify");
  };

  if (const Status s = check(check, root_page_id_, 0, true, std::nullopt, std::nullopt); !s.ok()) {
    return s;
  }

  std::vector<std::int64_t> chain_keys;
  PageId cur = first_leaf;
  while (cur.IsValid()) {
    const auto leaf_res = ReadLeaf(cur);
    if (!leaf_res.ok()) return Status(leaf_res.error());
    for (const auto& e : leaf_res.value().entries) {
      chain_keys.push_back(e.key);
    }
    cur = leaf_res.value().next_leaf;
  }
  if (chain_keys != all_keys) {
    return Status::Err(ErrorCode::kCorruptedData, "B+ tree leaf chain mismatch");
  }
  return Status::Ok();
}

}  // namespace reltran
