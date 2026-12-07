/* tiny blink backend - the real engine (tiny_full target, TINY_WITH_BLINK).
 *
 * Architecture (verified against this M49 tree, see docs/00 六·五):
 *   - no LayerTreeView + allowsBrokenNullLayerTreeView() -> accelerated
 *     compositing off -> WebViewImpl::paint(canvas, rect) is legal
 *   - frame loop: beginFrame(t) + updateAllLifecyclePhases() + paint()
 *   - main-thread tasks: Platform::currentThread() returns our TinyWebThread
 *     (blink::initialize wires it as the main thread); tasks flow through
 *     WebTaskRunner into our mini pump, drained inside Tick.
 */

#include "tiny_internal.h"
#include "tiny_compat.h"
#include "tiny_window.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <set>
#include <map>
#include <mutex>
#include <stdlib.h>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "third_party/WebKit/public/platform/Platform.h"
#include "third_party/WebKit/public/platform/WebCanvas.h"
#include "third_party/WebKit/public/platform/WebFrameScheduler.h"
#include "third_party/WebKit/public/platform/WebMimeRegistry.h"
#include "third_party/WebKit/public/platform/WebRect.h"
#include "third_party/WebKit/public/platform/WebScheduler.h"
#include "third_party/WebKit/public/platform/WebSize.h"
#include "third_party/WebKit/public/platform/WebString.h"
#include "third_party/WebKit/public/platform/WebTaskRunner.h"
#include "third_party/WebKit/public/platform/WebThread.h"
#include "third_party/WebKit/public/platform/WebThemeEngine.h"
#include "third_party/WebKit/public/platform/WebTraceLocation.h"
#include "third_party/WebKit/public/platform/WebURL.h"
#include "third_party/WebKit/public/platform/WebViewScheduler.h"
#include "third_party/WebKit/public/web/WebKit.h"
#include "third_party/WebKit/Source/web/WebLocalFrameImpl.h"
#include "third_party/WebKit/Source/web/WebDevToolsAgentImpl.h"
#include "third_party/WebKit/Source/web/InspectorOverlay.h"
#include "third_party/WebKit/Source/platform/geometry/IntRect.h"
#include "third_party/WebKit/Source/core/frame/LocalFrame.h"
#include "third_party/WebKit/Source/core/loader/FrameLoader.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/WebKit/public/platform/WebClipboard.h"
#include "third_party/WebKit/public/platform/WebColor.h"
#include "third_party/WebKit/public/platform/WebCursorInfo.h"
#include "third_party/WebKit/public/platform/WebLocalizedString.h"
#include "third_party/WebKit/public/platform/WebMessagePortChannel.h"
#include "third_party/WebKit/public/platform/WebScreenInfo.h"
#include "third_party/WebKit/public/platform/WebStorageNamespace.h"
#include "third_party/WebKit/public/platform/WebURLError.h"
#include "third_party/WebKit/public/web/WebCompositionUnderline.h"
#include "third_party/WebKit/public/web/WebConsoleMessage.h"
#include "third_party/WebKit/public/web/WebContextMenuData.h"
#include "third_party/WebKit/public/web/WebFileChooserCompletion.h"
#include "third_party/WebKit/public/web/WebFileChooserParams.h"
#include "third_party/WebKit/public/web/WebMenuItemInfo.h"
#include "third_party/WebKit/public/web/WebPagePopup.h"
#include "third_party/WebKit/public/web/WebPopupType.h"
#include "third_party/WebKit/public/web/WebTextInputInfo.h"
#include "third_party/WebKit/public/web/WebWindowFeatures.h"
#include "third_party/WebKit/public/web/WebRuntimeFeatures.h"
#include "third_party/WebKit/public/web/win/WebFontRendering.h"
#include "tiny_cookies.h"
#include "tiny_devtools.h"
#include "tiny_services.h"
#include "tiny_theme.h"
#include "base/files/file_path.h"
#include "base/json/json_writer.h"
#include "base/base64.h"
#include "base/strings/stringprintf.h"
#include "base/strings/string_number_conversions.h"
#include "base/files/file_util.h"
#include "base/path_service.h"
#include "base/sha1.h"
#include "base/sys_info.h"
#include "base/time/time.h"
#include "base/trace_event/trace_event.h"
#include "third_party/WebKit/public/web/WebFrame.h"
#include "third_party/WebKit/public/web/WebFrameClient.h"
#include "third_party/WebKit/public/web/WebDevToolsAgent.h"
#include "third_party/WebKit/public/web/WebDevToolsAgentClient.h"
#include "third_party/WebKit/public/web/WebFrameWidget.h"
#include "third_party/WebKit/public/web/WebInputEvent.h"
#include "third_party/WebKit/public/web/WebLocalFrame.h"
#include "third_party/WebKit/public/web/WebScriptSource.h"
#include "third_party/WebKit/public/web/WebSecurityPolicy.h"
#include "third_party/WebKit/public/web/WebSettings.h"
#include "third_party/WebKit/public/web/WebTreeScopeType.h"
#include "third_party/WebKit/public/web/WebView.h"
#include "third_party/WebKit/public/web/WebViewClient.h"
#include "third_party/skia/include/core/SkImageInfo.h"
#include "third_party/skia/include/core/SkSurface.h"
#include "base/command_line.h"
#include "base/i18n/icu_util.h"
#include "base/json/json_reader.h"
#include "base/message_loop/message_loop.h"
#include "base/trace_event/trace_log.h"
#include "base/values.h"
#include "gin/v8_initializer.h"
#include "url/gurl.h"
#include "ui/events/keycodes/dom/keycode_converter.h"
#include "v8/include/libplatform/libplatform.h"
#include "v8/include/v8.h"

#include "third_party/WebKit/public/platform/WebURLRequest.h"

namespace tiny_resources {
const std::string& Find(const char* name);  // gen/gen_blink_resources.py
}

namespace tiny {
namespace internal {

void PostTaskToCurrentPump(blink::WebTaskRunner::Task* task);

namespace {

static bool GcTrace();
static bool PumpTrace();

double NowSecs() {
  static const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
      .count();
}

/* Blink's own monotonic clock: document.timeline zeroes itself against
 * Platform::monotonicallyIncreasingTimeSeconds(), so the frame time handed
 * to beginFrame() must use the same origin. (With NowSecs() - a different
 * origin - every transition and keyframe animation saw time going backwards
 * and never advanced.) */
double BlinkNow() {
  return (base::TimeTicks::Now() - base::TimeTicks()).InSecondsF();
}

/* module-relative source tree base (out/<dir> -> tree root) */
std::wstring GetTreeBaseW() {
  static std::wstring base;
  if (!base.empty()) return base;
  wchar_t dll_path[MAX_PATH];
  HMODULE mod = nullptr;
  GetModuleHandleExW(
      GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
          GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(&NowSecs), &mod);
  GetModuleFileNameW(mod, dll_path, MAX_PATH);
  wchar_t* slash = wcsrchr(dll_path, L'\\');
  if (slash) *slash = 0;
  base = dll_path;
  base += L"\\..\\..";
  return base;
}

/* diagnostics counter (devtools embedder traffic) */
int64_t g_embedder_msgs = 0;
int64_t g_backend_msgs = 0;
int g_fe_load_state = 0;  /* 0 none / 1 loading / 2 done */
char g_fe_url[256] = {0};
int g_http_port = 0;
base::FilePath g_data_dir;              /* cookies + localStorage */
std::set<unsigned long long> g_visited_links;
class BlinkWebView;
std::vector<BlinkWebView*> g_views;      /* live views, for nested pumps */
int g_next_view_id = 1;
unsigned long long VisitedLinkHash(const std::string& canonical_url);

/* ------------------------------------------------ main thread task pump */

class TinyTaskPump;

class TinyTaskRunner : public blink::WebTaskRunner {
 public:
  explicit TinyTaskRunner(TinyTaskPump* pump) : pump_(pump) {}
  void postTask(const blink::WebTraceLocation&, Task*) override;
  void postDelayedTask(const blink::WebTraceLocation&, Task*,
                       double delay_ms) override;
  blink::WebTaskRunner* clone() override {
    return new TinyTaskRunner(pump_);
  }

 private:
  TinyTaskPump* pump_;
};

struct PendingTask {
  blink::WebTaskRunner::Task* task;
  double due_ms;
};

/* THREAD TRUTH (root cause: see tiny_internal.h) */
extern TinyTaskPump* g_pump; /* defined below */
thread_local blink::WebThread* t_current_thread = nullptr;
thread_local TinyTaskPump* t_current_pump = nullptr;

/* plain task queue: tasks posted from blink land here, Tick (main) or the
 * worker loop drains them. Thread-safe: the background HTML parser posts
 * cross-thread. */
class TinyTaskPump {
 public:
  void Post(blink::WebTaskRunner::Task* task, double delay_ms) {
    if (!task) return;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) return;  /* leaked on purpose, see Stop() */
      PendingTask p;
      p.task = task;
      p.due_ms = NowSecs() * 1000.0 + delay_ms;
      queue_.push_back(p);
      if (PumpTrace())
        fprintf(stderr, "[pump] post task=%p delay=%.0fms (%u queued)\n", (void*)task, delay_ms,
                (unsigned)queue_.size());
    }
    cv_.notify_one();
  }
  /* engine teardown on a worker pump: never run another task. Queued tasks
   * are dropped unreleased - their destructors may touch Blink state that is
   * about to go away; the process is exiting anyway. */
  void Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    std::deque<PendingTask> dropped;
    dropped.swap(queue_);  /* unreleased on purpose: see the comment above */
    cv_.notify_all();
  }

  void RunDueTasks() {
    for (bool again = true; again;) {
      PendingTask p = {nullptr, 0.0};
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        const double now_ms = NowSecs() * 1000.0;
        size_t best = (size_t)-1;
        for (size_t i = 0; i < queue_.size(); ++i)
          if (queue_[i].due_ms <= now_ms &&
              (best == (size_t)-1 || queue_[i].due_ms < queue_[best].due_ms))
            best = i;
        if (best != (size_t)-1) {
          p = queue_[best];
          queue_.erase(queue_.begin() + best);
        }
      }
      if (!p.task) break;
      if (PumpTrace()) fprintf(stderr, "[pump] run task=%p\n", (void*)p.task);
      std::vector<blink::WebThread::TaskObserver*> observers;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        observers = observers_;
      }
      for (size_t i = 0; i < observers.size(); ++i) observers[i]->willProcessTask();
      p.task->run();  /* unlocked: tasks may post back */
      for (size_t i = 0; i < observers.size(); ++i) observers[i]->didProcessTask();
      delete p.task;
      again = true;
    }
  }
  /* worker-thread wait: sleep until a task arrives or the timeout passes */
  void WaitAndRun(double max_wait_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, std::chrono::microseconds((long long)(max_wait_ms * 1000)),
                 [this] { return !queue_.empty(); });
    lock.unlock();
    RunDueTasks();
  }
  void Wake() { cv_.notify_all(); }
  /* blink::WebThread::TaskObserver: the DevTools agent flushes its pending
   * notifications and the CPU profiler takes its samples from
   * didProcessTask. Without them console.log / network events only reach a
   * client when the next command response happens to flush them. */
  void AddObserver(blink::WebThread::TaskObserver* observer) {
    std::lock_guard<std::mutex> lock(mutex_);
    observers_.push_back(observer);
  }
  void RemoveObserver(blink::WebThread::TaskObserver* observer) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < observers_.size(); ++i) {
      if (observers_[i] == observer) {
        observers_.erase(observers_.begin() + i);
        return;
      }
    }
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool stopped_ = false;
  std::deque<PendingTask> queue_;
  std::vector<blink::WebThread::TaskObserver*> observers_;
};

void TinyTaskRunner::postTask(const blink::WebTraceLocation&,
                              blink::WebTaskRunner::Task* task) {
  if (GcTrace() && pump_ != g_pump)  /* worker-bound tasks only: GC interrupts */
    fprintf(stderr, "[gc] postTask pump=%p task=%p from thread %lu\n", (void*)pump_, (void*)task,
            (unsigned long)GetCurrentThreadId());
  pump_->Post(task, 0);
}
void TinyTaskRunner::postDelayedTask(const blink::WebTraceLocation&,
                                     blink::WebTaskRunner::Task* task,
                                     double delay_ms) {
  pump_->Post(task, delay_ms);
}

class TinyFrameScheduler : public blink::WebFrameScheduler {
 public:
  explicit TinyFrameScheduler(TinyTaskPump* pump)
      : loading_(pump), timer_(pump) {}
  blink::WebTaskRunner* loadingTaskRunner() override { return &loading_; }
  blink::WebTaskRunner* timerTaskRunner() override { return &timer_; }

 private:
  TinyTaskRunner loading_;
  TinyTaskRunner timer_;
};

class TinyWebViewScheduler : public blink::WebViewScheduler {
 public:
  explicit TinyWebViewScheduler(TinyTaskPump* pump) : pump_(pump) {}
  void setPageInBackground(bool) override {}
  blink::WebPassOwnPtr<blink::WebFrameScheduler> createFrameScheduler() override;

 private:
  TinyTaskPump* pump_;
};

class TinyScheduler : public blink::WebScheduler {
 public:
  explicit TinyScheduler(TinyTaskPump* pump)
      : pump_(pump), default_runner_(pump) {}
  void shutdown() override {}
  bool shouldYieldForHighPriorityWork() override { return false; }
  bool canExceedIdleDeadlineIfRequired() override { return true; }
  void postIdleTask(const blink::WebTraceLocation&,
                    blink::WebThread::IdleTask* task) override {
    /* Oilpan lazy sweeping depends on idle tasks - dropped tasks leaked
     * dead-object finalizers. Run them promptly on the pump. */
    struct IdleAdapter : public blink::WebTaskRunner::Task {
      blink::WebThread::IdleTask* idle;
      explicit IdleAdapter(blink::WebThread::IdleTask* t) : idle(t) {}
      void run() override {
        idle->run(0.0);
        delete idle;
      }
    };
    PostTaskToCurrentPump(new IdleAdapter(task));
  }
  void postNonNestableIdleTask(const blink::WebTraceLocation&,
                               blink::WebThread::IdleTask* task) override {
    delete task;
  }
  void postIdleTaskAfterWakeup(const blink::WebTraceLocation&,
                               blink::WebThread::IdleTask* task) override {
    delete task;
  }
  blink::WebTaskRunner* defaultTaskRunner() { return &default_runner_; }
  blink::WebTaskRunner* loadingTaskRunner() override { return &default_runner_; }
  blink::WebTaskRunner* timerTaskRunner() override { return &default_runner_; }
  blink::WebPassOwnPtr<blink::WebViewScheduler> createWebViewScheduler(
      blink::WebView*) override;
  void suspendTimerQueue() override {}
  void resumeTimerQueue() override {}
  void addPendingNavigation() override {}
  void removePendingNavigation() override {}
  void onNavigationStarted() override {}

 private:
  TinyTaskPump* pump_;
  TinyTaskRunner default_runner_;
};

class TinyWebThread : public blink::WebThread {
 public:
  explicit TinyWebThread(TinyTaskPump* pump)
      : pump_(pump), scheduler_(pump), runner_(pump) {
    owner_thread_id_ = GetCurrentThreadId();
  }
  blink::WebTaskRunner* taskRunner() override { return &runner_; }
  bool isCurrentThread() const override {
    return GetCurrentThreadId() == owner_thread_id_;
  }
  blink::WebScheduler* scheduler() const override {
    return const_cast<TinyScheduler*>(&scheduler_);
  }
  void addTaskObserver(blink::WebThread::TaskObserver* observer) override {
    pump_->AddObserver(observer);
  }
  void removeTaskObserver(blink::WebThread::TaskObserver* observer) override {
    pump_->RemoveObserver(observer);
  }
  TinyTaskPump* pump() { return pump_; }

 private:
  TinyTaskPump* pump_;
  mutable TinyScheduler scheduler_;
  TinyTaskRunner runner_;
  unsigned long owner_thread_id_ = 0;
};



/* WebPassOwnPtr adopt helpers - keep definitions after full class defs */
blink::WebPassOwnPtr<blink::WebFrameScheduler>
TinyWebViewScheduler::createFrameScheduler() {
  return blink::adoptWebPtr(new TinyFrameScheduler(pump_));
}
blink::WebPassOwnPtr<blink::WebViewScheduler>
TinyScheduler::createWebViewScheduler(blink::WebView*) {
  return blink::adoptWebPtr(new TinyWebViewScheduler(pump_));
}

/* ------------------------------------------------- worker WebThread */

/* blink spawns worker threads through Platform::createThread (background
 * HTML parser etc.). A TinyWorkerThread owns its pump and drains it in a
 * blocking loop; posts from other threads are safe (pump is locked). */
class TinyWorkerThread;
std::vector<TinyWorkerThread*>* g_worker_threads = nullptr;  /* registry */
std::mutex g_worker_mutex;  /* guards g_worker_threads */

class TinyWorkerThread : public blink::WebThread {
 public:
  std::string name_;

  explicit TinyWorkerThread(const char* name)
      : state_(new State),
        scheduler_(state_->pump),
        runner_(state_->pump),
        thread_(&TinyWorkerThread::Loop, state_, this) {
    if (name) name_ = name;
    if (GcTrace()) fprintf(stderr, "[gc] thread %p create \"%s\"\n", (void*)this, name ? name : "?");
  }
  ~TinyWorkerThread() {
    if (GcTrace()) fprintf(stderr, "[gc] thread %p destroy \"%s\"\n", (void*)this, name_.c_str());
    {
      std::lock_guard<std::mutex> lock(g_worker_mutex);
      if (g_worker_threads) {
        for (size_t i = 0; i < g_worker_threads->size(); ++i)
          if ((*g_worker_threads)[i] == this) {
            g_worker_threads->erase(g_worker_threads->begin() + i);
            break;
          }
      }
    }
    state_->quit = true;
    state_->pump->Wake();
    if (thread_.joinable()) thread_.join();
    /* detached (engine teardown): the thread still owns the state through its
     * shared_ptr; it exits on its own and the pump dies with the state */
  }
  blink::WebTaskRunner* taskRunner() override { return &runner_; }
  /* Blink's GCTaskObserver lands here: its didProcessTask is the safepoint a
   * GC on another thread waits for (WebThreadSupportingGC::initialize) */
  void addTaskObserver(blink::WebThread::TaskObserver* observer) override {
    state_->pump->AddObserver(observer);
  }
  void removeTaskObserver(blink::WebThread::TaskObserver* observer) override {
    state_->pump->RemoveObserver(observer);
  }
  bool isCurrentThread() const override {
    return std::this_thread::get_id() == thread_.get_id();
  }
  blink::WebScheduler* scheduler() const override {
    return const_cast<TinyScheduler*>(&scheduler_);
  }
  /* engine teardown: joining after blink::shutdown crashes (workers run
   * tasks against freed blink internals). Stop the thread's task processing
   * (nothing is drained), detach it and let it exit on its own. */
  void DetachAndLeak() {
    state_->drain = false;
    state_->quit = true;
    state_->pump->Stop();  /* wakes the thread; it runs nothing more */
    /* give a task that is mid-flight a moment to finish, then let go */
    {
      std::unique_lock<std::mutex> lock(state_->mutex);
      state_->cv.wait_for(lock, std::chrono::milliseconds(500),
                          [&] { return state_->exited; });
    }
    if (thread_.joinable()) thread_.detach();
  }

 private:
  /* everything the thread body touches lives here, shared with the thread:
   * the TinyWorkerThread object itself may be deleted first */
  struct State {
    TinyTaskPump* pump;
    std::atomic<bool> quit;
    std::atomic<bool> drain;  /* normal stop: run what is queued before exiting */
    std::mutex mutex;         /* guards |exited| for the engine's teardown wait */
    std::condition_variable cv;
    bool exited;
    State() : pump(new TinyTaskPump()), quit(false), drain(true), exited(false) {}
    ~State() { delete pump; }
  };
  static void Loop(std::shared_ptr<State> st, TinyWorkerThread* owner) {
    t_current_thread = owner;
    t_current_pump = st->pump;
    while (!st->quit) st->pump->WaitAndRun(50.0);
    if (st->drain) st->pump->RunDueTasks();
    std::lock_guard<std::mutex> lock(st->mutex);
    st->exited = true;
    st->cv.notify_all();
  }
  std::shared_ptr<State> state_;
  TinyScheduler scheduler_;
  TinyTaskRunner runner_;
  std::thread thread_;
};


/* ----------------------------------------------------------- platform */

class TinyPlatform;
TinyWebThread* g_thread = nullptr;
TinyPlatform* g_platform = nullptr;
TinyTaskPump* g_pump = nullptr;
base::MessageLoop* g_message_loop = nullptr;
bool g_engine_up = false;

/* Blink asks the mime registry whether it can *show* a MIME type and - on
 * the answer to supportsImageMIMEType - whether a response becomes an
 * ImageDocument. The answers must be exact: reporting text/plain as a
 * supported image type turns every text response into an image document (a lone
 * <img> and no text). The tables mirror blink::MIMERegistry (html, xml,
 * text, images, fonts, scripts); media types are left out because this
 * kernel has no media back end. */
class TinyMimeRegistry : public blink::WebMimeRegistry {
 public:
  SupportsType supportsMIMEType(const blink::WebString& mime) override {
    return IsKnown(Lower(mime)) ? WebMimeRegistry::IsSupported
                        : WebMimeRegistry::IsNotSupported;
  }
  SupportsType supportsNonImageMIMEType(const blink::WebString& mime) override {
    if (IsImage(Lower(mime))) return WebMimeRegistry::IsNotSupported;
    return IsKnown(Lower(mime)) ? WebMimeRegistry::IsSupported
                        : WebMimeRegistry::IsNotSupported;
  }
  SupportsType supportsImageMIMEType(const blink::WebString& mime) override {
    /* content's kSupportedImageTypes has no image/svg+xml on purpose: a
     * supported image mime makes DOMImplementation::createDocument build an
     * ImageDocument, which breaks SVGImage's internal page (no SVG root, no
     * intrinsic size) - every SVG image then decodes broken at 0x0, whatever
     * the transport (http, file, data) */
    if (Lower(mime) == "image/svg+xml")
      return WebMimeRegistry::IsNotSupported;
    return IsImage(Lower(mime)) ? WebMimeRegistry::IsSupported
                        : WebMimeRegistry::IsNotSupported;
  }
  SupportsType supportsImagePrefixedMIMEType(const blink::WebString& mime) override {
    const std::string u8 = Lower(mime);
    return u8.rfind("image/", 0) == 0 ? WebMimeRegistry::IsSupported
                                       : WebMimeRegistry::IsNotSupported;
  }
  SupportsType supportsJavaScriptMIMEType(const blink::WebString& mime) override {
    return In(kScripts, Lower(mime)) ? WebMimeRegistry::IsSupported
                                   : WebMimeRegistry::IsNotSupported;
  }
  SupportsType supportsMediaMIMEType(const blink::WebString&,
                                  const blink::WebString&,
                                  const blink::WebString&) override {
    return WebMimeRegistry::IsNotSupported;
  }
  bool supportsMediaSourceMIMEType(const blink::WebString&,
                                 const blink::WebString&) override {
    return false;
  }
  blink::WebString mimeTypeForExtension(const blink::WebString& ext) override {
    return ExtToMime(ext);
  }
  blink::WebString wellKnownMimeTypeForExtension(
      const blink::WebString& ext) override {
    return ExtToMime(ext);
  }

