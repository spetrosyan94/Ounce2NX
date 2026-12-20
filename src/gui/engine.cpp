#include "engine.hpp"

#include <borealis.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>

#include "json.hpp"
#include "proc.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace o2n::gui
{
namespace
{
Settings g_settings;
json::Value g_hello;
std::deque<LogLine> g_log;
std::function<void()> g_logListener;
std::atomic<int> g_generation{0};
const size_t LOG_MAX = 3000;

struct Job
{
    int id = 0;
    Process proc;
    std::thread thread;
    std::atomic<bool> finished{false};
    std::atomic<bool> stopAsked{false}; // ended by Stop, not by itself
};
std::mutex g_jobsLock;
std::vector<std::shared_ptr<Job>> g_jobs;
int g_nextId = 1;

fs::path u8(const std::string& s)
{
#if defined(_WIN32) && defined(__cpp_char8_t)
    return fs::path(std::u8string(s.begin(), s.end()));
#else
    return fs::u8path(s);
#endif
}

std::string str(const fs::path& p)
{
#if defined(__cpp_char8_t)
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
#else
    return p.u8string();
#endif
}

std::string env(const char* name)
{
    const char* v = std::getenv(name);
    return v ? v : "";
}

std::string trim(const std::string& s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) {
        return "";
    }
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string exePath()
{
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    return n ? str(fs::path(std::wstring(buf, n))) : "";
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0) {
        return "";
    }
    // As /proc/self/exe gives it: no symbolic links, no "./".
    std::error_code ec;
    fs::path p = fs::canonical(fs::path(buf), ec);
    return ec ? std::string(buf) : str(p);
#else
    std::error_code ec;
    return str(fs::read_symlink("/proc/self/exe", ec));
#endif
}

void logFor(const Call& call, LogLevel level, const std::string& text);

// Every engine line on the UI thread, in order.
void dispatch(int gen, const Call& call, const json::Value& v)
{
    std::string t = v["t"].str();
    if (t == "log") {
        logFor(call, v["level"].str() == "warn" ? LogLevel::Warn : LogLevel::Info,
               v["text"].str());
        return;
    }
    if (t == "hello") {
        // Not the download helper's, and not one of a checkout used before:
        // a command of the old checkout that answers after a switch (the
        // app's own version put in at its first start) would show the old
        // runtime and protocol again.
        if (v["engine"].str() == "o2n-engine" && call.repo == g_settings.repo) {
            g_hello = v;
        }
        return;
    }
    if (t == "error") {
        logFor(call, LogLevel::Error, v["text"].str());
        if (!v["fix"].str().empty()) {
            logFor(call, LogLevel::Fix, v["fix"].str());
        }
    }
    if (gen != g_generation.load()) {
        return;
    }
    if (t == "progress" && call.progress) {
        call.progress(v);
    } else if (t == "result" && call.result) {
        call.result(v["data"]);
    } else if (t == "error" && call.error) {
        call.error(v["code"].str(), v["text"].str(), v["fix"].str());
    }
}

void post(std::function<void()> f)
{
    brls::sync(f);
}

// A line from one command: a background query's command line goes first.
void logFor(const Call& call, LogLevel level, const std::string& text)
{
    if (call.header && !call.header->empty()) {
        addLog(LogLevel::Command, *call.header);
        call.header->clear();
    }
    addLog(level, text);
}

void reader(std::shared_ptr<Job> job, std::vector<std::string> argv, EnvList envs,
            std::string cwd, Call call, int gen)
{
    std::string why;
    if (!job->proc.start(argv, envs, why, cwd)) {
        post([gen, call, why] {
            logFor(call, LogLevel::Error, why);
            if (gen != g_generation.load()) {
                return;
            }
            if (call.error) {
                call.error("no_python", "Python could not be started (" + why + ").",
                           "Install Python 3.10 or newer, or set its path under Setup.");
            }
            if (call.done) {
                call.done(false);
            }
        });
        job->finished = true;
        return;
    }
    if (job->stopAsked) {
        // Stop came while the program was being started (no process to
        // end yet then).
        job->proc.stop();
    }
    std::string line;
    bool first = true, ended = false, ok = false, refused = false;
    while (job->proc.readLine(line)) {
        json::Value v;
        if (line.empty()) {
            continue;
        }
        if (!json::parse(line, v) || v["t"].isNull()) {
            // Python's own messages (a crash before the protocol started).
            std::string text = redact(line);
            post([call, text] { logFor(call, LogLevel::Warn, text); });
            continue;
        }
        if (first) {
            first = false;
            std::string proto = v["protocol"].str();
            int major = std::atoi(proto.c_str());
            if (v["t"].str() != "hello" || major != PROTOCOL_MAJOR) {
                refused = true;
                job->proc.stop();
                post([gen, call, proto] {
                    std::string text = "This checkout's engine speaks protocol " +
                                       (proto.empty() ? std::string("(none)") : proto) +
                                       "; this app understands " +
                                       std::to_string(PROTOCOL_MAJOR) + ".x.";
                    logFor(call, LogLevel::Error, text);
                    if (gen == g_generation.load() && call.error) {
                        call.error("protocol", text,
                                   "Use the app release that matches this checkout.");
                    }
                });
                break;
            }
        }
        if (v["t"].str() == "end") {
            ended = true;
            ok = v["ok"].truthy();
        }
        post([gen, call, v] { dispatch(gen, call, v); });
    }
    int code   = job->proc.wait();
    bool asked = job->stopAsked;
    post([gen, call, ended, ok, refused, code, asked] {
        if (!ended && !refused && asked) {
            // A stop asked for is no failure: the task says it stopped
            // (its error callback marks it so).
            logFor(call, LogLevel::Info, "Stopped.");
            if (gen == g_generation.load() && call.error) {
                call.error("stopped", "Stopped.", "");
            }
        } else if (!ended && !refused) {
            std::string text = "The engine stopped without an answer (exit " +
                               std::to_string(code) + ").";
            logFor(call, LogLevel::Error, text);
            if (gen == g_generation.load() && call.error) {
                call.error("engine_stopped", text, "The Activity page shows what it printed.");
            }
        }
        if (gen == g_generation.load() && call.done) {
            call.done(ended && ok);
        }
    });
    job->finished = true;
}

void reap()
{
    std::lock_guard<std::mutex> lock(g_jobsLock);
    for (auto it = g_jobs.begin(); it != g_jobs.end();) {
        if ((*it)->finished) {
            if ((*it)->thread.joinable()) {
                (*it)->thread.join();
            }
            it = g_jobs.erase(it);
        } else {
            ++it;
        }
    }
}
}

