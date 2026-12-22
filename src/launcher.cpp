#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <fcntl.h>
#include <io.h>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include "config.h"
#include "launch_options.h"

namespace fs = std::filesystem;

static bool isModuleLoaded(DWORD pid, const wchar_t* modName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{ sizeof(me) };
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, modName) == 0) {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static bool injectDll(HANDLE hProc, DWORD pid, const std::wstring& dllPath) {
    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) return false;
    if (!WriteProcessMemory(hProc, remote, dllPath.c_str(), bytes, nullptr)) {
        VirtualFreeEx(hProc, remote, 0, MEM_RELEASE);
        return false;
    }
    HMODULE hk32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoad = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(hk32, "LoadLibraryW"));
    HANDLE hTh = CreateRemoteThread(hProc, nullptr, 0, pLoad, remote, 0, nullptr);
    if (!hTh) {
        VirtualFreeEx(hProc, remote, 0, MEM_RELEASE);
        return false;
    }
    DWORD waitRes = WaitForSingleObject(hTh, 8000);
    DWORD modBaseLow = 0;
    GetExitCodeThread(hTh, &modBaseLow);
    CloseHandle(hTh);
    VirtualFreeEx(hProc, remote, 0, MEM_RELEASE);
    if (waitRes != WAIT_OBJECT_0) return false;
    // verify via 64-bit-safe module snapshot (avoids 32-bit hmodule truncation edge case when low 32 bits == 0)
    std::wstring dllName = fs::path(dllPath).filename().wstring();
    return isModuleLoaded(pid, dllName.c_str()) || (modBaseLow != 0);
}

static DWORD findProcessByName(const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) };
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

