#pragma once

// Minimal, non-real-time diagnostics for the sAPO DLL.
//
// audiodg.exe loads the APO as LOCAL SERVICE, so the log must live somewhere
// that account can write. C:\ProgramData\VoiceDeck is created by the APO on
// first use (LOCAL SERVICE may create directories there) and is readable by
// the interactive user, so voicedeck --apo status and the UI can show it.
//
// Never call this from APOProcess: it opens a file handle.

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cwchar>

namespace vd::apo::diag {

inline constexpr wchar_t kLogDir[] = L"C:\\ProgramData\\VoiceDeck";
inline constexpr wchar_t kLogPath[] = L"C:\\ProgramData\\VoiceDeck\\apo.log";
// Fallback the installer cannot break: LOCAL SERVICE always owns its profile.
inline constexpr wchar_t kFallbackDir[] =
    L"C:\\Windows\\ServiceProfiles\\LocalService\\AppData\\Local\\Temp";
inline constexpr wchar_t kFallbackPath[] =
    L"C:\\Windows\\ServiceProfiles\\LocalService\\AppData\\Local\\Temp\\VoiceDeck-apo.log";
inline constexpr DWORD kMaxLogBytes = 512 * 1024;

inline HANDLE openLog(const wchar_t* path) {
    return CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

inline void logLine(const wchar_t* format, ...) {
    CreateDirectoryW(kLogDir, nullptr);

    HANDLE file = openLog(kLogPath);
    const wchar_t* path = kLogPath;
    if (file == INVALID_HANDLE_VALUE) {
        file = openLog(kFallbackPath);
        path = kFallbackPath;
    }
    if (file == INVALID_HANDLE_VALUE) return;

    // Truncate instead of growing without bound across audio-engine restarts.
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > kMaxLogBytes) {
        CloseHandle(file);
        file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
    }

    SYSTEMTIME now{};
    GetLocalTime(&now);

    wchar_t message[1024]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(message, _TRUNCATE, format, args);
    va_end(args);

    wchar_t line[1280]{};
    _snwprintf_s(line, _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u.%03u [pid %lu] %s\r\n",
                 now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
                 now.wMilliseconds, GetCurrentProcessId(), message);

    DWORD written = 0;
    WriteFile(file, line, DWORD(wcslen(line) * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
}

} // namespace vd::apo::diag
