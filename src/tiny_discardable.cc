/* tiny_discardable.cc - allocator for Skia's decoded-image pixel memory.
 *
 * Skia allocates pixel refs through base::DiscardableMemoryAllocator
 * (skia/ext/SkDiscardableMemory_chrome.cc). Content installs one backed by the
 * browser's shared-memory pool; in a bare embed GetInstance() is null and the
 * first image decode crashes in SkDiscardableMemory::Create. tiny's pages are
 * small, so the memory is plain and never actually discarded. */
#include "base/memory/discardable_memory.h"
#include "base/memory/discardable_memory_allocator.h"
#include "base/memory/scoped_ptr.h"

#include <vector>

namespace {

class LockedMemory : public base::DiscardableMemory {
 public:
  explicit LockedMemory(size_t size) : bytes_(size) {}
  bool Lock() override { return true; }
  void Unlock() override {}
  void* data() const override {
    return const_cast<unsigned char*>(bytes_.data());
  }
  base::trace_event::MemoryAllocatorDump* CreateMemoryAllocatorDump(
      const char* name, base::trace_event::ProcessMemoryDump* pmd) const override {
    (void)name;
    (void)pmd;
    return nullptr;  /* tiny reports no memory-infra dumps */
  }

 private:
  std::vector<unsigned char> bytes_;
};

class TinyDiscardableAllocator : public base::DiscardableMemoryAllocator {
 public:
  scoped_ptr<base::DiscardableMemory> AllocateLockedDiscardableMemory(
      size_t size) override {
    return scoped_ptr<base::DiscardableMemory>(new LockedMemory(size));
  }
};

}  // namespace

namespace tiny {
namespace internal {

void InstallDiscardableAllocator() {
  static TinyDiscardableAllocator* allocator = new TinyDiscardableAllocator;
  base::DiscardableMemoryAllocator::SetInstance(allocator);
}

}  // namespace internal
}  // namespace tiny