Settings& settings()
{
    return g_settings;
}

std::string settingsFile()
{
    fs::path base;
#ifdef _WIN32
    std::string appdata = env("APPDATA");
    base = appdata.empty() ? u8(env("USERPROFILE")) : u8(appdata);
    base /= "Ounce2NX";
#elif defined(__APPLE__)
    base = u8(env("HOME")) / "Library" / "Application Support" / "Ounce2NX";
#else
    std::string xdg = env("XDG_CONFIG_HOME");
    base = (xdg.empty() ? u8(env("HOME")) / ".config" : u8(xdg)) / "ounce2nx";
#endif
    return str(base / "desktop.ini");
}

std::string dataDir()
{
    fs::path base;
#ifdef _WIN32
    std::string local = env("LOCALAPPDATA");
    base = (local.empty() ? u8(env("USERPROFILE")) : u8(local)) / "Ounce2NX";
#elif defined(__APPLE__)
    // Not Application Support: its checkouts are built with make (Build
    // Ounce2NX), which cannot take a path with a space.
    base = u8(env("HOME")) / "Library" / "Ounce2NX";
#else
    std::string xdg = env("XDG_DATA_HOME");
    base = (xdg.empty() ? u8(env("HOME")) / ".local" / "share" : u8(xdg)) / "ounce2nx";
#endif
    return str(base);
}

std::string checkoutSource(const std::string& repo, std::string* commit)
{
    std::ifstream f(u8(repo + "/.o2n-source.json"));
    if (!f) {
        return "";
    }
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    json::Value v;
    if (!json::parse(text, v) || v["commit"].str().empty()) {
        // Unreadable: treat it as downloaded and unknown, never as trusted.
        if (commit) {
            *commit = "?";
        }
        return "an unknown source";
    }
    if (commit) {
        *commit = v["commit"].str();
    }
    return v["owner"].str("?") + "/" + v["repo"].str("?") + " at " + v["commit"].str().substr(0, 12);
}

std::string checkoutOrigin(const std::string& repo)
{
    std::ifstream f(u8(repo + "/.o2n-source.json"));
    if (!f) {
        return "";
    }
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    json::Value v;
    return json::parse(text, v) ? v["origin"].str() : "";
}

