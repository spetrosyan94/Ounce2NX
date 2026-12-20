// The desktop app's look and its desktop behaviour, on top of borealis.
//
// borealis was made for a console: it scales one 1280x720 layout to the
// window, turns Enter and Escape into the A and B buttons, edits text in a
// full-screen overlay and draws a focus frame on every view. This file
// gives the app what a desktop program has instead: the interface keeps
// its size and a larger window shows more, text is edited in place, the
// pointer gets hover states and a hand or text cursor, the focus ring shows
// only after keyboard navigation (Tab, arrows), and dialogs are small
// windows with their buttons at the right. None of it changes the Switch
// settings app (src/settings), which shares borealis.
#pragma once

#include <borealis.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

union SDL_Event;

namespace o2n::desk
{
// --- tokens --------------------------------------------------------------

namespace color
{
NVGcolor window(); // the window behind everything
NVGcolor panel();  // panels and the sidebar
NVGcolor field();  // text fields, secondary buttons
NVGcolor hover();  // a hovered row or button
NVGcolor line();   // borders and dividers
NVGcolor text();   // primary text
NVGcolor text2();  // secondary text
NVGcolor text3();  // hints, disabled
NVGcolor accent(); // the one next action, the current page
NVGcolor accentHover();
NVGcolor onAccent(); // text on the accent
NVGcolor ok();
NVGcolor warn();
NVGcolor bad();
NVGcolor alpha(NVGcolor c, float a);
} // namespace color

// Spacing: steps of 4.
namespace gap
{
constexpr float xs = 4, s = 8, m = 12, l = 16, xl = 24, xxl = 32;
}
// Type sizes.
namespace size
{
constexpr float caption = 12, body = 14, lead = 16, title = 22;
}
constexpr float RADIUS         = 8; // panels
constexpr float CONTROL_RADIUS = 6; // buttons, fields
// Every button, field and choice control is this tall.
constexpr float CONTROL_HEIGHT = 34;
// Every button is this wide (its label centred), so buttons line up in
// rows and columns; a label that does not fit takes two widths and the gap
// between them, so it stays on the same grid.
constexpr float BUTTON_PAD        = gap::m;
constexpr float BUTTON_WIDTH      = 192;
constexpr float BUTTON_WIDTH_WIDE = 2 * BUTTON_WIDTH + gap::s;
// Every choice in a row of options (Segmented) is this wide; a row with a
// label that does not fit has all its choices one wider size, a button's
// width. A label too long for that is cut short: a row never leaves the
// grid.
constexpr float TAB_WIDTH      = 120;
constexpr float TAB_WIDTH_WIDE = BUTTON_WIDTH;
// A text field: one choice wide (a number), or three (an address, a name),
// so its edges line up with a row of three choices above or below.
constexpr float FIELD_WIDTH_SMALL = TAB_WIDTH;
constexpr float FIELD_WIDTH       = 3 * TAB_WIDTH + 2 * gap::s;
// One line of body text.
constexpr float LINE_HEIGHT = 20;
// A tick box (Check): its square, and where its label starts.
constexpr float CHECK_SIZE   = 18;
constexpr float CHECK_INDENT = CHECK_SIZE + gap::s + 2;

// Once, after the window exists: the fonts, the window sizing, the keyboard
// and pointer handling.
void install();
// Asked when the window is to close: true holds the close (the app asks
// first, then calls closeWindow()).
void setCloseGuard(std::function<bool()> guard);
// Closes the window, past the guard.
void closeWindow();
// A dialog is open.
bool dialogOpen();
// Escape with no dialog open and no field edited (going back a level).
void setEscapeHandler(std::function<void()> f);

// The focus ring shows only after keyboard navigation (Tab, the arrows).
bool focusVisible();
// The pointer is over `v`, in the top activity (call it while drawing).
bool hovered(brls::View* v);
// Each root view (the window's, a dialog's) calls it first in its draw:
// what is under the pointer, the cursor, the tooltip.
void beginFrame(brls::View* root);
// Draws the tooltip; each root view (the window's, a dialog's) calls it
// after its children.
void drawOverlay(NVGcontext* vg, brls::View* root);
// borealis gives the focus back to the view that had it when a dialog
// closes: dialogs park it on this view first, one that is never deleted.
void setParkingFocus(brls::View* v);
// Draws the keyboard focus ring around a control.
void drawFocusRing(NVGcontext* vg, float x, float y, float w, float h, float radius);

// A view with a tooltip: the text shows when the pointer rests on it.
struct Tipped
{
    virtual ~Tipped() = default;
    std::string tip;
};

// --- text ------------------------------------------------------------------

enum class Face
{
    Regular,
    SemiBold,
    Mono,
};

// The font of a face, for drawing with nanovg.
int fontId(Face f);
// Draws a Material icon centred at (cx, cy).
void drawGlyph(NVGcontext* vg, uint32_t codepoint, float cx, float cy, float size, NVGcolor c);

class Text : public brls::Label
{
  public:
    Text(const std::string& value, float size, NVGcolor c, Face face);
    void setFace(Face face);
};

Text* text(const std::string& value, float size = size::body, NVGcolor c = color::text(),
           Face face = Face::Regular);
Text* pageTitle(const std::string& value); // 22, semibold
Text* heading(const std::string& value);   // 16, semibold
Text* body(const std::string& value);      // 14, secondary, wraps
Text* caption(const std::string& value);   // 12, tertiary

// "~/…/updates/655360/exefs": one line, the home folder as ~, the middle cut
// to fit; the whole path in a tooltip.
class PathText : public brls::View, public Tipped
{
  public:
    explicit PathText(const std::string& path = "", float size = size::body,
                      NVGcolor c = color::text2());
    void setPath(const std::string& path);
    void setColor(NVGcolor c);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    std::string path;
    float fontSize;
    NVGcolor textColor;
};
std::string homeShort(const std::string& path); // the home folder as ~

// A Material icon.
namespace glyph
{
constexpr uint32_t CHECK = 0xe86c;  // check_circle
constexpr uint32_t ERROR = 0xe000;  // error
constexpr uint32_t WARN  = 0xe002;  // warning
constexpr uint32_t TODO  = 0xe836;  // radio_button_unchecked
constexpr uint32_t NEXT  = 0xe837;  // radio_button_checked
constexpr uint32_t BUSY  = 0xe627;  // sync
constexpr uint32_t FOLDER = 0xe2c7;
constexpr uint32_t BACK  = 0xe5c4;  // arrow_back
constexpr uint32_t CHEVRON = 0xe5cc; // chevron_right
constexpr uint32_t EXPAND = 0xe5cf;  // expand_more
constexpr uint32_t COLLAPSE = 0xe5ce; // expand_less
constexpr uint32_t GAMES = 0xe338;  // videogame_asset
constexpr uint32_t SETUP = 0xe869;  // build
constexpr uint32_t CONSOLE = 0xe1e0; // usb
constexpr uint32_t ACTIVITY = 0xe896; // list
constexpr uint32_t SETTINGS = 0xe8b8; // settings
constexpr uint32_t DOWNLOAD = 0xf090; // download
constexpr uint32_t TICK = 0xe5ca;    // check
constexpr uint32_t BANG = 0xe645;    // priority_high
constexpr uint32_t REFRESH = 0xe5d5; // refresh
} // namespace glyph

class Icon : public brls::View, public Tipped
{
  public:
    Icon(uint32_t codepoint, float size, NVGcolor c);
    void setIcon(uint32_t codepoint, NVGcolor c);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    uint32_t codepoint;
    float iconSize;
    NVGcolor iconColor;
};

// --- controls ----------------------------------------------------------------

// A box that the pointer and the keyboard press: hover and pressed states,
// a hand cursor, Enter or Space while it has the keyboard focus.
class Pressable : public brls::Box, public Tipped
{
  public:
    explicit Pressable(std::function<void()> onClick = {});
    ~Pressable() override;
    void setOnClick(std::function<void()> f) { onClick = std::move(f); }
    virtual void setEnabled(bool on);
    bool isEnabled() const { return enabled; }
    bool isPressed() const { return pressed; }
    void click();
    // Ignores clicks for a moment: a button that just took another's place
    // (Stop where Start was) does not catch the second click of a double
    // click.
    void hold(double seconds);

