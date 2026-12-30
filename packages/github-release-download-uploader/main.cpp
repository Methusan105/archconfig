// GitHub Release Download/Uploader
// C++17 + wxWidgets (WebKit2GTK web UI) + libcurl.
//
// Elements are uploaded over N parallel HTTP/1.1 connections and the UI shows
// the true combined throughput of everything in flight. The GitHub session is
// stored once in ~/.config/github-release-uploader/config.json (chmod 0600) and
// reused on every launch.

#include <wx/wx.h>
#include <wx/webview.h>
#include <wx/filedlg.h>
#include <wx/dirdlg.h>
#include <wx/dir.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>
#include <wx/utils.h>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include "ui_html.h"

using json = nlohmann::json;
using SteadyClock = std::chrono::steady_clock;

namespace {

const char* kAppDirName = "github-release-download-uploader";
const char* kUserAgent = "GitHub-Release-Download-Uploader/1.3.0";
std::string EnvOr(const char* name, const char* fallback) {
  const char* v = std::getenv(name);
  return (v && *v) ? std::string(v) : std::string(fallback);
}
// GHRU_API_BASE / GHRU_UPLOAD_BASE let the test harness point the app at a
// local stand-in for GitHub.
const std::string kApiBase = EnvOr("GHRU_API_BASE", "https://api.github.com");
const std::string kUploadBase = EnvOr("GHRU_UPLOAD_BASE", "https://uploads.github.com");
const char* kApiVersion = "2022-11-28";

constexpr int kProgressTickMs = 200;
constexpr int kMaxRetries = 2;
// GitHub refuses any release asset above 2 GiB (2,147,483,648 bytes); stay
// clear of the edge so a part never lands on the wrong side of it.
constexpr uint64_t kMaxAssetBytes = 2000000000ULL;
constexpr int kMaxWorkers = 16;

// Every message for the UI goes through this sink so the same engine can run
// headless (--cli) for testing.
std::mutex g_sinkMutex;
std::function<void(const json&)> g_sink;

void LogEvent(const json& payload) {
  static std::mutex logMutex;
  std::lock_guard<std::mutex> lock(logMutex);
  const char* xdg = std::getenv("XDG_CACHE_HOME");
  const char* home = std::getenv("HOME");
  std::string dir = (xdg && *xdg) ? xdg : std::string(home ? home : "") + "/.cache";
  dir += std::string("/") + kAppDirName;
  ::mkdir(dir.c_str(), 0700);
  const std::string path = dir + "/app.log";
  struct stat st;
  std::ofstream out(path, (::stat(path.c_str(), &st) == 0 && st.st_size > 512 * 1024)
                              ? std::ios::trunc
                              : std::ios::app);
  if (!out) return;
  out << payload.dump() << "\n";
}

// Progress ticks are far too frequent to keep; everything else is worth a line.
bool WorthLogging(const std::string& kind) {
  return kind == "log" || kind == "error" || kind == "done" || kind == "dldone" ||
         kind == "dlfile" || kind == "file_complete" || kind == "auth";
}

void Emit(const json& payload) {
  if (WorthLogging(payload.value("kind", std::string()))) LogEvent(payload);
  std::function<void(const json&)> sink;
  {
    std::lock_guard<std::mutex> lock(g_sinkMutex);
    sink = g_sink;
  }
  if (sink) sink(payload);
}

void PostLog(const std::string& msg, const std::string& cls = "") {
  Emit({{"kind", "log"}, {"msg", msg}, {"cls", cls}});
}

void PostError(const std::string& msg) {
  Emit({{"kind", "error"}, {"msg", msg}});
  PostLog(msg, "err");
}

// ---------------------------------------------------------------- config ---

std::string HomeDir() {
  const char* home = std::getenv("HOME");
  return home ? home : "";
}

std::string ConfigDir() {
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  std::string base = (xdg && *xdg) ? xdg : HomeDir() + "/.config";
  return base + "/" + kAppDirName;
}

std::string LegacyConfigDir() {
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  std::string base = (xdg && *xdg) ? xdg : HomeDir() + "/.config";
  return base + "/github-release-uploader";
}

std::string ConfigPath() {
  const std::string current = ConfigDir() + "/config.json";
  struct stat st;
  if (::stat(current.c_str(), &st) != 0) {
    const std::string legacy = LegacyConfigDir() + "/config.json";
    if (::stat(legacy.c_str(), &st) == 0) return legacy;
  }
  return current;
}

struct Config {
  std::string token;
  std::string repo;
  std::string tag;
  std::string dest;
  int workers = 8;
};

Config LoadConfig() {
  Config c;
  std::ifstream in(ConfigPath());
  if (!in) return c;
  json j = json::parse(in, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return c;
  c.token = j.value("token", "");
  c.repo = j.value("repo", "");
  c.tag = j.value("tag", "");
  c.workers = std::clamp(j.value("workers", 8), 1, kMaxWorkers);
  c.dest = j.value("dest", std::string());
  return c;
}

void SaveConfig(const Config& c) {
  ::mkdir(ConfigDir().c_str(), 0700);
  ::chmod(ConfigDir().c_str(), 0700);
  const std::string path = ConfigPath();
  const std::string tmp = path + ".tmp";
  json j;
  j["token"] = c.token;
  j["repo"] = c.repo;
  j["tag"] = c.tag;
  j["workers"] = c.workers;
  j["dest"] = c.dest;
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    out << j.dump(2) << "\n";
  }
  ::chmod(tmp.c_str(), 0600);
  ::rename(tmp.c_str(), path.c_str());
}

// ---------------------------------------------------------------- format ---

std::string FormatSize(double bytes) {
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  int u = 0;
  while (bytes >= 1024.0 && u < 4) {
    bytes /= 1024.0;
    ++u;
  }
  char buf[64];
  if (u == 0)
    std::snprintf(buf, sizeof(buf), "%.0f %s", bytes, units[u]);
  else
    std::snprintf(buf, sizeof(buf), "%.1f %s", bytes, units[u]);
  return buf;
}

std::string FormatSpeed(double bytesPerSec) { return FormatSize(bytesPerSec) + "/s"; }

std::string FormatEta(double seconds) {
  if (!(seconds >= 0) || seconds > 86400.0 * 5) return "--";
  long s = static_cast<long>(seconds + 0.5);
  char buf[64];
  if (s < 60)
    std::snprintf(buf, sizeof(buf), "%lds", s);
  else if (s < 3600)
    std::snprintf(buf, sizeof(buf), "%ldm %02lds", s / 60, s % 60);
  else
    std::snprintf(buf, sizeof(buf), "%ldh %02ldm", s / 3600, (s % 3600) / 60);
  return buf;
}

// ------------------------------------------------------------------ http ---

struct HttpResponse {
  long code = 0;
  std::string body;
  std::string err;
  bool ok() const { return err.empty() && code >= 200 && code < 300; }
};

size_t WriteToString(char* data, size_t size, size_t nmemb, void* userp) {
  auto* out = static_cast<std::string*>(userp);
  out->append(data, size * nmemb);
  return size * nmemb;
}

std::string UrlEncode(const std::string& value) {
  CURL* h = curl_easy_init();
  if (!h) return value;
  char* enc = curl_easy_escape(h, value.c_str(), static_cast<int>(value.size()));
  std::string out = enc ? enc : value;
  curl_free(enc);
  curl_easy_cleanup(h);
  return out;
}

curl_slist* GithubHeaders(const std::string& token) {
  curl_slist* h = nullptr;
  h = curl_slist_append(h, ("Authorization: Bearer " + token).c_str());
  h = curl_slist_append(h, "Accept: application/vnd.github+json");
  h = curl_slist_append(h, (std::string("X-GitHub-Api-Version: ") + kApiVersion).c_str());
  h = curl_slist_append(h, (std::string("User-Agent: ") + kUserAgent).c_str());
  h = curl_slist_append(h, "Expect:");
  return h;
}

HttpResponse HttpRequest(const std::string& method, const std::string& url,
                         const std::string& token) {
  HttpResponse r;
  CURL* h = curl_easy_init();
  if (!h) {
    r.err = "curl init failed";
    return r;
  }
  curl_slist* headers = GithubHeaders(token);
  curl_easy_setopt(h, CURLOPT_URL, url.c_str());
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, WriteToString);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &r.body);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 20L);
  curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
  if (method == "DELETE") curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, "DELETE");
  CURLcode rc = curl_easy_perform(h);
  if (rc != CURLE_OK) {
    r.err = curl_easy_strerror(rc);
  } else {
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &r.code);
  }
  curl_slist_free_all(headers);
  curl_easy_cleanup(h);
  return r;
}

