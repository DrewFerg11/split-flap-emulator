#ifndef SFEMU_CONTROLLER_PREFERENCES_H
#define SFEMU_CONTROLLER_PREFERENCES_H

#include <cstddef>
#include <filesystem>

namespace sfemu::controller {
void set_preferences_root(std::filesystem::path root);
}

class Preferences {
public:
  bool begin(const char *name, bool read_only = false);
  void end();
  size_t getBytesLength(const char *key) const;
  size_t getBytes(const char *key, void *data, size_t capacity) const;
  size_t putBytes(const char *key, const void *data, size_t size);
  bool isKey(const char *key) const;
  bool remove(const char *key);

private:
  std::filesystem::path entry(const char *key) const;
  std::filesystem::path directory_;
  bool read_only_ = true;
};

#endif
