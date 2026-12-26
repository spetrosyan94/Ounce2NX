// One game's screen: its settings.ini as rows, sorted into categories, its
// versions and DLC, and what can be done with its files. Every change is
// saved at once; the game reads it at its next start.
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

#include "games.hpp"
#include "kit.hpp"
#include "screens.hpp"

extern "C" {
#include "o2n/content.h"
#include "o2n/packed.h"
#include "o2n/settings_model.h"
#include "o2n/util.h"
#ifdef O2N_FG_ABI
#include "limitless_network_abi.h"
#endif
}

namespace o2n::ui
{
namespace
{
using Choices = std::vector<std::string>;

// Choices in the order of their values in settings.ini (o2n_level_name and
// the others).
const Choices LOG_LEVELS = {"Off", "Errors only", "Normal", "Debug", "Everything"};
const Choices TRACES = {"Off", "First", "All"};
const Choices START_MODES = {"Self-test only", "Load only", "Normal"};
const Choices CONSOLE_MODES = {"Auto", "Handheld", "Docked"};
// 4th CPU core: its choices, and each one's fourth_core value (0 off, 1 on,
// 2 service).
const Choices FOURTH_CORE = {"Off", "Runtime", "Runtime + game"};
const uint32_t FOURTH_CORE_VALUE[] = {0, 2, 1};
// Frame generation: O2nFrameGen; its target: o2n_fg_target_choice.
const Choices FRAME_GEN = {"Off", "Quality", "Performance"};
const Choices FRAME_GEN_TARGET = {"60 fps", "30 fps", "Auto"};

const char* const CLOSE_FIRST = "Close the game first";

// What the categories of one game share.
struct Model
{
    explicit Model(int index);

    // The profile's frame generation counts only where its network is.
    void framegenDefault(O2nConfig& c) const
    {
        c.frame_generation = o2n_config_framegen(&c, network != O2N_FG_PACK_MISSING);
    }

    // Writes cfg to settings.ini when it differs from what is there. When
    // that fails, cfg is again what the game will read.
    bool save()
    {
        if (std::memcmp(&cfg, &saved, sizeof(cfg)) == 0) {
            return true;
        }
        if (!o2n_config_save_changed(&cfg, &def, path.c_str())) {
            std::memcpy(&cfg, &saved, sizeof(cfg));
            return false;
        }
        std::memcpy(&saved, &cfg, sizeof(cfg));
        return true;
    }