std::string ReleaseUrl(const std::string& repo, const std::string& tag) {
  return kApiBase + "/repos/" + repo + "/releases/tags/" + UrlEncode(tag);
}

// Release lookup by tag. A draft release is invisible to /releases/tags/<tag>,
// so fall back to listing releases (which includes drafts).
json FetchRelease(const std::string& repo, const std::string& tag, const std::string& token,
                  HttpResponse* out) {
  HttpResponse direct = HttpRequest("GET", ReleaseUrl(repo, tag), token);
  json j = json::parse(direct.body, nullptr, false);
  if (direct.code == 200 && j.is_object() && j.contains("id")) {
    if (out) *out = direct;
    return j;
  }
  HttpResponse list = HttpRequest(
      "GET", kApiBase + "/repos/" + repo + "/releases?per_page=100", token);
  json arr = json::parse(list.body, nullptr, false);
  if (list.code == 200 && arr.is_array()) {
    for (const auto& rel : arr) {
      if (rel.is_object() && rel.value("tag_name", std::string()) == tag) {
        if (out) *out = list;
        return rel;
      }
    }
  }
  if (out) *out = direct;
  return json();
}

void MakeDirs(const std::string& path) {
  std::string cur;
  for (char c : path) {
    cur += c;
    if (c == '/' && cur.size() > 1) ::mkdir(cur.c_str(), 0755);
  }
  ::mkdir(path.c_str(), 0755);
}

std::string ReadGhCliToken() {
  FILE* pipe = popen("gh auth token 2>/dev/null", "r");
  if (!pipe) return "";
  std::string out;
  char buf[512];
  while (fgets(buf, sizeof(buf), pipe)) out += buf;
  pclose(pipe);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
    out.pop_back();
  return out;
}

void CheckToken(const Config& cfg, const std::function<void(std::string)>& onOk = nullptr) {
  std::thread([cfg, onOk]() {
    Emit({{"kind", "auth"},
          {"status", "checking"},
          {"login", ""},
          {"message", "Checking GitHub session\u2026"}});
    if (cfg.token.empty()) {
      Emit({{"kind", "auth"},
            {"status", "signed_out"},
            {"login", ""},
            {"message", "Not signed in"}});
      return;
    }
    HttpResponse r = HttpRequest("GET", kApiBase + "/user", cfg.token);
    json j = json::parse(r.body, nullptr, false);
    if (r.code == 200 && j.is_object() && j.contains("login")) {
      std::string login = j["login"].get<std::string>();
      Emit({{"kind", "auth"},
            {"status", "ok"},
            {"login", login},
            {"message", "Signed in as " + login}});
      PostLog("Signed in as " + login, "ok");
      if (onOk) onOk(login);
    } else if (r.code == 401) {
      Emit({{"kind", "auth"},
            {"status", "bad_token"},
            {"login", ""},
            {"message", "Token rejected by GitHub (401). Sign in again."}});
      PostLog("Token rejected by GitHub (401).", "err");
    } else {
      std::string why = r.err.empty() ? ("HTTP " + std::to_string(r.code)) : r.err;
      Emit({{"kind", "auth"},
            {"status", "error"},
            {"login", ""},
            {"message", "Could not verify token: " + why}});
    }
  }).detach();
}

void ImportGhToken(bool onlyIfSignedIn) {
  std::thread([onlyIfSignedIn]() {
    std::string token = ReadGhCliToken();
    if (token.empty()) {
      if (!onlyIfSignedIn)
        PostError("Could not read a token from the gh CLI. Is it signed in?");
      return;
    }
    Config cfg = LoadConfig();
    cfg.token = token;
    SaveConfig(cfg);
    CheckToken(cfg);
  }).detach();
}

// ---------------------------------------------------------------- upload ---

struct Xfer {
  int id = 0;
  std::string path;
  std::string name;
  uint64_t offset = 0;  // start of this part inside the file
  uint64_t length = 0;  // bytes carried by this part
  uint64_t total = 0;
  uint64_t sent = 0;
  uint64_t lastSent = 0;
  uint64_t issued = 0;
  double speed = 0.0;
  // Sliding window of (time, bytes) samples; instantaneous deltas spike when
  // libcurl hands a large chunk to the socket buffer, a window reports the
  // rate the link is actually sustaining.
  std::deque<std::pair<SteadyClock::time_point, uint64_t>> samples;
  CURL* handle = nullptr;
  curl_slist* headerList = nullptr;
  std::ifstream file;
  std::string response;
  long code = 0;
  int attempt = 0;
};

class Engine : public std::enable_shared_from_this<Engine> {
 public:
  Engine(std::string token, std::string repo, std::string tag, std::vector<std::string> paths,
         int workers)
      : token_(std::move(token)),
        repo_(std::move(repo)),
        tag_(std::move(tag)),
        paths_(std::move(paths)),
        workers_(std::clamp(workers, 1, kMaxWorkers)) {}

  void Start() {
    auto self = shared_from_this();
    std::thread([self]() { self->Run(); }).detach();
  }

  void Cancel() { cancel_ = true; }

  bool done() const { return done_; }
  int uploaded() const { return uploaded_; }
  int failed() const { return failed_; }

  // Runs the batch on the calling thread; used by --cli.
  void RunBlocking() { Run(); }

 private:
  void Run() {
    PostLog("Fetching release " + tag_ + " from " + repo_ + " \u2026");
    HttpResponse rel;
    json meta = FetchRelease(repo_, tag_, token_, &rel);
    if (meta.empty() || !meta.contains("id")) {
      std::string why = rel.err.empty() ? ("HTTP " + std::to_string(rel.code)) : rel.err;
      PostError("Release " + tag_ + " not found or token invalid (" + why + ").");
      done_ = true;
      Emit({{"kind", "done"}, {"msg", "Upload failed"}, {"failed", true}});
      return;
    }
    releaseId_ = meta["id"].get<long long>();
    if (meta.contains("assets") && meta["assets"].is_array()) {
      for (const auto& a : meta["assets"]) {
        if (a.contains("name") && a.contains("id"))
          existingAssets_[a["name"].get<std::string>()] = a["id"].get<long long>();
      }
    }

    std::vector<Xfer*> jobs;
    int nextId = 1;
    for (const auto& path : paths_) {
      struct stat st;
      if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        PostLog("Skipping " + path + " (not a regular file)", "warn");
        continue;
      }
      const uint64_t size = static_cast<uint64_t>(st.st_size);
      const size_t slash = path.find_last_of('/');
      const std::string baseName = slash == std::string::npos ? path : path.substr(slash + 1);
      const uint64_t parts =
          size > kMaxAssetBytes ? (size + kMaxAssetBytes - 1) / kMaxAssetBytes : 1;
      if (parts > 1)
        PostLog(baseName + " is " + FormatSize(static_cast<double>(size)) +
                    ", over GitHub's 2 GB per-asset limit: uploading it as " +
                    std::to_string(parts) + " parts (" + baseName + ".001 …).",
                "warn");
      for (uint64_t part = 0; part < parts; ++part) {
        auto* x = new Xfer();
        x->id = nextId++;
        x->path = path;
        x->offset = part * kMaxAssetBytes;
        x->length = std::min(kMaxAssetBytes, size - x->offset);
        x->total = x->length;
        if (parts > 1) {
          char suffix[16];
          std::snprintf(suffix, sizeof(suffix), ".%03llu",
                        static_cast<unsigned long long>(part + 1));
          x->name = baseName + suffix;
        } else {
          x->name = baseName;
        }
        totalBytes_ += x->total;
        jobs.push_back(x);
      }
    }
    if (jobs.empty()) {
      PostError("No valid files found to upload.");
      done_ = true;
      Emit({{"kind", "done"}, {"msg", "Nothing to upload"}, {"failed", true}});
      return;
    }
    queue_ = std::deque<Xfer*>(jobs.begin(), jobs.end());
    PostLog("Uploading " + std::to_string(jobs.size()) + " file(s), " +
                FormatSize(static_cast<double>(totalBytes_)) + " total, " +
                std::to_string(workers_) + " parallel connections.",
            "info");

