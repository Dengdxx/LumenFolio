#include "host_fs.h"

#include <string>
#include <windows.h>
#include <direct.h>
#include <sys/stat.h>

namespace {

std::wstring widen(const char *text)
{
    if (text == nullptr) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result.data(), length);
    result.resize(static_cast<size_t>(length - 1));
    return result;
}

}  // namespace

extern "C" FILE *host_utf8_fopen(const char *path, const char *mode)
{
    const std::wstring wide_path = widen(path);
    const std::wstring wide_mode = widen(mode);
    if (wide_path.empty() || wide_mode.empty()) return nullptr;
    return _wfopen(wide_path.c_str(), wide_mode.c_str());
}

extern "C" int host_utf8_stat(const char *path, struct stat *info)
{
    if (info == nullptr) return -1;
    const std::wstring wide_path = widen(path);
    if (wide_path.empty()) return -1;
    struct _stat64 wide_info = {};
    const int result = _wstat64(wide_path.c_str(), &wide_info);
    if (result != 0) return result;
    info->st_mode = wide_info.st_mode;
    info->st_size = static_cast<off_t>(wide_info.st_size);
    info->st_mtime = static_cast<time_t>(wide_info.st_mtime);
    return 0;
}

extern "C" int host_utf8_rename(const char *old_path, const char *new_path)
{
    const std::wstring old_wide = widen(old_path);
    const std::wstring new_wide = widen(new_path);
    if (old_wide.empty() || new_wide.empty()) return -1;
    return _wrename(old_wide.c_str(), new_wide.c_str());
}

extern "C" int host_utf8_unlink(const char *path)
{
    const std::wstring wide_path = widen(path);
    return wide_path.empty() ? -1 : _wunlink(wide_path.c_str());
}

extern "C" int host_utf8_rmdir(const char *path)
{
    const std::wstring wide_path = widen(path);
    return wide_path.empty() ? -1 : _wrmdir(wide_path.c_str());
}

extern "C" int host_utf8_mkdir(const char *path)
{
    const std::wstring wide_path = widen(path);
    return wide_path.empty() ? -1 : _wmkdir(wide_path.c_str());
}