    int index;
    std::string folder, path; // of its settings.ini
    bool packed, running, complete;
    std::shared_ptr<O2nGameInfo> info;
    const O2nGameInfo* gi;     // zeroed without a game.ini
    const O2nGameInfo* loaded; // gi, or nullptr without a game.ini
    O2nConfig cfg, def;        // its settings, and its defaults
    O2nConfig saved;           // cfg as settings.ini has it
    O2nFgPack network = O2N_FG_PACK_MISSING; // frame generation's, for its rows
    O2nOptionRow rows[O2N_OPTION_MAX];
    uint32_t nrows = 0;
    O2nContent onCard; // its versions and DLC
    bool versions = false; // two or more to choose from
};

// Frame generation's network pack: in the title when it holds the game's
// files (packed.ini says so), else on the SD card, as far as its header tells.
O2nFgPack networkPack(bool packed, const std::string& folder)
{
    O2nPacked title;
    if (packed &&
        o2n_packed_read((root() + "/games/" + folder + "/" O2N_PACKED_NAME).c_str(), &title) &&
        title.network) {
        return O2N_FG_PACK_OK;
    }
    uint8_t head[O2N_FG_PACK_HEAD];
    size_t len = 0;
    struct stat st = {};
    if (stat(O2N_FG_PACK_PATH, &st) == 0 && S_ISREG(st.st_mode)) {
        if (FILE* f = fopen(O2N_FG_PACK_PATH, "rb")) {
            len = fread(head, 1, sizeof(head), f);
            fclose(f);
        }
    }
#ifdef O2N_FG_ABI
    static const uint8_t abi[32] = LIMITLESS_NETWORK_ABI;
    return o2n_fg_pack_state(head, len, len ? (uint64_t)st.st_size : 0, abi);
#else
    return o2n_fg_pack_state(head, len, len ? (uint64_t)st.st_size : 0, nullptr);
#endif
}

Model::Model(int at) : index(at)
{
    Game& g = games()[index];
    folder = g.folder;
    path = g.settingsPath();
    packed = g.packed;
    running = runningGame() == index;
    repairGame(g, running);
    complete = g.complete;
    info = g.info;
    gi = info.get();
    loaded = g.hasInfo ? gi : nullptr;
    o2n_config_repair(path.c_str());
    o2n_config_load(&cfg, path.c_str());
    o2n_config_defaults(&def);
    if (loaded) {
        o2n_config_game_defaults(&cfg, gi);
        o2n_config_game_defaults(&def, gi);
        if (o2n_framegen_row(gi)) {
            network = networkPack(packed, folder);
            framegenDefault(cfg);
            framegenDefault(def);
        }
        // Choices for options the game no longer declares are dropped (only
        // when its game.ini loaded, so a missing file loses nothing).
        o2n_config_prune_options(&cfg, gi);
        nrows = o2n_option_rows(gi, rows, O2N_OPTION_MAX);
    }
    std::memcpy(&saved, &cfg, sizeof(cfg));
    char err[256];
    int rc = packed ? o2n_content_read_packed(root().c_str(), folder.c_str(), &onCard, err,
                                              sizeof(err))
                    : o2n_content_read(root().c_str(), folder.c_str(), &onCard, err, sizeof(err));
    if (rc != 0) {
        onCard = {};
    }
    versions = !packed && onCard.switchable >= 2;
}

// --- Rows that set something -------------------------------------------------

struct Setting
{
    std::function<Choices()> choices;
    std::function<int(const O2nConfig&)> get; // the choice a configuration has
    std::function<void(int)> set;
    std::function<std::string()> help = {};
    std::function<bool()> inactive = {}; // the choice has no effect now
};

class SettingsPage : public Pane
{
  public:
    explicit SettingsPage(std::shared_ptr<Model> model) : m(model)
    {
        if (!m->complete) {
            // A packed title puts a missing game.ini back when it starts, but
            // leaves one that does not load.
            struct stat st;
            const Game& g = games()[m->index];
            addText(!m->packed ? "Files are missing. Copy everything again with the desktop app"
                    : stat((g.dir() + "/" + O2N_GAME_INFO_NAME).c_str(), &st) == 0
                        ? "Use Remove all, then start the game to restore its files"
                        : "Start the game once to restore its files",
                    color::warn());
        } else if (m->running) {
            addText("Restart the game to apply changes", color::warn());
        }
    }

  protected:
    std::shared_ptr<Model> m;

    // A press opens the list of choices.
    void addChoice(const std::string& title, Setting setting)
    {
        Setting& s = keep(title, std::move(setting));
        lines.back().first->onPress([this, title, &s] {
            openList(
                title, s.choices(), s.get(m->cfg),
                [this, &s](int i) {
                    s.set(i);
                    save();
                },
                [this](int) { report(); });
        });
    }

    // On or off: a press turns it.
    void addToggle(const std::string& title, Setting setting)
    {
        setting.choices = [] { return Choices{"Off", "On"}; };
        Setting& s = keep(title, std::move(setting));
        lines.back().first->onPress([this, &s] {
            s.set(s.get(m->cfg) ? 0 : 1);
            save();
            report();
        });
    }

    void addToggle(const std::string& title, bool O2nConfig::*field, const std::string& help)
    {
        addToggle(title, {{},
                          [field](const O2nConfig& c) { return (int)(c.*field); },
                          [this, field](int on) { m->cfg.*field = on != 0; },
                          [help] { return help; }});
    }

