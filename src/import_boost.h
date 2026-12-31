// Lets the main thread drain Live's audio queue instead of idling for one
// hardware buffer, using Live's own locked drain routine.
#pragma once
#include "live_layout.h"

// "live" must outlive the process. "measure" writes loading_diagnostics.txt into
// the directory. Returns false, having changed nothing, if a part is missing.
bool startImportBoost(const LiveLayout& live, const char* directory, bool boost, bool measure);
