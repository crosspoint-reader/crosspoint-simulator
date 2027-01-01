#ifdef NDEBUG
#undef NDEBUG
#endif

#include <HalStorage.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

int main() {
  const char *root = std::getenv("CROSSPOINT_SIM_SD");
  if (!root || !std::filesystem::is_directory(root) ||
      !std::filesystem::is_empty(root)) {
    std::fputs("Set CROSSPOINT_SIM_SD to an empty scratch folder\n", stderr);
    return 1;
  }
  assert(Storage.begin());
  assert(Storage.mkdir("/plugin/assets"));
  assert(Storage.writeFile("/plugin/manifest.json", "{}"));

  assert(!Storage.rmdir("/plugin"));
  assert(Storage.exists("/plugin/manifest.json") &&
         Storage.exists("/plugin/assets"));
  assert(!Storage.rmdir("/plugin/manifest.json"));
  assert(Storage.exists("/plugin/manifest.json"));
  assert(!Storage.rmdir("/missing"));

  assert(Storage.mkdir("/parent/empty"));
  assert(!Storage.rmdir("/parent") && Storage.exists("/parent/empty"));
  assert(Storage.rmdir("/parent/empty") && !Storage.exists("/parent/empty"));
  assert(Storage.rmdir("/parent") && !Storage.exists("/parent"));
  assert(Storage.mkdir("/hidden"));
  assert(Storage.writeFile("/hidden/.state", "{}"));
  assert(!Storage.rmdir("/hidden") && Storage.exists("/hidden/.state"));

  assert(Storage.writeFile("/plugin/assets/icon.bmp", "icon"));
  assert(Storage.removeDir("/plugin"));
  assert(!Storage.exists("/plugin"));
  std::puts("rmdir() removes only empty folders; removeDir() is recursive");
}