bool checkoutTrusted(const std::string& repo)
{
    std::string commit;
    if (checkoutSource(repo, &commit).empty()) {
        return true;
    }
    std::string key = repo + "|" + commit;
    for (const auto& t : g_settings.trusted) {
        if (t == key) {
            return true;
        }
    }
    return false;
}

void trustCheckout(const std::string& repo)
{
    std::string commit;
    if (checkoutSource(repo, &commit).empty() || checkoutTrusted(repo)) {
        return;
    }
    // One entry per checkout folder: its newest confirmed commit.
    auto& t = g_settings.trusted;
    std::string prefix = repo + "|";
    t.erase(std::remove_if(t.begin(), t.end(),
                           [&](const std::string& e) { return e.rfind(prefix, 0) == 0; }),
            t.end());
    t.push_back(repo + "|" + commit);
    saveSettings();
}

void loadSettings()
{
    std::ifstream f(u8(settingsFile()));
    std::string line;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) {
            continue;
        }
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "repo") {
            g_settings.repo = v;
        } else if (k == "python") {
            g_settings.python = v;
        } else if (k == "via") {
            g_settings.via = v;
        } else if (k == "host") {
            g_settings.host = v;
        } else if (k == "port") {
            g_settings.port = v;
        } else if (k == "user") {
            g_settings.user = v;
        } else if (k == "pass") {
            g_settings.pass = v;
        } else if (k == "keys") {
            g_settings.keys = v;
        } else if (k == "work") {
            g_settings.work = v;
        } else if (k == "output") {
            g_settings.output = v;
        } else if (k == "threads") {
            g_settings.threads = v;
        } else if (k == "memory") {
            g_settings.memory = v;
        } else if (k == "best_of_two") {
            g_settings.bestOfTwo = v;
        } else if (k == "fix_pack") {
            g_settings.fixPack = v;
        } else if (k == "experimental") {
            g_settings.experimental = v;
        } else if (k == "trusted" && !v.empty()) {
            g_settings.trusted.push_back(v);
        }
    }
}

bool saveSettings(std::string* error)
{
    fs::path p = u8(settingsFile());
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
            if (error) {
                *error = "cannot write " + str(tmp);
            }
            return false;
        }
        f << "# Ounce2NX desktop app settings. The keyset's path only, never keys.\n";
        f << "repo = " << g_settings.repo << "\n";
        f << "python = " << g_settings.python << "\n";
        f << "via = " << g_settings.via << "\n";
        f << "host = " << g_settings.host << "\n";
        f << "port = " << g_settings.port << "\n";
        f << "user = " << g_settings.user << "\n";
        f << "pass = " << g_settings.pass << "\n";
        f << "keys = " << g_settings.keys << "\n";
        f << "work = " << g_settings.work << "\n";
        f << "output = " << g_settings.output << "\n";
        f << "threads = " << g_settings.threads << "\n";
        f << "memory = " << g_settings.memory << "\n";
        f << "best_of_two = " << g_settings.bestOfTwo << "\n";
        f << "fix_pack = " << g_settings.fixPack << "\n";
        f << "experimental = " << g_settings.experimental << "\n";
        for (const auto& t : g_settings.trusted) {
            f << "trusted = " << t << "\n";
        }
        f.close();
        if (f.fail()) {
            // A full disk: keep the settings file as it was.
            fs::remove(tmp, ec);
            if (error) {
                *error = "cannot write " + str(tmp);
            }
            return false;
        }
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        if (error) {
            *error = "cannot write " + str(p) + ": " + ec.message();
        }
        return false;
    }
    return true;
}

std::string enginePath(const std::string& repo)
{
    if (repo.empty()) {
        return "";
    }
    fs::path p = u8(repo) / "tools" / "engine" / "o2n_engine.py";
    std::error_code ec;
    return fs::is_regular_file(p, ec) ? str(p) : "";
}