  protected:
    bool enabled = true;
    bool pressed = false;
    std::function<void()> onClick;
    double heldUntil = 0;
};

enum class Kind
{
    Primary,   // the one next action of a screen
    Secondary, // every other action
    Ghost,     // the choices inside a Segmented only
    Danger,    // Stop
};

class Button : public Pressable
{
  public:
    // BUTTON_WIDTH by CONTROL_HEIGHT whatever its kind, state or label
    // (BUTTON_WIDTH_WIDE for a label that does not fit); the label's
    // weight stays the same.
    Button(const std::string& label, Kind kind, std::function<void()> onClick);
    void setLabel(const std::string& label);
    void setKind(Kind kind);
    // Disabled keeps its box, with a dim label.
    void setEnabled(bool on) override;
    // In a Segmented: the chosen one.
    void setSelected(bool on);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    friend class Segmented;
    void restyle();
    // The width for the label (BUTTON_WIDTH or BUTTON_WIDTH_WIDE).
    void fit();
    Text* label;
    Kind kind;
    bool selected = false;
    bool fixed    = true; // false in a Segmented: the row sets the width
};

// A row of buttons, gap::s apart, wrapping onto more lines in a narrow
// window. It keeps the height of `cells` buttons laid out at its width, so
// a button appearing or hiding never changes the lines below.
class ButtonRow : public brls::Box
{
  public:
    explicit ButtonRow(int cells = 0);
    void add(brls::View* b);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    int cells;
    float laidFor = -1;
    void reserve(float width);
};
Button* button(const std::string& label, Kind kind, std::function<void()> onClick);
// Disables (or enables) a button; null is allowed.
void enable(Button* b, bool on);

// A choice that is on or off: a box with a tick, then its label. A click,
// Enter or Space turns it over.
class Check : public Pressable
{
  public:
    Check(const std::string& label, bool on, std::function<void(bool)> onChange = {});
    void setChecked(bool on);
    bool isChecked() const { return checked; }
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    bool checked;
    std::function<void(bool)> onChange;
};

// A whole row that opens something: hover background, hand cursor.
class Row : public Pressable
{
  public:
    explicit Row(std::function<void()> onClick);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;
};

// A line of text edited in place: click it (or Enter on it) and type. Enter
// or leaving it keeps the text, Escape restores the old one. Ctrl (or
// Command) with A, C, X and V, Home, End and the arrows work as everywhere;
// Command with the arrows or Backspace goes to the start or end.
class TextField : public brls::View
{
  public:
    explicit TextField(const std::string& placeholder = "");
    ~TextField() override;
    void setText(const std::string& value);
    const std::string& getText() const { return value; }
    void setSecret(bool secret);
    void setPlaceholder(const std::string& text);
    // After Enter or leaving it, when the text changed.
    void onCommit(std::function<void(const std::string&)> f);
    // After Enter (also when the text did not change).
    void onEnter(std::function<void()> f);
    void setEnabled(bool on);
    void beginEdit(float clickX = -1);
    void endEdit(bool keep);
    bool isEditing() const;
    bool handleKey(const SDL_Event& e);
    void handleText(const char* utf8);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    std::string shown() const;
    size_t caretFromX(float x);
    std::string value, before, placeholder;
    size_t caret = 0; // byte offset
    bool selectAll = false;
    bool secret = false;
    bool enabled = true;
    float scroll = 0;
    float lastX = 0, lastW = 0;
    std::function<void(const std::string&)> commit;
    std::function<void()> enter;
};

// A path field with a Browse button beside it.
struct PathField
{
    brls::Box* box;
    TextField* field;
    Button* browse;
};
PathField pathField(const std::string& placeholder,
                    std::function<void(std::function<void(const std::string&)>)> pick,
                    std::function<void(const std::string&)> commit);

class ProgressBar : public brls::View
{
  public:
    ProgressBar();
    // 0..1; below 0 for a step of unknown length.
    void setFraction(float f);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    float fraction = 0;
};

// How a Segmented lays out its choices.
enum class Layout
{
    Row,     // side by side
    Stacked, // one under the other, as wide as two buttons
};

// Choices of which one is chosen. In a row, every choice is TAB_WIDTH or
// TAB_WIDTH_WIDE, and the row spans whole columns of that width (gap::s
// apart), so it lines up with the controls above and below.
class Segmented : public brls::Box
{
  public:
    Segmented(const std::vector<std::string>& labels, int chosen,
              std::function<void(int)> onChange, Layout layout = Layout::Row);
    void setChosen(int i);
    void setEnabled(bool on);
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    std::vector<Button*> buttons;
    int chosen;
    std::function<void(int)> onChange;
};

// --- layout -------------------------------------------------------------------

brls::Box* vbox();
brls::Box* hbox(); // items centred vertically
brls::View* spacer(); // takes the free room in a row or column
brls::Box* panel(); // a raised area with padding
brls::View* divider();
// Adds `v` to `box` after a gap (none before the first child).
void add(brls::Box* box, brls::View* v, float before = 0);
// Removes a box's children; the focus moves to `keep` first if it is
// inside (null: to the parking view, setParkingFocus).
void clear(brls::Box* box, brls::View* keep = nullptr);

// How wide a page's content gets at most, its header too: a step's icon,
// buttons and states stay near their text. A wider window gets margins, the
// same on both sides (the content stays centred), so the header's title and
// actions stay in the same place on every page.
constexpr float PAGE_MAX_WIDTH = 880;

// A page: a header that stays (title, actions) above the part that
// scrolls. Both keep the same left edge and width on every page.
struct Page
{
    brls::View* root;      // the page, for the tab to add
    brls::Box* header;     // stays at the top (fill it with pageHead)
    brls::Box* column;     // the content, scrolls
    brls::ScrollingFrame* scroller;
};
// stickToEnd: opens at the end and follows what is added there (a log).
Page page(bool stickToEnd = false);

// The header's line: an optional back button, the title, the actions at
// the right; with a meta line under it, that line keeps its height from
// the start (it fills when the page's data comes).
struct PageHead
{
    brls::View* back;   // null without one
    Text* title;
    brls::Box* actions; // add buttons here, left to right
    Text* meta;         // null without one
};
PageHead pageHead(brls::Box* header, const std::string& title, bool withMeta = false,
                  std::function<void()> back = {}, const std::string& backTip = "");

// Views on top of each other, one shown at a time. The box is as tall as
// the first one (add the tallest first), so switching between them never
// moves what is around it. The hidden ones take no clicks and no keyboard
// focus.
class Stack : public brls::Box
{
  public:
    Stack();
    void addPage(brls::View* v);
    void showPage(size_t i);

