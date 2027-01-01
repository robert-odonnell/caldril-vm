#pragma once

#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace caldril::host {

class FileSystem {
public:
  int32_t open(std::string_view path, int32_t mode);
  void close(int32_t handle);
  int32_t read(int32_t handle, uint8_t* buffer, int32_t count);
  int32_t write(int32_t handle, const uint8_t* buffer, int32_t count);
  int32_t seek(int32_t handle, int32_t offset, int32_t whence);

private:
  struct FileEntry {
    std::mutex mutex;
    std::fstream stream;
    int32_t mode = 0;
  };

  int32_t allocHandle(std::shared_ptr<FileEntry> entry);
  std::shared_ptr<FileEntry> getEntry(int32_t handle);
  std::shared_ptr<FileEntry> takeEntry(int32_t handle);

  std::mutex filesMutex;
  std::vector<std::shared_ptr<FileEntry>> files;
};

} // namespace caldril::host
