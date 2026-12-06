#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <share.h>
#include <string>
#include <vector>

namespace logx {
namespace {
FILE* g_file = nullptr;
std::vector<std::string> g_pending;  // lines written before Commit()
std::mutex g_mutex;
}  // namespace

void Commit(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) return;
    g_file = _wfsopen(path.c_str(), L"w", _SH_DENYNO);  // shareable: never blocks another copy
    if (!g_file) return;
    for (const std::string& line : g_pending) std::fputs(line.c_str(), g_file);
    g_pending.clear();
    std::fflush(g_file);
}

void Write(const char* fmt, ...) {
    char body[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(body, sizeof body, fmt, args);
    va_end(args);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1100];
    std::snprintf(line, sizeof line, "[%02d:%02d:%02d.%03d] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, body);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file) {
        std::fputs(line, g_file);
        std::fflush(g_file);
    } else if (g_pending.size() < 500) {
        g_pending.emplace_back(line);
    }
}
}  // namespace logx