  private:
    std::vector<brls::View*> pages;
};

// One line (or `lines` lines) that says how something went: a note in a
// colour, or a progress bar with its text. It keeps its height while
// empty, so nothing below it moves when it fills. A text too long ends in
// "…" and shows whole in a tooltip.
class StatusLine : public brls::View, public Tipped
{
  public:
    explicit StatusLine(int lines = 1);
    void clear();
    void setText(const std::string& text, NVGcolor c);
    // fraction 0..1, below 0 for a step of unknown length.
    void setProgress(float fraction, const std::string& text);
    bool isEmpty() const { return value.empty() && !progress; }
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override;

  private:
    int lines;
    std::string value;
    NVGcolor textColor{};
    bool progress  = false;
    float fraction = 0;
};

// --- dialogs ----------------------------------------------------------------------

// A danger question (and one with enterYes false) starts on Cancel, and
// Enter cancels.
void confirm(const std::string& title, const std::string& message, const std::string& yes,
             std::function<void()> onYes, bool danger = false, bool enterYes = true);
// Two answers and Cancel: `yes` on the right (Enter), `other` beside it.
void choose(const std::string& title, const std::string& message, const std::string& other,
            std::function<void()> onOther, const std::string& yes, std::function<void()> onYes);
void alert(const std::string& title, const std::string& message);
// A text field in a dialog (for a value without a field of its own).
void ask(const std::string& title, const std::string& message, const std::string& current,
         const std::string& ok, std::function<void(const std::string&)> done);
// A dialog around `content` (choices to make), `width` wide; `collect`
// reads them before it closes, `onYes` after. A danger one starts on
// Cancel.
void form(const std::string& title, brls::View* content, float width, const std::string& yes,
          Kind yesKind, std::function<void()> collect, std::function<void()> onYes);
} // namespace o2n::desk
