#pragma once
#include "HttpCookieJar.h"
#include "HttpDownloader.h"

// Per-browser volatile negotiation state. Reuses only the catalog's configured
// Basic credentials; unsupported OAuth/SSO flows never contact their endpoints.
// Requests look like KOReader's OPDS plugin (opdsbrowser.lua, opdsclient.lua):
// the same Accept header, an uncompressed body, and session cookies kept across
// pages and redirects for the length of the visit.
class OpdsCatalogClient {
 public:
  // KOReader's opds20_feed Accept value: both OPDS 1 (Atom) and OPDS 2 (JSON)
  // parse here, so the catalog may answer with either.
  static constexpr const char* ACCEPT = "application/opds+json, application/atom+xml;profile=opds-catalog, */*";

  HttpDownloader::DownloadError get(const std::string& url, const HttpDownloader::DataCallback& body,
                                    const std::string& username, const std::string& password,
                                    HttpDownloader::DownloadOptions options,
                                    HttpRequestDiagnostics* diagnostics = nullptr);
  void reset() {
    basic = false;
    cookieJar.clear();
  }
  // For book downloads from the same catalog visit.
  HttpCookieJar* cookies() { return &cookieJar; }

 private:
  bool basic = false;
  HttpCookieJar cookieJar;
};