std::string findRepo()
{
    // An app that carries its own version (an AppImage, mounted read-only
    // somewhere new at each start) installs that one instead.
    if (!payloadDir().empty()) {
        return "";
    }
    std::vector<fs::path> starts;
    std::string exe = exePath();
    if (!exe.empty()) {
        fs::path dir = u8(exe).parent_path();
#ifdef __APPLE__
        // In an app bundle: the folder that holds X.app.
        if (dir.filename() == "MacOS" && dir.parent_path().filename() == "Contents") {
            dir = dir.parent_path().parent_path().parent_path();
        }
#endif
        starts.push_back(dir);
    }
    std::error_code ec;
    starts.push_back(fs::current_path(ec));
    for (fs::path p : starts) {
        for (int i = 0; i < 5 && !p.empty(); i++) {
            if (!enginePath(str(p)).empty()) {
                return str(p);
            }
            fs::path up = p.parent_path();
            if (up == p) {
                break;
            }
            p = up;
        }
    }
    return "";
}

std::string appDir()
{
    std::string exe = exePath();
    if (exe.empty()) {
        return "";
    }
    fs::path dir = u8(exe).parent_path();
#ifdef __APPLE__
    // In an app bundle (X.app/Contents/MacOS) they are in Contents/Resources.
    if (dir.filename() == "MacOS" && dir.parent_path().filename() == "Contents") {
        dir = dir.parent_path() / "Resources";
    }
#endif
    return str(dir);
}

std::vector<std::string> pythonCommand()
{
    if (!g_settings.python.empty()) {
        return {g_settings.python};
    }
#ifdef _WIN32
    return {"py", "-3"};
#else
    return {"python3"};
#endif
}

#ifdef __APPLE__
void adoptLoginPath()
{
    // Started from Finder or the Dock (launchd its parent), the app has
    // launchd's PATH, /usr/bin:/bin:/usr/sbin:/sbin: none of Homebrew's
    // tools, and python3 is Apple's stand-in. The login shell's PATH is the
    // one a terminal has.
    if (getppid() != 1) {
        return;
    }
    std::string shell = env("SHELL");
    if (shell.empty()) {
        shell = "/bin/zsh";
    }
    const std::string mark = "@o2n-path@";
    Process p;
    std::string error;
    // After a mark: login scripts may print too.
    if (!p.start({shell, "-l", "-c", "printf '\\n" + mark + "%s\\n' \"$PATH\""}, {}, error)) {
        return;
    }
    // A login script that waits for something must not hold the app.
    std::atomic<bool> done{false};
    std::thread guard([&] {
        for (int i = 0; i < 50 && !done; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!done) {
            p.stop();
        }
    });
    std::string line, path;
    while (p.readLine(line)) {
        if (line.rfind(mark, 0) == 0) {
            path = line.substr(mark.size());
        }
    }
    done = true;
    guard.join();
    if (p.wait() == 0 && !path.empty()) {
        setenv("PATH", path.c_str(), 1);
    }
}
#endif

// Commands run in `cwd`, never in the app's own folder: an AppImage's goes
// away when the app closes, and a shader pack build goes on after it.
static int launch(const std::vector<std::string>& argv, const EnvList& envs,
                  const std::string& cwd, Call call, int gen)
{
    auto job = std::make_shared<Job>();
    std::lock_guard<std::mutex> lock(g_jobsLock);
    job->id = g_nextId++;
    g_jobs.push_back(job);
    job->thread = std::thread(reader, job, argv, envs, cwd, call, gen);
    return job->id;
}

