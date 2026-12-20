// The desktop app's look and desktop behaviour (desk.hpp).
#include "desk.hpp"

#include <SDL2/SDL.h>
#include <yoga/Yoga.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>

namespace o2n::desk
{
using brls::Application;

namespace color
{
NVGcolor window() { return nvgRGB(20, 25, 28); }
NVGcolor panel() { return nvgRGB(27, 33, 37); }
NVGcolor field() { return nvgRGB(35, 43, 48); }
NVGcolor hover() { return nvgRGBA(255, 255, 255, 12); }
NVGcolor line() { return nvgRGB(46, 55, 60); }
NVGcolor text() { return nvgRGB(230, 235, 237); }
NVGcolor text2() { return nvgRGB(160, 171, 177); }
NVGcolor text3() { return nvgRGB(110, 121, 128); }
NVGcolor accent() { return nvgRGB(60, 207, 171); }
NVGcolor accentHover() { return nvgRGB(92, 222, 190); }
NVGcolor onAccent() { return nvgRGB(6, 35, 28); }
NVGcolor ok() { return nvgRGB(92, 191, 133); }
NVGcolor warn() { return nvgRGB(227, 174, 74); }
NVGcolor bad() { return nvgRGB(238, 106, 100); }
NVGcolor alpha(NVGcolor c, float a)
{
    c.a *= a;
    return c;
}
} // namespace color

namespace
{
int g_regular = -1, g_semi = -1, g_mono = -1, g_icons = -1;
brls::Point g_mouse{ -1, -1 };
bool g_mouseIn = false;
bool g_keyboard = false; // the last input was keyboard navigation
// The tooltip's view: set by beginFrame and used by drawOverlay in the same
// draw (nothing is deleted while drawing); between frames only compared.
Tipped* g_tipFor = nullptr;
double g_tipSince = 0;
TextField* g_editing = nullptr;
double g_blink = 0;
std::set<SDL_Scancode> g_swallowed; // keys whose KEYDOWN borealis did not see
std::set<Pressable*> g_live;
SDL_Cursor* g_cursors[3] = {};
brls::View* g_parking = nullptr; // setParkingFocus
int g_cursor = 0;

struct Dialog
{
    std::function<void()> collect; // reads the dialog's fields, before it closes
    std::function<void()> yes;
    std::function<void()> no;
    std::function<void()> other; // a third answer (choose)
    bool enterYes = true; // Enter says yes; false: Cancel is the default
};
std::vector<Dialog> g_dialogs;

double now()
{
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}

int face(Face f)
{
    switch (f) {
    case Face::SemiBold:
        return g_semi;
    case Face::Mono:
        return g_mono;
    default:
        return g_regular;
    }
}

brls::View* topRoot()
{
    auto stack = Application::getActivitiesStack();
    return stack.empty() ? nullptr : stack.back()->getContentView();
}

brls::View* deepest(brls::View* v, brls::Point p)
{
    if (!v || v->getVisibility() != brls::Visibility::VISIBLE || v->getAlpha() == 0.0f) {
        return nullptr;
    }
    if (!v->getFrame().pointInside(p)) {
        return nullptr;
    }
    if (auto b = dynamic_cast<brls::Box*>(v)) {
        auto& kids = b->getChildren();
        for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
            if (brls::View* r = deepest(*it, p)) {
                return r;
            }
        }
    }
    return v;
}

bool inside(brls::View* v, brls::View* outer)
{
    for (brls::View* p = v; p; p = p->getParent()) {
        if (p == outer) {
            return true;
        }
    }
    return false;
}

void scaleFix()
{
    // One unit is one point: a larger window shows more, it does not
    // magnify (borealis scales a fixed 1280-wide layout to the window).
    float sf = Application::getPlatform()->getVideoContext()->getScaleFactor();
    if (!(sf > 0.0f)) {
        sf = 1.0f;
    }
    unsigned w = (unsigned)std::max(320L, std::lround(Application::windowWidth / sf));
    unsigned h = (unsigned)std::max(240L, std::lround(Application::windowHeight / sf));
    if (Application::ORIGINAL_WINDOW_WIDTH != w || Application::ORIGINAL_WINDOW_HEIGHT != h) {
        Application::ORIGINAL_WINDOW_WIDTH  = w;
        Application::ORIGINAL_WINDOW_HEIGHT = h;
        Application::setWindowSize(Application::windowWidth, Application::windowHeight);
    }
}

brls::Point logical(int x, int y)
{
    // The same as borealis's mouse position.
    float sf = Application::getPlatform()->getVideoContext()->getScaleFactor();
    return { x * sf / Application::windowScale, y * sf / Application::windowScale };
}

void focusables(brls::View* v, std::vector<brls::View*>& out)
{
    if (!v || v->getVisibility() != brls::Visibility::VISIBLE || v->getAlpha() == 0.0f) {
        return;
    }
    if (auto p = dynamic_cast<Pressable*>(v)) {
        if (p->isEnabled()) {
            out.push_back(v);
        }
        return;
    }
    if (dynamic_cast<TextField*>(v)) {
        out.push_back(v);
        return;
    }
    if (auto b = dynamic_cast<brls::Box*>(v)) {
        for (brls::View* c : b->getChildren()) {
            focusables(c, out);
        }
    }
}

void scrollIntoView(brls::View* v)
{
    for (brls::Box* p = v->getParent(); p; p = p->getParent()) {
        if (auto sf = dynamic_cast<brls::ScrollingFrame*>(p)) {
            float top = sf->getY() + gap::l, bottom = sf->getY() + sf->getHeight() - gap::l;
            float off = sf->getContentOffsetY();
            if (v->getY() < top) {
                off -= top - v->getY();
            } else if (v->getY() + v->getHeight() > bottom) {
                off += v->getY() + v->getHeight() - bottom;
            }
            sf->setContentOffsetY(std::max(0.0f, off), true);
            return;
        }
    }
}

void moveFocus(int dir)
{
    std::vector<brls::View*> list;
    focusables(topRoot(), list);
    if (list.empty()) {
        return;
    }
    brls::View* cur = Application::getCurrentFocus();
    int at = -1;
    for (size_t i = 0; i < list.size(); i++) {
        if (inside(cur, list[i])) {
            at = (int)i;
        }
    }
    int n = (int)list.size();
    int next = at < 0 ? (dir > 0 ? 0 : n - 1) : ((at + dir) % n + n) % n;
    Application::giveFocus(list[next]);
    scrollIntoView(list[next]);
}

// Enter or Space on the keyboard focus.
bool activateFocus()
{
    brls::View* cur = Application::getCurrentFocus();
    if (!cur || !inside(cur, topRoot())) {
        return false;
    }
    if (auto p = dynamic_cast<Pressable*>(cur)) {
        if (p->isEnabled()) {
            p->click();
            return true;
        }
    }
    if (auto t = dynamic_cast<TextField*>(cur)) {
        t->beginEdit();
        return true;
    }
    return false;
}

void closeDialog(bool yes);

std::function<bool()> g_closeGuard;
std::function<void()> g_escape;
bool g_closing = false;

int eventFilter(void*, SDL_Event* e)
{
    switch (e->type) {
    case SDL_QUIT:
        // Work that a close would stop: the app asks first.
        if (!g_closing && g_closeGuard && g_closeGuard()) {
            return 0;
        }
        break;
    case SDL_MOUSEMOTION:
        g_mouse   = logical(e->motion.x, e->motion.y);
        g_mouseIn = true;
        g_keyboard = false;
        break;
    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_LEAVE) {
            g_mouseIn = false;
        }
        break;
    case SDL_MOUSEBUTTONDOWN: {
        g_keyboard = false;
        brls::Point p = logical(e->button.x, e->button.y);
        if (g_editing && !g_editing->getFrame().pointInside(p)) {
            g_editing->endEdit(true);
        }
        break;
    }
    case SDL_TEXTINPUT:
        if (g_editing) {
            g_editing->handleText(e->text.text);
            return 0;
        }
        break;
    case SDL_TEXTEDITING:
        if (g_editing) {
            return 0;
        }
        break;
    case SDL_KEYDOWN: {
        SDL_Scancode sc = e->key.keysym.scancode;
        SDL_Keycode k   = e->key.keysym.sym;
        bool shift      = (e->key.keysym.mod & KMOD_SHIFT) != 0;
        if (g_editing) {
            g_swallowed.insert(sc);
            g_editing->handleKey(*e);
            return 0;
        }
        switch (k) {
        case SDLK_TAB:
        case SDLK_UP:
        case SDLK_DOWN:
        case SDLK_LEFT:
        case SDLK_RIGHT: {
            int dir = (k == SDLK_TAB && !shift) || k == SDLK_DOWN || k == SDLK_RIGHT ? 1 : -1;
            // The first key shows where the focus is.
            brls::View* cur = Application::getCurrentFocus();
            if (g_keyboard || !cur || !inside(cur, topRoot())) {
                moveFocus(dir);
            }
            g_keyboard = true;
            break;
        }
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_SPACE: {
            bool done = g_keyboard && activateFocus();
            if (!done && k != SDLK_SPACE && !g_dialogs.empty()) {
                bool yes = g_dialogs.back().enterYes;
                brls::sync([yes] { closeDialog(yes); });
            }
            break;
        }
        case SDLK_ESCAPE:
            if (!g_dialogs.empty()) {
                brls::sync([] { closeDialog(false); });
            } else if (g_escape) {
                brls::sync([] { g_escape(); });
            }
            break;
        default:
            // Letters and the rest: nothing for borealis to do.
            break;
        }
        g_swallowed.insert(sc);
        return 0;
    }
    case SDL_KEYUP:
        if (g_swallowed.erase(e->key.keysym.scancode)) {
            return 0;
        }
        break;
    default:
        break;
    }
    return 1;
}

