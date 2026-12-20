#include "proc.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace o2n::gui
{
namespace {
std::mutex& spawnLock()
{
    static std::mutex m;
    return m;
}
} // namespace

#ifdef _WIN32
namespace
{
std::wstring wide(const std::string& s)
{
    if (s.empty()) {
        return {};
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// One argument quoted the way the C runtime's argv parser reads it back.
void quote(std::wstring& cmd, const std::wstring& arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += arg;
        return;
    }
    cmd += L'"';
    for (size_t i = 0;; i++) {
        size_t slashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            i++;
            slashes++;
        }
        if (i == arg.size()) {
            cmd.append(slashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            cmd.append(slashes * 2 + 1, L'\\');
        } else {
            cmd.append(slashes, L'\\');
        }
        cmd += arg[i];
    }
    cmd += L'"';
}

std::string lastError()
{
    DWORD e = GetLastError();
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&msg, 0, nullptr);
    std::string out = "error " + std::to_string(e);
    if (msg) {
        int n = WideCharToMultiByte(CP_UTF8, 0, msg, -1, nullptr, 0, nullptr, nullptr);
        std::string t(n > 0 ? n - 1 : 0, '\0');
        WideCharToMultiByte(CP_UTF8, 0, msg, -1, t.data(), n, nullptr, nullptr);
        LocalFree(msg);
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) {
            t.pop_back();
        }
        out = t + " (" + out + ")";
    }
    return out;
}
}

Process::~Process()
{
    stop();
    if (out) {
        CloseHandle(out);
    }
    if (process) {
        CloseHandle(process);
    }
    if (job) {
        CloseHandle(job);
    }
}

bool Process::start(const std::vector<std::string>& argv, const EnvList& env, std::string& error,
                    const std::string& cwd)
{
    if (argv.empty()) {
        error = "nothing to start";
        return false;
    }
    // The environment block: this process's, with `env` applied, sorted as
    // Windows expects (names compared without case).
    std::vector<std::wstring> vars;
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (wchar_t* p = block; *p; p += wcslen(p) + 1) {
            vars.emplace_back(p);
        }
        FreeEnvironmentStringsW(block);
    }
    for (const auto& kv : env) {
        std::wstring name = wide(kv.first);
        vars.erase(std::remove_if(vars.begin(), vars.end(),
                                  [&](const std::wstring& v) {
                                      return v.size() > name.size() && v[name.size()] == L'=' &&
                                             _wcsnicmp(v.c_str(), name.c_str(), name.size()) == 0;
                                  }),
                   vars.end());
        if (!kv.second.empty()) {
            vars.push_back(name + L"=" + wide(kv.second));
        }
    }
    std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    std::wstring block;
    for (const auto& v : vars) {
        block += v;
        block += L'\0';
    }
    block += L'\0';

    std::wstring cmd;
    for (size_t i = 0; i < argv.size(); i++) {
        if (i) {
            cmd += L' ';
        }
        quote(cmd, wide(argv[i]));
    }

    // One start at a time: the pipe's write end is inheritable until it is
    // closed below, and a program another thread starts meanwhile would
    // hold it, so this one's output would not end until that one does.
    std::lock_guard<std::mutex> once(spawnLock());
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        error = "no pipe: " + lastError();
        return false;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi = {};
    job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        // A shader pack build leaves the job on purpose (it outlives the app).
        li.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    std::wstring dir = wide(cwd);
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             block.data(), cwd.empty() ? nullptr : dir.c_str(), &si, &pi);
    std::string why = ok ? "" : lastError();
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) {
        CloseHandle(nul);
    }
    if (!ok) {
        CloseHandle(rd);
        error = "could not start " + argv[0] + ": " + why;
        return false;
    }
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) {
        // Not in the job: stop() ends the process itself.
        CloseHandle(job);
        job = nullptr;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    process = pi.hProcess;
    out = rd;
    return true;
}

