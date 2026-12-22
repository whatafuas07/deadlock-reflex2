#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>

bool startDeadlockReflex2(HMODULE selfModule);
void stopDeadlockReflex2();
void modLog(const char* fmt, ...);
