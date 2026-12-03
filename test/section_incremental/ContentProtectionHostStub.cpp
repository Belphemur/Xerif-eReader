// Host stand-in for the firmware-side SD binding (lib/Epub/ContentProtection.cpp):
// ordinary host books are plain. A path containing "protected" gets a fake
// decryptor for one item so encrypted-entry buffer contracts can be tested.

#include <ContentProtection.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace freeink {
namespace content {
namespace {

class HostTestDecryptor final : public ContentDecryptor {
 public:
  bool isEncrypted(const std::string& itemPath) const override { return itemPath == "encrypted/secret.css"; }

  size_t decryptedSize(const std::string& itemPath) const override { return isEncrypted(itemPath) ? 5 : 0; }

  bool decryptToSink(const std::string& itemPath, ContentChunkSink sink, void* context) override {
    if (!isEncrypted(itemPath)) return false;
    static constexpr uint8_t kPlain[] = {'h', 'e', 'l', 'l', 'o'};
    return sink(context, kPlain, 3) && sink(context, kPlain + 3, 2);
  }
};

}  // namespace

std::unique_ptr<ContentDecryptor> openProtectedBook(const std::string& epubPath, std::string&) {
  if (epubPath.find("protected") == std::string::npos) return nullptr;
  return std::make_unique<HostTestDecryptor>();
}

}  // namespace content
}  // namespace freeink
