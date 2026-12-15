#pragma once
// Test double for lib/Storyteller/StorytellerSync.h: the functions
// StorytellerClippings uses, served by an in-memory Storyteller server in
// StorytellerClippingSyncTest.cpp.
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>

struct KOReaderSyncClient {
  enum Error {
    OK = 0,
    NO_CREDENTIALS,
    NETWORK_ERROR,
    AUTH_FAILED,
    SERVER_ERROR,
    JSON_ERROR,
    NOT_FOUND,
    INVALID_AUTH_RESPONSE,
    LOW_MEMORY,
    USER_EXISTS,
    FEED_UNSUPPORTED,
    BATCH_UNSUPPORTED,
    RESPONSE_TOO_LARGE,
    STORAGE_ERROR,
    BOOK_NOT_FOUND
  };
};

namespace StorytellerSync {
using Error = KOReaderSyncClient::Error;
constexpr size_t DOWNLOAD_FORMAT_LEN = 12;
void deviceUrl(char* out, size_t capacity);
void formatTimestamp(time_t seconds, char* out, size_t capacity);
Error findBook(const std::string& documentHash, const std::string& fileName, const std::string& title, char* uuid,
               char* format);
int request(const char* method, const std::string& pathAndQuery, const std::string& body, const char* responsePath,
            size_t maxBytes, Error& error);
int64_t parseIsoTimestamp(const char* value);
}  // namespace StorytellerSync