 private:
  static std::string Lower(const blink::WebString& s) {
    std::string u8 = s.utf8();
    for (size_t i = 0; i < u8.size(); ++i) u8[i] = tolower(static_cast<unsigned char>(u8[i]));
    return u8;
  }
  static bool In(const char* const* table, const std::string& s) {
    for (size_t i = 0; table[i]; ++i)
      if (s == table[i]) return true;
    return false;
  }
  static bool IsImage(const std::string& s) {
    return In(kImages, s) || s.rfind("image/", 0) == 0;
  }
  static bool IsKnown(const std::string& s) {
    return In(kDocuments, s) || In(kImages, s) || In(kScripts, s) ||
           In(kOthers, s);
  }
  static blink::WebString ExtToMime(const blink::WebString& ext);

  static const char* const kDocuments[];
  static const char* const kImages[];
  static const char* const kScripts[];
  static const char* const kOthers[];
  static const char* const kExtensions[][2];
};

const char* const TinyMimeRegistry::kDocuments[] = {
    "text/html", "application/xhtml+xml", "application/xml", "text/xml",
    "text/plain", "image/svg+xml", "application/json", "text/json",
    "text/vtt", "text/cache-manifest", "text/event-stream", nullptr};
const char* const TinyMimeRegistry::kImages[] = {
    "image/png",   "image/jpeg",   "image/gif",       "image/bmp",
    "image/webp",  "image/svg+xml", "image/x-icon",  "image/vnd.microsoft.icon",
    "image/x-xbitmap", "image/jpg", nullptr};
const char* const TinyMimeRegistry::kScripts[] = {
    "text/javascript", "application/javascript", "application/x-javascript",
    "text/ecmascript", "application/ecmascript", nullptr};
const char* const TinyMimeRegistry::kOthers[] = {
    "text/css", "font/woff", "font/woff2", "font/ttf", "font/otf",
    "application/x-font-woff", "application/x-font-ttf", "application/x-font-otf",
    "application/octet-stream", nullptr};
