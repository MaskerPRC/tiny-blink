/* tiny_compat - see tiny_compat.h. */

#include "tiny_compat.h"

#include <map>
#include <string>
#include <vector>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "base/values.h"

namespace tiny {
namespace compat {

namespace {

typedef std::map<int, std::string> PendingCommands;

/* Command ids for the layer's own commands: below the kernel's id tag base,
   and no real client numbers its commands anywhere near this. */
enum { kFirstOwnId = 90000000, kLastOwnId = 99999999 };

/* remember this many unanswered client commands (method per id, to answer
   the ones the backend does not know) */
enum { kMaxPending = 4096 };

/* what a command of the layer's own was for */
enum OwnPurpose {
  kOwnConsoleEnable,
  kOwnFrameTree,   /* learn the page's main frame */
  kOwnContextId,   /* learn the page's execution context id ... */
  kOwnContextUrl,  /* ... and its origin; then report both */
  kOwnIgnored
};

/* the object group the layer asks its remote objects in (released as soon as
   the layer is done with them) */
const char kOwnObjectGroup[] = "tiny.compat";

struct Session {
  PendingCommands pending;    /* client command id -> method */
  std::map<int, int> own;     /* the layer's command id -> OwnPurpose */
  bool console_enabled;       /* Console events were asked for */
  bool console_by_client;     /* ...by the client itself: it speaks the old protocol */
  bool runtime_enabled;       /* the client enabled Runtime */
  bool context_reported;      /* the client was told of a context */
  int probe_context_id;       /* what the layer's probe found */
  std::string main_frame_id;  /* for the context report's auxData */
  Session()
      : console_enabled(false), console_by_client(false), runtime_enabled(false),
        context_reported(false), probe_context_id(0) {}
};

/* Blink 49 comes up once per process; so do these */
typedef std::map<int, Session> Sessions;
Sessions& sessions() {
  static Sessions* sessions = new Sessions();
  return *sessions;
}

Session* Find(int session_id) {
  Sessions::iterator it = sessions().find(session_id);
  return it == sessions().end() ? nullptr : &it->second;
}

int g_next_own_id = kFirstOwnId;
int g_next_exception_id = 1;

bool IsOwnId(int id) { return id >= kFirstOwnId && id <= kLastOwnId; }

std::string OwnCommand(OwnPurpose purpose, const char* method,
                      const std::string& params = "{}", Session* session = nullptr) {
  if (g_next_own_id >= kLastOwnId) g_next_own_id = kFirstOwnId;
  const int id = ++g_next_own_id;
  if (session) session->own[id] = purpose;
  return "{\"id\":" + base::IntToString(id) + ",\"method\":\"" + method +
         "\",\"params\":" + params + "}";
}

std::string Write(const base::Value& value) {
  std::string json;
  base::JSONWriter::Write(value, &json);
  return json;
}

/* an event message for the client, taking `params` */
std::string Event(const char* method, base::DictionaryValue* params) {
  base::DictionaryValue event;
  event.SetString("method", method);
  event.Set("params", params);
  return Write(event);
}

bool StartsWith(const std::string& text, const char* prefix) {
  const std::string head(prefix);
  return text.size() >= head.size() && text.compare(0, head.size(), head) == 0;
}

/* copies `from_key` of one message part to `to_key` of another when present */
void CopyIf(const base::DictionaryValue* from, const std::string& from_key,
            base::DictionaryValue* to, const std::string& to_key) {
  const base::Value* value = nullptr;
  if (from && from->Get(from_key, &value) && value)
    to->Set(to_key, value->CreateDeepCopy());
}

/* ---- answers for methods the backend does not have -------------------- */

/* `{}` unless the front-end reads something out of the result: a shape it
   does not expect throws inside the front-end, so only fields the modern
   protocol defines go here. */
const struct {
  const char* method;
  const char* result;
} kAnswers[] = {
  {"CSS.getAnimatedStylesForNode", "{\"animatedStyles\":[],\"transitions\":[]}"},
  {"CSS.getEnvironmentVariables", "{\"environmentVariables\":[]}"},
  {"CSS.takeComputedStyleUpdates", "{\"updates\":[]}"},
  /* the fields below are read off the result without a look (found by
     running a real front-end against empty answers) */
  {"Network.emulateNetworkConditionsByRule", "{\"ruleIds\":[]}"},
  {"Network.fetchSchemefulSite", "{\"isSchemefulSite\":false}"},
  {"Page.getAppId", "{\"appId\":{}}"},
  {"Page.getAppManifest", "{\"url\":\"\",\"errors\":[],\"data\":null,\"parsed\":false}"},
  {"Page.getInstallabilityErrors", "{\"installabilityErrors\":[]}"},
  {"Page.getSiblingSubApps", "{\"subApps\":[]}"},
  {"Page.getSubApps", "{\"subApps\":[]}"},
  {"Runtime.getHeapUsage", "{\"usedSize\":0,\"totalSize\":0}"},
  {"Runtime.getIsolateId", "{\"id\":\"tiny-blink\"}"},
  {"Storage.getStorageKey", "{\"storageKey\":\"\"}"},
  {"Storage.getUsageAndQuota", "{\"usage\":0,\"quota\":0,\"usageBreakdown\":[]}"},
};

/* enabling or configuring what this engine does not have: a plain "ok" */
const char* const kAcknowledged[] = {
  "Accessibility.disable", "Accessibility.enable",
  "Audits.disable", "Audits.enable",
  "Autofill.disable", "Autofill.enable", "Autofill.setAddresses",
  "CSS.trackComputedStyleUpdates", "CSS.trackComputedStyleUpdatesForNode",
  "Debugger.setBlackboxPatterns",
  "DOMDebugger.setBreakOnCSPViolation",
  "Emulation.setFocusEmulationEnabled", "Emulation.setEmulatedVisionDeficiency",
  "Log.clear", "Log.disable", "Log.enable", "Log.startViolationsReport",
  "Log.stopViolationsReport",
  "Media.disable", "Media.enable",
  "Network.configureDurableMessages", "Network.enableDeviceBoundSessions",
  "Network.overrideNetworkState",
  "Network.setAttachDebugStack", "Network.setBlockedURLs",
  "Page.setAdBlockingEnabled",
  "Preload.disable", "Preload.enable",
  "Runtime.addBinding", "Runtime.removeBinding", "Runtime.runIfWaitingForDebugger",
  "Runtime.setAsyncCallStackDepth", "Runtime.setMaxCallStackSizeToCapture",
  "Target.setAutoAttach", "Target.setDiscoverTargets", "Target.setRemoteLocations",
  "WebAudio.disable", "WebAudio.enable",
};

/* the JSON of the result, or nullptr when the backend's error should stand */
const char* AnswerFor(const std::string& method) {
  for (size_t i = 0; i < sizeof(kAnswers) / sizeof(kAnswers[0]); ++i)
    if (method == kAnswers[i].method) return kAnswers[i].result;
  for (size_t i = 0; i < sizeof(kAcknowledged) / sizeof(kAcknowledged[0]); ++i)
    if (method == kAcknowledged[i]) return "{}";
  /* the Overlay domain does not exist here: its highlight calls are translated
     to DOM.* (see OnClientCommand), the rest can do nothing and succeed */
  if (StartsWith(method, "Overlay.")) return "{}";
  return nullptr;
}

/* ---- the modern events ------------------------------------------------ */

/* This backend sends call frames as a plain array; the modern protocol wraps
   them in an object. Null when the message has no such field. */
base::Value* ModernStack(const base::DictionaryValue* message, const char* key) {
  const base::Value* frames = nullptr;
  if (!message || !message->Get(key, &frames)) return nullptr;
  if (frames->IsType(base::Value::TYPE_DICTIONARY))
    return frames->CreateDeepCopy().release();
  if (!frames->IsType(base::Value::TYPE_LIST)) return nullptr;
  base::DictionaryValue* stack = new base::DictionaryValue();
  stack->Set("callFrames", frames->CreateDeepCopy());
  return stack;
}

void CopyStack(const base::DictionaryValue* message, const char* key,
               base::DictionaryValue* to) {
  base::Value* stack = ModernStack(message, key);
  if (stack) to->Set(key, stack);
}

std::string LogSource(const std::string& source) {
  if (source == "network" || source == "security" || source == "deprecation" ||
      source == "violation" || source == "worker" || source == "storage" ||
      source == "appcache" || source == "rendering" ||
      source == "content-blocker" || source == "xml")
    return source;
  return "other";
}

std::string Severity(const std::string& level) {
  if (level == "error") return "error";
  if (level == "warning") return "warning";
  if (level == "debug") return "verbose";
  return "info";
}

/* the type of a console call as the modern protocol names it. This backend
   files info, warning, error and debug calls under the plain type "log" and
   tells them apart by level only; a modern front-end shows them all as
   plain log lines unless the type says otherwise. */
std::string CallType(const std::string& type, const std::string& level) {
  const bool plain = type.empty() || type == "log" || type == "info" ||
                     type == "warning" || type == "error" || type == "debug";
  if (!plain) return type;  /* dir, table, trace, assert, groups ... */
  if (level == "info" || level == "warning" || level == "error" || level == "debug")
    return level;
  return "log";
}

/* "Uncaught ReferenceError: x is not defined" -> "ReferenceError" */
std::string ErrorName(const std::string& text) {
  const size_t at = StartsWith(text, "Uncaught ") ? 9 : 0;
  const size_t colon = text.find(':', at);
  if (colon == std::string::npos || colon == at) return "Error";
  return text.substr(at, colon - at);
}

/* Runtime.consoleAPICalled; `args` is taken over. `message` is the backend's
   ConsoleMessage when there is one (stack, context, time come from it). */
std::string CallEvent(const std::string& type, base::Value* args,
                      const base::DictionaryValue* message) {
  base::DictionaryValue* out = new base::DictionaryValue();
  out->SetString("type", type);
  out->Set("args", args);
  CopyIf(message, "executionContextId", out, "executionContextId");
  CopyIf(message, "timestamp", out, "timestamp");
  CopyStack(message, "stackTrace", out);
  CopyStack(message, "asyncStackTrace", out);
  return Event("Runtime.consoleAPICalled", out);
}

/* Runtime.exceptionThrown. The modern protocol splits "Uncaught <what went
   wrong>": `text` says that it was not caught, the exception's description
   says what it was; and its stackTrace is required - a front-end reads
   callFrames off it without looking. */
std::string ExceptionEvent(const std::string& text, const std::string& url,
                           int line, const base::DictionaryValue* message) {
  const bool uncaught = StartsWith(text, "Uncaught ");
  base::DictionaryValue* exception = new base::DictionaryValue();
  exception->SetString("type", "object");
  exception->SetString("className", ErrorName(text));
  exception->SetString("description", uncaught ? text.substr(9) : text);

  base::DictionaryValue* details = new base::DictionaryValue();
  details->SetInteger("exceptionId", g_next_exception_id++);
  details->SetString("text", uncaught ? "Uncaught" : text);
  details->SetInteger("lineNumber", line);
  int column = 0;
  if (message && message->GetInteger("column", &column))
    details->SetInteger("columnNumber", column);
  if (!url.empty()) details->SetString("url", url);
  base::Value* stack = ModernStack(message, "stackTrace");
  if (!stack) {
    base::DictionaryValue* none = new base::DictionaryValue();
    none->Set("callFrames", new base::ListValue());
    stack = none;
  }
  details->Set("stackTrace", stack);
  CopyIf(message, "executionContextId", details, "executionContextId");
  details->Set("exception", exception);

  base::DictionaryValue* out = new base::DictionaryValue();
  out->Set("exceptionDetails", details);
  CopyIf(message, "executionContextId", out, "executionContextId");
  CopyIf(message, "timestamp", out, "timestamp");
  return Event("Runtime.exceptionThrown", out);
}

/* Log.entryAdded: what the browser (not the page's script) has to say */
std::string LogEvent(const std::string& source, const std::string& severity,
                     const std::string& text, const std::string& url,
                     const base::DictionaryValue* message) {
  base::DictionaryValue* entry = new base::DictionaryValue();
  entry->SetString("source", source);
  entry->SetString("severity", severity);
  entry->SetString("text", text);
  if (!url.empty()) entry->SetString("url", url);
  CopyIf(message, "timestamp", entry, "timestamp");
  CopyStack(message, "stackTrace", entry);
  int line = 0;
  if (message && message->GetInteger("line", &line)) entry->SetInteger("lineNumber", line);
  base::DictionaryValue* out = new base::DictionaryValue();
  out->Set("entry", entry);
  return Event("Log.entryAdded", out);
}

/* Console.messageAdded -> the event a modern front-end listens for */
std::string TranslateConsoleMessage(const base::DictionaryValue& params) {
  const base::DictionaryValue* message = nullptr;
  if (!params.GetDictionary("message", &message)) return std::string();
  std::string source, level, type, text, url;
  message->GetString("source", &source);
  message->GetString("level", &level);
  message->GetString("type", &type);
  message->GetString("text", &text);
  message->GetString("url", &url);
  int line = 0;
  message->GetInteger("line", &line);
  if (source == "console-api") {
    base::Value* args = nullptr;
    const base::ListValue* parameters = nullptr;
    if (message->GetList("parameters", &parameters) && parameters) {
      args = parameters->CreateDeepCopy().release();
    } else {
      /* a formatted message without its arguments goes over as one string */
      base::ListValue* one = new base::ListValue();
      one->AppendString(text);
      args = one;
    }
    return CallEvent(CallType(type, level), args, message);
  }
  if (source == "javascript") return ExceptionEvent(text, url, line, message);
  return LogEvent(LogSource(source), Severity(level), text, url, message);
}

/* "http://host:port/path" -> "http://host:port"; empty when it is not a URL */
std::string OriginOf(const std::string& url) {
  const size_t scheme = url.find("://");
  if (scheme == std::string::npos) return std::string();
  const size_t end = url.find('/', scheme + 3);
  return end == std::string::npos ? url : url.substr(0, end);
}

/* the `result` object of an answer to the layer's own Runtime.evaluate (null
   when the answer is not one) */
const base::DictionaryValue* Evaluated(const base::DictionaryValue& message) {
  const base::DictionaryValue* result = nullptr;
  const base::DictionaryValue* remote = nullptr;
  if (!message.GetDictionary("result", &result) ||
      !result->GetDictionary("result", &remote))
    return nullptr;
  return remote;
}

/* The id of an evaluated object carries the id of its execution context
   ({"injectedScriptId":N,"id":M}); 0 when there is no such object. */
int ContextIdOf(const base::DictionaryValue& message) {
  const base::DictionaryValue* remote = Evaluated(message);
  std::string object_id;
  if (!remote || !remote->GetString("objectId", &object_id)) return 0;
  scoped_ptr<base::Value> handle = base::JSONReader::Read(object_id);
  base::DictionaryValue* ids = nullptr;
  int context_id = 0;
  if (!handle || !handle->GetAsDictionary(&ids) ||
      !ids->GetInteger("injectedScriptId", &context_id))
    return 0;
  return context_id;
}

/* The page's execution context, in a shape both protocols read: the old one
   looks for `id` and `frameId`, the modern one for `executionContextId` and
   auxData (which says which world it is - front-ends pick their default
   context by it). */
std::string ContextReport(int context_id, const std::string& url,
                         const std::string& frame_id) {
  const std::string origin = OriginOf(url);
  if (context_id <= 0 || origin.empty()) return std::string();

  base::DictionaryValue* aux = new base::DictionaryValue();
  aux->SetBoolean("isDefault", true);
  aux->SetString("type", "default");
  base::DictionaryValue* context = new base::DictionaryValue();
  context->SetInteger("id", context_id);
  context->SetInteger("executionContextId", context_id);
  context->SetString("origin", origin);
  context->SetString("name", "");
  if (!frame_id.empty()) {
    context->SetString("frameId", frame_id);
    aux->SetString("frameId", frame_id);
  }
  context->Set("auxData", aux);
  base::DictionaryValue* out = new base::DictionaryValue();
  out->Set("context", context);
  return Event("Runtime.executionContextCreated", out);
}

/* the id of the page's main frame, from an answer to Page.getResourceTree */
void RememberMainFrame(const base::DictionaryValue& response, Session* session) {
  const base::DictionaryValue* result = nullptr;
  const base::DictionaryValue* tree = nullptr;
  const base::DictionaryValue* frame = nullptr;
  std::string frame_id;
  if (response.GetDictionary("result", &result) &&
      result->GetDictionary("frameTree", &tree) && tree &&
      tree->GetDictionary("frame", &frame) && frame &&
      frame->GetString("id", &frame_id) && !frame_id.empty())
    session->main_frame_id = frame_id;
}

}  // namespace

void SessionAttached(int session_id) { sessions()[session_id] = Session(); }

void SessionDetached(int session_id) { sessions().erase(session_id); }

Incoming OnClientCommand(int session_id, const std::string& json) {
  Incoming out;
  scoped_ptr<base::Value> root = base::JSONReader::Read(json);
  base::DictionaryValue* command = nullptr;
  if (!root || !root->GetAsDictionary(&command)) return out;
  int id = 0;
  const bool has_id = command->GetInteger("id", &id);
  /* the layer's own command on its way to the backend */
  if (has_id && IsOwnId(id)) return out;
  std::string method;
  if (!command->GetString("method", &method)) return out;
  base::DictionaryValue* params = nullptr;
  command->GetDictionary("params", &params);

  Session* session = Find(session_id);
  if (has_id && session) {
    session->pending[id] = method;
    if (session->pending.size() > kMaxPending)
      session->pending.erase(session->pending.begin());
  }

  /* commands that moved to another domain */
  std::string moved;
  if (method == "Overlay.highlightNode") moved = "DOM.highlightNode";
  else if (method == "Overlay.hideHighlight") moved = "DOM.hideHighlight";
  else if (method == "Overlay.highlightFrame") moved = "DOM.highlightFrame";
  else if (method == "Overlay.setInspectMode") moved = "DOM.setInspectMode";
  else if (method == "Page.addScriptToEvaluateOnNewDocument") moved = "Page.addScriptToEvaluateOnLoad";
  else if (method == "Page.removeScriptToEvaluateOnNewDocument") moved = "Page.removeScriptToEvaluateOnLoad";

  /* commands that changed shape */
  bool reshaped = false;
  const base::DictionaryValue* location = nullptr;
  if (method == "Debugger.setBreakpointByUrl" && params &&
      params->GetDictionary("location", &location)) {
    /* the breakpoint's place moved into a `location` object (the arguments
       are the same otherwise) */
    CopyIf(location, "scriptId", params, "scriptId");
    CopyIf(location, "url", params, "url");
    CopyIf(location, "urlRegex", params, "urlRegex");
    CopyIf(location, "lineNumber", params, "lineNumber");
    CopyIf(location, "columnNumber", params, "columnNumber");
    scoped_ptr<base::Value> dropped;
    params->Remove("location", &dropped);
    reshaped = true;
  }
  if (method == "Page.addScriptToEvaluateOnNewDocument" && params &&
      !params->HasKey("scriptSource")) {
    /* the script is `source` now; it was `scriptSource` here */
    CopyIf(params, "source", params, "scriptSource");
    reshaped = true;
  }

  if (!moved.empty() || reshaped) {
    if (!moved.empty()) command->SetString("method", moved);
    out.rewrite = Write(*command);
  }

  if (!session) return out;

  /* A front-end that enables Runtime but not Console (all modern ones) still
     gets console output: Console is enabled on the backend in its name - and
     that also makes the backend send what the page printed before the
     client attached. A client that enables Console itself speaks the old
     protocol and is left to it. */
  const bool asks_console = method == "Runtime.enable" || method == "Log.enable" ||
                            method == "Console.enable";
  const bool first_console = asks_console && !session->console_enabled;
  if (asks_console) session->console_enabled = true;
  if (method == "Console.enable") session->console_by_client = true;

  /* A front-end attaching after the page loaded is told nothing about it:
     this backend announces execution contexts only as they are created, and
     the front-end has nowhere to evaluate without one. Ask for the context
     in the front-end's name and report it. */
  if (method == "Runtime.enable" && !session->runtime_enabled) {
    session->runtime_enabled = true;
    /* the context report names the page's main frame: a front-end asks for
       the frame tree before it gets here, a client that did not is asked
       for it in its name */
    if (session->main_frame_id.empty())
      out.own.push_back(OwnCommand(kOwnFrameTree, "Page.getResourceTree", "{}", session));
    /* `location` is an object, so its answer carries an object id - and with
       it the context id; it is asked for in an object group of the layer's
       own, which is released right after */
    out.own.push_back(OwnCommand(kOwnContextId, "Runtime.evaluate",
                                "{\"expression\":\"location\",\"objectGroup\":\"" +
                                    std::string(kOwnObjectGroup) + "\"}", session));
    out.own.push_back(OwnCommand(kOwnContextUrl, "Runtime.evaluate",
                                "{\"expression\":\"location.href\",\"returnByValue\":true}",
                                session));
    out.own.push_back(OwnCommand(kOwnIgnored, "Runtime.releaseObjectGroup",
                                "{\"objectGroup\":\"" + std::string(kOwnObjectGroup) + "\"}",
                                session));
    /* the page's earlier output goes last, so the context is reported before
       any of it - the order a front-end hears them in from today's Chrome */
    if (first_console)
      out.own.push_back(OwnCommand(kOwnConsoleEnable, "Console.enable", "{}", session));
    return out;
  }
  if (first_console && method == "Log.enable")
    out.own.push_back(OwnCommand(kOwnConsoleEnable, "Console.enable", "{}", session));
  return out;
}

Outgoing OnBackendMessage(int session_id, const std::string& json) {
  Outgoing out;
  scoped_ptr<base::Value> root = base::JSONReader::Read(json);
  base::DictionaryValue* message = nullptr;
  if (!root || !root->GetAsDictionary(&message)) return out;
  Session* session = Find(session_id);

  int id = 0;
  if (!message->GetInteger("id", &id)) {
    /* ---- event ---- */
    std::string method;
    if (!message->GetString("method", &method)) return out;
    base::DictionaryValue* params = nullptr;
    if (!message->GetDictionary("params", &params)) return out;

    const base::DictionaryValue* frame = nullptr;
    std::string frame_id;
    if (session && method == "Page.frameNavigated" &&
        params->GetDictionary("frame", &frame) && frame &&
        !frame->HasKey("parentId") && frame->GetString("id", &frame_id))
      session->main_frame_id = frame_id;  /* for the context report's auxData */

    if (method == "Console.messageAdded") {
      /* a client that enabled Console itself is told as before */
      if (!session || session->console_by_client) return out;
      const std::string event = TranslateConsoleMessage(*params);
      out.drop = true;  /* modern front-ends have no Console domain */
      if (!event.empty()) out.extra.push_back(event);
      return out;
    }
    if (method == "Runtime.executionContextCreated") {
      if (session) session->context_reported = true;
      /* the description says `id` and keeps the frame next to it; add what
         the modern protocol reads instead. The main world here is the one
         without a name. */
      base::DictionaryValue* context = nullptr;
      if (params->GetDictionary("context", &context)) {
        int context_id = 0;
        if (!context->HasKey("executionContextId") &&
            context->GetInteger("id", &context_id))
          context->SetInteger("executionContextId", context_id);
        std::string name, frame_id;
        context->GetString("name", &name);
        context->GetString("frameId", &frame_id);
        if (!context->HasKey("auxData")) {
          base::DictionaryValue* aux = new base::DictionaryValue();
          aux->SetBoolean("isDefault", name.empty());
          aux->SetString("type", "default");
          if (!frame_id.empty()) aux->SetString("frameId", frame_id);
          context->Set("auxData", aux);
        }
        out.rewrite = Write(*root);
      }
    }
    return out;
  }

  /* ---- response ---- */

  /* to a command of the layer's own: the client never sees it */
  if (IsOwnId(id)) {
    out.drop = true;
    if (!session) return out;
    std::map<int, int>::iterator own = session->own.find(id);
    if (own == session->own.end()) return out;
    const int purpose = own->second;
    session->own.erase(own);
    if (purpose == kOwnFrameTree) {
      RememberMainFrame(*message, session);
    } else if (purpose == kOwnContextId) {
      session->probe_context_id = ContextIdOf(*message);
    } else if (purpose == kOwnContextUrl && !session->context_reported &&
               session->probe_context_id > 0) {
      const base::DictionaryValue* remote = Evaluated(*message);
      std::string url;
      if (remote && remote->GetString("value", &url) && !url.empty()) {
        const std::string report = ContextReport(session->probe_context_id, url,
                                                 session->main_frame_id);
        if (!report.empty()) {
          session->context_reported = true;
          out.extra.push_back(report);
        }
      }
    }
    return out;
  }

  std::string method;
  if (session) {
    PendingCommands::iterator it = session->pending.find(id);
    if (it != session->pending.end()) {
      method = it->second;
      session->pending.erase(it);
    }
  }
  /* the page's main frame, as front-ends ask for it at startup */
  if (session && method == "Page.getResourceTree") RememberMainFrame(*message, session);

  /* a method the backend does not have: answer it where the layer can,
     otherwise the backend's error stands */
  const base::DictionaryValue* error = nullptr;
  if (method.empty() || !message->GetDictionary("error", &error)) return out;
  int code = 0;
  if (!error->GetInteger("code", &code) || code != -32601 /* method not found */)
    return out;
  const char* answer = AnswerFor(method);
  if (!answer) return out;
  scoped_ptr<base::Value> parsed = base::JSONReader::Read(answer);
  if (!parsed) return out;
  base::DictionaryValue reply;
  reply.SetInteger("id", id);
  reply.Set("result", parsed.release());
  out.rewrite = Write(reply);
  return out;
}

}  // namespace compat
}  // namespace tiny
