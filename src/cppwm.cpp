#include <X11/Xatom.h>
#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xinerama.h>
#include <X11/extensions/Xrandr.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <compare>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/signalfd.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

namespace ranges = std::ranges;
namespace views = std::views;
using Tags = std::uint16_t;
using Point = std::pair<int, int>;

enum class Layout { columns, tile, monocle, floating };
enum class Direction { left, right, up, down };
enum class Action {
    terminal, launcher, logout, close, quit, grow_master, shrink_master, promote,
    previous_view, send_to_previous_view, previous_layout, toggle_bar, toggle_floating,
    toggle_fullscreen, toggle_focus_mode,
};

struct TagCommand { Tags mask; bool send = false; bool toggle = false; };
struct Cycle { int step; bool reorder = false; };
struct Navigate { Direction direction; bool swap = false; };
struct ChangeMonitor { int step; bool send = false; };
struct MasterWidth { int delta; };
struct Spawn {
    std::vector<std::string> arguments;
    bool append_monitor = false;
};
using Command = std::variant<Action, TagCommand, Cycle, Navigate, ChangeMonitor, MasterWidth, Layout, Spawn>;

struct Rule {
    std::optional<std::regex> app_class, instance, title;
    std::vector<int> tags;
    std::optional<bool> floating;
    std::optional<std::string> monitor;
};

namespace config {

constexpr unsigned mod = Mod4Mask, shift = ShiftMask, ctrl = ControlMask;
constexpr std::array tag_keys{"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"};
static_assert(!tag_keys.empty() && tag_keys.size() <= 16);
constexpr Tags all_tags = (1u << tag_keys.size()) - 1;
constexpr Tags initial_view = 1;
constexpr auto initial_layout = Layout::columns, alternate_layout = Layout::floating;
constexpr int master_count = 1, master_percent = 55, snap = 32;
constexpr bool resize_hints = true, lock_fullscreen = true, show_bar = true;
constexpr int move_button = Button1, resize_button = Button3, float_button = Button2;
constexpr int tag_button = Button1, toggle_tag_button = Button3;
constexpr unsigned retag_modifiers = mod | shift;
constexpr int border = 2, bar_height = 34, padding = 5, tag_width = 28;
static_assert(border >= 0 && border <= 65535);
constexpr auto border_normal = "#222222", border_selected = "#285577";
constexpr auto bar_background = "black", bar_foreground = "white";
constexpr auto font = "monospace:size=16";
constexpr bool show_system_status = true;
constexpr auto status_interval = std::chrono::seconds{5};
static_assert(status_interval.count() > 0);
constexpr auto status_filesystem = "/", clock_format = "%Y-%m-%d %H:%M:%S";
const Spawn launcher{{"dmenu_run", "-b"}};
const std::vector<Rule> rules;

struct Binding { const char* key; unsigned modifiers; Command command; };
const Binding keys[] = {
    {"comma", mod, ChangeMonitor{-1}}, {"period", mod, ChangeMonitor{1}},
    {"comma", mod | shift, ChangeMonitor{-1, true}},
    {"period", mod | shift, ChangeMonitor{1, true}},
    {"j", mod | ctrl, Cycle{1}}, {"k", mod | ctrl, Cycle{-1}},
    {"j", mod | ctrl | shift, Cycle{1, true}}, {"k", mod | ctrl | shift, Cycle{-1, true}},
    {"Return", mod | shift, Action::promote}, {"Return", mod, Action::terminal},
    {"d", mod, Action::launcher}, {"b", mod, Action::toggle_bar},
    {"q", mod | shift, Action::close}, {"e", mod | shift, Action::logout},
    {"XF86AudioRaiseVolume", 0, Spawn{{"pactl", "set-sink-volume", "@DEFAULT_SINK@", "+10%"}}},
    {"XF86AudioLowerVolume", 0, Spawn{{"pactl", "set-sink-volume", "@DEFAULT_SINK@", "-10%"}}},
    {"XF86AudioMute", 0, Spawn{{"pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle"}}},
    {"XF86AudioMicMute", 0, Spawn{{"pactl", "set-source-mute", "@DEFAULT_SOURCE@", "toggle"}}},
    {"Tab", mod, Action::previous_view}, {"Tab", mod | shift, Action::send_to_previous_view},
    {"i", mod, Action::grow_master}, {"d", mod | ctrl, Action::shrink_master},
    {"h", mod | ctrl, MasterWidth{-10}}, {"l", mod | ctrl, MasterWidth{10}},
    {"e", mod, Layout::columns}, {"t", mod, Layout::tile}, {"m", mod, Layout::monocle},
    {"f", mod, Action::toggle_fullscreen}, {"f", mod | ctrl, Layout::floating},
    {"space", mod, Action::toggle_focus_mode}, {"space", mod | ctrl, Action::previous_layout},
    {"space", mod | shift, Action::toggle_floating},
    {"minus", mod, TagCommand{all_tags}}, {"minus", mod | shift, TagCommand{all_tags, true}},
};

} // namespace config

struct Rect {
    int x, y, width, height;
    auto operator<=>(const Rect&) const = default;
    int right() const { return x + width; }
    int bottom() const { return y + height; }
    bool contains(int px, int py) const {
        return x <= px && px < right() && y <= py && py < bottom();
    }
    long long overlap(Rect other) const {
        return 1LL * std::max(0, std::min(right(), other.right()) - std::max(x, other.x))
                   * std::max(0, std::min(bottom(), other.bottom()) - std::max(y, other.y));
    }
    void translate(int dx, int dy) { x += dx; y += dy; }
};

using Rank = std::tuple<bool, int, int>;
std::optional<Rank> direction_rank(Direction direction, Rect from, Rect to) {
    if (direction == Direction::left || direction == Direction::up)
        std::swap(from, to);
    const bool horizontal = direction == Direction::left || direction == Direction::right;
    const int gap = horizontal ? to.x - from.right() : to.y - from.bottom();
    if (gap < 0)
        return {};
    const auto [start, extent] = horizontal ? Point{from.y, from.height} : Point{from.x, from.width};
    const auto [other, size] = horizontal ? Point{to.y, to.height} : Point{to.x, to.width};
    const bool aligned = start < other + size && other < start + extent;
    return Rank{!aligned, gap, std::abs(2 * (start - other) + extent - size)};
}

// Xlib arrays, including format-32 properties, are returned in native representation.
struct XFreeDeleter { void operator()(void* value) const { XFree(value); } };
template<class T> using XPtr = std::unique_ptr<T, XFreeDeleter>;

struct SizeHints {
    std::array<int, 2> minimum{}, base{}, maximum{}, increment{}, aspect_base{};
    std::optional<std::pair<long long, long long>> min_ratio, max_ratio;
    bool operator==(const SizeHints&) const = default;

    explicit SizeHints(const XSizeHints& h) {
        if (h.flags & PMinSize) minimum = {h.min_width, h.min_height};
        base = (h.flags & PBaseSize) ? std::array{h.base_width, h.base_height} : minimum;
        if (!(h.flags & PMinSize)) minimum = base;
        if (h.flags & PMaxSize) maximum = {h.max_width, h.max_height};
        increment = (h.flags & PResizeInc) ? std::array{h.width_inc, h.height_inc} : std::array{1, 1};
        if (h.flags & PBaseSize) aspect_base = base;
        if (h.flags & PAspect) {
            if (h.min_aspect.x > 0 && h.min_aspect.y > 0) min_ratio = {h.min_aspect.x, h.min_aspect.y};
            if (h.max_aspect.x > 0 && h.max_aspect.y > 0) max_ratio = {h.max_aspect.x, h.max_aspect.y};
        }
    }

    bool fixed() const { return minimum == maximum && minimum[0] > 0 && minimum[1] > 0; }

    int fit_axis(int axis, long long requested, int limit, bool up = false) const {
        limit = std::max(1, limit);
        if (maximum[axis] > 0) limit = std::min(limit, maximum[axis]);
        const int offset = std::clamp(base[axis], 0, limit);
        const int low = std::clamp(minimum[axis], std::max(1, offset), limit);
        const int step = std::max(1, increment[axis]);
        const auto size = static_cast<int>(std::clamp(requested, static_cast<long long>(low),
                                                    static_cast<long long>(limit)));
        const int aligned = size - (size - offset) % step;
        if ((aligned < low || (up && aligned < size)) && aligned <= limit - step)
            return aligned + step;
        return std::max(low, aligned);
    }

    Point fit(int width, int height, int limit_w, int limit_h) const {
        int w = fit_axis(0, width, limit_w), h = fit_axis(1, height, limit_h);
        const auto preferred = Point{w, h};
        const int bw = std::max(0, aspect_base[0]), bh = std::max(0, aspect_base[1]);
        // Shrink along the resize grid first, then grow the opposite axis at a minimum.
        bool grow = false;
        while (w > bw && h > bh) {
            const auto cw = w - bw, ch = h - bh;
            if (max_ratio && cw * max_ratio->second > ch * max_ratio->first) {
                const auto [x, y] = *max_ratio;
                if (grow) {
                    const int next = fit_axis(1, bh + (cw * y + x - 1) / x, limit_h, true);
                    if (next <= h) return preferred;
                    h = next;
                } else {
                    const int next = fit_axis(0, bw + ch * x / y, limit_w);
                    grow = next == w;
                    w = next;
                }
            } else if (min_ratio && cw * min_ratio->second < ch * min_ratio->first) {
                const auto [x, y] = *min_ratio;
                if (grow) {
                    const int next = fit_axis(0, bw + (ch * x + y - 1) / y, limit_w, true);
                    if (next <= w) return preferred;
                    w = next;
                } else {
                    const int next = fit_axis(1, bh + cw * y / x, limit_h);
                    grow = next == h;
                    h = next;
                }
            } else {
                break;
            }
        }
        return {w, h};
    }
};

struct Monitor;

