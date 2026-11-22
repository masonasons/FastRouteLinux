#pragma once

#include <string>
#include <vector>

// printf into a wide string. The format is written the Windows way, which is
// how every call in FastRoute was written: %s is a wide string, %hs and %S a
// narrow one, %c a wide character. glibc reads %s as narrow, so the format is
// translated before it is used rather than every call site being changed.
std::wstring FormatW(const wchar_t* fmt, ...);
// The same translation on its own, for anything calling swprintf directly.
std::wstring PortableWideFormat(const wchar_t* fmt);

// UTF-8 at the edges: file names, PipeWire properties, the network.
std::string  ToUtf8(const std::wstring& s);
std::wstring FromUtf8(const std::string& s);
std::wstring FromUtf8(const char* s);

std::wstring AppDataDir();               // $XDG_CONFIG_HOME/FastRoute, created on demand

// ---------------------------------------------------------------------------
// Where the document lives
//
// On Linux, $XDG_CONFIG_HOME/FastRoute (~/.config/FastRoute), since a program
// is normally installed somewhere its user cannot write. The Windows build's
// portable habit is kept as an option: a sessions.json, or an empty file named
// "portable", beside the executable keeps the document there instead.
// ---------------------------------------------------------------------------
std::wstring ExeDir();       // the folder the executable is in
std::wstring ConfigDir();    // where sessions.json is kept
// ErrorBox and InfoBox live with the windows, in app.h.

// Every error the application reports also lands here, so there is one place
// to go back to after a dialog has been dismissed. Help > Error Log shows it.
struct LogEntry
{
    std::wstring when;   // local time, "14:03:22"
    std::wstring text;
};
void LogError(const std::wstring& msg);
std::vector<LogEntry> ErrorLogEntries();
void ClearErrorLog();
std::wstring Trim(const std::wstring& s);
bool IEquals(const std::wstring& a, const std::wstring& b);

// True only for a folder that is there now. A path on a drive that is not
// plugged in is not an error in itself, so callers warn rather than refuse.
bool DirectoryExists(const std::wstring& path);

// Where a Recorder block with this folder setting actually writes. Blank means
// ~/Music/FastRoute (the XDG music folder), which is the fallback the recorder has always used. The
// folder is only worked out here, never created: the recorder makes it when it
// opens a file, and merely asking where it is should not leave one behind.
//
// Always fully qualified, since a folder can be typed by hand as well as
// browsed for, and an error message that names the folder is a good deal more
// use when it says where the folder is. A leading ~ is the home folder.
std::wstring ResolveRecordFolder(const std::wstring& folder);

// "1:02:03", or "4:07" under an hour. Durations here are read out loud, and
// leading zeroes on an hour that has not happened are just noise.
std::wstring DurationText(int seconds);
// "1.4 MB", "812 KB". Same idea: the unit that makes the number small.
std::wstring SizeText(unsigned long long bytes);

// Makes a folder and every folder above it. True if it is there afterwards.
bool MakeDirectories(const std::wstring& path);
bool FileExists(const std::wstring& path);
// The user's home folder, without a trailing slash.
std::wstring HomeDir();
// Case-insensitive compare, as _wcsicmp: <0, 0, >0.
int WCaseCompare(const std::wstring& a, const std::wstring& b);
std::wstring WLower(const std::wstring& s);
// Milliseconds on a clock that never goes backwards, as GetTickCount64.
unsigned long long TickMs();

// A whole UTF-8 text file (a byte order mark is skipped), or false.
bool ReadTextFile(const std::wstring& path, std::wstring* text);
// Written beside the target and renamed over it, so a crash mid-write cannot
// leave a truncated file behind.
bool WriteTextFileAtomic(const std::wstring& path, const std::wstring& text,
                         std::wstring* err);
// fopen for a wide path, as _wfopen.
#include <stdio.h>
FILE* WFopen(const std::wstring& path, const char* mode);
