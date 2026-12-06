#include "storyteller/StorytellerLibrary.h"

#include <I18n.h>
#include <Logging.h>

#include "KOReaderCredentialStore.h"

namespace StorytellerLibrary {
bool makeServer(OpdsServer& server) {
  // Storyteller serves its OPDS catalog beside the sync API with the same
  // account (a linked token or Basic auth), so the sync settings are the
  // only configuration.
  if (!KOREADER_STORE.isStoryteller() || !KOREADER_STORE.hasCredentials()) {
    LOG_ERR("ACT", "Storyteller library needs a Storyteller sync account");
    return false;
  }
  server.name = tr(STR_STORYTELLER);
  server.url = KOREADER_STORE.getBaseUrl() + "/opds/v1";
  if (KOREADER_STORE.hasStorytellerToken()) {
    server.bearerToken = KOREADER_STORE.getStorytellerToken();
  } else {
    server.username = KOREADER_STORE.getUsername();
    server.password = KOREADER_STORE.getPassword();
  }
  return true;
}
}  // namespace StorytellerLibrary