int run(const std::vector<std::string>& args, Call call)
{
    reap();
    std::string engine = enginePath(g_settings.repo);
    call.repo = g_settings.repo;
    int gen = g_generation.load();
    std::string shown;
    for (const auto& a : args) {
        shown += (shown.empty() ? "" : " ") + a;
    }
    // The questions the pages ask on their own show only when they say
    // something; what the user started shows at once.
    static const char* quiet[] = { "doctor", "games", "state", "job-status", "hello",
                                   "movies-check" };
    bool isQuiet = false;
    for (const char* q : quiet) {
        isQuiet = isQuiet || (!args.empty() && args[0] == q);
    }
    if (isQuiet) {
        call.header = std::make_shared<std::string>(shown);
    } else {
        addLog(LogLevel::Command, shown);
    }
    if (engine.empty() || !checkoutTrusted(g_settings.repo)) {
        // Wrapped so the reason is logged too, under the command; the
        // pages' own questions before any checkout is chosen stay quiet.
        auto err = call.error;
        bool silent = isQuiet && g_settings.repo.empty();
        call.error = [call, err, silent](const std::string& code, const std::string& text,
                                         const std::string& fix) {
            if (!silent) {
                logFor(call, LogLevel::Error, text);
            }
            if (err) {
                err(code, text, fix);
            }
        };
        if (call.error) {
            if (engine.empty() && g_settings.repo.empty()) {
                call.error("no_repo", "No Ounce2NX checkout is chosen.",
                           "Choose its folder under Setup.");
            } else if (engine.empty()) {
                call.error("repo_gone",
                           g_settings.repo + " is no longer an Ounce2NX checkout (it has no "
                                             "tools/engine/o2n_engine.py).",
                           "Choose its folder again under Setup, or another one.");
            } else {
                call.error("untrusted",
                           "This checkout was downloaded from " +
                               checkoutSource(g_settings.repo) + " and is not confirmed yet.",
                           "Confirm it under Setup before its code runs.");
            }
        }
        if (call.done) {
            call.done(false);
        }
        return 0;
    }
    std::vector<std::string> argv = pythonCommand();
    argv.push_back("-I"); // isolated: ignores PYTHON* variables, so UTF-8 by -X
    argv.push_back("-X");
    argv.push_back("utf8");
    argv.push_back(engine);
    if (!g_settings.via.empty()) {
        argv.push_back("--via");
        argv.push_back(g_settings.via);
    }
    argv.insert(argv.end(), args.begin(), args.end());
    EnvList envs;
    if (!g_settings.keys.empty()) {
        envs.emplace_back("O2N_KEYS", g_settings.keys);
    }
    if (!g_settings.work.empty()) {
        envs.emplace_back("O2N_WORK", g_settings.work);
    }
    if (!g_settings.output.empty()) {
        envs.emplace_back("O2N_OUTPUT", g_settings.output);
    }
    if (!g_settings.threads.empty()) {
        envs.emplace_back("O2N_SHADER_JOBS", g_settings.threads);
    }
    if (!g_settings.memory.empty()) {
        envs.emplace_back("O2N_SHADER_MEM_GIB", g_settings.memory);
    }
    if (g_settings.bestOfTwo == "on") {
        envs.emplace_back("O2N_SHADER_BEST_OF_TWO", "1");
    }
    if (g_settings.fixPack == "on") {
        envs.emplace_back("O2N_SHADER_FIX_PACK", "1");
    }
    for (const auto& kv : {std::make_pair("O2N_FTP_HOST", &g_settings.host),
                           std::make_pair("O2N_FTP_PORT", &g_settings.port),
                           std::make_pair("O2N_FTP_USER", &g_settings.user),
                           std::make_pair("O2N_FTP_PASS", &g_settings.pass)}) {
        if (!kv.second->empty()) {
            envs.emplace_back(kv.first, *kv.second);
        }
    }
    return launch(argv, envs, g_settings.repo, call, gen);
}

std::string payloadDir()
{
    std::string dir = appDir();
    if (dir.empty()) {
        return "";
    }
#ifdef __APPLE__
    // The macOS app's: Contents/Resources/payload (appDir()).
    fs::path p = u8(dir) / "payload";
#else
    fs::path p = u8(dir).parent_path() / "share" / "ounce2nx" / "payload";
#endif
    std::error_code ec;
    return fs::is_regular_file(p / "payload.json", ec) ? str(p) : "";
}

static const json::Value& payloadJson()
{
    static json::Value v;
    static bool read = false;
    if (!read) {
        read = true;
        std::string dir = payloadDir();
        std::ifstream f(u8(dir + "/payload.json"));
        if (!dir.empty() && f) {
            std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!json::parse(text, v)) {
                v = json::Value();
            }
        }
    }
    return v;
}

std::string payloadCommit()
{
    std::string c = payloadJson()["commit"].str();
    return c.size() == 40 ? c : "";
}

std::string payloadCheckout()
{
    std::string c = payloadCommit();
    std::string repo = payloadJson()["repo"].str();
    if (c.empty() || repo.empty()) {
        return "";
    }
    return str(u8(dataDir()) / "checkouts" / u8(repo + "-" + c.substr(0, 12)));
}

std::string fetcherPath()
{
    std::string p = appDir() + "/engine/o2n_fetch.py";
    std::error_code ec;
    return fs::is_regular_file(u8(p), ec) ? p : "";
}

