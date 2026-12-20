// Console: how files reach the console's SD card (FTP, USB or a card
// folder), a connection test, the logs, and copying the settings app.
#include <vector>

#include "desk.hpp"
#include "engine.hpp"
#include "pick.hpp"
#include "screens.hpp"
#include "widgets.hpp"

namespace o2n::gui
{
namespace
{
using namespace o2n::desk;

struct Way
{
    const char* id;
    const char* label;
    const char* about;
};

const std::vector<Way>& ways()
{
    static const std::vector<Way> w = {
        { "ftp", "Wi-Fi (FTP)",
          "Start an FTP app on the console (for example ftpd) and enter the address it shows." },
#ifdef __linux__
        { "usb", "USB cable",
          "Start a USB file transfer app (MTP) on the console and plug the cable in. Needs gio "
          "(glib2 and gvfs-mtp)." },
#elif defined(__APPLE__)
        { "mtp", "DBI USB",
          "Connect your Switch, open DBI and choose Run MTP responder. Close Android File Transfer "
          "and other MTP apps on the Mac. Keep DBI open until the copy and verification finish." },
        { "usb", "Hekate",
          "In hekate on the console, start Tools, USB Tools, SD Card, and plug the cable in: "
          "the card shows up on this Mac and is found by itself. Eject it before you leave "
          "hekate." },
#endif
        { "folder", "SD card folder",
          "The SD card in a card reader, or any folder that stands in for it." },
    };
    return w;
}

std::string wayId()
{
    const std::string& v = settings().via;
    if (v.empty() || v == "ftp") {
        return "ftp";
    }
#ifdef __APPLE__
    if (v == "mtp") {
        return v;
    }
#endif
    if (v == "usb" || v == "mtp") {
        return "usb";
    }
    return "folder";
}

// The connection a test result is for: a result for another one is not
// shown.
std::string g_testedFor;

std::string connection()
{
    const auto& s = settings();
    return s.via + "\n" + s.host + "\n" + s.port + "\n" + s.user;
}

void saveAndCheck()
{
    saveSettings();
    refreshDoctor();
}

// The checkout's .env (as for the scripts) counts while no address is set here.
bool addressFromEnv()
{
    if (!settings().host.empty()) {
        return false;
    }
    const json::Value& c = task("doctor").result["checks"];
    for (size_t i = 0; i < c.size(); i++) {
        if (c[i]["id"].str() == "console") {
            return c[i]["detail"].str().find(".env") != std::string::npos;
        }
    }
    return false;
}

// A doctor check's status, empty before the first answer.
std::string checkStatus(const std::string& id)
{
    const json::Value& c = task("doctor").result["checks"];
    for (size_t i = 0; i < c.size(); i++) {
        if (c[i]["id"].str() == id) {
            return c[i]["status"].str();
        }
    }
    return "";
}

const float LABEL_W = 112;

brls::Box* formRow(const std::string& label, brls::View* v)
{
    auto r = hbox();
    r->setMarginTop(gap::m);
    auto l = text(label, size::body, color::text2());
    l->setWidth(LABEL_W);
    l->setShrink(0);
    r->addView(l);
    r->addView(v);
    return r;
}

// "Copied.", an error, or progress, in the line under a button.
void taskNote(StatusLine* note, Problem* problem, const Task& t, const std::string& okText)
{
    // A failure stays while the task runs again, until its result: the
    // lines under it do not jump up and down.
    if (!t.running) {
        problem->set(t.ran && !t.ok && t.code != "stopped" ? &t : nullptr);
    }
    if (t.running) {
        note->setProgress(progressFraction(t), progressText(t));
    } else if (t.ran && !t.ok && t.code == "stopped") {
        note->setText("Stopped.", color::text2());
    } else if (t.ran && t.ok) {
        note->setText(okText, color::ok());
    } else {
        note->clear();
    }
}

Text* sectionTitle(const std::string& s)
{
    auto t = heading(s);
    t->setMarginTop(gap::xxl);
    t->setMarginBottom(gap::m);
    return t;
}

class ConsoleTab : public brls::Box
{
  public:
    // A file dialog answers on its own time: after a tab change this page
    // is gone, and only the settings change.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    ~ConsoleTab() override { *alive = false; }

