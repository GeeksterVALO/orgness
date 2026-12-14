#include "llm/web_tools.hpp"

#include "org/document.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <curl/curl.h>
#else
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netdb.h>
#include <netinet/in.h>
#endif
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <sstream>

namespace orgness::llm {

namespace {

std::once_flag g_web_curl_once;
constexpr size_t kMaxFetchDownloadBytes = 512 * 1024;

void EnsureCurl() {
  std::call_once(g_web_curl_once,
                 [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (char c : sv) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

bool IsPrivateIpv4(uint32_t host_order_ip) {
  const uint8_t a = static_cast<uint8_t>((host_order_ip >> 24) & 0xffu);
  const uint8_t b = static_cast<uint8_t>((host_order_ip >> 16) & 0xffu);
  if (a == 0 || a == 10 || a == 127) return true;
  if (a == 169 && b == 254) return true;
  if (a == 172 && b >= 16 && b <= 31) return true;
  if (a == 192 && b == 168) return true;
  if (a == 100 && b >= 64 && b <= 127) return true;
  return false;
}

bool IsPrivateIpv6(const in6_addr& addr) {
  if (IN6_IS_ADDR_LOOPBACK(&addr) || IN6_IS_ADDR_UNSPECIFIED(&addr) ||
      IN6_IS_ADDR_LINKLOCAL(&addr) || IN6_IS_ADDR_MULTICAST(&addr)) {
    return true;
  }
  const uint8_t first = addr.s6_addr[0];
  if ((first & 0xfe) == 0xfc) {  // fc00::/7 ULA
    return true;
  }
  return false;
}

struct FetchBuf {
  std::string body;
  std::string content_type;
  size_t max_bytes = kMaxFetchDownloadBytes;
  const std::function<bool()>* cancelled = nullptr;
};

size_t WebWriteCb(char* ptr, size_t size, size_t nmemb, void* ud) {
  auto* fb = static_cast<FetchBuf*>(ud);
  const size_t total = size * nmemb;
  if (fb->cancelled && *fb->cancelled && (*fb->cancelled)()) {
    return 0;
  }
  if (fb->body.size() < fb->max_bytes) {
    const size_t take = std::min(fb->max_bytes - fb->body.size(), total);
    fb->body.append(ptr, take);
  }
  return total;
}

size_t WebHeaderCb(char* ptr, size_t size, size_t nmemb, void* ud) {
  auto* fb = static_cast<FetchBuf*>(ud);
  const size_t total = size * nmemb;
  std::string_view line(ptr, total);
  if (line.size() > 13 &&
      org::EqualsIgnoreCaseAscii(line.substr(0, 13), "content-type:")) {
    line.remove_prefix(13);
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      line.remove_prefix(1);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
      line.remove_suffix(1);
    }
    fb->content_type = ToLowerAscii(line);
  }
  return total;
}

int WebProgressCb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* fb = static_cast<FetchBuf*>(clientp);
  return (fb->cancelled && *fb->cancelled && (*fb->cancelled)()) ? 1 : 0;
}

struct SimpleHttpResp {
  int status = 0;
  std::string body;
  std::string content_type;
  std::string redirect_url;
  std::string error;
};

SimpleHttpResp SimpleCurlRequest(
    const std::string& url,
    bool is_post,
    const std::string& post_body,
    const std::vector<std::string>& headers,
    const std::function<bool()>& cancelled,
    size_t max_bytes = kMaxFetchDownloadBytes,
    bool follow_redirects = true) {
  EnsureCurl();
  SimpleHttpResp out;
  CURL* curl = curl_easy_init();
  if (!curl) {
    out.error = "curl_easy_init failed";
    return out;
  }
  struct Guard {
    CURL* c = nullptr;
    curl_slist* h = nullptr;
    ~Guard() {
      if (h) curl_slist_free_all(h);
      if (c) curl_easy_cleanup(c);
    }
  } guard{curl, nullptr};

  for (const auto& hdr : headers) {
    guard.h = curl_slist_append(guard.h, hdr.c_str());
  }
  guard.h = curl_slist_append(guard.h, "Expect:");

  FetchBuf fb;
  fb.max_bytes = max_bytes;
  fb.cancelled = &cancelled;
  char errbuf[CURL_ERROR_SIZE] = {};
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, guard.h);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "orgness/0.1");
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, follow_redirects ? 1L : 0L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WebWriteCb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &fb);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, WebHeaderCb);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &fb);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, WebProgressCb);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &fb);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
  if (is_post) {
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(post_body.size()));
  }
  const CURLcode rc = curl_easy_perform(curl);
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  char* redir = nullptr;
  if (curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redir) == CURLE_OK &&
      redir != nullptr) {
    out.redirect_url = redir;
  }
  out.status = static_cast<int>(code);
  out.body = std::move(fb.body);
  out.content_type = std::move(fb.content_type);
  if (rc != CURLE_OK) {
    out.error = (errbuf[0] != '\0') ? std::string(errbuf)
                                    : std::string(curl_easy_strerror(rc));
  }
  return out;
}

