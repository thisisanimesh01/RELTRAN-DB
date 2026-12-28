#pragma once

#include "reltran/error.hpp"
#include "reltran/types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace reltran {

/// RAII wrapper for a persistent OS file descriptor with offset-based I/O.
/// Write operations issue buffered OS writes; callers must invoke Sync() for
/// device-level synchronization. Does not provide transaction durability.
class FileHandle {
 public:
  FileHandle() noexcept = default;
  ~FileHandle();

  FileHandle(const FileHandle&) = delete;
  FileHandle& operator=(const FileHandle&) = delete;

  FileHandle(FileHandle&& other) noexcept;
  FileHandle& operator=(FileHandle&& other) noexcept;

  /// Creates a new file. If truncate is false, fails with kAlreadyExists when the file exists.
  [[nodiscard]] static Result<FileHandle> Create(const std::filesystem::path& path,
                                                 bool truncate = false);

  /// Opens an existing file. Fails with kNotFound when the file does not exist.
  [[nodiscard]] static Result<FileHandle> Open(const std::filesystem::path& path,
                                               bool read_only = false);

  [[nodiscard]] bool IsOpen() const noexcept { return fd_ >= 0; }
  [[nodiscard]] bool IsReadOnly() const noexcept { return read_only_; }

  Status Close();
  [[nodiscard]] Result<std::uint64_t> Size() const;

  /// Reads up to out.size() bytes at offset, handling EINTR and partial reads.
  [[nodiscard]] Result<std::size_t> ReadAt(FileOffset offset, std::span<std::byte> out) const;

  /// Reads exactly out.size() bytes at offset; returns kOutOfRange on unexpected EOF.
  Status ReadExact(FileOffset offset, std::span<std::byte> out) const;

  /// Writes all bytes in data at offset, handling EINTR and partial writes.
  Status WriteExact(FileOffset offset, std::span<const std::byte> data);

  /// Flushes OS file buffers to the underlying storage device.
  Status Sync();

  /// Resizes the file to new_size bytes.
  Status Truncate(std::uint64_t new_size);

  /// Acquires a non-blocking exclusive advisory lock (flock) on this open file.
  Status TryLockExclusive();

  /// Synchronizes the parent directory of file_path where supported by the OS/filesystem.
  static Status SyncParentDirectory(const std::filesystem::path& file_path);

 private:
  FileHandle(int fd, bool read_only) noexcept : fd_(fd), read_only_(read_only) {}

  int fd_{-1};
  bool read_only_{false};
};

}  // namespace reltran