    ConsoleTab()
        : Box(brls::Axis::COLUMN)
        , listener([this](const std::string& key) {
            // A game's copy counts too: the card takes one task at a time.
            if (key.empty() || key == "doctor" || key == "build-app" || isCardTask(key)) {
                fill();
            }
        })
    {
        Page p = page();
        p.root->setGrow(1);
        addView(p.root);
        pageHead(p.header, "Console");
        brls::Box* col = p.column;

        auto t1 = sectionTitle("Connection");
        t1->setMarginTop(0);
        col->addView(t1);
        auto c = panel();
        current    = wayId();
        folderPath = current == "folder" ? settings().via : "";
        int sel    = 0;
        std::vector<std::string> labels;
        for (size_t i = 0; i < ways().size(); i++) {
            labels.push_back(ways()[i].label);
            if (current == ways()[i].id) {
                sel = (int)i;
            }
        }
        way = new Segmented(labels, sel, [this](int i) {
            current = ways()[i].id;
            // Until a card folder is chosen, copies still go over FTP.
            settings().via = current == "folder" ? folderPath : current;
            if (current == "ftp") {
                settings().via.clear();
            }
            saveAndCheck();
            fill();
        });
        auto wayRow = formRow("Copy over", way);
        wayRow->setMarginTop(0);
        c->addView(wayRow);

        // What each way needs, one shown at a time in a box as tall as
        // the tallest (FTP's form): the test button under it stays put.
        wayBox = new Stack();
        c->addView(wayBox);
        auto about = [](const Way& w) {
            auto a = body(w.about);
            a->setFontSize(13);
            a->setMarginLeft(LABEL_W);
            a->setMarginTop(gap::s);
            return a;
        };

        ftpBox = vbox();
        ftpBox->addView(about(ways()[0]));
        host = field("", [](const std::string& v) { settings().host = v; });
        ftpBox->addView(formRow("Address", host));
        port = field("5000", [](const std::string& v) { settings().port = v; });
        port->setGrow(0);
        port->setWidth(FIELD_WIDTH_SMALL);
        ftpBox->addView(formRow("Port", port));
        user = field("anonymous", [](const std::string& v) { settings().user = v; });
        ftpBox->addView(formRow("User", user));
        pass = field("None", [](const std::string& v) { settings().pass = v; });
        pass->setSecret(true);
        ftpBox->addView(formRow("Password", pass));
        for (const auto& w : ways()) {
            if (std::string(w.id) == "ftp") {
                wayBox->addPage(ftpBox);
                wayPages.push_back("ftp");
            } else if (std::string(w.id) != "folder") {
                auto u = vbox();
                u->addView(about(w));
                wayBox->addPage(u);
                wayPages.push_back(w.id);
            }
        }

        auto folderBox = vbox();
        folderBox->addView(about(ways().back()));
        folder = pathField(
            "The SD card, or a folder that stands in for it",
            [this](std::function<void(const std::string&)> done) {
                pickFolder("The SD card", folderPath, done);
            },
            [this, a = alive](const std::string& p) {
                if (p.empty()) {
                    return;
                }
                settings().via = p;
                saveAndCheck();
                if (*a) {
                    folderPath = p;
                    fill();
                }
            });
        folder.box->setGrow(1);
        folderBox->addView(formRow("Card folder", folder.box));
        folderNote = new StatusLine();
        folderNote->setMarginLeft(LABEL_W);
        folderNote->setMarginTop(gap::s);
        folderBox->addView(folderNote);
        wayBox->addPage(folderBox);
        wayPages.push_back("folder");

        auto actions = hbox();
        actions->setMarginTop(gap::m);
        actions->setMarginLeft(LABEL_W);
        test = button("Test the connection", Kind::Primary, [] {
            g_testedFor = connection();
            startTask("card", { "card" }, [](const Task& t) {
                // Games with parts removed on the console since the copy,
                // and games whose DLC or version the console changed
                // (protocol 1.14).
                for (const char* k : { "dropped", "followed" }) {
                    const json::Value& games = t.result[k];
                    for (size_t i = 0; i < games.o.size(); i++) {
                        refreshGame(games.o[i].first);
                    }
                }
            });
        });
        actions->addView(test);
        c->addView(actions);
        result = new StatusLine();
        result->setMarginLeft(LABEL_W);
        result->setMarginTop(gap::s);
        c->addView(result);
        resultProblem = new Problem();
        resultProblem->setMarginLeft(LABEL_W);
        resultProblem->setMarginTop(gap::s);
        c->addView(resultProblem);
        col->addView(c);

        brls::Box* side = p.column;
        side->addView(sectionTitle("Logs"));
        auto lc = panel();
        lc->addView(body("Runtime logs and crash reports (with addresses and serials)."));
        auto r3 = hbox();
        r3->setMarginTop(gap::m);
        fetchLogs = button("Fetch logs", Kind::Secondary,
                           [] { startTask("pull-logs", { "pull-logs" }); });
        r3->addView(fetchLogs);
        openLogs = button("Show in folder", Kind::Secondary, [] {
            const Task& t = task("pull-logs");
            if (t.ok) {
                openFolder(t.result["dir"].str());
            }
        });
        openLogs->setMarginLeft(gap::s);
        r3->addView(openLogs);
        lc->addView(r3);
        logsResult = new StatusLine();
        logsResult->setMarginTop(gap::s);
        lc->addView(logsResult);
        logsProblem = new Problem();
        logsProblem->setMarginTop(gap::s);
        lc->addView(logsProblem);
        side->addView(lc);

        side->addView(sectionTitle("Settings app"));
        auto sc = panel();
        sc->addView(body("Starts from the homebrew menu."));
        auto r4 = hbox();
        r4->setMarginTop(gap::m);
        copyApp = button("Copy the settings app", Kind::Secondary,
                         [] { startTask("push-settings", { "push-settings" }); });
        r4->addView(copyApp);
        // Not built yet: Setup builds it.
        buildApp = button("Open Setup", Kind::Secondary, [] { goTo(Screen::Setup); });
        buildApp->setMarginLeft(gap::s);
        r4->addView(buildApp);
        sc->addView(r4);
        appResult = new StatusLine();
        appResult->setMarginTop(gap::s);
        sc->addView(appResult);
        appProblem = new Problem();
        appProblem->setMarginTop(gap::s);
        sc->addView(appProblem);
        side->addView(sc);
        fill();
    }

