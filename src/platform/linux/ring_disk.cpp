// The ring's file on Linux: space reserved with fallocate, written past the page cache with O_DIRECT, and without a name from the
// start, so it is gone with the process however that ends.
#include "../../engine/ring_disk.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "../../shared/fs.h"
#include "../../shared/log.h"

namespace bx {
namespace {

constexpr int64_t kSliceBytes = 1024 * 1024;  // a cancel is looked for between these

struct Filesystem {
  unsigned long type;
  const char* name;
  bool network;
};

// Magic numbers linux/magic.h does not carry on every distribution are written out.
constexpr Filesystem kFilesystems[] = {
    {EXT4_SUPER_MAGIC, "ext4", false},  {0x58465342, "XFS", false},     {BTRFS_SUPER_MAGIC, "Btrfs", false},
    {F2FS_SUPER_MAGIC, "F2FS", false},  {0xCA451A4E, "bcachefs", false}, {TMPFS_MAGIC, "tmpfs", false},
    {0x2FC12FC1, "ZFS", false},         {0x7366746E, "NTFS", false},    {0x4D44, "FAT32", false},
    {0x2011BAB0, "exFAT", false},       {OVERLAYFS_SUPER_MAGIC, "overlay", false}, {0x65735546, "FUSE", false},
    {NFS_SUPER_MAGIC, "NFS", true},     {0xFF534D42, "CIFS", true},     {0xFE534D42, "SMB", true},
    {0x01021997, "9p", true},           {0x00C36400, "Ceph", true},
};

// A folder that may not exist yet is judged by its nearest parent that does.
std::string existing_ancestor(std::string folder) {
  while (!folder.empty() && !fs::exists(folder)) {
    const size_t slash = folder.find_last_of('/');
    if (slash == std::string::npos) return std::string();
    folder.resize(slash);
  }
  return folder.empty() ? std::string("/") : folder;
}

SpillFolderFacts facts_for(const std::string& folder) {
  SpillFolderFacts facts;
  const std::string probe = existing_ancestor(folder);
  struct statfs volume;
  if (probe.empty() || ::statfs(probe.c_str(), &volume) != 0) return facts;
  const unsigned long type = static_cast<unsigned long>(volume.f_type) & 0xFFFFFFFFul;
  for (const Filesystem& known : kFilesystems) {
    if (known.type != type) continue;
    facts.filesystem = known.name;
    facts.network = known.network;
  }
  facts.cloud_synced = path_in_cloud_sync(folder, {});
  facts.free_bytes = fs::free_bytes(probe);
  const int directory = ::open(probe.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  int flags = 0;
  if (directory >= 0) {
    // Btrfs stores a file marked "no copy on write" uncompressed, and `open` marks ours; an encrypted folder has no way out.
    if (::ioctl(directory, FS_IOC_GETFLAGS, &flags) == 0) facts.compressed_or_encrypted = (flags & FS_ENCRYPT_FL) != 0;
    ::close(directory);
  }
  return facts;
}

bool process_runs(uint32_t pid) { return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM; }

}  // namespace

uint8_t* alloc_aligned_block() {
  void* block = ::mmap(nullptr, static_cast<size_t>(kSpillBlockBytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return block == MAP_FAILED ? nullptr : static_cast<uint8_t*>(block);
}

void free_aligned_block(uint8_t* block) {
  if (block) ::munmap(block, static_cast<size_t>(kSpillBlockBytes));
}

// The ring file itself never outlives its engine here, so only the parts of a save can be left behind.
void remove_stale_ring_files(const std::string& folder) {
  std::vector<fs::Entry> entries;
  fs::list(folder, entries);
  for (const fs::Entry& entry : entries) {
    const uint32_t pid = entry.dir ? 0 : save_part_pid(entry.name);
    if (pid == 0 || process_runs(pid)) continue;
    if (fs::remove_file(folder + "/" + entry.name)) BX_LOG_INFO("removed a part of a save left by an engine that did not close: %s", entry.name.c_str());
  }
}

SpillPlacement place_spill_file(const std::string& clips_dir, const std::string& data_root, int64_t needed_bytes, uint32_t pid) {
  SpillPlacement placement;
  const std::string candidates[2] = {clips_dir.empty() ? std::string() : clips_dir + "/.buffrx", data_root.empty() ? std::string() : data_root + "/ring"};
  for (const std::string& folder : candidates) {
    if (folder.empty()) continue;
    std::string problem = spill_folder_problem(facts_for(folder), needed_bytes);
    if (problem.empty() && !fs::make_dirs(folder)) problem = "the folder could not be made";
    if (!problem.empty()) {
      placement.problem += (placement.problem.empty() ? "" : "; ") + folder + ": " + problem;
      continue;
    }
    remove_stale_ring_files(folder);
    placement.path = folder + "/replay-" + std::to_string(pid) + ".ring";
    placement.problem.clear();
    return placement;
  }
  return placement;
}

bool RingFile::open(const std::string& path, int64_t bytes, std::string& error) {
  close();
  written_ = 0;  // a RingFile is made for one ring start: a cancel that came before this open stays
  if (bytes <= 0 || bytes % kSpillBlockBytes != 0) {
    error = "the ring file is not a whole number of blocks long";
    return false;
  }
  const size_t slash = path.find_last_of('/');
  const std::string folder = slash == std::string::npos ? std::string(".") : path.substr(0, slash);
  // Prefer O_TMPFILE + O_DIRECT (nameless, bypasses page cache). Filesystems like ZFS, tmpfs, FUSE, ntfs-3g,
  // exFAT and overlayfs may reject O_DIRECT with EINVAL or O_TMPFILE with EOPNOTSUPP/EISDIR: fall back cleanly.
  int file = ::open(folder.c_str(), O_TMPFILE | O_RDWR | O_DIRECT | O_CLOEXEC, 0600);
  if (file < 0 && errno == EINVAL) {
    file = ::open(folder.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
  }
  if (file < 0 && (errno == EOPNOTSUPP || errno == EISDIR || errno == EINVAL)) {
    // A filesystem without nameless files: take the name and drop it at once.
    file = ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_DIRECT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0 && errno == EINVAL) {
      file = ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    }
    if (file >= 0) ::unlink(path.c_str());
  }
  if (file < 0) {
    error = std::string("the ring file could not be created (") + ::strerror(errno) + ")";
    return false;
  }
  // Btrfs would write every pass over the ring to a new place and compress it. Only an empty file takes the flag; others ignore it.
  int flags = 0;
  if (::ioctl(file, FS_IOC_GETFLAGS, &flags) == 0) {
    flags |= FS_NOCOW_FL;
    ::ioctl(file, FS_IOC_SETFLAGS, &flags);
  }
  // The space is taken now and nothing is written; filesystems without fallocate (ZFS, exFAT, ntfs-3g, FUSE) size with ftruncate.
  if (::fallocate(file, 0, 0, static_cast<off_t>(bytes)) != 0) {
    const int code = errno;
    if ((code != EOPNOTSUPP && code != ENOSYS) || ::ftruncate(file, static_cast<off_t>(bytes)) != 0) {
      const int final_code = (code == EOPNOTSUPP || code == ENOSYS) ? errno : code;
      ::close(file);
      error = final_code == ENOSPC || final_code == EDQUOT
                  ? "the disk is full"
                  : std::string("the ring file could not be reserved (") + ::strerror(final_code) + ")";
      return false;
    }
  }
  file_ = file;
  size_ = bytes;
  return true;
}

// shortcut: a call the disk never answers holds its thread until the kernel gives up on the disk; use io_uring if that is ever seen.
bool RingFile::transfer(bool write, int64_t logical_offset, uint8_t* buffer) {
  if (file_ < 0 || size_ <= 0) return false;
  const int64_t physical = logical_offset % size_;
  for (int64_t done = 0; done < kSpillBlockBytes;) {
    if (cancelled_) return false;
    const size_t want = static_cast<size_t>(std::min<int64_t>(kSliceBytes, kSpillBlockBytes - done));
    const ssize_t moved = write ? ::pwrite(file_, buffer + done, want, static_cast<off_t>(physical + done))
                                : ::pread(file_, buffer + done, want, static_cast<off_t>(physical + done));
    if (moved < 0 && errno == EINTR) continue;
    if (moved <= 0) return false;
    done += moved;
    if (write) written_ += moved;
  }
  if (write) {
    const int open_flags = ::fcntl(file_, F_GETFL);
    if (open_flags >= 0 && (open_flags & O_DIRECT) == 0) {
      ::posix_fadvise(file_, static_cast<off_t>(physical), static_cast<off_t>(kSpillBlockBytes), POSIX_FADV_DONTNEED);
    }
  }
  return true;
}

bool RingFile::write_block(int64_t logical_offset, const uint8_t* data) { return transfer(true, logical_offset, const_cast<uint8_t*>(data)); }

bool RingFile::read_block(int64_t logical_offset, uint8_t* destination) { return transfer(false, logical_offset, destination); }

void RingFile::cancel() { cancelled_ = true; }

void RingFile::close() {
  if (file_ >= 0) ::close(file_);
  file_ = -1;
  size_ = 0;
}

}  // namespace bx