struct Client {
    Window window;
    Monitor* monitor;
    Rect geometry, requested;
    int normal_border;
    Tags tags;
    Client* parent = nullptr;
    std::vector<Client*> dialogs;
    std::string title;
    std::optional<Rect> restore;
    std::optional<Point> drag_position; // Relative to the owner for a transient.
    std::optional<SizeHints> hints;
    std::set<unsigned long> pending_unmaps;
    bool floating = false, dialog_type = false, urgent = false;
    bool accepts_input = true, takes_focus = false;

    bool visible_on(Tags view) const { return tags & view; }
    bool visible() const;
    bool fullscreen() const { return restore.has_value(); }
    int border() const { return fullscreen() ? 0 : config::border; }
    bool fixed() const { return hints && hints->fixed(); }
    bool auto_floating() const { return parent || dialog_type || fixed(); }
    bool fullscreen_family() const {
        return fullscreen() || ranges::any_of(dialogs, &Client::fullscreen_family);
    }
    Client* owner() { return parent ? parent->owner() : this; }
    bool in_branch(const Client* ancestor) const {
        for (auto* member = this; member; member = member->parent)
            if (member == ancestor) return true;
        return false;
    }
    void translate(int dx, int dy) {
        requested.translate(dx, dy);
        geometry.translate(dx, dy);
        if (restore) restore->translate(dx, dy);
        if (drag_position && !parent) {
            drag_position->first += dx;
            drag_position->second += dy;
        }
    }
    void configure(const XConfigureRequestEvent& e) {
        if (drag_position && !parent && (e.value_mask & (CWX | CWY))) {
            requested.x = geometry.x;
            requested.y = geometry.y;
            drag_position.reset();
        }
        if (e.value_mask & CWX) requested.x = e.x;
        if (e.value_mask & CWY) requested.y = e.y;
        if (e.value_mask & CWWidth) requested.width = e.width;
        if (e.value_mask & CWHeight) requested.height = e.height;
    }
};

unsigned long color(Display* dpy, Colormap map, const char* name) {
    XColor screen{}, exact{};
    if (!XAllocNamedColor(dpy, map, name, &screen, &exact))
        throw std::runtime_error(std::string{"Cannot allocate color "} + name);
    return screen.pixel;
}

std::string byte_size(std::uint64_t bytes) {
    constexpr std::array units{"B", "kiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    std::size_t unit = 0;
    double size = static_cast<double>(bytes);
    for (; size >= 1024 && unit + 1 < units.size(); ++unit) size /= 1024;
    const int decimals = unit == 0 || size >= 100 ? 0 : size >= 10 ? 1 : 2;
    return std::format("{:.{}f}{}", size, decimals, units[unit]);
}

std::string system_status() {
    std::string status;
    const auto append = [&](std::string_view field) {
        if (!status.empty()) status += " | ";
        status += field;
    };

    std::uint64_t ram_total = 0;
    std::optional<std::uint64_t> ram_available;
    std::ifstream meminfo{"/proc/meminfo"};
    for (std::string line; std::getline(meminfo, line);) {
        if (line.starts_with("MemTotal:") || line.starts_with("MemAvailable:")) {
            std::istringstream entry{line};
            std::string key;
            if (std::uint64_t kib; entry >> key >> kib) {
                if (key == "MemTotal:") ram_total = kib;
                else ram_available = kib;
            }
        }
        if (ram_total && ram_available) break;
    }
    if (ram_total && ram_available && ram_total >= *ram_available)
        append(std::format("RAM {}/{}", byte_size((ram_total - *ram_available) * 1024),
                           byte_size(ram_total * 1024)));

    struct statvfs disk{};
    if (statvfs(config::status_filesystem, &disk) == 0)
        append(std::format("Disk {} free", byte_size(std::uint64_t{disk.f_bavail} * disk.f_frsize)));
    if (double load; getloadavg(&load, 1) == 1) append(std::format("Load {:.2f}", load));

    const auto now = std::time(nullptr);
    std::tm local{};
    char clock[128];
    if (localtime_r(&now, &local) && std::strftime(clock, sizeof(clock), config::clock_format, &local))
        append(clock);
    return status;
}

class Bar {
    struct Ink {
        Display* dpy;
        Visual* visual;
        Colormap colormap;
        XftColor value{};

        Ink(Display* display, Visual* v, Colormap map, const char* name)
            : dpy{display}, visual{v}, colormap{map} {
            if (!XftColorAllocName(dpy, visual, colormap, name, &value))
                throw std::runtime_error(std::string{"Cannot allocate bar color "} + name);
        }
        Ink(const Ink&) = delete;
        Ink& operator=(const Ink&) = delete;
        ~Ink() { XftColorFree(dpy, visual, colormap, &value); }
    };

    struct FontDeleter {
        Display* dpy;
        void operator()(XftFont* font) const { XftFontClose(dpy, font); }
    };

    Display* dpy;
    Colormap colormap;
    Visual* visual;
    Ink background, foreground;
    std::unique_ptr<XftFont, FontDeleter> font;
    std::unique_ptr<XftDraw, decltype(&XftDrawDestroy)> drawing{nullptr, XftDrawDestroy};
    Window window_;
    bool shown = config::show_bar;
    int width = 0, height_ = 0;
    Tags selected = 0, occupied = 0, urgent = 0;
    std::string symbol = "[]=", title, status;

    int text_width(std::string_view text) const {
        if (text.empty()) return 0;
        XGlyphInfo metrics{};
        XftTextExtentsUtf8(dpy, font.get(), reinterpret_cast<const FcChar8*>(text.data()),
                           static_cast<int>(text.size()), &metrics);
        return metrics.xOff;
    }
    int symbol_width() const { return text_width(symbol) + 2 * config::padding; }
    int cell_width() const {
        return std::clamp((width - symbol_width()) / static_cast<int>(config::tag_keys.size()),
                          1, config::tag_width);
    }
    int title_start() const { return config::tag_keys.size() * cell_width() + symbol_width(); }
    int status_start() const {
        return status.empty() ? width : std::max(title_start(), width - text_width(status) - 2 * config::padding);
    }
    void fill(const XftColor& ink, int x, int y, int w, int h) const {
        XftDrawRect(drawing.get(), &ink, x, y, w, h);
    }
    void text(std::string_view value, int x, const XftColor& ink) const {
        const int baseline = (height_ + font->ascent - font->descent) / 2;
        XftDrawStringUtf8(drawing.get(), &ink, font.get(), x, baseline,
                          reinterpret_cast<const FcChar8*>(value.data()), static_cast<int>(value.size()));
    }
    void field(std::string_view value, int x, int available, bool align_right = false) const {
        available -= 2 * config::padding;
        if (value.empty() || available <= 0) return;
        if (text_width(value) > available) {
            std::vector<std::size_t> boundaries{0};
            // Trim whole UTF-8 characters. Preserve the clock at the right edge.
            for (std::size_t n = 1; n < value.size(); ++n) {
                const auto edge = align_right ? value.size() - n : n;
                if ((static_cast<unsigned char>(value[edge]) & 0xc0) != 0x80) boundaries.push_back(n);
            }
            const auto slice = [value, align_right](std::size_t n) {
                return value.substr(align_right ? value.size() - n : 0, n);
            };
            const auto overflow = ranges::partition_point(boundaries, [&](std::size_t n) {
                return text_width(slice(n)) <= available;
            });
            value = slice(*std::prev(overflow));
        }
        if (align_right) x += available - text_width(value);
        if (!value.empty()) text(value, x + config::padding, foreground.value);
    }

public:
    Bar(Display* display, Window root, Rect bounds)
        : dpy{display}, colormap{DefaultColormap(dpy, DefaultScreen(dpy))},
          visual{DefaultVisual(dpy, DefaultScreen(dpy))},
          background{dpy, visual, colormap, config::bar_background},
          foreground{dpy, visual, colormap, config::bar_foreground},
          font{XftFontOpenName(dpy, DefaultScreen(dpy), config::font), FontDeleter{dpy}} {
        if (!font) throw std::runtime_error("Cannot load the bar font");
        XSetWindowAttributes attrs{};
        attrs.background_pixel = background.value.pixel;
        attrs.override_redirect = True;
        attrs.event_mask = ExposureMask | ButtonPressMask | EnterWindowMask;
        window_ = XCreateWindow(dpy, root, bounds.x, bounds.y, bounds.width, 1, 0,
                                CopyFromParent, InputOutput, nullptr,
                                CWBackPixel | CWOverrideRedirect | CWEventMask, &attrs);
        XStoreName(dpy, window_, "dwm tag bar");
        drawing.reset(XftDrawCreate(dpy, window_, visual, colormap));
        if (!drawing) {
            XDestroyWindow(dpy, window_);
            throw std::runtime_error("Cannot create the bar drawing context");
        }
        resize(bounds);
    }

    Bar(const Bar&) = delete;
    Bar& operator=(const Bar&) = delete;
    ~Bar() {
        drawing.reset();
        XDestroyWindow(dpy, window_);
    }

    Window window() const { return window_; }
    int height() const { return height_; }
    void toggle(Rect bounds) { shown = !shown; resize(bounds); }
    void resize(Rect bounds) {
        width = bounds.width;
        height_ = shown ? std::min(config::bar_height, bounds.height - 1) : 0;
        if (!height_) {
            XUnmapWindow(dpy, window_);
            return;
        }
        XMoveResizeWindow(dpy, window_, bounds.x, bounds.y, width, height_);
        XMapWindow(dpy, window_);
        draw();
    }

    void update(Tags view, Tags used, Tags attention, std::string layout, const std::string& name) {
        if (std::tie(selected, occupied, urgent, symbol, title) == std::tie(view, used, attention, layout, name))
            return;
        selected = view;
        occupied = used;
        urgent = attention;
        symbol = std::move(layout);
        title = name;
        draw();
    }

    void set_status(const std::string& value) {
        if (status == value) return;
        status = value;
        draw();
    }

    void draw() const {
        if (!height_) return;
        const int cell = cell_width();
        fill(background.value, 0, 0, width, height_);
        for (std::size_t i = 0; i < config::tag_keys.size(); ++i) {
            const Tags tag = 1u << i;
            const int x = static_cast<int>(i) * cell;
            if (selected & tag) fill(foreground.value, x, 0, cell, height_);
            const auto& ink = (selected & tag ? background : foreground).value;
            if (urgent & tag) fill(ink, x + cell / 4, 3, std::max(1, cell / 2), 2);
            const auto label = std::to_string(i + 1);
            if (const int size = text_width(label); cell >= size) text(label, x + (cell - size) / 2, ink);
            if (occupied & tag) fill(ink, x + cell / 4, height_ - 3, cell - 2 * (cell / 4), 2);
        }
        const int layout = config::tag_keys.size() * cell, name = title_start(), right = status_start();
        field(symbol, layout, std::min(symbol_width(), width - layout));
        if (name >= width) return;
        field(title, name, right - name);
        field(status, right, width - right, true);
    }

    std::optional<Command> action(const XButtonEvent& e, unsigned modifiers) const {
        if (e.y < 0 || e.y >= height_ || e.x < 0 || e.x >= width) return {};
        const auto index = static_cast<std::size_t>(e.x / cell_width());
        if (index < config::tag_keys.size()) {
            if (e.button != config::tag_button && e.button != config::toggle_tag_button) return {};
            return TagCommand{static_cast<Tags>(1u << index), bool(e.state & config::retag_modifiers),
                              e.button == config::toggle_tag_button};
        }
        if (modifiers) return {};
        if (e.x < title_start()) {
            if (e.button == Button1) return Action::previous_layout;
            if (e.button == Button3) return Layout::monocle;
        } else if (e.button == Button2) {
            return e.x < status_start() ? Action::promote : Action::terminal;
        }
        return {};
    }
};

struct Monitor {
    Atom id;
    Rect bounds;
    Bar bar;
    bool active = false;
    Tags view = config::initial_view, previous_view = view;
    Layout layout = config::initial_layout, previous_layout = config::alternate_layout;
    int master_count = config::master_count, master_percent = config::master_percent;
    std::vector<Client*> clients, history;
    Client* selected = nullptr;
    unsigned long layout_serial = 0;

    Monitor(Display* dpy, Window root, Atom name, Rect rect)
        : id{name}, bounds{rect}, bar{dpy, root, rect} {}
    Rect work_area() const {
        return {bounds.x, bounds.y + bar.height(), bounds.width, bounds.height - bar.height()};
    }
    bool floating(const Client& c) const {
        return c.fullscreen() || layout == Layout::floating || c.floating || c.auto_floating();
    }
    Client* preferred() const {
        const auto it = ranges::find_if(history, &Client::visible);
        return it == history.end() ? nullptr : *it;
    }
};

bool Client::visible() const { return visible_on(monitor->view); }

struct Drag {
    Client* client;
    unsigned button;
    int x, y;
    Rect start;
    std::optional<Rect> screen;
    bool moving() const { return button == config::move_button; }
};

struct Atoms {
    Atom protocols, delete_window, take_focus, active, timestamp, window_type, dialog_type,
         client_list, icccm_state, wm_state, fullscreen, supported, check, wm_name, utf8;
    explicit Atoms(Display* dpy)
        : protocols{XInternAtom(dpy, "WM_PROTOCOLS", False)},
          delete_window{XInternAtom(dpy, "WM_DELETE_WINDOW", False)},
          take_focus{XInternAtom(dpy, "WM_TAKE_FOCUS", False)},
          active{XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False)},
          timestamp{XInternAtom(dpy, "_DWM_TIMESTAMP", False)},
          window_type{XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False)},
          dialog_type{XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False)},
          client_list{XInternAtom(dpy, "_NET_CLIENT_LIST", False)},
          icccm_state{XInternAtom(dpy, "WM_STATE", False)},
          wm_state{XInternAtom(dpy, "_NET_WM_STATE", False)},
          fullscreen{XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False)},
          supported{XInternAtom(dpy, "_NET_SUPPORTED", False)},
          check{XInternAtom(dpy, "_NET_SUPPORTING_WM_CHECK", False)},
          wm_name{XInternAtom(dpy, "_NET_WM_NAME", False)},
          utf8{XInternAtom(dpy, "UTF8_STRING", False)} {}
};

