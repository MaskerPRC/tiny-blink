/* tiny_body.h - the response body stream handed to Blink with every
 * response. NOT part of the public ABI.
 *
 * M49 Blink delivers a response body through TWO channels at once:
 *   didReceiveData()       - the classic path; feeds the Resource's data()
 *   WebDataConsumerHandle  - fetch() reads the body ONLY from here
 * (FetchManager::Loader has no didReceiveData and ASSERTs on a null handle).
 * Chrome's loader always hands out a handle backed by the response body data
 * pipe; BodyPipe is our equivalent. */
#ifndef TINY_BODY_H_
#define TINY_BODY_H_

#include <stddef.h>
#include <string>

namespace blink {
class WebDataConsumerHandle;
}

namespace tiny {
namespace internal {

/* The bytes of one response. Shared by the handle Blink owns, the reader
 * Blink obtains from it and the loader job that fills it; any of them may
 * outlive the others (a reader stays readable after the handle is gone). */
class BodyPipe {
 public:
  static BodyPipe* Create();
  BodyPipe* AddRef();
  void Release();

  /* producer (the loader, on the thread that started the load) */
  void Append(const char* data, size_t len);
  void Close();   /* no more data: the reader sees Done */
  void Abort();   /* the load failed: the reader sees UnexpectedError */

 private:
  BodyPipe();
  ~BodyPipe();
  friend struct BodyNotifyTask;
  friend class BodyReader;
  friend class BodyHandle;

  /* consumer side (BodyReader) */
  bool TryLock(void* reader);
  void Unlock(void* reader);
  void SetClient(void* reader, void* client);
  int BeginRead(const void** buffer, unsigned flags, size_t* available);
  int EndRead(size_t read_size);
  void NotifyIfReadable();

  bool HasPending() const { return head_ < data_.size() || closed_ || errored_; }
  /* "client notification is called asynchronously": one post per pump turn */
  void QueueNotify();
  void DropBuffer();

  std::string data_;
  size_t head_;            /* bytes already consumed */
  bool closed_, errored_;
  bool reading_;
  void* reader_;           /* the locked reader, if any */
  void* client_;           /* its WebDataConsumerHandle::Client */
  void* notify_pump_;      /* pump of the thread the reader lives on */
  bool notify_pending_;
  int handles_;            /* live handles (exactly one is ever made) */
  bool abandoned_;         /* nobody will ever read: stop buffering */
  int refs_;
};

/* one handle per response; Blink takes ownership */
blink::WebDataConsumerHandle* NewBodyHandle(BodyPipe* pipe);

}  // namespace internal
}  // namespace tiny

#endif  /* TINY_BODY_H_ */
