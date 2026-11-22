#include "util.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <mutex>
#include <vector>

std::wstring PortableWideFormat(const wchar_t* fmt)
{
    // Walk each conversion and rewrite its length modifier so that glibc
    // means what MSVC meant. Flags, width and precision pass through as they
    // are; only s, S, c and C are affected.
    std::wstring out;
    const wchar_t* p = fmt;
    while (*p)
    {
        if (*p != L'%') { out += *p++; continue; }
        out += *p++;
        if (*p == L'%') { out += *p++; continue; }
        std::wstring spec;
        while (*p && wcschr(L"-+ #0123456789.*'", *p)) spec += *p++;
        std::wstring len;
        while (*p && wcschr(L"hlLqjztIw", *p))
        {
            // MSVC's I64 and I32 length prefixes.
            if (*p == L'I' && p[1] == L'6' && p[2] == L'4') { len += L"ll"; p += 3; continue; }
            if (*p == L'I' && p[1] == L'3' && p[2] == L'2') { p += 3; continue; }
            if (*p == L'I') { len += L"z"; ++p; continue; }
            len += *p++;
        }
        const wchar_t conv = *p ? *p++ : 0;
        switch (conv)
        {
        case L's':
            if (len == L"h") out += spec + L"s";           // narrow
            else             out += spec + L"ls";          // wide (MSVC default)
            break;
        case L'S':
            if (len == L"l" || len == L"w") out += spec + L"ls";
            else                            out += spec + L"s";
            break;
        case L'c':
            if (len == L"h") out += spec + L"c";
            else             out += spec + L"lc";
            break;
        case L'C':
            out += spec + L"c";
            break;
        case 0:
            out += spec + len;
            break;
        default:
            out += spec + len + conv;
            break;
        }
    }
    return out;
}

std::wstring FormatW(const wchar_t* fmt, ...)
{
    const std::wstring f = PortableWideFormat(fmt);
    // vswprintf has no "how long would it be" mode, so grow until it fits.
    std::vector<wchar_t> buf(256);
    for (;;)
    {
        va_list ap;
        va_start(ap, fmt);
        int n = vswprintf(buf.data(), buf.size(), f.c_str(), ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < buf.size()) return std::wstring(buf.data(), (size_t)n);
        if (buf.size() > (1u << 22)) return L"";
        buf.resize(buf.size() * 4);
    }
}

