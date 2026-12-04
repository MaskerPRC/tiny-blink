/* tiny_e2e: CDP client helper shared by the DevTools test files. */
#ifndef TINY_E2E_CDP_H_
#define TINY_E2E_CDP_H_

#include "e2e.h"

using namespace E2E;

/* ------------------------------------------------------------ CDP helper */

struct Cdp {
  View* v;
  int next_id;
  std::vector<std::string> msgs;   // every protocol message from the backend
  std::vector<std::string> events;  // the ones that carry a "method"
  void (*on_event)(Cdp*, const std::string&);
  void* on_event_user;
  bool attached;

  explicit Cdp(View* view)
      : v(view), next_id(1), on_event(nullptr), on_event_user(nullptr), attached(false) {}
  ~Cdp() { Detach(); }
  static void Trampoline(void* user, const char* json) {
    Cdp* c = static_cast<Cdp*>(user);
    c->msgs.push_back(json ? json : "");
    /* copy: the handler may run synchronous protocol calls, which push into
     * msgs and reallocate the vector out from under a reference */
    const std::string copy = c->msgs.back();
    if (copy.find("\"method\":") == std::string::npos) return;
    c->events.push_back(copy);
    if (c->on_event) c->on_event(c, copy);
  }
  void Attach() {
    tinyWebViewDevToolsAttach(v->view, &Trampoline, this);
    attached = true;
  }
  void Detach() {
    if (!attached) return;
    tinyWebViewDevToolsDetach(v->view);
    attached = false;
  }
  int Send(const char* method, const char* params = nullptr) {
    const int id = next_id++;
    std::string msg = "{\"id\":" + ToStr(id) + ",\"method\":\"" + method + "\"";
    if (params) msg += std::string(",\"params\":") + params;
    msg += "}";
    tinyWebViewDevToolsDispatch(v->view, msg.c_str());
    return id;
  }
  /* full response message to |id| ("" on timeout); pumps while waiting */
  std::string WaitResult(int id, int timeout_ms = 5000) {
    const std::string key = "\"id\":" + ToStr(id);
    const ULONGLONG start = GetTickCount64();
    for (;;) {
      for (size_t i = 0; i < msgs.size(); ++i) {
        const size_t at = msgs[i].find(key);
        if (at == std::string::npos) continue;
        const char next = msgs[i][at + key.size()];
        if (next == ',' || next == '}') return msgs[i];
      }
      if (GetTickCount64() - start > static_cast<ULONGLONG>(timeout_ms)) return "";
      Pump(5);
    }
  }
  std::string Call(const char* method, const char* params = nullptr) {
    return WaitResult(Send(method, params));
  }
  int Send(const std::string& method, const std::string& params) {
    return Send(method.c_str(), params.c_str());
  }
  std::string Call(const std::string& method, const std::string& params) {
    return WaitResult(Send(method.c_str(), params.c_str()));
  }
  /* index of the first event named |method| at or after |from| (-1 if none) */
  int FindEvent(const char* method, size_t from = 0) const {
    const std::string key = std::string("\"method\":\"") + method + "\"";
    for (size_t i = from; i < events.size(); ++i)
      if (events[i].find(key) != std::string::npos) return static_cast<int>(i);
    return -1;
  }
  bool WaitEvent(const char* method, int timeout_ms = 5000, size_t from = 0) {
    const ULONGLONG start = GetTickCount64();
    while (FindEvent(method, from) < 0) {
      if (GetTickCount64() - start > static_cast<ULONGLONG>(timeout_ms)) return false;
      Pump(5);
    }
    return true;
  }
  static bool Ok(const std::string& msg) {
    return !msg.empty() && msg.find("\"error\"") == std::string::npos;
  }
  /* wait for an event named |method| whose text contains |text| */
  bool WaitEventWith(const char* method, const char* text, int timeout_ms = 5000) {
    const ULONGLONG start = GetTickCount64();
    for (;;) {
      for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].find(std::string("\"method\":\"") + method + "\"") == std::string::npos)
          continue;
        if (events[i].find(text) != std::string::npos) return true;
      }
      if (GetTickCount64() - start > static_cast<ULONGLONG>(timeout_ms)) return false;
      Pump(5);
    }
  }
};

/* the escaped JSON text of a string field, quotes excluded - for values that
 * are themselves JSON (M49 callFrameId: "{\"ordinal\":0,...}") and must be
 * pasted back into a request verbatim */
inline std::string JsonRawString(const std::string& json, const char* field) {
  const std::string needle = std::string("\"") + field + "\":\"";
  const size_t at = json.find(needle);
  if (at == std::string::npos) return "";
  std::string out;
  for (size_t i = at + needle.size(); i < json.size(); ++i) {
    if (json[i] == '\\' && i + 1 < json.size()) {
      out += json[i];
      out += json[i + 1];
      ++i;
      continue;
    }
    if (json[i] == '"') break;
    out += json[i];
  }
  return out;
}

/* the inspector escapes < > and quotes in its JSON text; readable form */
inline std::string JsonText(const std::string& json) {
  std::string out;
  for (size_t i = 0; i < json.size(); ++i) {
    if (json[i] != '\\' || i + 1 >= json.size()) {
      out += json[i];
      continue;
    }
    const char c = json[++i];
    if (c == 'u' && i + 4 < json.size()) {
      const unsigned v = strtoul(json.substr(i + 1, 4).c_str(), nullptr, 16);
      i += 4;
      if (v < 0x80) {
        out += static_cast<char>(v);
      } else if (v < 0x800) {
        out += static_cast<char>(0xC0 | (v >> 6));
        out += static_cast<char>(0x80 | (v & 0x3F));
      } else {
        out += static_cast<char>(0xE0 | (v >> 12));
        out += static_cast<char>(0x80 | ((v >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (v & 0x3F));
      }
    } else if (c == 'n') {
      out += '\n';
    } else if (c == 't') {
      out += '\t';
    } else if (c == 'r') {
      out += '\r';
    } else {
      out += c;
    }
  }
  return out;
}

std::string StrField(const std::string& json, const char* field);
int NumAfter(const std::string& json, const char* anchor, const char* field);

std::string StrField(const std::string& json, const char* field);
int NumAfter(const std::string& json, const char* anchor, const char* field);

#endif  /* TINY_E2E_CDP_H_ */
