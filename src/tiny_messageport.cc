/* tiny_messageport.cc - MessageChannel / MessagePort plumbing.
 *
 * Blink asks the embedder for a connected pair of WebMessagePortChannel
 * (Platform::createMessageChannel); content routes them over IPC. tiny keeps
 * both ends in this process: each end queues what the other posts and wakes
 * the other end's client on the thread that client lives on (MessagePorts are
 * handed to SharedWorkers / DedicatedWorkers, so the two ends may live on
 * different threads). */
#include <mutex>
#include <string>
#include <vector>

#include "tiny_internal.h"
#include "third_party/WebKit/public/platform/WebMessagePortChannel.h"
#include "third_party/WebKit/public/platform/WebMessagePortChannelClient.h"
#include "third_party/WebKit/public/platform/WebString.h"
#include "third_party/WebKit/public/platform/WebTaskRunner.h"
#include "third_party/WebKit/public/platform/WebTraceLocation.h"

namespace tiny {
namespace internal {

namespace {

struct PendingMessage {
  blink::WebString text;
  blink::WebMessagePortChannelArray ports;  /* transferred channels (owned) */
};

class TinyMessagePortChannel : public blink::WebMessagePortChannel {
 public:
  TinyMessagePortChannel() : peer_(nullptr), client_(nullptr), client_pump_(nullptr) {}

  /* ---- blink::WebMessagePortChannel ---- */
  void setClient(blink::WebMessagePortChannelClient* client) override {
    std::lock_guard<std::mutex> lock(mutex_);
    client_ = client;
    client_pump_ = client ? CaptureCurrentPump() : nullptr;
  }

  void destroy() override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (peer_) {
        std::lock_guard<std::mutex> peer_lock(peer_->mutex_);
        peer_->peer_ = nullptr;
      }
      peer_ = nullptr;
      DropQueued(&queue_);
    }
    delete this;
  }

  void postMessage(const blink::WebString& message,
                   blink::WebMessagePortChannelArray* ports) override {
    TinyMessagePortChannel* peer = nullptr;
    blink::WebMessagePortChannelClient* client = nullptr;
    void* pump = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      peer = peer_;
    }
    if (!peer) return;  /* the other end is gone: the message is dropped */
    {
      std::lock_guard<std::mutex> peer_lock(peer->mutex_);
      PendingMessage m;
      m.text = message;
      if (ports) m.ports = *ports;
      peer->queue_.push_back(m);
      client = peer->client_;
      pump = peer->client_pump_;
    }
    if (client) {
      if (pump) {
        PostToCapturedPumpVoid(pump, new NotifyTask(peer));
      } else {
        client->messageAvailable();
      }
    }
  }

  /* a connected pair; Blink takes ownership of both ends */
  static void CreatePair(blink::WebMessagePortChannel** channel1,
                         blink::WebMessagePortChannel** channel2) {
    TinyMessagePortChannel* a = new TinyMessagePortChannel();
    TinyMessagePortChannel* b = new TinyMessagePortChannel();
    a->peer_ = b;
    b->peer_ = a;
    *channel1 = a;
    *channel2 = b;
  }

  bool tryGetMessage(blink::WebString* message,
                     blink::WebMessagePortChannelArray& ports) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.empty()) return false;
    PendingMessage& front = queue_.front();
    *message = front.text;
    ports.swap(front.ports);
    queue_.erase(queue_.begin());
    return true;
  }

 private:
  /* wakes the client on its own thread: messages may arrive from anywhere */
  struct NotifyTask : public blink::WebTaskRunner::Task {
    explicit NotifyTask(TinyMessagePortChannel* channel) : channel_(channel) {}
    void run() override {
      std::lock_guard<std::mutex> lock(channel_->mutex_);
      blink::WebMessagePortChannelClient* client = channel_->client_;
      if (client) client->messageAvailable();
    }
   private:
    TinyMessagePortChannel* channel_;
  };

  static void DropQueued(std::vector<PendingMessage>* queue) {
    for (size_t i = 0; i < queue->size(); ++i)
      for (size_t j = 0; j < (*queue)[i].ports.size(); ++j)
        if ((*queue)[i].ports[j]) (*queue)[i].ports[j]->destroy();
    queue->clear();
  }

  std::mutex mutex_;
  TinyMessagePortChannel* peer_;
  blink::WebMessagePortChannelClient* client_;
  void* client_pump_;
  std::vector<PendingMessage> queue_;
};

}  // namespace

void CreateMessageChannel(blink::WebMessagePortChannel** channel1,
                          blink::WebMessagePortChannel** channel2) {
  TinyMessagePortChannel::CreatePair(channel1, channel2);
}

}  // namespace internal
}  // namespace tiny