/* extension -> MIME, as net::GetMimeTypeFromExtension */
const char* const TinyMimeRegistry::kExtensions[][2] = {
    {"html", "text/html"}, {"htm", "text/html"}, {"xhtml", "application/xhtml+xml"},
    {"css", "text/css"}, {"xml", "text/xml"}, {"txt", "text/plain"},
    {"js", "text/javascript"}, {"mjs", "text/javascript"}, {"json", "application/json"},
    {"map", "application/json"}, {"svg", "image/svg+xml"},
    {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"},
    {"gif", "image/gif"}, {"webp", "image/webp"}, {"bmp", "image/bmp"},
    {"ico", "image/x-icon"}, {"xbm", "image/x-xbitmap"},
    {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"ttf", "font/ttf"},
    {"otf", "font/otf"}, {"vtt", "text/vtt"}, {"manifest", "text/cache-manifest"},
    {"wasm", "application/octet-stream"}, {"pdf", "application/pdf"},
    {nullptr, nullptr}};

blink::WebString TinyMimeRegistry::ExtToMime(const blink::WebString& ext) {
  const std::string e = Lower(ext);
  for (size_t i = 0; kExtensions[i][0]; ++i)
    if (e == kExtensions[i][0]) return blink::WebString::fromUTF8(kExtensions[i][1]);
  return blink::WebString::fromUTF8("application/octet-stream");
}

class TinyPlatform : public blink::Platform {
 public:
  blink::WebThread* currentThread() override {
    return t_current_thread ? t_current_thread : g_thread;
  }

  /* file:// loads route through our loader (tiny_loader.cc) */
  blink::WebURLLoader* createURLLoader() override {
    return CreateTinyURLLoader();
  }

  /* MessageChannel / SharedWorker ports: both ends live in this process */
  void createMessageChannel(blink::WebMessagePortChannel** channel1,
                            blink::WebMessagePortChannel** channel2) override {
    CreateMessageChannel(channel1, channel2);
  }

  blink::WebThread* createThread(const char* name) override {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    if (!g_worker_threads)
      g_worker_threads = new std::vector<TinyWorkerThread*>();
    TinyWorkerThread* t = new TinyWorkerThread(name);
    g_worker_threads->push_back(t);
    return t;
  }

  blink::WebThemeEngine* themeEngine() override {
    return tiny::ThemeEngine();
  }

  blink::WebMimeRegistry* mimeRegistry() override {
    static TinyMimeRegistry registry;
    return &registry;
  }

  /* blink-internal TRACE macros resolve through this hook; the default
   * returns null and Oilpan's allocation tracing then derefs it. Route to
   * base's TraceLog: categories stay disabled until something turns tracing
   * on (DevTools Timeline), and switch on for real then. */
  const unsigned char* getTraceCategoryEnabledFlag(const char* name) override {
    return base::trace_event::TraceLog::GetCategoryGroupEnabled(name);
  }

  /* Blink asks this hook for its user-agent stylesheets (html.css, quirks.css,
   * themeWin.css...), inspector glue, private scripts and form-control
   * pickers. Chrome serves them from blink_resources.pak; tiny embeds the
   * same files at build time (gen/gen_blink_resources.py), so the DLL is
   * self-contained. An empty answer here is not benign: without html.css no
   * <div> is a block and <script> is visible; without DebuggerScript.js every
   * CDP evaluate fails; a missing private-script resource RELEASE_ASSERTs. */
  blink::WebData loadResource(const char* name) override {
    const std::string& data = tiny_resources::Find(name);
    return blink::WebData(data.data(), data.size());
  }

  /* Clocks. blink::initialize wires WTF::currentTime() and
   * monotonicallyIncreasingTime() through these two hooks and both default
   * to 0: without them the engine's clock never starts (performance.now()
   * is stuck at 0, CSS animations/transitions never advance, the resource
   * cache thinks everything is infinitely fresh). */
  double currentTimeSeconds() override {
    return base::Time::Now().ToDoubleT();
  }
  double monotonicallyIncreasingTimeSeconds() override {
    return (base::TimeTicks::Now() - base::TimeTicks()).InSecondsF();
  }

  blink::WebString userAgent() override {
    return blink::WebString::fromUTF8(g_runtime ? g_runtime->user_agent : "");
  }

  /* navigator.language, lang-based font fallback, <input type=email> rules */
  blink::WebString defaultLocale() override {
    return blink::WebString::fromUTF8(services::Locale());
  }

  /* KeyboardEvent.key / .code strings (see the DOM key helpers below) */
  blink::WebString domCodeStringFromEnum(int dom_code) override {
    return blink::WebString::fromUTF8(ui::KeycodeConverter::DomCodeToCodeString(
        static_cast<ui::DomCode>(dom_code)));
  }
  int domEnumFromCodeString(const blink::WebString& code) override {
    return static_cast<int>(
        ui::KeycodeConverter::CodeStringToDomCode(code.utf8()));
  }
  blink::WebString domKeyStringFromEnum(int dom_key) override {
    return blink::WebString::fromUTF8(ui::KeycodeConverter::DomKeyToKeyString(
        ui::DomKey(dom_key)));
  }
  int domKeyEnumFromString(const blink::WebString& key_string) override {
    return ui::KeycodeConverter::KeyStringToDomKey(key_string.utf8());
  }

  blink::WebString queryLocalizedString(blink::WebLocalizedString::Name name) override {
    return services::QueryLocalizedString(name, blink::WebString(),
                                          blink::WebString());
  }
  blink::WebString queryLocalizedString(blink::WebLocalizedString::Name name,
                                        const blink::WebString& a) override {
    return services::QueryLocalizedString(name, a, blink::WebString());
  }
  blink::WebString queryLocalizedString(blink::WebLocalizedString::Name name,
                                        const blink::WebString& a,
                                        const blink::WebString& b) override {
    return services::QueryLocalizedString(name, a, b);
  }

  blink::WebData parseDataURL(const blink::WebURL& url, blink::WebString& mimetype,
                              blink::WebString& charset) override {
    std::string body;
    if (!services::ParseDataURL(url, &mimetype, &charset, &body))
      return blink::WebData();
    return blink::WebData(body.data(), body.size());
  }

  /* The default answer is "no port allowed", which makes `new WebSocket()`
   * throw before a handle is even asked for. Same blocked-port list as
   * Chrome (net::IsPortAllowed). */
  bool portAllowed(const blink::WebURL& url) const override {
    static const int kRestricted[] = {
        1,    7,    9,    11,   13,   15,   17,   19,   20,   21,   22,   23,
        25,   37,   42,   43,   53,   69,   77,   79,   87,   95,   101,  102,
        103,  104,  109,  110,  111,  113,  115,  117,  119,  123,  135,  137,
        139,  143,  161,  179,  389,  427,  465,  512,  513,  514,  515,  526,
        530,  531,  532,  540,  548,  554,  556,  563,  587,  601,  636,  989,
        990,  993,  995,  1719, 1720, 1723, 2049, 3659, 4045, 5060, 5061, 6000,
        6566, 6665, 6666, 6667, 6668, 6669, 6697, 10080};
    const int port = GURL(url).IntPort();  /* 0 = default port of the scheme */
    if (port <= 0) return true;
    for (size_t i = 0; i < sizeof(kRestricted) / sizeof(kRestricted[0]); ++i)
      if (kRestricted[i] == port) return false;
    return true;
  }

  size_t numberOfProcessors() override {
    return static_cast<size_t>(base::SysInfo::NumberOfProcessors());
  }

  /* Blink documents this one as "must return non-null": the first click on
   * a scrollbar thumb dereferences it without a check. */
  blink::WebScrollbarBehavior* scrollbarBehavior() override {
    return services::ScrollbarBehavior();
  }
  blink::WebClipboard* clipboard() override { return services::Clipboard(); }
  blink::WebBlobRegistry* blobRegistry() override { return services::BlobRegistry(); }
  blink::WebFileUtilities* fileUtilities() override { return services::FileUtilities(); }
  blink::WebIDBFactory* idbFactory() override { return services::IDBFactory(); }
  blink::WebStorageNamespace* createLocalStorageNamespace() override {
    return services::LocalStorageNamespace(g_data_dir);
  }

  /* :visited. Chrome asks the browser's history; tiny remembers what the
   * views of this process navigated to. */
  unsigned long long visitedLinkHash(const char* canonical_url,
                                     size_t length) override {
    return VisitedLinkHash(std::string(canonical_url, length));
  }
  bool isLinkVisited(unsigned long long link_hash) override {
    return g_visited_links.count(link_hash) != 0;
  }
};

/* Chromium fingerprints the canonical URL into 63 bits for :visited. */
unsigned long long VisitedLinkHash(const std::string& canonical_url) {
  std::string h = base::SHA1HashString(canonical_url);
  unsigned long long v = 0;
  for (int i = 0; i < 8; ++i) v = (v << 8) | static_cast<unsigned char>(h[i]);
  return v & 0x7FFFFFFFFFFFFFFFull;
}

const char* DefaultTextEncoding() {
  const std::string locale = services::Locale();
  if (locale.rfind("zh", 0) == 0) {
    const size_t dash = locale.find('-');
    const std::string region = dash == std::string::npos ? "" : locale.substr(dash + 1);
    if (region == "TW" || region == "HK" || region == "MO") return "Big5";
    return "GBK";
  }
  if (locale.rfind("ja", 0) == 0) return "Shift_JIS";
  if (locale.rfind("ko", 0) == 0) return "EUC-KR";
  return "windows-1252";
}

/* Chrome's Windows font defaults (content/public/common/web_preferences.cc
 * + Chrome's per-script tables). Blink's Settings start with every font size
 * at 0 and the generic families empty, so an embedder that says nothing lays
 * the default font out at 1px (the keyword table falls back to
 * max(minimumLogicalFontSize, 1)) and resolves sans-serif, serif and <input>
 * text through a last-resort font. The per-script entries are what makes
 * `font-family: serif` with Chinese text pick a CJK serif face. */
void ApplyFontSettings(blink::WebSettings* s, const TinyFontConfig* cfg) {
  s->setDefaultFontSize(cfg && cfg->default_font_size > 0 ? cfg->default_font_size : 16);
  s->setDefaultFixedFontSize(
      cfg && cfg->default_fixed_font_size > 0 ? cfg->default_fixed_font_size : 13);
  s->setMinimumFontSize(cfg && cfg->minimum_font_size > 0 ? cfg->minimum_font_size : 0);
  s->setMinimumLogicalFontSize(cfg && cfg->minimum_logical_font_size >= 0
                                   ? cfg->minimum_logical_font_size
                                   : 6);
  struct Entry {
    const wchar_t* family;
    UScriptCode script;
  };
  static const Entry kStandard[] = {
      {L"Times New Roman", USCRIPT_COMMON},
      {L"MS PGothic", USCRIPT_KATAKANA_OR_HIRAGANA},
      {L"Malgun Gothic", USCRIPT_HANGUL},
      {L"Microsoft YaHei", USCRIPT_SIMPLIFIED_HAN},
      {L"Microsoft JhengHei", USCRIPT_TRADITIONAL_HAN},
  };
  static const Entry kFixed[] = {
      {L"Courier New", USCRIPT_COMMON},
      {L"MS Gothic", USCRIPT_KATAKANA_OR_HIRAGANA},
      {L"Gulimche", USCRIPT_HANGUL},
      {L"NSimSun", USCRIPT_SIMPLIFIED_HAN},
      {L"MingLiU", USCRIPT_TRADITIONAL_HAN},
  };
  static const Entry kSerif[] = {
      {L"Times New Roman", USCRIPT_COMMON},
      {L"MS PMincho", USCRIPT_KATAKANA_OR_HIRAGANA},
      {L"Batang", USCRIPT_HANGUL},
      {L"SimSun", USCRIPT_SIMPLIFIED_HAN},
      {L"PMingLiU", USCRIPT_TRADITIONAL_HAN},
  };
  static const Entry kSans[] = {
      {L"Arial", USCRIPT_COMMON},
      {L"MS PGothic", USCRIPT_KATAKANA_OR_HIRAGANA},
      {L"Malgun Gothic", USCRIPT_HANGUL},
      {L"Microsoft YaHei", USCRIPT_SIMPLIFIED_HAN},
      {L"Microsoft JhengHei", USCRIPT_TRADITIONAL_HAN},
  };
  static const Entry kCursive[] = {
      {L"Comic Sans MS", USCRIPT_COMMON},
      {L"KaiTi", USCRIPT_SIMPLIFIED_HAN},
      {L"DFKai-SB", USCRIPT_TRADITIONAL_HAN},
  };
  static const Entry kFantasy[] = {
      {L"Impact", USCRIPT_COMMON},
  };
  for (size_t i = 0; i < sizeof(kStandard) / sizeof(kStandard[0]); ++i)
    s->setStandardFontFamily(base::string16(kStandard[i].family), kStandard[i].script);
  for (size_t i = 0; i < sizeof(kFixed) / sizeof(kFixed[0]); ++i)
    s->setFixedFontFamily(base::string16(kFixed[i].family), kFixed[i].script);
  for (size_t i = 0; i < sizeof(kSerif) / sizeof(kSerif[0]); ++i)
    s->setSerifFontFamily(base::string16(kSerif[i].family), kSerif[i].script);
  for (size_t i = 0; i < sizeof(kSans) / sizeof(kSans[0]); ++i)
    s->setSansSerifFontFamily(base::string16(kSans[i].family), kSans[i].script);
  for (size_t i = 0; i < sizeof(kCursive) / sizeof(kCursive[0]); ++i)
    s->setCursiveFontFamily(base::string16(kCursive[i].family), kCursive[i].script);
  for (size_t i = 0; i < sizeof(kFantasy) / sizeof(kFantasy[0]); ++i)
    s->setFantasyFontFamily(base::string16(kFantasy[i].family), kFantasy[i].script);
  /* host overrides (TinyFontConfig): the common-script family of each
   * generic group; the per-script CJK entries above stay in place */
  if (cfg) {
    if (cfg->standard_font_family)
      s->setStandardFontFamily(blink::WebString::fromUTF8(cfg->standard_font_family),
                               USCRIPT_COMMON);
    if (cfg->fixed_font_family)
      s->setFixedFontFamily(blink::WebString::fromUTF8(cfg->fixed_font_family),
                            USCRIPT_COMMON);
    if (cfg->serif_font_family)
      s->setSerifFontFamily(blink::WebString::fromUTF8(cfg->serif_font_family),
                            USCRIPT_COMMON);
    if (cfg->sans_serif_font_family)
      s->setSansSerifFontFamily(blink::WebString::fromUTF8(cfg->sans_serif_font_family),
                                USCRIPT_COMMON);
    if (cfg->cursive_font_family)
      s->setCursiveFontFamily(blink::WebString::fromUTF8(cfg->cursive_font_family),
                              USCRIPT_COMMON);
    if (cfg->fantasy_font_family)
      s->setFantasyFontFamily(blink::WebString::fromUTF8(cfg->fantasy_font_family),
                              USCRIPT_COMMON);
  }
}

/* ---- DOM KeyboardEvent.key / .code -------------------------------------
 * content fills a key event's DOM key and DOM code from ui::KeyEvent; Blink
 * then asks Platform for the matching strings. With the defaults (empty)
 * every KeyboardEvent reports key === "" and code === "", which breaks
 * shortcuts in real pages. tiny derives both from the Win32 message. */

/* DOM key name for the named (non-printable) virtual keys */
const char* DomKeyNameForVirtualKey(unsigned vk, bool extended) {
  switch (vk) {
    case VK_RETURN: return "Enter";
    case VK_TAB: return "Tab";
    case VK_ESCAPE: return "Escape";
    case VK_BACK: return "Backspace";
    case VK_DELETE: return "Delete";
    case VK_INSERT: return "Insert";
    case VK_LEFT: return "ArrowLeft";
    case VK_UP: return "ArrowUp";
    case VK_RIGHT: return "ArrowRight";
    case VK_DOWN: return "ArrowDown";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "PageUp";
    case VK_NEXT: return "PageDown";
    case VK_SHIFT: return "Shift";
    case VK_CONTROL: return "Control";
    case VK_MENU: return "Alt";
    case VK_LWIN:
    case VK_RWIN: return "Meta";
    case VK_CAPITAL: return "CapsLock";
    case VK_NUMLOCK: return "NumLock";
    case VK_SCROLL: return "ScrollLock";
    case VK_PAUSE: return "Pause";
    case VK_APPS: return "ContextMenu";
    case VK_SNAPSHOT: return "PrintScreen";
    case VK_BROWSER_BACK: return "BrowserBack";
    case VK_BROWSER_FORWARD: return "BrowserForward";
    case VK_BROWSER_REFRESH: return "BrowserRefresh";
    case VK_BROWSER_HOME: return "BrowserHome";
    case VK_VOLUME_MUTE: return "VolumeMute";
    case VK_VOLUME_DOWN: return "VolumeDown";
    case VK_VOLUME_UP: return "VolumeUp";
    case VK_MEDIA_PLAY_PAUSE: return "MediaPlayPause";
    case VK_MEDIA_STOP: return "MediaStop";
    case VK_MEDIA_NEXT_TRACK: return "MediaTrackNext";
    case VK_MEDIA_PREV_TRACK: return "MediaTrackPrevious";
    default:
      break;
  }
  if (vk >= VK_F1 && vk <= VK_F12) {
    static const char* const kF[12] = {"F1", "F2", "F3", "F4", "F5", "F6",
                                        "F7", "F8", "F9", "F10", "F11", "F12"};
    return kF[vk - VK_F1];
  }
  (void)extended;
  return nullptr;
}

int DomKeyFromString(const char* utf8) {
  return ui::KeycodeConverter::KeyStringToDomKey(utf8);
}

std::string WideCharToUtf8(wchar_t ch) {
  char buf[8] = {0};
  const int n = WideCharToMultiByte(CP_UTF8, 0, &ch, 1, buf, sizeof(buf), nullptr, nullptr);
  return std::string(buf, n > 0 ? static_cast<size_t>(n) : 0);
}

/* character produced by |vk| with only the Shift modifier applied: this is
 * what KeyboardEvent.key reports on keydown ("a", "A", "!") */
int DomKeyForCharacter(unsigned vk, LPARAM lparam, unsigned mods) {
  UINT scan = static_cast<UINT>((lparam >> 16) & 0xFF);
  if (!scan) scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
  BYTE state[256] = {0};
  if (mods & TINY_MOD_SHIFT) state[VK_SHIFT] = 0x80;
  if (mods & TINY_MOD_CAPSLOCK) state[VK_CAPITAL] = 0x01;
  if (mods & TINY_MOD_NUMLOCK) state[VK_NUMLOCK] = 0x01;
  wchar_t buf[4] = {0};
  const int n = ToUnicodeEx(vk, scan, state, buf, 4, 0, GetKeyboardLayout(0));
  if (n == 1 && buf[0] >= 0x20) {
    const std::string utf8 = WideCharToUtf8(buf[0]);
    return DomKeyFromString(utf8.c_str());
  }
  return 0;  /* DomKey::NONE */
}

int DomCodeForVirtualKey(unsigned vk, LPARAM lparam) {
  /* Windows scan codes carry the "extended" flag in bit 24 of lParam */
  int native = static_cast<int>((lparam >> 16) & 0xFF);
  if (lparam & (1L << 24)) native |= 0xE000;
  if (!(lparam >> 16)) {
    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    native = static_cast<int>(scan);
    static const UINT kExtended[] = {
        VK_RIGHT, VK_LEFT, VK_UP, VK_DOWN, VK_HOME, VK_END, VK_PRIOR, VK_NEXT,
        VK_INSERT, VK_DELETE, VK_NUMLOCK, VK_DIVIDE, VK_RCONTROL, VK_RMENU,
        VK_LWIN, VK_RWIN, VK_APPS, VK_SNAPSHOT, VK_MEDIA_PLAY_PAUSE,
        VK_MEDIA_STOP, VK_VOLUME_UP, VK_VOLUME_DOWN, VK_VOLUME_MUTE,
        VK_BROWSER_BACK, VK_BROWSER_FORWARD, VK_BROWSER_REFRESH, VK_RETURN};
    for (size_t i = 0; i < sizeof(kExtended) / sizeof(kExtended[0]); ++i) {
      if (kExtended[i] == vk) {
        native |= 0xE000;
        break;
      }
    }
  }
  return static_cast<int>(ui::KeycodeConverter::NativeKeycodeToDomCode(native));
}

/* the DOM key of a WM_CHAR character: itself, or the key name of a control char */
int DomKeyForChar(unsigned short ch) {
  const char* name = nullptr;
  switch (ch) {
    case 0x0D: name = "Enter"; break;
    case 0x09: name = "Tab"; break;
    case 0x1B: name = "Escape"; break;
    case 0x08: name = "Backspace"; break;
    case 0x7F: name = "Delete"; break;
    default: break;
  }
  if (name) return DomKeyFromString(name);
  const std::string utf8 = WideCharToUtf8(static_cast<wchar_t>(ch));
  return DomKeyFromString(utf8.c_str());
}

class BlinkWebView;
BlinkWebView* g_active_fe = nullptr;

/* ---- view client: blink::WebViewClient (page level) ---- */
class TinyViewClient : public blink::WebViewClient {
 public:
  explicit TinyViewClient(BlinkWebView* owner) : owner_(owner) {}
  bool allowsBrokenNullLayerTreeView() const override { return true; }
  void didInvalidateRect(const blink::WebRect&) override;
  void scheduleAnimation() override;

  /* WebWidgetClient part (the WebViewClient inherits it virtually) */
  blink::WebScreenInfo screenInfo() override;
  blink::WebRect windowRect() override;
  void didChangeCursor(const blink::WebCursorInfo&) override;
  void setToolTipText(const blink::WebString&, blink::WebTextDirection) override;
  void resetInputMethod() override;
  void closeWidgetSoon() override;

  /* windows/popups */
  blink::WebWidget* createPopupMenu(blink::WebPopupType) override;
  blink::WebView* createView(blink::WebLocalFrame* creator,
                             const blink::WebURLRequest&,
                             const blink::WebWindowFeatures&,
                             const blink::WebString& frame_name,
                             blink::WebNavigationPolicy,
                             bool suppress_opener) override;
  blink::WebStorageNamespace* createSessionStorageNamespace() override;

  /* <input type=file> */
  bool runFileChooser(const blink::WebFileChooserParams& params,
                      blink::WebFileChooserCompletion* completion) override;

  blink::WebString acceptLanguages() override;

 private:
  BlinkWebView* owner_;
};

/* ---- widget client of the main WebFrameWidget: cursor, IME state, tooltips.
 * (WebFrameWidget::create took a null client before, so cursor changes were
 * structurally dropped and the arrow never turned into an I-beam.) ---- */
class TinyWidgetClient : public blink::WebWidgetClient {
 public:
  explicit TinyWidgetClient(BlinkWebView* owner) : owner_(owner) {}
  void didInvalidateRect(const blink::WebRect&) override;
  void scheduleAnimation() override;
  bool allowsBrokenNullLayerTreeView() const override { return true; }
  blink::WebScreenInfo screenInfo() override;
  blink::WebRect windowRect() override;
  void didChangeCursor(const blink::WebCursorInfo&) override;
  void setToolTipText(const blink::WebString&, blink::WebTextDirection) override;
  void resetInputMethod() override;
  void closeWidgetSoon() override;
  void didFocus() override;
  void didBlur() override;

 private:
  BlinkWebView* owner_;
};

/* ---- frame client: navigation state, console, dialogs, child frames ---- */
class TinyFrameClient : public blink::WebFrameClient {
 public:
  explicit TinyFrameClient(BlinkWebView* owner) : owner_(owner) {}
  void didStartLoading(bool to_different_document) override;
  void didStopLoading() override;
  void didChangeLoadProgress(double) override;
  void didReceiveTitle(blink::WebLocalFrame*, const blink::WebString& title,
                       blink::WebTextDirection) override;
  void didFinishLoad(blink::WebLocalFrame*) override;
  void didFailLoad(blink::WebLocalFrame*, const blink::WebURLError&,
                   blink::WebHistoryCommitType) override;
  void didFailProvisionalLoad(blink::WebLocalFrame*, const blink::WebURLError&,
                              blink::WebHistoryCommitType) override;
  /* pushState / replaceState / location.hash: same document, new URL */
  void didNavigateWithinPage(blink::WebLocalFrame*, const blink::WebHistoryItem&,
                          blink::WebHistoryCommitType) override;
  void didCreateScriptContext(blink::WebLocalFrame*,
                              v8::Local<v8::Context> context,
                              int extensionGroup, int worldId) override;
  blink::WebFrame* createChildFrame(blink::WebLocalFrame* parent,
                                    blink::WebTreeScopeType,
                                    const blink::WebString& frame_name,
                                    blink::WebSandboxFlags,
                                    const blink::WebFrameOwnerProperties&) override;
  void frameDetached(blink::WebFrame*, blink::WebFrameClient::DetachType) override;
  blink::WebCookieJar* cookieJar(blink::WebLocalFrame*) override;
  blink::WebString userAgentOverride(blink::WebLocalFrame*) override;
  void didAddMessageToConsole(const blink::WebConsoleMessage&,
                              const blink::WebString& source_name,
                              unsigned source_line,
                              const blink::WebString& stack_trace) override;
  void runModalAlertDialog(const blink::WebString& message) override;
  bool runModalConfirmDialog(const blink::WebString& message) override;
  bool runModalPromptDialog(const blink::WebString& message,
                            const blink::WebString& default_value,
                            blink::WebString* actual_value) override;
  bool runModalBeforeUnloadDialog(bool is_reload,
                                  const blink::WebString& message) override;
  void showContextMenu(const blink::WebContextMenuData& data) override;

 private:
  BlinkWebView* owner_;
};

/* ---- client of a page popup widget (see OnCreatePopupMenu) ---- */
class TinyPopupClient : public blink::WebWidgetClient {
 public:
  explicit TinyPopupClient(BlinkWebView* owner) : owner_(owner) {}
  void setWindowRect(const blink::WebRect& rect) override;
  void didInvalidateRect(const blink::WebRect&) override;
  void scheduleAnimation() override;
  blink::WebScreenInfo screenInfo() override;
  void didChangeCursor(const blink::WebCursorInfo&) override;
  void setToolTipText(const blink::WebString&, blink::WebTextDirection) override;
  void show(blink::WebNavigationPolicy) override {}

 private:
  BlinkWebView* owner_;
};
/* Nested pump the debugger runs in while execution is paused. V8's break
 * handler blocks inside run(); without a client loop Blink dereferences a
 * null pointer on the first `debugger;` statement or breakpoint. The loop
 * keeps every live view (the DevTools window above all) rendering and the
 * debug transports serviced, so the front-end can send Debugger.resume. */
class BlinkWebView;

class TinyClientMessageLoop : public blink::WebDevToolsAgentClient::WebKitClientMessageLoop {
 public:
  TinyClientMessageLoop() : quit_(false), quit_requested_(false) {}
  void run() override;
  /* Blink flushes the Debugger.paused event (step 0 of its pause loop) BEFORE
   * calling run(): a client that resumes/steps from inside that flush asks us
   * to quit before the loop even starts. Remember it, like a message loop
   * remembers Quit() called before Run(). */
  void quitNow() override {
    quit_ = true;
    quit_requested_ = true;
  }

 private:
  bool quit_;
  bool quit_requested_;
};

static bool PumpTrace() {
  static const bool on = getenv("TINY_DEBUG_PUMP") != nullptr;
  return on;
}

/* TINY_DEBUG_CDP=1: trace protocol traffic and the debugger pause loop */
static bool CdpTrace() {
  static const bool on = getenv("TINY_DEBUG_CDP") != nullptr;
  return on;
}
/* TINY_DEBUG_GC=1: trace Blink-owned threads and the tasks GC posts to them */
static bool GcTrace() {
  static const bool on = getenv("TINY_DEBUG_GC") != nullptr;
  return on;
}

static void CdpLog(const char* dir, const std::string& json) {
  if (!CdpTrace()) return;
  fprintf(stderr, "[cdp%s] %s\n", dir, json.substr(0, (std::string::size_type)300).c_str());
  fflush(stderr);
}

/* CDP transport: everything the inspector backend emits funnels through
 * sendProtocolMessage, tagged with the session it belongs to. */
class TinyDevToolsClient : public blink::WebDevToolsAgentClient {
 public:
  explicit TinyDevToolsClient(BlinkWebView* owner) : owner_(owner) {}
  void sendProtocolMessage(int session_id, int call_id, const blink::WebString& response,
                           const blink::WebString& state) override;
  blink::WebDevToolsAgentClient::WebKitClientMessageLoop* createClientMessageLoop() override {
    return new TinyClientMessageLoop();
  }

 private:
  BlinkWebView* owner_;
};

/* Blink queues "interrupting" debugger commands (pause, breakpoints) and runs
 * them from V8's interrupt callback; the message travels in one of these.
 * (content's DevToolsAgentFilter does the same from its IO thread.) */
class TinyMessageDescriptor : public blink::WebDevToolsAgent::MessageDescriptor {
 public:
  TinyMessageDescriptor(blink::WebDevToolsAgent* agent, const blink::WebString& message)
      : agent_(agent), message_(message) {}
  blink::WebDevToolsAgent* agent() override { return agent_; }
  blink::WebString message() override { return message_; }

 private:
  blink::WebDevToolsAgent* agent_;
  blink::WebString message_;
};

/* A protocol command that arrives while a backend message is being delivered
 * (a client answering from inside the delivery callback - our DevTools
 * window and the remote debugger both do) must not be dispatched at
 * once: Blink clears its notification queue only after delivering it, so
 * the nested response flush would re-deliver the same event. Such commands
 * wait for the next pump task; the token keeps the view alive checkable. */
class BlinkWebView;
struct DeferredToken {
  int refs;
  BlinkWebView* view;  /* null once the view is destroyed */
};
class DeferredDispatchTask : public blink::WebTaskRunner::Task {
 public:
  explicit DeferredDispatchTask(DeferredToken* token, bool inbox)
      : token_(token), inbox_(inbox) {}
  void run() override;

 private:
  DeferredToken* token_;
  bool inbox_;  /* deliver backend messages; else run deferred client commands */
};

/* frees the DevTools window object after the user closed its window: the
 * front-end view is destroyed from inside WM_DESTROY, which is no moment to
 * delete the object that message is still being handled through */
class DeleteWindowTask : public blink::WebTaskRunner::Task {
 public:
  explicit DeleteWindowTask(TinyWebWindow* window) : window_(window) {}
  void run() override { tinyWebWindowDestroy(window_); }

 private:
  TinyWebWindow* window_;
};

class BlinkWebView : public WebViewImpl, public devtools::Target {
 public:
  /* native function bindings (M6) and devtools bridge state */
  struct BoundRef {
    BlinkWebView* self;
    std::string name;
  };
  std::map<std::string, std::pair<TinyBoundFn, void*>> bound_;
  std::vector<BoundRef*> bound_refs_;
  bool is_devtools_frontend_ = false;
  bool transparent_ = false;     /* TinyWebViewConfig.transparent */
  bool host_injected_ = false;
  BlinkWebView* devtools_target_ = nullptr;  /* fe -> inspected page */
  TinyWebWindow* fe_window_ = nullptr;       /* inspected page -> fe window */
  BlinkWebView* fe_view_ = nullptr;
  /* the embedder opened this page's DevTools window: F12 may open it again */
  bool devtools_used_ = false;
  /* when the DevTools window was asked for while the page was still loading
     (0: not pending); see OpenDevToolsWindow */
  double devtools_pending_since_ = 0.0;
  /* The DevTools window follows the page's window while the user has not
     moved it themselves (fe_user_placed_, see WindowMoved); fe_placing_ is
     set while the kernel moves it, fe_rect_ is where it was left then;
     fe_replant_ says the page's window moved while the DevTools window was
     minimised, so that it still has to be put beside the page (see Tick). */
  bool fe_user_placed_ = false;
  bool fe_placing_ = false;
  bool fe_replant_ = false;
  RECT fe_rect_ = {0, 0, 0, 0};

  BlinkWebView(const TinyWebViewConfig* config, TinyWebView* handle)
      : delegate_(config->delegate),
        handle_(handle),
        width_(config->width),
        height_(config->height),
        device_scale_(PickDeviceScale(config->device_scale_factor)),
        view_client_(this),
        widget_client_(this),
        popup_client_(this),
        frame_client_(this),
        devtools_client_(this),
        web_view_(nullptr),
        main_frame_(nullptr),
        widget_(nullptr),
        page_popup_(nullptr),
        popup_rect_(0, 0, 0, 0),
        popup_size_(),
        needs_begin_frame_(true),
        dirty_(true),
        loading_state_(TINY_LOAD_IDLE),
        progress_(0),
        click_count_(0),
        last_click_button_(blink::WebMouseEvent::ButtonNone),
        last_click_x_(0),
        last_click_y_(0),
        last_click_time_(0.0),
        cursor_type_(-1),
        ime_composing_(false),
        last_caret_x_(-1),
        last_caret_y_(-1),
        last_caret_h_(-1),
        last_input_type_(-1),
        next_sink_tag_(1),  /* remote sessions get tags 2..; 1 is the host */
        agent_attached_(false),
        remote_target_id_(0) {
    web_view_ = blink::WebView::create(&view_client_);
    main_frame_ = blink::WebLocalFrame::create(
        blink::WebTreeScopeType::Document, &frame_client_);
    web_view_->setMainFrame(main_frame_);
    transparent_ = config->transparent != 0;
    zoom_base_scale_ = device_scale_;
    /* the frame widget is where input events land; its client receives the
     * cursor / IME / tooltip notifications that used to be dropped on a
     * null client */
    widget_ = blink::WebFrameWidget::create(&widget_client_, web_view_, main_frame_);
    blink::WebSettings* settings = web_view_->settings();
    settings->setJavaScriptEnabled(true);
    settings->setLoadsImagesAutomatically(true);
    settings->setLocalStorageEnabled(true);
    settings->setJavaScriptCanOpenWindowsAutomatically(true);
    /* There is no compositor in this process. Blink's own compositor-less
     * embedders (DummyPageHolder, InspectorOverlay, workers) say so through
     * this switch; leaving it on makes compositing code half-initialise
     * against a layer tree view that does not exist. */
    settings->setAcceleratedCompositingEnabled(false);
    /* smooth scrolling animates through the compositor's animation curves
     * (Platform::compositorSupport()); without a compositor wheel and
     * programmatic scrolls must move instantly */
    settings->setEnableScrollAnimator(false);
    settings->setThreadedScrollingEnabled(false);
    settings->setTextAreasAreResizable(true);
    /* Windows Chrome opens the context menu on mouse-up, not mouse-down */
    settings->setShowContextMenuOnMouseUp(true);
    /* pages that declare no charset (common for legacy GBK/Big5 sites):
     * let Blink's detector pick the encoding from the content */
    /* Pages without a charset are read with the system's default: Chrome picks
     * it from the UI locale (GBK for zh-CN, Big5, Shift_JIS, EUC-KR) and
     * leaves the ICU detector off - it misreads short CJK pages as UTF-16. */
    settings->setUsesEncodingDetector(false);
    settings->setDefaultTextEncodingName(blink::WebString::fromUTF8(DefaultTextEncoding()));
    /* file:// pages may fetch file:// peers (bundled UIs like the devtools
     * frontend load everything over XHR); the tiny:// scheme can't do
     * same-origin XHR at all (opaque origin), so file + relaxed access is
     * the standard embedder route */
    settings->setAllowFileAccessFromFileURLs(true);
    settings->setAllowUniversalAccessFromFileURLs(true);
    ApplyFontSettings(settings, g_runtime ? &g_runtime->fonts : nullptr);
    /* TinyWebViewConfig.transparent: no base background, so whatever the page
       leaves unpainted shows the host through the alpha channel. The color is
       cleared as well (not only the "is transparent" switch), because Blink
       fills scrollbar corners with the base background color. Paint() clears
       the buffer to match. */
    if (transparent_) {
      web_view_->setIsTransparent(true);
      web_view_->setBaseBackgroundColor(0);
    }
    /* Blink scales its paint by the device scale factor itself
     * (PageWidgetDelegate::paintInternal); the host buffer stays in device
     * pixels and the layout viewport is in CSS pixels. */
    web_view_->setDeviceScaleFactor(static_cast<float>(device_scale_));
    web_view_->setDefaultPageScaleLimits(1.0f, 4.0f);
    web_view_->resize(blink::WebSize(CssWidth(), CssHeight()));
    /* A fresh view is the focused, active page: keyboard input must reach
     * its focused element without the host remembering a focus event
     * (content gets this from the widget's initial focus). */
    web_view_->setFocus(true);
    g_views.push_back(this);
    if (devtools::Enabled()) remote_target_id_ = devtools::AddTarget(this);
  }

  ~BlinkWebView() { Destroy(); }

  void Destroy() override {
    if (!web_view_) return;
    /* this view is the DevTools front-end of another page: that page delivers
     * into this view, so it has to forget it before anything below is freed */
    if (devtools_target_) devtools_target_->FrontendClosed(this);
    /* the protocol compatibility layer keeps state per remote client
       (tiny_compat.cc): this page's clients are gone with it */
    for (size_t i = 0; i < sinks_.size(); ++i)
      if (sinks_[i].kind == kSinkRemote) compat::SessionDetached(sinks_[i].ws_session);
    sinks_.clear();
    if (remote_target_id_) {
      devtools::RemoveTarget(remote_target_id_);
      remote_target_id_ = 0;
    }
    for (size_t i = 0; i < g_views.size(); ++i) {
      if (g_views[i] == this) {
        g_views.erase(g_views.begin() + i);
        break;
      }
    }
    /* the DevTools window shows this page: it goes away with it */
    if (fe_window_) {
      TinyWebWindow* window = fe_window_;
      fe_window_ = nullptr;
      if (fe_view_) fe_view_->devtools_target_ = nullptr;
      fe_view_ = nullptr;
      tinyWebWindowDestroy(window);
    }
    if (widget_) {
      widget_->close();
      widget_ = nullptr;
    }
    if (deferred_token_) {  /* pending deferrals find no view */
      deferred_token_->view = nullptr;
      if (--deferred_token_->refs == 0) delete deferred_token_;
      deferred_token_ = nullptr;
    }
    deferred_.clear();
    inbox_.clear();
    web_view_->close();  /* closes the main frame with it */
    web_view_ = nullptr;
    main_frame_ = nullptr;
  }

  tiny_status Resize(int w, int h) override {
    if (!web_view_ || w <= 0 || h <= 0) return TINY_ERR_INVALID_ARG;
    if (w == width_ && h == height_) return TINY_OK;
    width_ = w;
    height_ = h;
    web_view_->resize(blink::WebSize(CssWidth(), CssHeight()));
    dirty_ = true;
    needs_begin_frame_ = true;
    return TINY_OK;
  }

  double DeviceScaleFactor() override { return device_scale_; }
  TinyWebView* DevToolsView() override {
    return fe_window_ ? tinyWebWindowGetWebView(fe_window_) : nullptr;
  }

  int CssWidth() const { return DeviceToCss(width_); }
  int CssHeight() const { return DeviceToCss(height_); }
  int DeviceToCss(int v) const {
    return (v > 0) ? static_cast<int>(v / device_scale_ + 0.5) : 0;
  }

  tiny_status Tick(TinyTickReport* out) override {
    /* devtools frontend: inject the native entry AFTER load - the global
     * proxy gets replaced during document commit, wiping anything set at
     * didCreateScriptContext time. The frontend's Main connection is
     * established later still (async module loading), so this wins the
     * race. */
    if (is_devtools_frontend_ && !host_injected_ &&
        loading_state_ == TINY_LOAD_DONE && main_frame_) {
      host_injected_ = true;
      v8::Isolate::Scope isolate_scope(blink::mainThreadIsolate());
      v8::HandleScope handle_scope(blink::mainThreadIsolate());
      v8::Local<v8::Context> ctx = main_frame_->mainWorldScriptContext();
      if (!ctx.IsEmpty()) {
        v8::Context::Scope ctx_scope(ctx);
        v8::Local<v8::FunctionTemplate> ft = v8::FunctionTemplate::New(
            ctx->GetIsolate(), &BlinkWebView::EmbedderMsgTrampoline,
            v8::External::New(ctx->GetIsolate(), this));
        ctx->Global()->Set(
            v8::String::NewFromUtf8(ctx->GetIsolate(), "__tinyEmbedder"),
            ft->GetFunction());
      }
    }
    if (web_view_)
      devtools::Pump();  /* remote debugging server (ws clients) */
    g_pump->RunDueTasks();
    if (g_message_loop)
      g_message_loop->RunUntilIdle();
    if (web_view_ && needs_begin_frame_) {
      /* clear BEFORE beginFrame(): an rAF callback that asks for its next frame
         re-arms the flag from inside beginFrame()
         (ScriptedAnimationController::scheduleAnimationIfNeeded ->
         scheduleAnimation()). Clearing afterwards dropped that request, so a
         page animated by rAF alone stopped after its first frame; only pages
         with a CSS animation kept going, because their lifecycle update re-arms
         the flag after this point. */
      needs_begin_frame_ = false;
      web_view_->beginFrame(BlinkNow());
    }
    /* the DevTools front-end can zoom (Ctrl + / - / 0) once its embedder
       entry exists; the scopes above are closed by now */
    if (is_devtools_frontend_ && host_injected_ && !zoom_keys_installed_)
      zoom_keys_installed_ = EvalScriptRaw(ZoomKeysScript(zoom_factor_)) == TINY_OK;
    if (web_view_) {
      web_view_->updateAllLifecyclePhases();
      SyncPagePopup();
    }
    if (out) {
      out->struct_size = sizeof(TinyTickReport);
      out->needs_paint = dirty_;
      out->loading_state = loading_state_;
      out->progress = progress_;
    }
    dirty_ = false;
    PollImeCaret();
    if (agent_attached_ && main_frame_) {
      /* DevTools events queue up until a task observer flushes them; page
       * scripts run by the host (RunJS, input) are not pump tasks */
      blink::WebDevToolsAgentImpl* impl =
          static_cast<blink::WebLocalFrameImpl*>(main_frame_)->devToolsAgentImpl();
      if (impl) impl->flushPendingProtocolNotifications();
    }
    /* the overlay draws itself in Paint(); a change (hover moved to another
     * node, highlight cleared) must reach the host as a repaint request */
    if (blink::InspectorOverlay* overlay = Overlay()) {
      const unsigned generation = overlay->updateGeneration();
      if (generation != overlay_generation_) {
        overlay_generation_ = generation;
        dirty_ = true;
      }
    }
    /* The page's window moved while the DevTools window was minimised
       (WindowMoved): now that the window is back, it goes beside the page.
       Not from inside the window's own WM_WINDOWPOSCHANGED, but here. */
    if (fe_replant_ && fe_window_) {
      const HWND devtools = static_cast<HWND>(tinyWebWindowGetHandle(fe_window_));
      if (devtools && !IsIconic(devtools)) {
        fe_replant_ = false;
        PlaceDevToolsWindow();
      }
    }
    OpenPendingDevToolsWindow();
    return TINY_OK;
  }

  tiny_status Paint(TinyPaintInfo* io) override {
    if (!web_view_) return TINY_ERR_HANDLE_DEAD;
    SkImageInfo info = SkImageInfo::Make(io->width, io->height,
                                         kBGRA_8888_SkColorType,
                                         kPremul_SkAlphaType);
    SkSurface* surface =
        SkSurface::NewRasterDirect(info, io->buffer, io->stride_bytes);
    if (!surface) return TINY_ERR_OUT_OF_MEMORY;
    blink::WebCanvas* canvas = surface->getCanvas();
    if (transparent_)
      canvas->clear(SK_ColorTRANSPARENT);  /* Blink leaves the base background out */
    /* Blink requires a clean lifecycle at paint: FramePainter::paintContents
       starts with RELEASE_ASSERT(!frameView().needsLayout()), which kills the
       process in a release build. Nothing since the last Tick() is allowed to
       have touched the page by then, and two callers break that: host RunJS()
       (the script may well change the DOM) and, in the window layer, an input
       or IME message dispatched just before the WM_PAINT of the same pump.
       Run the lifecycle here - on a clean page it returns at once. */
    web_view_->updateAllLifecyclePhases();
    if (page_popup_) page_popup_->updateAllLifecyclePhases();
    web_view_->paint(canvas, blink::WebRect(0, 0, CssWidth(), CssHeight()));
    /* page popups (<select> list, color / date pickers) are their own
     * widgets: composite them over the view at the rect Blink asked for */
    if (page_popup_ && popup_rect_.width > 0 && popup_rect_.height > 0) {
      canvas->save();
      canvas->translate(popup_rect_.x * device_scale_, popup_rect_.y * device_scale_);
      canvas->scale(device_scale_, device_scale_);
      canvas->clipRect(SkRect::MakeXYWH(0, 0, popup_rect_.width, popup_rect_.height));
      canvas->drawColor(SK_ColorWHITE, SkXfermode::kSrc_Mode);
      page_popup_->paint(canvas, blink::WebRect(0, 0, popup_rect_.width, popup_rect_.height));
      canvas->restore();
    }
    /* inspector overlay last: hover highlight / paused banner above the page */
    if (blink::InspectorOverlay* overlay = Overlay()) {
      if (overlay->hasVisibleContent())
        overlay->paintSoftware(canvas, blink::IntRect(0, 0, CssWidth(), CssHeight()),
                             static_cast<float>(device_scale_));
    }
    surface->unref();
    io->dirty_x = 0;
    io->dirty_y = 0;
    io->dirty_w = io->width;
    io->dirty_h = io->height;
    return TINY_OK;
  }
  tiny_status LoadHTML(const char* utf8_html,
                       const char* utf8_base_url) override {
    if (!web_view_ || !utf8_html) return TINY_ERR_INVALID_ARG;
    GURL base(utf8_base_url && *utf8_base_url ? utf8_base_url
                                              : "http://tiny.blink/");
    main_frame_->loadHTMLString(
        blink::WebData(utf8_html, strlen(utf8_html)), blink::WebURL(base),
        blink::WebURL(), true);
    needs_begin_frame_ = true;
    SetLoading(TINY_LOAD_LOADING, 0);
    return TINY_OK;
  }

  tiny_status Stop() override { return TINY_ERR_UNSUPPORTED; }
  tiny_status Reload() override {
    if (!main_frame_) return TINY_ERR_HANDLE_DEAD;
    main_frame_->reload(false);
    needs_begin_frame_ = true;
    SetLoading(TINY_LOAD_LOADING, 0);
    return TINY_OK;
  }

  tiny_status LoadURL(const char* utf8_url) override {
    if (!web_view_ || !utf8_url) return TINY_ERR_INVALID_ARG;
    GURL url(utf8_url);
    if (!url.is_valid()) {
      SetError(TINY_ERR_INVALID_ARG, __FILE__, __LINE__, "bad url");
      return TINY_ERR_INVALID_ARG;
    }
    main_frame_->loadRequest(blink::WebURLRequest(blink::WebURL(url)));
    needs_begin_frame_ = true;
    SetLoading(TINY_LOAD_LOADING, 0);
    return TINY_OK;
  }

  /* ---- M6: native bindings ---- */
  tiny_status BindFunction(const char* name, TinyBoundFn fn,
                           void* user) override {
    if (!name || !*name) return TINY_ERR_INVALID_ARG;
    if (!fn) {
      bound_.erase(name);
      return TINY_OK;
    }
    bound_[name] = std::make_pair(fn, user);
    /* already-created main context: inject immediately (v8 needs scopes) */
    v8::Isolate::Scope isolate_scope(blink::mainThreadIsolate());
    v8::HandleScope handle_scope(blink::mainThreadIsolate());
    v8::Local<v8::Context> ctx = main_frame_->mainWorldScriptContext();
    if (!ctx.IsEmpty())
      InjectBinding(ctx, name);
    return TINY_OK;
  }

  tiny_status RunJS(const char* utf8_source, char** out_result) override {
    if (out_result) *out_result = nullptr;
    if (!main_frame_ || !utf8_source) return TINY_ERR_INVALID_ARG;
    /* blink expects the caller to have entered the isolate (content always
     * is); without this v8 ApiChecks "Cannot create a handle without a
     * HandleScope". */
    v8::Isolate::Scope isolate_scope(blink::mainThreadIsolate());
    v8::HandleScope handle_scope(blink::mainThreadIsolate());
    v8::Local<v8::Value> value = main_frame_->executeScriptAndReturnValue(
        blink::WebScriptSource(blink::WebString::fromUTF8(utf8_source)));
    if (value.IsEmpty()) {
      SetError(TINY_ERR_INTERNAL, __FILE__, __LINE__,
               "script threw or no context");
      return TINY_ERR_INTERNAL;
    }
    v8::String::Utf8Value utf8(value);
    const char* str = *utf8 ? *utf8 : "";
    if (out_result) {
      *out_result = new(std::nothrow) char[strlen(str) + 1];
      if (*out_result) strcpy(*out_result, str);
    }
    return TINY_OK;
  }

  /* ---- input. The public API speaks device pixels; Blink wants CSS px
   * (view coordinates). Field values follow content's Windows builders
   * (content/browser/renderer_host/input/web_input_event_builders_win.cc):
   * the same RawKeyDown -> Char -> KeyUp sequence Windows Chrome delivers. */

  static double MonoNow() {
    return (base::TimeTicks::Now() - base::TimeTicks()).InSecondsF();
  }
  static bool DelegateHas(const TinyWebViewDelegate* d, size_t offset) {
    return d && d->struct_size >= offset + sizeof(void*);
  }
#define TINY_DELEGATE(field) \
  (delegate_ && delegate_->field && DelegateHas(delegate_, offsetof(TinyWebViewDelegate, field)))

  /* while a page popup (<select> list, color/date picker) is open it owns
   * the mouse: Blink routes it in popup-local coordinates and cancels the
   * popup itself when the click lands outside */
  tiny_status PopupInput(const blink::WebInputEvent& e) {
    if (!page_popup_) return TINY_ERR_HANDLE_DEAD;
    page_popup_->handleInputEvent(e);
    dirty_ = true;
    return TINY_OK;
  }

  tiny_status Mouse(int type, int x, int y, int button, unsigned mods) override {
    if (!widget_) return TINY_ERR_HANDLE_DEAD;
    blink::WebMouseEvent e;
    e.type = type == TINY_MOUSE_DOWN
                 ? blink::WebInputEvent::MouseDown
                 : type == TINY_MOUSE_UP ? blink::WebInputEvent::MouseUp
                                         : blink::WebInputEvent::MouseMove;
    e.button = button == TINY_BUTTON_LEFT
                   ? blink::WebMouseEvent::ButtonLeft
                   : button == TINY_BUTTON_RIGHT
                         ? blink::WebMouseEvent::ButtonRight
                         : button == TINY_BUTTON_MIDDLE ? blink::WebMouseEvent::ButtonMiddle
                                                        : blink::WebMouseEvent::ButtonNone;
    e.x = e.windowX = e.globalX = DeviceToCss(x);
    e.y = e.windowY = e.globalY = DeviceToCss(y);
    e.modifiers = mods;
    e.timeStampSeconds = MonoNow();
    /* single/double/triple click: same button, within the double-click time
     * and inside the system double-click rectangle */
    bool cancel = abs(last_click_x_ - x) > GetSystemMetrics(SM_CXDOUBLECLK) / 2 ||
                  abs(last_click_y_ - y) > GetSystemMetrics(SM_CYDOUBLECLK) / 2 ||
                  (e.timeStampSeconds - last_click_time_) * 1000.0 >
                      GetDoubleClickTime();
    if (e.type == blink::WebInputEvent::MouseDown) {
      if (!cancel && e.button == last_click_button_) {
        ++click_count_;
      } else {
        click_count_ = 1;
        last_click_x_ = x;
        last_click_y_ = y;
      }
      last_click_time_ = e.timeStampSeconds;
      last_click_button_ = e.button;
    } else if (cancel) {
      click_count_ = 0;
      last_click_time_ = 0.0;
    }
    e.clickCount = click_count_;
    if (page_popup_) {
      e.x -= popup_rect_.x;
      e.y -= popup_rect_.y;
      return PopupInput(e);
    }
    widget_->handleInputEvent(e);
    return TINY_OK;
  }

  tiny_status MouseLeave() override {
    if (!widget_) return TINY_ERR_HANDLE_DEAD;
    blink::WebMouseEvent e;
    e.type = blink::WebInputEvent::MouseLeave;
    e.button = blink::WebMouseEvent::ButtonNone;
    e.timeStampSeconds = MonoNow();
    if (page_popup_) return PopupInput(e);
    widget_->handleInputEvent(e);
    return TINY_OK;
  }

  tiny_status MouseCaptureLost() override {
    if (widget_) widget_->mouseCaptureLost();
    return TINY_OK;
  }

  tiny_status Wheel(double dx_ticks, double dy_ticks, int x, int y,
                    unsigned mods) override {
    if (!widget_) return TINY_ERR_HANDLE_DEAD;
    blink::WebMouseWheelEvent e;
    e.type = blink::WebInputEvent::MouseWheel;
    e.button = blink::WebMouseEvent::ButtonNone;
    e.modifiers = mods;
    e.timeStampSeconds = MonoNow();
    e.x = e.windowX = e.globalX = DeviceToCss(x);
    e.y = e.windowY = e.globalY = DeviceToCss(y);
    /* Windows "lines per wheel notch" setting, 100/3 px per line: one notch
     * (120 delta units) scrolls 100 px at the default of 3 lines */
    const float kPixelsPerLine = 100.0f / 3.0f;
    unsigned long lines = 3, chars = 1;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    SystemParametersInfoW(SPI_GETWHEELSCROLLCHARS, 0, &chars, 0);
    if (lines == WHEEL_PAGESCROLL) {
      e.scrollByPage = true;
    } else if (dy_ticks != 0.0) {
      e.deltaY = static_cast<float>(dy_ticks * lines * kPixelsPerLine);
    }
    if (dx_ticks != 0.0)
      e.deltaX = static_cast<float>(dx_ticks * chars * kPixelsPerLine);
    e.wheelTicksX = static_cast<float>(dx_ticks);
    e.wheelTicksY = static_cast<float>(dy_ticks);
    if (page_popup_) {
      e.x -= popup_rect_.x;
      e.y -= popup_rect_.y;
      return PopupInput(e);
    }
    widget_->handleInputEvent(e);
    return TINY_OK;
  }

  /* WM_KEYDOWN / WM_SYSKEYDOWN -> TINY_KEY_DOWN, WM_KEYUP / WM_SYSKEYUP ->
   * TINY_KEY_UP. TINY_MOD_SYSTEM_KEY marks the WM_SYS* variants. */
  tiny_status KeyRaw(int type, unsigned vk, unsigned native_lparam,
                     unsigned mods) override {
    if (!widget_) return TINY_ERR_HANDLE_DEAD;
    /* F12 opens or closes the DevTools window, as in a browser - for a page
       whose DevTools the embedder has opened, which is what opts it in */
    if (type == TINY_KEY_DOWN && vk == VK_F12 && !(mods & TINY_MOD_AUTOREPEAT) &&
        DevToolsHotkey())
      return TINY_OK;
    blink::WebKeyboardEvent e;  /* the ctor sets size; do not memset */
    e.type = type == TINY_KEY_DOWN ? blink::WebInputEvent::RawKeyDown
                                   : blink::WebInputEvent::KeyUp;
    e.windowsKeyCode = static_cast<int>(vk);
    e.nativeKeyCode = static_cast<int>(native_lparam);
    e.modifiers = mods & ~TINY_MOD_SYSTEM_KEY;
    e.isSystemKey = (mods & TINY_MOD_SYSTEM_KEY) != 0;
    e.timeStampSeconds = MonoNow();
    if (e.type == blink::WebInputEvent::RawKeyDown) {
      /* content sets both to the VK code for RawKeyDown */
      e.text[0] = e.unmodifiedText[0] = static_cast<char16_t>(vk);
    }
    e.setKeyIdentifierFromWindowsKeyCode();
    e.domCode = DomCodeForVirtualKey(vk, static_cast<LPARAM>(native_lparam));
    e.domKey = DomKeyForCharacter(vk, static_cast<LPARAM>(native_lparam), mods);
    if (!e.domKey) {
      const char* name = DomKeyNameForVirtualKey(
          vk, (static_cast<LPARAM>(native_lparam) & (1L << 24)) != 0);
      if (name) e.domKey = DomKeyFromString(name);
    }
    if (page_popup_) return PopupInput(e);
    widget_->handleInputEvent(e);
    return TINY_OK;
  }

  /* WM_CHAR / WM_SYSCHAR / WM_IME_CHAR: one UTF-16 code unit. Always
   * deliver it - Blink decides whether the keydown already consumed it. */
  tiny_status CharEvent(unsigned utf16_unit, unsigned mods) override {
    if (!widget_) return TINY_ERR_HANDLE_DEAD;
    blink::WebKeyboardEvent e;
    e.type = blink::WebInputEvent::Char;
    e.windowsKeyCode = static_cast<int>(utf16_unit);
    e.text[0] = e.unmodifiedText[0] = static_cast<char16_t>(utf16_unit);
    e.modifiers = mods & ~TINY_MOD_SYSTEM_KEY;
    e.isSystemKey = (mods & TINY_MOD_SYSTEM_KEY) != 0;
    e.timeStampSeconds = MonoNow();
    e.domKey = DomKeyForChar(static_cast<unsigned short>(utf16_unit));
    if (page_popup_) return PopupInput(e);
    widget_->handleInputEvent(e);
    return TINY_OK;
  }

  /* legacy convenience: DOWN = RawKeyDown + Char (when `ch` is non-zero) */
  tiny_status Key(int type, unsigned vk, unsigned ch, unsigned mods) override {
    tiny_status st = KeyRaw(type, vk, 0, mods);
    if (st != TINY_OK || type != TINY_KEY_DOWN || !ch) return st;
    return CharEvent(ch, mods);
  }

  tiny_status Focus(int focused) override {
    if (!web_view_) return TINY_ERR_HANDLE_DEAD;
    /* WebView::setFocus (not the widget's): it also arms the IME and hides
     * open popups, so an editable really takes keyboard input */
    web_view_->setFocus(!!focused);
    if (!focused) ime_composing_ = false;
    return TINY_OK;
  }

  /* ---- IME: inline composition rendered by Blink itself ---- */
  tiny_status ImeSetComposition(const char* utf8_text, int caret_index) override {
    if (!web_view_ || !utf8_text) return TINY_ERR_INVALID_ARG;
    blink::WebString text = blink::WebString::fromUTF8(utf8_text);
    const int len = static_cast<int>(text.length());
    if (caret_index < 0 || caret_index > len) caret_index = len;
    blink::WebVector<blink::WebCompositionUnderline> underlines(
        static_cast<size_t>(len > 0 ? 1 : 0));
    if (len > 0)
      underlines[0] = blink::WebCompositionUnderline(0, static_cast<unsigned>(len),
                                                     0xFF000000, false, 0x00000000);
    web_view_->setComposition(text, underlines, caret_index, caret_index);
    ime_composing_ = len > 0;
    dirty_ = true;
    return TINY_OK;
  }

  tiny_status ImeCommit(const char* utf8_text) override {
    if (!web_view_) return TINY_ERR_INVALID_ARG;
    if (utf8_text && *utf8_text)
      web_view_->confirmComposition(blink::WebString::fromUTF8(utf8_text));
    else
      web_view_->confirmComposition();
    ime_composing_ = false;
    dirty_ = true;
    return TINY_OK;
  }

  tiny_status ImeCancel() override {
    if (!web_view_) return TINY_ERR_INVALID_ARG;
    blink::WebVector<blink::WebCompositionUnderline> none;
    web_view_->setComposition(blink::WebString(), none, 0, 0);
    ime_composing_ = false;
    dirty_ = true;
    return TINY_OK;
  }

  int ImeIsComposing() override { return ime_composing_ ? 1 : 0; }

  int TextInputType() override {
    return web_view_ ? static_cast<int>(web_view_->textInputType()) : 0;
  }

  tiny_status ExecuteCommand(const char* utf8_command) override {
    if (!main_frame_ || !utf8_command) return TINY_ERR_INVALID_ARG;
    return main_frame_->executeCommand(blink::WebString::fromUTF8(utf8_command))
               ? TINY_OK
               : TINY_ERR_INVALID_ARG;
  }

  /* ------------------------------------------------------- client glue */

  static double SystemDeviceScale() {
    HDC dc = GetDC(nullptr);
    if (!dc) return 1.0;
    int dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return dpi > 0 ? dpi / 96.0 : 1.0;
  }

  /* the scale is a process-wide fact for most hosts: explicit per-view value
   * > TinyConfig > the primary monitor's DPI (needs a DPI-aware process) */
  static double PickDeviceScale(double requested) {
    if (requested > 0.0) return requested;
    if (g_runtime && g_runtime->device_scale_factor > 0.0)
      return g_runtime->device_scale_factor;
    return SystemDeviceScale();
  }

  void OnInvalidateRect() { dirty_ = true; }
  void OnScheduleAnimation() { needs_begin_frame_ = true; }
  void OnWidgetFocusChanged(bool) { dirty_ = true; }

  /* window.screen.* ; rect in device-independent pixels like content */
  blink::WebScreenInfo GetScreenInfo() {
    blink::WebScreenInfo info;
    info.deviceScaleFactor = static_cast<float>(device_scale_);
    HDC dc = GetDC(nullptr);
    if (dc) {
      const int w = GetDeviceCaps(dc, DESKTOPHORZRES);
      const int h = GetDeviceCaps(dc, DESKTOPVERTRES);
      info.depth = GetDeviceCaps(dc, BITSPIXEL) * GetDeviceCaps(dc, PLANES);
      ReleaseDC(nullptr, dc);
      info.rect = blink::WebRect(0, 0, DeviceToCss(w), DeviceToCss(h));
    } else {
      info.rect = blink::WebRect(0, 0, CssWidth(), CssHeight());
    }
    RECT work = {0, 0, 0, 0};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
      info.availableRect = blink::WebRect(DeviceToCss(work.left), DeviceToCss(work.top),
                                          DeviceToCss(work.right - work.left),
                                          DeviceToCss(work.bottom - work.top));
    } else {
      info.availableRect = info.rect;
    }
    info.depthPerComponent = info.depth >= 24 ? 8 : info.depth / 3;
    return info;
  }

  blink::WebRect GetWindowRect() {
    return blink::WebRect(0, 0, CssWidth(), CssHeight());
  }

  blink::WebString GetAcceptLanguages() {
    if (g_runtime && !g_runtime->accept_languages.empty())
      return blink::WebString::fromUTF8(g_runtime->accept_languages);
    return blink::WebString::fromUTF8(services::AcceptLanguages());
  }

  /* Blink asks for a new cursor every time the mouse moves; only report
   * real changes so hosts do not flicker through SetCursor. */
  void OnCursor(const blink::WebCursorInfo& cursor) {
    if (static_cast<int>(cursor.type) == cursor_type_) return;
    cursor_type_ = static_cast<int>(cursor.type);
    if (TINY_DELEGATE(on_cursor))
      delegate_->on_cursor(delegate_->user, cursor_type_);
  }

  void OnTooltip(const blink::WebString& text) {
    tooltip_ = text.isNull() ? std::string() : text.utf8();
    if (TINY_DELEGATE(on_tooltip))
      delegate_->on_tooltip(delegate_->user, tooltip_.empty() ? nullptr : tooltip_.c_str());
  }

  /* Blink is resetting its input method state: drop the inline composition */
  void OnResetInputMethod() { ImeCancel(); }

  /* window.close() from script: Blink hands the decision to the embedder */
  void OnCloseRequested() {
    if (TINY_DELEGATE(on_close)) delegate_->on_close(delegate_->user);
  }

  /* ---- page popups: <select> lists and the color / date pickers are
   * separate widgets Blink creates through createPopupMenu(WebPopupTypePage).
   * A null answer crashes on the first <select> click. tiny composites the
   * popup into its own frame at the rect Blink reports through the popup's
   * WebWidgetClient::setWindowRect. */
  blink::WebWidget* OnCreatePopupMenu(blink::WebPopupType type) {
    if (type != blink::WebPopupTypePage) return nullptr;
    return blink::WebPagePopup::create(&popup_client_);
  }
  void OnPopupRect(const blink::WebRect& rect) {
    popup_rect_ = rect;
    dirty_ = true;
    /* content's RenderWidget::setWindowRect -> SetWindowRectSynchronously
     * answers the popup's requested window rect by resizing its widget;
     * WebPagePopupImpl::setWindowRect only stores + reports it. Without the
     * resize the popup's FrameView stays 0x0: FramePainter::paint clips both
     * the contents and the scrollbars to visibleContentRect, so nothing is
     * drawn and the popup composites as pure white. The size guard breaks
     * the loop - WebPagePopupImpl::resize calls setWindowRect back with the
     * same size once. web_view_->pagePopup() instead of the cached
     * page_popup_ because the popup reports its rect while initializing,
     * before the next SyncPagePopup syncs the member. */
    blink::WebPagePopup* popup = web_view_->pagePopup();
    if (popup && (rect.width != popup_size_.width || rect.height != popup_size_.height)) {
      popup_size_ = blink::WebSize(rect.width, rect.height);
      popup->resize(blink::WebSize(rect.width, rect.height));
    }
  }
  void SyncPagePopup() {
    blink::WebPagePopup* current = web_view_->pagePopup();
    if (current != page_popup_) {
      page_popup_ = current;
      dirty_ = true;
      /* forget the applied size: a reopened popup must be resized again
       * even when it asks for the same rect as the previous one */
      popup_size_ = blink::WebSize();
    }
    if (page_popup_) {
      page_popup_->beginFrame(BlinkNow());
      page_popup_->updateAllLifecyclePhases();
    }
  }

  /* window.open / target=_blank: the host supplies the new view */
  blink::WebView* OnCreateView(blink::WebLocalFrame*,
                               const blink::WebURLRequest& request,
                               const blink::WebWindowFeatures& features,
                               const blink::WebString& frame_name,
                               blink::WebNavigationPolicy policy, bool) {
    if (!TINY_DELEGATE(on_create_view)) return nullptr;
    const int w = features.width > 0 ? static_cast<int>(features.width) : width_;
    const int h = features.height > 0 ? static_cast<int>(features.height) : height_;
    TinyWebView* child = delegate_->on_create_view(delegate_->user, w, h);
    if (!child || !child->impl) return nullptr;
    BlinkWebView* view = static_cast<BlinkWebView*>(child->impl);
    if (!view->web_view_ || !view->main_frame_) return nullptr;
    if (!frame_name.isEmpty()) view->main_frame_->setName(frame_name);
    /* WebNavigationPolicyIgnore means "the embedder navigates the new view" */
    if (policy == blink::WebNavigationPolicyIgnore)
      view->LoadRequest(request);
    return view->web_view_;
  }

  void LoadRequest(const blink::WebURLRequest& request) {
    if (!main_frame_) return;
    main_frame_->loadRequest(request);
    needs_begin_frame_ = true;
    SetLoading(TINY_LOAD_LOADING, 0);
  }

  /* <input type=file>: delegate, else the window layer's native dialog, else
   * the selection stays empty (which is what the default would do anyway). */
  bool OnRunFileChooser(const blink::WebFileChooserParams& params,
                        blink::WebFileChooserCompletion* completion) {
    std::string accept;
    for (size_t i = 0; i < params.acceptTypes.size(); ++i) {
      if (i) accept += ",";
      accept += params.acceptTypes[i].utf8();
    }
    char* paths = nullptr;
    int count = 0;
    bool handled = false;
    if (TINY_DELEGATE(on_file_chooser)) {
      handled = delegate_->on_file_chooser(delegate_->user, params.multiSelect ? 1 : 0,
                                           accept.c_str(), &paths, &count) != 0;
    } else if (g_ui_hooks && g_ui_hooks->run_file_chooser) {
      handled = g_ui_hooks->run_file_chooser(params.multiSelect ? 1 : 0, accept.c_str(),
                                             &paths, &count) != 0;
    }
    blink::WebVector<blink::WebString> files;
    if (handled && paths && count > 0) {
      blink::WebVector<blink::WebString> list(static_cast<size_t>(count));
      const char* p = paths;
      for (int i = 0; i < count && *p; ++i) {
        list[i] = blink::WebString::fromUTF8(p);
        p += strlen(p) + 1;
      }
      files = list;
    }
    free(paths);
    completion->didChooseFile(files);
    return true;
  }

  /* iframes. Without createChildFrame every <iframe> is silently blank. */
  blink::WebFrame* OnCreateChildFrame(blink::WebLocalFrame* parent,
                                      blink::WebTreeScopeType scope,
                                      const blink::WebString&) {
    blink::WebLocalFrame* frame = blink::WebLocalFrame::create(scope, &frame_client_);
    parent->appendChild(frame);
    return frame;
  }
  void OnFrameDetached(blink::WebFrame* frame, bool remove) {
    if (remove && frame->parent()) frame->parent()->removeChild(frame);
    frame->close();
  }

  void OnConsoleMessage(const blink::WebConsoleMessage& message,
                        const blink::WebString& source_name, unsigned source_line,
                        const blink::WebString&) {
    if (TINY_DELEGATE(on_console))
      delegate_->on_console(delegate_->user, static_cast<int>(message.level),
                            message.text.utf8().c_str(), source_name.utf8().c_str(),
                            static_cast<int>(source_line));
  }

  /* ---- modal dialogs: delegate first, then the window layer's native
   * dialogs; with neither, alert() is silent and confirm/prompt answer the
   * safe default (false / unchanged text). ---- */
  void OnRunAlert(const blink::WebString& message) {
    const std::string text = message.utf8();
    if (TINY_DELEGATE(on_alert) &&
        delegate_->on_alert(delegate_->user, text.c_str()))
      return;
    if (g_ui_hooks && g_ui_hooks->show_alert) g_ui_hooks->show_alert(text.c_str());
  }
  bool OnRunConfirm(const blink::WebString& message) {
    const std::string text = message.utf8();
    int result = 0;
    if (TINY_DELEGATE(on_confirm) &&
        delegate_->on_confirm(delegate_->user, text.c_str(), &result))
      return result != 0;
    if (g_ui_hooks && g_ui_hooks->show_confirm)
      return g_ui_hooks->show_confirm(text.c_str()) != 0;
    return false;
  }
  bool OnRunPrompt(const blink::WebString& message,
                   const blink::WebString& default_value,
                   blink::WebString* actual_value) {
    const std::string text = message.utf8();
    const std::string def = default_value.utf8();
    char* value = nullptr;
    bool ok = false;
    if (TINY_DELEGATE(on_prompt)) {
      ok = delegate_->on_prompt(delegate_->user, text.c_str(), def.c_str(), &value) != 0;
    } else if (g_ui_hooks && g_ui_hooks->show_prompt) {
      ok = g_ui_hooks->show_prompt(text.c_str(), def.c_str(), &value) != 0;
    }
    if (ok) {
      *actual_value = blink::WebString::fromUTF8(value ? value : "");
      free(value);
      return true;
    }
    return false;
  }
  /* beforeunload: leave unless the host explicitly confirms staying */
  bool OnRunBeforeUnload(bool /*is_reload*/, const blink::WebString& message) {
    const std::string text = message.utf8();
    int result = 0;
    if (TINY_DELEGATE(on_confirm) &&
        delegate_->on_confirm(delegate_->user, text.c_str(), &result))
      return result == 0;
    return true;
  }

  void OnUrlChanged() {
    if (TINY_DELEGATE(on_url))
      delegate_->on_url(delegate_->user, CurrentUrl().c_str());
  }
  std::string CurrentUrl() {
    if (!main_frame_) return std::string();
    return GURL(main_frame_->document().url()).spec();
  }
  void OnLoadError(const blink::WebURLError& error, bool provisional) {
    if (TINY_DELEGATE(on_load_error))
      delegate_->on_load_error(delegate_->user,
                               GURL(error.unreachableURL).spec().c_str(),
                               provisional ? 1 : 0, error.reason,
                               error.localizedDescription.utf8().c_str());
  }

  /* ---- context menu ---- */
  void AddMenuItem(int type, const char* label, int action) {
    TinyContextMenuItem item;
    item.type = type;
    item.enabled = 1;
    item.checked = 0;
    item.action = action;
    if (label) {
      menu_labels_.push_back(label);
      item.utf8_label = menu_labels_.back().c_str();
    } else {
      item.utf8_label = nullptr;
    }
    menu_items_.push_back(item);
  }

  void OnShowContextMenu(const blink::WebContextMenuData& data) {
    menu_labels_.clear();
    menu_items_.clear();
    menu_custom_actions_.clear();
    context_menu_link_ = data.linkURL.isEmpty() ? std::string() : GURL(data.linkURL).spec();
    context_menu_point_ = blink::WebPoint(
        static_cast<int>(data.mousePosition.x * device_scale_ + 0.5),
        static_cast<int>(data.mousePosition.y * device_scale_ + 0.5));
    const int flags = data.editFlags;
    if (!context_menu_link_.empty()) {
      AddMenuItem(TINY_MENU_ITEM, "Open link in new window", TINY_ACTION_OPEN_LINK);
      AddMenuItem(TINY_MENU_ITEM, "Copy link address", TINY_ACTION_COPY_LINK);
      AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
    }
    if (data.hasImageContents) {
      AddMenuItem(TINY_MENU_ITEM, "Copy image", TINY_ACTION_COPY_IMAGE);
      AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
    }
    if (data.isEditable) {
      if (flags & blink::WebContextMenuData::CanUndo)
        AddMenuItem(TINY_MENU_ITEM, "Undo", TINY_ACTION_UNDO);
      if (flags & blink::WebContextMenuData::CanRedo)
        AddMenuItem(TINY_MENU_ITEM, "Redo", TINY_ACTION_REDO);
      if (flags & (blink::WebContextMenuData::CanUndo | blink::WebContextMenuData::CanRedo))
        AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
      if (flags & blink::WebContextMenuData::CanCut)
        AddMenuItem(TINY_MENU_ITEM, "Cut", TINY_ACTION_CUT);
      if (flags & blink::WebContextMenuData::CanCopy)
        AddMenuItem(TINY_MENU_ITEM, "Copy", TINY_ACTION_COPY);
      if (flags & blink::WebContextMenuData::CanPaste)
        AddMenuItem(TINY_MENU_ITEM, "Paste", TINY_ACTION_PASTE);
      if (flags & blink::WebContextMenuData::CanDelete)
        AddMenuItem(TINY_MENU_ITEM, "Delete", TINY_ACTION_DELETE);
      if (flags & (blink::WebContextMenuData::CanCut | blink::WebContextMenuData::CanCopy |
                   blink::WebContextMenuData::CanPaste | blink::WebContextMenuData::CanDelete))
        AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
      if (flags & blink::WebContextMenuData::CanSelectAll)
        AddMenuItem(TINY_MENU_ITEM, "Select all", TINY_ACTION_SELECT_ALL);
    } else if (!data.selectedText.isEmpty()) {
      AddMenuItem(TINY_MENU_ITEM, "Copy", TINY_ACTION_COPY);
    }
    /* items the page attached to its contextmenu event */
    for (size_t i = 0; i < data.customItems.size(); ++i) {
      const blink::WebMenuItemInfo& info = data.customItems[i];
      if (info.type == blink::WebMenuItemInfo::Separator) {
        AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
        continue;
      }
      if (info.type == blink::WebMenuItemInfo::SubMenu) continue;
      menu_custom_actions_.push_back(info.action);
      AddMenuItem(info.checked ? TINY_MENU_CHECK : TINY_MENU_ITEM, info.label.utf8().c_str(),
                  TINY_ACTION_CUSTOM_BASE + static_cast<int>(menu_custom_actions_.size()) - 1);
      if (!info.enabled) menu_items_.back().enabled = 0;
    }
    AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
    AddMenuItem(TINY_MENU_ITEM, "Reload", TINY_ACTION_RELOAD);
    AddMenuItem(TINY_MENU_SEPARATOR, nullptr, 0);
    AddMenuItem(TINY_MENU_ITEM, "Inspect", TINY_ACTION_INSPECT);

    TinyContextMenu menu;
    menu.x = context_menu_point_.x;
    menu.y = context_menu_point_.y;
    menu.item_count = static_cast<int>(menu_items_.size());
    menu.items = menu_items_.empty() ? nullptr : &menu_items_[0];
    menu.utf8_selected_text = data.selectedText.isEmpty() ? nullptr : data.selectedText.utf8().c_str();
    menu.utf8_link_url = context_menu_link_.empty() ? nullptr : context_menu_link_.c_str();
    menu.utf8_image_url = data.srcURL.isEmpty() ? nullptr : GURL(data.srcURL).spec().c_str();
    menu.is_editable = data.isEditable ? 1 : 0;
    const int handled = TINY_DELEGATE(on_context_menu)
                            ? delegate_->on_context_menu(delegate_->user, &menu)
                            : 0;
    if (!handled && g_ui_hooks && g_ui_hooks->show_context_menu) {
      const int action = g_ui_hooks->show_context_menu(&menu);
      if (action) ContextMenuAction(action);
    }
  }

  tiny_status ContextMenuAction(int action) override {
    switch (action) {
      case TINY_ACTION_UNDO: return ExecuteCommand("Undo");
      case TINY_ACTION_REDO: return ExecuteCommand("Redo");
      case TINY_ACTION_CUT: return ExecuteCommand("Cut");
      case TINY_ACTION_COPY: return ExecuteCommand("Copy");
      case TINY_ACTION_PASTE: return ExecuteCommand("Paste");
      case TINY_ACTION_DELETE: return ExecuteCommand("Delete");
      case TINY_ACTION_SELECT_ALL: return ExecuteCommand("SelectAll");
      case TINY_ACTION_RELOAD: return Reload();
      case TINY_ACTION_COPY_LINK:
        services::Clipboard()->writePlainText(
            blink::WebString::fromUTF8(context_menu_link_));
        return TINY_OK;
      case TINY_ACTION_OPEN_LINK: {
        if (context_menu_link_.empty()) return TINY_ERR_INVALID_ARG;
        if (TINY_DELEGATE(on_create_view)) {
          TinyWebView* child = delegate_->on_create_view(delegate_->user, width_, height_);
          if (child && child->impl) return child->impl->LoadURL(context_menu_link_.c_str());
        }
        return LoadURL(context_menu_link_.c_str());
      }
      case TINY_ACTION_INSPECT: {
        tiny_status st = OpenDevToolsWindow();
        if (main_frame_ && main_frame_->devToolsAgent())
          main_frame_->devToolsAgent()->inspectElementAt(context_menu_point_);
        return st;
      }
      default:
        break;
    }
    if (action >= TINY_ACTION_CUSTOM_BASE && web_view_) {
      const size_t index = static_cast<size_t>(action - TINY_ACTION_CUSTOM_BASE);
      if (index < menu_custom_actions_.size()) {
        web_view_->performCustomContextMenuAction(menu_custom_actions_[index]);
        return TINY_OK;
      }
    }
    return TINY_ERR_INVALID_ARG;
  }

  /* ---- IME caret tracking: tells the host where the candidate window
   * belongs (device px) and whether an editable has focus at all ---- */
  void PollImeCaret() {
    if (!widget_ || !web_view_) return;
    const int type = static_cast<int>(web_view_->textInputType());
    int cx = -1, cy = -1, ch = 0;
    if (type != static_cast<int>(blink::WebTextInputTypeNone)) {
      blink::WebRect anchor, focus;
      if (widget_->selectionBounds(anchor, focus)) {
        cx = static_cast<int>(focus.x * device_scale_);
        cy = static_cast<int>(focus.y * device_scale_);
        ch = static_cast<int>(focus.height * device_scale_);
      }
    }
    if (cx == last_caret_x_ && cy == last_caret_y_ && ch == last_caret_h_ &&
        type == last_input_type_)
      return;
    last_caret_x_ = cx;
    last_caret_y_ = cy;
    last_caret_h_ = ch;
    last_input_type_ = type;
    if (TINY_DELEGATE(on_ime_caret))
      delegate_->on_ime_caret(delegate_->user, cx, cy, ch);
  }

  tiny_status GetTooltip(const char** out_utf8) override {
    if (!out_utf8) return TINY_ERR_INVALID_ARG;
    *out_utf8 = tooltip_.c_str();
    return TINY_OK;
  }

  tiny_status RemoteDebuggingUrl(char** out_url) override {
    if (!out_url) return TINY_ERR_INVALID_ARG;
    *out_url = nullptr;
    const std::string url = devtools::WebSocketUrl(remote_target_id_);
    if (url.empty()) {
      SetError(TINY_ERR_UNSUPPORTED, __FILE__, __LINE__,
               "remote debugging is off (TinyConfig.remote_debugging_port)");
      return TINY_ERR_UNSUPPORTED;
    }
    *out_url = new char[url.size() + 1];
    memcpy(*out_url, url.c_str(), url.size() + 1);
    return TINY_OK;
  }

  /* ---- devtools (CDP). One inspector backend per view, any number of
   * clients: the host callback API, the DevTools window and remote
   * WebSocket clients. M49's agent has a single session, so with more than
   * one client attached every command id is tagged with its client on the
   * way in and untagged on the way out; events are broadcast. ---- */
  enum { kSinkRaw = 0, kSinkFrontend = 1, kSinkRemote = 2 };
  struct DevToolsSink {
    int kind;
    int tag;                   /* stable id encoded into command ids */
    int ws_session;            /* remote: ws session id, else 0 */
    TinyDevToolsMessageFn fn;  /* raw callback */
    void* user;
  };
  static const int kRawSessionId = 1;
  static const int kIdTagBase = 100000000;  /* client command ids stay below */

  /* commands deferred during a delivery (see DeferredToken above) */
  int delivering_ = 0;
  bool deferred_posted_ = false;
  DeferredToken* deferred_token_ = nullptr;
  struct DeferredItem {
    DevToolsSink sink;
    std::string msg;
    bool command;  /* client -> backend; else a ready-made reply/event */
  };
  std::vector<DeferredItem> deferred_;
  /* backend -> client messages wait here for a pump task (see OnProtocolMessage) */
  std::vector<std::string> inbox_;
  bool inbox_posted_ = false;

  DeferredToken* Token() {
    if (!deferred_token_) deferred_token_ = new DeferredToken{1, this};
    return deferred_token_;
  }
  void DeliverInbox() {
    inbox_posted_ = false;
    std::vector<std::string> batch;
    batch.swap(inbox_);
    for (size_t i = 0; i < batch.size(); ++i) ProcessProtocolMessage(batch[i]);
  }

  void DeferCommand(const DevToolsSink& sink, const std::string& msg) {
    DeferredItem item;
    item.sink = sink;
    item.msg = msg;
    item.command = true;
    Defer(item);
  }
  /* an embedder-side answer: the client's callback is registered only after
   * its send() returns, so never deliver inside the request (Chrome's
   * answers always arrive asynchronously over IPC) */
  void DeferReply(const DevToolsSink& sink, const std::string& json) {
    DeferredItem item;
    item.sink = sink;
    item.msg = json;
    item.command = false;
    Defer(item);
  }
  void Defer(const DeferredItem& item) {
    DeferredToken* token = Token();
    deferred_.push_back(item);
    if (deferred_posted_) return;
    deferred_posted_ = true;
    ++token->refs;
    PostTaskToCurrentPump(new DeferredDispatchTask(token, false));
  }
  void RunDeferred() {
    deferred_posted_ = false;
    std::vector<DeferredItem> batch;
    batch.swap(deferred_);
    for (size_t i = 0; i < batch.size(); ++i) {
      if (batch[i].command)
        DispatchFrom(batch[i].sink, batch[i].msg);
      else
        DeliverCompat(batch[i].sink, batch[i].msg);
    }
  }

  /* the agent (and its client) only exists after the embedder injects it
   * via WebLocalFrameImpl::setDevToolsAgentClient (internal header) */
  blink::WebDevToolsAgent* EnsureAgent() {
    if (!main_frame_) return nullptr;
    if (!main_frame_->devToolsAgent())
      static_cast<blink::WebLocalFrameImpl*>(main_frame_)->setDevToolsAgentClient(&devtools_client_);
    blink::WebDevToolsAgent* agent = main_frame_->devToolsAgent();
    if (agent && !agent_attached_) {
      agent_attached_ = true;
      agent->attach(blink::WebString::fromUTF8("tiny"), kRawSessionId);
    }
    return agent;
  }

  static const int kHostClientTag = 1;  /* all host callbacks share one identity */

  size_t AddSink(int kind, TinyDevToolsMessageFn fn, void* user, int ws_session) {
    for (size_t i = 0; i < sinks_.size(); ++i) {
      if (sinks_[i].kind == kind && sinks_[i].ws_session == ws_session &&
          sinks_[i].user == user) {
        sinks_[i].fn = fn;
        sinks_[i].user = user;
        return i;
      }
    }
    DevToolsSink sink;
    sink.kind = kind;
    sink.tag = kind == kSinkRaw ? kHostClientTag : ++next_sink_tag_;
    sink.ws_session = ws_session;
    sink.fn = fn;
    sink.user = user;
    sinks_.push_back(sink);
    return sinks_.size() - 1;
  }

  void RemoveSink(int kind, int ws_session) {
    for (size_t i = 0; i < sinks_.size(); ++i) {
      if (sinks_[i].kind == kind && sinks_[i].ws_session == ws_session) {
        sinks_.erase(sinks_.begin() + i);
        break;
      }
    }
    if (sinks_.empty() && main_frame_ && main_frame_->devToolsAgent()) {
      main_frame_->devToolsAgent()->detach();
      agent_attached_ = false;
    }
  }

  void Deliver(const DevToolsSink& sink, const std::string& json) {
    if (sink.kind == kSinkFrontend) {
      OnBackendMessage(json);
    } else if (sink.kind == kSinkRemote) {
      devtools::SendToSession(sink.ws_session, json.data(), json.size());
    } else if (sink.fn) {
      sink.fn(sink.user, json.c_str());
    }
  }

  /* one backend message to one client. Remote clients pass through the
     protocol compatibility layer first (tiny_compat.cc): it may rewrite the
     message, replace the backend's answer to a missing method, hold back
     what is its own, and puts the modern-protocol events next to the
     original ones. */
  void DeliverCompat(const DevToolsSink& sink, const std::string& json) {
    if (sink.kind != kSinkRemote) {
      Deliver(sink, json);
      return;
    }
    compat::Outgoing out = compat::OnBackendMessage(sink.ws_session, json);
    if (!out.drop) Deliver(sink, out.rewrite.empty() ? json : out.rewrite);
    for (size_t i = 0; i < out.extra.size(); ++i) Deliver(sink, out.extra[i]);
  }

  /* inspector backend -> clients (TinyDevToolsClient::sendProtocolMessage).
   * Blink calls this from inside its flush loop and clears the notification
   * queue only after that loop returns; delivering to the client here would
   * let any command the client answers with re-enter that loop and see the
   * same notification again (Debugger.paused -> client command -> response
   * flush -> same paused ...). So: queue it, deliver from a pump task. */
  void OnProtocolMessage(int /*session_id*/, const std::string& json) {
    CdpLog("<", json);
    ++delivering_;  /* nothing here may dispatch a command back into Blink */
    inbox_.push_back(json);
    if (!inbox_posted_) {
      inbox_posted_ = true;
      DeferredToken* token = Token();
      ++token->refs;
      PostTaskToCurrentPump(new DeferredDispatchTask(token, true));
    }
    --delivering_;
  }

  /* a pump task: Blink's flush loop has long returned, so a client callback
   * may run synchronous protocol round trips from here */
  void ProcessProtocolMessage(const std::string& json) {
    ++g_backend_msgs;
    scoped_ptr<base::Value> root = base::JSONReader::Read(json);
    base::DictionaryValue* dict = nullptr;
    int id = 0;
    const bool tagged = root && root->GetAsDictionary(&dict) &&
                        dict->GetInteger("id", &id) && id >= kIdTagBase;
    if (tagged) {
      const int tag = id / kIdTagBase;
      dict->SetInteger("id", id % kIdTagBase);
      std::string out;
      base::JSONWriter::Write(*dict, &out);
      for (size_t i = 0; i < sinks_.size(); ++i)
        if (sinks_[i].tag == tag) DeliverCompat(sinks_[i], out);
      return;
    }
    const bool is_response = dict && dict->HasKey("id");
    if (is_response) {
      /* untagged = sent before any second client existed: every host callback
       * sees it; a lone remote session does too */
      size_t matched = 0;
      for (size_t i = 0; i < sinks_.size(); ++i)
        if (sinks_[i].tag == kHostClientTag) {
          Deliver(sinks_[i], json);
          ++matched;
        }
      if (!matched && !sinks_.empty()) DeliverCompat(sinks_[0], json);
    } else {
      for (size_t i = 0; i < sinks_.size(); ++i) DeliverCompat(sinks_[i], json);
    }
  }

  /* the inspector overlay of this page (hover highlight in inspect mode, the
   * "Paused in debugger" banner, the layout editor); null until a client
   * attached */
  blink::InspectorOverlay* Overlay() {
    if (!main_frame_) return nullptr;
    blink::WebDevToolsAgentImpl* impl =
        static_cast<blink::WebLocalFrameImpl*>(main_frame_)->devToolsAgentImpl();
    return impl ? impl->overlay() : nullptr;
  }

  /* client -> inspector backend */
  void DispatchFrom(const DevToolsSink& sink, const std::string& msg) {
    /* remote clients: the protocol compatibility layer may rewrite the command
       and sends commands of its own in the client's name (tiny_compat.cc) */
    if (sink.kind == kSinkRemote) {
      compat::Incoming in = compat::OnClientCommand(sink.ws_session, msg);
      DispatchRaw(sink, in.rewrite.empty() ? msg : in.rewrite);
      for (size_t i = 0; i < in.own.size(); ++i) DispatchRaw(sink, in.own[i]);
      return;
    }
    DispatchRaw(sink, msg);
  }

  void DispatchRaw(const DevToolsSink& sink, const std::string& msg) {
    blink::WebDevToolsAgent* agent = EnsureAgent();
    if (!agent || msg.empty()) return;
    if (delivering_ > 0) {
      DeferCommand(sink, msg);
      return;
    }
    /* Blink's dispatcher assumes well-formed JSON-RPC with a numeric id and a
     * string method (Chrome's browser side validates before forwarding);
     * anything else would crash it, so answer with a protocol error here. */
    scoped_ptr<base::Value> root = base::JSONReader::Read(msg);
    base::DictionaryValue* dict = nullptr;
    base::Value* id_value = nullptr;
    const bool well_formed = root && root->GetAsDictionary(&dict) &&
                             dict->HasKey("method") && dict->Get("id", &id_value) &&
                             (id_value->IsType(base::Value::TYPE_INTEGER) ||
                              id_value->IsType(base::Value::TYPE_DOUBLE) ||
                              id_value->IsType(base::Value::TYPE_NULL));
    if (!well_formed) {
      std::string id_text = "null";
      if (dict && dict->Get("id", &id_value)) {
        if (id_value->IsType(base::Value::TYPE_INTEGER)) {
          int id = 0;
          if (dict->GetInteger("id", &id)) id_text = base::IntToString(id);
        } else if (id_value->IsType(base::Value::TYPE_STRING)) {
          std::string s;
          if (id_value->GetAsString(&s)) id_text = "\"" + JsonQuote(s) + "\"";
        }
      }
      DeferReply(sink, "{\"id\":" + id_text +
                           ",\"error\":{\"code\":-32700,\"message\":\"Parse error: not a "
                           "well-formed JSON-RPC message\"}}");
      return;
    }
    std::string out = msg;
    int id = 0;
    if (sinks_.size() > 1 && dict->GetInteger("id", &id) && id >= 0 && id < kIdTagBase) {
      /* several clients share one backend: tag command ids with the client */
      dict->SetInteger("id", sink.tag * kIdTagBase + id);
      base::JSONWriter::Write(*dict, &out);
    }
    if (HandleEmbedderCommand(sink, msg)) {  /* answers with the client's own id */
      CdpLog(">embedder", msg);
      return;
    }
    CdpLog(">", msg);
    blink::WebString webmsg = blink::WebString::fromUTF8(out.data(), out.size());
    /* pause / breakpoint commands are queued and run from V8's interrupt
     * callback (see TinyMessageDescriptor); dispatchOnInspectorBackend then
     * only drains that queue - without the enqueue the command is dropped */
    if (blink::WebDevToolsAgent::shouldInterruptForMessage(webmsg))
      blink::WebDevToolsAgent::interruptAndDispatch(kRawSessionId,
                                                    new TinyMessageDescriptor(agent, webmsg));
    agent->dispatchOnInspectorBackend(kRawSessionId, webmsg);
  }

  /* ---- the browser side of the protocol: tiny is the browser ----
   * Chrome answers these in content/ (protocol handlers); Blink's dispatcher
   * does not know them, so a bare embed must implement them itself. */
  static std::string JsonQuote(const std::string& utf8) {
    std::string out;
    for (size_t i = 0; i < utf8.size(); ++i) {
      const unsigned char c = static_cast<unsigned char>(utf8[i]);
      if (c == '"' || c == '\\') {
        out += '\\';
        out += static_cast<char>(c);
      } else if (c < 0x20) {
        out += base::StringPrintf("\\u%04x", static_cast<unsigned>(c));
      } else {
        out += static_cast<char>(c);
      }
    }
    return out;
  }

  void ReplyError(const DevToolsSink& sink, int id, int code, const char* message) {
    DeferReply(sink, "{\"id\":" + base::IntToString(id) + ",\"error\":{\"code\":" +
                         base::IntToString(code) + ",\"message\":\"" + JsonQuote(message) + "\"}}");
  }

  /* Emulation.setDeviceMetricsOverride: a viewport of |w|x|h| CSS px at |dsf| */
  void EmulateViewport(int w, int h, double dsf) {
    if (!web_view_) return;
    if (!viewport_emulated_) {
      real_width_ = width_;
      real_height_ = height_;
      real_scale_ = device_scale_;
      viewport_emulated_ = true;
    }
    device_scale_ = dsf > 0 ? dsf : real_scale_;
    web_view_->setDeviceScaleFactor(static_cast<float>(device_scale_));
    width_ = static_cast<int>(w * device_scale_ + 0.5);
    height_ = static_cast<int>(h * device_scale_ + 0.5);
    web_view_->resize(blink::WebSize(CssWidth(), CssHeight()));
    dirty_ = true;
    needs_begin_frame_ = true;
  }

  void ClearViewportEmulation() {
    if (!viewport_emulated_ || !web_view_) return;
    viewport_emulated_ = false;
    device_scale_ = real_scale_;
    web_view_->setDeviceScaleFactor(static_cast<float>(device_scale_));
    width_ = real_width_;
    height_ = real_height_;
    web_view_->resize(blink::WebSize(CssWidth(), CssHeight()));
    dirty_ = true;
    needs_begin_frame_ = true;
  }

  /* ---- DevTools window zoom: Ctrl + / - / 0, like Chrome's DevTools ----
   * The M49 front-end has no zoom of its own and its text is 11-12 CSS px.
   * Ctrl + makes one CSS pixel of the front-end cover more device pixels -
   * what a browser zoom does - and leaves the inspected page alone. */
  /* The zoom a DevTools window opens with when the user has not chosen one in
   * this process: 125%. The front-end's text is 12 CSS px - the size today's
   * DevTools uses - which on a 5K panel at Windows' 150% is two thirds the
   * physical size it has on a 96-dpi monitor; Chrome's DevTools gets zoomed to
   * 125% with Ctrl + on such a screen, and this window's Ctrl + does the same.
   * Ctrl + 0 is the user's "100%" and is remembered like any other choice. */
  static constexpr double kDefaultDevToolsZoom = 1.25;

  tiny_status SetZoom(double factor) {
    if (!web_view_ || factor < 0.2 || factor > 6.0) return TINY_ERR_INVALID_ARG;
    device_scale_ = zoom_base_scale_ * factor;
    zoom_factor_ = factor;
    web_view_->setDeviceScaleFactor(static_cast<float>(device_scale_));
    web_view_->resize(blink::WebSize(CssWidth(), CssHeight()));
    dirty_ = true;
    needs_begin_frame_ = true;
    return TINY_OK;
  }

  /* the zoom a DevTools window opens with: the one the user left it at
   * (Preferences()["tinyZoom"]), else the default. A stored 1.0 is a choice
   * like any other: 100%. */
  static double DevToolsZoomFactor() {
    const std::map<std::string, std::string>& prefs = Preferences();
    std::map<std::string, std::string>::const_iterator it = prefs.find("tinyZoom");
    if (it != prefs.end()) {
      const double factor = atof(it->second.c_str());
      if (factor >= 0.2 && factor <= 6.0) return factor;
    }
    return kDefaultDevToolsZoom;
  }

  void RestoreZoom() {
    const double factor = DevToolsZoomFactor();
    if (factor != 1.0) SetZoom(factor);
  }

  /* installed into the front-end's document once __tinyEmbedder exists; it
   * steps from the zoom the window currently has */
  static std::string ZoomKeysScript(double factor) {
    return std::string(
        "(function(){"
        "if(window.__tinyZoomKeys)return;"
        "window.__tinyZoomKeys=true;"
        "var levels=[0.33,0.5,0.67,0.75,0.8,0.9,1,1.1,1.25,1.5,1.75,2,2.5,3];"
        "var index=levels.indexOf(") + base::DoubleToString(factor) + ");"
        "if(index<0)index=levels.indexOf(1);"
        "document.addEventListener('keydown',function(event){"
        "if(!(event.ctrlKey||event.metaKey)||event.altKey)return;"
        "var key=event.key;"
        "var step=0;"
        "if(key==='+'||key==='=')step=1;"
        "else if(key==='-'||key==='_')step=-1;"
        "else if(key==='0')index=levels.indexOf(1);"
        "else return;"
        "event.preventDefault();"
        "event.stopImmediatePropagation();"
        "if(step)index=Math.max(0,Math.min(levels.length-1,index+step));"
        "window.__tinyEmbedder(JSON.stringify({method:'tinySetZoom',params:[levels[index]]}));"
        "},true);"
        "})();";
  }

  /* Page.captureScreenshot: what the host would blit, as PNG/JPEG base64 */
  std::string CaptureScreenshot(const std::string& format, double quality, std::string* b64) {
    if (!web_view_) return "no view";
    const int w = width_, h = height_;
    std::vector<unsigned char> pixels(static_cast<size_t>(w) * h * 4, 0xFF);
    TinyPaintInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.struct_size = sizeof(pi);
    pi.buffer = &pixels[0];
    pi.width = w;
    pi.height = h;
    pi.stride_bytes = w * 4;
    if (Paint(&pi) != TINY_OK) return "paint failed";
    std::string encoded;
    if (!EncodeImage(pixels.data(), w, h, format.c_str(), quality, &encoded))
      return "encode failed";
    base::Base64Encode(encoded, b64);
    return std::string();
  }

  /* returns true when the command was answered here */
  bool HandleEmbedderCommand(const DevToolsSink& sink, const std::string& msg) {
    scoped_ptr<base::Value> root = base::JSONReader::Read(msg);
    base::DictionaryValue* dict = nullptr;
    int id = 0;
    std::string method;
    if (!root || !root->GetAsDictionary(&dict) || !dict->GetInteger("id", &id) ||
        !dict->GetString("method", &method))
      return false;
    base::DictionaryValue* params = nullptr;
    dict->GetDictionary("params", &params);
    std::string result;
    if (method == "Emulation.setDeviceMetricsOverride") {
      int w = 0, h = 0;
      double dsf = 0;
      if (params) {
        params->GetInteger("width", &w);
        params->GetInteger("height", &h);
        params->GetDouble("deviceScaleFactor", &dsf);
      }
      if (w <= 0 || h <= 0) {
        ReplyError(sink, id, -32602, "Invalid parameters (width/height: integer value expected)");
        return true;
      }
      EmulateViewport(w, h, dsf);
      result = "{}";
    } else if (method == "Emulation.clearDeviceMetricsOverride") {
      ClearViewportEmulation();
      result = "{}";
    } else if (method == "Page.captureScreenshot") {
      std::string format = "png";
      double quality = 0;
      if (params) {
        params->GetString("format", &format);
        params->GetDouble("quality", &quality);
      }
      std::string b64;
      const std::string err = CaptureScreenshot(format, quality, &b64);
      if (!err.empty()) {
        ReplyError(sink, id, -32000, err.c_str());
        return true;
      }
      result = "{\"data\":\"" + b64 + "\"}";
    } else if (method == "Page.getNavigationHistory") {
      /* tiny keeps no navigation history: one entry, the current page */
      const std::string url = JsonQuote(CurrentUrl());
      const std::string title = main_frame_ ? JsonQuote(main_frame_->document().title().utf8()) : "";
      result = "{\"currentIndex\":0,\"entries\":[{\"id\":0,\"url\":\"" + url +
               "\",\"title\":\"" + title + "\",\"userTypedURL\":\"" + url + "\"}]}";
    } else if (method == "Page.navigateToHistoryEntry") {
      ReplyError(sink, id, -32000, "tiny keeps no navigation history");
      return true;
    } else if (method == "Network.setUserAgentOverride") {
      std::string ua;
      if (params && params->GetString("userAgent", &ua) && g_runtime) g_runtime->user_agent = ua;
      result = "{}";
    } else if (method == "Network.getCookies") {
      base::ListValue* urls = nullptr;
      std::string cookies_json = "[";
      bool first = true;
      if (params && params->GetList("urls", &urls)) {
        for (size_t i = 0; i < urls->GetSize(); ++i) {
          std::string url;
          if (!urls->GetString(i, &url)) continue;
          first = AppendCookiesJson(url, &cookies_json, first);
        }
      }
      cookies_json += "]";
      result = "{\"cookies\":" + cookies_json;
    } else if (method == "Network.canClearBrowserCookies" || method == "Network.canClearBrowserCache") {
      result = "{\"result\":false}";
    } else if (method == "Network.canEmulateNetworkConditions") {
      result = "{\"result\":false}";  /* no throttling / offline emulation */
    } else if (method == "Emulation.canEmulate") {
      /* the device-mode front-end probes this: tiny emulates the viewport
       * (setDeviceMetricsOverride) but has no touch / UA emulation yet */
      result = "{\"result\":false}";
    } else if (method == "ServiceWorker.enable" || method == "ServiceWorker.disable" ||
               method == "Security.disable") {
      result = "{}";  /* no service workers in tiny; nothing to report */
    } else if (method == "Security.enable") {
      /* the Security panel: Blink 49 has no Security agent (Chrome answers
       * from the browser). Report the connection's state once. */
      const bool secure = CurrentUrl().rfind("https://", 0) == 0;
      const std::string event =
          std::string("{\"method\":\"Security.securityStateChanged\",\"params\":{"
                      "\"securityState\":\"") + (secure ? "secure" : "neutral") +
          "\",\"schemeIsCryptographic\":" + (secure ? "true" : "false") +
          /* the front-end's SecurityPanel reads this object unconditionally */
          ",\"mixedContentStatus\":{\"ranMixedContent\":false,"
          "\"ranInsecureContentStyle\":false,\"ranInsecureContentScript\":false,"
          "\"displayedMixedContent\":false,\"displayedInsecureContentStyle\":false,"
          "\"displayedInsecureContentScript\":false}}}";
      for (size_t i = 0; i < sinks_.size(); ++i) DeferReply(sinks_[i], event);
      result = "{}";
    } else {
      return false;
    }
    DeferReply(sink, "{\"id\":" + base::IntToString(id) + ",\"result\":" + result + "}");
    return true;
  }

  /* "a=b; c=d" of |url| -> Network.Cookie objects appended to |json| */
  static bool AppendCookiesJson(const std::string& url, std::string* json, bool first) {
    const std::string jar = cookies::CookiesForURL(url);
    GURL g(url);
    const std::string domain = g.is_valid() ? g.host() : "";
    size_t pos = 0;
    while (pos < jar.size()) {
      size_t semi = jar.find(';', pos);
      const std::string pair = jar.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
      pos = semi == std::string::npos ? jar.size() : semi + 1;
      size_t eq = pair.find('=');
      if (eq == std::string::npos) continue;
      const std::string name = pair.substr(0, eq), value = pair.substr(eq + 1);
      if (!first) *json += ",";
      first = false;
      *json += "{\"name\":\"" + JsonQuote(name) + "\",\"value\":\"" + JsonQuote(value) +
               "\",\"domain\":\"" + JsonQuote(domain) + "\",\"path\":\"/\",\"size\":" +
               base::UintToString(static_cast<unsigned>(name.size() + value.size())) +
               ",\"httpOnly\":false,\"secure\":" + (g.SchemeIs("https") ? "true" : "false") +
               ",\"session\":true}";
    }
    return first;
  }

  tiny_status DevToolsAttach(TinyDevToolsMessageFn on_message,
                             void* user) override {
    if (!main_frame_) return TINY_ERR_HANDLE_DEAD;
    if (!on_message) return TINY_ERR_INVALID_ARG;
    if (!EnsureAgent()) return TINY_ERR_INTERNAL;
    AddSink(kSinkRaw, on_message, user, 0);
    return TINY_OK;
  }

  tiny_status DevToolsDispatch(const char* utf8_json) override {
    if (!main_frame_ || !utf8_json) return utf8_json ? TINY_ERR_HANDLE_DEAD : TINY_ERR_INVALID_ARG;
    for (size_t i = 0; i < sinks_.size(); ++i)
      if (sinks_[i].kind == kSinkRaw) {
        DispatchFrom(sinks_[i], utf8_json);
        return TINY_OK;
      }
    return TINY_ERR_INVALID_ARG;
  }

  tiny_status DevToolsDetach() override {
    RemoveSink(kSinkRaw, 0);
    return TINY_OK;
  }

  /* ---- remote debugging (tiny_devtools.h routes ws sessions here) ---- */
  std::string DebugTitle() override {
    return main_frame_ ? main_frame_->document().title().utf8() : std::string();
  }
  std::string DebugUrl() override { return CurrentUrl(); }
  void RemoteAttached(int session_id) override {
    if (!EnsureAgent()) return;
    AddSink(kSinkRemote, nullptr, nullptr, session_id);
    compat::SessionAttached(session_id);
  }
  void RemoteMessage(int session_id, const char* utf8, size_t len) override {
    for (size_t i = 0; i < sinks_.size(); ++i)
      if (sinks_[i].kind == kSinkRemote && sinks_[i].ws_session == session_id) {
        DispatchFrom(sinks_[i], std::string(utf8, len));
        return;
      }
  }
  void RemoteDetached(int session_id) override {
    RemoveSink(kSinkRemote, session_id);
    compat::SessionDetached(session_id);
  }

  /* ---- script bridge (devtools host + native bindings) ---- */
  tiny_status EvalScriptRaw(const std::string& code) {
    if (!main_frame_) return TINY_ERR_HANDLE_DEAD;
    v8::Isolate::Scope isolate_scope(blink::mainThreadIsolate());
    v8::HandleScope handle_scope(blink::mainThreadIsolate());
    main_frame_->executeScriptAndReturnValue(blink::WebScriptSource(
        blink::WebString::fromUTF8(code.data(), code.size())));
    return TINY_OK;
  }

  void InjectBinding(v8::Local<v8::Context> context, const std::string& name) {
    v8::Isolate* isolate = context->GetIsolate();
    v8::Context::Scope ctx_scope(context);
    BoundRef* ref = new BoundRef;
    ref->self = this;
    ref->name = name;
    bound_refs_.push_back(ref);
    v8::Local<v8::FunctionTemplate> ft = v8::FunctionTemplate::New(
        isolate, &BlinkWebView::BoundFnTrampoline,
        v8::External::New(isolate, ref));
    context->Global()->Set(
        v8::String::NewFromUtf8(isolate, name.data(), v8::String::kNormalString,
                                (int)name.size()),
        ft->GetFunction());
  }

  void OnScriptContext(v8::Local<v8::Context> context, int worldId) {
    if (worldId != 0) return;  /* main world only */
    v8::Isolate* isolate = context->GetIsolate();
    v8::Context::Scope ctx_scope(context);
    if (is_devtools_frontend_) {
      OutputDebugStringA(
          "[fe] script context created - injecting __tinyEmbedder\n");
      /* single native entry; the JS shim (tiny_host_shim.js, injected into
       * inspector.html by the loader) builds DevToolsHost on top of it, and
       * devtools.js builds DevToolsAPI/InspectorFrontendHost on top of that */
      v8::Local<v8::FunctionTemplate> ft = v8::FunctionTemplate::New(
          isolate, &BlinkWebView::EmbedderMsgTrampoline,
          v8::External::New(isolate, this));
      context->Global()->Set(v8::String::NewFromUtf8(isolate, "__tinyEmbedder"),
                             ft->GetFunction());
    }
    for (std::map<std::string, std::pair<TinyBoundFn, void*>>::iterator it =
             bound_.begin();
         it != bound_.end(); ++it)
      InjectBinding(context, it->first);
  }

  static void EmbedderMsgTrampoline(
      const v8::FunctionCallbackInfo<v8::Value>& info) {
    BlinkWebView* self = static_cast<BlinkWebView*>(
        info.Data().As<v8::External>()->Value());
    v8::String::Utf8Value u8(info[0]);
    self->OnEmbedderMessage(std::string(*u8 ? *u8 : "", u8.length()));
  }

  /* JSON.stringify(v) evaluated in the page's own context (v8 4.9 has no
   * JSON API). A TryCatch keeps a failing stringify (cyclic object) from
   * leaving a pending exception in the isolate. */
  static bool JsonStringify(v8::Isolate* isolate, v8::Local<v8::Value> v,
                            std::string* out) {
    v8::TryCatch try_catch(isolate);
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    v8::Local<v8::String> src = v8::String::NewFromUtf8(isolate, "JSON.stringify");
    v8::Local<v8::Script> script;
    if (!v8::Script::Compile(ctx, src).ToLocal(&script)) return false;
    v8::Local<v8::Value> fn;
    if (!script->Run(ctx).ToLocal(&fn) || !fn->IsFunction()) return false;
    v8::Local<v8::Value> argv[1] = {v};
    v8::Local<v8::Value> res;
    if (!fn.As<v8::Function>()->Call(ctx, ctx->Global(), 1, argv).ToLocal(&res))
      return false;
    if (!res->IsString()) return false;  /* undefined for functions */
    v8::String::Utf8Value u8(res);
    *out = std::string(*u8 ? *u8 : "", u8.length());
    return true;
  }

  /* v8 4.9 has no v8::JSON API: primitives are written out as JSON literals
   * (a JSON document is a valid JS literal, so eval-ing the result expression
   * in Script::Run is exact), objects and arrays go through the page's
   * JSON.stringify, what that cannot represent becomes null */
  static std::string MarshalArg(v8::Isolate* isolate, v8::Local<v8::Value> v) {
    if (v->IsUndefined() || v->IsNull()) return "null";
    if (v->IsString() || v->IsNumber() || v->IsBoolean()) {
      v8::String::Utf8Value u8(v);
      std::string s(*u8 ? *u8 : "", u8.length());
      if (v->IsString()) {
        /* escape into a JSON string literal */
        std::string q = "\"";
        for (size_t i = 0; i < s.size(); ++i) {
          char c = s[i];
          if (c == '"' || c == '\\') {
            q.push_back('\\');
            q.push_back(c);
          } else if ((unsigned char)c < 0x20) {
            char buf[8];
            _snprintf(buf, sizeof(buf), "\\u%04x", c);
            q += buf;
          } else {
            q.push_back(c);
          }
        }
        q.push_back('"');
        return q;
      }
      return s;
    }
    /* objects, arrays: the page's JSON.stringify (functions etc. -> null) */
    std::string json;
    if (JsonStringify(isolate, v, &json) && !json.empty()) return json;
    return "null";
  }

  static void BoundFnTrampoline(
      const v8::FunctionCallbackInfo<v8::Value>& info) {
    BoundRef* ref = static_cast<BoundRef*>(info.Data().As<v8::External>()->Value());
    std::map<std::string, std::pair<TinyBoundFn, void*>>::iterator it =
        ref->self->bound_.find(ref->name);
    if (it == ref->self->bound_.end()) return;
    v8::Isolate* isolate = info.GetIsolate();
    /* marshal JS args -> JSON array string */
    std::string args_json = "[";
    for (int i = 0; i < info.Length(); ++i) {
      if (i) args_json += ",";
      args_json += MarshalArg(isolate, info[i]);
    }
    args_json += "]";
    char* result = it->second.first(it->second.second, args_json.c_str());
    if (result) {
      v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
      /* a JSON object starts with '{': as a statement that is a block with
       * labels ("Unexpected token :"), so the value goes in parentheses */
      const std::string expr = std::string("(") + result + ")";
      v8::Local<v8::String> src =
          v8::String::NewFromUtf8(isolate, expr.c_str());
      v8::Local<v8::Script> script;
      v8::TryCatch try_catch(isolate);  /* a bad expression must not poison the next script */
      if (v8::Script::Compile(ctx, src).ToLocal(&script)) {
        v8::Local<v8::Value> v;
        if (script->Run(ctx).ToLocal(&v))
          info.GetReturnValue().Set(v);
      }
      free(result);
    }
  }

  /* ---- DevTools window embedder messages (devtools.js:
   * DevToolsAPI.sendMessageToEmbedder -> __tinyEmbedder(json)) ---- */
  static std::string JsonString(const std::string& s) {
    scoped_ptr<base::StringValue> value(new base::StringValue(s));
    std::string out;
    base::JSONWriter::Write(*value, &out);
    return out;
  }
  /* embedder message params are JSON values: ids arrive as numbers */
  static std::string ParamToString(base::ListValue* params, size_t index) {
    const base::Value* value = nullptr;
    if (!params || !params->Get(index, &value) || !value) return std::string();
    switch (value->GetType()) {
      case base::Value::TYPE_STRING: {
        std::string s;
        value->GetAsString(&s);
        return s;
      }
      case base::Value::TYPE_INTEGER: {
        int i = 0;
        value->GetAsInteger(&i);
        return std::to_string((long long)i);
      }
      case base::Value::TYPE_DOUBLE: {
        double d = 0;
        value->GetAsDouble(&d);
        return base::DoubleToString(d);
      }
      default:
        return std::string();
    }
  }
  void Ack(int id, const std::string& result_json) {
    EvalScriptRaw("DevToolsAPI.embedderMessageAck(" +
                  std::to_string((long long)id) + ", " + result_json + ");");
  }

  void OnEmbedderMessage(const std::string& json) {
    ++g_embedder_msgs;
    scoped_ptr<base::Value> root = base::JSONReader::Read(json);
    if (!root || !root->IsType(base::Value::TYPE_DICTIONARY)) return;
    base::DictionaryValue* dict = nullptr;
    root->GetAsDictionary(&dict);
    int id = 0;
    dict->GetInteger("id", &id);
    std::string method;
    dict->GetString("method", &method);
    base::ListValue* params = nullptr;
    dict->GetList("params", &params);
    if (method == "dispatchProtocolMessage") {
      const std::string msg = ParamToString(params, 0);
      /* protocol traffic from the front-end: forward to the inspected page
       * (no ack) */
      if (!msg.empty() && devtools_target_) devtools_target_->DispatchInternal(msg);
      return;
    }
    if (method == "requestFileSystems") {
      /* Not an ack but an EVENT the front-end waits for: until
       * fileSystemsLoaded arrives its IsolatedFileSystemManager stays
       * unloaded. tiny exposes no workspace folders. */
      EvalScriptRaw("DevToolsAPI.fileSystemsLoaded([]);");
      return;
    }
    if (method == "loadNetworkResource") {
      /* sourcemaps / resources the front-end fetches itself: answer from the
       * engine's own loader, then report the status */
      const std::string url = ParamToString(params, 0);
      const std::string stream = ParamToString(params, 2);
      std::string body;
      if (!url.empty() && DevToolsLoadResource(url, &body)) {
        const size_t kChunk = 32 * 1024;
        for (size_t off = 0; off < body.size(); off += kChunk) {
          EvalScriptRaw("DevToolsAPI.streamWrite(" + JsonString(stream) + ", " +
                        JsonString(body.substr(off, kChunk)) + ");");
        }
        if (body.empty())
          EvalScriptRaw("DevToolsAPI.streamWrite(" + JsonString(stream) + ", \"\");");
        Ack(id, "{\"statusCode\":200,\"headers\":{}}");
      } else {
        Ack(id, "{\"statusCode\":404,\"headers\":{}}");
      }
      return;
    }
    if (method == "save" || method == "append") {
      /* no file system access from the front-end: report the cancel */
      EvalScriptRaw("DevToolsAPI.canceledSaveURL(" + JsonString(ParamToString(params, 0)) + ");");
      return;
    }
    if (method == "getPreferences") {
      /* what the front-end asked to remember (see Preferences()) */
      base::DictionaryValue prefs;
      for (std::map<std::string, std::string>::const_iterator it = Preferences().begin();
           it != Preferences().end(); ++it)
        prefs.SetString(it->first, it->second);
      std::string json;
      base::JSONWriter::Write(prefs, &json);
      Ack(id, json);
      return;
    }
    if (method == "setPreference") {
      const std::string name = ParamToString(params, 0);
      if (!name.empty()) Preferences()[name] = ParamToString(params, 1);
      return;
    }
    if (method == "removePreference") {
      Preferences().erase(ParamToString(params, 0));
      return;
    }
    if (method == "clearPreferences") {
      Preferences().clear();
      return;
    }
    if (method == "tinySetZoom") {
      /* not a DevToolsAPI call: ZoomKeysScript() sends it (Ctrl + / - / 0) */
      double factor = 1.0;
      if (params) params->GetDouble(0, &factor);
      if (SetZoom(factor) == TINY_OK)
        Preferences()["tinyZoom"] = base::DoubleToString(factor);
      return;  /* nothing is waiting for an answer */
    }
    if (method == "inspectedURLChanged" && devtools_target_ &&
        devtools_target_->fe_window_) {
      /* the window is named after the page it shows, the way Chrome names it
         ("Developer Tools - <url>"); this view is the front-end */
      tinyWebWindowSetTitle(devtools_target_->fe_window_,
                            ("Developer Tools - " + ParamToString(params, 0)).c_str());
    }
    /* everything else (bringToFront/setIsDocked/inspectedURLChanged/...):
     * acknowledge with null so frontend callbacks resolve */
    Ack(id, "null");
  }

  /* the DevTools window sends a CDP command to its inspected page */
  void DispatchInternal(const std::string& msg) {
    for (size_t i = 0; i < sinks_.size(); ++i)
      if (sinks_[i].kind == kSinkFrontend) {
        DispatchFrom(sinks_[i], msg);
        return;
      }
  }

  /* backend protocol message -> frontend page */
  void OnBackendMessage(const std::string& json) {
    if (fe_view_) fe_view_->EvalScriptRaw("DevToolsAPI.dispatchMessage(" + json + ");");
  }

  /* What the DevTools front-end asks its embedder to remember - its theme, the
   * panel that was open, sidebar widths, console history - and, with it, what
   * this window itself remembers: the zoom and the place the user left it at.
   * Kept for the life of the process: the DevTools window can be closed and
   * opened again, and finds everything as it was. */
  static std::map<std::string, std::string>& Preferences() {
    static std::map<std::string, std::string> prefs;
    return prefs;
  }

  /* the DevTools window's place as FrontendClosed stored it: left/top of the
   * window and the size of its client area, all in device pixels */
  bool SavedDevToolsRect(RECT* rect) {
    const std::map<std::string, std::string>& prefs = Preferences();
    std::map<std::string, std::string>::const_iterator it = prefs.find("tinyDevToolsRect");
    if (it == prefs.end()) return false;
    long long v[4] = {0, 0, 0, 0};
    std::string number;
    size_t n = 0;
    for (size_t i = 0; i <= it->second.size() && n < 4; ++i) {
      const char c = i < it->second.size() ? it->second[i] : ',';
      if (c == ',' || c == ' ') {
        if (!number.empty()) v[n++] = _atoi64(number.c_str());
        number.clear();
      } else if (c == '-' || (c >= '0' && c <= '9')) {
        number += c;
      } else {
        return false;
      }
    }
    if (n != 4 || v[2] < 300 || v[3] < 200) return false;
    rect->left = static_cast<LONG>(v[0]);
    rect->top = static_cast<LONG>(v[1]);
    rect->right = static_cast<LONG>(v[0] + v[2]);
    rect->bottom = static_cast<LONG>(v[1] + v[3]);
    return true;
  }

  /* The DevTools front-end view of this page is being destroyed: its window
   * was closed. Forget it, drop its sink the way a remote client's is dropped
   * (the agent detaches with the last client), remember where the window was,
   * and free the window object once the message that closed it is done. */
  void FrontendClosed(BlinkWebView* fe) {
    if (fe_view_ == fe) fe_view_ = nullptr;
    if (g_active_fe == fe) g_active_fe = nullptr;
    for (size_t i = deferred_.size(); i > 0; --i)
      if (deferred_[i - 1].sink.kind == kSinkFrontend)
        deferred_.erase(deferred_.begin() + (i - 1));
    RemoveSink(kSinkFrontend, 0);
    TinyWebWindow* window = fe_window_;
    fe_window_ = nullptr;
    if (!window) return;
    HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(window));
    RECT outer;
    RECT client;
    memset(&outer, 0, sizeof(outer));
    memset(&client, 0, sizeof(client));
    /* (:: - WebViewImpl has a GetWindowRect of its own). A window the user
       never moved is not remembered: where it goes is worked out again from
       the page's window when it opens next */
    if (fe_user_placed_ && hwnd && !IsIconic(hwnd) && ::GetWindowRect(hwnd, &outer) &&
        GetClientRect(hwnd, &client) && client.right >= 300 &&
        client.bottom >= 200) {
      Preferences()["tinyDevToolsRect"] =
          std::to_string((long long)outer.left) + "," +
          std::to_string((long long)outer.top) + "," +
          std::to_string((long long)client.right) + "," +
          std::to_string((long long)client.bottom);
    }
    PostTaskToCurrentPump(new DeleteWindowTask(window));
  }

  /* F12 in a page or in its DevTools window (KeyRaw). With a window open, F12
   * closes it, as Chrome's does; closed, F12 opens it again - but only for a
   * page whose DevTools the embedder has opened, since it is the embedder that
   * decides whether a page has DevTools at all. Answers whether the key was
   * taken. */
  bool DevToolsHotkey() {
    BlinkWebView* page = devtools_target_ ? devtools_target_ : this;
    if (page->fe_window_) {
      HWND hwnd = static_cast<HWND>(tinyWebWindowGetHandle(page->fe_window_));
      /* posted, not done here: this runs inside the key message that window
         is delivering (WM_KEYDOWN -> Blink -> back into the kernel) */
      if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0, 0);
      return true;
    }
    return page->devtools_used_ && page->OpenDevToolsWindow() == TINY_OK;
  }

  /* ---- M4b: devtools in our own window, rendered by our own kernel ---- */
  tiny_status OpenDevToolsWindow() override {
    if (fe_window_ || devtools_pending_since_ > 0.0) {
      /* already open (or about to be): bring it in front, restored if it was
         minimised */
      HWND open = fe_window_ ? static_cast<HWND>(tinyWebWindowGetHandle(fe_window_)) : nullptr;
      if (open) {
        if (IsIconic(open)) ShowWindow(open, SW_RESTORE);
        SetForegroundWindow(open);
      }
      if (fe_window_) tinyWebWindowShow(fe_window_, 1);
      return TINY_OK;
    }
    /* A page that is still loading may yet move its window when its scripts
       run (an installer centres its own), and the DevTools window goes beside
       the page: wait for the load - but not past 1.5 s, a page that never
       finishes loading is just when DevTools is wanted. Tick() opens it. */
    if (loading_state_ == TINY_LOAD_LOADING && main_frame_) {
      devtools_pending_since_ = MonoNow();
      return TINY_OK;
    }
    return OpenDevToolsWindowNow();
  }

  /* The DevTools window opens for a page whose load was asked for and is not
   * done: when the load is done, or 1.5 s after the request at the latest. */
  void OpenPendingDevToolsWindow() {
    if (!(devtools_pending_since_ > 0.0) || fe_window_) return;
    if (loading_state_ != TINY_LOAD_DONE && MonoNow() - devtools_pending_since_ < 1.5) return;
    devtools_pending_since_ = 0.0;
    OpenDevToolsWindowNow();
  }

  /* Where the DevTools window goes by default. All sizes are CSS px - a
     window of that many *device* pixels on a 150% display is a two-thirds-
     size stamp with every panel crammed together. The front-end lays itself
     out in about 1200x800 CSS px at 100%, so the window shows that much at
     the zoom it opens with (DevToolsZoomFactor). It goes beside the
     inspected page: to the right of it when the monitor has room, else to
     its left, narrowed to what fits. With no page window, or no room beside
     it, it is centred on the page's monitor. x and y are where the window
     goes, frame included; out_scale is the device scale they are in. */
  void DevToolsDefaultPlace(int* x, int* y, int* width, int* height,
                           double* out_scale) {
    const double scale = EngineDeviceScale();
    const double zoom = DevToolsZoomFactor();
    *out_scale = scale;
    *width = static_cast<int>(1200 * zoom + 0.5);
    *height = static_cast<int>(800 * zoom + 0.5);
    *x = 120;
    *y = 120;
    POINT origin = {0, 0};
    RECT page = {0, 0, 0, 0};
    bool page_known = false;
    if (TinyWebWindow* page_window = internal::WindowOfView(delegate_)) {
      HWND page_hwnd = static_cast<HWND>(tinyWebWindowGetHandle(page_window));
      RECT rect;
      /* shown or not: a window already has the place it will be shown at */
      if (page_hwnd && !IsIconic(page_hwnd) && ::GetWindowRect(page_hwnd, &rect) &&
          rect.right > rect.left && rect.bottom > rect.top) {
        page = rect;
        page_known = true;
      }
    }
    MONITORINFO info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    const HMONITOR monitor =
        page_known ? MonitorFromRect(&page, MONITOR_DEFAULTTONEAREST)
                   : MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    if (GetMonitorInfoW(monitor, &info)) {
      const int work_w = info.rcWork.right - info.rcWork.left;
      const int work_h = info.rcWork.bottom - info.rcWork.top;
      const int css_w = static_cast<int>(work_w / scale + 0.5);
      const int css_h = static_cast<int>(work_h / scale + 0.5);
      if (*width > css_w * 85 / 100) *width = css_w * 85 / 100;
      if (*height > css_h * 85 / 100) *height = css_h * 85 / 100;
      int client_w = static_cast<int>(*width * scale + 0.5);
      const int client_h = static_cast<int>(*height * scale + 0.5);
      /* what fits, and where the window's edges are, is a matter of the whole
         window: a frame of its own sits around the client area (11 px of
         border on a side, 45 of caption on top, on a 150% display) */
      int outer_w = 0, outer_h = 0;
      DevToolsOuterSize(client_w, client_h, &outer_w, &outer_h);
      const int frame_w = outer_w - client_w;
      *x = info.rcWork.left + (work_w - outer_w) / 2;
      *y = info.rcWork.top + (work_h - outer_h) / 2;
      if (page_known) {
        const int gap = static_cast<int>(16 * scale + 0.5);
        /* not narrower than 760 CSS px of layout, whatever the zoom */
        const int min_w = static_cast<int>(760 * zoom * scale + 0.5);
        const int room_right = info.rcWork.right - page.right - gap;
        const int room_left = page.left - info.rcWork.left - gap;
        int side = 0;
        if (room_right >= outer_w)
          side = 1;
        else if (room_left >= outer_w)
          side = -1;
        else if (room_right - frame_w >= min_w || room_left - frame_w >= min_w)
          side = room_right >= room_left ? 1 : -1;
        if (side != 0) {
          const int room = side > 0 ? room_right : room_left;
          if (outer_w > room) outer_w = room;
          /* rounded down: a CSS width that came back one pixel over would
             eat into the gap */
          *width = static_cast<int>((outer_w - frame_w) / scale);
          *x = side > 0 ? page.right + gap : page.left - gap - outer_w;
          /* level with the top of the page, kept inside the work area */
          *y = page.top;
          if (*y + outer_h > info.rcWork.bottom)
            *y = info.rcWork.bottom - outer_h;
          if (*y < info.rcWork.top) *y = info.rcWork.top;
        }
      }
    }
  }

  /* The size of a DevTools window - frame included - around a client area of
   * client_w x client_h device px: what tinyWebWindowCreate makes of that
   * client size (tiny_window.cc, WS_OVERLAPPEDWINDOW). */
  static void DevToolsOuterSize(int client_w, int client_h, int* outer_w,
                                int* outer_h) {
    RECT rc = {0, 0, client_w, client_h};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    *outer_w = rc.right - rc.left;
    *outer_h = rc.bottom - rc.top;
  }

  /* Puts the DevTools window where DevToolsDefaultPlace says, now. Used
     when the page's own window moves or is resized: an installer starts as
     a splash that covers the screen and shrinks to its window afterwards,
     so where DevTools went when it opened is no longer beside anything. As
     long as the user has not moved the DevTools window themselves, it
     follows the page, the way a docked panel does. */
  void PlaceDevToolsWindow() {
    if (!fe_window_) return;
    int x = 0, y = 0, width = 0, height = 0;
    double scale = 1.0;
    DevToolsDefaultPlace(&x, &y, &width, &height, &scale);
    fe_placing_ = true;
    internal::MoveClientArea(fe_window_, x, y,
                             static_cast<int>(width * scale + 0.5),
                             static_cast<int>(height * scale + 0.5));
    fe_placing_ = false;
    fe_rect_ = DevToolsWindowRect();
  }

  /* this page's DevTools window, and its rect with the frame (a null / zero:
   * there is none. Only a page has one - the front-end view is shown BY that
   * window, so inside the front-end it is its page's fe_window_) */
  HWND DevToolsWindowHwnd() {
    return fe_window_ ? static_cast<HWND>(tinyWebWindowGetHandle(fe_window_)) : nullptr;
  }
  RECT DevToolsWindowRect() {
    RECT rect = {0, 0, 0, 0};
    const HWND hwnd = DevToolsWindowHwnd();
    if (hwnd) ::GetWindowRect(hwnd, &rect);
    return rect;
  }

  /* the window that shows this view moved or was resized (tiny_window.cc,
     WM_WINDOWPOSCHANGED of a real change). This view is the front-end: that
     was the user, unless the kernel is placing it right now - from then on
     the window stays where the user put it. This view is a page with its
     DevTools window open: that window follows (see PlaceDevToolsWindow). */
  void WindowMoved() {
    if (devtools_target_) {
      BlinkWebView* page = devtools_target_;
      if (page->fe_view_ != this) return;  /* no longer this page's front-end */
      const HWND self = page->DevToolsWindowHwnd();
      RECT now = {0, 0, 0, 0};
      if (self) ::GetWindowRect(self, &now);
      if (page->fe_placing_) {
        page->fe_rect_ = now;
        return;
      }
      /* minimised: not a move of the user's. The window is never moved while
         it is minimised (below), so where it comes back to is where fe_rect_
         has it - and that is no move either */
      if (self && IsIconic(self)) return;
      if (EqualRect(&now, &page->fe_rect_)) return;
      page->fe_rect_ = now;
      page->fe_user_placed_ = true;
      return;
    }
    if (!fe_window_ || fe_user_placed_) return;
    /* a page that is minimised has no side to be beside: the DevTools window
       stays where it is, and follows again when the page is back */
    TinyWebWindow* own = internal::WindowOfView(delegate_);
    const HWND own_hwnd = own ? static_cast<HWND>(tinyWebWindowGetHandle(own)) : nullptr;
    if (own_hwnd && IsIconic(own_hwnd)) return;
    /* A minimised DevTools window is not moved: it is not where it will come
       back to, and Windows keeps the place it restores to anyway (measured).
       It goes beside the page once it is back (Tick). */
    const HWND devtools = static_cast<HWND>(tinyWebWindowGetHandle(fe_window_));
    if (devtools && IsIconic(devtools)) {
      fe_replant_ = true;
      return;
    }
    PlaceDevToolsWindow();
  }

  /* what the window layer's SetWindowMovedHandler is given: the view whose
     window moved, was resized, was minimised or was restored */
  static void OnWindowMoved(TinyWebView* handle) {
    BlinkWebView* view = static_cast<BlinkWebView*>(ImplOf(handle));
    if (view) view->WindowMoved();
  }

  tiny_status OpenDevToolsWindowNow() {
    /* start the loopback server; the frontend needs a real http origin */
    int port = StartHttpServer(0);
    if (port < 0) return TINY_ERR_INTERNAL;
    g_http_port = port;
    if (!main_frame_) return TINY_ERR_HANDLE_DEAD;
    /* the front-end becomes a client of this view's inspector backend; the
     * host callback API and remote clients keep working beside it */
    if (!EnsureAgent()) return TINY_ERR_INTERNAL;
    AddSink(kSinkFrontend, nullptr, nullptr, 0);
    /* from now on a window that moves tells its view (WindowMoved) */
    internal::SetWindowMovedHandler(&BlinkWebView::OnWindowMoved);

    int x = 120, y = 120, width = 800, height = 600;
    double scale = EngineDeviceScale();
    DevToolsDefaultPlace(&x, &y, &width, &height, &scale);
    fe_user_placed_ = false;
    fe_replant_ = false;
    /* where the user last left this window, as long as that is still on a
     * monitor; a monitor that has since gone or a size that no longer fits
     * falls back to the default above. A place the user chose is kept: the
     * window does not follow the page's window from then on. */
    RECT saved;
    if (SavedDevToolsRect(&saved)) {
      MONITORINFO on;
      memset(&on, 0, sizeof(on));
      on.cbSize = sizeof(on);
      if (GetMonitorInfoW(MonitorFromRect(&saved, MONITOR_DEFAULTTONULL), &on)) {
        const int room_w = on.rcWork.right - saved.left - 20;
        const int room_h = on.rcWork.bottom - saved.top - 20;
        const int fit_w = static_cast<int>(room_w / scale);
        const int fit_h = static_cast<int>(room_h / scale);
        if (fit_w >= 400 && fit_h >= 300) {
          x = saved.left;
          y = saved.top;
          width = static_cast<int>((saved.right - saved.left) / scale + 0.5);
          height = static_cast<int>((saved.bottom - saved.top) / scale + 0.5);
          if (width > fit_w) width = fit_w;
          if (height > fit_h) height = fit_h;
          fe_user_placed_ = true;
        }
      }
    }

    TinyWebWindowConfig wc;
    memset(&wc, 0, sizeof(wc));
    wc.struct_size = sizeof(TinyWebWindowConfig);
    /* 0 is the window layer's "no position given" (CW_USEDEFAULT there): a
       window worked out to start at the screen's left edge keeps that edge */
    wc.x = x != 0 ? x : 1;
    wc.y = y;
    wc.width = width;
    wc.height = height;
    wc.size_is_logical = 1;
    /* named after the page it shows once the front-end reports it
       (inspectedURLChanged), as Chrome names its window */
    wc.utf8_title = "Developer Tools";
    fe_window_ = tinyWebWindowCreate(&wc);
    if (!fe_window_) return TINY_ERR_INTERNAL;
    fe_rect_ = DevToolsWindowRect();
    devtools_used_ = true;
    BlinkWebView* fe =
        static_cast<BlinkWebView*>(ImplOf(tinyWebWindowGetWebView(fe_window_)));
    fe_view_ = fe;
    fe->is_devtools_frontend_ = true;
    fe->devtools_target_ = this;
    /* the zoom the user chose for this window, else the default */
    fe->RestoreZoom();

    char fe_url[64];
    _snprintf(fe_url, sizeof(fe_url), "http://127.0.0.1:%d/inspector.html",
              port);
    fe->LoadURL(fe_url);
    g_active_fe = fe;
    tinyWebWindowShow(fe_window_, 1);
    return TINY_OK;
  }

  /* diag: probe the frontend's JS world (called via stat id 4) */
  static void ProbeFrontend() {
    if (!g_active_fe) return;
    g_active_fe->EvalScriptRaw(
        "try{document.title='I|main='+(typeof WebInspector.Main)+"
        "'|x='+(window.__tinyX||'none')+'|err='+(window.__tinyErr||'');}"
        "catch(e){document.title='EXC|'+e;}");
    std::string t = g_active_fe->fe_title_now();
    strncpy(g_fe_url, t.c_str(), sizeof(g_fe_url) - 1);
    g_fe_url[sizeof(g_fe_url) - 1] = 0;
  }

  std::string fe_title_now() {
    if (!main_frame_) return std::string();
    return main_frame_->document().title().utf8();
  }

  /* client callbacks */
  void SetLoading(int state, int progress) {
    loading_state_ = state;
    progress_ = progress;
    if (is_devtools_frontend_) {
      g_fe_load_state = state;
      if (state == TINY_LOAD_DONE && main_frame_) {
        std::string u = GURL(main_frame_->document().url()).spec();
        strncpy(g_fe_url, u.c_str(), sizeof(g_fe_url) - 1);
        char buf[300];
        _snprintf(buf, sizeof(buf), "[fe] done %s\n", g_fe_url);
        OutputDebugStringA(buf);
      }
    }
    if (TINY_DELEGATE(on_loading_state))
      delegate_->on_loading_state(delegate_->user, state, progress);
    if (state == TINY_LOAD_DONE && !is_devtools_frontend_) {
      /* remember navigated pages so :visited works within this process */
      const std::string url = CurrentUrl();
      if (!url.empty()) g_visited_links.insert(VisitedLinkHash(url));
    }
  }
  void OnTitleChanged(const blink::WebString& title) {
    if (!TINY_DELEGATE(on_title)) return;
    if (!title.isNull() && !title.isEmpty()) {
      std::string u8 = title.utf8();
      delegate_->on_title(delegate_->user, u8.c_str());
    }
  }

 private:
  const TinyWebViewDelegate* delegate_;
  TinyWebView* handle_;
  int width_, height_;        /* device pixels */
  bool viewport_emulated_ = false;  /* Emulation.setDeviceMetricsOverride */
  unsigned overlay_generation_ = 0;  /* last inspector overlay change we repainted */
  int real_width_ = 0, real_height_ = 0;
  double real_scale_ = 1.0;
  double device_scale_;
  double zoom_base_scale_ = 1.0;  /* DevTools front-end: the scale before Ctrl + / - */
  double zoom_factor_ = 1.0;      /* DevTools front-end: the zoom in effect */
  bool zoom_keys_installed_ = false;
  TinyViewClient view_client_;
  TinyWidgetClient widget_client_;
  TinyPopupClient popup_client_;
  TinyFrameClient frame_client_;
  TinyDevToolsClient devtools_client_;
  blink::WebView* web_view_;
  blink::WebLocalFrame* main_frame_;
  blink::WebFrameWidget* widget_;
  blink::WebPagePopup* page_popup_;
  blink::WebRect popup_rect_;   /* CSS px, view coordinates */
  blink::WebSize popup_size_;   /* last size this view's popup was resized to */
  bool needs_begin_frame_;
  bool dirty_;
  int loading_state_;
  int progress_;
  /* input state */
  int click_count_;
  blink::WebMouseEvent::Button last_click_button_;
  int last_click_x_, last_click_y_;
  double last_click_time_;
  int cursor_type_;
  bool ime_composing_;
  int last_caret_x_, last_caret_y_, last_caret_h_, last_input_type_;
  std::string tooltip_;
  /* context menu */
  std::vector<std::string> menu_labels_;
  std::vector<TinyContextMenuItem> menu_items_;
  std::vector<unsigned> menu_custom_actions_;
  std::string context_menu_link_;
  blink::WebPoint context_menu_point_;
  friend class TinyClientMessageLoop;

  /* devtools clients + remote debugging */
  std::vector<DevToolsSink> sinks_;
  int next_sink_tag_;
  bool agent_attached_;
  int remote_target_id_;

};