std::string UrlEncode(std::string_view s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 2);
  for (unsigned char c : s) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ') {
      out.push_back('+');
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0f]);
    }
  }
  return out;
}

}  // namespace

std::string HtmlToCleanText(std::string_view html) {
  std::string out;
  out.reserve(html.size() / 2);
  bool in_tag = false;
  bool skip_block = false;
  std::string skip_tag;
  std::string cur_tag;

  for (size_t i = 0; i < html.size(); ++i) {
    const char c = html[i];
    if (in_tag) {
      if (c == '>') {
        in_tag = false;
        const std::string low = ToLowerAscii(cur_tag);
        std::string_view tsv = low;
        const bool closing = !tsv.empty() && tsv.front() == '/';
        if (closing) tsv.remove_prefix(1);
        const size_t sp = tsv.find_first_of(" \t\r\n/");
        const std::string tname(
            sp == std::string_view::npos ? tsv : tsv.substr(0, sp));
        if (!closing &&
            (tname == "script" || tname == "style" || tname == "noscript")) {
          skip_block = true;
          skip_tag = tname;
        } else if (closing && skip_block && tname == skip_tag) {
          skip_block = false;
          skip_tag.clear();
        } else if (!skip_block) {
          if (tname == "br" || tname == "p" || tname == "div" ||
              tname == "section" || tname == "article" || tname == "tr" ||
              tname == "h1" || tname == "h2" || tname == "h3" ||
              tname == "h4" || tname == "h5" || tname == "h6") {
            if (!out.empty() && out.back() != '\n') {
              out.push_back('\n');
            }
          } else if (!closing && tname == "li") {
            if (!out.empty() && out.back() != '\n') {
              out.push_back('\n');
            }
            out += "- ";
          }
        }
        cur_tag.clear();
      } else if (cur_tag.size() < 128) {
        cur_tag.push_back(c);
      }
      continue;
    }
    if (c == '<') {
      in_tag = true;
      cur_tag.clear();
      continue;
    }
    if (skip_block) {
      continue;
    }
    if (c == '&') {
      const size_t semi = html.find(';', i + 1);
      if (semi != std::string_view::npos && semi - i <= 8) {
        const std::string_view ent = html.substr(i + 1, semi - (i + 1));
        if (ent == "amp") {
          out.push_back('&');
          i = semi;
          continue;
        }
        if (ent == "lt") {
          out.push_back('<');
          i = semi;
          continue;
        }
        if (ent == "gt") {
          out.push_back('>');
          i = semi;
          continue;
        }
        if (ent == "quot") {
          out.push_back('"');
          i = semi;
          continue;
        }
        if (ent == "apos" || ent == "#39") {
          out.push_back('\'');
          i = semi;
          continue;
        }
        if (ent == "nbsp") {
          out.push_back(' ');
          i = semi;
          continue;
        }
      }
    }
    if (c == '\r') {
      continue;
    }
    if (c == '\n' || c == '\t' || c == ' ') {
      if (c == '\n') {
        if (!out.empty() && out.back() != '\n') {
          out.push_back('\n');
        }
      } else if (!out.empty() && out.back() != ' ' && out.back() != '\n') {
        out.push_back(' ');
      }
      continue;
    }
    out.push_back(c);
  }

  // Collapse runs of >2 newlines and trim edges.
  std::string cleaned;
  cleaned.reserve(out.size());
  int nl_run = 0;
  for (char c : out) {
    if (c == '\n') {
      ++nl_run;
      if (nl_run <= 2) cleaned.push_back(c);
    } else {
      nl_run = 0;
      cleaned.push_back(c);
    }
  }
  while (!cleaned.empty() && (cleaned.front() == '\n' || cleaned.front() == ' ')) {
    cleaned.erase(cleaned.begin());
  }
  while (!cleaned.empty() && (cleaned.back() == '\n' || cleaned.back() == ' ')) {
    cleaned.pop_back();
  }
  return cleaned;
}

