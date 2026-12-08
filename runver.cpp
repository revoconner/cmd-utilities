#include <windows.h>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <io.h>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;

static std::wstring lower(std::wstring s) {
    for (wchar_t& c : s) c = towlower(c);
    return s;
}

static std::wstring getenv_w(const wchar_t* name, const wchar_t* fallback) {
    wchar_t buf[32768];
    DWORD n = GetEnvironmentVariableW(name, buf, 32768);
    if (n == 0 || n >= 32768) return fallback;
    return std::wstring(buf, n);
}

static std::wstring expand_env(const std::wstring& s) {
    wchar_t buf[32768];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, 32768);
    if (n == 0 || n > 32768) return s;
    return std::wstring(buf);
}

static std::wstring trim(const std::wstring& s, const wchar_t* junk = L" \t\"") {
    size_t a = s.find_first_not_of(junk);
    size_t b = s.find_last_not_of(junk);
    if (a == std::wstring::npos) return L"";
    return s.substr(a, b - a + 1);
}

static std::vector<std::wstring> split(const std::wstring& s, wchar_t sep) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find(sep, start);
        if (pos == std::wstring::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

static std::wstring join(const std::vector<std::wstring>& items, wchar_t sep) {
    std::wstring out;
    for (size_t i = 0; i < items.size(); i++) {
        if (i) out += sep;
        out += items[i];
    }
    return out;
}

// comparable form of a directory: lowercase, no trailing slashes
static std::wstring norm_dir(const std::wstring& d) {
    std::wstring norm = lower(d);
    while (norm.size() > 3 && (norm.back() == L'\\' || norm.back() == L'/')) norm.pop_back();
    return norm;
}

// returns the path with the real on-disk name casing, or empty when it is not a file
static std::wstring real_file(const std::wstring& p) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(p.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    FindClose(h);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return L"";
    return (fs::path(p).parent_path() / fd.cFileName).wstring();
}

// every match for the name in the exact order cmd would try them: current directory, then each PATH directory, PATHEXT order within a directory
static std::vector<std::wstring> find_candidates(const std::wstring& name) {
    std::vector<std::wstring> exts;
    for (const std::wstring& e : split(getenv_w(L"PATHEXT", L".COM;.EXE;.BAT;.CMD"), L';')) {
        std::wstring ext = trim(e);
        if (!ext.empty() && ext[0] == L'.') exts.push_back(ext);
    }
    bool has_ext = false;
    std::wstring name_ext = lower(fs::path(name).extension().wstring());
    for (const std::wstring& e : exts) {
        if (lower(e) == name_ext) has_ext = true;
    }

    std::vector<std::wstring> dirs;
    dirs.push_back(fs::current_path().wstring());
    for (const std::wstring& raw : split(getenv_w(L"PATH", L""), L';')) {
        std::wstring d = expand_env(trim(raw));
        if (!d.empty()) dirs.push_back(d);
    }

    std::vector<std::wstring> found;
    std::set<std::wstring> seen_dirs;
    for (const std::wstring& d : dirs) {
        if (!seen_dirs.insert(norm_dir(d)).second) continue;
        std::wstring base = (fs::path(d) / name).wstring();
        if (has_ext) {
            std::wstring r = real_file(base);
            if (!r.empty()) found.push_back(r);
            continue;
        }
        for (const std::wstring& e : exts) {
            std::wstring r = real_file(base + e);
            if (!r.empty()) found.push_back(r);
        }
    }
    return found;
}

// Windows command line quoting rules: wrap in quotes when needed, double backslashes that precede a quote, escape embedded quotes
static std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { backslashes++; continue; }
        if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out += c;
        } else {
            out.append(backslashes, L'\\');
            out += c;
        }
        backslashes = 0;
    }
    out.append(backslashes * 2, L'\\');
    out += L"\"";
    return out;
}