    void refresh()
    {
        for (auto& [row, s] : lines) {
            Choices v = s.choices();
            int now = s.get(m->cfg);
            row->setValue(now >= 0 && now < (int)v.size() ? v[now] : "", now != s.get(m->def));
            row->setHelp(s.help ? s.help() : "");
            row->setInactive(s.inactive && s.inactive());
        }
    }

    // What went wrong, told once no list is open any more: it would close
    // with it.
    void trouble(const std::string& what, const std::string& todo)
    {
        problem = what;
        remedy = todo;
    }

    void report()
    {
        if (!problem.empty()) {
            alert(problem, remedy);
            problem.clear();
        }
    }

  private:
    std::deque<std::pair<Row*, Setting>> lines; // a deque: presses keep references
    std::string problem, remedy;

    Setting& keep(const std::string& title, Setting&& s)
    {
        auto r = new Row(title, Row::Kind::Setting);
        lines.emplace_back(r, std::move(s));
        add(r);
        return lines.back().second;
    }

    void save()
    {
        if (!m->save()) {
            trouble("Couldn't save the settings", "Check the free space on the SD card.");
        }
        refresh();
    }
};

// Text of a function that writes it into a buffer.
template <typename F> std::string words(F write)
{
    char t[256] = "";
    write(t, sizeof(t));
    return t;
}

// --- Graphics ----------------------------------------------------------------

class GraphicsPage : public SettingsPage
{
  public:
    explicit GraphicsPage(std::shared_ptr<Model> model) : SettingsPage(model)
    {
        const O2nGameInfo* gi = m->gi;
        bool sized = m->loaded && o2n_graphics_rows(gi);
        if (m->loaded && gi->title_id == 0x0100839f67bb0000ULL) {
            addChoice("Render resolution",
                      {[] { return Choices{"832x468", "896x504", "928x522"}; },
                       [](const O2nConfig& c) { return (int)c.sf_width; },
                       [this](int i) { m->cfg.sf_width = (uint8_t)i; },
                       [] { return std::string("Maximum internal scene size. Higher values use more memory."); }});
            addChoice("Dynamic resolution",
                      {[] { return Choices{"Off", "87.5% minimum", "93.75% minimum"}; },
                       [](const O2nConfig& c) { return (int)c.sf_drs; },
                       [this](int i) { m->cfg.sf_drs = (uint8_t)i; },
                       [] { return std::string("Lowest allowed scale per axis. Off locks the scene to the selected maximum."); }});
            addChoice("FSR 1 + RCAS",
                      {[] { return Choices{"Off", "On"}; },
                       [](const O2nConfig& c) { return (int)c.sf_fsr; },
                       [this](int i) { m->cfg.sf_fsr = (uint8_t)i; },
                       [] { return std::string("Flight only. Off uses the original scene stretch."); }});
            addChoice("Frame generation",
                      {[] { return Choices{"Off", "Gameplay", "Full (Experimental)"}; },
                       [](const O2nConfig& c) { return (int)c.sf_fg; },
                       [this](int i) { m->cfg.sf_fg = (uint8_t)i; },
                       [] { return std::string("Gameplay covers flight. Full is experimental and may skip cutscenes when memory is low."); }});
            addChoice("Local shadows",
                      {[] { return Choices{"1024x512", "1536x768"}; },
                       [](const O2nConfig& c) { return (int)c.sf_shadow; },
                       [this](int i) { m->cfg.sf_shadow = (uint8_t)i; },
                       [] { return std::string("Local shadow atlas. The larger atlas requires additional memory."); }});
        } else if (sized) {
            addChoice("Render resolution",
                      {[this] { return sizes(0); },
                       [gi](const O2nConfig& c) { return (int)o2n_render_choice(gi, &c); },
                       [this, gi](int i) { o2n_render_set(gi, &m->cfg, (uint32_t)i); },
                       [this, gi] {
                           return words([&](char* t, size_t n) {
                               o2n_render_note(gi, &m->cfg, t, n);
                           });
                       }});
            addChoice("Upscaling",
                      {[gi] {
                           Choices v;
                           for (uint32_t i = 0; i < o2n_upscale_choices(gi); i++) {
                               v.push_back(words([&](char* t, size_t n) {
                                   o2n_upscale_value(gi, i, t, n);
                               }));
                           }
                           return v;
                       },
                       [gi](const O2nConfig& c) { return (int)o2n_upscale_choice(gi, &c); },
                       [this, gi](int i) { o2n_upscale_set(gi, &m->cfg, (uint32_t)i); },
                       [this, gi] {
                           return words([&](char* t, size_t n) {
                               o2n_upscale_note(gi, &m->cfg, t, n);
                           });
                       },
                       [this, gi] { return o2n_upscale_inactive(gi, &m->cfg); }});
        }
        addChoice("FPS limit",
                  {[this] {
                       Choices v;
                       for (uint32_t i = 0; i < o2n_fps_choice_count(m->loaded); i++) {
                           uint32_t f = o2n_fps_choice_value(m->loaded, i);
                           v.push_back(f ? std::to_string(f) + " fps" : "Off");
                       }
                       return v;
                   },
                   [this](const O2nConfig& c) {
                       return (int)o2n_fps_choice_index(m->loaded, c.fps_limit);
                   },
                   [this](int i) {
                       m->cfg.fps_limit = o2n_fps_choice_value(m->loaded, (uint32_t)i);
                   }});
        if (m->loaded && o2n_framegen_row(gi)) {
            addChoice("Frame generation",
                      {[] { return FRAME_GEN; },
                       [](const O2nConfig& c) {
                           return c.frame_generation < FRAME_GEN.size() ? (int)c.frame_generation
                                                                        : 0;
                       },
                       [this](int i) {
                           m->cfg.frame_generation = (uint32_t)i;
                           m->cfg.frame_generation_set = true;
                       },
                       [this, gi] {
                           return words([&](char* t, size_t n) {
                               o2n_framegen_note(gi, &m->cfg, m->network, t, n);
                           });
                       },
                       [this, gi] { return o2n_framegen_inactive(gi, &m->cfg, m->network); }});
            addChoice("Frame generation target",
                      {[] { return FRAME_GEN_TARGET; },
                       [](const O2nConfig& c) { return (int)o2n_fg_target_choice(&c); },
                       [this](int i) { o2n_fg_target_set(&m->cfg, (uint32_t)i); },
                       [this, gi] {
                           return words([&](char* t, size_t n) {
                               o2n_fg_target_note(gi, &m->cfg, m->network, t, n);
                           });
                       },
                       [this, gi] { return o2n_fg_target_inactive(gi, &m->cfg, m->network); }});
        }
        if (sized && o2n_dynamic_rows(gi)) {
            addToggle("Dynamic resolution",
                      {{},
                       [](const O2nConfig& c) { return (int)c.dynamic; },
                       [this](int on) {
                           m->cfg.dynamic = on != 0;
                           m->cfg.dynamic_set = true;
                       },
                       [this, gi] {
                           return words([&](char* t, size_t n) {
                               o2n_dynamic_note(gi, &m->cfg, t, n);
                           });
                       },
                       [this, gi] { return o2n_dynamic_inactive(gi, &m->cfg); }});
            addChoice("Lowest resolution",
                      {[this] { return sizes(1); },
                       [gi](const O2nConfig& c) { return (int)o2n_floor_choice(gi, &c); },
                       [this, gi](int i) { o2n_floor_set(gi, &m->cfg, (uint32_t)i); },
                       [this, gi] {
                           return words([&](char* t, size_t n) {
                               o2n_floor_note(gi, &m->cfg, t, n);
                           });
                       },
                       [this, gi] { return o2n_floor_inactive(gi, &m->cfg); }});
        }
        addChoice("Texture size",
                  {[] {
                       Choices v;
                       for (uint32_t i = 0; i < o2n_texture_choices(); i++) {
                           v.push_back(words([&](char* t, size_t n) {
                               o2n_texture_value(i, t, n);
                           }));
                       }
                       return v;
                   },
                   [](const O2nConfig& c) { return (int)o2n_texture_choice(&c); },
                   [this](int i) { o2n_texture_set(&m->cfg, (uint32_t)i); },
                   [this] {
                       return words([&](char* t, size_t n) { o2n_texture_note(&m->cfg, t, n); });
                   }});
        refresh();
    }