class Keyboard {
    Display* dpy;
    Window root;
    std::map<std::pair<unsigned, unsigned>, Command> bindings;
    std::vector<unsigned> locks;

    void bind(const char* key, unsigned modifiers, const Command& command) {
        const auto code = XKeysymToKeycode(dpy, XStringToKeysym(key));
        if (!code) return;
        bindings.insert_or_assign({code, modifiers}, command);
        for (const auto lock : locks)
            XGrabKey(dpy, code, modifiers | lock, root, False, GrabModeAsync, GrabModeAsync);
    }

public:
    Keyboard(Display* display, Window window) : dpy{display}, root{window} {}

    unsigned modifiers(unsigned state) const { return state & 0xffu & ~locks.back(); }

    const Command* action(const XKeyEvent& e) const {
        const auto it = bindings.find({e.keycode, modifiers(e.state)});
        return it == bindings.end() ? nullptr : &it->second;
    }

    void refresh() {
        XUngrabKey(dpy, AnyKey, AnyModifier, root);
        bindings.clear();
        locks = {0, LockMask};
        const auto num_lock = XKeysymToKeycode(dpy, XStringToKeysym("Num_Lock"));
        const std::unique_ptr<XModifierKeymap, decltype(&XFreeModifiermap)>
            map{XGetModifierMapping(dpy), XFreeModifiermap};
        if (num_lock && map && map->max_keypermod > 0) {
            const auto width = map->max_keypermod;
            for (int slot = 0; slot < 8; ++slot) {
                if (!ranges::contains(std::span{map->modifiermap + slot * width, static_cast<std::size_t>(width)}, num_lock))
                    continue;
                const auto previous = locks;
                for (const auto mask : previous) locks.push_back(mask | (1u << slot));
            }
        }
        for (std::size_t i = 0; i < config::tag_keys.size(); ++i) {
            const Tags tag = 1u << i;
            for (bool send : {false, true})
                for (bool toggle : {false, true})
                    bind(config::tag_keys[i], config::mod | (send ? config::shift : 0)
                         | (toggle ? config::ctrl : 0), TagCommand{tag, send, toggle});
        }
        const std::pair<const char*, Direction> directions[] = {
            {"h", Direction::left}, {"Left", Direction::left}, {"j", Direction::down}, {"Down", Direction::down},
            {"k", Direction::up}, {"Up", Direction::up}, {"l", Direction::right}, {"Right", Direction::right},
        };
        for (const auto& [key, direction] : directions) {
            bind(key, config::mod, Navigate{direction});
            bind(key, config::mod | config::shift, Navigate{direction, true});
        }
        for (const auto& [key, modifiers, command] : config::keys) bind(key, modifiers, command);
    }

    void grab_buttons(Window window, bool focused = false) const {
        XUngrabButton(dpy, AnyButton, AnyModifier, window);
        // Replay an ordinary first click to the application once it has focus.
        if (!focused)
            XGrabButton(dpy, AnyButton, AnyModifier, window, False, ButtonPressMask,
                        GrabModeSync, GrabModeAsync, None, None);
        for (const auto lock : locks)
            for (const auto button : {config::move_button, config::float_button, config::resize_button})
                XGrabButton(dpy, button, config::mod | lock, window, False,
                            ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                            GrabModeAsync, GrabModeAsync, None, None);
    }
};

class WindowManager {
    Display* dpy;
    Window root;
    Atoms atoms;
    Keyboard keyboard;
    std::vector<std::unique_ptr<Monitor>> monitors;
    std::map<Window, std::unique_ptr<Client>> clients;
    std::vector<Window> mapping_order;
    std::string built_in_status;
    Monitor* active = nullptr;
    Client* highlighted = nullptr;
    Window focus_window = None;
    unsigned long normal_pixel, selected_pixel;
    std::optional<unsigned long> pending_focus;
    std::optional<int> randr;
    std::optional<Drag> drag;
    bool running = true;
    pid_t logout_prompt = -1;

    Client* client(Window window) const {
        const auto it = clients.find(window);
        return it == clients.end() ? nullptr : it->second.get();
    }

    std::optional<XWindowAttributes> attributes(Window window) const {
        XWindowAttributes attrs{};
        if (!XGetWindowAttributes(dpy, window, &attrs)) return {};
        return attrs;
    }

    std::vector<Window> children(Window window, Window* parent_out = nullptr) const {
        Window root_return, parent, *raw = nullptr;
        unsigned count = 0;
        if (!XQueryTree(dpy, window, &root_return, &parent, &raw, &count)) return {};
        const XPtr<Window> list{raw};
        if (parent_out) *parent_out = parent;
        return count ? std::vector<Window>(raw, raw + count) : std::vector<Window>{};
    }

    std::vector<unsigned long> property(Window window, Atom key, Atom type, bool single = false) const {
        std::vector<unsigned long> result;
        for (long offset = 0;;) {
            unsigned char* raw = nullptr;
            Atom actual;
            int format;
            unsigned long count, remaining;
            const auto code = XGetWindowProperty(dpy, window, key, offset, single ? 1 : 256,
                                                 False, type, &actual, &format, &count, &remaining, &raw);
            const XPtr<unsigned char> data{raw};
            if (code != Success || actual != type || format != 32 || !count) return result;
            const auto* values = reinterpret_cast<const unsigned long*>(data.get());
            result.insert(result.end(), values, values + count);
            if (single || !remaining) return result;
            offset += static_cast<long>(count);
        }
    }

    void write_property(Window window, Atom key, Atom type, std::span<const unsigned long> values) const {
        XChangeProperty(dpy, window, key, type, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(values.data()), static_cast<int>(values.size()));
    }

    void publish_clients() const { write_property(root, atoms.client_list, XA_WINDOW, mapping_order); }