// Chinese, Japanese and Korean text: Plex has none of it, and borealis
// looks for a system font only on Windows and macOS (and there for
// Chinese or Korean alone). The first common CJK font found is a fallback.
std::string systemCjkFont()
{
    std::vector<std::string> paths;
#if defined(_WIN32)
    const char* root = std::getenv("SystemRoot");
    std::string fonts = std::string(root ? root : "C:\\Windows") + "\\Fonts\\";
    for (const char* f : { "YuGothR.ttc", "meiryo.ttc", "msgothic.ttc", "msyh.ttc", "malgun.ttf" }) {
        paths.push_back(fonts + f);
    }
#elif defined(__APPLE__)
    paths = { "/System/Library/Fonts/Hiragino Sans GB.ttc",
              "/System/Library/Fonts/\u30d2\u30e9\u30ae\u30ce\u89d2\u30b4\u30b7\u30c3\u30af W3.ttc",
              "/Library/Fonts/Arial Unicode.ttf" };
#else
    for (const char* dir : { "/usr/share/fonts/noto-cjk/", "/usr/share/fonts/opentype/noto/",
                             "/usr/share/fonts/google-noto-cjk/",
                             "/usr/share/fonts/google-noto-sans-cjk-fonts/" }) {
        for (const char* f : { "NotoSansCJK-Regular.ttc", "NotoSansCJKjp-Regular.otf" }) {
            paths.push_back(std::string(dir) + f);
        }
    }
    for (const char* f : { "/usr/share/fonts/droid/DroidSansFallbackFull.ttf",
                           "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
                           "/usr/share/fonts/google-droid-sans-fonts/DroidSansFallbackFull.ttf",
                           "/usr/share/fonts/wenquanyi/wqy-microhei/wqy-microhei.ttc",
                           "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc" }) {
        paths.push_back(f);
    }
#endif
    for (const auto& p : paths) {
        if (std::ifstream(p, std::ios::binary).good()) {
            return p;
        }
    }
#if !defined(_WIN32) && !defined(__APPLE__)
    // Elsewhere: whatever fontconfig names for Japanese.
    if (FILE* f = popen("fc-match -f '%{file}' ':lang=ja' 2>/dev/null", "r")) {
        char buf[1024];
        std::string out;
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            out.append(buf, n);
        }
        pclose(f);
        if (!out.empty() && std::ifstream(out, std::ios::binary).good()) {
            return out;
        }
    }
#endif
    return "";
}

void everyFrame()
{
    if (g_editing || g_tipFor) {
        Application::setActiveEvent(true); // caret blink, tooltip delay
    }
}
} // namespace

// --- install --------------------------------------------------------------

void install()
{
    g_regular = Application::getFont(brls::FONT_REGULAR);
    g_icons   = Application::getFont(brls::FONT_MATERIAL_ICONS);
    if (Application::loadFontFromFile("o2n-semibold", BRLS_ASSET("font/semibold.ttf"))) {
        g_semi = Application::getFont("o2n-semibold");
    }
    if (Application::loadFontFromFile("o2n-mono", BRLS_ASSET("font/mono.ttf"))) {
        g_mono = Application::getFont("o2n-mono");
    }
    if (g_semi < 0) {
        g_semi = g_regular;
    }
    if (g_mono < 0) {
        g_mono = g_regular;
    }
    NVGcontext* vg = Application::getNVGContext();
    // No Chinese system font from borealis: a CJK one of the system's. (On
    // macOS borealis loads a Korean one, whose Hanja lack many Japanese and
    // Chinese characters: this one goes after it.)
    if (Application::getFont(brls::FONT_CHINESE_SIMPLIFIED) < 0) {
        std::string cjk = systemCjkFont();
        if (!cjk.empty() && Application::loadFontFromFile("o2n-cjk", cjk)) {
            nvgAddFallbackFontId(vg, g_regular, Application::getFont("o2n-cjk"));
            brls::Logger::info("desk: CJK text from {}", cjk);
        } else {
            brls::Logger::warning("desk: no CJK font found; such text shows as boxes");
        }
    }
    // The other faces fall back like the regular one (nanovg looks one
    // level deep): accents and scripts Plex lacks, icons.
    for (int f : { g_semi, g_mono }) {
        if (f == g_regular) {
            continue;
        }
        nvgAddFallbackFontId(vg, f, g_regular);
        for (const std::string& name :
             { brls::FONT_CHINESE_SIMPLIFIED, brls::FONT_CHINESE_TRADITIONAL,
               brls::FONT_KOREAN_REGULAR, std::string("o2n-cjk"), brls::FONT_EMOJI,
               brls::FONT_MATERIAL_ICONS }) {
            int id = Application::getFont(name);
            if (id >= 0) {
                nvgAddFallbackFontId(vg, f, id);
            }
        }
    }
    g_cursors[0] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW);
    g_cursors[1] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_HAND);
    g_cursors[2] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_IBEAM);
    if (SDL_Window* w = SDL_GL_GetCurrentWindow()) {
        SDL_SetWindowMinimumSize(w, 960, 600);
    }
    SDL_StopTextInput(); // on only while a field is edited
    SDL_SetEventFilter(eventFilter, nullptr);
    scaleFix();
    Application::getWindowSizeChangedEvent()->subscribe([] { scaleFix(); });
    Application::getRunLoopEvent()->subscribe([] { everyFrame(); });
}

bool focusVisible() { return g_keyboard; }

void setCloseGuard(std::function<bool()> guard) { g_closeGuard = std::move(guard); }

void closeWindow()
{
    g_closing = true;
    SDL_Event e{};
    e.type = SDL_QUIT;
    SDL_PushEvent(&e);
}

void setEscapeHandler(std::function<void()> f) { g_escape = std::move(f); }

bool dialogOpen() { return !g_dialogs.empty(); }

bool hovered(brls::View* v)
{
    // By geometry, in the top activity only (a dialog covers the window).
    return g_mouseIn && v && v->getFrame().pointInside(g_mouse) && inside(v, topRoot());
}