  private:
    Choices sizes(uint32_t first) const
    {
        Choices v;
        O2nSize list[O2N_RENDER_SIZE_MAX];
        uint32_t n = o2n_render_sizes(m->gi, list, O2N_RENDER_SIZE_MAX);
        for (uint32_t i = first; i < n; i++) {
            v.push_back(words([&](char* t, size_t sz) { o2n_size_text(m->gi, i, t, sz); }));
        }
        return v;
    }
};

// --- Game: its language, its own options, its version and its DLC ---------------

class OptionsPage : public SettingsPage
{
  public:
    explicit OptionsPage(std::shared_ptr<Model> model) : SettingsPage(model)
    {
        // The language the game is told; the first choice is the console's.
        o2n_ui_console_language(console);
        addChoice("Language",
                  {[this] {
                       Choices v;
                       for (uint32_t i = 0; i < o2n_language_choices(&m->cfg); i++) {
                           v.push_back(words([&](char* t, size_t n) {
                               o2n_language_value(&m->cfg, console, i, t, n);
                           }));
                       }
                       return v;
                   },
                   [](const O2nConfig& c) { return (int)o2n_language_choice(&c); },
                   [this](int i) { o2n_language_set(&m->cfg, (uint32_t)i); }});
        for (uint32_t r = 0; r < m->nrows; r++) {
            addOption(&m->rows[r]);
        }
        refresh();
        bool dlc = m->onCard.dlc_count != 0;
        if (m->versions || dlc) {
            group(m->versions && dlc ? "Version and DLC" : dlc ? "DLC" : "");
        }
        if (m->versions) {
            addVersion();
        }
        for (uint32_t k = 0; k < m->onCard.dlc_count; k++) {
            addDlc(m->onCard.dlc[k]);
        }
    }