    std::string text_property(Window window, Atom key) const {
        XTextProperty prop{};
        if (!XGetTextProperty(dpy, window, &prop, key)) return {};
        const XPtr<unsigned char> value{prop.value};
        if (prop.format != 8 || !prop.nitems || (key == atoms.wm_name && prop.encoding != atoms.utf8))
            return {};
        char** list = nullptr;
        int count = 0;
        const int status = Xutf8TextPropertyToTextList(dpy, &prop, &list, &count);
        const std::unique_ptr<char*, decltype(&XFreeStringList)> text{list, XFreeStringList};
        return status >= 0 && count > 0 && list[0] ? list[0] : "";
    }

    std::string title(Window window) const {
        auto name = text_property(window, atoms.wm_name);
        return name.empty() ? text_property(window, XA_WM_NAME) : name;
    }

    std::optional<SizeHints> size_hints(Window window) const {
        XSizeHints hints{};
        long supplied;
        if (XGetWMNormalHints(dpy, window, &hints, &supplied)) return SizeHints{hints};
        return {};
    }

    void update_status() {
        auto status = text_property(root, XA_WM_NAME);
        if (status.empty()) status = built_in_status;
        for (const auto& monitor : monitors) monitor->bar.set_status(status);
    }

    void update_bar(Monitor& monitor) {
        Tags used = 0, urgent = 0;
        int tiled = 0;
        for (const auto* c : monitor.clients) {
            used |= c->tags;
            if (c->urgent) urgent |= c->tags;
            if (c->visible() && !monitor.floating(*c)) ++tiled;
        }
        auto symbol = monitor.layout == Layout::columns ? "|||"
                      : monitor.layout == Layout::monocle ? "[" + std::to_string(tiled) + "]"
                      : monitor.layout == Layout::floating ? "><>" : "[]=";
        monitor.bar.update(monitor.view, used, urgent, std::move(symbol),
                           monitor.selected ? monitor.selected->title : "");
    }

    bool supports(Window window, Atom protocol) const {
        Atom* raw = nullptr;
        int count = 0;
        if (!XGetWMProtocols(dpy, window, &raw, &count)) return false;
        const XPtr<Atom> list{raw};
        return count > 0 && ranges::contains(std::span{raw, static_cast<std::size_t>(count)}, protocol);
    }

    void protocol(Window window, Atom message, Time time) const {
        XEvent event{};
        event.xclient = {.type = ClientMessage, .serial = 0, .send_event = True, .display = dpy,
                         .window = window, .message_type = atoms.protocols, .format = 32,
                         .data = {.l = {static_cast<long>(message), static_cast<long>(time)}}};
        XSendEvent(dpy, window, False, NoEventMask, &event);
    }

    void set_urgent(Client& c, bool urgent) {
        if (c.urgent == urgent) return;
        XPtr<XWMHints> hints{XGetWMHints(dpy, c.window)};
        if (!hints && urgent) hints.reset(XAllocWMHints());
        if (hints) {
            if (urgent) hints->flags |= XUrgencyHint;
            else hints->flags &= ~XUrgencyHint;
            XSetWMHints(dpy, c.window, hints.get());
        }
        c.urgent = urgent;
        update_bar(*c.monitor);
    }

    bool refresh_hints(Client& c) {
        const XPtr<XWMHints> hints{XGetWMHints(dpy, c.window)};
        const bool urgent = hints && (hints->flags & XUrgencyHint);
        if (urgent != c.urgent) {
            c.urgent = urgent;
            if (urgent && c.monitor->active && c.monitor->selected == &c) set_urgent(c, false);
            else update_bar(*c.monitor);
        }
        const bool input = !hints || !(hints->flags & InputHint) || hints->input;
        const bool take_focus = supports(c.window, atoms.take_focus);
        const bool changed = input != c.accepts_input || take_focus != c.takes_focus;
        c.accepts_input = input;
        c.takes_focus = take_focus;
        return changed;
    }

    void reset_border(Client& c, bool destroyed = false) {
        if (highlighted == &c) highlighted = nullptr;
        if (!destroyed) XSetWindowBorder(dpy, c.window, normal_pixel);
    }

    void input_focus(Client* c, Time time) {
        if (c != highlighted) {
            if (highlighted) {
                keyboard.grab_buttons(highlighted->window);
                reset_border(*highlighted);
            }
            if (c) {
                keyboard.grab_buttons(c->window, true);
                XSetWindowBorder(dpy, c->window, selected_pixel);
            }
            highlighted = c;
        }
        if (time == CurrentTime) {
            // Map and destroy events have no timestamp. Ask X for one without blocking dispatch.
            pending_focus = NextRequest(dpy);
            XChangeProperty(dpy, focus_window, atoms.timestamp, XA_ATOM, 32, PropModeReplace, nullptr, 0);
            return;
        }
        pending_focus.reset();
        if (c) set_urgent(*c, false);
        const std::array selected{c && (c->accepts_input || c->takes_focus) ? c->window : Window{None}};
        write_property(root, atoms.active, XA_WINDOW, selected);
        XSetInputFocus(dpy, c ? (c->accepts_input ? c->window : focus_window) : root, RevertToParent, time);
        if (c && c->takes_focus) protocol(c->window, atoms.take_focus, time);
    }

    void recover_focus(const XFocusChangeEvent& e) {
        const auto* selected = active->selected;
        if (!selected || pending_focus || e.mode != NotifyNormal || e.detail >= NotifyPointer
            || e.window == selected->window || e.send_event || !client(e.window)) return;
        Window current;
        int revert;
        XGetInputFocus(dpy, &current, &revert);
        // Keep focus inside an application child window, even if a stale event named a sibling.
        while (current != e.window) {
            if (current <= PointerRoot || current == root || current == selected->window || current == focus_window)
                return;
            Window parent = None;
            children(current, &parent);
            if (!parent || parent == current) return;
            current = parent;
        }
        input_focus(active->selected, CurrentTime);
    }

    void focus(Monitor& m, Client* c, Time time = CurrentTime, bool force = false) {
        if (!force && c && c == m.selected) return;
        if (c && (m.history.empty() || m.history.front() != c)) {
            std::erase(m.history, c);
            m.history.insert(m.history.begin(), c);
            // The currently focused branch belongs on top of its transient family.
            for (auto* member = c; member->parent; member = member->parent) {
                auto& siblings = member->parent->dialogs;
                std::erase(siblings, member);
                siblings.push_back(member);
            }
        }
        m.selected = c;
        update_bar(m);
        restack(m);
        if (m.active) input_focus(c, time);
    }

    void activate(Monitor& m, Client* target, Time time) {
        const bool changed = &m != active;
        active->active = false;
        active = &m;
        m.active = true;
        focus(m, target, time, changed);
    }

    static void stack_family(std::vector<Window>& stack, const Client& c) {
        for (const auto* dialog : c.dialogs | views::reverse) stack_family(stack, *dialog);
        stack.push_back(c.window);
    }

    void restack(Monitor& m) {
        std::vector<Client*> owners;
        for (auto* c : m.history | views::filter(&Client::visible))
            if (!ranges::contains(owners, c->owner())) owners.push_back(c->owner());
        std::vector<Window> stack;
        auto* selected = m.selected ? m.selected->owner() : nullptr;
        if (selected && selected->fullscreen_family() && std::erase(owners, selected))
            stack_family(stack, *selected);
        stack.push_back(m.bar.window());
        enum class Layer { floating, tiled, fullscreen };
        for (const auto layer : {Layer::floating, Layer::tiled, Layer::fullscreen})
            for (const auto* owner : owners) {
                const auto layer_of_owner = owner->fullscreen_family() ? Layer::fullscreen
                    : m.floating(*owner) ? Layer::floating : Layer::tiled;
                if (layer == layer_of_owner) stack_family(stack, *owner);
            }
        if (stack.size() > 1) XRestackWindows(dpy, stack.data(), static_cast<int>(stack.size()));
        // Ignore pointer crossings caused by our own geometry or stacking changes.
        m.layout_serial = NextRequest(dpy);
        XNoOp(dpy);
    }

    void move_resize(Window window, Rect g) const {
        XMoveResizeWindow(dpy, window, g.x, g.y, g.width, g.height);
    }

    void place(Client& c, Rect frame, Rect area, bool tiled = false) {
        frame.width = std::max(1, frame.width - 2 * c.border());
        frame.height = std::max(1, frame.height - 2 * c.border());
        if (tiled && config::resize_hints && c.hints)
            std::tie(frame.width, frame.height) = c.hints->fit(frame.width, frame.height, frame.width, frame.height);
        c.geometry = frame;
        move_resize(c.window, frame);
        for (auto* dialog : c.dialogs) place_floating(*dialog, area);
    }

    void place_floating(Client& c, Rect area) {
        if (c.fullscreen()) return place(c, c.monitor->bounds, area);
        const int border = 2 * c.border();
        const int max_w = std::max(1, area.width - border), max_h = std::max(1, area.height - border);
        int w = std::clamp(c.requested.width, 1, max_w), h = std::clamp(c.requested.height, 1, max_h);
        if (c.hints) std::tie(w, h) = c.hints->fit(w, h, max_w, max_h);
        w = std::min(w + border, area.width);
        h = std::min(h + border, area.height);
        int x = c.requested.x, y = c.requested.y;
        if (c.drag_position) {
            std::tie(x, y) = *c.drag_position;
            if (c.parent) {
                x += c.parent->geometry.x;
                y += c.parent->geometry.y;
            }
            // Keep a reachable strip when dragging a full-size tile past a work-area edge.
            const int reach_x = std::min(std::max(1, config::snap), w);
            const int reach_y = std::min(std::max(1, config::snap), h);
            x = std::clamp(x, area.x + reach_x - w, area.right() - reach_x);
            y = std::clamp(y, area.y + reach_y - h, area.bottom() - reach_y);
        } else {
            if (const auto* parent = c.parent) {
                const auto g = parent->geometry;
                const auto half_floor = [](int offset) { return offset / 2 - (offset % 2 < 0); };
                x = g.x + half_floor(g.width + 2 * parent->border() - w);
                y = g.y + half_floor(g.height + 2 * parent->border() - h);
            }
            x = std::clamp(x, area.x, area.right() - w);
            y = std::clamp(y, area.y, area.bottom() - h);
        }
        place(c, {x, y, w, h}, area);
    }