std::string ToUtf8(const std::wstring& s)
{
    std::string out;
    out.reserve(s.size());
    for (wchar_t wc : s)
    {
        unsigned long c = (unsigned long)wc;
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000)
        {
            if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
            out += (char)(0xE0 | (c >> 12));
            out += (char)(0x80 | ((c >> 6) & 0x3F));
            out += (char)(0x80 | (c & 0x3F));
        }
        else if (c < 0x110000)
        {
            out += (char)(0xF0 | (c >> 18));
            out += (char)(0x80 | ((c >> 12) & 0x3F));
            out += (char)(0x80 | ((c >> 6) & 0x3F));
            out += (char)(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::wstring FromUtf8(const std::string& s)
{
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n)
    {
        unsigned char c = (unsigned char)s[i];
        unsigned long cp; int extra;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { out += (wchar_t)0xFFFD; ++i; continue; }
        if (i + extra >= n + (extra ? 0 : 1) && extra) { out += (wchar_t)0xFFFD; break; }
        bool ok = true;
        for (int k = 1; k <= extra; ++k)
        {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { out += (wchar_t)0xFFFD; ++i; continue; }
        out += (wchar_t)cp;
        i += 1 + extra;
    }
    return out;
}

std::wstring FromUtf8(const char* s)
{
    return s ? FromUtf8(std::string(s)) : std::wstring();
}

std::wstring HomeDir()
{
    const char* h = getenv("HOME");
    if (h && *h) return FromUtf8(h);
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return FromUtf8(pw->pw_dir);
    return L"/tmp";
}

bool FileExists(const std::wstring& path)
{
    struct stat st;
    return !path.empty() && stat(ToUtf8(path).c_str(), &st) == 0;
}

bool MakeDirectories(const std::wstring& path)
{
    if (path.empty()) return false;
    std::string p = ToUtf8(path);
    for (size_t i = 1; i <= p.size(); ++i)
    {
        if (i == p.size() || p[i] == '/')
        {
            std::string part = p.substr(0, i);
            if (!part.empty()) mkdir(part.c_str(), 0755);
        }
    }
    return DirectoryExists(path);
}

int WCaseCompare(const std::wstring& a, const std::wstring& b)
{
    return wcscasecmp(a.c_str(), b.c_str());
}

std::wstring WLower(const std::wstring& s)
{
    std::wstring out(s);
    for (auto& c : out) c = (wchar_t)towlower((wint_t)c);
    return out;
}

unsigned long long TickMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)(ts.tv_nsec / 1000000);
}

std::wstring AppDataDir()
{
    std::wstring dir;
    const char* x = getenv("XDG_CONFIG_HOME");
    if (x && *x == '/') dir = FromUtf8(x);
    else dir = HomeDir() + L"/.config";
    dir += L"/FastRoute";
    MakeDirectories(dir);
    return dir;
}

// ---------------------------------------------------------------------------

std::wstring ExeDir()
{
    char path[PATH_MAX] = { 0 };
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) return L"";
    std::wstring out = FromUtf8(std::string(path, (size_t)n));
    size_t slash = out.find_last_of(L'/');
    if (slash == std::wstring::npos) return L"";
    return out.substr(0, slash);
}

std::wstring ConfigDir()
{
    // Portable, as the Windows build always is, when asked to be: a document
    // or a marker file already beside the executable keeps it there.
    std::wstring exe = ExeDir();
    if (!exe.empty() && (FileExists(exe + L"/sessions.json") || FileExists(exe + L"/portable")))
        return exe;
    return AppDataDir();
}

std::wstring DurationText(int seconds)
{
    if (seconds < 0) seconds = 0;
    const int h = seconds / 3600;
    const int m = (seconds / 60) % 60;
    const int s = seconds % 60;
    if (h > 0) return FormatW(L"%d:%02d:%02d", h, m, s);
    return FormatW(L"%d:%02d", m, s);
}

