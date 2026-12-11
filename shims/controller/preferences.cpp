#include "Preferences.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <utility>

namespace {
namespace fs = std::filesystem;
fs::path root;

/* NVS identifiers become single path components even if they contain slashes. */
std::string encode(const char *name) {
  if (!name || !*name || std::strlen(name) > 15)
    return {};
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (; *name; ++name) {
    auto byte = static_cast<unsigned char>(*name);
    result += hex[byte >> 4];
    result += hex[byte & 15];
  }
  return result;
}
} // namespace

void sfemu::controller::set_preferences_root(std::filesystem::path directory) {
  root = std::move(directory);
}

bool Preferences::begin(const char *name, bool read_only) {
  const auto encoded = encode(name);
  if (!directory_.empty() || root.empty() || encoded.empty())
    return false;
  const auto path = root / encoded;
  std::error_code error;
  if (!read_only)
    fs::create_directories(path, error);
  if (error || !fs::is_directory(path, error))
    return false;
  directory_ = path;
  read_only_ = read_only;
  return true;
}

void Preferences::end() { directory_.clear(); }

std::filesystem::path Preferences::entry(const char *key) const {
  const auto encoded = encode(key);
  return directory_.empty() || encoded.empty() ? fs::path{} : directory_ / encoded;
}

size_t Preferences::getBytesLength(const char *key) const {
  std::error_code error;
  const auto size = fs::file_size(entry(key), error);
  return error || size > std::numeric_limits<size_t>::max() ? 0 : static_cast<size_t>(size);
}

size_t Preferences::getBytes(const char *key, void *data, size_t capacity) const {
  if (!data)
    return 0;
  // Open once, so a concurrent atomic replacement cannot race the size check.
  std::ifstream input(entry(key), std::ios::binary | std::ios::ate);
  const auto size = input.tellg();
  if (size <= 0 || static_cast<uintmax_t>(size) > capacity)
    return 0;
  input.seekg(0);
  return input.read(static_cast<char *>(data), size) ? static_cast<size_t>(size) : 0;
}

size_t Preferences::putBytes(const char *key, const void *data, size_t size) {
  const auto path = entry(key);
  if (read_only_ || path.empty() || !data || !size)
    return 0;
  std::string temporary = (directory_ / ".write-XXXXXX").string();
  int fd = mkstemp(temporary.data());
  if (fd < 0)
    return 0;
  FILE *output = fdopen(fd, "wb");
  bool written = false;
  if (output) {
    written = fwrite(data, 1, size, output) == size;
    written = fclose(output) == 0 && written;
  } else {
    close(fd);
  }
  std::error_code error;
  if (written) {
    fs::rename(temporary, path, error);
    if (!error)
      return size;
  }
  fs::remove(temporary, error);
  return 0;
}

bool Preferences::isKey(const char *key) const {
  std::error_code error;
  return fs::is_regular_file(entry(key), error);
}

bool Preferences::remove(const char *key) {
  const auto path = entry(key);
  std::error_code error;
  return !read_only_ && fs::is_regular_file(path, error) && fs::remove(path, error);
}