static int run(const std::wstring& exe, const std::vector<std::wstring>& args) {
    std::wstring ext = lower(fs::path(exe).extension().wstring());
    bool script = (ext == L".bat" || ext == L".cmd");
    std::wstring cmdline;
    std::wstring app;
    if (script) {
        // batch files are not executables, cmd has to interpret them
        app = getenv_w(L"COMSPEC", L"cmd.exe");
        cmdline = quote_arg(app) + L" /c \"" + quote_arg(exe);
        for (const std::wstring& a : args) cmdline += L" " + quote_arg(a);
        cmdline += L"\"";
    } else {
        app = exe;
        cmdline = quote_arg(exe);
        for (const std::wstring& a : args) cmdline += L" " + quote_arg(a);
    }

    // let Ctrl+C reach the child instead of killing the launcher before the child is done
    SetConsoleCtrlHandler(nullptr, TRUE);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
    buf.push_back(0);
    if (!CreateProcessW(app.c_str(), buf.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        std::wcerr << L"runver: failed to start " << exe << L" (error " << GetLastError() << L")\n";
        return 127;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return (int)code;
}

struct PathScope {
    HKEY root;
    const wchar_t* sub;
    const wchar_t* label;
    DWORD type = REG_EXPAND_SZ;
    std::vector<std::wstring> items;
    HKEY key = nullptr;
};

// reads the saved Path value unexpanded, so %VAR% entries survive a rewrite
static void read_scope(PathScope& s) {
    DWORD size = 0;
    DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    if (RegGetValueW(s.root, s.sub, L"Path", flags, &s.type, nullptr, &size) != ERROR_SUCCESS) return;
    std::vector<wchar_t> buf(size / sizeof(wchar_t) + 1);
    if (RegGetValueW(s.root, s.sub, L"Path", flags, &s.type, buf.data(), &size) != ERROR_SUCCESS) return;
    s.items = split(buf.data(), L';');
}

static bool backup_scope(const std::wstring& file, const PathScope& s) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"a, ccs=UTF-8") != 0 || !f) return false;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fwprintf(f, L"%04d-%02d-%02d %02d:%02d:%02d %ls Path before switch\n%ls\n\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, s.label, join(s.items, L';').c_str());
    fclose(f);
    return true;
}

