#pragma once

#include "OpdsServerStore.h"

// The Storyteller library is the OPDS catalog served beside the sync API, so it
// needs no OPDS server entry of its own: it is built from the sync account.
namespace StorytellerLibrary {
// Fills `server` from the Storyteller sync account. Returns false (and logs)
// when sync is not set to a Storyteller account with credentials.
bool makeServer(OpdsServer& server);
}  // namespace StorytellerLibrary
