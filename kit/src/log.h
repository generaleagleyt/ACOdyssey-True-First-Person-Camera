#pragma once
#include <string>

namespace logx {
// Lines are kept in memory until Commit() opens the file. This way the short-lived
// launcher copy of ACOdyssey.exe (which never gets a game window) never touches the log.
void Commit(const std::wstring& path);
void Write(const char* fmt, ...);
}  // namespace logx

#define LOG(...) ::logx::Write(__VA_ARGS__)
