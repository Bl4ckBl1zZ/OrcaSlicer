#include "McpPaths.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <cstddef>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

namespace fs = boost::filesystem;

fs::path path_from_utf8(const std::string& utf8)
{
#ifdef _WIN32
    return fs::path(boost::nowide::widen(utf8));
#else
    return fs::path(utf8);
#endif
}

std::string path_to_utf8(const fs::path& path)
{
#ifdef _WIN32
    return boost::nowide::narrow(path.wstring());
#else
    return path.string();
#endif
}

std::string path_compare_key(const fs::path& path)
{
#if defined(_WIN32)
    std::wstring wide = path.lexically_normal().wstring();
    std::replace(wide.begin(), wide.end(), L'/', L'\\');
    // Upper case by the file system's rules (LCMapStringEx's default, unless asked for linguistic casing),
    // as NTFS compares names: one character to one, so "ß" stays "ß" as it does on NTFS. The size is
    // asked for first all the same.
    if (!wide.empty()) {
        const int size = ::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, wide.data(), int(wide.size()), nullptr, 0, nullptr, nullptr, 0);
        if (size > 0) {
            std::wstring upper(std::size_t(size), L'\0');
            if (::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, wide.data(), int(wide.size()), upper.data(), size, nullptr, nullptr,
                                0) == size)
                wide = std::move(upper);
        }
    }
    return boost::nowide::narrow(wide);
#elif defined(__APPLE__)
    const std::string utf8 = path.lexically_normal().string();
    CFStringRef       text = CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(utf8.data()), CFIndex(utf8.size()),
                                                     kCFStringEncodingUTF8, false);
    if (text == nullptr)
        return utf8;
    CFMutableStringRef folded = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, text);
    CFRelease(text);
    if (folded == nullptr)
        return utf8;
    CFStringNormalize(folded, kCFStringNormalizationFormD);
    CFStringFold(folded, kCFCompareCaseInsensitive, nullptr);
    const CFIndex     length = CFStringGetLength(folded);
    CFIndex           bytes  = 0;
    CFStringGetBytes(folded, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, nullptr, 0, &bytes);
    std::string out(std::size_t(bytes), '\0');
    CFStringGetBytes(folded, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(out.data()), bytes, nullptr);
    CFRelease(folded);
    return out;
#else
    return path.lexically_normal().string();
#endif
}

namespace {

std::optional<fs::path> absolute(const std::string& path, std::string& err)
{
    if (path.empty()) {
        err = "path is empty";
        return std::nullopt;
    }
    fs::path p = path_from_utf8(path);
    if (!p.is_absolute()) {
        err = "path must be absolute: " + path;
        return std::nullopt;
    }
    return p.lexically_normal();
}

// The provider of the folders an agent may name (set_path_limits_provider()), set when the runtime starts and read by
// the threads that run calls.
std::mutex                                  g_limits_mutex;
std::function<std::optional<PathLimits>()> g_limits_provider;

// `path` with its links followed as far as it exists, the rest as written.
fs::path real_path(const fs::path& path)
{
    boost::system::error_code ec;
    const fs::path            real = fs::weakly_canonical(path, ec);
    return ec ? path.lexically_normal() : real;
}

// Whether `path` is `folder` or inside it, as the file system compares names.
bool inside(const fs::path& path, const fs::path& folder)
{
    const std::string p = path_compare_key(path), f = path_compare_key(folder);
    if (f.empty() || p.size() < f.size() || p.compare(0, f.size(), f) != 0)
        return false;
    const auto separator = [](char c) { return c == '/' || c == '\\'; };
    return p.size() == f.size() || separator(f.back()) || separator(p[f.size()]);
}

bool inside_any(const fs::path& path, const std::vector<fs::path>& folders)
{
    return std::any_of(folders.begin(), folders.end(), [&path](const fs::path& folder) { return inside(path, folder); });
}

std::string folder_list(const std::vector<fs::path>& folders)
{
    std::string out;
    for (const fs::path& folder : folders)
        if (!folder.empty())
            out += (out.empty() ? "" : "; ") + path_to_utf8(folder);
    return out;
}

const char* const kRootsHint = " Only the user adds folders: mcp_read_roots and mcp_write_roots in OrcaSlicer.conf (folders separated "
                               "by ';'), or the ORCA_MCP_ROOTS environment variable when OrcaSlicer starts.";

// Why an agent may not read `file` (`path` as the call gave it); empty when it may.
std::string read_refusal(const fs::path& file, const std::string& path)
{
    const std::optional<PathLimits> limits = path_limits();
    if (!limits || inside_any(real_path(file), limits->read))
        return {};
    return "path is outside the folders AI agents may read (" + folder_list(limits->read) + "): " + path + "." + kRootsHint;
}

// Why an agent may not write `target`, a file or with `is_dir` a folder files are saved in; empty when it may.
std::string write_refusal(const fs::path& target, bool is_dir, const std::string& path)
{
    const std::optional<PathLimits> limits = path_limits();
    if (!limits)
        return {};
    const fs::path folder = real_path(is_dir ? target : target.parent_path());
    if (!inside_any(folder, limits->write))
        return "path is outside the folders AI agents may write (" + folder_list(limits->write) + "): " + path + "." + kRootsHint;
    if (!inside(folder, real_path(output_dir())) && inside_any(folder, limits->app_dirs))
        return "path is inside OrcaSlicer's own folders, which AI agents may not write: " + path;
    if (is_dir)
        return {};
    boost::system::error_code ec;
    if (fs::is_symlink(fs::symlink_status(target, ec)))
        return "path is a symbolic link, which AI agents may not write through: " + path;
    if (fs::is_regular_file(target, ec) && fs::hard_link_count(target, ec) > 1 && !ec)
        return "path is a hard link to another name of the file, which AI agents may not write through: " + path;
    return {};
}

} // namespace