    std::vector<Client*> visible_clients(const Monitor& m) const {
        std::vector<Client*> result;
        ranges::copy(m.clients | views::filter(&Client::visible), std::back_inserter(result));
        // Clients are normally prepended. In columns, new windows go on the right.
        if (m.layout == Layout::columns) ranges::reverse(result);
        return result;
    }

    std::vector<Client*> tiled(const Monitor& m) const {
        auto result = visible_clients(m);
        std::erase_if(result, [&](const Client* c) { return m.floating(*c); });
        return result;
    }

    void tile_row(std::span<Client* const> row, Rect area) {
        int x = area.x, remaining = static_cast<int>(row.size());
        for (auto* c : row) {
            const int width = (area.right() - x + remaining - 1) / remaining;
            place(*c, {std::min(x, area.right() - 1), area.y, width, area.height}, area, true);
            x += width;
            --remaining;
        }
    }

    void tile_column(std::span<Client* const> column, Rect frame, Rect area) {
        int y = frame.y, remaining = static_cast<int>(column.size());
        for (auto* c : column) {
            const int height = (frame.bottom() - y + remaining - 1) / remaining;
            place(*c, {frame.x, std::min(y, frame.bottom() - 1), frame.width, height}, area, true);
            y += std::min(height, c->geometry.height + 2 * c->border());
            --remaining;
        }
    }

    void arrange(Monitor& m) {
        update_bar(m);
        const auto area = m.work_area();
        for (auto* c : m.clients)
            if (!c->parent && c->visible() && m.floating(*c)) place_floating(*c, area);
        const auto tiles = tiled(m);
        if (m.layout == Layout::columns) {
            tile_row(tiles, area);
        } else if (m.layout == Layout::monocle) {
            for (auto* c : tiles) place(*c, area, area, true);
        } else if (m.master_count <= 0 || std::cmp_greater_equal(m.master_count, tiles.size())) {
            tile_column(tiles, area, area);
        } else {
            const int width = std::max(1, area.width * m.master_percent / 100);
            const int x = std::min(width, area.width - 1);
            const std::span<Client* const> column{tiles};
            tile_column(column.first(m.master_count), {area.x, area.y, width, area.height}, area);
            tile_column(column.subspan(m.master_count), {area.x + x, area.y, area.width - x, area.height}, area);
        }
        restack(m);
    }

    void attach(Client& c, Monitor& m) {
        c.monitor = &m;
        m.clients.insert(m.clients.begin(), &c);
        m.history.insert(m.history.begin(), &c);
    }

    void detach(Client& c) {
        auto& m = *c.monitor;
        std::erase(m.clients, &c);
        std::erase(m.history, &c);
        if (m.selected == &c) m.selected = nullptr;
    }

    void assign_monitor(Client& c, Monitor& m) {
        if (c.monitor == &m) return;
        detach(c);
        attach(c, m);
    }

    void show(Client& c) {
        XMapWindow(dpy, c.window);
        XRemoveFromSaveSet(dpy, c.window);
    }

    void hide(Client& c, bool mapped = true) {
        // The server remaps hidden clients if the manager exits or disconnects.
        XAddToSaveSet(dpy, c.window);
        if (!mapped) return;
        c.pending_unmaps.insert(NextRequest(dpy));
        XUnmapWindow(dpy, c.window);
    }

    void relocate(Client& c, Monitor& destination, Tags tags, bool translate = true) {
        const bool visible = c.visible();
        if (translate && c.monitor != &destination)
            c.translate(destination.bounds.x - c.monitor->bounds.x, destination.bounds.y - c.monitor->bounds.y);
        assign_monitor(c, destination);
        c.tags = tags;
        if (visible && !c.visible()) hide(c);
        if (!visible && c.visible()) show(c);
    }

    void send_family(Client& c, Monitor& destination, Time time, bool translate = true) {
        auto& source = *c.monitor;
        const auto* owner = c.owner();
        if (drag && drag->client->owner() == owner) drag.reset();
        const auto members = source.clients;
        for (auto* member : members | views::reverse)
            if (member->owner() == owner) relocate(*member, destination, destination.view, translate);
        arrange(source);
        if (!source.selected) focus(source, source.preferred(), time);
        arrange(destination);
        focus(destination, &c, time);
    }

    Monitor* monitor_at(int x, int y) const {
        for (const auto& m : monitors)
            if (m->bounds.contains(x, y)) return m.get();
        return nullptr;
    }

    Monitor* monitor_for_bar(Window window) const {
        for (const auto& m : monitors)
            if (m->bar.window() == window) return m.get();
        return nullptr;
    }

    Monitor& monitor_for(Rect bounds) const {
        return **ranges::max_element(monitors, {}, [bounds](const auto& m) {
            const auto g = m->bounds;
            const auto distance = std::abs(g.x + g.width / 2 - bounds.x - bounds.width / 2)
                                + std::abs(g.y + g.height / 2 - bounds.y - bounds.height / 2);
            return std::pair{g.overlap(bounds), -distance};
        });
    }

    using ScreenList = std::vector<std::pair<Atom, Rect>>;
    ScreenList screens() const {
        if (randr) {
            int count = 0;
            const std::unique_ptr<XRRMonitorInfo, decltype(&XRRFreeMonitors)>
                list{XRRGetMonitors(dpy, root, True, &count), XRRFreeMonitors};
            ScreenList result;
            for (int i = 0; list && i < count; ++i) {
                const auto& info = list.get()[i];
                const Rect bounds{info.x, info.y, info.width, info.height};
                if (bounds.width > 0 && bounds.height > 0 &&
                    !ranges::contains(result, bounds, &ScreenList::value_type::second))
                    result.emplace_back(info.name, bounds);
            }
            if (!result.empty()) {
                ranges::stable_sort(result, {}, [](const auto& item) { return Point{item.second.x, item.second.y}; });
                return result;
            }
        }
        if (const auto attrs = attributes(root)) return {{None, {0, 0, attrs->width, attrs->height}}};
        throw std::runtime_error("Cannot read root window geometry");
    }

    void refresh_monitors() {
        const auto detected = screens();
        if (ranges::equal(detected, monitors, {}, std::identity{}, [](const auto& m) { return std::pair{m->id, m->bounds}; }))
            return;
        drag.reset();
        auto old = std::exchange(monitors, {});
        auto retained = [&detected](Atom id) { return ranges::contains(detected, id, &ScreenList::value_type::first); };
        for (const auto& [id, bounds] : detected) {
            auto match = ranges::find_if(old, [id](const auto& m) { return m->id == id; });
            if (match == old.end()) {
                // A logical monitor split or rename can change an ID in the same location.
                match = ranges::max_element(old, {}, [&](const auto& m) {
                    return retained(m->id) ? 0LL : m->bounds.overlap(bounds);
                });
                if (match != old.end() && (retained((*match)->id) || !(*match)->bounds.overlap(bounds)))
                    match = old.end();
            }
            if (match == old.end()) {
                monitors.push_back(std::make_unique<Monitor>(dpy, root, id, bounds));
                continue;
            }
            auto m = std::move(*match);
            old.erase(match);
            m->id = id;
            if (m->bounds != bounds) {
                for (auto* c : m->clients) c->translate(bounds.x - m->bounds.x, bounds.y - m->bounds.y);
                m->bounds = bounds;
                m->bar.resize(bounds);
            }
            monitors.push_back(std::move(m));
        }
        const bool lost_focus = active && ranges::any_of(old, [&](const auto& m) { return m.get() == active; });
        auto* previous = active ? active->selected : nullptr;
        for (auto& source : old) {
            auto& destination = monitor_for(source->bounds);
            const auto members = source->clients;
            for (auto* c : members | views::reverse) relocate(*c, destination, c->tags);
            if (source.get() == active) {
                active = &destination;
                active->active = true;
            }
        }
        old.clear();
        update_status();
        for (auto& m : monitors) {
            arrange(*m);
            if (!m->selected && !(m->active && lost_focus)) focus(*m, m->preferred());
        }
        if (lost_focus)
            focus(*active, previous && previous->visible() ? previous : active->preferred(), CurrentTime, true);
    }

    bool attach_parent(Client& c) {
        Window hint;
        auto* parent = XGetTransientForHint(dpy, c.window, &hint) ? client(hint) : nullptr;
        if (parent == c.parent || (parent && parent->in_branch(&c))) return false;
        if (c.parent) std::erase(c.parent->dialogs, &c);
        c.parent = parent;
        if (parent) {
            parent->dialogs.push_back(&c);
            c.drag_position.reset();
        } else if (c.drag_position) {
            c.drag_position = Point{c.geometry.x, c.geometry.y};
        }
        return true;
    }

    void transient_changed(Client& c, Time time) {
        if (!attach_parent(c)) return;
        auto& source = *c.monitor;
        auto* destination = c.parent ? c.parent->monitor : nullptr;
        if (destination) {
            const auto members = source.clients;
            for (auto* member : members | views::reverse)
                if (member->in_branch(&c)) relocate(*member, *destination, c.parent->tags);
        }
        if (drag && drag->client->in_branch(&c)) drag.reset();
        arrange(source);
        if (!source.selected || !source.selected->visible()) focus(source, source.preferred(), time);
        if (destination && destination != &source) {
            arrange(*destination);
            if (!destination->selected) focus(*destination, destination->preferred(), time);
        }
    }

    void apply_rules(Client& c) {
        if (config::rules.empty()) return;
        XClassHint hint{};
        XGetClassHint(dpy, c.window, &hint);
        const XPtr<char> app_class{hint.res_class}, instance{hint.res_name};
        const auto matches = [](const auto& pattern, const char* value) {
            return !pattern || (value && std::regex_search(value, *pattern));
        };
        Tags tags = 0;
        auto* destination = c.monitor;
        for (const auto& rule : config::rules) {
            if (!matches(rule.app_class, app_class.get()) || !matches(rule.instance, instance.get())
                || !matches(rule.title, c.title.empty() ? nullptr : c.title.c_str())) continue;
            for (const auto number : rule.tags)
                if (number >= 1 && std::cmp_less_equal(number, config::tag_keys.size())) tags |= 1u << (number - 1);
            if (rule.monitor) {
                const auto id = XInternAtom(dpy, rule.monitor->c_str(), True);
                for (auto& m : monitors)
                    if (id && m->id == id) destination = m.get();
            }
            if (rule.floating) c.floating = *rule.floating;
        }
        assign_monitor(c, *destination);
        c.tags = tags ? tags : destination->view;
    }