  private:
    char console[8]; // the console's language code

    void addOption(const O2nOptionRow* row)
    {
        const O2nGameInfo* gi = m->gi;
        std::string title = words([&](char* t, size_t n) { o2n_option_row_title(gi, row, t, n); });
        Setting s = {[this, gi, row] {
                         Choices v;
                         for (uint32_t c = 0; c < o2n_option_row_choices(row); c++) {
                             v.push_back(words([&](char* t, size_t n) {
                                 o2n_option_row_value(gi, &m->cfg, row, (int)c, t, n);
                             }));
                         }
                         return v;
                     },
                     [gi, row](const O2nConfig& c) { return o2n_option_row_choice(gi, &c, row); },
                     [this, gi, row](int i) {
                         if (!o2n_option_row_set(gi, &m->cfg, row, i)) {
                             trouble("Too many options are set",
                                     "Reset all settings, then try again.");
                         }
                     },
                     [this, gi, row] {
                         return words([&](char* t, size_t n) {
                             o2n_option_row_note(gi, &m->cfg, row, t, n);
                         });
                     }};
        if (row->group) {
            addChoice(title, std::move(s));
        } else {
            addToggle(title, std::move(s));
        }
    }

    // The versions that can be switched to, the one that boots chosen. A
    // choice asks first, then switches and makes the screen anew: the
    // game.ini and with it the options may differ.
    void addVersion()
    {
        Choices names, shortNames, dirs;
        int current = -1; // none when the version that boots is not in the list
        for (uint32_t k = 0; k < m->onCard.count; k++) {
            const O2nContentVersion& v = m->onCard.v[k];
            if (!v.switchable) {
                continue;
            }
            if (v.active) {
                current = (int)names.size();
            }
            names.push_back(words([&](char* t, size_t n) { o2n_content_label(&v, t, n); }));
            shortNames.push_back(
                words([&](char* t, size_t n) { o2n_content_short_label(&v, t, n); }));
            dirs.push_back(v.dir);
        }
        auto r = new Row(ROW_VERSION, Row::Kind::Setting);
        r->setValue(current < 0 ? "" : names[current]);
        r->onPress([=, folder = m->folder] {
            // Asked once the list has closed: a dialog opened while it
            // closes would close with it.
            openList(ROW_VERSION, names, current < 0 ? 0 : current, [](int) {}, [=](int i) {
                if (i != current) {
                    askSwitch(folder, dirs[i], shortNames[i]);
                }
            });
        });
        if (m->running) {
            r->setLocked(CLOSE_FIRST);
        }
        add(r);
    }

