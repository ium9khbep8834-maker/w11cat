// Small pure policy helpers shared by the watcher and unit tests.
#pragma once
#include <windows.h>

namespace w11policy {

// Remote parameter memory may only be released after we have proof the remote
// thread has finished (WAIT_OBJECT_0). On WAIT_TIMEOUT the thread may still be
// reading the path string, so freeing it would be a use-after-free.
inline bool ShouldFreeRemoteMemoryAfterWait(DWORD waitResult) {
    return waitResult == WAIT_OBJECT_0;
}

inline bool IsWaitTimeout(DWORD waitResult) {
    return waitResult == WAIT_TIMEOUT;
}

inline bool IsWaitFailed(DWORD waitResult) {
    return waitResult == WAIT_FAILED;
}

} // namespace w11policy
