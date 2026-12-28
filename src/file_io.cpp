#include "reltran/file_io.hpp"

#include "reltran/checked_math.hpp"
#include "reltran/config.hpp"

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace reltran {

namespace {

ErrorCode MapErrno(int err) noexcept {
  switch (err) {
    case ENOENT:
      return ErrorCode::kNotFound;
    case EEXIST:
      return ErrorCode::kAlreadyExists;
    case EINVAL:
      return ErrorCode::kInvalidArgument;
    case ENOSPC:
      return ErrorCode::kResourceExhausted;
    default:
      return ErrorCode::kIoError;
  }
}

Status MakeErrnoStatus(int err, const char* context) {
  return Status::Err(MapErrno(err), context, err);
}

}  // namespace

FileHandle::~FileHandle() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

FileHandle::FileHandle(FileHandle&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), read_only_(std::exchange(other.read_only_, false)) {}

FileHandle& FileHandle::operator=(FileHandle&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = std::exchange(other.fd_, -1);
    read_only_ = std::exchange(other.read_only_, false);
  }
  return *this;
}

Result<FileHandle> FileHandle::Create(const std::filesystem::path& path, bool truncate) {
  if (const Status s = ValidatePath(path); !s.ok()) {
    return s.error();
  }
  const int flags =
      O_CREAT | O_RDWR | (truncate ? O_TRUNC : O_EXCL) | O_CLOEXEC;
  const int fd = ::open(path.c_str(), flags, 0644);
  if (fd < 0) {
    return Error(MapErrno(errno), "failed to create file", errno);
  }
  return FileHandle(fd, false);
}

Result<FileHandle> FileHandle::Open(const std::filesystem::path& path, bool read_only) {
  if (const Status s = ValidatePath(path); !s.ok()) {
    return s.error();
  }
  const int flags = (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC;
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0) {
    return Error(MapErrno(errno), "failed to open file", errno);
  }
  return FileHandle(fd, read_only);
}

Status FileHandle::Close() {
  if (fd_ < 0) {
    return Status::Ok();
  }
  (void)::flock(fd_, LOCK_UN);
  const int fd = std::exchange(fd_, -1);
  if (::close(fd) != 0) {
    return MakeErrnoStatus(errno, "failed to close file");
  }
  return Status::Ok();
}

Status FileHandle::TryLockExclusive() {
  if (fd_ < 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "file is not open");
  }
  while (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EINTR) continue;
    if (errno == EWOULDBLOCK || errno == EAGAIN) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "database file is already locked by another open handle or process");
    }
    if (errno == ENOTSUP || errno == EINVAL) {
      return Status::Ok();
    }
    return MakeErrnoStatus(errno, "flock(LOCK_EX | LOCK_NB) failed");
  }
  return Status::Ok();
}

Result<std::uint64_t> FileHandle::Size() const {
  if (fd_ < 0) {
    return Result<std::uint64_t>::Err(ErrorCode::kInvalidArgument, "file is not open");
  }
  struct stat st {};
  if (::fstat(fd_, &st) != 0) {
    return Error(MapErrno(errno), "fstat failed", errno);
  }
  if (st.st_size < 0) {
    return Result<std::uint64_t>::Err(ErrorCode::kIoError, "negative file size reported");
  }
  return static_cast<std::uint64_t>(st.st_size);
}

Result<std::size_t> FileHandle::ReadAt(FileOffset offset, std::span<std::byte> out) const {
  if (fd_ < 0) {
    return Result<std::size_t>::Err(ErrorCode::kInvalidArgument, "file is not open");
  }
  if (!offset.IsValid()) {
    return Result<std::size_t>::Err(ErrorCode::kInvalidArgument, "invalid file offset");
  }
  if (out.empty()) {
    return std::size_t{0};
  }

  std::size_t total_read = 0;
  while (total_read < out.size()) {
    const auto cur_off_u64 = CheckedAdd<std::uint64_t>(offset.value(), total_read);
    if (!cur_off_u64.ok()) return cur_off_u64.error();
    const auto cur_off = CheckedCast<off_t>(cur_off_u64.value());
    if (!cur_off.ok()) return cur_off.error();

    const ssize_t n =
        ::pread(fd_, out.data() + total_read, out.size() - total_read, cur_off.value());
    if (n > 0) {
      total_read += static_cast<std::size_t>(n);
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      return Error(MapErrno(errno), "pread failed", errno);
    }
  }
  return total_read;
}

