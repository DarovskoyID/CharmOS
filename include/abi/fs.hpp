#pragma once
// Файлы и каталоги, syscall ABI v1.3. Нормативный документ — docs/abi/fs.md.

#include <stddef.h>
#include <stdint.h>

namespace abi::fs {

// §4: флаги fs_open.
inline constexpr uint64_t kOpenWrite = 1u << 0;
inline constexpr uint64_t kOpenCreate = 1u << 1;
inline constexpr uint64_t kOpenExclusive = 1u << 2;
inline constexpr uint64_t kOpenTruncate = 1u << 3;
inline constexpr uint64_t kOpenDirectory = 1u << 4;
inline constexpr uint64_t kOpenAll = 0x1f;

inline constexpr uint64_t kMaxPath = 4096;
inline constexpr uint64_t kMaxComponent = 255;
inline constexpr uint64_t kMaxTransfer = 1u << 20;  // file_read/file_write за вызов

// v1.26 FileLock request: ABI-compatible with the supported fields of POSIX
// struct flock on x86-64. Only whole-file SEEK_SET locks are implemented.
struct FileLockRequest {
  int16_t type;
  int16_t whence;
  uint32_t reserved;
  int64_t start;
  int64_t length;
  int32_t pid;
  uint32_t reserved2;
};
static_assert(sizeof(FileLockRequest) == 32);
static_assert(offsetof(FileLockRequest, start) == 8);
static_assert(offsetof(FileLockRequest, pid) == 24);
inline constexpr int16_t kLockRead = 0;
inline constexpr int16_t kLockWrite = 1;
inline constexpr int16_t kLockUnlock = 2;
inline constexpr int16_t kSeekSet = 0;

inline constexpr uint32_t kTypeFile = 1;
inline constexpr uint32_t kTypeDirectory = 2;

// §4.1
struct Stat {
  uint64_t size;
  uint32_t type;
  uint32_t reserved;
  uint64_t mtime_ns;
  uint64_t reserved2;
};
static_assert(sizeof(Stat) == 32);
static_assert(offsetof(Stat, type) == 8);
static_assert(offsetof(Stat, mtime_ns) == 16);

// §4.3: сведения о корневой ФС, fs_volume_stat (ABI v1.25).
struct VolumeInfo {
  uint64_t block_size;
  uint64_t total_blocks;
  uint64_t free_blocks;
  uint64_t total_inodes;
  uint64_t free_inodes;
  uint64_t flags;
};
static_assert(sizeof(VolumeInfo) == 48);
inline constexpr uint64_t kVolumeReadOnly = 1;

// §4.2: заголовок записи dir_read, за ним имя; запись выровнена на 8.
struct DirEntryHeader {
  uint16_t record_len;
  uint8_t type;
  uint8_t name_len;
};
static_assert(sizeof(DirEntryHeader) == 4);

}  // namespace abi::fs
