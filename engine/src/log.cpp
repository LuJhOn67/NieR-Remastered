#include "log.h"

#include <windows.h>
#include <share.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace nier {

  static std::mutex g_lock;
  static FILE*      g_file = nullptr;
  static std::wstring g_dir;

  const std::wstring& engineDir() { return g_dir; }

  void logInit(const std::wstring& gameDir) {
    std::wstring dir = gameDir + L"nier_engine";
    ::CreateDirectoryW(dir.c_str(), nullptr);
    g_dir = dir + L"\\";

    std::lock_guard lock(g_lock);
    // _wfsopen: other programs may read the log while the game runs (fopen_s opens files unshared)
    g_file = _wfsopen((dir + L"\\engine.log").c_str(), L"w", _SH_DENYWR);

    // Another game process (e.g. one stuck at exit) still holds it: log next to it under our process id
    if (!g_file)
      g_file = _wfsopen((dir + L"\\engine." + std::to_wstring(::GetCurrentProcessId()) + L".log").c_str(), L"w", _SH_DENYWR);
  }

  void log(const char* fmt, ...) {
    char line[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);

    SYSTEMTIME t;
    ::GetLocalTime(&t);

    std::lock_guard lock(g_lock);

    if (!g_file)
      return;

    fprintf(g_file, "%02u:%02u:%02u.%03u  %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line);
    fflush(g_file);
  }

}