    CURLM* multi = curl_multi_init();
    curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, static_cast<long>(workers_));
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, static_cast<long>(workers_));

    double aggregate = 0.0;
    auto lastTick = SteadyClock::now();
    while ((!queue_.empty() || !active_.empty()) && !cancel_) {
      StartQueued(multi);

      int running = 0;
      curl_multi_perform(multi, &running);

      int msgs = 0;
      while (CURLMsg* msg = curl_multi_info_read(multi, &msgs)) {
        if (msg->msg == CURLMSG_DONE) Finish(multi, msg->easy_handle, msg->data.result);
      }

      if (!queue_.empty() || !active_.empty()) curl_multi_poll(multi, nullptr, 0, 100, nullptr);

      auto now = SteadyClock::now();
      const double dt = std::chrono::duration<double>(now - lastTick).count();
      if (dt >= kProgressTickMs / 1000.0) {
        aggregate = Tick(now, aggregate);
        lastTick = now;
      }
      StartQueued(multi);
    }

    for (auto& kv : active_) {
      curl_multi_remove_handle(multi, kv.first);
      curl_easy_cleanup(kv.first);
      delete kv.second;
    }
    active_.clear();
    curl_multi_cleanup(multi);
    for (Xfer* x : queue_) delete x;
    queue_.clear();

    done_ = true;
    if (cancel_) {
      Emit({{"kind", "done"}, {"msg", "Upload cancelled"}, {"failed", true}});
      return;
    }
    if (failed_ == 0) {
      PostLog("All files uploaded successfully!", "ok");
      Emit({{"kind", "done"}, {"msg", "All files uploaded successfully!"}, {"failed", false}});
    } else {
      std::string msg = std::to_string(failed_) + " of " +
                        std::to_string(uploaded_ + failed_) + " upload(s) failed.";
      PostLog(msg, "err");
      Emit({{"kind", "done"}, {"msg", msg}, {"failed", true}});
    }
  }

  void StartQueued(CURLM* multi) {
    while (!queue_.empty() && active_.size() < static_cast<size_t>(workers_) && !cancel_) {
      Xfer* x = queue_.front();
      queue_.pop_front();
      if (!StartXfer(multi, x)) {
        delete x;
        ++failed_;
      }
    }
  }

  static size_t ReadCallback(char* buffer, size_t size, size_t nmemb, void* userp) {
    auto* x = static_cast<Xfer*>(userp);
    const uint64_t left = x->length > x->issued ? x->length - x->issued : 0;
    if (left == 0) return 0;
    const size_t want = static_cast<size_t>(
        std::min<uint64_t>(static_cast<uint64_t>(size) * nmemb, left));
    x->file.read(buffer, static_cast<std::streamsize>(want));
    const std::streamsize got = x->file.gcount();
    if (got <= 0) return 0;
    x->issued += static_cast<uint64_t>(got);
    return static_cast<size_t>(got);
  }

  static int ProgressCallback(void* userp, curl_off_t, curl_off_t, curl_off_t ultotal,
                              curl_off_t ulnow) {
    auto* x = static_cast<Xfer*>(userp);
    if (ultotal > 0) x->total = static_cast<uint64_t>(ultotal);
    if (ulnow > 0) x->sent = static_cast<uint64_t>(ulnow);
    return 0;
  }

  bool StartXfer(CURLM* multi, Xfer* x) {
    x->response.clear();
    x->sent = 0;
    x->lastSent = 0;
    x->speed = 0.0;
    x->issued = 0;
    x->samples.clear();
    x->file.close();
    x->file.clear();
    x->file.open(x->path, std::ios::binary);
    if (!x->file) {
      PostLog("Cannot open " + x->path, "err");
      return false;
    }
    if (x->offset > 0) x->file.seekg(static_cast<std::streamoff>(x->offset));

    const std::string url = kUploadBase + "/repos/" + repo_ + "/releases/" +
                            std::to_string(releaseId_) + "/assets?name=" + UrlEncode(x->name);
    CURL* h = curl_easy_init();
    if (!h) return false;
    curl_slist* headers = GithubHeaders(token_);
    headers = curl_slist_append(headers, "Content-Type: application/octet-stream");

    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(h, CURLOPT_READFUNCTION, &Engine::ReadCallback);
    curl_easy_setopt(h, CURLOPT_READDATA, x);
    curl_easy_setopt(h, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(x->total));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, WriteToString);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &x->response);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, &Engine::ProgressCallback);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, x);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 128L * 1024L);
    // One TCP connection per worker: HTTP/2 multiplexing would funnel every
    // upload through a single connection and cap the combined throughput.
    curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(h, CURLOPT_PIPEWAIT, 0L);
    // No low-speed abort: a 2 GB upload can sit at zero bytes for minutes
    // while the link is saturated, and killing it throws away everything sent.

    x->handle = h;
    x->headerList = headers;
    if (curl_multi_add_handle(multi, h) != CURLM_OK) {
      PostLog("Could not schedule " + x->name, "err");
      curl_slist_free_all(headers);
      curl_easy_cleanup(h);
      x->handle = nullptr;
      return false;
    }
    active_[h] = x;
    Emit({{"kind", "queued"},
          {"id", x->id},
          {"name", x->name},
          {"total", static_cast<double>(x->total)}});
    return true;
  }

  void Finish(CURLM* multi, CURL* handle, CURLcode rc) {
    auto it = active_.find(handle);
    if (it == active_.end()) return;
    Xfer* x = it->second;
    active_.erase(it);
    curl_multi_remove_handle(multi, handle);

    long code = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &code);
    x->code = code;
    curl_slist_free_all(x->headerList);
    x->headerList = nullptr;
    curl_easy_cleanup(handle);
    x->handle = nullptr;
    x->file.close();

    json body = json::parse(x->response, nullptr, false);
    std::string apiMessage;
    if (body.is_object() && body.contains("message") && body["message"].is_string())
      apiMessage = body["message"].get<std::string>();

    if (rc == CURLE_OK && (code == 200 || code == 201)) {
      completedBytes_ += x->total;
      ++uploaded_;
      Emit({{"kind", "file_complete"}, {"id", x->id}, {"name", x->name}});
      PostLog("Uploaded " + x->name + " (" + FormatSize(static_cast<double>(x->total)) + ")", "ok");
      delete x;
      return;
    }

    const bool exists = code == 422 && x->response.find("already_exists") != std::string::npos;
    if (exists && x->attempt == 0) {
      long long assetId = 0;
      auto known = existingAssets_.find(x->name);
      if (known != existingAssets_.end()) assetId = known->second;
      if (!assetId) {
        json j = FetchRelease(repo_, tag_, token_, nullptr);
        if (j.is_object() && j.contains("assets") && j["assets"].is_array()) {
          for (const auto& a : j["assets"]) {
            if (a.contains("name") && a["name"].is_string() && a["name"] == x->name) {
              assetId = a.value("id", 0LL);
              existingAssets_[x->name] = assetId;
            }
          }
        }
      }
      if (assetId) {
        PostLog("Asset " + x->name + " already exists, replacing it\u2026", "warn");
        HttpResponse del = HttpRequest("DELETE",
                                       kApiBase + "/repos/" + repo_ + "/releases/assets/" +
                                           std::to_string(assetId),
                                       token_);
        if (del.ok()) {
          existingAssets_.erase(x->name);
          ++x->attempt;
          queue_.push_front(x);
          return;
        }
        PostLog("Could not replace " + x->name + " (HTTP " + std::to_string(del.code) +
                    " asset " + std::to_string(assetId) + ")",
                "err");
      }
    }

    std::string why;
    if (rc != CURLE_OK) {
      why = curl_easy_strerror(rc);
    } else {
      // GitHub puts the useful part of a 422 in errors[].{field,code,message}.
      std::string detail;
      if (body.is_object() && body.contains("errors") && body["errors"].is_array()) {
        for (const auto& e : body["errors"]) {
          if (e.is_object()) {
            const std::string ecode = e.value("code", std::string());
            const std::string emsg = e.value("message", std::string());
            const std::string efield = e.value("field", std::string());
            std::string piece = !emsg.empty() ? emsg : ecode;
            if (!efield.empty()) piece = efield + ": " + piece;
            if (!piece.empty()) detail += (detail.empty() ? "" : "; ") + piece;
          } else if (e.is_string()) {
            detail += (detail.empty() ? "" : "; ") + e.get<std::string>();
          }
        }
      }
      if (detail.empty()) detail = apiMessage;
      why = "HTTP " + std::to_string(code) + (detail.empty() ? "" : ": " + detail);
      if (code == 422 && x->response.find("too_large") != std::string::npos)
        why = "file is larger than GitHub's 2 GiB per-asset limit";
      else if (code == 403) {
        if (x->response.find("Resource not accessible") != std::string::npos)
          why += " (the signed-in account cannot write to this repository)";
      }
    }

    // A dropped connection or a throttled socket should not cost 2 GB of
    // transfer: try again from the start a couple of times before giving up.
    // A 4xx answer means GitHub rejected the request itself, so retrying it
    // would only repeat the same rejection.
    const bool transient = rc != CURLE_OK || code == 0 || code >= 500 || code == 429 || code == 408;
    if (transient && x->attempt < kMaxRetries) {
      ++x->attempt;
      queue_.push_front(x);
      PostLog("Retrying " + x->name + " (attempt " + std::to_string(x->attempt + 1) + " of " +
                  std::to_string(kMaxRetries + 1) + "): " + why,
              "warn");
      return;
    }

    ++failed_;
    Emit({{"kind", "file_complete"}, {"id", x->id}, {"name", x->name}});
    PostLog("Failed " + x->name + " (" + why + ")", "err");
    delete x;
  }

  double Tick(SteadyClock::time_point now, double previousAggregate) {
    json events = json::array();
    uint64_t inFlight = 0;
    for (auto& kv : active_) {
      Xfer* x = kv.second;
      x->samples.emplace_back(now, x->sent);
      while (x->samples.size() > 1 &&
             std::chrono::duration<double>(now - x->samples.front().first).count() > 3.0)
        x->samples.pop_front();

      const auto& oldest = x->samples.front();
      const double window = std::chrono::duration<double>(now - oldest.first).count();
      double windowRate = 0.0;
      if (window > 0.05 && x->sent >= oldest.second)
        windowRate = static_cast<double>(x->sent - oldest.second) / window;
      // libcurl reports progress in bursts when the socket buffers drain, so
      // ease the windowed rate instead of putting raw bursts on screen.
      if (x->speed <= 0.0) {
        x->speed = windowRate;
      } else {
        const double eased = x->speed * 0.85 + windowRate * 0.15;
        x->speed = x->sent >= x->total ? std::max(windowRate, eased * 0.5) : eased;
      }
      inFlight += x->sent;

      const double pct =
          x->total ? 100.0 * static_cast<double>(x->sent) / static_cast<double>(x->total) : 0.0;
      const double remaining = static_cast<double>(x->total - std::min(x->sent, x->total));
      const double eta = x->speed > 1.0 ? remaining / x->speed : -1.0;
      events.push_back({{"kind", "progress"},
                        {"id", x->id},
                        {"name", x->name},
                        {"pct", std::round(pct * 10.0) / 10.0},
                        {"speed", FormatSpeed(x->speed)},
                        {"eta", FormatEta(eta)}});
    }

    const bool busy = !active_.empty();
    const double doneBytes =
        static_cast<double>(completedBytes_) + static_cast<double>(inFlight);

    // Combined speed is measured on the batch as a whole: bytes confirmed
    // across every transfer over a sliding window, so a burst on one
    // connection cannot inflate or starve the figure.
    batchSamples_.emplace_back(now, static_cast<uint64_t>(doneBytes));
    while (batchSamples_.size() > 1 &&
           std::chrono::duration<double>(now - batchSamples_.front().first).count() > 3.0)
      batchSamples_.pop_front();
    const auto& batchOldest = batchSamples_.front();
    const double batchWindow =
        std::chrono::duration<double>(now - batchOldest.first).count();
    double windowSpeed = 0.0;
    if (batchWindow > 0.05 && doneBytes >= static_cast<double>(batchOldest.second))
      windowSpeed = (doneBytes - static_cast<double>(batchOldest.second)) / batchWindow;
    double shown = busy || previousAggregate > 0.0 ? previousAggregate * 0.6 + windowSpeed * 0.4
                                                    : 0.0;
    if (!busy) shown *= 0.5;
    const double pctOverall =
        totalBytes_ ? 100.0 * doneBytes / static_cast<double>(totalBytes_) : 0.0;
    const double remaining = totalBytes_ ? static_cast<double>(totalBytes_) - doneBytes : 0.0;
    const double eta = shown > 1.0 ? remaining / shown : -1.0;

    events.push_back({{"kind", "aggregate"},
                      {"speed", FormatSpeed(shown)},
                      {"eta", FormatEta(eta)},
                      {"active", static_cast<int>(active_.size())},
                      {"workers", workers_}});
    events.push_back({{"kind", "overall"}, {"pct", std::round(pctOverall * 10.0) / 10.0}});
    if (!active_.empty())
      events.push_back({{"kind", "current"}, {"name", active_.begin()->second->name}});
    Emit({{"kind", "batch"}, {"events", events}});
    return shown;
  }

  std::string token_, repo_, tag_;
  std::vector<std::string> paths_;
  int workers_;
  long long releaseId_ = 0;
  std::deque<Xfer*> queue_;
  std::map<CURL*, Xfer*> active_;
  std::map<std::string, long long> existingAssets_;
  std::deque<std::pair<SteadyClock::time_point, uint64_t>> batchSamples_;
  uint64_t totalBytes_ = 0;
  uint64_t completedBytes_ = 0;
  int uploaded_ = 0;
  int failed_ = 0;
  std::atomic<bool> cancel_{false};
  std::atomic<bool> done_{false};
};