  private:
    TaskListener listener;
    std::string current; // the way chosen here
    std::string folderPath;
    Stack* wayBox;
    std::vector<std::string> wayPages; // the way each page of wayBox is for
    brls::Box* ftpBox;
    TextField* host;
    TextField* port;
    TextField* user;
    TextField* pass;
    PathField folder;
    StatusLine* folderNote;
    Button* test;
    Segmented* way = nullptr;
    StatusLine* result;
    Problem* resultProblem;
    Button* fetchLogs;
    Button* openLogs;
    StatusLine* logsResult;
    Problem* logsProblem;
    Button* copyApp;
    Button* buildApp;
    StatusLine* appResult;
    Problem* appProblem;

    TextField* field(const std::string& placeholder, std::function<void(const std::string&)> set)
    {
        auto f = new TextField(placeholder);
        f->setMaxWidth(FIELD_WIDTH);
        f->onCommit([this, set](const std::string& v) {
            set(v);
            saveAndCheck();
            fill();
        });
        return f;
    }

    void fill()
    {
        for (size_t i = 0; i < wayPages.size(); i++) {
            if (current == wayPages[i]) {
                wayBox->showPage(i);
            }
        }
        bool ftp  = current == "ftp";
        bool card = current == "folder";
        if (folderPath.empty()) {
            folderNote->setText("Choose it: until then copies go over FTP.", color::warn());
        } else {
            folderNote->clear();
        }
        folder.field->setText(folderPath);
        host->setText(settings().host);
        host->setPlaceholder(addressFromEnv() ? "From .env in the checkout"
                                              : "The address the FTP app shows");
        port->setText(settings().port);
        user->setText(settings().user);
        pass->setText(settings().pass);

        const Task& t = task("card");
        bool busy     = cardBusy();
        // While a copy runs, its connection stays as it is.
        way->setEnabled(!busy);
        for (TextField* f : { host, port, user, pass, folder.field }) {
            f->setEnabled(!busy);
        }
        enable(folder.browse, !busy);
        bool tested = t.ran && g_testedFor == connection();
        // What the connection still needs (every card action waits for it).
        std::string why = settings().repo.empty()
                              ? "Choose a checkout under Setup first."
                          : ftp && settings().host.empty() && !addressFromEnv()
                              ? "Enter the address the console's FTP app shows."
                          : card && folderPath.empty() ? "Choose the folder first."
                                                       : "";
        bool ready = why.empty();
        enable(test, !busy && ready);
        if (!t.running) { // a failure stays until the next result
            resultProblem->set(tested && !t.ok && ready ? &t : nullptr);
        }
        if (t.running) {
            result->setProgress(-1, "Connecting…");
        } else if (busy) {
            result->setText("SD card busy.", color::text2());
        } else if (!ready) {
            result->setText(why, color::text2());
        } else if (tested && !t.ok) {
            result->clear();
        } else if (tested) {
            const json::Value& games = t.result["games"];
            std::string s            = "Reached the SD card. ";
            if (!t.result["ounce2nx"].truthy()) {
                s += "Nothing of Ounce2NX on it yet.";
            } else if (games.size() == 0) {
                s += "No games on it yet.";
            } else {
                s += "Games on it: ";
                for (size_t i = 0; i < games.size(); i++) {
                    s += (i ? ", " : "") + games[i].str();
                }
                s += ".";
            }
            result->setText(s, color::ok());
        } else {
            result->clear();
        }

        const Task& l = task("pull-logs");
        enable(fetchLogs, !busy && ready);
        openLogs->setVisibility(l.ok ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE);
        size_t n = l.result["files"].size();
        taskNote(logsResult, logsProblem, l,
                 std::to_string(n) + (n == 1 ? " file in " : " files in ") +
                     homeShort(l.result["dir"].str()) + ".");

        const Task& a = task("push-settings");
        bool noRepo   = settings().repo.empty();
        bool built    = !noRepo && checkStatus("settings_app") != "missing";
        bool building = task("build-app").running;
        enable(copyApp, !busy && built && !building && ready);
        buildApp->setVisibility(built ? brls::Visibility::INVISIBLE : brls::Visibility::VISIBLE);
        taskNote(appResult, appProblem, a, "Copied.");
        if (!built || building) {
            // What it waits for takes the line.
            appResult->setText(noRepo     ? "Choose a checkout under Setup first."
                               : building ? "Being built under Setup."
                                          : "Not built yet.",
                               color::text2());
        }
    }
};
} // namespace

brls::View* makeConsoleTab()
{
    return new ConsoleTab();
}
} // namespace o2n::gui