void DeferredDispatchTask::run() {
  if (token_->view) {
    if (inbox_)
      token_->view->DeliverInbox();
    else
      token_->view->RunDeferred();
  }
  if (--token_->refs == 0) delete token_;
}

/* ------------------------------------------------- client -> view glue */

void TinyClientMessageLoop::run() {
  if (quit_requested_) {  /* resumed from inside Blink's paused-event flush */
    quit_requested_ = false;
    quit_ = false;
    if (CdpTrace()) fprintf(stderr, "[cdp] pause loop skipped (resume preceded run)\n");
    return;
  }
  if (CdpTrace()) fprintf(stderr, "[cdp] pause loop enter\n");
  /* Blink deferred every frame when the pause began (ScopedPageLoadDeferrer);
   * the DevTools front-end is not the inspected page: un-defer it so its
   * timers and lazy module loads keep running (see tiny_blink.cc header) */
  for (size_t i = 0; i < g_views.size(); ++i) {
    BlinkWebView* v = g_views[i];
    if (!v->is_devtools_frontend_ || !v->main_frame_ || !v->web_view_) continue;
    blink::WebLocalFrameImpl* frame = static_cast<blink::WebLocalFrameImpl*>(v->main_frame_);
    if (frame->frame() && frame->frame()->document())
      frame->frame()->loader().setDefersLoading(false);
  }
  quit_ = false;
  while (!quit_) {
    g_pump->RunDueTasks();
    if (g_message_loop) g_message_loop->RunUntilIdle();
    tinyWebWindowPumpOnce();
    devtools::Pump();
    const double now = BlinkNow();
    for (size_t i = 0; i < g_views.size(); ++i) {
      BlinkWebView* v = g_views[i];
      if (!v->web_view_) continue;
      v->web_view_->beginFrame(now);
      v->web_view_->updateAllLifecyclePhases();
    }
    if (!quit_) Sleep(4);
  }
  quit_requested_ = false;
  if (CdpTrace()) fprintf(stderr, "[cdp] pause loop exit\n");
}

