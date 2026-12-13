// The KOSync tests never select a Storyteller server, but KOReaderSyncClient
// links against these entry points. Real coverage lives in the simulator.
#include "StorytellerSync.h"

namespace StorytellerSync {
Error authenticate() { return KOReaderSyncClient::SERVER_ERROR; }

Error getProgress(const std::string&, const KOReaderMetadata*, KOReaderProgress&) {
  return KOReaderSyncClient::SERVER_ERROR;
}

Error updateProgress(const KOReaderProgress&) { return KOReaderSyncClient::SERVER_ERROR; }
}  // namespace StorytellerSync