void beginFrame(brls::View* root)
{
    if (root != topRoot()) {
        return;
    }
    brls::View* hit = g_mouseIn ? deepest(root, g_mouse) : nullptr;
    // O2N_GUI_LAYOUT=1: the frames under the pointer, for layout checks.
    static const bool debug = std::getenv("O2N_GUI_LAYOUT") != nullptr;
    static brls::View* lastHit = nullptr; // compared only
    if (debug && hit != lastHit) {
        for (brls::View* v = hit; v; v = v->getParent()) {
            brls::Rect f = v->getFrame();
            brls::Logger::info("layout {} {:.0f},{:.0f} {:.0f}x{:.0f}", v->describe(), f.getMinX(),
                               f.getMinY(), f.getWidth(), f.getHeight());
        }
    }
    lastHit = hit;
    // Cursor: text over a field, a hand over what can be pressed.
    int want    = 0;
    Tipped* tip = nullptr;
    for (brls::View* v = hit; v; v = v->getParent()) {
        if (!tip) {
            auto t = dynamic_cast<Tipped*>(v);
            if (t && !t->tip.empty()) {
                tip = t;
            }
        }
        if (want == 0) {
            if (auto f = dynamic_cast<TextField*>(v)) {
                want = f->getAlpha() > 0.99f ? 2 : 0;
                if (want) {
                    continue;
                }
            }
            if (auto p = dynamic_cast<Pressable*>(v)) {
                want = p->isEnabled() ? 1 : 0;
            }
        }
    }
    if (want != g_cursor) {
        g_cursor = want;
        if (g_cursors[want]) {
            SDL_SetCursor(g_cursors[want]);
        }
    }
    if (tip != g_tipFor) {
        g_tipFor   = tip;
        g_tipSince = now();
    }
}

void drawFocusRing(NVGcontext* vg, float x, float y, float w, float h, float radius)
{
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x - 3, y - 3, w + 6, h + 6, radius + 3);
    nvgStrokeColor(vg, color::alpha(color::accent(), 0.9f));
    nvgStrokeWidth(vg, 2);
    nvgStroke(vg);
}

void drawOverlay(NVGcontext* vg, brls::View* root)
{
    if (!g_tipFor || root != topRoot() || now() - g_tipSince < 0.6) {
        return;
    }
    const std::string& s = g_tipFor->tip;
    nvgFontFaceId(vg, g_regular);
    nvgFontSize(vg, size::caption);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
    float maxW = 520;
    float b[4];
    nvgTextBoxBounds(vg, 0, 0, maxW, s.c_str(), nullptr, b);
    float w = b[2] - b[0] + 20, h = b[3] - b[1] + 12;
    float x = g_mouse.x + 12, y = g_mouse.y + 20;
    float W = Application::contentWidth, H = Application::contentHeight;
    if (x + w > W - 8) {
        x = W - 8 - w;
    }
    if (y + h > H - 8) {
        y = g_mouse.y - h - 8;
    }
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, 6);
    nvgFillColor(vg, nvgRGB(44, 53, 59));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGB(62, 73, 80));
    nvgStrokeWidth(vg, 1);
    nvgStroke(vg);
    nvgFillColor(vg, color::text());
    nvgTextBox(vg, x + 10, y + 6, maxW, s.c_str(), nullptr);
}

// --- text -------------------------------------------------------------------

int fontId(Face f) { return face(f); }

void drawGlyph(NVGcontext* vg, uint32_t c, float cx, float cy, float sz, NVGcolor col)
{
    char buf[8] = {};
    if (c < 0x10000) {
        buf[0] = (char)(0xe0 | (c >> 12));
        buf[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        buf[2] = (char)(0x80 | (c & 0x3f));
    } else {
        buf[0] = (char)(0xf0 | (c >> 18));
        buf[1] = (char)(0x80 | ((c >> 12) & 0x3f));
        buf[2] = (char)(0x80 | ((c >> 6) & 0x3f));
        buf[3] = (char)(0x80 | (c & 0x3f));
    }
    nvgFontFaceId(vg, g_icons);
    nvgFontSize(vg, sz);
    nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    nvgFillColor(vg, col);
    nvgText(vg, cx, cy, buf, nullptr);
}

Text::Text(const std::string& value, float size, NVGcolor c, Face f)
{
    setText(value);
    setFontSize(size);
    setTextColor(c);
    setLineHeight(1.45f);
    setAutoAnimate(false);
    setFace(f);
}

void Text::setFace(Face f)
{
    font = face(f);
    invalidate();
}

Text* text(const std::string& value, float size, NVGcolor c, Face f)
{
    return new Text(value, size, c, f);
}

Text* pageTitle(const std::string& value)
{
    return text(value, size::title, color::text(), Face::SemiBold);
}

Text* heading(const std::string& value)
{
    return text(value, size::lead, color::text(), Face::SemiBold);
}

Text* body(const std::string& value)
{
    auto t = text(value, size::body, color::text2());
    t->setIsWrapping(true);
    return t;
}

Text* caption(const std::string& value)
{
    return text(value, size::caption, color::text3());
}

std::string homeShort(const std::string& path)
{
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    if (home && *home) {
        std::string h = home;
        while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) {
            h.pop_back();
        }
        if (path.compare(0, h.size(), h) == 0 &&
            (path.size() == h.size() || path[h.size()] == '/' || path[h.size()] == '\\')) {
            return "~" + path.substr(h.size());
        }
    }
    return path;
}

namespace
{
std::vector<size_t> codepoints(const std::string& s)
{
    std::vector<size_t> at;
    for (size_t i = 0; i < s.size(); i++) {
        if ((s[i] & 0xc0) != 0x80) {
            at.push_back(i);
        }
    }
    return at;
}

float advance(NVGcontext* vg, const std::string& s)
{
    return nvgTextBounds(vg, 0, 0, s.c_str(), nullptr, nullptr);
}

// The middle cut to fit `width`, the end (the file's name) kept longer.
std::string fitMiddle(NVGcontext* vg, const std::string& s, float width)
{
    if (advance(vg, s) <= width) {
        return s;
    }
    std::vector<size_t> at = codepoints(s);
    size_t n = at.size();
    auto cut = [&](size_t keep) {
        size_t tail = std::min(n, keep - keep / 3);
        size_t head = keep - tail;
        std::string a = s.substr(0, head < n ? at[head] : s.size());
        std::string b = tail ? s.substr(at[n - tail]) : "";
        return a + "…" + b;
    };
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        if (advance(vg, cut(mid)) <= width) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return cut(lo);
}

// The start of `s` that fits, with "…" at the end.
std::string fitEnd(NVGcontext* vg, const std::string& s, float width)
{
    if (advance(vg, s) <= width) {
        return s;
    }
    std::vector<size_t> at = codepoints(s); // where each character starts
    size_t n = at.size();
    // The first `keep` characters and "…".
    auto cut = [&](size_t keep) { return s.substr(0, keep < n ? at[keep] : s.size()) + "…"; };
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        if (advance(vg, cut(mid)) <= width) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return cut(lo);
}
} // namespace

PathText::PathText(const std::string& p, float sz, NVGcolor c)
    : fontSize(sz)
    , textColor(c)
{
    setHeight(std::ceil(sz * 1.45f));
    setGrow(1);
    setShrink(1);
    setMinWidth(0);
    setPath(p);
}

void PathText::setPath(const std::string& p)
{
    path = p;
    tip  = p;
}

void PathText::setColor(NVGcolor c) { textColor = c; }

void PathText::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
                    brls::FrameContext*)
{
    nvgFontFaceId(vg, g_regular);
    nvgFontSize(vg, fontSize);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    std::string s = fitMiddle(vg, homeShort(path), width);
    nvgFillColor(vg, a(textColor));
    nvgText(vg, x, y + height / 2, s.c_str(), nullptr);
}

Icon::Icon(uint32_t cp, float sz, NVGcolor c)
    : codepoint(cp)
    , iconSize(sz)
    , iconColor(c)
{
    setWidth(sz);
    setHeight(sz);
    setShrink(0);
}

void Icon::setIcon(uint32_t cp, NVGcolor c)
{
    codepoint = cp;
    iconColor = c;
}

void Icon::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
                brls::FrameContext*)
{
    drawGlyph(vg, codepoint, x + width / 2, y + height / 2, iconSize, a(iconColor));
}

// --- controls -----------------------------------------------------------------