bool IsBlockedWebUrl(std::string_view url,
                     bool allow_loopback,
                     std::string* reason_out) {
  const std::string low = ToLowerAscii(url);
  size_t host_start = 0;
  if (low.starts_with("https://")) {
    host_start = 8;
  } else if (low.starts_with("http://")) {
    host_start = 7;
  } else {
    if (reason_out) *reason_out = "only http:// and https:// URLs are allowed";
    return true;
  }
  size_t auth_end = url.find_first_of("/?#", host_start);
  if (auth_end == std::string_view::npos) auth_end = url.size();
  std::string_view auth = url.substr(host_start, auth_end - host_start);
  if (const size_t at = auth.rfind('@'); at != std::string_view::npos) {
    auth = auth.substr(at + 1);
  }
  std::string host;
  if (!auth.empty() && auth.front() == '[') {
    const size_t rb = auth.find(']');
    host = ToLowerAscii(rb == std::string_view::npos ? auth.substr(1)
                                                     : auth.substr(1, rb - 1));
  } else {
    const size_t colon = auth.find(':');
    host = ToLowerAscii(colon == std::string_view::npos ? auth
                                                        : auth.substr(0, colon));
  }
  if (host.empty()) {
    if (reason_out) *reason_out = "missing host in URL";
    return true;
  }
  if (!allow_loopback &&
      (host == "localhost" || host.ends_with(".localhost") ||
       host.ends_with(".local") || host.ends_with(".internal"))) {
    if (reason_out) *reason_out = "blocked private/local host: " + host;
    return true;
  }
  in_addr v4{};
  if (::inet_pton(AF_INET, host.c_str(), &v4) == 1) {
    const uint32_t ip = ntohl(v4.s_addr);
    const bool is_lo = ((ip >> 24) == 127);
    if (IsPrivateIpv4(ip) && !(allow_loopback && is_lo)) {
      if (reason_out) *reason_out = "blocked private IPv4 address: " + host;
      return true;
    }
    return false;
  }
  in6_addr v6{};
  if (::inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
    const bool is_lo = IN6_IS_ADDR_LOOPBACK(&v6);
    if (IsPrivateIpv6(v6) && !(allow_loopback && is_lo)) {
      if (reason_out) *reason_out = "blocked private IPv6 address: " + host;
      return true;
    }
    return false;
  }
  // DNS resolution check (only when not allowing loopback bypass).
  if (!allow_loopback) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
      bool blocked = false;
      for (addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
        if (cur->ai_family == AF_INET) {
          const auto* sin = reinterpret_cast<const sockaddr_in*>(cur->ai_addr);
          if (IsPrivateIpv4(ntohl(sin->sin_addr.s_addr))) {
            blocked = true;
            break;
          }
        } else if (cur->ai_family == AF_INET6) {
          const auto* sin6 =
              reinterpret_cast<const sockaddr_in6*>(cur->ai_addr);
          if (IsPrivateIpv6(sin6->sin6_addr)) {
            blocked = true;
            break;
          }
        }
      }
      ::freeaddrinfo(res);
      if (blocked) {
        if (reason_out) {
          *reason_out = "host resolves to private/loopback IP: " + host;
        }
        return true;
      }
    }
  }
  return false;
}