int runFetch(const std::vector<std::string>& args, Call call)
{
    reap();
    int gen = g_generation.load();
    std::string shown = "download:";
    for (const auto& a : args) {
        shown += " " + a;
    }
    addLog(LogLevel::Command, shown);
    std::string script = fetcherPath();
    if (script.empty()) {
        if (call.error) {
            call.error("no_fetcher", "The download helper is missing (engine/o2n_fetch.py next "
                                     "to the app).",
                       "Install the app again.");
        }
        if (call.done) {
            call.done(false);
        }
        return 0;
    }
    std::vector<std::string> argv = pythonCommand();
    // The app's own version installs with the app's own Python: there may be
    // no other yet.
    if (!args.empty() && args[0] == "bundled" && !payloadDir().empty()) {
#ifdef _WIN32
        argv = {payloadDir() + "/python/python.exe"};
#else
        argv = {payloadDir() + "/python/bin/python3"};
#endif
    }
    argv.push_back("-I"); // isolated: ignores PYTHON* variables, so UTF-8 by -X
    argv.push_back("-X");
    argv.push_back("utf8");
    argv.push_back(script);
    argv.insert(argv.end(), args.begin(), args.end());
    EnvList envs;
    std::error_code ec;
    fs::create_directories(u8(dataDir()), ec);
    return launch(argv, envs, ec ? "" : dataDir(), call, gen);
}

void stop(int id)
{
    std::lock_guard<std::mutex> lock(g_jobsLock);
    for (auto& j : g_jobs) {
        if (j->id == id && !j->finished) {
            j->stopAsked = true;
            j->proc.stop();
        }
    }
}

int running()
{
    std::lock_guard<std::mutex> lock(g_jobsLock);
    int n = 0;
    for (auto& j : g_jobs) {
        n += j->finished ? 0 : 1;
    }
    return n;
}

void stopAll()
{
    std::lock_guard<std::mutex> lock(g_jobsLock);
    for (auto& j : g_jobs) {
        if (!j->finished) {
            j->stopAsked = true;
            j->proc.stop();
        }
    }
}

void forgetViews()
{
    g_generation++;
}

void shutdown()
{
    forgetViews();
    stopAll();
    std::lock_guard<std::mutex> lock(g_jobsLock);
    for (auto& j : g_jobs) {
        if (j->thread.joinable()) {
            j->thread.join();
        }
    }
    g_jobs.clear();
}

void forgetHello()
{
    g_hello = json::Value();
}

const json::Value& hello()
{
    return g_hello;
}

int protocolMinor()
{
    std::string p = g_hello["protocol"].str();
    size_t dot    = p.find('.');
    return dot == std::string::npos ? -1 : std::atoi(p.c_str() + dot + 1);
}

const std::deque<LogLine>& logLines()
{
    return g_log;
}

void addLog(LogLevel level, const std::string& text)
{
    std::time_t now = std::time(nullptr);
    char when[16] = "";
    if (std::tm* tm = std::localtime(&now)) {
        std::strftime(when, sizeof(when), "%H:%M:%S", tm);
    }
    g_log.push_back({level, redact(text), when});
    while (g_log.size() > LOG_MAX) {
        g_log.pop_front();
    }
    if (g_logListener) {
        g_logListener();
    }
}

void clearLog()
{
    g_log.clear();
    if (g_logListener) {
        g_logListener();
    }
}

void setLogListener(std::function<void()> listener)
{
    g_logListener = std::move(listener);
}

std::string redact(const std::string& text)
{
    static const std::regex ip(R"(\b\d{1,3}(?:\.\d{1,3}){3}\b)");
    static const std::regex serial(R"(\bXA[A-Z]\d{8,}\b)");
    static const std::regex tid(R"(\b(?:0x)?0100[0-9A-Fa-f]{12}\b)");
    // A DLC's folder is named by its ID, whatever its first digits.
    static const std::regex dlc(R"(([/\\]dlc[/\\])[0-9A-Fa-f]{16}\b)");
    std::string s = std::regex_replace(text, ip, "<ip>");
    s = std::regex_replace(s, serial, "<serial>");
    s = std::regex_replace(s, dlc, "$1<tid>");
    // The IDs of the DLC turned off (set-local's dlc_off), to the end of the
    // line.
    static const std::regex id16(R"(\b[0-9A-Fa-f]{16}\b)");
    for (size_t at = s.find("dlc_off"); at != std::string::npos; at = s.find("dlc_off", at + 1)) {
        size_t end       = s.find('\n', at);
        std::string line = s.substr(at, end == std::string::npos ? std::string::npos : end - at);
        std::string done = std::regex_replace(line, id16, "<tid>");
        s.replace(at, line.size(), done);
    }
    return std::regex_replace(s, tid, "<tid>");
}
}