Pressable::Pressable(std::function<void()> f)
    : onClick(std::move(f))
{
    g_live.insert(this);
    setFocusable(true);
    setHideHighlight(true);
    setHideClickAnimation(true);
    addGestureRecognizer(new brls::TapGestureRecognizer(
        [this](brls::TapGestureStatus s, brls::Sound* sound) {
            *sound = brls::SOUND_NONE;
            pressed = enabled && (s.state == brls::GestureState::UNSURE ||
                                  s.state == brls::GestureState::START ||
                                  s.state == brls::GestureState::STAY);
            if (s.state == brls::GestureState::END && enabled) {
                // After the gesture: the click may rebuild the page.
                Pressable* self = this;
                brls::sync([self] {
                    if (g_live.count(self)) {
                        self->click();
                    }
                });
            }
        }));
    // O2N_UI_SCRIPT's "press a" (and a controller's A, which is not
    // supported: no focus ring shows for it); hidden, as the window shows
    // no button hints. Keyboard keys never get here: the event filter
    // handles them.
    registerAction(
        "", brls::BUTTON_A,
        [this](brls::View*) {
            Pressable* self = this;
            brls::sync([self] {
                if (g_live.count(self) && self->isEnabled()) {
                    self->click();
                }
            });
            return true;
        },
        true);
}

Pressable::~Pressable() { g_live.erase(this); }

void Pressable::setEnabled(bool on)
{
    enabled = on;
    setAlpha(on ? 1.0f : 0.4f);
    if (!on) {
        pressed = false;
    }
}

void Pressable::hold(double seconds) { heldUntil = now() + seconds; }

void Pressable::click()
{
    if (!enabled || !onClick || now() < heldUntil) {
        return;
    }
    auto f = onClick; // the view may go away while it runs
    f();
}

Button::Button(const std::string& text_, Kind k, std::function<void()> f)
    : Pressable(std::move(f))
    , kind(k)
{
    setAxis(brls::Axis::ROW);
    setAlignItems(brls::AlignItems::CENTER);
    setJustifyContent(brls::JustifyContent::CENTER);
    setShrink(0);
    setHeight(CONTROL_HEIGHT);
    setPadding(0, BUTTON_PAD, 0, BUTTON_PAD);
    label = text(text_, size::body, color::text(), Face::SemiBold);
    label->setSingleLine(true);
    addView(label);
    fit();
    restyle();
}

void Button::fit()
{
    if (!fixed) {
        return;
    }
    NVGcontext* vg = Application::getNVGContext();
    float w        = 0;
    if (vg && g_semi >= 0) {
        nvgSave(vg);
        nvgFontFaceId(vg, g_semi);
        nvgFontSize(vg, size::body);
        w = advance(vg, label->getFullText());
        nvgRestore(vg);
    }
    setWidth(w > BUTTON_WIDTH - 2 * BUTTON_PAD ? BUTTON_WIDTH_WIDE : BUTTON_WIDTH);
}

// Colours only: the size stays (a primary button is as wide as before).
void Button::restyle()
{
    NVGcolor c = color::text();
    switch (kind) {
    case Kind::Primary:
        c = color::onAccent();
        break;
    case Kind::Ghost:
        c = selected ? color::text() : color::text2();
        break;
    case Kind::Danger:
        c = color::bad();
        break;
    default:
        break;
    }
    label->setTextColor(enabled ? c : color::text3());
}

void Button::setEnabled(bool on)
{
    enabled = on;
    if (!on) {
        pressed = false;
    }
    restyle();
}

void Button::setLabel(const std::string& t)
{
    label->setText(t);
    fit();
}

void Button::setKind(Kind k)
{
    kind = k;
    restyle();
}

void Button::setSelected(bool on)
{
    selected = on;
    restyle();
}

void Button::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
                  brls::FrameContext* ctx)
{
    bool hov = enabled && hovered(this);
    NVGcolor bg     = nvgRGBA(0, 0, 0, 0);
    NVGcolor border = nvgRGBA(0, 0, 0, 0);
    switch (kind) {
    case Kind::Primary:
        bg = hov ? color::accentHover() : color::accent();
        if (pressed) {
            bg = color::accent();
        }
        break;
    case Kind::Secondary:
        bg     = hov ? nvgRGB(48, 58, 64) : color::field();
        border = hov ? nvgRGB(62, 73, 80) : color::line();
        break;
    case Kind::Ghost:
        if (selected) {
            bg = nvgRGB(46, 56, 62);
        } else if (hov) {
            bg = color::field();
        }
        break;
    case Kind::Danger:
        bg     = hov ? color::alpha(color::bad(), 0.14f) : color::field();
        border = color::alpha(color::bad(), 0.45f);
        break;
    }
    if (pressed && kind != Kind::Primary) {
        bg = nvgRGB(50, 60, 66);
    }
    if (!enabled && kind != Kind::Ghost) {
        // Waiting: the same box in the quiet colours, the label dim.
        bg     = color::field();
        border = color::line();
    }
    if (bg.a > 0) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, CONTROL_RADIUS);
        nvgFillColor(vg, a(bg));
        nvgFill(vg);
    }
    if (border.a > 0) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x + 0.5f, y + 0.5f, width - 1, height - 1, CONTROL_RADIUS);
        nvgStrokeColor(vg, a(border));
        nvgStrokeWidth(vg, 1);
        nvgStroke(vg);
    }
    Box::draw(vg, x, y, width, height, style, ctx);
    if (isFocused() && focusVisible()) {
        drawFocusRing(vg, x, y, width, height, CONTROL_RADIUS);
    }
}

Button* button(const std::string& label, Kind kind, std::function<void()> onClick)
{
    return new Button(label, kind, std::move(onClick));
}

ButtonRow::ButtonRow(int c)
    : Box(brls::Axis::ROW)
    , cells(c)
{
    setAlignItems(brls::AlignItems::FLEX_START);
    YGNodeStyleSetFlexWrap(getYGNode(), YGWrapWrap);
    YGNodeStyleSetGap(getYGNode(), YGGutterAll, gap::s);
    setMinHeight(cells > 0 ? CONTROL_HEIGHT : 0);
}

void ButtonRow::add(brls::View* b) { addView(b); }

// The lines `cells` buttons take at `width` (each BUTTON_WIDTH, gap::s
// apart).
void ButtonRow::reserve(float width)
{
    if (cells <= 0) {
        return;
    }
    int perLine = std::max(1, (int)std::floor((width + gap::s) / (BUTTON_WIDTH + gap::s)));
    int lines   = (cells + perLine - 1) / perLine;
    setMinHeight(lines * CONTROL_HEIGHT + (lines - 1) * gap::s);
}

void ButtonRow::draw(NVGcontext* vg, float x, float y, float width, float height,
                     brls::Style style, brls::FrameContext* ctx)
{
    // Not in onLayout: a height set there lays the page out again.
    if (width != laidFor) {
        laidFor = width;
        reserve(width);
    }
    Box::draw(vg, x, y, width, height, style, ctx);
}

void enable(Button* b, bool on)
{
    if (b) {
        b->setEnabled(on);
    }
}

Check::Check(const std::string& text_, bool on, std::function<void(bool)> f)
    : checked(on)
    , onChange(std::move(f))
{
    setAxis(brls::Axis::ROW);
    setAlignItems(brls::AlignItems::CENTER);
    setAlignSelf(brls::AlignSelf::FLEX_START);
    setHeight(CONTROL_HEIGHT);
    // The box is drawn in the left padding.
    setPadding(0, gap::s, 0, CHECK_INDENT);
    auto label = text(text_, size::body, color::text());
    label->setSingleLine(true);
    addView(label);
    setOnClick([this] {
        setChecked(!checked);
        if (onChange) {
            auto g = onChange; // the view may go away while it runs
            g(checked);
        }
    });
}

void Check::setChecked(bool on) { checked = on; }