std::optional<fs::path> resolve_input_path(const std::string& path, std::string& err)
{
    auto p = absolute(path, err);
    if (!p)
        return std::nullopt;
    boost::system::error_code ec;
    if (!fs::exists(*p, ec)) {
        err = "file not found: " + path;
        return std::nullopt;
    }
    if (err = read_refusal(*p, path); !err.empty())
        return std::nullopt;
    return p;
}

std::optional<fs::path> resolve_output_path(const std::string& path, bool overwrite, std::string& err)
{
    auto p = absolute(path, err);
    if (!p)
        return std::nullopt;
    boost::system::error_code ec;
    if (p->filename().empty() || fs::is_directory(*p, ec)) {
        err = "path names a directory, not a file: " + path;
        return std::nullopt;
    }
    if (!fs::is_directory(p->parent_path(), ec)) {
        err = "directory does not exist: " + path_to_utf8(p->parent_path());
        return std::nullopt;
    }
    if (fs::exists(*p, ec) && !overwrite) {
        err = "file exists (pass overwrite: true to replace it): " + path;
        return std::nullopt;
    }
    if (err = write_refusal(*p, false, path); !err.empty())
        return std::nullopt;
    return p;
}

std::optional<fs::path> resolve_output_dir(const std::string& path, std::string& err)
{
    auto p = absolute(path, err);
    if (!p)
        return std::nullopt;
    boost::system::error_code ec;
    if (!fs::is_directory(*p, ec)) {
        err = "directory does not exist: " + path;
        return std::nullopt;
    }
    if (err = write_refusal(*p, true, path); !err.empty())
        return std::nullopt;
    return p;
}

namespace {

// Set on the UI thread at startup, read by the threads that save files.
std::mutex g_run_output_mutex;
fs::path   g_run_output_dir;

fs::path run_output_dir()
{
    std::lock_guard<std::mutex> lock(g_run_output_mutex);
    return g_run_output_dir;
}

// The local time `when` as YYYYMMDD-HHMMSS, which the names of saved files and replay folders carry so they sort by it.
std::string time_text(std::time_t when)
{
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", std::localtime(&when));
    return buf;
}

} // namespace

fs::path output_dir()
{
    fs::path dir = run_output_dir();
    if (dir.empty())
        dir = path_from_utf8(data_dir()) / "automation" / "out";
    boost::system::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

void set_run_output_dir(const fs::path& dir)
{
    std::lock_guard<std::mutex> lock(g_run_output_mutex);
    g_run_output_dir = dir;
}

fs::path replay_output_dir(std::time_t when)
{
    fs::path base = run_output_dir();
    if (base.empty())
        base = path_from_utf8(temporary_dir()) / "orca_action_replay";
    const std::string         stem = "replay-" + time_text(when);
    boost::system::error_code ec;
    for (int n = 1;; ++n) {
        const fs::path dir = base / path_from_utf8(n == 1 ? stem : stem + "-" + std::to_string(n));
        if (!fs::exists(dir, ec))
            return dir;
    }
}

fs::path timestamped_path(const fs::path& dir, const std::string& kind, const std::string& extension, const std::vector<std::string>& companions,
                          std::time_t when)
{
    const std::string         stem = "OrcaSlicer-" + kind + "-" + time_text(when);
    boost::system::error_code ec;
    for (int n = 1;; ++n) {
        const std::string name  = n == 1 ? stem : stem + "-" + std::to_string(n);
        const auto        taken = [&](const std::string& ext) { return fs::exists(dir / path_from_utf8(name + ext), ec); };
        if (!taken(extension) && std::none_of(companions.begin(), companions.end(), taken))
            return dir / path_from_utf8(name + extension);
    }
}

void set_path_limits_provider(std::function<std::optional<PathLimits>()> provider)
{
    std::lock_guard<std::mutex> lock(g_limits_mutex);
    g_limits_provider = std::move(provider);
}

std::optional<PathLimits> path_limits()
{
    std::function<std::optional<PathLimits>()> provider;
    {
        std::lock_guard<std::mutex> lock(g_limits_mutex);
        provider = g_limits_provider;
    }
    std::optional<PathLimits> limits = provider ? provider() : std::nullopt;
    if (!limits)
        return std::nullopt;
    const fs::path out = output_dir();
    limits->read.push_back(out);
    limits->write.push_back(out);
    for (std::vector<fs::path>* list : {&limits->read, &limits->write, &limits->app_dirs})
        for (fs::path& folder : *list)
            if (!folder.empty())
                folder = real_path(folder);
    return limits;
}

}}} // namespace Slic3r::GUI::Mcp
