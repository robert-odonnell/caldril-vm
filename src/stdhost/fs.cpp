// File System Interface
//
// This file implements a file system abstraction for the VM runtime.
// It provides:
// - File open/close with different modes (read, write, append)
// - Binary read/write operations
// - File seeking with different origins (begin, current, end)
// - Handle-based file management (like POSIX file descriptors)

#include "stdhost/fs.h"

#include <fstream>

namespace caldril::host {

namespace {

// Convert a mode constant to std::ios openmode flags
// Mode values: 1=read, 2=write-truncate, 3=append
std::ios_base::openmode openModeFor(int32_t mode) {
  switch (mode) {
    case 1: return std::ios::in | std::ios::binary;
    case 2: return std::ios::out | std::ios::trunc | std::ios::binary;
    case 3: return std::ios::out | std::ios::app | std::ios::binary;
    default: return std::ios::openmode{};
  }
}

} // namespace

// Open a file and return a handle (>0) or 0 on failure
// Mode: 1=read, 2=write-truncate, 3=append
int32_t FileSystem::open(std::string_view path, int32_t mode) {
  const auto flags = openModeFor(mode);
  if (flags == std::ios::openmode{})
    return 0;
  auto entry = std::make_shared<FileEntry>();
  entry->mode = mode;
  entry->stream.open(std::string(path), flags);
  if (!entry->stream.is_open())
    return 0;
  return allocHandle(std::move(entry));
}

// Close an open file handle
void FileSystem::close(int32_t handle) {
  auto entry = takeEntry(handle);
  if (!entry)
    return;
  const std::lock_guard lock(entry->mutex);
  entry->stream.close();
}

// Read from a file handle into a buffer
// Returns bytes read, 0 on EOF, or -1 on error
int32_t FileSystem::read(int32_t handle, uint8_t* buffer, int32_t count) {
  auto entry = getEntry(handle);
  if (!entry || count < 0)
    return -1;
  if (count == 0)
    return 0;
  if (!buffer)
    return -1;
  const std::lock_guard lock(entry->mutex);
  entry->stream.read(reinterpret_cast<char*>(buffer),
                     static_cast<std::streamsize>(count));
  const auto got = static_cast<int32_t>(entry->stream.gcount());
  if (got > 0)
    return got;
  if (entry->stream.eof())
    return 0;
  return -1;
}

// Write to a file handle from a buffer
// Returns bytes written or -1 on error
int32_t FileSystem::write(int32_t handle, const uint8_t* buffer, int32_t count) {
  auto entry = getEntry(handle);
  if (!entry || count < 0)
    return -1;
  if (count == 0)
    return 0;
  if (!buffer)
    return -1;
  const std::lock_guard lock(entry->mutex);
  entry->stream.write(reinterpret_cast<const char*>(buffer),
                      static_cast<std::streamsize>(count));
  if (entry->stream.fail())
    return -1;
  return count;
}

// Seek within a file to a position
// Whence: 0=from start, 1=from current, 2=from end
// Returns new position or -1 on error
int32_t FileSystem::seek(int32_t handle, int32_t offset, int32_t whence) {
  auto entry = getEntry(handle);
  if (!entry)
    return -1;
  std::ios_base::seekdir dir{};
  switch (whence) {
    case 0: dir = std::ios::beg; break;
    case 1: dir = std::ios::cur; break;
    case 2: dir = std::ios::end; break;
    default: return -1;
  }
  const std::lock_guard lock(entry->mutex);
  entry->stream.clear();
  std::streampos pos = std::streampos(-1);
  if (entry->mode == 1) {
    entry->stream.seekg(offset, dir);
    pos = entry->stream.tellg();
  } else {
    entry->stream.seekp(offset, dir);
    pos = entry->stream.tellp();
  }
  if (pos == std::streampos(-1))
    return -1;
  return static_cast<int32_t>(pos);
}

// Allocate a new file handle, reusing freed handles if available
// spec: SERVICE-IO-008
int32_t FileSystem::allocHandle(std::shared_ptr<FileEntry> entry) {
  const std::lock_guard lock(filesMutex);
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (!files[i]) {
      files[i] = std::move(entry);
      return static_cast<int32_t>(i + 1);
    }
  }
  files.push_back(std::move(entry));
  return static_cast<int32_t>(files.size());
}

// Get the file entry for a handle, or null if handle is invalid
std::shared_ptr<FileSystem::FileEntry> FileSystem::getEntry(int32_t handle) {
  if (handle <= 0)
    return {};
  const auto index = static_cast<std::size_t>(handle - 1);
  const std::lock_guard lock(filesMutex);
  if (index >= files.size())
    return {};
  return files[index];
}

// Remove a file entry from the handle table while keeping it alive for close.
std::shared_ptr<FileSystem::FileEntry> FileSystem::takeEntry(int32_t handle) {
  if (handle <= 0)
    return {};
  const auto index = static_cast<std::size_t>(handle - 1);
  const std::lock_guard lock(filesMutex);
  if (index >= files.size())
    return {};
  auto entry = std::move(files[index]);
  files[index].reset();
  return entry;
}

} // namespace caldril::host
