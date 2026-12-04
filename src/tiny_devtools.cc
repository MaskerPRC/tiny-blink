/* Remote debugging registry (see tiny_devtools.h). */

#include "tiny_devtools.h"

#include <map>
#include <vector>

#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/path_service.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/strings/utf_string_conversions.h"
#include "tiny_ws.h"

namespace tiny {
namespace devtools {

namespace {

std::string JsonEscape(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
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

struct TargetEntry {
  Target* target;
  std::string title;
  std::string url;
};

class Registry : public ws::Sink {
 public:
  Registry() : server(nullptr), next_id(1) {}

  bool Start(int port) {
    if (server) return true;
    server = ws::Start(port, WebRoot().c_str(), this);
    return server != nullptr;
  }

  void Pump() {
    if (server) ws::Pump(server);
  }

  void Shutdown() {
    if (!server) return;
    ws::Stop(server);
    server = nullptr;
  }

  int port() const { return ws::Port(server); }

  int AddTarget(Target* target) {
    TargetEntry e;
    e.target = target;
    targets[next_id] = e;
    return next_id++;
  }

  void RemoveTarget(int id) { targets.erase(id); }

  int ClientCount(int target_id) {
    return ws::SessionCount(server) > 0 ? CountSessions(target_id) : 0;
  }

  bool SendToSession(int session_id, const char* utf8, size_t len) {
    return ws::SendText(server, session_id, utf8, len);
  }

  void Broadcast(int target_id, const char* utf8, size_t len) {
    std::vector<int> sessions = Sessions(target_id);
    for (size_t i = 0; i < sessions.size(); ++i)
      ws::SendText(server, sessions[i], utf8, len);
  }

  std::string WebSocketUrl(int target_id) {
    if (!server) return std::string();
    return base::StringPrintf("ws://127.0.0.1:%d/devtools/page/%d", port(), target_id);
  }

  /* ---- ws::Sink ---- */
  void OnWebSocketOpen(int session, int target_id) override {
    TargetEntry* e = Find(target_id);
    if (!e) return;
    sessions[session] = target_id;
    e->target->RemoteAttached(session);
  }

  void OnWebSocketMessage(int session, int target_id, const char* utf8,
                          size_t len) override {
    TargetEntry* e = Find(target_id);
    if (e) e->target->RemoteMessage(session, utf8, len);
  }

  void OnWebSocketClose(int session, int target_id) override {
    sessions.erase(session);
    TargetEntry* e = Find(target_id);
    if (e) e->target->RemoteDetached(session);
  }

  bool OnHttpRequest(const char* method, const char* path_with_query,
                     const char* request_body, size_t request_body_len,
                     std::string* status, std::string* headers,
                     std::string* response_body) override {
    (void)method;
    (void)request_body;
    (void)request_body_len;
    std::string path(path_with_query);
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (path == "/json/version") return false;  /* built into the server */
    *headers = "Content-Type: application/json; charset=UTF-8\r\n";
    if (path == "/json/protocol") {
      /* tiny has no protocol JSON to serve: front-ends ship their own */
      *status = "404 Not Found";
      *response_body = "{\"error\":\"protocol description not served\"}";
      return true;
    }
    if (base::StartsWith(path, "/json/close/", base::CompareCase::SENSITIVE)) {
      int id = 0;
      base::StringToInt(path.substr(12), &id);
      *status = TargetIsKnown(id) ? "200 OK" : "404 Not Found";
      *response_body = TargetIsKnown(id) ? "Target is closing" : "No such target id";
      return true;
    }
    if (base::StartsWith(path, "/json/new", base::CompareCase::SENSITIVE)) {
      *status = "501 Not Implemented";
      *response_body = "{\"error\":\"tiny cannot open targets remotely\"}";
      return true;
    }
    if (base::StartsWith(path, "/json/", base::CompareCase::SENSITIVE)) {
      *status = "200 OK";  /* /json/activate/<id> and friends: nothing to do */
      *response_body = "OK";
      return true;
    }
    return false;
  }

  std::string GetTargetListJson() override {
    std::string out = "[";
    bool first = true;
    for (std::map<int, TargetEntry>::iterator it = targets.begin(); it != targets.end(); ++it) {
      if (!first) out += ",";
      first = false;
      const int id = it->first;
      out += base::StringPrintf(
          "{\"description\":\"\",\"devtoolsFrontendUrl\":\"/devtools/bundled/inspector.html?ws=127.0.0.1:%d/devtools/page/%d\","
          "\"id\":\"%d\",\"title\":\"%s\",\"type\":\"page\",\"url\":\"%s\","
          "\"webSocketDebuggerUrl\":\"ws://127.0.0.1:%d/devtools/page/%d\"}",
          port(), id, id, JsonEscape(it->second.target->DebugTitle()).c_str(),
          JsonEscape(it->second.target->DebugUrl()).c_str(), port(), id);
    }
    out += "]";
    return out;
  }

 private:
  TargetEntry* Find(int id) {
    std::map<int, TargetEntry>::iterator it = targets.find(id);
    return it == targets.end() ? nullptr : &it->second;
  }
  bool TargetIsKnown(int id) { return targets.count(id) != 0; }
  int CountSessions(int target_id) {
    return static_cast<int>(Sessions(target_id).size());
  }
  std::vector<int> Sessions(int target_id) {
    std::vector<int> out;
    for (std::map<int, int>::iterator it = sessions.begin(); it != sessions.end(); ++it)
      if (it->second == target_id) out.push_back(it->first);
    return out;
  }

  /* DevTools front-end files: TINY_DEVTOOLS_FE (embedders whose exe is not
   * ours, e.g. node.exe hosting the addon), next to the DLL, out/devtools_fe
   * in the source tree, or next to the exe for a deployed build. Both the
   * server (browser clients) and the in-process loader (the built-in window,
   * see WebRootUtf8) read from here. */
 public:
  static std::string WebRoot() {
    const char* env = getenv("TINY_DEVTOOLS_FE");
    if (env && *env) return env;
    base::FilePath dir;
    if (PathService::Get(base::DIR_MODULE, &dir)) {
      base::FilePath fe = dir.Append(FILE_PATH_LITERAL("devtools_fe"));
      if (base::DirectoryExists(fe)) return fe.AsUTF8Unsafe();
    }
    PathService::Get(base::DIR_EXE, &dir);
    base::FilePath fe = dir.Append(FILE_PATH_LITERAL("devtools_fe"));
    if (base::DirectoryExists(fe)) return fe.AsUTF8Unsafe();
    base::FilePath tree = dir.DirName().DirName().Append(FILE_PATH_LITERAL("out")).Append(
        FILE_PATH_LITERAL("devtools_fe"));
    if (base::DirectoryExists(tree)) return tree.AsUTF8Unsafe();
    return fe.AsUTF8Unsafe();
  }

 private:
  ws::Server* server;
  std::map<int, TargetEntry> targets;
  std::map<int, int> sessions;  /* ws session -> target id */
  int next_id;
};

Registry* g_registry = nullptr;

Registry* Get() {
  if (!g_registry) g_registry = new Registry();
  return g_registry;
}

}  // namespace

bool Start(int port) {
  return Get()->Start(port);
}

void Pump() {
  if (g_registry) Get()->Pump();
}

void Shutdown() {
  if (g_registry) Get()->Shutdown();
}

bool Enabled() {
  return g_registry && g_registry->port() > 0;
}

int Port() {
  return g_registry ? g_registry->port() : 0;
}

int AddTarget(Target* target) {
  return Get()->AddTarget(target);
}

void RemoveTarget(int id) {
  if (g_registry) Get()->RemoveTarget(id);
}

int ClientCount(int target_id) {
  return g_registry ? g_registry->ClientCount(target_id) : 0;
}

void Broadcast(int target_id, const char* utf8, size_t len) {
  if (g_registry) Get()->Broadcast(target_id, utf8, len);
}

bool SendToSession(int session_id, const char* utf8, size_t len) {
  return g_registry && Get()->SendToSession(session_id, utf8, len);
}

std::string WebSocketUrl(int target_id) {
  return g_registry ? g_registry->WebSocketUrl(target_id) : std::string();
}

std::string WebRootUtf8() {
  return Registry::WebRoot();
}

}  // namespace devtools
}  // namespace tiny