    void restore_geometry(Client& c, int border) {
        XSetWindowBorderWidth(dpy, c.window, border);
        if (!c.restore) return;
        c.geometry = *c.restore;
        c.restore.reset();
        move_resize(c.window, c.geometry);
    }

    void set_fullscreen(Client& c, bool enabled) {
        if (enabled == c.fullscreen()) return;
        if (drag && drag->client == &c) drag.reset();
        if (enabled) {
            c.restore = c.geometry;
            XSetWindowBorderWidth(dpy, c.window, 0);
        } else {
            restore_geometry(c, config::border);
        }
    }

    void update_fullscreen(Client& c, bool enabled) {
        if (enabled == c.fullscreen()) return;
        auto state = property(c.window, atoms.wm_state, XA_ATOM);
        std::erase(state, atoms.fullscreen);
        if (enabled) state.push_back(atoms.fullscreen);
        write_property(c.window, atoms.wm_state, XA_ATOM, state);
        set_fullscreen(c, enabled);
        if (c.visible()) arrange(*c.monitor);
    }

    Client* track(Window w, const XWindowAttributes& attrs, bool startup = false) {
        if (attrs.override_redirect || attrs.c_class != InputOutput) return nullptr;
        if (auto* existing = client(w)) return existing;
        const Rect rect{attrs.x, attrs.y, attrs.width, attrs.height};
        auto& m = startup ? monitor_for(rect) : *active;
        auto owned = std::make_unique<Client>(w, &m, rect, rect, attrs.border_width, m.view);
        auto& c = *owned;
        clients.emplace(w, std::move(owned));
        attach(c, m);
        XSetWindowBorderWidth(dpy, w, c.border());
        reset_border(c);
        mapping_order.push_back(w);
        if (!startup) publish_clients();
        const std::array<unsigned long, 2> state{NormalState, None};
        write_property(w, atoms.icccm_state, atoms.icccm_state, state);
        keyboard.grab_buttons(w);
        XSelectInput(dpy, w, EnterWindowMask | PropertyChangeMask | FocusChangeMask);
        c.title = title(w);
        c.hints = size_hints(w);
        c.dialog_type = ranges::contains(property(w, atoms.window_type, XA_ATOM), atoms.dialog_type);
        set_fullscreen(c, ranges::contains(property(w, atoms.wm_state, XA_ATOM), atoms.fullscreen));
        if (!startup) {
            attach_parent(c);
            if (c.parent) {
                c.tags = c.parent->tags;
                assign_monitor(c, *c.parent->monitor);
            } else {
                apply_rules(c);
            }
            if (!c.visible()) hide(c, false);
        }
        refresh_hints(c);
        return &c;
    }

    void scan() {
        std::vector<std::pair<Client*, bool>> adopted;
        for (const auto window : children(root)) {
            const auto attrs = attributes(window);
            if (!attrs || attrs->override_redirect || attrs->c_class != InputOutput) continue;
            const bool mapped = attrs->map_state == IsViewable;
            if (!mapped) {
                const auto state = property(window, atoms.icccm_state, atoms.icccm_state, true);
                if (state.empty() || state.front() != IconicState) continue;
            }
            if (auto* c = track(window, *attrs, true)) adopted.emplace_back(c, mapped);
        }
        publish_clients();
        // Adopt all windows before linking transients. An owner can appear later in stacking order.
        for (const auto& [c, mapped] : adopted) attach_parent(*c);
        std::vector<Client*> roots;
        for (const auto& m : monitors)
            for (auto* c : m->clients)
                if (!c->parent) roots.push_back(c);
        for (auto* c : roots) apply_rules(*c);
        for (const auto& [c, mapped] : adopted) {
            auto* owner = c->owner();
            assign_monitor(*c, *owner->monitor);
            c->tags = owner->tags;
            if (!c->visible()) hide(*c, mapped);
            else if (!mapped) XMapWindow(dpy, c->window);
        }
        for (auto& m : monitors) {
            arrange(*m);
            focus(*m, m->preferred());
        }
    }

    void unmanage(Window window, bool destroyed, unsigned long serial = 0, bool synthetic = false) {
        auto* c = client(window);
        if (!c) return;
        // Only consume real notifications matching our own XUnmapWindow requests.
        if (!destroyed && !synthetic && c->pending_unmaps.erase(serial)) return;
        auto& m = *c->monitor;
        if (drag && drag->client == c) drag.reset();
        if (!destroyed) {
            restore_geometry(*c, c->normal_border);
            XDeleteProperty(dpy, window, atoms.icccm_state);
            XDeleteProperty(dpy, window, atoms.wm_state);
            XUngrabButton(dpy, AnyButton, AnyModifier, window);
            if (!c->visible()) XRemoveFromSaveSet(dpy, window);
        }
        reset_border(*c, destroyed);
        auto* parent = c->parent;
        if (parent) std::erase(parent->dialogs, c);
        for (auto* dialog : c->dialogs) {
            dialog->parent = nullptr;
            if (dialog->drag_position) dialog->drag_position = Point{dialog->geometry.x, dialog->geometry.y};
        }
        const bool selected = m.selected == c, visible = c->visible();
        detach(*c);
        clients.erase(window);
        std::erase(mapping_order, window);
        publish_clients();
        if (!visible) return update_bar(m);
        arrange(m);
        if (selected) focus(m, parent && parent->visible() ? parent : m.preferred());
    }

    void map_request(Window window) {
        const auto attrs = attributes(window);
        if (!attrs) return;
        auto* c = track(window, *attrs);
        if (c && !c->visible()) return update_bar(*c->monitor);
        XMapWindow(dpy, window);
        if (!c) return;
        arrange(*c->monitor);
        focus(*c->monitor, c);
    }

    void configure_request(const XConfigureRequestEvent& e) {
        if (auto* c = client(e.window)) {
            if (!c->fullscreen() && c->monitor->floating(*c)) {
                c->configure(e);
                if (c->visible()) arrange(*c->monitor);
            }
            // ICCCM expects a synthetic ConfigureNotify even if a tiled client did not move.
            if (const auto attrs = attributes(e.window)) {
                XEvent reply{};
                reply.xconfigure = {.type = ConfigureNotify, .serial = 0, .send_event = True, .display = dpy,
                    .event = e.window, .window = e.window, .x = attrs->x, .y = attrs->y,
                    .width = attrs->width, .height = attrs->height, .border_width = attrs->border_width,
                    .above = None, .override_redirect = False};
                XSendEvent(dpy, e.window, False, StructureNotifyMask, &reply);
            }
        } else {
            XWindowChanges changes{e.x, e.y, e.width, e.height, e.border_width, e.above, e.detail};
            XConfigureWindow(dpy, e.window, static_cast<unsigned>(e.value_mask), &changes);
        }
    }

    void property_changed(const XPropertyEvent& e) {
        if (e.window == root) {
            if (e.atom == XA_WM_NAME) update_status();
            return;
        }
        if (e.window == focus_window) {
            if (e.atom == atoms.timestamp && !e.send_event && pending_focus == e.serial)
                input_focus(active->selected, e.time);
            return;
        }
        auto* c = client(e.window);
        if (!c) return;
        if (e.atom == XA_WM_TRANSIENT_FOR) return transient_changed(*c, e.time);
        if (e.atom == atoms.wm_name || e.atom == XA_WM_NAME) {
            c->title = title(c->window);
            if (c == c->monitor->selected) update_bar(*c->monitor);
        } else if (e.atom == XA_WM_HINTS || e.atom == atoms.protocols) {
            if (refresh_hints(*c) && c == active->selected) input_focus(c, e.time);
        } else if (e.atom == XA_WM_NORMAL_HINTS) {
            const auto hints = size_hints(c->window);
            if (hints == c->hints) return;
            c->hints = hints;
            if (c->visible()) arrange(*c->monitor);
        } else if (e.atom == atoms.window_type) {
            const bool dialog = ranges::contains(property(c->window, atoms.window_type, XA_ATOM), atoms.dialog_type);
            if (c->dialog_type == dialog) return;
            c->dialog_type = dialog;
            if (c->visible()) arrange(*c->monitor);
        }
    }

    void state_request(const XClientMessageEvent& e) {
        if (e.format != 32) return;
        auto* c = client(e.window);
        if (!c) return;
        if (e.message_type == atoms.active) {
            if (c != active->selected) set_urgent(*c, true);
        } else if (e.message_type == atoms.wm_state &&
                   (static_cast<Atom>(e.data.l[1]) == atoms.fullscreen || static_cast<Atom>(e.data.l[2]) == atoms.fullscreen)) {
            switch (e.data.l[0]) {
                case 0: update_fullscreen(*c, false); break;
                case 1: update_fullscreen(*c, true); break;
                case 2: update_fullscreen(*c, !c->fullscreen()); break;
            }
        }
    }

    void tags(TagCommand action, Time time) {
        auto& m = *active;
        if (action.send) {
            auto* c = m.selected;
            if (!c) return;
            const Tags mask = (action.toggle ? c->tags ^ action.mask : action.mask) & config::all_tags;
            if (!mask || c->tags == mask) return;
            const auto* owner = c->owner();
            for (auto* member : m.clients) {
                if (member->owner() != owner) continue;
                member->tags = mask;
                if (!member->visible()) hide(*member);
            }
            if (c->visible()) return update_bar(m);
            arrange(m);
            focus(m, m.preferred(), time);
        } else {
            const Tags mask = (action.toggle ? m.view ^ action.mask : action.mask) & config::all_tags;
            if (!mask || m.view == mask) return;
            const auto old = std::exchange(m.view, mask);
            if (!action.toggle) m.previous_view = old;
            for (auto* c : m.clients) {
                if (c->visible() && !c->visible_on(old)) show(*c);
                if (!c->visible() && c->visible_on(old)) hide(*c);
            }
            arrange(m);
            if (!m.selected || !m.selected->visible()) focus(m, m.preferred(), time);
        }
    }