void TinyDevToolsClient::sendProtocolMessage(int session_id, int call_id,
                                             const blink::WebString& response,
                                             const blink::WebString& state) {
  (void)call_id;
  (void)state;
  if (owner_) owner_->OnProtocolMessage(session_id, response.utf8());
}

void TinyViewClient::didInvalidateRect(const blink::WebRect&) {
  owner_->OnInvalidateRect();
}
void TinyViewClient::scheduleAnimation() {
  owner_->OnScheduleAnimation();
}
blink::WebScreenInfo TinyViewClient::screenInfo() {
  return owner_->GetScreenInfo();
}
blink::WebRect TinyViewClient::windowRect() {
  return owner_->GetWindowRect();
}
void TinyViewClient::didChangeCursor(const blink::WebCursorInfo& cursor) {
  owner_->OnCursor(cursor);
}
void TinyViewClient::setToolTipText(const blink::WebString& text,
                                    blink::WebTextDirection) {
  owner_->OnTooltip(text);
}
void TinyViewClient::resetInputMethod() {
  owner_->OnResetInputMethod();
}
blink::WebWidget* TinyViewClient::createPopupMenu(blink::WebPopupType type) {
  return owner_->OnCreatePopupMenu(type);
}
blink::WebView* TinyViewClient::createView(
    blink::WebLocalFrame* creator, const blink::WebURLRequest& request,
    const blink::WebWindowFeatures& features, const blink::WebString& frame_name,
    blink::WebNavigationPolicy policy, bool suppress_opener) {
  return owner_->OnCreateView(creator, request, features, frame_name, policy,
                              suppress_opener);
}
blink::WebStorageNamespace* TinyViewClient::createSessionStorageNamespace() {
  return services::NewSessionStorageNamespace();
}
bool TinyViewClient::runFileChooser(const blink::WebFileChooserParams& params,
                                    blink::WebFileChooserCompletion* completion) {
  return owner_->OnRunFileChooser(params, completion);
}
blink::WebString TinyViewClient::acceptLanguages() {
  return owner_->GetAcceptLanguages();
}