void Check::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
                 brls::FrameContext* ctx)
{
    bool hov = enabled && hovered(this);
    float bx = x + 1, by = y + std::floor((height - CHECK_SIZE) / 2);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, bx + 0.5f, by + 0.5f, CHECK_SIZE - 1, CHECK_SIZE - 1, 4);
    if (checked) {
        nvgFillColor(vg, a(hov ? color::accentHover() : color::accent()));
        nvgFill(vg);
    } else {
        nvgFillColor(vg, a(hov ? nvgRGB(48, 58, 64) : color::field()));
        nvgFill(vg);
        nvgStrokeColor(vg, a(hov ? nvgRGB(86, 98, 106) : nvgRGB(70, 82, 90)));
        nvgStrokeWidth(vg, 1);
        nvgStroke(vg);
    }
    if (checked) {
        drawGlyph(vg, glyph::TICK, bx + CHECK_SIZE / 2, by + CHECK_SIZE / 2, 16,
                  a(color::onAccent()));
    }
    Box::draw(vg, x, y, width, height, style, ctx);
    if (isFocused() && focusVisible()) {
        drawFocusRing(vg, x - 3, y + 2, width + 3, height - 4, CONTROL_RADIUS);
    }
}

Row::Row(std::function<void()> f)
    : Pressable(std::move(f))
{
    setAxis(brls::Axis::ROW);
    setAlignItems(brls::AlignItems::CENTER);
}

void Row::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
               brls::FrameContext* ctx)
{
    if (enabled && (hovered(this) || pressed)) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, CONTROL_RADIUS);
        nvgFillColor(vg, a(pressed ? nvgRGBA(255, 255, 255, 18) : color::hover()));
        nvgFill(vg);
    }
    Box::draw(vg, x, y, width, height, style, ctx);
    if (isFocused() && focusVisible()) {
        drawFocusRing(vg, x + 1, y + 1, width - 2, height - 2, CONTROL_RADIUS);
    }
}

// --- text field -----------------------------------------------------------------

TextField::TextField(const std::string& ph)
    : placeholder(ph)
{
    setFocusable(true);
    setHideHighlight(true);
    setHideClickAnimation(true);
    setHeight(CONTROL_HEIGHT);
    setGrow(1);
    setShrink(1);
    setMinWidth(0);
    addGestureRecognizer(new brls::TapGestureRecognizer(
        [this](brls::TapGestureStatus s, brls::Sound* sound) {
            *sound = brls::SOUND_NONE;
            if (s.state == brls::GestureState::END) {
                beginEdit(s.position.x);
            }
        }));
}

TextField::~TextField()
{
    if (g_editing == this) {
        g_editing = nullptr;
        SDL_StopTextInput();
    }
}

void TextField::setText(const std::string& v)
{
    if (g_editing == this) {
        return; // the user's typing wins
    }
    value = v;
    caret = value.size();
}

void TextField::setSecret(bool s) { secret = s; }
void TextField::setPlaceholder(const std::string& t) { placeholder = t; }
void TextField::onCommit(std::function<void(const std::string&)> f) { commit = std::move(f); }
void TextField::onEnter(std::function<void()> f) { enter = std::move(f); }

void TextField::setEnabled(bool on)
{
    enabled = on;
    setAlpha(on ? 1.0f : 0.4f);
    if (!on && g_editing == this) {
        endEdit(true);
    }
}

bool TextField::isEditing() const { return g_editing == this; }

void TextField::beginEdit(float clickX)
{
    if (!enabled) {
        return;
    }
    if (g_editing && g_editing != this) {
        g_editing->endEdit(true);
    }
    if (g_editing != this) {
        before    = value;
        g_editing = this;
        SDL_StartTextInput();
    }
    Application::giveFocus(this);
    selectAll = clickX < 0 && !value.empty();
    caret     = clickX < 0 ? value.size() : caretFromX(clickX);
    g_blink   = now();
}

void TextField::endEdit(bool keep)
{
    if (g_editing != this) {
        return;
    }
    g_editing = nullptr;
    SDL_StopTextInput();
    selectAll = false;
    scroll    = 0;
    if (!keep) {
        value = before;
        caret = value.size();
        return;
    }
    if (value != before && commit) {
        auto f        = commit;
        std::string v = value;
        brls::sync([f, v] { f(v); });
    }
}

std::string TextField::shown() const
{
    if (!secret) {
        return value;
    }
    std::string s;
    for (size_t i = 0; i < codepoints(value).size(); i++) {
        s += "•";
    }
    return s;
}

namespace
{
size_t prevCp(const std::string& s, size_t at)
{
    if (at == 0) {
        return 0;
    }
    at--;
    while (at > 0 && (s[at] & 0xc0) == 0x80) {
        at--;
    }
    return at;
}

size_t nextCp(const std::string& s, size_t at)
{
    if (at >= s.size()) {
        return s.size();
    }
    at++;
    while (at < s.size() && (s[at] & 0xc0) == 0x80) {
        at++;
    }
    return at;
}

// The byte offset in the shown text for a caret at byte `at` of `value`.
size_t shownOffset(const std::string& value, size_t at, bool secret)
{
    if (!secret) {
        return at;
    }
    size_t n = 0;
    for (size_t i = 0; i < at && i < value.size(); i++) {
        if ((value[i] & 0xc0) != 0x80) {
            n++;
        }
    }
    return n * 3; // "•" is three bytes
}
} // namespace

size_t TextField::caretFromX(float x)
{
    NVGcontext* vg = Application::getNVGContext();
    nvgFontFaceId(vg, g_regular);
    nvgFontSize(vg, size::body);
    std::string s = shown();
    std::vector<NVGglyphPosition> pos(s.size() + 1);
    int n     = nvgTextGlyphPositions(vg, lastX - scroll, 0, s.c_str(), nullptr, pos.data(),
                                      (int)pos.size());
    size_t cp = 0; // the codepoint index
    for (int i = 0; i < n; i++) {
        float mid = (pos[i].minx + pos[i].maxx) / 2;
        if (x > mid) {
            cp = i + 1;
        }
    }
    std::vector<size_t> at = codepoints(value);
    return cp < at.size() ? at[cp] : value.size();
}

bool TextField::handleKey(const SDL_Event& e)
{
    SDL_Keycode k = e.key.keysym.sym;
    bool cmd      = (e.key.keysym.mod & (KMOD_CTRL | KMOD_GUI)) != 0;
    bool shift    = (e.key.keysym.mod & KMOD_SHIFT) != 0;
    // Command with the arrows and Backspace: to the start or end (macOS).
    bool line     = (e.key.keysym.mod & KMOD_GUI) != 0;
    g_blink       = now();
    auto eraseAll = [this] {
        value.clear();
        caret     = 0;
        selectAll = false;
    };
    switch (k) {
    case SDLK_RETURN:
    case SDLK_KP_ENTER: {
        auto f = enter;
        endEdit(true);
        if (f) {
            brls::sync(f);
        }
        return true;
    }
    case SDLK_ESCAPE:
        endEdit(false);
        return true;
    case SDLK_TAB:
        endEdit(true);
        g_keyboard = true;
        moveFocus(shift ? -1 : 1);
        return true;
    case SDLK_BACKSPACE:
        if (selectAll) {
            eraseAll();
        } else if (line) {
            value.erase(0, caret);
            caret = 0;
        } else if (caret > 0) {
            size_t p = prevCp(value, caret);
            value.erase(p, caret - p);
            caret = p;
        }
        return true;
    case SDLK_DELETE:
        if (selectAll) {
            eraseAll();
        } else if (caret < value.size()) {
            value.erase(caret, nextCp(value, caret) - caret);
        }
        return true;
    case SDLK_LEFT:
        caret     = selectAll || line ? 0 : prevCp(value, caret);
        selectAll = false;
        return true;
    case SDLK_RIGHT:
        caret     = selectAll || line ? value.size() : nextCp(value, caret);
        selectAll = false;
        return true;
    case SDLK_HOME:
        caret     = 0;
        selectAll = false;
        return true;
    case SDLK_END:
        caret     = value.size();
        selectAll = false;
        return true;
    default:
        break;
    }
    if (cmd && k == SDLK_a) {
        selectAll = !value.empty();
    } else if (cmd && (k == SDLK_c || k == SDLK_x) && !secret) {
        SDL_SetClipboardText(value.c_str());
        if (k == SDLK_x) {
            eraseAll();
        }
    } else if (cmd && k == SDLK_v) {
        if (char* clip = SDL_GetClipboardText()) {
            std::string s;
            for (const char* p = clip; *p; p++) {
                if (*p != '\n' && *p != '\r') {
                    s += *p;
                }
            }
            SDL_free(clip);
            handleText(s.c_str());
        }
    }
    return true;
}

