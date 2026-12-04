/* In-memory blob registry behind blink::Platform::blobRegistry().
 * URL.createObjectURL(blob) null-derefs without it. The embedder's URL
 * loader serves blob: URLs through ReadBlob(). */

#include "tiny_services.h"

#include <algorithm>
#include <map>
#include <string>

#include "base/files/file_util.h"
#include "third_party/WebKit/public/platform/WebBlobData.h"
#include "third_party/WebKit/public/platform/WebBlobRegistry.h"
#include "third_party/WebKit/public/platform/WebString.h"
#include "third_party/WebKit/public/platform/WebThreadSafeData.h"
#include "third_party/WebKit/public/platform/WebURL.h"

namespace tiny {
namespace services {

namespace {

struct Blob {
  std::string content_type;
  std::string data;
};

typedef std::map<std::string, Blob> BlobMap;
typedef std::map<std::string, std::string> UrlMap;

/* [offset, offset + length) of a byte range; length < 0 means "to the end" */
void AppendRange(std::string* dst, const std::string& src, long long offset,
                 long long length) {
  if (offset < 0 || static_cast<size_t>(offset) >= src.size()) return;
  size_t n = length < 0 ? std::string::npos
                        : std::min<size_t>(static_cast<size_t>(length),
                                           src.size() - static_cast<size_t>(offset));
  dst->append(src, static_cast<size_t>(offset), n);
}

void AppendFileRange(std::string* dst, const std::string& path,
                     long long offset, long long length) {
  std::string content;
  if (base::ReadFileToString(base::FilePath::FromUTF8Unsafe(path), &content))
    AppendRange(dst, content, offset, length);
}

class RegistryImpl;

class BuilderImpl : public blink::WebBlobRegistry::Builder {
 public:
  BuilderImpl(RegistryImpl* registry, const std::string& uuid,
              const std::string& content_type)
      : registry_(registry), uuid_(uuid) {
    blob_.content_type = content_type;
  }
  void appendData(const blink::WebThreadSafeData& data) override {
    blob_.data.append(data.data(), data.size());
  }
  void appendFile(const blink::WebString& path, uint64_t offset,
                  uint64_t length, double) override {
    AppendFileRange(&blob_.data, path.utf8(), static_cast<long long>(offset),
                    length == 0xFFFFFFFFFFFFFFFFull ? -1 : static_cast<long long>(length));
  }
  void appendBlob(const blink::WebString& uuid, uint64_t offset,
                  uint64_t length) override;
  void appendFileSystemURL(const blink::WebURL&, uint64_t, uint64_t,
                           double) override {}
  void build() override;

 private:
  RegistryImpl* registry_;
  std::string uuid_;
  Blob blob_;
};

class RegistryImpl : public blink::WebBlobRegistry {
 public:
  void registerBlobData(const blink::WebString& uuid,
                        const blink::WebBlobData& data) override {
    Blob b;
    b.content_type = data.contentType().utf8();
    for (size_t i = 0, n = data.itemCount(); i < n; ++i) {
      blink::WebBlobData::Item item;
      if (!data.itemAt(i, item)) continue;
      if (!item.filePath.isEmpty()) {
        AppendFileRange(&b.data, item.filePath.utf8(), item.offset, item.length);
      } else if (!item.blobUUID.isEmpty()) {
        AppendBlobRange(&b.data, item.blobUUID.utf8(), item.offset, item.length);
      } else if (item.data.size()) {
        b.data.append(item.data.data(), item.data.size());
      }
    }
    blobs_[uuid.utf8()] = b;
  }

  blink::WebBlobRegistry::Builder* createBuilder(
      const blink::WebString& uuid, const blink::WebString& content_type) override {
    return new BuilderImpl(this, uuid.utf8(), content_type.utf8());
  }

  /* Blink drops the ref when its last BlobDataHandle goes away; keep the
   * bytes while a public URL still points at them. */
  void removeBlobDataRef(const blink::WebString& uuid) override {
    const std::string id = uuid.utf8();
    for (UrlMap::const_iterator it = urls_.begin(); it != urls_.end(); ++it)
      if (it->second == id) return;
    blobs_.erase(id);
  }

  void registerPublicBlobURL(const blink::WebURL& url,
                             const blink::WebString& uuid) override {
    urls_[url.string().utf8()] = uuid.utf8();
  }

  void revokePublicBlobURL(const blink::WebURL& url) override {
    urls_.erase(url.string().utf8());
  }

  /* ---- media streams (MediaRecorder / MSE): accumulate into a blob ---- */
  void registerStreamURL(const blink::WebURL& url,
                         const blink::WebString& content_type) override {
    const std::string key = url.string().utf8();
    const std::string id = "stream:" + key;
    blobs_[id].content_type = content_type.utf8();
    urls_[key] = id;
  }
  void registerStreamURL(const blink::WebURL& url,
                         const blink::WebURL& src) override {
    UrlMap::const_iterator it = urls_.find(src.string().utf8());
    if (it != urls_.end()) urls_[url.string().utf8()] = it->second;
  }
  void addDataToStream(const blink::WebURL& url, const char* data,
                       size_t length) override {
    UrlMap::const_iterator it = urls_.find(url.string().utf8());
    if (it != urls_.end()) blobs_[it->second].data.append(data, length);
  }
  void flushStream(const blink::WebURL&) override {}
  void finalizeStream(const blink::WebURL&) override {}
  void abortStream(const blink::WebURL& url) override {
    UrlMap::iterator it = urls_.find(url.string().utf8());
    if (it != urls_.end()) {
      blobs_.erase(it->second);
      urls_.erase(it);
    }
  }
  void unregisterStreamURL(const blink::WebURL& url) override {
    abortStream(url);
  }

  bool Read(const std::string& url, std::string* content_type,
            std::string* data) const {
    UrlMap::const_iterator it = urls_.find(url);
    if (it == urls_.end()) return false;
    BlobMap::const_iterator b = blobs_.find(it->second);
    if (b == blobs_.end()) return false;
    *content_type = b->second.content_type;
    *data = b->second.data;
    return true;
  }

  void Finish(const std::string& uuid, const Blob& blob) { blobs_[uuid] = blob; }

  void AppendBlobRange(std::string* dst, const std::string& uuid,
                       long long offset, long long length) const {
    BlobMap::const_iterator it = blobs_.find(uuid);
    if (it != blobs_.end()) AppendRange(dst, it->second.data, offset, length);
  }

 private:
  BlobMap blobs_;
  UrlMap urls_;
};

void BuilderImpl::appendBlob(const blink::WebString& uuid, uint64_t offset,
                             uint64_t length) {
  registry_->AppendBlobRange(&blob_.data, uuid.utf8(),
                             static_cast<long long>(offset),
                             length == 0xFFFFFFFFFFFFFFFFull ? -1 : static_cast<long long>(length));
}

void BuilderImpl::build() {
  registry_->Finish(uuid_, blob_);
  delete this;
}

RegistryImpl* g_registry = nullptr;

}  // namespace

blink::WebBlobRegistry* BlobRegistry() {
  if (!g_registry) g_registry = new RegistryImpl();
  return g_registry;
}

bool ReadBlob(const std::string& url, std::string* content_type,
              std::string* data) {
  return g_registry && g_registry->Read(url, content_type, data);
}

}  // namespace services
}  // namespace tiny