    static void askSwitch(const std::string& folder, const std::string& dir,
                          const std::string& name)
    {
        confirm("Switch to " + inSentence(name) + "?",
                "Newer saves may not load. Back up your save first.",
                "Switch", [folder, dir] {
                    char e[256] = "";
                    bool ok = o2n_content_switch(root().c_str(), folder.c_str(), dir.c_str(), e,
                                                 sizeof(e)) == 0;
                    std::string why = e;
                    // The page this was asked on goes with the reload:
                    // nothing of it is used afterwards.
                    brls::sync([folder, ok, why] {
                        reloadGame(folder, CATEGORY_GAME, ROW_VERSION);
                        if (!ok) {
                            alert("Couldn't switch the version", asSentence(why) + ".");
                        }
                    });
                });
    }

    // On or off: a press turns it at once (dlc/<id> and <id>.off; a packed
    // game's in dlc-off.ini).
    void addDlc(O2nContentDlc& d)
    {
        auto r = new Row("DLC " + std::to_string(d.index), Row::Kind::Setting);
        auto show = [r, &d] { r->setValue(d.on ? "On" : "Off", !d.on); };
        show();
        r->onPress([this, &d, show] {
            char err[256] = "";
            auto set = m->packed ? o2n_content_packed_dlc_set : o2n_content_dlc_set;
            if (set(root().c_str(), m->folder.c_str(), d.id, !d.on, err, sizeof(err)) != 0) {
                alert("Couldn't change the DLC", asSentence(err) + ".");
                return;
            }
            d.on = !d.on;
            show();
        });
        if (m->running) {
            r->setLocked(CLOSE_FIRST);
        }
        add(r);
    }
};

// --- Performance -------------------------------------------------------------

class PerformancePage : public SettingsPage
{
  public:
    explicit PerformancePage(std::shared_ptr<Model> model) : SettingsPage(model)
    {
        // The mode the game is told: Auto passes the console's own.
        addChoice("Console mode",
                  {[] { return CONSOLE_MODES; },
                   [](const O2nConfig& c) {
                       return c.console_mode < CONSOLE_MODES.size() ? (int)c.console_mode : 0;
                   },
                   [this](int i) { m->cfg.console_mode = (uint32_t)i; }});
        // The handheld clocks, by the system's name and number of each
        // configuration.
        addChoice("Performance profile",
                  {[] {
                       Choices v;
                       for (int i = 0; i < O2N_PERF_PROFILE_COUNT; i++) {
                           char t[64];
                           std::snprintf(t, sizeof(t), "%s (0x%08x)", o2n_perf_profiles[i].name,
                                         (unsigned)o2n_perf_profiles[i].id);
                           v.push_back(t);
                       }
                       return v;
                   },
                   [](const O2nConfig& c) {
                       int i = o2n_perf_profile_index(c.perf_profile);
                       return i >= 0 ? i : 0;
                   },
                   [this](int i) {
                       m->cfg.perf_profile = o2n_perf_profiles[i].id;
                       m->cfg.perf_profile_set = true;
                   }});
        addToggle("RAM compression",
                  {{},
                   [](const O2nConfig& c) { return (int)c.ram_compression; },
                   [this](int on) {
                       m->cfg.ram_compression = on != 0;
                       m->cfg.ram_compression_set = true;
                   },
                   [] { return "More free memory, short pauses"; }});
        addChoice("4th CPU core",
                  {[] { return FOURTH_CORE; },
                   [](const O2nConfig& c) {
                       for (int i = 0; i < (int)FOURTH_CORE.size(); i++) {
                           if (FOURTH_CORE_VALUE[i] == c.fourth_core) {
                               return i;
                           }
                       }
                       return 0;
                   },
                   [this](int i) {
                       m->cfg.fourth_core = FOURTH_CORE_VALUE[i];
                       m->cfg.fourth_core_set = true;
                   }});
        refresh();
    }
};

// --- Extras --------------------------------------------------------------------

class ExtrasPage : public SettingsPage
{
  public:
    explicit ExtrasPage(std::shared_ptr<Model> model) : SettingsPage(model)
    {
        addToggle("Start screen", &O2nConfig::start_screen,
                  "Press + or - on it to open the settings");
        addToggle("Status overlay", &O2nConfig::overlay, "FPS and memory on screen");
        addToggle("Video recording", &O2nConfig::video_capture,
                  "Hold Capture to record. Uses 96 MiB");
        refresh();
    }
};

// --- Files -----------------------------------------------------------------------

class FilesPage : public SettingsPage
{
  public:
    explicit FilesPage(std::shared_ptr<Model> model) : SettingsPage(model)
    {
        const Game& g = games()[m->index];
        int at = m->index;
        // The files of a packed game's title are open only to that title.
        bool all = !g.packed || (startedByTitle() && titleGame() == at);
        addAction(ROW_CHECK_FILES, Row::Kind::Action,
                  all ? "Finds missing and damaged files" : "Only the files on the SD card",
                  [at] { startCheck(at); });
        addAction(ROW_REMOVE_FILES, Row::Kind::Action, "Choose what to delete from the SD card",
                  [at] { openRemoveFiles(at); });
        addAction(uninstallTitle(g), Row::Kind::Danger,
                  g.packed ? "The game itself stays installed"
                           : "Deletes everything this game has on the SD card",
                  [at] { uninstallGame(at); });

        group("Details");
        if (m->loaded) {
            addFact("Title ID", hex16(m->gi->title_id));
        }
        // With versions to choose from, Game shows the one that boots.
        for (uint32_t k = 0; !g.packed && !m->versions && k < m->onCard.count; k++) {
            const O2nContentVersion& v = m->onCard.v[k];
            if (v.active) {
                addFact(ROW_VERSION,
                        words([&](char* t, size_t n) { o2n_content_label(&v, t, n); }));
            }
        }
        addFact("Folder", cardPath(g.dir()));
        if (!g.problem.empty()) {
            addFact("Problem", g.problem);
        }
        if (g.packed) {
            addFact("Game files", "In the installed title");
        }
    }