// -------------------------------------------------------------- download ---

struct DownloadItem {
  long long id = 0;
  std::string name;
  long long size = 0;
};

struct DXfer {
  int id = 0;
  std::string name;
  std::string finalPath;
  std::string partPath;
  uint64_t total = 0;
  uint64_t got = 0;
  double speed = 0.0;
  CURL* handle = nullptr;
  curl_slist* headerList = nullptr;
  std::ofstream file;
  long code = 0;
  int attempt = 0;
  std::deque<std::pair<SteadyClock::time_point, uint64_t>> samples;
};

struct DownloadRequest {
  std::string token;
  std::string repo;
  std::string tag;
  std::string dest;
  std::vector<DownloadItem> items;
  int workers = 8;
};

size_t WriteToFile(char* data, size_t size, size_t nmemb, void* userp) {
  auto* x = static_cast<DXfer*>(userp);
  const size_t len = size * nmemb;
  x->file.write(data, static_cast<std::streamsize>(len));
  if (!x->file) return 0;
  x->got += len;
  return len;
}

class DownloadEngine : public std::enable_shared_from_this<DownloadEngine> {
 public:
  explicit DownloadEngine(DownloadRequest req) : req_(std::move(req)) {}

  void Start() {
    auto self = shared_from_this();
    std::thread([self]() { self->Run(); }).detach();
  }
  void RunBlocking() { Run(); }
  void Cancel() { cancel_ = true; }
  bool done() const { return done_; }
  int finished() const { return finished_; }
  int failed() const { return failed_; }

 private:
  bool SameSize(const std::string& path, uint64_t expect) const {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return false;
    return static_cast<uint64_t>(st.st_size) == expect;
  }

  size_t ExistingSize(const std::string& path) const {
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return 0;
    return static_cast<size_t>(st.st_size);
  }

