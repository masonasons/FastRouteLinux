#include "plugins.h"
#include "../util.h"

#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <algorithm>
#include <cwchar>

// ---------------------------------------------------------------------------
// Finding plugins
//
// A plugin folder is walked for .clap files and .vst3 modules, and each one is
// loaded far enough to ask what is inside it. That means running other
// people's initialisation code, so a scan is done deliberately - from the Scan
// button in Settings - rather than every time FastRoute starts. What it finds
// is written into the document, and that is what the blocks library reads.
//
// A module that fails is skipped in silence. A plugin folder normally contains
// a good deal that is not a plugin, and a scan that reported each one would be
// a scan nobody ever got to the end of.
// ---------------------------------------------------------------------------

const wchar_t* PlugFormatName(PlugFormat f)
{
    return f == PlugFormat::Vst3 ? L"VST3" : L"CLAP";
}

std::wstring PluginDesc::Label() const
{
    return FormatW(L"%s (%s)", name.c_str(), PlugFormatName(format));
}

std::unique_ptr<PluginInstance> LoadClapPlugin(const PluginDesc& desc, std::wstring* err);
std::unique_ptr<PluginInstance> LoadVst3Plugin(const PluginDesc& desc, std::wstring* err);

std::unique_ptr<PluginInstance> LoadPlugin(const PluginDesc& desc, std::wstring* err)
{
    if (desc.path.empty())
    {
        if (err) *err = L"This block has no plugin set. Press Enter on it to choose one.";
        return nullptr;
    }
    if (desc.format == PlugFormat::Vst3) return LoadVst3Plugin(desc, err);
    return LoadClapPlugin(desc, err);
}

namespace {

bool EndsWith(const std::wstring& s, const wchar_t* suffix)
{
    const size_t n = wcslen(suffix);
    if (s.size() < n) return false;
    return IEquals(s.substr(s.size() - n), suffix);
}

// Recursion is bounded: plugin folders nest a few levels at most, and a depth
// limit is what stops a symbolic link loop turning a scan into a hang.
void Walk(const std::wstring& folder, int depth, std::vector<PluginDesc>* out)
{
    if (depth > 6) return;

    DIR* dir = opendir(ToUtf8(folder).c_str());
    if (!dir) return;

    // Read in full and sorted before anything is loaded, so a scan lists the
    // same folder the same way every time, and no plugin's initialisation
    // runs with this directory handle open.
    std::vector<std::wstring> names;
    while (dirent* de = readdir(dir))
    {
        const std::wstring name = FromUtf8(de->d_name);
        if (name == L"." || name == L".." || name.empty()) continue;
        names.push_back(name);
    }
    closedir(dir);
    std::sort(names.begin(), names.end());

    for (const std::wstring& name : names)
    {
        const std::wstring full = folder + L"/" + name;
        // stat rather than lstat: distributions install plugins as symbolic
        // links into a shared folder, and those are exactly what we are after.
        struct stat st{};
        if (stat(ToUtf8(full).c_str(), &st) != 0) continue;
        const bool isDir = S_ISDIR(st.st_mode);

        if (EndsWith(name, L".clap") && !isDir)
        {
            for (PluginDesc& d : ScanClapModule(full)) out->push_back(d);
            continue;
        }
        if (EndsWith(name, L".vst3"))
        {
            // Normally a bundle folder; the odd older plugin is a bare shared
            // object with the .vst3 name. The VST3 side works out which. A
            // bundle is not descended into afterwards.
            for (PluginDesc& d : ScanVst3Module(full)) out->push_back(d);
            continue;
        }
        // A shared object loose in a plugin folder is a VST3 too if it has a
        // plugin factory; anything else is quietly passed over.
        if (EndsWith(name, L".so") && !isDir)
        {
            for (PluginDesc& d : ScanVst3Module(full)) out->push_back(d);
            continue;
        }
        if (isDir) Walk(full, depth + 1, out);
    }
}

void AddIfThere(std::vector<std::wstring>* out, const std::wstring& path)
{
    if (path.empty() || !DirectoryExists(path)) return;
    // The lib and lib64 folders are the same folder on some distributions, and
    // a folder listed twice would be scanned twice.
    char* real = realpath(ToUtf8(path).c_str(), nullptr);
    const std::wstring canon = real ? FromUtf8(real) : path;
    free(real);
    for (const std::wstring& have : *out)
    {
        char* r2 = realpath(ToUtf8(have).c_str(), nullptr);
        const bool same = r2 && FromUtf8(r2) == canon;
        free(r2);
        if (same || have == path) return;
    }
    out->push_back(path);
}

}   // namespace

std::vector<PluginDesc> ScanPluginFolder(const std::wstring& folder)
{
    std::vector<PluginDesc> out;
    if (folder.empty() || !DirectoryExists(folder)) return out;
    std::wstring f = folder;
    while (f.size() > 1 && f.back() == L'/') f.pop_back();
    if (f.size() >= 2 && f[0] == L'~' && f[1] == L'/') f = HomeDir() + f.substr(1);
    Walk(f, 0, &out);
    return out;
}

std::vector<std::wstring> DefaultPluginFolders()
{
    std::vector<std::wstring> out;
    const std::wstring home = HomeDir();

    // Where each format's own specification says installers put things: the
    // user's own folder first, then the distribution's, then a local build's.
    // CLAP_PATH is CLAP's own way of adding more, a list separated by colons.
    AddIfThere(&out, home + L"/.clap");
    if (const char* env = getenv("CLAP_PATH"))
    {
        std::wstring list = FromUtf8(env), item;
        for (size_t i = 0; i <= list.size(); ++i)
        {
            if (i == list.size() || list[i] == L':')
            {
                AddIfThere(&out, item);
                item.clear();
            }
            else item += list[i];
        }
    }
    AddIfThere(&out, L"/usr/lib/clap");
    AddIfThere(&out, L"/usr/lib64/clap");
    AddIfThere(&out, L"/usr/local/lib/clap");
    AddIfThere(&out, L"/usr/local/lib64/clap");

    AddIfThere(&out, home + L"/.vst3");
    AddIfThere(&out, L"/usr/lib/vst3");
    AddIfThere(&out, L"/usr/lib64/vst3");
    AddIfThere(&out, L"/usr/local/lib/vst3");
    AddIfThere(&out, L"/usr/local/lib64/vst3");
    return out;
}