void RegisterWebTools(ToolRegistry& registry,
                      SecretCache* secret_cache,
                      std::function<GlobalConfig()> get_config,
                      bool allow_loopback_for_tests) {
  registry.Register(
      ToolSpec{
          .name = "web_fetch",
          .description =
              "Fetch an HTTP(S) URL and return clean text/Org content (HTML tags stripped).",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", {"url"}},
                  {"properties",
                   {
                       {"url", {{"type", "string"}, {"description", "HTTP or HTTPS URL"}}},
                       {"max_bytes",
                        {{"type", "integer"},
                         {"description", "Maximum response bytes (default 32768)"}}},
                   }},
              },
          .requires_approval = false,
      },
      [allow_loopback_for_tests](const nlohmann::json& args,
                                 const ToolContext& ctx) -> ToolOutput {
        const std::string url = args.value("url", std::string{});
        std::string reason;
        if (IsBlockedWebUrl(url, allow_loopback_for_tests, &reason)) {
          return {reason, true, url, "", false};
        }
        const size_t max_b = static_cast<size_t>(
            std::clamp(args.value("max_bytes", 32768), 1024,
                       static_cast<int>(kMaxFetchDownloadBytes)));
        std::string cur_url = url;
        SimpleHttpResp resp;
        for (int hop = 0; hop < 6; ++hop) {
          resp = SimpleCurlRequest(
              cur_url, false, {},
              {"Accept: text/html,text/plain,application/json,*/*"},
              ctx.is_cancelled, max_b, /*follow_redirects=*/false);
          if (!resp.error.empty()) {
            return {"web_fetch failed: " + resp.error, true, url, "", false};
          }
          if (resp.status >= 300 && resp.status < 400 &&
              !resp.redirect_url.empty()) {
            std::string redir_reason;
            if (IsBlockedWebUrl(resp.redirect_url, allow_loopback_for_tests,
                                &redir_reason)) {
              return {"redirect blocked: " + redir_reason, true, url, "",
                      false};
            }
            cur_url = resp.redirect_url;
            continue;
          }
          break;
        }
        if (resp.status < 200 || resp.status >= 300) {
          return {"web_fetch HTTP " + std::to_string(resp.status), true, url, "",
                  false};
        }
        const bool is_html =
            resp.content_type.find("html") != std::string::npos ||
            resp.body.find("<html") != std::string::npos ||
            resp.body.find("<!DOCTYPE") != std::string::npos;
        const std::string text =
            is_html ? HtmlToCleanText(resp.body) : resp.body;
        return {text.empty() ? "(empty page)" : text, false, url, "", false};
      });

  registry.Register(
      ToolSpec{
          .name = "web_search",
          .description =
              "Search the web using the backend configured under * WebSearch "
              "in ~/.config/orgness/config.org (tavily, brave, or searxng).",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", {"query"}},
                  {"properties",
                   {
                       {"query", {{"type", "string"}, {"description", "Search query"}}},
                       {"max_results",
                        {{"type", "integer"},
                         {"description", "Max results to return (1..10, default 5)"}}},
                   }},
              },
          .requires_approval = false,
      },
      [secret_cache, get_config = std::move(get_config),
       allow_loopback_for_tests](const nlohmann::json& args,
                                 const ToolContext& ctx) -> ToolOutput {
        const std::string query = args.value("query", std::string{});
        if (query.empty()) {
          return {"query is required", true, "web_search", "", false};
        }
        const int max_res = std::clamp(args.value("max_results", 5), 1, 10);
        const GlobalConfig gcfg = get_config ? get_config() : GlobalConfig{};
        const std::string prov = ToLowerAscii(
            gcfg.GetWebSearchProp("PROVIDER").value_or(""));
        if (prov.empty()) {
          return {"web_search is not configured (add * WebSearch with :PROVIDER: "
                  "tavily|brave|searxng in config.org)",
                  true, query, "", false};
        }
        std::string api_key;
        if (const auto kcmd = gcfg.GetWebSearchProp("READ_API_KEY_COMMAND");
            kcmd && !kcmd->empty() && !org::EqualsIgnoreCaseAscii(*kcmd, "none")) {
          if (!secret_cache) {
            return {"secret cache unavailable for web_search", true, query, "",
                    false};
          }
          std::string kerr;
          if (!secret_cache->Resolve(*kcmd, ctx.is_cancelled, api_key, kerr)) {
            return {"web_search api key failed: " + kerr, true, query, "", false};
          }
        }

        SimpleHttpResp resp;
        if (prov == "tavily") {
          const std::string url(
              gcfg.GetWebSearchProp("BASE_URL")
                  .value_or("https://api.tavily.com/search"));
          std::string reason;
          if (IsBlockedWebUrl(url, allow_loopback_for_tests, &reason)) {
            return {reason, true, query, "", false};
          }
          nlohmann::json body = {
              {"query", query},
              {"max_results", max_res},
          };
          if (!api_key.empty()) {
            body["api_key"] = api_key;
          }
          resp = SimpleCurlRequest(url, true, body.dump(),
                                   {"Content-Type: application/json"},
                                   ctx.is_cancelled);
        } else if (prov == "brave") {
          const std::string base(
              gcfg.GetWebSearchProp("BASE_URL")
                  .value_or("https://api.search.brave.com/res/v1/web/search"));
          const std::string url =
              base + "?q=" + UrlEncode(query) + "&count=" + std::to_string(max_res);
          std::string reason;
          if (IsBlockedWebUrl(url, allow_loopback_for_tests, &reason)) {
            return {reason, true, query, "", false};
          }
          std::vector<std::string> hdrs = {"Accept: application/json"};
          if (!api_key.empty()) {
            hdrs.push_back("X-Subscription-Token: " + api_key);
          }
          resp = SimpleCurlRequest(url, false, {}, hdrs, ctx.is_cancelled);
        } else if (prov == "searxng") {
          const auto base = gcfg.GetWebSearchProp("BASE_URL");
          if (!base || base->empty()) {
            return {"searxng requires :BASE_URL: in * WebSearch", true, query, "",
                    false};
          }
          std::string b(*base);
          while (!b.empty() && b.back() == '/') b.pop_back();
          const std::string url =
              b + "/search?format=json&q=" + UrlEncode(query);
          resp = SimpleCurlRequest(url, false, {}, {"Accept: application/json"},
                                   ctx.is_cancelled);
        } else {
          return {"unsupported web_search PROVIDER: " + prov, true, query, "",
                  false};
        }

        if (!resp.error.empty()) {
          return {"web_search failed: " + resp.error, true, query, "", false};
        }
        if (resp.status < 200 || resp.status >= 300) {
          return {"web_search HTTP " + std::to_string(resp.status), true, query,
                  "", false};
        }
        const auto j = nlohmann::json::parse(resp.body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
          return {"web_search returned invalid JSON", true, query, "", false};
        }
        const nlohmann::json* arr = nullptr;
        if (j.contains("results") && j["results"].is_array()) {
          arr = &j["results"];
        } else if (j.contains("web") && j["web"].is_object() &&
                   j["web"].contains("results") && j["web"]["results"].is_array()) {
          arr = &j["web"]["results"];
        }
        if (!arr || arr->empty()) {
          return {"no search results for: " + query, false, query, "", false};
        }
        std::ostringstream ss;
        int emitted = 0;
        for (const auto& item : *arr) {
          if (!item.is_object() || emitted >= max_res) break;
          const std::string title = item.value("title", std::string{});
          const std::string link = item.value("url", std::string{});
          std::string snip = item.value("content", std::string{});
          if (snip.empty()) snip = item.value("description", std::string{});
          if (snip.empty()) snip = item.value("snippet", std::string{});
          ss << "- [[" << link << "][" << (title.empty() ? link : title) << "]]";
          if (!snip.empty()) {
            ss << " — " << snip;
          }
          ss << "\n";
          ++emitted;
        }
        return {ss.str(), false, query, "org", false};
      });
}

}  // namespace orgness::llm