void TextField::handleText(const char* utf8)
{
    if (selectAll) {
        value.clear();
        caret     = 0;
        selectAll = false;
    }
    std::string s = utf8;
    value.insert(caret, s);
    caret += s.size();
    g_blink = now();
}

void TextField::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
                     brls::FrameContext*)
{
    bool editing = g_editing == this;
    bool hov     = enabled && hovered(this);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, width, height, CONTROL_RADIUS);
    nvgFillColor(vg, a(nvgRGB(17, 21, 24)));
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, width - 1, height - 1, CONTROL_RADIUS);
    nvgStrokeColor(vg, a(editing ? color::accent() : hov ? nvgRGB(70, 82, 89) : color::line()));
    nvgStrokeWidth(vg, editing ? 1.5f : 1);
    nvgStroke(vg);

    float pad = 10, inner = width - 2 * pad;
    lastX = x + pad;
    nvgSave(vg);
    nvgIntersectScissor(vg, x + pad - 2, y, inner + 4, height);
    nvgFontFaceId(vg, g_regular);
    nvgFontSize(vg, size::body);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    std::string s = shown();
    float mid     = y + height / 2;
    if (!editing && !secret && !s.empty()) {
        // Not being edited: a path as everywhere else (~, the middle cut).
        s = fitMiddle(vg, homeShort(s), inner);
        nvgFillColor(vg, a(color::text()));
        nvgText(vg, lastX, mid, s.c_str(), nullptr);
    } else if (s.empty() && !editing) {
        nvgFillColor(vg, a(color::text3()));
        nvgText(vg, lastX, mid, placeholder.c_str(), nullptr);
    } else {
        size_t so = shownOffset(value, caret, secret);
        float cx  = nvgTextBounds(vg, 0, 0, s.c_str(), s.c_str() + std::min(so, s.size()), nullptr);
        if (!editing) {
            scroll = 0;
        } else if (cx - scroll > inner) {
            scroll = cx - inner;
        } else if (cx - scroll < 0) {
            scroll = cx;
        }
        float tx = lastX - scroll;
        if (editing && selectAll) {
            float w = nvgTextBounds(vg, 0, 0, s.c_str(), nullptr, nullptr);
            nvgBeginPath(vg);
            nvgRect(vg, tx, mid - 10, w, 20);
            nvgFillColor(vg, color::alpha(color::accent(), 0.35f));
            nvgFill(vg);
        }
        nvgFillColor(vg, a(color::text()));
        nvgText(vg, tx, mid, s.c_str(), nullptr);
        if (editing && !selectAll && std::fmod(now() - g_blink, 1.0) < 0.6) {
            nvgBeginPath(vg);
            nvgRect(vg, std::round(tx + cx), mid - 9, 1.5f, 18);
            nvgFillColor(vg, color::text());
            nvgFill(vg);
        }
    }
    nvgRestore(vg);
    if (editing) {
        SDL_Rect r{ (int)x, (int)y, (int)width, (int)height };
        SDL_SetTextInputRect(&r);
    }
    if (isFocused() && focusVisible() && !editing) {
        drawFocusRing(vg, x, y, width, height, CONTROL_RADIUS);
    }
}

PathField pathField(const std::string& placeholder,
                    std::function<void(std::function<void(const std::string&)>)> pick,
                    std::function<void(const std::string&)> commit)
{
    PathField p;
    p.box   = hbox();
    p.field = new TextField(placeholder);
    p.field->onCommit(commit);
    p.box->addView(p.field);
    p.browse = button("Browse…", Kind::Secondary, [pick, commit] {
        pick([commit](const std::string& path) {
            if (!path.empty()) {
                commit(path);
            }
        });
    });
    p.browse->setMarginLeft(gap::s);
    p.box->addView(p.browse);
    return p;
}

// --- progress, choices ------------------------------------------------------------

ProgressBar::ProgressBar()
{
    setHeight(6);
    setGrow(1);
}

void ProgressBar::setFraction(float f) { fraction = f; }

void ProgressBar::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
                       brls::FrameContext*)
{
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, width, height, height / 2);
    nvgFillColor(vg, a(color::field()));
    nvgFill(vg);
    float x0 = x, w = width * std::clamp(fraction, 0.0f, 1.0f);
    if (fraction < 0) {
        // Unknown length: a piece that sweeps across.
        double t = std::fmod(now(), 1.6) / 1.6;
        w        = width * 0.28f;
        x0       = x - w + (float)t * (width + w);
        Application::setActiveEvent(true);
    }
    nvgSave(vg);
    nvgIntersectScissor(vg, x, y, width, height);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x0, y, w, height, height / 2);
    nvgFillColor(vg, a(color::accent()));
    nvgFill(vg);
    nvgRestore(vg);
}

Stack::Stack()
    : Box(brls::Axis::COLUMN)
{
    setAlignItems(brls::AlignItems::STRETCH);
}

void Stack::addPage(brls::View* v)
{
    // The first page is laid out as usual and gives the box its height;
    // the others lie over it, from its top, as wide as the box.
    if (!pages.empty()) {
        v->setPositionType(brls::PositionType::ABSOLUTE);
        v->setPositionTop(0);
        v->setPositionLeft(0);
        v->setPositionRight(0);
        v->setVisibility(brls::Visibility::INVISIBLE);
    }
    pages.push_back(v);
    addView(v);
}

void Stack::showPage(size_t i)
{
    for (size_t k = 0; k < pages.size(); k++) {
        pages[k]->setVisibility(k == i ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE);
    }
}

StatusLine::StatusLine(int n)
    : lines(std::max(1, n))
{
    setHeight(LINE_HEIGHT * lines);
    setShrink(0);
    setMinWidth(0);
}

void StatusLine::clear()
{
    value.clear();
    progress = false;
}

void StatusLine::setText(const std::string& t, NVGcolor c)
{
    // Line breaks become spaces: the text wraps by itself.
    value = t;
    for (char& ch : value) {
        if (ch == '\n') {
            ch = ' ';
        }
    }
    textColor = c;
    progress  = false;
}

void StatusLine::setProgress(float f, const std::string& t)
{
    setText(t, color::text2());
    progress = true;
    fraction = f;
}

void StatusLine::draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
                      brls::FrameContext*)
{
    float tx = x;
    if (progress) {
        // The bar first, at most a third of the first line; the text after
        // it on that line.
        float bw = std::min(200.0f, std::floor(width / 3));
        float bh = 6;
        float by = y + std::floor((LINE_HEIGHT - bh) / 2);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, by, bw, bh, bh / 2);
        nvgFillColor(vg, a(color::field()));
        nvgFill(vg);
        float x0 = x, w = bw * std::clamp(fraction, 0.0f, 1.0f);
        if (fraction < 0) {
            double t = std::fmod(now(), 1.6) / 1.6;
            w        = bw * 0.28f;
            x0       = x - w + (float)t * (bw + w);
            Application::setActiveEvent(true);
        }
        nvgSave(vg);
        nvgIntersectScissor(vg, x, by, bw, bh);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x0, by, w, bh, bh / 2);
        nvgFillColor(vg, a(color::accent()));
        nvgFill(vg);
        nvgRestore(vg);
        tx = x + bw + gap::m;
    }
    if (value.empty()) {
        tip.clear();
        return;
    }
    nvgFontFaceId(vg, g_regular);
    nvgFontSize(vg, size::body);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    nvgFillColor(vg, a(textColor));
    float room = std::max(0.0f, x + width - tx);
    // The rows the text wraps into (beside a bar, one row); the last row
    // shown takes the rest of the text, cut to fit.
    int rowsShown = progress ? 1 : lines;
    std::vector<std::string> rows;
    if (rowsShown > 1 && room > 0) {
        const char* start = value.c_str();
        const char* end   = start + value.size();
        NVGtextRow r[8];
        int n = nvgTextBreakLines(vg, start, end, room, r, std::min(rowsShown, 8));
        for (int i = 0; i < n; i++) {
            bool last = i + 1 == rowsShown;
            rows.push_back(last ? std::string(r[i].start, end) : std::string(r[i].start, r[i].end));
        }
    } else {
        rows.push_back(value);
    }
    bool cut = false;
    for (size_t i = 0; i < rows.size(); i++) {
        std::string s = rows[i];
        if (i + 1 == rows.size()) {
            s   = fitEnd(vg, rows[i], room);
            cut = s != rows[i];
        }
        nvgText(vg, tx, y + LINE_HEIGHT * (i + 0.5f), s.c_str(), nullptr);
    }
    tip = cut ? value : "";
}