void TinyWidgetClient::didInvalidateRect(const blink::WebRect&) {
  owner_->OnInvalidateRect();
}
void TinyWidgetClient::scheduleAnimation() {
  owner_->OnScheduleAnimation();
}
blink::WebScreenInfo TinyWidgetClient::screenInfo() {
  return owner_->GetScreenInfo();
}
blink::WebRect TinyWidgetClient::windowRect() {
  return owner_->GetWindowRect();
}
void TinyWidgetClient::didChangeCursor(const blink::WebCursorInfo& cursor) {
  owner_->OnCursor(cursor);
}
void TinyWidgetClient::setToolTipText(const blink::WebString& text,
                                      blink::WebTextDirection) {
  owner_->OnTooltip(text);
}
void TinyWidgetClient::resetInputMethod() {
  owner_->OnResetInputMethod();
}
void TinyViewClient::closeWidgetSoon() {
  owner_->OnCloseRequested();
}
void TinyWidgetClient::closeWidgetSoon() {
  owner_->OnCloseRequested();
}
void TinyWidgetClient::didFocus() {
  owner_->OnWidgetFocusChanged(true);
}
void TinyWidgetClient::didBlur() {
  owner_->OnWidgetFocusChanged(false);
}

void TinyFrameClient::didStartLoading(bool) {
  owner_->SetLoading(TINY_LOAD_LOADING, 0);
}
void TinyFrameClient::didStopLoading() {
  owner_->SetLoading(TINY_LOAD_DONE, 100);
}
void TinyFrameClient::didChangeLoadProgress(double progress) {
  owner_->SetLoading(TINY_LOAD_LOADING, static_cast<int>(progress * 100.0));
}
void TinyFrameClient::didReceiveTitle(blink::WebLocalFrame*,
                                      const blink::WebString& title,
                                      blink::WebTextDirection) {
  owner_->OnTitleChanged(title);
}
void TinyFrameClient::didFinishLoad(blink::WebLocalFrame*) {
  owner_->OnUrlChanged();
}
void TinyFrameClient::didFailLoad(blink::WebLocalFrame*,
                                  const blink::WebURLError& error,
                                  blink::WebHistoryCommitType) {
  owner_->OnLoadError(error, false);
}
void TinyFrameClient::didFailProvisionalLoad(blink::WebLocalFrame*,
                                             const blink::WebURLError& error,
                                             blink::WebHistoryCommitType) {
  owner_->OnLoadError(error, true);
}
void TinyFrameClient::didNavigateWithinPage(blink::WebLocalFrame*,
                                           const blink::WebHistoryItem&,
                                           blink::WebHistoryCommitType) {
  owner_->OnUrlChanged();
}
void TinyFrameClient::didCreateScriptContext(blink::WebLocalFrame*,
                                             v8::Local<v8::Context> context,
                                             int, int worldId) {
  owner_->OnScriptContext(context, worldId);
}
blink::WebFrame* TinyFrameClient::createChildFrame(
    blink::WebLocalFrame* parent, blink::WebTreeScopeType scope,
    const blink::WebString& frame_name, blink::WebSandboxFlags,
    const blink::WebFrameOwnerProperties&) {
  return owner_->OnCreateChildFrame(parent, scope, frame_name);
}
void TinyFrameClient::frameDetached(blink::WebFrame* frame,
                                    blink::WebFrameClient::DetachType type) {
  owner_->OnFrameDetached(frame, type == blink::WebFrameClient::DetachType::Remove);
}
blink::WebCookieJar* TinyFrameClient::cookieJar(blink::WebLocalFrame*) {
  return services::CookieJar();
}
blink::WebString TinyFrameClient::userAgentOverride(blink::WebLocalFrame*) {
  return blink::WebString::fromUTF8(g_runtime ? g_runtime->user_agent : "");
}
void TinyFrameClient::didAddMessageToConsole(const blink::WebConsoleMessage& message,
                                             const blink::WebString& source_name,
                                             unsigned source_line,
                                             const blink::WebString& stack_trace) {
  owner_->OnConsoleMessage(message, source_name, source_line, stack_trace);
}
void TinyFrameClient::runModalAlertDialog(const blink::WebString& message) {
  owner_->OnRunAlert(message);
}
bool TinyFrameClient::runModalConfirmDialog(const blink::WebString& message) {
  return owner_->OnRunConfirm(message);
}
bool TinyFrameClient::runModalPromptDialog(const blink::WebString& message,
                                           const blink::WebString& default_value,
                                           blink::WebString* actual_value) {
  return owner_->OnRunPrompt(message, default_value, actual_value);
}
bool TinyFrameClient::runModalBeforeUnloadDialog(bool is_reload,
                                                 const blink::WebString& message) {
  return owner_->OnRunBeforeUnload(is_reload, message);
}
void TinyFrameClient::showContextMenu(const blink::WebContextMenuData& data) {
  owner_->OnShowContextMenu(data);
}