  void Run() {
    std::string tag = req_.tag;
    std::string repo = req_.repo;
    PostLog("Resolving release " + (tag.empty() ? std::string("latest") : tag) + " \u2026");
    json meta;
    if (tag.empty()) {
      HttpResponse r = HttpRequest("GET",
                                   kApiBase + "/repos/" + repo + "/releases/latest",
                                   req_.token);
      meta = json::parse(r.body, nullptr, false);
      if (meta.is_object() && meta.contains("tag_name")) tag = meta["tag_name"].get<std::string>();
    } else {
      meta = FetchRelease(repo, tag, req_.token, nullptr);
    }
    if (meta.is_discarded() || !meta.is_object() || !meta.contains("assets")) {
      PostError("Could not resolve release " + repo + " @" + (tag.empty() ? "latest" : tag) +
                ". Check the repository, the tag, and that the token can read it.");
      done_ = true;
      Emit({{"kind", "dldone"}, {"msg", "Download failed"}, {"failed", true}});
      return;
    }

    std::map<long long, json> byId;
    for (const auto& a : meta["assets"])
      if (a.contains("id")) byId[a.value("id", 0LL)] = a;

    std::string dest = req_.dest;
    if (dest.empty()) dest = HomeDir() + "/Nedlastinger";
    MakeDirs(dest);
    struct stat destStat;
    if (::stat(dest.c_str(), &destStat) != 0 || !S_ISDIR(destStat.st_mode)) {
      PostError("Destination folder does not exist: " + dest);
      done_ = true;
      Emit({{"kind", "dldone"}, {"msg", "Download failed"}, {"failed", true}});
      return;
    }

    std::deque<DXfer*> queue;
    for (const auto& item : req_.items) {
      auto it = byId.find(item.id);
      if (it == byId.end()) {
        PostLog("Asset " + item.name + " is not on " + tag + " anymore, skipping.", "warn");
        continue;
      }
      auto* x = new DXfer();
      x->id = ++nextId_;
      x->name = it->second.value("name", item.name);
      x->total = static_cast<uint64_t>(it->second.value("size", 0LL));
      x->finalPath = dest + "/" + x->name;
      x->partPath = x->finalPath + ".part";
      if (SameSize(x->finalPath, x->total)) {
        PostLog("Already downloaded: " + x->name, "ok");
        totalBytes_ += x->total;
        completedBytes_ += x->total;
        ++finished_;
        delete x;
        continue;
      }
      totalBytes_ += x->total;
      remainingIds_[x] = item.id;
      queue.push_back(x);
    }
    if (queue.empty()) {
      done_ = true;
      Emit({{"kind", "dldone"},
            {"msg", finished_ > 0 ? "Everything was already downloaded" : "Nothing selected"},
            {"failed", false}});
      return;
    }
    PostLog("Downloading " + std::to_string(queue.size()) + " asset(s), " +
                FormatSize(static_cast<double>(totalBytes_)) +
                (completedBytes_ ? " (" + FormatSize(static_cast<double>(completedBytes_)) +
                                       " already on disk)" : std::string()) +
                ", " + std::to_string(req_.workers) + " parallel connections, into " + dest,
            "info");

    CURLM* multi = curl_multi_init();
    curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, static_cast<long>(req_.workers));
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, static_cast<long>(req_.workers));

    double aggregate = 0.0;
    auto lastTick = SteadyClock::now();
    while ((!queue.empty() || !active_.empty()) && !cancel_) {
      StartQueued(multi, queue);
      int running = 0;
      curl_multi_perform(multi, &running);
      int msgs = 0;
      while (CURLMsg* msg = curl_multi_info_read(multi, &msgs)) {
        if (msg->msg == CURLMSG_DONE) Finish(multi, msg->easy_handle, msg->data.result);
      }
      if (!queue.empty() || !active_.empty()) curl_multi_poll(multi, nullptr, 0, 100, nullptr);

      auto now = SteadyClock::now();
      const double dt = std::chrono::duration<double>(now - lastTick).count();
      if (dt >= kProgressTickMs / 1000.0) {
        aggregate = Tick(now, aggregate);
        lastTick = now;
      }
    }

    for (auto& kv : active_) {
      curl_multi_remove_handle(multi, kv.first);
      curl_easy_cleanup(kv.first);
      delete kv.second;
    }
    active_.clear();
    curl_multi_cleanup(multi);
    for (DXfer* x : queue) delete x;

    done_ = true;
    if (cancel_) {
      Emit({{"kind", "dldone"}, {"msg", "Download cancelled"}, {"failed", true}});
      return;
    }
    if (failed_ == 0) {
      const std::string msg = std::to_string(finished_) + " asset(s) downloaded to " + dest;
      PostLog(msg, "ok");
      Emit({{"kind", "dldone"}, {"msg", msg}, {"failed", false}});
    } else {
      const std::string msg =
          std::to_string(failed_) + " download(s) failed, " + std::to_string(finished_) + " ok";
      PostLog(msg, "err");
      Emit({{"kind", "dldone"}, {"msg", msg}, {"failed", true}});
    }
  }

  void StartQueued(CURLM* multi, std::deque<DXfer*>& queue) {
    while (!queue.empty() && active_.size() < static_cast<size_t>(req_.workers) && !cancel_) {
      DXfer* x = queue.front();
      queue.pop_front();
      if (!StartXfer(multi, x)) {
        delete x;
        ++failed_;
      }
    }
  }

  bool StartXfer(CURLM* multi, DXfer* x) {
    const std::string url = kApiBase + "/repos/" + req_.repo + "/releases/assets/" +
                            std::to_string(remainingIds_[x]);
    const size_t have = ExistingSize(x->partPath);
    x->got = have;

    x->file.close();
    x->file.clear();
    x->file.open(x->partPath, have > 0 ? (std::ios::binary | std::ios::app) : std::ios::binary);
    if (!x->file) {
      PostLog("Cannot write " + x->partPath, "err");
      return false;
    }

    CURL* h = curl_easy_init();
    if (!h) return false;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Authorization: Bearer " + req_.token).c_str());
    headers = curl_slist_append(headers, "Accept: application/octet-stream");
    headers = curl_slist_append(headers, (std::string("X-GitHub-Api-Version: ") + kApiVersion).c_str());
    headers = curl_slist_append(headers, (std::string("User-Agent: ") + kUserAgent).c_str());
    headers = curl_slist_append(headers, "Expect:");

    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, WriteToFile);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, x);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 256L * 1024L);
    curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
    if (have > 0 && have < x->total)
      curl_easy_setopt(h, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(have));

    x->handle = h;
    x->headerList = headers;
    if (curl_multi_add_handle(multi, h) != CURLM_OK) {
      curl_slist_free_all(headers);
      curl_easy_cleanup(h);
      x->handle = nullptr;
      return false;
    }
    active_[h] = x;
    Emit({{"kind", "dlqueued"},
          {"id", x->id},
          {"name", x->name},
          {"total", static_cast<double>(x->total)}});
    return true;
  }

  void Finish(CURLM* multi, CURL* handle, CURLcode rc) {
    auto it = active_.find(handle);
    if (it == active_.end()) return;
    DXfer* x = it->second;
    active_.erase(it);
    curl_multi_remove_handle(multi, handle);
    long code = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &code);
    x->code = code;
    curl_slist_free_all(x->headerList);
    x->headerList = nullptr;
    curl_easy_cleanup(handle);
    x->handle = nullptr;
    x->file.close();

    const bool sizeOk = x->total == 0 || x->got >= x->total;
    if (rc == CURLE_OK && (code == 200 || code == 206 || code == 0) && sizeOk) {
      ::rename(x->partPath.c_str(), x->finalPath.c_str());
      completedBytes_ += x->total;
      ++finished_;
      Emit({{"kind", "dlfile"}, {"id", x->id}, {"name", x->name}});
      PostLog("Downloaded " + x->name + " (" + FormatSize(static_cast<double>(x->total)) + ")", "ok");
      delete x;
      return;
    }

    ++failed_;
    std::string why = rc != CURLE_OK ? curl_easy_strerror(rc)
                                     : "HTTP " + std::to_string(code);
    if (rc == CURLE_OK && !sizeOk)
      why = "incomplete (" + FormatSize(static_cast<double>(x->got)) + " of " +
            FormatSize(static_cast<double>(x->total)) + ")";
    Emit({{"kind", "dlfile"}, {"id", x->id}, {"name", x->name}});
    PostLog("Failed " + x->name + " (" + why + ")", "err");
    delete x;
  }

  double Tick(SteadyClock::time_point now, double previous) {
    json events = json::array();
    uint64_t inFlight = 0;
    for (auto& kv : active_) {
      DXfer* x = kv.second;
      x->samples.emplace_back(now, x->got);
      while (x->samples.size() > 1 &&
             std::chrono::duration<double>(now - x->samples.front().first).count() > 3.0)
        x->samples.pop_front();
      const auto& oldest = x->samples.front();
      const double window = std::chrono::duration<double>(now - oldest.first).count();
      double rate = 0.0;
      if (window > 0.05 && x->got >= oldest.second)
        rate = static_cast<double>(x->got - oldest.second) / window;
      x->speed = x->speed <= 0.0 ? rate : x->speed * 0.7 + rate * 0.3;
      inFlight += x->got;

      const double pct =
          x->total ? 100.0 * static_cast<double>(x->got) / static_cast<double>(x->total) : 0.0;
      const double remaining = static_cast<double>(x->total > x->got ? x->total - x->got : 0);
      const double eta = x->speed > 1.0 ? remaining / x->speed : -1.0;
      events.push_back({{"kind", "dlprogress"},
                        {"id", x->id},
                        {"name", x->name},
                        {"pct", std::round(pct * 10.0) / 10.0},
                        {"speed", FormatSpeed(x->speed)},
                        {"eta", FormatEta(eta)}});
    }

    const bool busy = !active_.empty();
    const double doneBytes = static_cast<double>(completedBytes_) + static_cast<double>(inFlight);
    batchSamples_.emplace_back(now, static_cast<uint64_t>(doneBytes));
    while (batchSamples_.size() > 1 &&
           std::chrono::duration<double>(now - batchSamples_.front().first).count() > 3.0)
      batchSamples_.pop_front();
    const auto& oldest = batchSamples_.front();
    const double window = std::chrono::duration<double>(now - oldest.first).count();
    double windowSpeed = 0.0;
    if (window > 0.05 && doneBytes >= static_cast<double>(oldest.second))
      windowSpeed = (doneBytes - static_cast<double>(oldest.second)) / window;
    double shown = busy ? previous * 0.6 + windowSpeed * 0.4 : previous * 0.3;

    const double pctOverall =
        totalBytes_ ? 100.0 * doneBytes / static_cast<double>(totalBytes_) : 0.0;
    const double left = totalBytes_ ? static_cast<double>(totalBytes_) - doneBytes : 0.0;
    events.push_back({{"kind", "dlaggregate"},
                      {"speed", FormatSpeed(shown)},
                      {"eta", FormatEta(shown > 1.0 ? left / shown : -1.0)},
                      {"done", FormatSize(doneBytes)},
                      {"total", FormatSize(static_cast<double>(totalBytes_))},
                      {"active", static_cast<int>(active_.size())}});
    events.push_back({{"kind", "dloverall"}, {"pct", std::round(pctOverall * 10.0) / 10.0}});
    if (!active_.empty())
      events.push_back(
          {{"kind", "dlstatus"}, {"name", active_.begin()->second->name}});
    Emit({{"kind", "batch"}, {"events", events}});
    return shown;
  }

  DownloadRequest req_;
  std::map<CURL*, DXfer*> active_;
  std::map<DXfer*, long long> remainingIds_;
  std::deque<std::pair<SteadyClock::time_point, uint64_t>> batchSamples_;
  uint64_t totalBytes_ = 0;
  uint64_t completedBytes_ = 0;
  int nextId_ = 0;
  int finished_ = 0;
  int failed_ = 0;
  std::atomic<bool> cancel_{false};
  std::atomic<bool> done_{false};
};