Segmented::Segmented(const std::vector<std::string>& labels, int c, std::function<void(int)> f,
                     Layout layout)
    : chosen(c)
    , onChange(std::move(f))
{
    const bool stacked = layout == Layout::Stacked;
    // The frame: 3 points inside it.
    constexpr float PAD = 3;
    setAxis(stacked ? brls::Axis::COLUMN : brls::Axis::ROW);
    setAlignItems(stacked ? brls::AlignItems::STRETCH : brls::AlignItems::CENTER);
    setAlignSelf(brls::AlignSelf::FLEX_START);
    setPadding(PAD, PAD, PAD, PAD);
    // All choices one width: TAB_WIDTH, or TAB_WIDTH_WIDE when a label does
    // not fit; a label too long for that is cut short.
    float widest   = 0;
    NVGcontext* vg = Application::getNVGContext();
    if (vg && g_regular >= 0) {
        nvgSave(vg);
        nvgFontFaceId(vg, g_regular);
        nvgFontSize(vg, size::body);
        for (const auto& l : labels) {
            widest = std::max(widest, advance(vg, l));
        }
        nvgRestore(vg);
    }
    // (+2: a label measured right at the limit was still cut short.)
    float need = std::ceil(widest) + 2 * gap::m + 2;
    float tab  = need <= TAB_WIDTH ? TAB_WIDTH : TAB_WIDTH_WIDE;
    // Between choices: what is left when the row spans n columns of the
    // choice's width, gap::s apart (2 points for two choices).
    float n   = (float)std::max<size_t>(labels.size(), 1);
    float sep = n > 1 ? gap::s - 2 * PAD / (n - 1) : 0;
    if (stacked) {
        // One under the other, as wide as two buttons.
        setWidth(BUTTON_WIDTH_WIDE);
        tab = BUTTON_WIDTH_WIDE - 2 * PAD;
        sep = 2;
    }
    for (size_t i = 0; i < labels.size(); i++) {
        int idx = (int)i;
        auto b  = button(labels[i], Kind::Ghost, [this, idx] {
            if (idx != chosen) {
                setChosen(idx);
                if (onChange) {
                    onChange(idx);
                }
            }
        });
        // Inside the frame: the whole control is CONTROL_HEIGHT (a row).
        // The chosen one shows by its background, in the same weight.
        b->fixed = false;
        b->setWidth(tab);
        b->setHeight(CONTROL_HEIGHT - 2 * PAD);
        b->setMinWidth(0);
        b->setPadding(0, gap::m, 0, gap::m);
        b->label->setFace(Face::Regular);
        b->label->setShrink(1);
        b->label->setMinWidth(0);
        if (stacked) {
            b->setJustifyContent(brls::JustifyContent::FLEX_START);
        }
        if (i && stacked) {
            b->setMarginTop(sep);
        } else if (i) {
            b->setMarginLeft(sep);
        }
        addView(b);
        buttons.push_back(b);
    }
    setChosen(c);
}

// The frame inside the box, as a field's: its edges are those of the
// buttons and fields above and below.
void Segmented::draw(NVGcontext* vg, float x, float y, float width, float height,
                     brls::Style style, brls::FrameContext* ctx)
{
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, width, height, CONTROL_RADIUS + 2);
    nvgFillColor(vg, a(nvgRGB(17, 21, 24)));
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, width - 1, height - 1, CONTROL_RADIUS + 2);
    nvgStrokeColor(vg, a(color::line()));
    nvgStrokeWidth(vg, 1);
    nvgStroke(vg);
    Box::draw(vg, x, y, width, height, style, ctx);
}

void Segmented::setEnabled(bool on)
{
    for (auto* b : buttons) {
        b->setEnabled(on);
    }
}

void Segmented::setChosen(int i)
{
    chosen = i;
    for (size_t k = 0; k < buttons.size(); k++) {
        buttons[k]->setSelected((int)k == i);
    }
}

// --- layout -------------------------------------------------------------------------

brls::Box* vbox()
{
    auto b = new brls::Box(brls::Axis::COLUMN);
    b->setAlignItems(brls::AlignItems::STRETCH);
    return b;
}

brls::Box* hbox()
{
    auto b = new brls::Box(brls::Axis::ROW);
    b->setAlignItems(brls::AlignItems::CENTER);
    return b;
}

brls::View* spacer()
{
    auto b = new brls::Box();
    b->setGrow(1);
    b->setShrink(1);
    b->setMinWidth(0);
    return b;
}

brls::Box* panel()
{
    auto b = vbox();
    b->setBackgroundColor(color::panel());
    b->setBorderColor(color::line());
    b->setBorderThickness(1);
    b->setCornerRadius(RADIUS);
    b->setPadding(gap::l, gap::xl, gap::l, gap::xl);
    return b;
}

brls::View* divider()
{
    auto b = new brls::Box();
    b->setHeight(1);
    b->setBackgroundColor(color::line());
    return b;
}

void add(brls::Box* box, brls::View* v, float before)
{
    if (!box->getChildren().empty() && before > 0) {
        if (box->getAxis() == brls::Axis::ROW) {
            v->setMarginLeft(before);
        } else {
            v->setMarginTop(before);
        }
    }
    box->addView(v);
}

void clear(brls::Box* box, brls::View* keep)
{
    if (inside(Application::getCurrentFocus(), box)) {
        Application::giveFocus(keep ? keep : g_parking);
    }
    if (g_editing && inside(g_editing, box)) {
        g_editing->endEdit(true);
    }
    box->clearViews(true);
    g_tipFor = nullptr;
}

namespace
{
// The side padding that keeps a page's content at most `most` wide,
// centred (the same for the header and the body, so both share one left
// edge).
float pageSide(float width, float most)
{
    return std::max((float)gap::xxl, std::floor((width - most) / 2));
}

// A page's header or body. (Yoga keeps a child at 100% width with a max
// width full width: the side padding does it instead, set before drawing
// when the width changed.)
class PageBody : public brls::Box
{
  public:
    PageBody(float top, float bottom, bool rule, float most)
        : Box(brls::Axis::COLUMN)
        , rule(rule)
        , most(most)
    {
        setAlignItems(brls::AlignItems::STRETCH);
        setPadding(top, gap::xxl, bottom, gap::xxl);
    }
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override
    {
        float s = pageSide(width, most);
        if (std::fabs(s - side) >= 1) {
            side = s;
            setPaddingLeft(s);
            setPaddingRight(s);
        }
        Box::draw(vg, x, y, width, height, style, ctx);
        if (rule) {
            // The header's lower edge, across the whole page.
            nvgBeginPath(vg);
            nvgRect(vg, x, y + height - 1, width, 1);
            nvgFillColor(vg, a(color::line()));
            nvgFill(vg);
        }
    }

  private:
    bool rule;
    float most;
    float side = gap::xxl;
};
} // namespace