  private:
    void addAction(const std::string& title, Row::Kind kind, const std::string& help,
                   std::function<void()> press)
    {
        auto r = new Row(title, kind);
        r->setHelp(help);
        r->onPress(press);
        if (m->running) {
            r->setLocked(CLOSE_FIRST); // its files are open
        }
        add(r);
    }

    void addFact(const std::string& title, const std::string& value)
    {
        auto r = new Row(title, Row::Kind::Fact);
        r->setValue(value);
        add(r);
    }
};

// --- Advanced ----------------------------------------------------------------

class AdvancedPage : public SettingsPage
{
  public:
    explicit AdvancedPage(std::shared_ptr<Model> model) : SettingsPage(model)
    {
        // The list starts with Off (O2N_LOG_OFF, -1).
        addChoice("Log detail", {[] { return LOG_LEVELS; },
                                 [](const O2nConfig& c) { return c.log_level + 1; },
                                 [this](int i) { m->cfg.log_level = i - 1; }});
        addToggle("Diagnostics", &O2nConfig::diagnostics, "Tests and GPU timings in the log. Slow");
        addToggle("Per-draw GPU timing", &O2nConfig::draw_timing,
                  "Times every draw now and then. Slow");
        addToggle("Glitch capture", &O2nConfig::draw_dump_sticks,
                  "Press both sticks at a glitch to save it");
        addTrace("System call log", &O2nConfig::svc_trace);
        addTrace("Service call log", &O2nConfig::ipc_trace);
        addChoice("Start mode", {[] { return START_MODES; },
                                 [](const O2nConfig& c) { return (int)c.boot_stop; },
                                 [this](int i) { m->cfg.boot_stop = (O2nBootStop)i; },
                                 [] { return "Only Normal starts the game"; }});
        addChoice("Stop on repeated errors",
                  {[] {
                       Choices v;
                       for (uint32_t i = 0; i < o2n_retry_choice_count(); i++) {
                           uint32_t n = o2n_retry_choice_value(i);
                           v.push_back(n ? "After " + std::to_string(n) : "Off");
                       }
                       return v;
                   },
                   [](const O2nConfig& c) { return (int)o2n_retry_choice_index(c.retry_stop); },
                   [this](int i) { m->cfg.retry_stop = o2n_retry_choice_value((uint32_t)i); },
                   [] { return "Closes the game after this many errors in a row"; }});
        refresh();

        group("");
        auto r = new Row("Reset all settings", Row::Kind::Danger);
        r->setHelp("Only for this game");
        r->onPress([this] {
            confirm(
                "Reset all settings?", "", "Reset", [this] { reset(); }, true);
        });
        add(r);
    }