    void swap_tiles(Client& a, Client& b) {
        auto& m = *a.monitor;
        std::iter_swap(ranges::find(m.clients, &a), ranges::find(m.clients, &b));
        arrange(m);
    }

    void navigate(Navigate action, Time time) {
        auto& m = *active;
        auto* selected = m.selected;
        if (m.layout == Layout::monocle || !selected || m.floating(*selected)) return;
        std::optional<Rank> best;
        Client* target = nullptr;
        for (auto* c : tiled(m)) {
            if (const auto rank = direction_rank(action.direction, selected->geometry, c->geometry);
                rank && (!best || *rank < *best)) {
                best = rank;
                target = c;
            }
        }
        if (!target) return;
        if (action.swap) swap_tiles(*selected, *target);
        else focus(m, target, time);
    }

    void cycle(Cycle action, Time time) {
        auto& m = *active;
        if (config::lock_fullscreen && m.selected && m.selected->fullscreen()) return;
        const auto candidates = action.reorder ? tiled(m) : visible_clients(m);
        if (candidates.empty()) return;
        const auto it = ranges::find(candidates, m.selected);
        if (action.reorder && (it == candidates.end() || candidates.size() < 2)) return;
        const auto n = static_cast<std::ptrdiff_t>(candidates.size());
        const auto index = it == candidates.end() ? 0 : (it - candidates.begin() + action.step + n) % n;
        if (action.reorder) swap_tiles(**it, *candidates[index]);
        else focus(m, candidates[index], time);
    }

    void change_monitor(ChangeMonitor action, Time time) {
        if (monitors.size() < 2) return;
        const auto it = ranges::find_if(monitors, [this](const auto& m) { return m.get() == active; });
        const auto n = static_cast<std::ptrdiff_t>(monitors.size());
        auto& destination = *monitors[(it - monitors.begin() + action.step + n) % n];
        if (!action.send) activate(destination, destination.preferred(), time);
        else if (active->selected) send_family(*active->selected, destination, time);
    }

    void set_layout(Layout layout) {
        if (active->layout == layout) return;
        active->previous_layout = std::exchange(active->layout, layout);
        arrange(*active);
    }

    void toggle_floating(Monitor& m) {
        if (auto* c = m.selected; c && !c->auto_floating() && !c->fullscreen()) {
            c->floating = !c->floating;
            arrange(m);
        }
    }

    pid_t launch(Spawn command) const {
        if (command.arguments.empty()) return -1;
        if (command.append_monitor) {
            int n = 0, selected = 0;
            const XPtr<XineramaScreenInfo> screens{XineramaQueryScreens(dpy, &n)};
            long long best = -1;
            for (int i = 0; screens && i < n; ++i) {
                const auto s = screens.get()[i];
                const auto area = active->bounds.overlap({s.x_org, s.y_org, s.width, s.height});
                if (area > best) { best = area; selected = i; }
            }
            command.arguments.push_back(std::to_string(selected));
        }
        std::vector<char*> argv;
        for (auto& argument : command.arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        struct SpawnAttributes {
            posix_spawnattr_t value;
            SpawnAttributes() {
                if (const int error = posix_spawnattr_init(&value))
                    throw std::system_error(error, std::generic_category(), "posix_spawnattr_init");
            }
            ~SpawnAttributes() { posix_spawnattr_destroy(&value); }
        } attributes;
        sigset_t empty;
        sigemptyset(&empty);
        posix_spawnattr_setsigmask(&attributes.value, &empty);
        posix_spawnattr_setflags(&attributes.value, POSIX_SPAWN_SETSIGMASK);
        pid_t pid;
        if (const int error = posix_spawnp(&pid, argv.front(), nullptr, &attributes.value, argv.data(), environ)) {
            std::fprintf(stderr, "Cannot launch %s: %s\n", argv.front(), std::strerror(error));
            return -1;
        }
        return pid;
    }

    void action(Action command, Time time) {
        auto& m = *active;
        auto* selected = m.selected;
        switch (command) {
            case Action::terminal: {
                const auto* terminal = std::getenv("DWM_TERMINAL");
                launch({{terminal ? terminal : "alacritty"}});
                break;
            }
            case Action::launcher: launch(config::launcher); break;
            case Action::logout:
                if (logout_prompt < 0)
                    logout_prompt = launch({{"xmessage", "-center", "-buttons", "Cancel:1,Log out:0",
                                            "-default", "Cancel", "End the DWM session?"}});
                break;
            case Action::close:
                if (!selected) break;
                if (supports(selected->window, atoms.delete_window)) protocol(selected->window, atoms.delete_window, time);
                else XKillClient(dpy, selected->window);
                break;
            case Action::quit: running = false; break;
            case Action::grow_master: case Action::shrink_master:
                m.master_count = std::max(0, m.master_count + (command == Action::grow_master ? 1 : -1));
                if (m.layout == Layout::tile) arrange(m);
                break;
            case Action::promote: {
                if (m.layout == Layout::columns) break;
                const auto tiles = tiled(m);
                if (!selected || m.floating(*selected) || tiles.size() < 2) break;
                auto* master = selected == tiles.front() ? tiles[1] : selected;
                std::erase(m.clients, master);
                m.clients.insert(m.clients.begin(), master);
                arrange(m);
                focus(m, master, time);
                break;
            }
            case Action::previous_view: tags({m.previous_view}, time); break;
            case Action::send_to_previous_view: tags({m.previous_view, true}, time); break;
            case Action::previous_layout: set_layout(m.previous_layout); break;
            case Action::toggle_bar: m.bar.toggle(m.bounds); arrange(m); break;
            case Action::toggle_floating: toggle_floating(m); break;
            case Action::toggle_fullscreen:
                if (selected) update_fullscreen(*selected, !selected->fullscreen());
                break;
            case Action::toggle_focus_mode:
                if (!selected || (config::lock_fullscreen && selected->fullscreen())) break;
                if (const auto other = ranges::find_if(m.history, [&](const auto* c) {
                    return c->visible() && m.floating(*c) != m.floating(*selected);
                }); other != m.history.end()) focus(m, *other, time);
                break;
        }
    }

    template<class... F> struct Overload : F... { using F::operator()...; };

    void execute(const Command& command, Time time) {
        std::visit(Overload{
            [&](Action a) { action(a, time); },
            [&](TagCommand a) { tags(a, time); },
            [&](Navigate a) { navigate(a, time); },
            [&](Cycle a) { cycle(a, time); },
            [&](ChangeMonitor a) { change_monitor(a, time); },
            [&](Layout a) { set_layout(a); },
            [&](const Spawn& a) { launch(a); },
            [&](MasterWidth a) {
                if (active->layout == Layout::floating) return;
                active->master_percent = std::clamp(active->master_percent + a.delta, 5, 95);
                if (active->layout == Layout::tile) arrange(*active);
            },
        }, command);
    }

    static int snap(int position, int first, int last) {
        const int edge = std::abs(position - first) <= std::abs(position - last) ? first : last;
        return std::abs(position - edge) <= config::snap ? edge : position;
    }

    bool apply_drag(const Drag& movement, int x, int y) {
        auto& c = *movement.client;
        auto& m = *c.monitor;
        const int dx = x - movement.x, dy = y - movement.y;
        const bool tiled = !m.floating(c);
        if (tiled && std::max(std::abs(dx), std::abs(dy)) <= config::snap) return false;
        auto frame = movement.start;
        if (movement.moving()) {
            const auto area = m.work_area();
            frame.x = snap(frame.x + dx, area.x, area.right() - frame.width - 2 * c.border());
            frame.y = snap(frame.y + dy, area.y, area.bottom() - frame.height - 2 * c.border());
        } else {
            if (c.fixed()) return false;
            frame.width = std::max(1, frame.width + dx);
            frame.height = std::max(1, frame.height + dy);
        }
        c.drag_position = c.parent ? Point{frame.x - c.parent->geometry.x, frame.y - c.parent->geometry.y}
                                   : Point{frame.x, frame.y};
        c.requested.width = frame.width;
        c.requested.height = frame.height;
        if (tiled) {
            c.floating = true;
            arrange(m);
        }
        if (movement.screen || !tiled) place_floating(c, movement.screen.value_or(m.work_area()));
        return true;
    }

    void button_press(const XButtonEvent& e) {
        if (auto* monitor = monitor_for_bar(e.window)) {
            if (active != monitor) activate(*monitor, monitor->preferred(), e.time);
            if (const auto command = monitor->bar.action(e, keyboard.modifiers(e.state))) execute(*command, e.time);
            return;
        }
        if (drag) return;
        auto* c = client(e.window);
        const bool shortcut = keyboard.modifiers(e.state) == config::mod &&
            (e.button == config::move_button || e.button == config::resize_button || e.button == config::float_button);
        if (c && c->visible()) activate(*c->monitor, c, e.time);
        if (!shortcut) {
            XAllowEvents(dpy, ReplayPointer, e.time);
            return;
        }
        if (!c || !c->visible()) return;
        if (e.button == config::float_button) return toggle_floating(*c->monitor);
        if (c->fullscreen()) return;
        drag = Drag{c, e.button, e.x_root, e.y_root, c->geometry, {}};
        if (monitors.size() > 1 && !c->parent)
            if (const auto attrs = attributes(root)) drag->screen = Rect{0, 0, attrs->width, attrs->height};
    }

    void finish_drag(const XButtonEvent& e) {
        if (!drag || drag->button != e.button) return;
        auto movement = *std::exchange(drag, {});
        auto& c = *movement.client;
        if (!c.visible() || !movement.screen) return;
        if (e.x_root == movement.x && e.y_root == movement.y && c.geometry == movement.start) return;
        if (!apply_drag(movement, e.x_root, e.y_root)) return;
        auto& source = *c.monitor;
        auto frame = c.geometry;
        frame.width += 2 * c.border();
        frame.height += 2 * c.border();
        // Keep ownership on overlap ties, including gaps between logical monitors.
        const auto& destination = *ranges::max_element(monitors, {}, [&](const auto& m) {
            return std::pair{m->bounds.overlap(frame), m.get() == &source};
        });
        if (destination.get() == &source) return arrange(source);
        if (!c.auto_floating()) c.floating = true;
        send_family(c, *destination, e.time, false);
        movement.screen.reset();
        if (movement.moving()) apply_drag(movement, e.x_root, e.y_root);
        activate(*destination, &c, e.time);
    }

    void motion(const XMotionEvent& e) {
        if (drag && drag->client->visible()) {
            apply_drag(*drag, e.x_root, e.y_root);
        } else if (!drag && e.window == root && monitors.size() > 1) {
            auto* hovered = client(e.subwindow);
            auto* m = hovered ? hovered->monitor : monitor_at(e.x_root, e.y_root);
            if (m && m != active) activate(*m, hovered ? hovered : m->preferred(), e.time);
        }
    }

    void enter(const XCrossingEvent& e) {
        if (drag || e.mode != NotifyNormal || e.detail == NotifyInferior) return;
        if (auto* c = client(e.window)) {
            if (e.serial >= c->monitor->layout_serial && c->visible()) activate(*c->monitor, c, e.time);
        } else if (auto* m = monitor_for_bar(e.window)) {
            if (e.serial >= m->layout_serial && m != active) activate(*m, m->preferred(), e.time);
        }
    }

    void dispatch(XEvent& e) {
        if (randr && (e.type == *randr + RRScreenChangeNotify || e.type == *randr + RRNotify)) {
            if (e.type == *randr + RRScreenChangeNotify) XRRUpdateConfiguration(&e);
            return refresh_monitors();
        }
        switch (e.type) {
            case ClientMessage: state_request(e.xclient); break;
            case KeyPress:
                if (const auto* command = keyboard.action(e.xkey)) execute(*command, e.xkey.time);
                break;
            case ButtonPress: button_press(e.xbutton); break;
            case ButtonRelease: finish_drag(e.xbutton); break;
            case MotionNotify: motion(e.xmotion); break;
            case EnterNotify: enter(e.xcrossing); break;
            case FocusIn: recover_focus(e.xfocus); break;
            case Expose:
                if (auto* m = monitor_for_bar(e.xexpose.window)) m->bar.draw();
                break;
            case MappingNotify:
                if (e.xmapping.request == MappingPointer) break;
                XRefreshKeyboardMapping(&e.xmapping);
                keyboard.refresh();
                for (const auto& c : clients | views::values)
                    keyboard.grab_buttons(c->window, c.get() == active->selected);
                break;
            case PropertyNotify: property_changed(e.xproperty); break;
            case MapRequest: map_request(e.xmaprequest.window); break;
            case UnmapNotify: unmanage(e.xunmap.window, false, e.xunmap.serial, e.xunmap.send_event); break;
            case DestroyNotify: unmanage(e.xdestroywindow.window, true); break;
            case ConfigureRequest: configure_request(e.xconfigurerequest); break;
            case ConfigureNotify:
                if (e.xconfigure.window == root) refresh_monitors();
                break;
        }
    }

    void children_exited() {
        int status;
        for (pid_t pid; (pid = waitpid(-1, &status, WNOHANG)) > 0;) {
            if (pid != logout_prompt) continue;
            logout_prompt = -1;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) running = false;
        }
    }

public:
    explicit WindowManager(Display* display)
        : dpy{display}, root{DefaultRootWindow(dpy)}, atoms{dpy}, keyboard{dpy, root},
          normal_pixel{color(dpy, DefaultColormap(dpy, DefaultScreen(dpy)), config::border_normal)},
          selected_pixel{color(dpy, DefaultColormap(dpy, DefaultScreen(dpy)), config::border_selected)} {
        keyboard.refresh();
        XSetWindowAttributes attrs{};
        attrs.override_redirect = True;
        attrs.event_mask = PropertyChangeMask;
        focus_window = XCreateWindow(dpy, root, -1, -1, 1, 1, 0, 0, InputOnly, nullptr,
                                     CWOverrideRedirect | CWEventMask, &attrs);
        XMapWindow(dpy, focus_window);
        int base, error, major, minor;
        if (XRRQueryExtension(dpy, &base, &error) && XRRQueryVersion(dpy, &major, &minor)
            && std::pair{major, minor} >= Point{1, 5}) {
            randr = base;
            XRRSelectInput(dpy, root, RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask
                                     | RROutputChangeNotifyMask | RRResourceChangeNotifyMask);
        }
        refresh_monitors();
        active = monitors.front().get();
        Window root_return, child;
        int x, y, window_x, window_y;
        unsigned mask;
        if (XQueryPointer(dpy, root, &root_return, &child, &x, &y, &window_x, &window_y, &mask))
            if (auto* m = monitor_at(x, y)) active = m;
        active->active = true;
        const std::array check{focus_window};
        for (const auto window : {root, focus_window}) write_property(window, atoms.check, XA_WINDOW, check);
        const unsigned char name[] = "cppwm";
        XChangeProperty(dpy, focus_window, atoms.wm_name, atoms.utf8, 8, PropModeReplace, name, sizeof(name) - 1);
        write_property(root, atoms.supported, XA_ATOM, std::array{atoms.supported, atoms.check, atoms.wm_name,
            atoms.window_type, atoms.dialog_type, atoms.wm_state, atoms.fullscreen, atoms.active, atoms.client_list});
    }