// command line of another process, "" when windows does not tell
static std::wstring commandLineOf(HANDLE process) {
    constexpr auto kProcessCommandLineInformation = static_cast<PROCESSINFOCLASS>(60);
    using PFN_Query = NTSTATUS(NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<PFN_Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (!query) return {};
    alignas(UNICODE_STRING) static BYTE buffer[sizeof(UNICODE_STRING) + 0x10000];
    if (query(process, kProcessCommandLineInformation, buffer, sizeof(buffer), nullptr) < 0) return {};
    const auto* text = reinterpret_cast<const UNICODE_STRING*>(buffer);
    return { text->Buffer, text->Length / sizeof(wchar_t) };
}

// with vac on, this mod can cost players their account: they have to read this and type the words it asks for
static bool confirmVac() {
    const HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO before{};
    const bool colors = GetConsoleScreenBufferInfo(console, &before);
    wprintf(L"\n");
    for (const wchar_t* line : { L"  ######################################################################  ",
                                 L"  #                                                                    #  ",
                                 L"  #   WARNING: VAC IS ON IN THIS MODE.                                 #  ",
                                 L"  #   YOUR STEAM ACCOUNT CAN BE BANNED PERMANENTLY.                    #  ",
                                 L"  #                                                                    #  ",
                                 L"  ######################################################################  " }) {
        if (colors) SetConsoleTextAttribute(console, BACKGROUND_RED | FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY);
        wprintf(L"%s", line);
        fflush(stdout);
        if (colors) SetConsoleTextAttribute(console, before.wAttributes);
        wprintf(L"\n");
    }
    wprintf(L"\n"
            L"  You asked for --no-insecure. Deadlock then runs with VAC, Valve's anti-cheat,\n"
            L"  switched on, while the code of this mod is loaded into it.\n\n"
            L"  - One online match is enough for VAC to ban your account.\n"
            L"  - VAC bans are permanent, and Steam Support does not remove them.\n"
            L"  - Other accounts with the same phone number can be banned as well.\n"
            L"  - The mod does not hide from VAC. Nobody can promise you that it is safe.\n\n"
            L"  The safe way: start Launch_Deadlock_Reflex2.cmd without --no-insecure.\n\n"
            L"  To go on at your own risk, type  I RISK A BAN  and press Enter.\n"
            L"  Anything else cancels.\n"
            L"  > ");
    fflush(stdout);
    wchar_t typed[64]{};
    std::wstring words = fgetws(typed, 64, stdin) ? typed : L"";
    words.erase(0, words.find_first_not_of(L" \t"));
    words.erase(words.find_last_not_of(L" \t\r\n") + 1);
    if (_wcsicmp(words.c_str(), L"I RISK A BAN") == 0) return true;
    wprintf(L"\nCancelled. The mod was not loaded into Deadlock.\n");
    return false;
}

int wmain(int argc, wchar_t** argv) {
    // paths may contain letters that the console's code page does not have
    _setmode(_fileno(stdout), _O_U8TEXT);
    _setmode(_fileno(stderr), _O_U8TEXT);

    std::wstring exeDir = getModuleDirectory(nullptr);
    fs::path binDir(exeDir);
    fs::path dllPath = binDir / L"DeadlockReflex2.dll";
    fs::path runtimePath = binDir / L"nvngx_latewarp.dll";
    if (!fs::is_regular_file(runtimePath)) {
        runtimePath = binDir.parent_path() / L"runtime" / L"nvngx_latewarp.dll";
    }
    const std::wstring steam = steamFolder();
    const std::wstring gameFolder = findDeadlockGameFolder(steam);
    const std::wstring deadlockExe = gameFolder.empty() ? L"" : (fs::path(gameFolder) / L"bin" / L"win64" / L"deadlock.exe").wstring();

    bool modeAttach = false;
    bool modeStatus = false;
    bool allowSecure = false;
    int  waitExitSec = 0;
    std::wstring extraArgs;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--") {
            for (int j = i + 1; j < argc; ++j) {
                extraArgs += L" ";
                extraArgs += argv[j];
            }
            break;
        } else if (a == L"--attach") modeAttach = true;
        else if (a == L"--status") modeStatus = true;
        else if (a == L"--no-insecure") allowSecure = true;
        else if (a == L"--wait" && i + 1 < argc) waitExitSec = _wtoi(argv[++i]);
        else if (a == L"--help" || a == L"-h") {
            wprintf(L"Deadlock Reflex 2 Launcher - unofficial mod, not affiliated with Valve or NVIDIA\n"
                    L"Made for the Hideout, the Hero Sandbox and local bots. VAC can ban your account for using it in online matches.\n\n"
                    L"Usage:\n"
                    L"  Reflex2Launcher.exe                Launch Deadlock with your Steam launch options, -insecure and Reflex 2\n"
                    L"  Reflex2Launcher.exe --attach       Attach Reflex 2 to a Deadlock that was started with -insecure\n"
                    L"  Reflex2Launcher.exe --status       Show installation & detected Deadlock settings\n"
                    L"  Reflex2Launcher.exe --no-insecure  Leave VAC ON, as online matches need it. VAC CAN BAN YOUR ACCOUNT! Asks first\n"
                    L"  Reflex2Launcher.exe -- <args...>   Pass extra launch flags to deadlock.exe\n"
                    L"\nIn-Game Controls:\n"
                    L"  [F8] or [Insert]  Open/Close the Reflex 2 Settings Menu\n"
                    L"  [F9]              Turn NVIDIA Reflex 2 Frame Warp on and off\n");
            return 0;
        }
    }

    ModConfig cfg;
    autoDetectDeadlockSettings(cfg, steam, gameFolder);
    loadConfigFile((binDir / L"deadlock_reflex2.ini").wstring(), cfg);

    const std::string steamConfig = readSteamUserFile(L"config\\localconfig.vdf");
    std::optional<std::wstring> steamOptions;
    if (!steamConfig.empty()) steamOptions = fromUtf8(parseSteamLaunchOptions(steamConfig));
    const LaunchArguments launch = buildLaunchArguments(steamOptions, extraArgs, allowSecure);

    if (modeStatus) {
        wprintf(L"Deadlock Exe      : %s\n", deadlockExe.empty() ? L"NOT FOUND" : deadlockExe.c_str());
        wprintf(L"Launch Arguments  : %s [%s]\n", launch.text.c_str(),
                launch.usedDefault ? L"default, Steam's settings could not be read" : L"Steam launch options");
        wprintf(L"Mod DLL           : %s (%s)\n", dllPath.c_str(), fs::is_regular_file(dllPath) ? L"OK" : L"MISSING");
        wprintf(L"NVIDIA Latewarp   : %s (%s)\n", runtimePath.c_str(), fs::is_regular_file(runtimePath) ? L"OK" : L"MISSING");
        wprintf(L"Detected Sens     : %.3f (yScale=%.3f, zoomRatio=%.2f, dlScale=%.2fx, invertY=%s) [%s]\n",
                cfg.detectedSensitivity, cfg.detectedYSensScale, cfg.detectedZoomSensRatio,
                cfg.deadlockSensScale, cfg.detectedInvertPitch ? L"YES" : L"NO",
                cfg.foundSensitivityFile ? fromUtf8(cfg.sensitivitySource).c_str() : L"default");
        if (cfg.foundGameInfoAspect) wprintf(L"Detected Aspect   : %.3f [%s]\n", cfg.detectedAspectRatio, fromUtf8(cfg.gameInfoSource).c_str());
        else wprintf(L"Detected Aspect   : the window's\n");
        wprintf(L"Mod Enabled       : %s (Strength=%.0f%%, AutoZoom=%s)\n",
                cfg.enabled ? L"YES" : L"NO", cfg.warpStrength * 100.0f, cfg.autoZoomScale ? L"ON" : L"OFF");
        return (fs::is_regular_file(dllPath) && fs::is_regular_file(runtimePath) && !deadlockExe.empty()) ? 0 : 1;
    }

    if (!fs::is_regular_file(dllPath)) {
        fwprintf(stderr, L"ERROR: Missing %s\n", dllPath.c_str());
        return 2;
    }
    if (!fs::is_regular_file(runtimePath)) {
        fwprintf(stderr, L"ERROR: Missing NVIDIA's nvngx_latewarp.dll. Put it into %s\nIt comes with THE FINALS, a free game on Steam. The read-me says more.\n", (binDir.parent_path() / L"runtime").c_str());
        return 3;
    }

    if (modeAttach) {
        DWORD pid = findProcessByName(L"deadlock.exe");
        if (!pid) {
            wprintf(L"No running deadlock.exe found.\n");
            return 4;
        }
        const HANDLE running = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        const bool insecure = running && hasOption(commandLineOf(running), L"-insecure");
        if (running) CloseHandle(running);
        if (!insecure && !allowSecure) {
            wprintf(L"Deadlock is running without -insecure, so VAC is active. Nothing was attached.\n"
                    L"Close the game and start it with Launch_Deadlock_Reflex2.cmd.\n");
            return 10;
        }
        if (isModuleLoaded(pid, L"DeadlockReflex2.dll")) {
            wprintf(L"DeadlockReflex2.dll is ALREADY loaded in deadlock.exe (PID %lu) - press F8 in-game!\n", pid);
            return 0;
        }
        if (!insecure && !confirmVac()) return 11;
        HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                   PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
        if (!hProc) {
            wprintf(L"OpenProcess(%lu) failed: %lu\n", pid, GetLastError());
            return 5;
        }
        bool ok = injectDll(hProc, pid, dllPath.wstring());
        CloseHandle(hProc);
        wprintf(L"Attach to deadlock.exe (PID %lu): %s\n", pid, ok ? L"SUCCESS - press F8 in-game!" : L"FAILED");
        if (ok) {
            wprintf(L"Note: If Deadlock initialized NGX before attach, launch via Launch_Deadlock_Reflex2.cmd for full Reflex 2.\n");
        }
        return ok ? 0 : 6;
    }

    if (deadlockExe.empty()) {
        fwprintf(stderr, L"ERROR: Deadlock was not found in any Steam library of %s\n", steam.c_str());
        return 7;
    }

    if (!launch.insecure && !confirmVac()) return 11;

    // keep steam launch options, read-only
    std::wstring cmd = L"\"" + deadlockExe + L"\" " + launch.text;
    wprintf(L"Launch arguments: %s%s\n", launch.text.c_str(), launch.usedDefault ? L" (default, Steam's settings could not be read)" : L"");
    if (launch.replacedVulkan) {
        wprintf(L"[NOTE] Your Steam launch options contain -vulkan. This launch uses -dx11, which the mod needs.\n");
    }
    if (launch.insecure) {
        wprintf(L"[SAFE MODE] Launching Deadlock with -insecure (offline/sandbox/hideout).\n");
    } else {
        wprintf(L"[VAC IS ON] Launching Deadlock at your own risk.\n");
    }

    std::wstring cwd = fs::path(deadlockExe).parent_path().wstring();
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(deadlockExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED, nullptr, cwd.c_str(), &si, &pi)) {
        wprintf(L"CreateProcessW failed: %lu\n", GetLastError());
        return 8;
    }

    // create ready event before injecting
    wchar_t evName[128];
    swprintf(evName, 128, L"Local\\DeadlockReflex2_Ready_%lu", pi.dwProcessId);
    HANDLE hReadyEv = CreateEventW(nullptr, TRUE, FALSE, evName);

    bool ok = injectDll(pi.hProcess, pi.dwProcessId, dllPath.wstring());
    if (ok && hReadyEv) {
        DWORD wres = WaitForSingleObject(hReadyEv, 5000);
        if (wres != WAIT_OBJECT_0) {
            wprintf(L"[WARN] Hook readiness event timed out; resuming Deadlock anyway.\n");
        }
    }
    if (hReadyEv) CloseHandle(hReadyEv);

    if (!ok) {
        wprintf(L"ERROR: Failed to load DeadlockReflex2.dll into deadlock.exe. Is Microsoft's Visual C++ Redistributable (X64) installed?\n");
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 9;
    }

    ResumeThread(pi.hThread);
    wprintf(L"Launched Deadlock (PID %lu) with NVIDIA Reflex 2 Frame Warp.\n", pi.dwProcessId);
    wprintf(L"Press [F8] or [Insert] in-game for the Settings Menu, [F9] to toggle live.\n");

    if (waitExitSec > 0) {
        Sleep(waitExitSec * 1000);
        TerminateProcess(pi.hProcess, 0);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