void TinyPopupClient::setWindowRect(const blink::WebRect& rect) {
  owner_->OnPopupRect(rect);
}
void TinyPopupClient::didInvalidateRect(const blink::WebRect&) {
  owner_->OnInvalidateRect();
}
void TinyPopupClient::scheduleAnimation() {
  owner_->OnScheduleAnimation();
}
blink::WebScreenInfo TinyPopupClient::screenInfo() {
  return owner_->GetScreenInfo();
}
void TinyPopupClient::didChangeCursor(const blink::WebCursorInfo& cursor) {
  owner_->OnCursor(cursor);
}
void TinyPopupClient::setToolTipText(const blink::WebString& text,
                                     blink::WebTextDirection) {
  owner_->OnTooltip(text);
}
}  // namespace

const UiHooks* g_ui_hooks = nullptr;

/* -------------------------------------------------------- engine lifecycle */

/* Chrome 49's Windows UA: sites do content negotiation on it. */
std::string DefaultUserAgent() {
  return "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
         "(KHTML, like Gecko) Chrome/49.0.2623.112 Safari/537.36";
}

double SystemDpiScale() {
  HDC dc = GetDC(nullptr);
  if (!dc) return 1.0;
  int dpi = GetDeviceCaps(dc, LOGPIXELSX);
  ReleaseDC(nullptr, dc);
  return dpi > 0 ? dpi / 96.0 : 1.0;
}