    ~WindowManager() {
        for (const auto& c : clients | views::values) {
            reset_border(*c);
            restore_geometry(*c, c->normal_border);
            XDeleteProperty(dpy, c->window, atoms.icccm_state);
        }
        for (const auto atom : {atoms.supported, atoms.check, atoms.active, atoms.client_list})
            XDeleteProperty(dpy, root, atom);
    }

    void run(int signal_fd) {
        scan();
        using Clock = std::chrono::steady_clock;
        auto status_due = Clock::now();
        pollfd fds[]{{ConnectionNumber(dpy), POLLIN, 0}, {signal_fd, POLLIN, 0}};
        while (running) {
            if constexpr (config::show_system_status) {
                if (Clock::now() >= status_due) {
                    built_in_status = system_status();
                    update_status();
                    status_due = Clock::now() + config::status_interval;
                }
            }
            // Poll signals after a bounded batch so pointer traffic cannot starve shutdown.
            int handled = 0;
            while (running && handled < 128 && XPending(dpy)) {
                XEvent event;
                XNextEvent(dpy, &event);
                dispatch(event);
                ++handled;
            }
            if (!running) break;
            int timeout = handled == 128 ? 0 : -1;
            if constexpr (config::show_system_status) {
                if (timeout < 0) {
                    const auto delay = std::chrono::ceil<std::chrono::milliseconds>(status_due - Clock::now());
                    timeout = static_cast<int>(std::clamp(delay, std::chrono::milliseconds::zero(),
                        std::chrono::milliseconds{std::numeric_limits<int>::max()}).count());
                }
            }
            if (poll(fds, 2, timeout) < 0) {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::generic_category(), "poll");
            }
            if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (fds[1].revents & POLLIN) {
                signalfd_siginfo signal{};
                while (read(signal_fd, &signal, sizeof(signal)) == sizeof(signal)) {
                    if (signal.ssi_signo == SIGCHLD) children_exited();
                    else running = false;
                }
            }
        }
    }
};

int claim_error = 0;

void claim_root(Display* dpy) {
    XSetErrorHandler([](Display*, XErrorEvent* error) { claim_error = error->error_code; return 0; });
    XSelectInput(dpy, DefaultRootWindow(dpy), SubstructureRedirectMask | SubstructureNotifyMask
        | StructureNotifyMask | PropertyChangeMask | PointerMotionMask);
    XSync(dpy, False);
    if (claim_error == BadAccess) throw std::runtime_error("Another window manager already manages this screen");
    if (claim_error) throw std::runtime_error("Cannot select root window events: X error " + std::to_string(claim_error));
    XSetErrorHandler([](Display*, XErrorEvent* error) {
        // Windows may disappear, or become unviewable, before X processes a request.
        if (error->error_code != BadWindow &&
            !(error->error_code == BadMatch && error->request_code == X_SetInputFocus))
            std::fprintf(stderr, "X error %d on request %d for 0x%lx\n",
                         error->error_code, error->request_code, error->resourceid);
        return 0;
    });
}

class SignalFd {
    int fd;
public:
    SignalFd() {
        sigset_t mask;
        sigemptyset(&mask);
        for (auto signal : {SIGINT, SIGTERM, SIGCHLD}) sigaddset(&mask, signal);
        if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0 ||
            (fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC)) < 0)
            throw std::system_error(errno, std::generic_category(), "signalfd");
    }
    SignalFd(const SignalFd&) = delete;
    SignalFd& operator=(const SignalFd&) = delete;
    ~SignalFd() { close(fd); }
    int get() const { return fd; }
};

} // namespace

int main() try {
    const auto* locale = std::setlocale(LC_CTYPE, "");
    if (!locale || std::string_view{locale} == "C" || std::string_view{locale} == "POSIX")
        std::setlocale(LC_CTYPE, "C.UTF-8");
    const SignalFd signals;
    const std::unique_ptr<Display, decltype(&XCloseDisplay)> dpy{XOpenDisplay(nullptr), XCloseDisplay};
    if (!dpy) throw std::runtime_error("Cannot open X display");
    if (fcntl(ConnectionNumber(dpy.get()), F_SETFD, FD_CLOEXEC) < 0)
        throw std::system_error(errno, std::generic_category(), "fcntl X11 connection");
    claim_root(dpy.get());
    WindowManager{dpy.get()}.run(signals.get());
} catch (const std::exception& error) {
    std::fprintf(stderr, "cppwm: %s\n", error.what());
    return EXIT_FAILURE;
}