std::wstring SizeText(unsigned long long bytes)
{
    if (bytes >= 1024ull * 1024ull * 1024ull)
        return FormatW(L"%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    if (bytes >= 1024ull * 1024ull)
        return FormatW(L"%.1f MB", (double)bytes / (1024.0 * 1024.0));
    if (bytes >= 1024ull)
        return FormatW(L"%llu KB", bytes / 1024ull);
    return FormatW(L"%llu bytes", bytes);
}

// ---------------------------------------------------------------------------
// Error log
//
// Errors are shown once and then gone, which is no use when one arrives while
// you are reading something else, or when a session fails to start before you
// have even reached the window. Everything ErrorBox reports is kept here too.
// ---------------------------------------------------------------------------

static std::mutex g_logLock;
static std::vector<LogEntry> g_log;
static const size_t kMaxLogEntries = 200;

void LogError(const std::wstring& msg)
{
    time_t now = time(nullptr);
    struct tm t{};
    localtime_r(&now, &t);

    std::lock_guard<std::mutex> lock(g_logLock);
    LogEntry e;
    e.when = FormatW(L"%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
    e.text = msg;
    g_log.push_back(e);
    // Bounded, so an error storm cannot grow without limit. The oldest go
    // first: the recent ones are what you came looking for.
    if (g_log.size() > kMaxLogEntries)
        g_log.erase(g_log.begin(), g_log.begin() + (g_log.size() - kMaxLogEntries));
}

std::vector<LogEntry> ErrorLogEntries()
{
    std::lock_guard<std::mutex> lock(g_logLock);
    return g_log;
}

void ClearErrorLog()
{
    std::lock_guard<std::mutex> lock(g_logLock);
    g_log.clear();
}

std::wstring Trim(const std::wstring& s)
{
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool IEquals(const std::wstring& a, const std::wstring& b)
{
    return a.size() == b.size() && wcscasecmp(a.c_str(), b.c_str()) == 0;
}

// The XDG music folder, read from user-dirs.dirs as xdg-user-dir would.
static std::wstring MusicDir()
{
    const std::wstring home = HomeDir();
    std::wstring cfg;
    const char* x = getenv("XDG_CONFIG_HOME");
    cfg = (x && *x == '/') ? FromUtf8(x) : home + L"/.config";
    FILE* f = fopen(ToUtf8(cfg + L"/user-dirs.dirs").c_str(), "r");
    if (f)
    {
        char line[1024];
        while (fgets(line, sizeof line, f))
        {
            if (strncmp(line, "XDG_MUSIC_DIR=", 14) != 0) continue;
            std::string v = line + 14;
            while (!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
            if (v.compare(0, 5, "$HOME") == 0) v = ToUtf8(home) + v.substr(5);
            fclose(f);
            if (!v.empty() && v[0] == '/') return FromUtf8(v);
            return home + L"/Music";
        }
        fclose(f);
    }
    return home + L"/Music";
}

std::wstring ResolveRecordFolder(const std::wstring& folder)
{
    std::wstring dir = Trim(folder);
    if (dir.empty()) dir = MusicDir() + L"/FastRoute";
    // A folder written on Windows, carried over in a document, still means
    // something with its separators turned round.
    for (auto& c : dir) if (c == L'\\') c = L'/';
    if (dir == L"~") dir = HomeDir();
    else if (dir.compare(0, 2, L"~/") == 0) dir = HomeDir() + dir.substr(1);
    while (dir.size() > 1 && dir.back() == L'/') dir.pop_back();
    if (dir.empty()) return dir;

    // Fully qualified, whatever was typed, and resolved against the working
    // directory - which is where fopen would look for the same relative path,
    // so the folder created and the folder written into are the same folder.
    if (dir[0] != L'/')
    {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof cwd))
        {
            std::wstring base = FromUtf8(cwd);
            std::wstring rel = dir;
            if (rel.compare(0, 2, L"./") == 0) rel = rel.substr(2);
            dir = base + (base == L"/" ? L"" : L"/") + rel;
        }
    }
    return dir;
}

bool DirectoryExists(const std::wstring& path)
{
    if (path.empty()) return false;
    struct stat st;
    return stat(ToUtf8(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

FILE* WFopen(const std::wstring& path, const char* mode)
{
    return fopen(ToUtf8(path).c_str(), mode);
}

bool ReadTextFile(const std::wstring& path, std::wstring* text)
{
    FILE* f = WFopen(path, "rb");
    if (!f) return false;
    std::string bytes;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
    fclose(f);
    if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF &&
        (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF)
        bytes.erase(0, 3);
    *text = FromUtf8(bytes);
    return true;
}

bool WriteTextFileAtomic(const std::wstring& path, const std::wstring& text,
                         std::wstring* err)
{
    const std::wstring tmp = path + L".tmp";
    FILE* f = WFopen(tmp, "wb");
    if (!f)
    {
        if (err) *err = L"Could not write " + tmp;
        return false;
    }
    const std::string bytes = ToUtf8(text);
    const bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    if (fflush(f) != 0 || fsync(fileno(f)) != 0 || !ok)
    {
        fclose(f);
        remove(ToUtf8(tmp).c_str());
        if (err) *err = L"Could not write " + tmp;
        return false;
    }
    fclose(f);
    if (rename(ToUtf8(tmp).c_str(), ToUtf8(path).c_str()) != 0)
    {
        if (err) *err = L"Could not replace " + path;
        return false;
    }
    return true;
}
