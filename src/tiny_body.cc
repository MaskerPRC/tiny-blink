/* tiny_body.cc - response body pipe for Blink's fetch() path. See tiny_body.h */
#include "tiny_body.h"

#include <string>

#include "tiny_internal.h"
#include "third_party/WebKit/public/platform/WebDataConsumerHandle.h"
#include "third_party/WebKit/public/platform/WebTaskRunner.h"

namespace tiny {
namespace internal {

typedef blink::WebDataConsumerHandle Handle;
typedef Handle::Client Client;

BodyPipe* BodyPipe::Create() {
  BodyPipe* p = new BodyPipe;
  return p->AddRef();
}

BodyPipe::BodyPipe()
    : head_(0),
      closed_(false),
      errored_(false),
      reading_(false),
      reader_(nullptr),
      client_(nullptr),
      notify_pump_(nullptr),
      notify_pending_(false),
      handles_(0),
      abandoned_(false),
      refs_(1) {}

BodyPipe::~BodyPipe() {}

BodyPipe* BodyPipe::AddRef() {
  ++refs_;
  return this;
}

void BodyPipe::Release() {
  if (--refs_ == 0) delete this;
}

void BodyPipe::DropBuffer() {
  abandoned_ = true;
  data_.clear();
  head_ = 0;
}

/* ------------------------------------------------------------- producer */
void BodyPipe::Append(const char* data, size_t len) {
  if (closed_ || errored_ || abandoned_) return;
  data_.append(data, len);
  QueueNotify();
}

void BodyPipe::Close() {
  if (closed_ || errored_) return;
  closed_ = true;
  QueueNotify();
}

void BodyPipe::Abort() {
  if (closed_ || errored_) return;
  errored_ = true;
  QueueNotify();
}

/* ------------------------------------------------------------- consumer */
bool BodyPipe::TryLock(void* reader) {
  if (reader_) return false;
  reader_ = reader;
  return true;
}

void BodyPipe::Unlock(void* reader) {
  if (reader_ != reader) return;
  reader_ = nullptr;
  client_ = nullptr;
  notify_pending_ = false;
  notify_pump_ = nullptr;
  /* no handle and no reader: nothing can ever obtain this pipe again */
  if (handles_ == 0) DropBuffer();
}

void BodyPipe::SetClient(void* reader, void* client) {
  if (reader_ != reader) return;
  client_ = client;
}

int BodyPipe::BeginRead(const void** buffer, unsigned flags, size_t* available) {
  (void)flags;  /* M49 defines FlagNone only */
  *buffer = nullptr;
  *available = 0;
  if (reading_) return Handle::Busy;
  if (head_ < data_.size()) {
    *buffer = data_.data() + head_;
    *available = data_.size() - head_;
    reading_ = true;
    return Handle::Ok;
  }
  if (errored_) return Handle::UnexpectedError;
  if (closed_) return Handle::Done;
  return Handle::ShouldWait;
}

int BodyPipe::EndRead(size_t read_size) {
  if (!reading_) return Handle::UnexpectedError;
  reading_ = false;
  head_ += read_size;
  if (head_ >= data_.size()) {
    data_.clear();
    head_ = 0;
  }
  return Handle::Ok;
}

/* a reader appeared with a client while data (or the end) was already here */
void BodyPipe::NotifyIfReadable() { QueueNotify(); }

struct BodyNotifyTask : public blink::WebTaskRunner::Task {
  BodyPipe* pipe;
  explicit BodyNotifyTask(BodyPipe* p) : pipe(p->AddRef()) {}
  void run() override {
    pipe->notify_pending_ = false;
    if (pipe->reader_ && pipe->client_ && pipe->HasPending())
      static_cast<Client*>(pipe->client_)->didGetReadable();
    pipe->Release();
  }
};

class BodyReader : public Handle::Reader {
 public:
  BodyReader(BodyPipe* pipe, Client* client) : pipe_(pipe->AddRef()), client_(client) {
    locked_ = pipe_->TryLock(this);
    if (locked_) {
      pipe_->SetClient(this, client);
      pipe_->NotifyIfReadable();
    }
  }
  ~BodyReader() override {
    if (locked_) pipe_->Unlock(this);
    pipe_->Release();
  }
  Handle::Result beginRead(const void** buffer, Handle::Flags flags,
                          size_t* available) override {
    if (!locked_) return Handle::Busy;
    return static_cast<Handle::Result>(pipe_->BeginRead(buffer, flags, available));
  }
  Handle::Result endRead(size_t read_size) override {
    if (!locked_) return Handle::UnexpectedError;
    return static_cast<Handle::Result>(pipe_->EndRead(read_size));
  }

 private:
  BodyPipe* pipe_;
  Client* client_;
  bool locked_;
};

class BodyHandle : public Handle {
 public:
  explicit BodyHandle(BodyPipe* pipe) : pipe_(pipe->AddRef()) { ++pipe_->handles_; }
  ~BodyHandle() override {
    --pipe_->handles_;
    /* Blink dropped the handle without reading: stop buffering a body
     * nobody will fetch (images, stylesheets, the main document...) */
    if (pipe_->handles_ == 0 && !pipe_->reader_) pipe_->DropBuffer();
    pipe_->Release();
  }
  const char* debugName() const override { return "tiny::BodyHandle"; }

 protected:
  Reader* obtainReaderInternal(Client* client) override {
    /* the reader is bound to the calling thread: notifications go to its pump */
    if (pipe_->reader_ == nullptr) pipe_->notify_pump_ = CaptureCurrentPump();
    return new BodyReader(pipe_, client);
  }

 private:
  BodyPipe* pipe_;
};

void BodyPipe::QueueNotify() {
  if (!reader_ || !client_) return;
  if (!HasPending()) return;
  if (notify_pending_) return;
  if (!notify_pump_) return;  /* Blink only runs on threads that own a pump */
  notify_pending_ = true;
  PostToCapturedPumpVoid(notify_pump_, new BodyNotifyTask(this));
}

blink::WebDataConsumerHandle* NewBodyHandle(BodyPipe* pipe) {
  return new BodyHandle(pipe);
}

}  // namespace internal
}  // namespace tiny