Status FileHandle::ReadExact(FileOffset offset, std::span<std::byte> out) const {
  const auto read_res = ReadAt(offset, out);
  if (!read_res.ok()) {
    return Status(read_res.error());
  }
  if (read_res.value() != out.size()) {
    return Status::Err(ErrorCode::kOutOfRange, "unexpected EOF while reading exact byte count");
  }
  return Status::Ok();
}

Status FileHandle::WriteExact(FileOffset offset, std::span<const std::byte> data) {
  if (fd_ < 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "file is not open");
  }
  if (read_only_) {
    return Status::Err(ErrorCode::kInvalidArgument, "cannot write to read-only file handle");
  }
  if (!offset.IsValid()) {
    return Status::Err(ErrorCode::kInvalidArgument, "invalid file offset");
  }
  if (data.empty()) {
    return Status::Ok();
  }

  std::size_t total_written = 0;
  while (total_written < data.size()) {
    const auto cur_off_u64 = CheckedAdd<std::uint64_t>(offset.value(), total_written);
    if (!cur_off_u64.ok()) return Status(cur_off_u64.error());
    const auto cur_off = CheckedCast<off_t>(cur_off_u64.value());
    if (!cur_off.ok()) return Status(cur_off.error());

    const ssize_t n =
        ::pwrite(fd_, data.data() + total_written, data.size() - total_written, cur_off.value());
    if (n > 0) {
      total_written += static_cast<std::size_t>(n);
    } else if (n < 0 && errno != EINTR) {
      return MakeErrnoStatus(errno, "pwrite failed");
    }
  }
  return Status::Ok();
}

Status FileHandle::Sync() {
  if (fd_ < 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "file is not open");
  }
#if defined(__APPLE__)
  if (::fcntl(fd_, F_FULLFSYNC) == 0) {
    return Status::Ok();
  }
  if (errno != ENOTSUP && errno != EINVAL) {
    return MakeErrnoStatus(errno, "fcntl(F_FULLFSYNC) failed");
  }
#endif
  while (::fsync(fd_) != 0) {
    if (errno != EINTR) {
      return MakeErrnoStatus(errno, "fsync failed");
    }
  }
  return Status::Ok();
}

Status FileHandle::SyncParentDirectory(const std::filesystem::path& file_path) {
  std::filesystem::path dir = file_path.parent_path();
  if (dir.empty()) {
    dir = ".";
  }
  const int dfd = ::open(dir.c_str(), O_RDONLY);
  if (dfd < 0) {
    if (errno == ENOTSUP || errno == EINVAL || errno == EACCES) {
      return Status::Ok();
    }
    return MakeErrnoStatus(errno, "open parent directory for sync failed");
  }
  Status res = Status::Ok();
#if defined(__APPLE__)
  if (::fcntl(dfd, F_FULLFSYNC) != 0) {
    if (errno != ENOTSUP && errno != EINVAL) {
      if (::fsync(dfd) != 0 && errno != ENOTSUP && errno != EINVAL && errno != EINTR) {
        res = MakeErrnoStatus(errno, "directory fsync failed");
      }
    }
  }
#else
  while (::fsync(dfd) != 0) {
    if (errno == EINTR) continue;
    if (errno == ENOTSUP || errno == EINVAL) break;
    res = MakeErrnoStatus(errno, "directory fsync failed");
    break;
  }
#endif
  ::close(dfd);
  return res;
}

Status FileHandle::Truncate(std::uint64_t new_size) {
  if (fd_ < 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "file is not open");
  }
  if (read_only_) {
    return Status::Err(ErrorCode::kInvalidArgument, "cannot truncate read-only file handle");
  }
  const auto off = CheckedCast<off_t>(new_size);
  if (!off.ok()) {
    return Status(off.error());
  }
  while (::ftruncate(fd_, off.value()) != 0) {
    if (errno != EINTR) {
      return MakeErrnoStatus(errno, "ftruncate failed");
    }
  }
  return Status::Ok();
}

}  // namespace reltran