bool Process::readLine(std::string& line)
{
    for (;;) {
        size_t nl = buf.find('\n');
        if (nl != std::string::npos) {
            line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return true;
        }
        if (eof || !out) {
            if (buf.empty()) {
                return false;
            }
            line.swap(buf);
            buf.clear();
            return true;
        }
        char chunk[4096];
        DWORD n = 0;
        if (!ReadFile(out, chunk, sizeof(chunk), &n, nullptr) || n == 0) {
            eof = true;
            continue;
        }
        buf.append(chunk, n);
    }
}

int Process::wait()
{
    if (!process) {
        return -1;
    }
    WaitForSingleObject(process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    return (int)code;
}

void Process::stop()
{
    if (job) {
        TerminateJobObject(job, 1);
    } else if (process) {
        TerminateProcess(process, 1);
    }
}

#else

Process::~Process()
{
    if (fd >= 0) {
        close(fd);
    }
    if (pid > 0) {
        stop();
        waitpid(pid, nullptr, 0);
    }
}

bool Process::start(const std::vector<std::string>& argv, const EnvList& env, std::string& error,
                    const std::string& cwd)
{
    if (argv.empty()) {
        error = "nothing to start";
        return false;
    }
    // All of it is built before the spawn: nothing is allocated in the child.
    std::vector<std::string> vars;
    for (char** e = environ; e && *e; e++) {
        vars.emplace_back(*e);
    }
    for (const auto& kv : env) {
        std::string prefix = kv.first + "=";
        vars.erase(std::remove_if(vars.begin(), vars.end(),
                                  [&](const std::string& v) { return v.rfind(prefix, 0) == 0; }),
                   vars.end());
        if (!kv.second.empty()) {
            vars.push_back(prefix + kv.second);
        }
    }
    std::vector<char*> envp, args;
    for (auto& v : vars) {
        envp.push_back(v.data());
    }
    envp.push_back(nullptr);
    std::vector<std::string> argCopy(argv);
    for (auto& a : argCopy) {
        args.push_back(a.data());
    }
    args.push_back(nullptr);

    // One start at a time, and the pipe closed in every other program: a
    // program another thread starts meanwhile would otherwise hold this
    // one's write end, so its output would not end until that one does.
    std::lock_guard<std::mutex> once(spawnLock());
    int fds[2];
    if (pipe(fds) != 0) {
        error = std::string("no pipe: ") + std::strerror(errno);
        return false;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    if (!cwd.empty()) {
#if defined(__APPLE__) || (defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 29))
        posix_spawn_file_actions_addchdir_np(&fa, cwd.c_str());
#else
        posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        close(fds[1]);
        error = "this system cannot start a program in another folder";
        return false;
#endif
    }
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Its own process group, so stop() reaches what it starts. macOS also
    // closes everything but 0, 1 and 2 in the child, such as a pipe another
    // part of the app opened without close-on-exec.
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef __APPLE__
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    pid_t child = -1;
    int rc = posix_spawnp(&child, args[0], &fa, &attr, args.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        error = "could not start " + argv[0] + ": " + std::strerror(rc);
        return false;
    }
    pid = child;
    fd = fds[0];
    return true;
}

bool Process::readLine(std::string& line)
{
    for (;;) {
        size_t nl = buf.find('\n');
        if (nl != std::string::npos) {
            line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            return true;
        }
        if (eof || fd < 0) {
            if (buf.empty()) {
                return false;
            }
            line.swap(buf);
            buf.clear();
            return true;
        }
        char chunk[4096];
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            eof = true;
            continue;
        }
        buf.append(chunk, (size_t)n);
    }
}

int Process::wait()
{
    if (pid <= 0) {
        return -1;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            pid = -1;
            return -1;
        }
    }
    pid = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void Process::stop()
{
    if (pid > 0) {
        kill(-pid, SIGTERM);
    }
}
#endif
}