/* Font backend configuration. With nothing said, Blink's FontCache keeps
 * s_useDirectWrite = false: GDI metrics, integer glyph advances, synthetic
 * bold. Chrome switches DirectWrite on for Vista+ (the FontCache then also
 * forces subpixel positioning on). It has to happen before the first font
 * is created - the FontCache singleton picks its Skia backend once. */
void ConfigureFontRendering() {
  blink::WebFontRendering::setUseDirectWrite(true);
  blink::WebFontRendering::setDeviceScaleFactor(static_cast<float>(SystemDpiScale()));
  /* -webkit-control text follows the system UI fonts like in Chrome */
  NONCLIENTMETRICSW metrics = {0};
  metrics.cbSize = sizeof(metrics);
  if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
    const int menu = metrics.lfMenuFont.lfHeight < 0 ? -metrics.lfMenuFont.lfHeight
                                                     : metrics.lfMenuFont.lfHeight;
    const int caption = metrics.lfSmCaptionFont.lfHeight < 0
                            ? -metrics.lfSmCaptionFont.lfHeight
                            : metrics.lfSmCaptionFont.lfHeight;
    const int status = metrics.lfStatusFont.lfHeight < 0 ? -metrics.lfStatusFont.lfHeight
                                                         : metrics.lfStatusFont.lfHeight;
    if (menu > 0) blink::WebFontRendering::setMenuFontMetrics(metrics.lfMenuFont.lfFaceName, menu);
    if (caption > 0)
      blink::WebFontRendering::setSmallCaptionFontMetrics(metrics.lfSmCaptionFont.lfFaceName, caption);
    if (status > 0)
      blink::WebFontRendering::setStatusFontMetrics(metrics.lfStatusFont.lfFaceName, status);
  }
}

/* engine start-up breadcrumbs: log_fn (INFO level) and, when TINY_VERBOSE is
 * set, stderr - a library must not chatter on the console of its host */
void EngLog(const char* fmt, ...) {
  char buf[160];
  va_list args;
  va_start(args, fmt);
  _vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  internal::Trace(buf, __FILE__, __LINE__);
  if (getenv("TINY_VERBOSE")) {
    fprintf(stderr, "[tiny][eng] %s\n", buf);
    fflush(stderr);
  }
}

void EngineInit() {
  if (g_engine_up) return;
  /* base singletons read the process command line (DetectLowEndDevice etc.)
   * - init it with an empty one before anything in base runs. */
  base::CommandLine::Init(0, nullptr);
  /* force-create TraceLog so TRACE_EVENT category slots get registered -
   * blink's Oilpan allocation path reads them; an unregistered slot is a
   * null deref. Content creates TraceLog during browser startup. */
  base::trace_event::TraceLog::GetInstance();
  /* ICU data (icudtl.dat next to the exe): without it ubrk word iterators
   * return null - clicking inside text crashed in findWordBoundary, and
   * CJK line breaking is subtly wrong. Content does this in the browser
   * process; standalone we do it here. */
  base::i18n::InitializeICU();
  InstallDiscardableAllocator();  /* image decoding allocates through it */
  /* A DPI-aware process is what makes GetDeviceCaps report the real monitor
   * DPI; a host that already picked a mode keeps it (the call just fails). */
  SetProcessDPIAware();
  /* process configuration from TinyConfig */
  if (g_runtime) {
    if (!g_runtime->data_dir.empty()) {
      g_data_dir = base::FilePath::FromUTF8Unsafe(g_runtime->data_dir);
      base::CreateDirectory(g_data_dir);
      cookies::SetStoragePath(
          g_data_dir.Append(FILE_PATH_LITERAL("cookies.txt")).AsUTF8Unsafe());
    }
    if (g_runtime->user_agent.empty()) g_runtime->user_agent = DefaultUserAgent();
    services::SetLocale(g_runtime->locale);
  }
  EngLog("alloc pump/thread/platform");
  /* gin::PerIsolateData ctor requires a ThreadTaskRunnerHandle on this
   * thread, i.e. a real base::MessageLoop. Content creates one on the
   * renderer main thread; we do the same here. Our own task pump (below)
   * serves the blink WebTaskRunner path and is drained in Tick; the
   * MessageLoop serves base/gin internals and is also pumped in Tick. */
  g_message_loop = new base::MessageLoop(base::MessageLoop::TYPE_DEFAULT);
  g_pump = new TinyTaskPump();
  g_thread = new TinyWebThread(g_pump);
  g_platform = new TinyPlatform();
  /* NOTE: do NOT touch v8 here. blink::initialize() goes through
   * gin::IsolateHolder::Initialize which creates the default v8 platform
   * itself; pre-setting one triggers V8 CHECK(!platform_). (Content avoids
   * this by letting gin run first - we do the same by simply not running.)
   * We DO have to map the external v8 startup blobs first - content does
   * this at renderer startup; without it g_mapped_natives stays null and
   * gin derefs it. Files are looked up next to the host executable. */
  EngLog("load v8 startup blobs");
  /* Chrome's renderer process turns this on at startup
   * (content/renderer/render_process_impl.cc) and Blink's GC hooks are
   * written for it: in a scavenge Blink's MinorGCUnmodifiedWrapperVisitor
   * marks the wrapper of every node that has event listeners "active" so
   * that it survives. V8 stores "active" and "partially dependent" in the
   * same flag bit; with the switch off that same bit means "not a scavenge
   * root", so the wrapper was collected by the very next scavenge, the
   * reference from it to the listener function went with it, and the first
   * major GC then freed the listener function: a page's anonymous listeners
   * stopped answering as soon as anything made the engine collect (opening
   * the DevTools window does). This V8 takes the exact length of the
   * switch, not -1. */
  static const char kScavengeFlag[] = "--scavenge_reclaim_unmodified_objects";
  v8::V8::SetFlagsFromString(kScavengeFlag, static_cast<int>(sizeof(kScavengeFlag) - 1));
  gin::V8Initializer::LoadV8Natives();
  gin::V8Initializer::LoadV8Snapshot();
  EngLog("blink::initialize (gin owns v8 startup)");
  blink::initialize(g_platform);
  /* font backend switches must precede the first font use (the FontCache
   * singleton picks its Skia backend once) but need WTF initialized */
  ConfigureFontRendering();
  /* Blink gates newer web features behind "experimental" switches; the
   * Chrome build turns on a selection of them. The ones here are what real
   * pages already rely on and need nothing this kernel lacks (no compositor,
   * no media): KeyboardEvent.key, {passive} listeners, element.scrollTop /
   * scrollLeft assignment, CSS grid, DOM iterators. */
  static const char* const kFeatures[] = {
      "KeyboardEventKey", "InputModeAttribute", "PassiveEventListeners",
      "ScrollTopLeftInterop", "CSSGridLayout", "IterableCollections"};
  for (size_t i = 0; i < sizeof(kFeatures) / sizeof(kFeatures[0]); ++i)
    blink::WebRuntimeFeatures::enableFeatureFromString(kFeatures[i], true);
  /* our own scheme: same-origin XHR for bundled UIs (devtools frontend
   * module loading dies on file:// because every file gets a unique
   * opaque origin). tiny://src/<path> maps onto the source tree. */
  blink::WebSecurityPolicy::registerURLSchemeAsLocal(
      blink::WebString::fromUTF8("tiny"));
  blink::WebSecurityPolicy::registerURLSchemeAsSecure(
      blink::WebString::fromUTF8("tiny"));
  /* file:// URLs each get a UNIQUE origin, so every file->file XHR counts
   * as cross-origin; DocumentThreadableLoader rejects non-CORS schemes
   * outright. Register both schemes as CORS-enabled and have our loader
   * send Access-Control-Allow-Origin: * (we control the whole pipeline). */
  blink::WebSecurityPolicy::registerURLSchemeAsCORSEnabled(
      blink::WebString::fromUTF8("tiny"));
  blink::WebSecurityPolicy::registerURLSchemeAsCORSEnabled(
      blink::WebString::fromUTF8("file"));
  if (g_runtime && g_runtime->remote_debugging_port != 0) {
    const int want = g_runtime->remote_debugging_port < 0 ? 0 : g_runtime->remote_debugging_port;
    if (devtools::Start(want))
      EngLog("remote debugging on 127.0.0.1:%d", devtools::Port());
    else
      EngLog("remote debugging failed to start");
  }
  EngLog("up");
  g_engine_up = true;
}

void EngineShutdown() {
  if (!g_engine_up) return;
  /* teardown diagnosis markers via OutputDebugString (cdb shows them;
   * console + CRT file IO are unreliable in this process) */
  struct StepMark {
    static void Mark(const char* s) { OutputDebugStringA(s); OutputDebugStringA("\n"); }
  };
  StepMark::Mark("stop remote debugging");
  devtools::Shutdown();
  StepMark::Mark("stop workers");
  /* worker threads must not run another Blink task once the teardown starts:
   * stop their pumps and let them exit (a SharedWorker the DevTools front-end
   * left behind used to crash inside blink::shutdown) */
  if (g_worker_threads) {
    std::vector<TinyWorkerThread*> workers;
    {
      std::lock_guard<std::mutex> lock(g_worker_mutex);
      workers = *g_worker_threads;
    }
    for (size_t i = 0; i < workers.size(); ++i) workers[i]->DetachAndLeak();
  }
  StepMark::Mark("blink::shutdown");
  blink::shutdown();  /* disposes the main isolate (V8PerIsolateData) */
  StepMark::Mark("v8 ShutdownPlatform");
  v8::V8::ShutdownPlatform();
  StepMark::Mark("delete platform/thread/pump");
  delete g_platform;
  delete g_thread;
  delete g_pump;
  StepMark::Mark("delete message loop");
  delete g_message_loop;
  g_platform = nullptr;
  g_thread = nullptr;
  g_pump = nullptr;
  g_message_loop = nullptr;
  g_engine_up = false;
  StepMark::Mark("shutdown done");
}

WebViewImpl* CreateBlinkWebView(const TinyWebViewConfig* config) {
  if (!g_engine_up) {
    SetError(TINY_ERR_NOT_INITIALIZED, __FILE__, __LINE__,
             "engine not up (tinyInitialize must run first)");
    return nullptr;
  }
  return new(std::nothrow) BlinkWebView(config, nullptr);
}

int RemoteDebuggingPort() {
  return devtools::Port();
}

double EngineDeviceScale() {
  return BlinkWebView::PickDeviceScale(g_runtime ? g_runtime->device_scale_factor : 0.0);
}

int64_t GetStat(int id) {
  if (id == TINY_STAT_DEVTOOLS_EMBEDDER_MSGS) return g_embedder_msgs;
  if (id == 2) return g_backend_msgs;
  if (id == 3) return g_fe_load_state;
  if (id == 4) BlinkWebView::ProbeFrontend();
  if (id == 5) return g_http_port;
  if (id == 6) return devtools::Port();
  if (id == 7) return static_cast<int64_t>(g_visited_links.size());
  return 0;
}
const char* GetFeUrl() { return g_fe_url; }

/* diag export for the selftest (unstable) */
extern "C" TINY_API const char* tinyFeUrlForDiag() { return g_fe_url; }


void PostTaskToCurrentPump(blink::WebTaskRunner::Task* task) {
  (t_current_pump ? t_current_pump : g_pump)->Post(task, 0);
}
void* CaptureCurrentPump() {
  return t_current_pump ? t_current_pump : g_pump;
}
void PostToCapturedPumpVoid(void* pump_v, void* task_v) {
  TinyTaskPump* pump = pump_v ? static_cast<TinyTaskPump*>(pump_v) : g_pump;
  pump->Post(static_cast<blink::WebTaskRunner::Task*>(task_v), 0);
}
void PostToCapturedPump(void* pump, blink::WebTaskRunner::Task* task) {
  (pump ? static_cast<TinyTaskPump*>(pump) : g_pump)->Post(task, 0);
}

void PostEngineTask(blink::WebTaskRunner::Task* task) {
  if (g_pump) g_pump->Post(task, 0);
}


std::wstring TreeBase() {
  return GetTreeBaseW();
}

}  // namespace internal
}  // namespace tiny