  private:
    void addTrace(const std::string& title, O2nTraceMode O2nConfig::*mode)
    {
        addChoice(title, {[] { return TRACES; },
                          [mode](const O2nConfig& c) { return (int)(c.*mode); },
                          [this, mode](int i) { m->cfg.*mode = (O2nTraceMode)i; },
                          [] { return "First: a few calls of each kind. All: every call, slow"; }});
    }

    // Its settings.ini is deleted: it starts as after a fresh install.
    void reset()
    {
        if (!o2n_config_reset(&m->cfg, m->loaded, m->path.c_str())) {
            alert("Couldn't reset the settings", "Check the SD card, then try again.");
            return;
        }
        m->framegenDefault(m->cfg);
        std::memcpy(&m->saved, &m->cfg, sizeof(m->cfg));
        refresh();
        toast("Settings reset");
    }
};
}

Tabs* gameTabs(int index, bool first)
{
    auto m = std::make_shared<Model>(index);
    auto tabs = new Tabs();
    tabs->add("Graphics", [m] { return new GraphicsPage(m); });
    tabs->add(CATEGORY_GAME, [m] { return new OptionsPage(m); });
    tabs->add("Performance", [m] { return new PerformancePage(m); });
    tabs->add("Extras", [m] { return new ExtrasPage(m); });
    tabs->add(CATEGORY_FILES, [m] { return new FilesPage(m); });
    tabs->add("Advanced", [m] { return new AdvancedPage(m); });
    if (first) {
        tabs->separate();
        addAppTabs(tabs);
    }
    return tabs;
}
}