void LoadReleasesAsync(Config cfg) {
  std::thread([cfg]() {
    HttpResponse r = HttpRequest(
        "GET", kApiBase + "/repos/" + cfg.repo + "/releases?per_page=100", cfg.token);
    json arr = json::parse(r.body, nullptr, false);
    if (r.code != 200 || !arr.is_array()) {
      std::string why = r.err.empty() ? ("HTTP " + std::to_string(r.code)) : r.err;
      PostError("Could not list releases (" + why + ").");
      return;
    }
    json list = json::array();
    for (const auto& rel : arr) {
      if (!rel.is_object()) continue;
      json assets = json::array();
      if (rel.contains("assets") && rel["assets"].is_array()) {
        for (const auto& a : rel["assets"]) {
          assets.push_back({{"id", a.value("id", 0LL)},
                            {"name", a.value("name", std::string())},
                            {"size", a.value("size", 0LL)}});
        }
      }
      list.push_back({{"tag", rel.value("tag_name", std::string())},
                      {"name", rel.value("name", std::string())},
                      {"draft", rel.value("draft", false)},
                      {"prerelease", rel.value("prerelease", false)},
                      {"assets", assets}});
    }
    Emit({{"kind", "releases"}, {"data", list}});
    PostLog("Loaded " + std::to_string(list.size()) + " release(s) from " + cfg.repo + ".");
  }).detach();
}

// ------------------------------------------------------------ asset lists ---

void LoadAssetsAsync(Config cfg) {
  std::thread([cfg]() {
    HttpResponse r;
    json j = FetchRelease(cfg.repo, cfg.tag, cfg.token, &r);
    if (j.empty() || !j.is_object()) {
      std::string why = r.err.empty() ? ("HTTP " + std::to_string(r.code)) : r.err;
      PostError("Failed to fetch release assets (" + why + ").");
      return;
    }
    json list = json::array();
    if (j.contains("assets") && j["assets"].is_array()) {
      for (const auto& a : j["assets"]) {
        list.push_back({{"id", a.value("id", 0LL)},
                        {"name", a.value("name", std::string())},
                        {"size", a.value("size", 0LL)}});
      }
    }
    Emit({{"kind", "assets"}, {"data", list}});
    PostLog("Loaded " + std::to_string(list.size()) + " asset(s) from " + cfg.tag + ".");
  }).detach();
}

void DeleteAssetAsync(Config cfg, long long assetId, std::string name) {
  std::thread([cfg, assetId, name]() {
    HttpResponse r = HttpRequest(
        "DELETE",
        kApiBase + "/repos/" + cfg.repo + "/releases/assets/" +
            std::to_string(assetId),
        cfg.token);
    if (r.ok()) {
      PostLog("Deleted " + name + ".", "ok");
      LoadAssetsAsync(cfg);
    } else {
      std::string why = r.err.empty() ? ("HTTP " + std::to_string(r.code)) : r.err;
      PostError("Could not delete " + name + " (" + why + ").");
    }
  }).detach();
}

// -------------------------------------------------------------------- app ---

wxDECLARE_EVENT(EVT_UI_JSON, wxThreadEvent);
wxDEFINE_EVENT(EVT_UI_JSON, wxThreadEvent);

wxFrame* g_frame = nullptr;

class FileCollector : public wxDirTraverser {
 public:
  explicit FileCollector(std::vector<std::string>& out) : out_(out) {}
  wxDirTraverseResult OnFile(const wxString& path) override {
    out_.push_back(path.utf8_string());
    return wxDIR_CONTINUE;
  }
  wxDirTraverseResult OnDir(const wxString&) override { return wxDIR_CONTINUE; }

 private:
  std::vector<std::string>& out_;
};

class MainFrame : public wxFrame {
 public:
  MainFrame()
      : wxFrame(nullptr, wxID_ANY, "GitHub Release Download/Uploader", wxDefaultPosition,
                wxSize(1180, 840)) {
    g_frame = this;
    SetSink();
    web_ = wxWebView::New(this, wxID_ANY);
    web_->AddScriptMessageHandler("wx");
    web_->Bind(wxEVT_WEBVIEW_LOADED, &MainFrame::OnLoaded, this);
    web_->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &MainFrame::OnScriptMessage, this);
    Bind(EVT_UI_JSON, &MainFrame::OnUiJson, this);
    Bind(wxEVT_CLOSE_WINDOW, &MainFrame::OnClose, this);

    const wxString temp = wxStandardPaths::Get().GetTempDir() +
                          wxFileName::GetPathSeparator() + "gh_uploader_ui.html";
    {
      wxFile out(temp, wxFile::write);
      if (out.IsOpened()) out.Write(wxString::FromUTF8(kUiHtml));
    }
    web_->LoadURL("file://" + temp);

