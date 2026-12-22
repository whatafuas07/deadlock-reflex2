#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "d3d11_hooks.h"

BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hMod);
        startDeadlockReflex2(hMod);
    } else if (reason == DLL_PROCESS_DETACH) {
        // only run full teardown on dynamic freelibrary (lpreserved == nullptr).
        // during process termination (lpreserved != nullptr), avoid waiting on threads under loader lock.
        if (lpReserved == nullptr) {
            stopDeadlockReflex2();
        }
    }
    return TRUE;
}
