#include <AppVersion.h>

// Only this translation unit receives the changing version and Git defines.
#ifndef CROSSINK_VERSION
#define CROSSINK_VERSION "dev"
#endif

#ifndef CROSSINK_GIT_SHA
#define CROSSINK_GIT_SHA "unknown"
#endif

#ifndef CROSSINK_GIT_DIRTY
#define CROSSINK_GIT_DIRTY "unknown"
#endif

#ifndef CROSSINK_SUPPORT_VERSION
#define CROSSINK_SUPPORT_VERSION "unknown"
#endif
#ifndef CROSSINK_SDK_SHA
#define CROSSINK_SDK_SHA "unknown"
#endif

namespace AppVersion {
const char* version() { return CROSSINK_VERSION; }
const char* versionLabel() { return "CrossInk " CROSSINK_VERSION; }
// Product/version first, then platform and a project URL, like KOReader's
// "KOReader/<version> (<device>; ...; https://github.com/koreader/koreader)".
// Servers that log or name clients (Storyteller, OPDS catalogs) read "CrossInk".
const char* userAgent() {
  return "CrossInk/" CROSSINK_VERSION " (ESP32; https://github.com/andre5542/crossInk-storyteller)";
}
const char* supportVersion() { return CROSSINK_SUPPORT_VERSION; }
const char* sdkSha() { return CROSSINK_SDK_SHA; }
const char* gitSha() { return CROSSINK_GIT_SHA; }
const char* gitDirtyFlag() { return CROSSINK_GIT_DIRTY; }
}  // namespace AppVersion
