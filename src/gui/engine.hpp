// The desktop app's side of the engine (tools/engine/o2n_engine.py): its
// settings, the engine commands it runs and the log of everything they said.
#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "json.hpp"

namespace o2n::gui
{
// The protocol major version this app understands (the engine's "hello").
constexpr int PROTOCOL_MAJOR = 1;

struct Settings
{
    std::string repo;   // the Ounce2NX checkout whose engine runs
    std::string python; // empty: python3 (py -3 on Windows)
    std::string via;    // ftp (default), usb, mtp or a card folder
    std::string host;   // the console's FTP address
    std::string port;   // its port; empty: 5000
    std::string user;   // its user; empty: anonymous
    std::string pass;   // its password
    std::string keys;   // the keyset file: only its path is kept
    std::string work;   // where shader packs are built; empty: the engine's default
    std::string output; // titles and shader packs (O2N_OUTPUT); empty: the defaults
    // Shader pack builds (Settings): processes at once and memory for
    // compiles in GiB (empty: the builder's defaults), and "on" for the
    // better of two versions of each shader (empty or "off": one version),
    // and "on" for rebuilds that write only the changed shaders to a fix
    // pack beside the pack (empty: the whole pack is written again).
    std::string threads;
    std::string memory;
    std::string bestOfTwo;
    std::string fixPack;
    // "off": the Games list hides experimental games (profiles still being
    // made); anything else, empty included: it shows them (the default).
    std::string experimental;
    // Downloaded checkouts whose code was confirmed: "<path>|<commit>".
    std::vector<std::string> trusted;
};
Settings& settings();
// The app's own data folder (downloaded checkouts go to checkouts/ in it):
// ~/.local/share/ounce2nx, %LOCALAPPDATA%\Ounce2NX, ~/Library/Application
// Support/Ounce2NX.
std::string dataDir();
void loadSettings();
bool saveSettings(std::string* error = nullptr);
std::string settingsFile();

// A downloaded checkout (it has .o2n-source.json, written by o2n_fetch.py):
// "owner/repo at <commit>", else empty (a folder of the user's own).
std::string checkoutSource(const std::string& repo, std::string* commit = nullptr);
// How it came: "app" (the version an app carries), else empty.
std::string checkoutOrigin(const std::string& repo);
// The engine runs a downloaded checkout's code only once that commit was
// confirmed; a folder of the user's own needs no confirmation.
bool checkoutTrusted(const std::string& repo);
void trustCheckout(const std::string& repo);

// The engine script in `repo`, or empty if `repo` is not a checkout.
std::string enginePath(const std::string& repo);
// A checkout holding this app or the working directory, else empty.
std::string findRepo();
// The folder this app's resources are in: its executable's, or a macOS app
// bundle's Contents/Resources.
std::string appDir();
// The app's download helper, engine/o2n_fetch.py next to the executable
// (never taken from a checkout), or empty.
std::string fetcherPath();
// The command that starts Python, from the settings.
std::vector<std::string> pythonCommand();
#ifdef __APPLE__
// Takes the login shell's PATH when started from Finder or the Dock, whose
// PATH has none of the tools the engine looks for. Before any command runs.
void adoptLoginPath();
#endif

// The version this app carries (the AppImage, the macOS app): payload.json
// in share/ounce2nx/payload next to its bin folder (macOS: in
// Contents/Resources/payload), else empty. o2n_fetch.py bundled installs
// it; nothing runs from it after that.
std::string payloadDir();
// Its commit, or empty.
std::string payloadCommit();
// Where o2n_fetch.py bundled puts its checkout (in dataDir()).
std::string payloadCheckout();

struct Call
{
    std::function<void(const json::Value& line)> progress;
    std::function<void(const json::Value& data)> result;
    std::function<void(const std::string& code, const std::string& text, const std::string& fix)>
        error;
    std::function<void(bool ok)> done;
    // A background query's command line: logged only before the first
    // thing it prints (set by run()).
    std::shared_ptr<std::string> header;
    // The checkout it runs from (set by run()): only that checkout's hello
    // is kept while it is the one in use.
    std::string repo;
};
// Runs one engine command in the background; its id for stop(). The
// callbacks run on the UI thread, unless forgetViews() was called after the
// command started.
int run(const std::vector<std::string>& args, Call call);
// The same for the download helper: no checkout, no keyset or console login
// in its environment.
int runFetch(const std::vector<std::string>& args, Call call);
// Stops one command (and what it started).
void stop(int id);
// Commands still running.
int running();
// Stops every running command (and what they started).
void stopAll();
// The views that passed callbacks are going away: no more callbacks from
// the commands running now.
void forgetViews();
// Stops everything and waits for the background threads; at exit.
void shutdown();
// The last "hello" line: checkout, commit, version, platform.
const json::Value& hello();
// Another checkout: its engine says hello again (the old one's runtime and
// protocol must not show meanwhile).
void forgetHello();
// Its protocol's minor version (1.3: 3), -1 before the first hello: newer
// commands are offered only by an engine that has them.
int protocolMinor();

enum class LogLevel { Info, Warn, Error, Command, Fix }; // Fix: what helps after an error
struct LogLine
{
    LogLevel level;
    std::string text;
    std::string when; // HH:MM:SS
};
const std::deque<LogLine>& logLines();
void addLog(LogLevel level, const std::string& text);
void clearLog();
// Called on the UI thread after the log changed.
void setLogListener(std::function<void()> listener);
// IP addresses, console serials and title IDs replaced, as the engine does.
std::string redact(const std::string& text);
}