    if (std::getenv("GHRU_SELFTEST")) {
      std::thread([this]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        wxTheApp->CallAfter([this]() {
          web_->RunScriptAsync(
              "handleEvent({kind:'batch', events:["
              "{kind:'progress', id:99, name:'probe.bin', pct:50, speed:'1.0 MB/s', eta:'2s'},"
              "{kind:'aggregate', speed:'1.0 MB/s', eta:'2s', active:1, workers:4},"
              "{kind:'overall', pct:50}]});"
              "let click = 'n/a';"
              "try { startUpload(); click = 'ok'; } catch (e) { click = 'throw: ' + e.message; }"
              "requestAnimationFrame(() => requestAnimationFrame(() => {"
              "  const fill = document.querySelector('#active-uploads .upload-fill');"
              "  window.wx.postMessage('SELFTEST:' + JSON.stringify({"
              "    ready: typeof handleEvent, click: click,"
              "    session: document.getElementById('sess-txt').textContent,"
              "    download: typeof startDownload, releases: typeof loadReleases,"
              "    dlPage: !!document.getElementById('page-download'),"
              "    tokenSaved: document.getElementById('token').value.length > 0,"
              "    fill: fill ? fill.style.transform : 'missing',"
              "    fillWidth: fill ? Math.round(fill.getBoundingClientRect().width) : -1,"
              "    overallWidth: Math.round(document.getElementById('overall-bar').getBoundingClientRect().width),"
              "    trackWidth: Math.round(fill ? fill.parentElement.getBoundingClientRect().width : -1),"
              "    overallBar: document.getElementById('overall-bar').style.transform,"
              "    speedTile: document.getElementById('st-speed').textContent,"
              "    rowText: document.querySelector('#active-uploads .upload-meta').textContent"
              "  }));"
              "}));");
        });
      }).detach();
    }
  }

  ~MainFrame() override {
    std::lock_guard<std::mutex> lock(g_sinkMutex);
    g_sink = nullptr;
    g_frame = nullptr;
  }

 private:
  static void SetSink() {
    std::lock_guard<std::mutex> lock(g_sinkMutex);
    g_sink = [](const json& payload) {
      if (!g_frame) return;
      auto* evt = new wxThreadEvent(EVT_UI_JSON);
      evt->SetPayload(payload.dump());
      wxQueueEvent(g_frame, evt);
    };
  }

  void OnLoaded(wxWebViewEvent&) {
    if (std::getenv("GHRU_SELFTEST")) {
      std::fprintf(stderr, "[selftest] webview loaded\n");
      std::fflush(stderr);
    }
    const Config cfg = LoadConfig();
    Emit({{"kind", "config"},
          {"token", cfg.token},
          {"repo", cfg.repo},
          {"tag", cfg.tag},
          {"dest", cfg.dest},
          {"workers", cfg.workers}});
    if (!cfg.token.empty()) {
      CheckToken(cfg);
    } else {
      Emit({{"kind", "auth"},
            {"status", "signed_out"},
            {"login", ""},
            {"message", "Not signed in"}});
      PostLog("No saved GitHub session yet. The token is stored once and reused next time.");
      ImportGhToken(true);
    }
  }

  void OnScriptMessage(wxWebViewEvent& evt) {
    const std::string msg = evt.GetString().utf8_string();
    if (std::getenv("GHRU_SELFTEST")) {
      std::fprintf(stderr, "[selftest] message: %s\n", msg.substr(0, 200).c_str());
      std::fflush(stderr);
    }

    // GHRU_SELFTEST=1: have the page report its wiring back and exit.
    if (msg.rfind("SELFTEST:", 0) == 0) {
      std::printf("%s\n", msg.c_str());
      std::fflush(stdout);
      Close(true);
      return;
    }

    auto payloadOf = [&msg](size_t prefixLen) {
      return json::parse(msg.substr(prefixLen), nullptr, false);
    };

    if (msg == "BROWSE_FILES") {
      wxFileDialog dlg(this, "Select files to upload", "", "", "All files (*.*)|*.*",
                       wxFD_OPEN | wxFD_MULTIPLE | wxFD_FILE_MUST_EXIST);
      if (dlg.ShowModal() == wxID_OK) {
        wxArrayString paths;
        dlg.GetPaths(paths);
        json list = json::array();
        for (const auto& p : paths) list.push_back(p.utf8_string());
        Emit({{"kind", "files"}, {"paths", list}});
      }
      return;
    }

    if (msg == "BROWSE_FOLDER") {
      wxDirDialog dlg(this, "Select a folder to upload", "", wxDD_DEFAULT_STYLE);
      if (dlg.ShowModal() == wxID_OK) {
        std::vector<std::string> files;
        FileCollector collector(files);
        wxDir dir(dlg.GetPath());
        dir.Traverse(collector, "*", wxDIR_FILES | wxDIR_DIRS);
        std::sort(files.begin(), files.end());
        json list = json::array();
        for (const auto& f : files) list.push_back(f);
        Emit({{"kind", "files"}, {"paths", list}});
      }
      return;
    }

    if (msg.rfind("SAVE_CONFIG:", 0) == 0) {
      json p = payloadOf(strlen("SAVE_CONFIG:"));
      if (p.is_discarded()) return;
      Config saved = LoadConfig();
      saved.repo = p.value("repo", saved.repo);
      saved.tag = p.value("tag", saved.tag);
      saved.workers = std::clamp(p.value("workers", saved.workers), 1, kMaxWorkers);
      saved.dest = p.value("dest", saved.dest);
      const std::string typed = p.value("token", "");
      if (p.value("persist", true)) saved.token = typed;
      SaveConfig(saved);
      return;
    }

    if (msg == "SIGN_IN_GH") {
      PostLog("Importing the gh CLI session\u2026");
      ImportGhToken(false);
      return;
    }

    if (msg.rfind("VERIFY_TOKEN:", 0) == 0) {
      json p = payloadOf(strlen("VERIFY_TOKEN:"));
      if (p.is_discarded()) return;
      Config cfg = LoadConfig();
      cfg.token = p.value("token", "");
      SaveConfig(cfg);
      CheckToken(cfg);
      return;
    }

    if (msg == "SIGN_OUT") {
      Config cfg = LoadConfig();
      cfg.token.clear();
      SaveConfig(cfg);
      Emit({{"kind", "auth"},
            {"status", "signed_out"},
            {"login", ""},
            {"message", "Signed out"}});
      PostLog("Signed out. The saved GitHub token was removed.");
      return;
    }

    if (msg == "OPEN_TOKEN_PAGE") {
      wxLaunchDefaultBrowser(
          "https://github.com/settings/tokens/new?scopes=repo&description=GitHub%20Release%20"
          "Uploader%20Pro");
      return;
    }

    if (msg.rfind("START_UPLOAD:", 0) == 0) {
      json p = payloadOf(strlen("START_UPLOAD:"));
      if (p.is_discarded()) return;
      Config cfg;
      cfg.token = p.value("token", "");
      cfg.repo = p.value("repo", "");
      cfg.tag = p.value("tag", "");
      cfg.workers = std::clamp(p.value("workers", 8), 1, kMaxWorkers);
      cfg.dest = p.value("dest", std::string());
      if (p.value("persist", true) && !cfg.token.empty()) SaveConfig(cfg);
      if (cfg.token.empty()) {
        PostError("A GitHub token is required.");
        return;
      }

      std::vector<std::string> paths;
      if (p.contains("paths") && p["paths"].is_array())
        for (const auto& v : p["paths"]) paths.push_back(v.get<std::string>());
      if (paths.empty()) {
        PostError("No files selected.");
        return;
      }
      if (batch_ && !batch_->done()) {
        PostError("An upload is already running.");
        return;
      }
      batch_ = std::make_shared<Engine>(cfg.token, cfg.repo, cfg.tag, paths, cfg.workers);
      batch_->Start();
      return;
    }

    if (msg.rfind("LOAD_ASSETS:", 0) == 0) {
      json p = payloadOf(strlen("LOAD_ASSETS:"));
      if (p.is_discarded()) return;
      Config cfg;
      cfg.token = p.value("token", "");
      cfg.repo = p.value("repo", "");
      cfg.tag = p.value("tag", "");
      LoadAssetsAsync(cfg);
      return;
    }

    if (msg.rfind("LOAD_RELEASES:", 0) == 0) {
      json p = payloadOf(strlen("LOAD_RELEASES:"));
      if (p.is_discarded()) return;
      Config cfg = LoadConfig();
      cfg.token = p.value("token", cfg.token);
      cfg.repo = p.value("repo", cfg.repo);
      if (cfg.repo.empty()) {
        PostError("A repository (owner/name) is required.");
        return;
      }
      LoadReleasesAsync(cfg);
      return;
    }

    if (msg == "BROWSE_DEST") {
      wxDirDialog dlg(this, "Choose where downloads go", LoadConfig().dest, wxDD_DEFAULT_STYLE);
      if (dlg.ShowModal() == wxID_OK) {
        Config cfg = LoadConfig();
        cfg.dest = dlg.GetPath().utf8_string();
        SaveConfig(cfg);
        Emit({{"kind", "dest"}, {"path", cfg.dest}});
      }
      return;
    }

    if (msg.rfind("START_DOWNLOAD:", 0) == 0) {
      json p = payloadOf(strlen("START_DOWNLOAD:"));
      if (p.is_discarded()) return;
      DownloadRequest req;
      req.token = p.value("token", "");
      req.repo = p.value("repo", "");
      req.tag = p.value("tag", "");
      req.dest = p.value("dest", "");
      req.workers = std::clamp(p.value("workers", 8), 1, kMaxWorkers);
      if (req.token.empty() || req.repo.empty()) {
        PostError("A GitHub token and repository are required.");
        return;
      }
      if (p.contains("assets") && p["assets"].is_array()) {
        for (const auto& a : p["assets"]) {
          DownloadItem item;
          item.id = a.value("id", 0LL);
          item.name = a.value("name", std::string());
          item.size = a.value("size", 0LL);
          if (item.id) req.items.push_back(item);
        }
      }
      if (req.items.empty()) {
        PostError("Select at least one asset to download.");
        return;
      }
      Config saved = LoadConfig();
      saved.repo = req.repo;
      saved.tag = req.tag;
      saved.dest = req.dest;
      saved.workers = req.workers;
      if (!req.token.empty() && p.value("persist", true)) saved.token = req.token;
      SaveConfig(saved);
      if (dl_ && !dl_->done()) {
        PostError("A download is already running.");
        return;
      }
      dl_ = std::make_shared<DownloadEngine>(req);
      dl_->Start();
      return;
    }

    if (msg.rfind("DELETE_ASSET:", 0) == 0) {
      json p = payloadOf(strlen("DELETE_ASSET:"));
      if (p.is_discarded()) return;
      Config cfg;
      cfg.token = p.value("token", "");
      cfg.repo = p.value("repo", "");
      DeleteAssetAsync(cfg, p.value("assetId", 0LL), p.value("assetName", std::string("asset")));
      return;
    }
  }

  void OnUiJson(wxThreadEvent& evt) {
    wxString script = "handleEvent(";
    script += wxString::FromUTF8(evt.GetPayload<std::string>());
    script += ");";
    web_->RunScriptAsync(script);
  }

  void OnClose(wxCloseEvent& evt) {
    if (batch_) batch_->Cancel();
    if (dl_) dl_->Cancel();
    evt.Skip();
  }

  wxWebView* web_ = nullptr;
  std::shared_ptr<Engine> batch_;
  std::shared_ptr<DownloadEngine> dl_;
};

