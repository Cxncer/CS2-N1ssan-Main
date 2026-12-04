// n1ssan-radar / src/rada_logging.h
//
// Two narrow jobs:
//
// 1. Provide the `Log` symbol that the reused n1ssan sources (memory/scanner.cpp,
//    config/auto_offsets.cpp) call, so Rada can link n1ssan's scanner and offset
//    resolver without dragging in n1ssan-dll's diagnostics module. That module is
//    a process-wide singleton by design: it owns the session log, the "session
//    still open" marker that decides the automatic safe mode, and the crash trap
//    with its minidump writer. A second copy loaded into the same game process
//    would double-install the trap and could blame a fault on the wrong component,
//    which is worse than the few lines it saves. What Rada reuses instead is the
//    record FORMAT.
//
// 2. Publish Rada's own protocol-2 status line as radar-<pid>.status in the DLL's
//    status directory, which the Bridge reads with the existing parseStatusRecord
//    (bridge/diagnostics.ts): same `N1SSAN_STATUS|2|...` prefix, separation by
//    filename and directory only. A live radar pid therefore cannot be mistaken
//    for a live injected DLL, because that scan looks at cs2-<pid>.status.

#pragma once

#include <cstdint>

namespace RadaLog
{
    // Called first. logPath: Rada's own session log. statusDirectory: the DLL's
    // status directory (empty string means no writable directory was found).
    void Initialize(const char* logPath, const char* statusDirectory);

    // Status transitions, published at most once a second and only when something
    // changed: STARTING / RUNNING / STOPPED / FAILED plus a reason the Bridge can
    // show in Rada's Diagnostics panel.
    void NoteState(const char* state, const char* reason = nullptr, const char* code = nullptr);

    // Counts for the status line: how many entity fields resolved and which did
    // not. A field that could not be named is reported by name, because a silently
    // missing column is what makes an observation interface look empty forever.
    void NoteFieldHealth(int checked, int resolved, const char* unresolvedNames);

    void Flush();

    // UTC breakdown in the same ISO form the Bridge's Date.parse accepts. Shared so
    // the status line and the snapshot document can never disagree about time.
    void UtcStamp(char* out, size_t size);
}

// The reused n1ssan sources call this; the declaration comes from their own header
// so the signature cannot drift. Implemented in rada_logging.cpp.
#include "diagnostics/log.h"