namespace
{
// A page's scroller that never shows the space below its content: when a
// page gets shorter (a list after a long game page, a step list swapped for
// a notice), borealis keeps the old offset until the next wheel event.
class PageScroller : public brls::ScrollingFrame
{
  public:
    explicit PageScroller(bool stick)
        : stick(stick)
    {
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override
    {
        float most = std::max(0.0f, getContentHeight() - getScrollingAreaHeight());
        // A log follows its new lines while it is read at its end (a
        // scroll up by hand stops that until the end is reached again).
        bool grew = most > lastMost + 0.5f;
        if (getContentOffsetY() > most + 0.5f || (stick && atEnd && grew)) {
            setContentOffsetY(most, false);
        }
        lastMost = most;
        atEnd    = getContentOffsetY() >= most - 4;
        brls::ScrollingFrame::draw(vg, x, y, width, height, style, ctx);
    }

  private:
    bool stick;
    bool atEnd     = true;
    float lastMost = -1;
};
} // namespace

Page page(bool stickToEnd)
{
    auto root = vbox();
    root->setGrow(1);
    root->setAlignSelf(brls::AlignSelf::STRETCH);
    auto head = new PageBody(gap::xl, gap::l, true, PAGE_MAX_WIDTH);
    head->setShrink(0);
    root->addView(head);
    auto sf = new PageScroller(stickToEnd);
    sf->setScrollingBehavior(brls::ScrollingBehavior::NATURAL);
    sf->setGrow(1);
    sf->setShrink(1);
    sf->setAlignSelf(brls::AlignSelf::STRETCH);
    sf->setFocusable(false);
    auto col = new PageBody(gap::xl, 48, false, PAGE_MAX_WIDTH);
    sf->setContentView(col);
    root->addView(sf);
    return { root, head, col, sf };
}

PageHead pageHead(brls::Box* header, const std::string& title, bool withMeta,
                  std::function<void()> back, const std::string& backTip)
{
    PageHead h{};
    auto row = hbox();
    // As tall as a button, so actions never change the header's height.
    row->setHeight(CONTROL_HEIGHT);
    if (back) {
        auto b = new Row(std::move(back));
        b->setWidth(CONTROL_HEIGHT);
        b->setHeight(CONTROL_HEIGHT);
        b->setJustifyContent(brls::JustifyContent::CENTER);
        b->setAlignItems(brls::AlignItems::CENTER);
        b->setMarginLeft(-gap::s);
        b->setMarginRight(gap::xs);
        b->tip = backTip;
        b->addView(new Icon(glyph::BACK, 20, color::text2()));
        row->addView(b);
        h.back = b;
    }
    h.title = pageTitle(title);
    h.title->setSingleLine(true);
    h.title->setShrink(1);
    row->addView(h.title);
    row->addView(spacer());
    h.actions = hbox();
    h.actions->setShrink(0);
    row->addView(h.actions);
    header->addView(row);
    if (withMeta) {
        // A space, not "": borealis lays out an empty label badly.
        h.meta = caption(" ");
        h.meta->setSingleLine(true);
        h.meta->setMarginTop(gap::xs);
        header->addView(h.meta);
    }
    return h;
}

// --- dialogs ----------------------------------------------------------------------------

namespace
{
class DialogRoot : public brls::Box
{
  public:
    DialogRoot()
        : Box(brls::Axis::COLUMN)
    {
        setJustifyContent(brls::JustifyContent::CENTER);
        setAlignItems(brls::AlignItems::CENTER);
        setWidthPercentage(100);
        setHeightPercentage(100);
        setBackgroundColor(nvgRGBA(5, 8, 10, 150));
    }
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override
    {
        beginFrame(this);
        Box::draw(vg, x, y, width, height, style, ctx);
        drawOverlay(vg, this);
    }
};

class DialogActivity : public brls::Activity
{
  public:
    using brls::Activity::Activity;
    bool isTranslucent() override { return true; }
};

// 0: Cancel, 1: yes, 2: the other answer of choose().
void closeDialogWith(int answer)
{
    if (g_dialogs.empty()) {
        return;
    }
    Dialog d = g_dialogs.back();
    if (d.collect) {
        d.collect();
    }
    g_dialogs.pop_back();
    if (g_editing && inside(g_editing, topRoot())) {
        g_editing->endEdit(false);
    }
    Application::popActivity(brls::TransitionAnimation::NONE, [d, answer] {
        const std::function<void()>& f = answer == 1 ? d.yes : answer == 2 ? d.other : d.no;
        if (f) {
            f();
        }
    });
}

void closeDialog(bool yes)
{
    closeDialogWith(yes ? 1 : 0);
}

void openDialog(const std::string& title, const std::string& message, brls::View* extra,
                const std::string& yes, Kind yesKind, const std::string& no, Dialog d,
                const std::string& other = "", float width = 0)
{
    auto root = new DialogRoot();
    auto box  = vbox();
    // Three buttons need the room of three.
    box->setWidth(width > 0       ? width
                  : other.empty() ? 460
                                  : 3 * BUTTON_WIDTH + 2 * gap::s + 2 * gap::xl);
    box->setBackgroundColor(color::panel());
    box->setBorderColor(nvgRGB(58, 68, 74));
    box->setBorderThickness(1);
    box->setCornerRadius(10);
    box->setPadding(gap::xl, gap::xl, gap::xl, gap::xl);
    box->addView(heading(title));
    if (!message.empty()) {
        auto m = body(message);
        m->setMarginTop(gap::s);
        box->addView(m);
    }
    if (extra) {
        extra->setMarginTop(gap::l);
        box->addView(extra);
    }
    auto buttons = hbox();
    buttons->setJustifyContent(brls::JustifyContent::FLEX_END);
    buttons->setMarginTop(gap::xl);
    Button* cancel = nullptr;
    if (!no.empty()) {
        cancel = button(no, Kind::Secondary, [] { closeDialog(false); });
        buttons->addView(cancel);
    }
    if (!other.empty()) {
        auto o = button(other, Kind::Secondary, [] { closeDialogWith(2); });
        o->setMarginLeft(gap::s);
        buttons->addView(o);
    }
    auto ok = button(yes, yesKind, [] { closeDialog(true); });
    ok->setMarginLeft(gap::s);
    buttons->addView(ok);
    box->addView(buttons);
    root->addView(box);
    g_dialogs.push_back(d);
    // borealis keeps the focused view while the dialog is open and gives
    // the focus back to it: park it on a view that stays.
    if (g_parking) {
        Application::giveFocus(g_parking);
    }
    if (g_editing) {
        g_editing->endEdit(true);
    }
    Application::pushActivity(new DialogActivity(root), brls::TransitionAnimation::NONE);
    if (extra && dynamic_cast<TextField*>(extra)) {
        static_cast<TextField*>(extra)->beginEdit();
    } else {
        // A question with a risk starts on Cancel.
        Application::giveFocus(!d.enterYes && cancel ? (brls::View*)cancel : ok);
    }
}
} // namespace

void setParkingFocus(brls::View* v) { g_parking = v; }

void confirm(const std::string& title, const std::string& message, const std::string& yes,
             std::function<void()> onYes, bool danger, bool enterYes)
{
    Dialog d;
    d.yes      = std::move(onYes);
    d.enterYes = enterYes && !danger;
    openDialog(title, message, nullptr, yes, danger ? Kind::Danger : Kind::Primary, "Cancel", d);
}

void choose(const std::string& title, const std::string& message, const std::string& other,
            std::function<void()> onOther, const std::string& yes, std::function<void()> onYes)
{
    Dialog d;
    d.yes   = std::move(onYes);
    d.other = std::move(onOther);
    openDialog(title, message, nullptr, yes, Kind::Primary, "Cancel", d, other);
}

void alert(const std::string& title, const std::string& message)
{
    openDialog(title, message, nullptr, "OK", Kind::Primary, "", Dialog{});
}

void ask(const std::string& title, const std::string& message, const std::string& current,
         const std::string& ok, std::function<void(const std::string&)> done)
{
    auto field = new TextField();
    field->setText(current);
    field->setGrow(0);
    field->onEnter([] { closeDialog(true); });
    auto text = std::make_shared<std::string>(current);
    Dialog d;
    d.collect = [field, text] { *text = field->getText(); };
    d.yes     = [text, done] { done(*text); };
    openDialog(title, message, field, ok, Kind::Primary, "Cancel", d);
}

void form(const std::string& title, brls::View* content, float width, const std::string& yes,
          Kind yesKind, std::function<void()> collect, std::function<void()> onYes)
{
    Dialog d;
    d.collect  = std::move(collect);
    d.yes      = std::move(onYes);
    d.enterYes = yesKind != Kind::Danger;
    openDialog(title, "", content, yes, yesKind, "Cancel", d, "", width);
}
} // namespace o2n::desk
