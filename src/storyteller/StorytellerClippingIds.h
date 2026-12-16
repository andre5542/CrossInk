#pragma once

#include <string>
#include <string_view>

// How X3 clipping ids map to Storyteller annotation ids, and which chapter a
// Storyteller reference names. No device code, so the native tests use it.
namespace StorytellerClippings {
// A clipping's sync id (32 hex digits, or 16 for clippings saved before ids
// were random) as a UUID. False for any other id.
bool uuidFromSyncId(std::string_view id, char (&uuid)[37]);

// The reverse: the sync id a server UUID stands for (lower case; a UUID made
// from a 16-digit id gives those 16 digits back). False when it is not a UUID.
bool syncIdFromUuid(std::string_view uuid, std::string& id);

// The chapter (0-based spine index) a "#crengine(/body[1]/DocFragment[N]/...)"
// reference points into, or -1.
int spineIndexFromReference(std::string_view reference);
}  // namespace StorytellerClippings
