#pragma once

#include <string>
#include <vector>

#include "OpdsServerStore.h"
#include "network/HttpDownloader.h"

// "Authorization: Bearer" for a server linked by token (Storyteller), for
// HttpDownloader::DownloadOptions::headers. HttpDownloader sends these only to
// the authorization origin, like Basic credentials. Built once per screen or
// queue run, so requests reuse one small allocation.
class OpdsAuthHeaders {
 public:
  void set(const OpdsServer& server) {
    headers_.clear();
    if (!server.bearerToken.empty()) headers_.emplace_back("Authorization", "Bearer " + server.bearerToken);
  }
  // Null when the server uses Basic auth (or none).
  const std::vector<HttpDownloader::Header>* get() const { return headers_.empty() ? nullptr : &headers_; }

 private:
  std::vector<HttpDownloader::Header> headers_;
};