// swaps the two PATH entries that hold match a and match b, in place, so every other entry keeps its position
static int switch_entries(long a, long b, const std::wstring& program) {
    std::vector<std::wstring> found = find_candidates(program);
    if (a < 1 || b < 1 || a == b) {
        std::wcerr << L"runver: --switch needs two different positive numbers\n";
        return 2;
    }
    if ((size_t)a > found.size() || (size_t)b > found.size()) {
        std::wcerr << L"runver: only " << found.size() << L" match(es) for " << program << L", use 'runver --list " << program << L"'\n";
        return 1;
    }
    std::wstring file[2] = { found[a - 1], found[b - 1] };
    std::wstring dir[2] = { norm_dir(fs::path(file[0]).parent_path().wstring()), norm_dir(fs::path(file[1]).parent_path().wstring()) };
    if (dir[0] == dir[1]) {
        std::wcerr << L"runver: both matches are in the same directory, their order comes from PATHEXT, not PATH\n";
        return 1;
    }
    std::wstring cwd = norm_dir(fs::current_path().wstring());
    if (dir[0] == cwd || dir[1] == cwd) {
        std::wcerr << L"runver: one match comes from the current directory, which cmd always searches first, run this from another directory\n";
        return 1;
    }

    PathScope scopes[2] = {
        { HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", L"system" },
        { HKEY_CURRENT_USER, L"Environment", L"user" },
    };
    for (PathScope& s : scopes) read_scope(s);

    // first occurrence wins, system before user, the same order Windows builds PATH in
    int sc[2] = { -1, -1 };
    size_t at[2] = { 0, 0 };
    for (int t = 0; t < 2; t++) {
        for (int s = 0; s < 2 && sc[t] < 0; s++) {
            for (size_t i = 0; i < scopes[s].items.size(); i++) {
                if (norm_dir(expand_env(trim(scopes[s].items[i]))) != dir[t]) continue;
                sc[t] = s;
                at[t] = i;
                break;
            }
        }
        if (sc[t] < 0) {
            std::wcerr << L"runver: " << file[t] << L" is on PATH only for this session, its directory is not in the saved system or user PATH\n";
            return 1;
        }
    }

    for (int t = 0; t < 2; t++) {
        PathScope& s = scopes[sc[t]];
        if (s.key) continue;
        LONG rc = RegOpenKeyExW(s.root, s.sub, 0, KEY_SET_VALUE, &s.key);
        if (rc != ERROR_SUCCESS) {
            std::wcerr << L"runver: cannot write the " << s.label << L" PATH (error " << rc << L")" << (rc == ERROR_ACCESS_DENIED ? L", run elevated" : L"") << L"\n";
            return 1;
        }
    }

    std::wstring backup_dir = getenv_w(L"LOCALAPPDATA", L".") + L"\\runver";
    std::wstring backup = backup_dir + L"\\path_backup.log";
    std::error_code ec;
    fs::create_directories(backup_dir, ec);
    for (int s = 0; s < 2; s++) {
        if (scopes[s].key && !backup_scope(backup, scopes[s])) {
            std::wcerr << L"runver: could not write the backup to " << backup << L", nothing changed\n";
            return 1;
        }
    }

    std::wstring& ea = scopes[sc[0]].items[at[0]];
    std::wstring& eb = scopes[sc[1]].items[at[1]];
    if (sc[0] == sc[1]) {
        std::swap(ea, eb);
    } else {
        // an entry that crosses between system and user is written expanded, a %VAR% may not mean the same thing on the other side
        std::wstring xa = expand_env(trim(ea));
        std::wstring xb = expand_env(trim(eb));
        ea = xb;
        eb = xa;
    }

    int result = 0;
    for (PathScope& s : scopes) {
        if (!s.key) continue;
        std::wstring value = join(s.items, L';');
        LONG rc = RegSetValueExW(s.key, L"Path", 0, s.type, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(s.key);
        if (rc != ERROR_SUCCESS) {
            std::wcerr << L"runver: writing the " << s.label << L" PATH failed (error " << rc << L"), previous values are in " << backup << L"\n";
            result = 1;
        }
    }
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 5000, nullptr);
    if (result) return result;

    std::wcout << L"swapped " << fs::path(file[0]).parent_path().wstring() << L" (" << scopes[sc[0]].label << L") with " << fs::path(file[1]).parent_path().wstring() << L" (" << scopes[sc[1]].label << L")\n"
               << L"backup: " << backup << L"\n"
               << L"run refreshenv or open a new terminal to pick it up\n";
    return 0;
}

static long parse_index(const wchar_t* s) {
    wchar_t* end = nullptr;
    long n = wcstol(s, &end, 10);
    return (*s != 0 && *end == 0 && n >= 1) ? n : 0;
}

static void print_help() {
    std::wcout <<
        L"runver - run the Nth program of a given name found on PATH\n"
        L"\n"
        L"usage: runver <n> <program> [args...]\n"
        L"       runver --list <program>\n"
        L"       runver --switch <a> <b> <program>\n"
        L"\n"
        L"  <n>       1-based index in cmd's search order, so 1 is what typing\n"
        L"            the bare name would run, 2 the first shadowed one, and so on\n"
        L"  --list    show every match with its index, in search order\n"
        L"  --switch  swap the saved PATH entries of match <a> and match <b> in place,\n"
        L"            needs elevation when either one is in the system PATH\n"
        L"\n"
        L"example: runver --list python\n"
        L"         runver 2 python -c \"import sys; print(sys.version)\"\n"
        L"         sudo runver --switch 1 3 python\n";
}

int wmain(int argc, wchar_t* argv[]) {
    _setmode(_fileno(stdout), _O_U8TEXT);
    _setmode(_fileno(stderr), _O_U8TEXT);

    if (argc < 3) {
        print_help();
        return argc == 2 && (std::wstring(argv[1]) == L"--help" || std::wstring(argv[1]) == L"-h") ? 0 : 2;
    }

    std::wstring mode = argv[1];
    if (mode == L"--switch" || mode == L"switch") {
        if (argc != 5) {
            print_help();
            return 2;
        }
        return switch_entries(parse_index(argv[2]), parse_index(argv[3]), argv[4]);
    }

    std::wstring program = argv[2];
    std::vector<std::wstring> found = find_candidates(program);

    if (mode == L"list" || mode == L"--list") {
        if (found.empty()) {
            std::wcerr << L"runver: no match for " << program << L"\n";
            return 1;
        }
        for (size_t i = 0; i < found.size(); i++) std::wcout << (i + 1) << L"  " << found[i] << L"\n";
        return 0;
    }

    long n = parse_index(mode.c_str());
    if (n < 1) {
        std::wcerr << L"runver: first argument must be a positive number, --list or --switch\n";
        return 2;
    }
    if ((size_t)n > found.size()) {
        std::wcerr << L"runver: only " << found.size() << L" match(es) for " << program << L", use 'runver --list " << program << L"'\n";
        return 1;
    }

    std::vector<std::wstring> args(argv + 3, argv + argc);
    return run(found[n - 1], args);
}