class App : public wxApp {
 public:
  bool OnInit() override {
    auto* frame = new MainFrame();
    frame->Show();
    return true;
  }
};

}  // namespace

// -------------------------------------------------------------- cli mode ---

namespace {

int RunCli(int argc, char** argv) {
  std::string repo, tag, token, dest;
  int workers = 8;
  bool download = false;
  std::vector<std::string> paths;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&](const char* name) -> std::string {
      if (i + 1 < argc) return argv[++i];
      std::fprintf(stderr, "Missing value for %s\n", name);
      std::exit(2);
    };
    if (a == "--repo")
      repo = next("--repo");
    else if (a == "--tag")
      tag = next("--tag");
    else if (a == "--token")
      token = next("--token");
    else if (a == "--workers")
      workers = std::atoi(next("--workers").c_str());
    else if (a == "--verify")
      continue;
    else if (a == "--dest")
      dest = next("--dest");
    else if (a == "--download")
      download = true;
    else
      paths.push_back(a);
  }
  const Config cfg = LoadConfig();
  if (token.empty()) token = cfg.token;
  if (repo.empty()) repo = cfg.repo;
  if (tag.empty()) tag = cfg.tag;

  json configOut;
  bool verifyOnly = false;
  for (int i = 2; i < argc; ++i)
    if (std::strcmp(argv[i], "--verify") == 0) verifyOnly = true;

  if (verifyOnly) {
    HttpResponse r = HttpRequest("GET", kApiBase + "/user", token);
    json j = json::parse(r.body, nullptr, false);
    std::printf("{\"code\": %ld, \"login\": \"%s\", \"error\": \"%s\"}\n", r.code,
                j.is_object() && j.contains("login") ? j["login"].get<std::string>().c_str() : "",
                r.err.c_str());
    return r.code == 200 ? 0 : 1;
  }

  if (download) {
    if (token.empty() || repo.empty()) {
      std::fprintf(stderr, "Usage: github-release-uploader --cli --download --repo owner/name "
                           "[--tag TAG] [--dest DIR] [--workers N] [ASSET...]\n");
      return 2;
    }
    json meta = tag.empty()
                    ? json::parse(HttpRequest("GET", kApiBase + "/repos/" + repo +
                                                       "/releases/latest", token).body,
                                  nullptr, false)
                    : FetchRelease(repo, tag, token, nullptr);
    if (!meta.is_object() || !meta.contains("assets")) {
      std::fprintf(stderr, "Release not found\n");
      return 1;
    }
    DownloadRequest req;
    req.token = token;
    req.repo = repo;
    req.tag = meta.value("tag_name", tag);
    req.dest = dest;
    req.workers = workers;
    for (const auto& a : meta["assets"]) {
      const std::string name = a.value("name", std::string());
      if (!paths.empty() &&
          std::find(paths.begin(), paths.end(), name) == paths.end())
        continue;
      req.items.push_back({a.value("id", 0LL), name, a.value("size", 0LL)});
    }
    {
      std::lock_guard<std::mutex> lock(g_sinkMutex);
      g_sink = [](const json& p) {
        const std::string kind = p.value("kind", "");
        if (kind == "log") {
          std::printf("%s\n", p.value("msg", "").c_str());
        } else if (kind == "dlaggregate") {
          std::printf("\r[combined %s  eta %s  %s/%s]   ", p.value("speed", "").c_str(),
                      p.value("eta", "").c_str(), p.value("done", "").c_str(),
                      p.value("total", "").c_str());
          std::fflush(stdout);
        } else if (kind == "dldone") {
          std::printf("\n%s\n", p.value("msg", "").c_str());
        }
      };
    }
    auto engine = std::make_shared<DownloadEngine>(req);
    engine->RunBlocking();
    return engine->failed() == 0 ? 0 : 1;
  }

  if (token.empty() || repo.empty() || tag.empty() || paths.empty()) {
    std::fprintf(stderr,
                 "Usage: github-release-uploader --cli --repo owner/name --tag TAG [--workers N] "
                 "FILE...\n");
    return 2;
  }

  {
    std::lock_guard<std::mutex> lock(g_sinkMutex);
    g_sink = [](const json& p) {
      const std::string kind = p.value("kind", "");
      if (kind == "log") {
        std::printf("%s\n", p.value("msg", "").c_str());
      } else if (kind == "batch") {
        for (const auto& e : p.value("events", json::array())) {
          if (e.value("kind", "") == "dlprogress" || e.value("kind", "") == "progress")
            std::printf("\r  %s %5.1f%% %s -> %s   ", e.value("name", "").c_str(),
                        e.value("pct", 0.0), e.value("speed", "").c_str(),
                        e.value("eta", "").c_str());
        }
        std::fflush(stdout);
      } else if (kind == "aggregate") {
        std::printf("\r[combined %s  eta %s  active %d]   ", p.value("speed", "").c_str(),
                    p.value("eta", "").c_str(), p.value("active", 0));
        std::fflush(stdout);
      } else if (kind == "done") {
        std::printf("\n%s\n", p.value("msg", "").c_str());
      }
    };
  }
  auto engine = std::make_shared<Engine>(token, repo, tag, paths, workers);
  engine->RunBlocking();
  return engine->failed() == 0 ? 0 : 1;
}

}  // namespace

wxIMPLEMENT_APP_NO_MAIN(App);

int main(int argc, char** argv) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  int rc = 0;
  if (argc > 1 && std::strcmp(argv[1], "--cli") == 0) {
    rc = RunCli(argc, argv);
  } else {
    rc = wxEntry(argc, argv);
  }
  curl_global_cleanup();
  return rc;
}
