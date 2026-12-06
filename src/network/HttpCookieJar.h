#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "HttpRedirectPolicy.h"

// Session cookies for one catalog visit, as KOReader's OPDS plugin keeps them
// (plugins/opds.koplugin/cookiejar.lua): stored from every response, including
// redirect hops, and sent back to matching hosts and paths. Some catalogs and
// the CDNs in front of them set a cookie on the first response and expect it on
// the next request, or log in on one host and redirect to another.
//
// Owned by the catalog browser for the length of the visit and never written to
// the card. Bounded: at most MAX_COOKIES cookies and MAX_BYTES of names and
// values, so a misbehaving server cannot grow it. Expiry dates are not parsed;
// a cookie lives until the visit ends, unless the server deletes it with
// Max-Age=0 or a value of "deleted".
class HttpCookieJar {
 public:
  static constexpr size_t MAX_COOKIES = 16;
  static constexpr size_t MAX_BYTES = 4096;

  // One Set-Cookie header value received from `origin`.
  void store(const HttpRedirectPolicy::Url& origin, std::string_view setCookie) {
    const size_t semi = setCookie.find(';');
    std::string_view pair = trim(setCookie.substr(0, semi));
    const size_t eq = pair.find('=');
    if (eq == std::string_view::npos || eq == 0) return;
    Cookie cookie;
    cookie.name.assign(trim(pair.substr(0, eq)));
    cookie.value.assign(trim(pair.substr(eq + 1)));
    cookie.domain = lower(origin.host);
    cookie.path = defaultPath(origin.path);
    bool remove = cookie.value.empty() || cookie.value == "deleted";

    std::string_view attributes = semi == std::string_view::npos ? std::string_view{} : setCookie.substr(semi + 1);
    while (!attributes.empty()) {
      const size_t next = attributes.find(';');
      const std::string_view attribute = trim(attributes.substr(0, next));
      attributes = next == std::string_view::npos ? std::string_view{} : attributes.substr(next + 1);
      const size_t aeq = attribute.find('=');
      const std::string_view key = trim(attribute.substr(0, aeq));
      const std::string_view value =
          aeq == std::string_view::npos ? std::string_view{} : trim(attribute.substr(aeq + 1));
      if (HttpRedirectPolicy::equalsIgnoreCase(key, "domain") && !value.empty()) {
        std::string domain = lower(value.front() == '.' ? value.substr(1) : value);
        // A server may only widen a cookie to a domain it belongs to, and
        // never to a bare top-level domain.
        if (domain.find('.') == std::string::npos || !domainMatches(cookie.domain, domain)) return;
        cookie.domain = std::move(domain);
        cookie.hostOnly = false;
      } else if (HttpRedirectPolicy::equalsIgnoreCase(key, "path") && !value.empty() && value.front() == '/') {
        cookie.path.assign(value);
      } else if (HttpRedirectPolicy::equalsIgnoreCase(key, "secure")) {
        cookie.secure = true;
      } else if (HttpRedirectPolicy::equalsIgnoreCase(key, "max-age") && !value.empty() &&
                 (value.front() == '-' || value == "0")) {
        remove = true;
      }
    }

    const auto same = std::find_if(cookies_.begin(), cookies_.end(), [&cookie](const Cookie& c) {
      return c.name == cookie.name && c.domain == cookie.domain && c.path == cookie.path;
    });
    if (same != cookies_.end()) {
      bytes_ -= same->name.size() + same->value.size();
      cookies_.erase(same);
    }
    if (remove) return;
    const size_t cookieBytes = cookie.name.size() + cookie.value.size();
    if (cookieBytes > MAX_BYTES) return;
    // Oldest first out, so the newest login or CDN cookie always fits.
    while (!cookies_.empty() && (cookies_.size() >= MAX_COOKIES || bytes_ + cookieBytes > MAX_BYTES)) {
      bytes_ -= cookies_.front().name.size() + cookies_.front().value.size();
      cookies_.erase(cookies_.begin());
    }
    bytes_ += cookieBytes;
    cookies_.push_back(std::move(cookie));
  }

  // Cookie header value for a request to `url`; false when none apply.
  bool headerFor(const HttpRedirectPolicy::Url& url, std::string& out) const {
    out.clear();
    const std::string host = lower(url.host);
    for (const auto& cookie : cookies_) {
      if (cookie.secure && !url.https) continue;
      if (cookie.hostOnly ? host != cookie.domain : !domainMatches(host, cookie.domain)) continue;
      if (!pathMatches(url.path, cookie.path)) continue;
      if (!out.empty()) out += "; ";
      out += cookie.name;
      out += '=';
      out += cookie.value;
    }
    return !out.empty();
  }

  void clear() {
    std::vector<Cookie>().swap(cookies_);
    bytes_ = 0;
  }
  size_t size() const { return cookies_.size(); }

 private:
  struct Cookie {
    std::string name;
    std::string value;
    std::string domain;
    std::string path;
    bool hostOnly = true;
    bool secure = false;
  };

  static std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
  }
  static std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; });
    return out;
  }
  static std::string_view pathOnly(std::string_view path) {
    const size_t end = path.find_first_of("?#");
    return end == std::string_view::npos ? path : path.substr(0, end);
  }
  // RFC 6265 5.1.4: the request path up to, not including, its last slash.
  static std::string defaultPath(std::string_view requestPath) {
    const std::string_view path = pathOnly(requestPath);
    const size_t slash = path.rfind('/');
    if (path.empty() || path.front() != '/' || slash == 0 || slash == std::string_view::npos) return "/";
    return std::string(path.substr(0, slash));
  }
  static bool domainMatches(const std::string& host, const std::string& domain) {
    if (host == domain) return true;
    return host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
           host[host.size() - domain.size() - 1] == '.';
  }
  static bool pathMatches(std::string_view requestPath, const std::string& cookiePath) {
    const std::string_view path = pathOnly(requestPath);
    if (path == cookiePath) return true;
    if (path.size() < cookiePath.size() || path.compare(0, cookiePath.size(), cookiePath) != 0) return false;
    return cookiePath.back() == '/' || path[cookiePath.size()] == '/';
  }

  std::vector<Cookie> cookies_;
  size_t bytes_ = 0;
};
