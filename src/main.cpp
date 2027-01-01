#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/TextInput.hpp>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>
#include <deque>
#include <unordered_map>

using namespace geode::prelude;

// cached so the game does not read save data every frame (keys are string literals)
static std::unordered_map<std::string_view, bool> s_cache;
static bool on(char const* key) {
    auto it = s_cache.find(key);
    if (it != s_cache.end()) return it->second;
    return s_cache[key] = Mod::get()->getSavedValue<bool>(key);
}
static void put(char const* key, bool v) {
    s_cache[key] = v;
    Mod::get()->setSavedValue<bool>(key, v);
}
static double speed() { return Mod::get()->getSavedValue<double>("speed", 1.0); }
static void setSpeed(double v) {
    Mod::get()->setSavedValue<double>("speed", std::clamp(v, 0.1, 5.0));
}
// bot: 0 = off, 1 = record, 2 = play. s_armed starts on the next restart.
struct MacroInput { int tick; bool down; int button; bool p1; };
static std::vector<MacroInput> s_macro;
static int s_bot = 0, s_armed = 0, s_tick = 0, s_macroLevel = 0;
static size_t s_next = 0;
static bool s_inTick = false, s_feeding = false;
static bool s_picked = false; // a macro chosen from the list

static std::string macroKey(int level) { return fmt::format("macro-{}", level); }
static void saveMacro() {
    std::ostringstream out;
    for (auto& i : s_macro) out << i.tick << ' ' << i.down << ' ' << i.button << ' ' << i.p1 << ' ';
    Mod::get()->setSavedValue<std::string>(macroKey(s_macroLevel), out.str());
}
static void loadMacro(int level) {
    std::istringstream in(Mod::get()->getSavedValue<std::string>(macroKey(level)));
    s_macro.clear();
    s_macroLevel = level;
    MacroInput i;
    while (in >> i.tick >> i.down >> i.button >> i.p1) s_macro.push_back(i);
}
// frame windows: retry each press earlier and later with the bot
static bool s_fw = false, s_fwRequest = false, s_fwDead = false, s_fwPassed = false;
static std::vector<MacroInput> s_fwBase;
static std::vector<std::pair<int, int>> s_fwResults; // tick, frames
static std::vector<size_t> s_fwPresses;
static int s_fwClick = -1, s_fwDir = -1, s_fwShift = 1, s_fwGood = 1, s_fwTarget = 0, s_fwShow = 0;
static std::string s_fwSummary = "Nothing measured yet.";

static float s_fwStart = 0.f;
static bool s_fwDied = false;
static ccColor3B fwColor(int n) {
    static const ccColor3B c[] = { {255,50,50}, {255,140,30}, {255,230,40}, {255,255,255},
        {60,230,60}, {130,255,130}, {50,240,255}, {90,200,255}, {60,140,255}, {60,140,255}, {190,190,190} };
    return c[std::clamp(n, 1, 11) - 1];
}
static void fwStore(size_t i) { // releases that don't matter are left out
    if (s_fwBase[i].down || s_fwDied) s_fwResults.push_back({ s_fwBase[i].tick, s_fwGood });
    s_fwDied = false;
}
// sets up the next trial; a moved press takes its release with it
static void fwNext() {
    while (s_fwClick < static_cast<int>(s_fwPresses.size())) {
        size_t i = s_fwPresses[s_fwClick], last = i;
        auto in = s_fwBase[i];
        if (in.down) {
            for (size_t j = i + 1; j < s_fwBase.size(); j++) {
                if (s_fwBase[j].button != in.button || s_fwBase[j].p1 != in.p1) continue;
                if (!s_fwBase[j].down) last = j;
                break;
            }
        }
        int tick = in.tick + s_fwDir * s_fwShift;
        bool hasNext = last + 1 < s_fwBase.size();
        int next = hasNext ? s_fwBase[last + 1].tick : in.tick + 100000;
        // an earlier press may shorten the hold before it
        bool cutPrev = in.down && i > 1 && !s_fwBase[i - 1].down;
        int lower = i ? s_fwBase[i - (cutPrev ? 2 : 1)].tick + (cutPrev ? 1 : 0) : 0;
        // a later press may shorten its own hold before the next one
        int release = last != i ? std::min(s_fwBase[last].tick + s_fwDir * s_fwShift, next - 1) : tick;
        bool fits = tick > lower && tick < next && (last == i || release > tick);
        if (fits && s_fwGood < 20) {
            s_macro = s_fwBase;
            s_macro[i].tick = tick;
            if (last != i) s_macro[last].tick = release;
            if (cutPrev && tick <= s_macro[i - 1].tick) s_macro[i - 1].tick = tick - 1;
            s_fwTarget = s_fwBase[last].tick + 120; // half a second after the input
            return;
        }
        if (s_fwDir < 0 && s_fwGood < 20) {
            s_fwDir = 1;
            s_fwShift = 1;
        } else {
            fwStore(i);
            s_fwClick++;
            s_fwDir = -1;
            s_fwShift = s_fwGood = 1;
        }
    }
    int tightest = 20;
    for (auto& res : s_fwResults) tightest = std::min(tightest, res.second);
    s_fwSummary = fmt::format("Clicks measured: {}\nTightest: {}f", s_fwResults.size(), tightest);
    s_macro = s_fwBase;
    s_picked = true;
    s_fw = false;
    s_bot = s_armed = 2; // play it back with the numbers
}
static void fwAdvance(bool passed) {
    s_fwDead = s_fwPassed = false;
    if (s_fwClick < 0) { // first run checks that the replay works unchanged
        if (!passed) {
            s_fwSummary = "The replay died, so nothing was measured.\nRecord the run again.";
            s_fw = false;
            s_bot = s_armed = 0;
            return;
        }
        s_fwClick = 0;
        s_fwDied = false;
    } else if (passed) {
        s_fwGood++;
        s_fwShift++;
    } else if (s_fwDir < 0) {
        s_fwDied = true;
        s_fwDir = 1;
        s_fwShift = 1;
    } else {
        s_fwDied = true;
        fwStore(s_fwPresses[s_fwClick]);
        s_fwClick++;
        s_fwDir = -1;
        s_fwShift = s_fwGood = 1;
    }
    fwNext();
}
namespace fs = std::filesystem;
// Geode paths are not std paths, so convert them explicitly
static fs::path toStd(auto const& p) {
    if constexpr (requires { p.toStdPath(); }) return p.toStdPath();
    else if constexpr (requires { p.string(); }) return fs::path(std::string(p.string()));
    else return p;
}
static fs::path saveDir() { return toStd(Mod::get()->getSaveDir()); }
static fs::path macroDir() { return saveDir() / "macros"; }

// reads GDR2 (.gdr2). mode 0: numbers as varints, mode 1: raw float/double
static bool parseGdr2(std::string const& d, int mode, std::vector<MacroInput>& out) {
    size_t at = 3;
    bool ok = d.size() > 3 && d.compare(0, 3, "GDR") == 0;
    auto byte = [&]() -> uint8_t {
        if (at >= d.size()) { ok = false; return 0; }
        return d[at++];
    };
    auto num = [&] {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            auto b = byte();
            v |= static_cast<uint64_t>(b & 127) << shift;
            if (!(b & 128)) break;
        }
        return v;
    };
    auto text = [&] { std::string t; while (auto c = byte()) t += static_cast<char>(c); return t; };
    auto skip = [&](uint64_t n) { if (n > d.size() - std::min(at, d.size())) ok = false; else at += n; };
    if (!ok) return false;
    num();
    auto tag = text();
    text(); text();
    double fps = 0;
    if (mode == 0) { num(); num(); fps = num(); }
    else {
        skip(4); num();
        uint64_t le = 0, be = 0;
        for (int i = 0; i < 8; i++) {
            uint64_t b = byte();
            le |= b << (8 * i);
            be = be << 8 | b;
        }
        std::memcpy(&fps, &le, 8);
        if (fps != 240.0) std::memcpy(&fps, &be, 8);
    }
    if (fps != 240.0) return false;
    num(); num(); byte();
    bool platformer = byte();
    text(); num(); num(); text();
    skip(num());
    for (auto n = num(); n && ok; n--) num();
    auto total = num(), first = num();
    out.clear();
    int frame = 0;
    for (uint64_t i = 0; i < total && ok; i++) {
        if (i == first) frame = 0;
        auto v = num();
        frame += static_cast<int>(v >> (platformer ? 3 : 1));
        int button = platformer ? static_cast<int>((v >> 1) & 3) : 1;
        out.push_back({ frame, (v & 1) != 0, button, i < first });
        if (!tag.empty()) skip(num());
    }
    std::stable_sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.tick < b.tick; });
    return ok && at == d.size() && !out.empty();
}
static bool importMacro(fs::path const& path) {
    std::ifstream file(path, std::ios::binary);
    std::string data{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    std::vector<MacroInput> found;
    if (path.extension() == ".gdr2") {
        if (!parseGdr2(data, 1, found) && !parseGdr2(data, 0, found)) return false;
    } else {
        std::istringstream in(data);
        MacroInput i;
        while (in >> i.tick >> i.down >> i.button >> i.p1) found.push_back(i);
    }
    if (found.empty()) return false;
    s_macro = found;
    s_picked = true;
    s_fwResults.clear();
    return true;
}
static std::vector<fs::path> allMacros() {
    std::vector<fs::path> found;
    std::error_code error;
    std::vector<fs::path> roots;
    roots.push_back(macroDir());
    // Eclipse's save folder sits next to this mod's save folder
    fs::path mine = saveDir();
    roots.push_back(mine.parent_path() / "eclipse.eclipse-menu");
    for (auto& dir : roots) {
        for (fs::recursive_directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
            auto ext = it->path().extension();
            if (ext == ".gmm" || ext == ".gdr2") found.push_back(it->path());
        }
        error.clear();
    }
    return found;
}
static void exportMacro() {
    if (s_macro.empty()) {
        FLAlertLayer::create("Macros", "Record a run first.", "OK")->show();
        return;
    }
    std::error_code error;
    fs::create_directories(macroDir(), error);
    auto play = PlayLayer::get();
    std::string base = "level-" + std::to_string(play ? play->m_level->m_levelID.value() : s_macroLevel);
    int n = 1;
    while (fs::exists(macroDir() / fmt::format("{} #{}.gmm", base, n), error)) n++;
    auto name = fmt::format("{} #{}", base, n);
    std::ofstream out(macroDir() / (name + ".gmm"));
    for (auto& i : s_macro) out << i.tick << ' ' << i.down << ' ' << i.button << ' ' << i.p1 << ' ';
    FLAlertLayer::create("Macros", out ? "Saved " + name : std::string("Could not save."), "OK")->show();
}
static bool cheating() { return s_bot == 2 || on("noclip") || on("jump-hack") || on("auto-click")
    || on("no-rotation") || on("hide-player") || speed() != 1.0 || on("safe-mode"); }
static int s_clicks = 0;
static int s_deaths = 0;
static bool s_held = false;
static bool s_counted = false, s_wasHeld = false;
static float s_time = 0.f;
static std::deque<float> s_recent;

static ccColor3B hue(float h) {
    h = std::fmod(h, 1.f) * 6.f;
    auto part = [h](float n) {
        float k = std::fmod(n + h, 6.f);
        return static_cast<GLubyte>(255.f * (1.f - std::clamp(std::min(k, 4.f - k), 0.f, 1.f)));
    };
    return { part(5.f), part(3.f), part(1.f) };
}

struct Feature { char const* key; char const* name; int tab; };
static constexpr Feature FEATURES[] = {
    {"noclip", "Noclip", 0}, {"noclip-flash", "Noclip Flash", 0},
    {"noclip-limit", "Noclip 90% Limit", 0},
    {"jump-hack", "Jump Hack", 0}, {"hide-player", "Hide Player", 0}, {"auto-click", "Auto Clicker", 0},
    {"no-rotation", "No Rotation", 0}, {"death-marks", "Death Markers", 0}, {"hitbox", "Player Hitbox", 0},
    {"no-death-fx", "No Death Effect", 0}, {"safe-mode", "Always Safe Mode", 0},
    {"auto-practice", "Auto Practice", 0},
    {"no-trail", "No Wave Trail", 1}, {"no-shake", "No Camera Shake", 1},
    {"hide-attempts", "Hide Attempts", 1}, {"hide-bar", "Hide Progress Bar", 1},
    {"accurate-percent", "Accurate %", 1},
    {"neon-bar", "Neon Progress", 1}, {"keys", "Key Overlay", 1}, {"cinema", "Cinema Bars", 1},
    {"night", "Night Tint", 1}, {"watermark", "Watermark", 1},
    {"difficulty", "Difficulty Marker", 1}, {"instant-respawn", "Instant Respawn", 0},
    {"custom-colors", "Custom Icon Colors", 4}, {"fireworks", "Victory Fireworks", 4},
    {"auto-ldm", "Auto LDM", 8}, {"startpos-switch", "StartPos Switcher", 8}, {"record-mode", "Recording Mode", 8}, {"menu-sparkle", "Menu Sparkles", 8},
    {"obj-hitbox", "Object Hitboxes", 1}, {"rainbow-wave", "Rainbow Wave", 4}, {"ring-death", "Ring Death Effect", 4},
    {"level-id", "Level ID", 8}, {"creator", "Creator Name", 8}, {"objects", "Object Count", 8},
    {"physics", "Physics Info", 8}, {"frametime", "Performance", 8},
    {"total-deaths", "Total Deaths", 8}, {"completions", "Completions", 8},
    {"hud-deaths", "Deaths", 2}, {"rainbow-trail", "Rainbow Trail", 4},
    {"hud-fps", "FPS", 2}, {"hud-clock", "Clock", 2}, {"hud-attempts", "Attempts", 2},
    {"hud-percent", "Progress", 2}, {"hud-clicks", "Clicks", 2}, {"hud-accuracy", "Noclip Accuracy", 2},
    {"hud-cps", "CPS", 2}, {"hud-best", "Best %", 2}, {"hud-name", "Level Name", 2},
    {"hud-session", "Session Time", 2},
    {"rainbow-player", "Rainbow Player", 4}, {"rainbow-hud", "Rainbow Labels", 4},
    {"disco", "Disco Mode", 4},
    {"rainbow", "Rainbow Title", 5},
    {"border", "Neon Border", 4}, {"lines", "Guide Lines", 4}, {"snow", "Snowfall", 4},
    {"rings", "Click Rings", 4}, {"milestones", "Milestones", 4}, {"big-percent", "Big Percent", 1},
    {"hud-mode", "Gamemode", 2}, {"hud-run", "Run Timer", 2}, {"hud-x", "X Position", 2},
    {"hud-speed", "Speed Label", 2},
};
static constexpr int COUNT = sizeof(FEATURES) / sizeof(Feature);
static constexpr char const* TABS[] = { "Gameplay", "Visuals", "Stats", "Speed", "Player",
    "Settings", "Bot", "Windows", "Creator" };
static constexpr double SPEEDS[] = { 0.1, 0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0 };
static const ccColor3B COLORS[] = { {0,200,255}, {255,70,90}, {90,255,120}, {200,110,255}, {255,160,40}, {255,110,200} };
static constexpr char const* COLOR_NAMES[] = { "Blue", "Red", "Green", "Purple", "Orange", "Pink" };

static ccColor3B accent() {
    return COLORS[std::clamp<int>(Mod::get()->getSavedValue<int>("theme"), 0, 5)];
}
static ccColor3B shade(ccColor3B c, float k) {
    return { static_cast<GLubyte>(c.r * k), static_cast<GLubyte>(c.g * k), static_cast<GLubyte>(c.b * k) };
}
static void paint(CCNode* node, ccColor3B color) { // colors a button's background
    auto item = typeinfo_cast<CCMenuItemSpriteExtra*>(node);
    if (!item) return;
    auto face = typeinfo_cast<ButtonSprite*>(item->getNormalImage());
    if (face && face->m_BGSprite) face->m_BGSprite->setColor(color);
}

// the neon outline and diamond from the icon
static const ccColor3B EDGES[] = { {0,230,255}, {220,70,255}, {60,120,255}, {255,60,80},
    {70,255,110}, {255,150,30}, {255,100,200}, {255,255,255}, {255,230,40} };
static constexpr char const* EDGE_NAMES[] = { "Cyan", "Purple", "Blue", "Red", "Green",
    "Orange", "Pink", "White", "Yellow" };
static int edgeIndex(int which) {
    return std::clamp<int>(Mod::get()->getSavedValue<int>(which ? "edge-2" : "edge-1", which), 0, 8);
}

class NeonFrame : public CCDrawNode {
protected:
    float m_w = 0.f, m_h = 0.f, m_time = 0.f;
    void stroke(CCPoint a, CCPoint b) {
        for (int i = 0; i < 6; i++) { // short pieces give a smooth gradient
            auto from = a + (b - a) * (i / 6.f);
            auto to = a + (b - a) * ((i + 1) / 6.f);
            float mix = 0.5f + 0.5f * std::sin((from.x - from.y) * 0.012f + m_time * 2.f);
            auto x = m_a;
            auto y = m_b;
            auto color = [&](float alpha) {
                return ccc4f((x.r + (y.r - x.r) * mix) / 255.f * alpha,
                    (x.g + (y.g - x.g) * mix) / 255.f * alpha,
                    (x.b + (y.b - x.b) * mix) / 255.f * alpha, alpha);
            };
            float strength = m_faint ? 0.18f : 1.f;
            if (!m_faint) this->drawSegment(from, to, 4.5f, color(0.18f)); // glow
            this->drawSegment(from, to, 1.6f, color(strength));
        }
    }
    bool m_faint = false;
    ccColor3B m_a, m_b;
    void redraw() {
        this->clear();
        m_a = EDGES[edgeIndex(0)];
        m_b = EDGES[edgeIndex(1)];
        m_faint = false;
        float inset = 4.f, round = 16.f;
        CCPoint centers[] = { { m_w - inset - round, m_h - inset - round },
            { inset + round, m_h - inset - round }, { inset + round, inset + round },
            { m_w - inset - round, inset + round } };
        CCPoint points[20];
        for (int i = 0; i < 20; i++) { // five points around each rounded corner
            float a = (i / 5 + (i % 5) / 4.f) * 1.5708f;
            points[i] = centers[i / 5] + ccp(std::cos(a) * round, std::sin(a) * round);
        }
        for (int i = 0; i < 20; i++) this->stroke(points[i], points[(i + 1) % 20]);
        m_faint = true;
        float cx = m_w / 2.f, cy = m_h / 2.f, d = m_h * 0.42f;
        CCPoint diamond[] = { { cx, cy + d }, { cx + d, cy }, { cx, cy - d }, { cx - d, cy } };
        for (int i = 0; i < 4; i++) this->stroke(diamond[i], diamond[(i + 1) % 4]);
    }
public:
    void update(float dt) override {
        m_time += dt;
        this->redraw();
    }
    static NeonFrame* create(float w, float h) {
        auto ret = new NeonFrame();
        if (ret->init()) {
            ret->autorelease();
            ret->m_w = w;
            ret->m_h = h;
            ret->redraw();
            ret->scheduleUpdate();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class MacroList : public Popup {
protected:
    std::vector<fs::path> m_files;
    CCMenu* m_list = nullptr;
    int m_page = 0;

    CCMenuItemSpriteExtra* add(std::string const& text, int width, CCPoint pos, int tag, SEL_MenuHandler call) {
        auto item = CCMenuItemSpriteExtra::create(ButtonSprite::create(text.c_str(), width, true,
            "bigFont.fnt", "GJ_button_04.png", 26.f, 0.5f), this, call);
        item->setPosition(pos);
        item->setTag(tag);
        m_list->addChild(item);
        paint(item, accent());
        return item;
    }
    bool init() {
        if (!Popup::init(300.f, 270.f, "square02b_001.png")) return false;
        m_bgSprite->setColor(shade(accent(), 0.28f));
        m_mainLayer->addChild(NeonFrame::create(300.f, 270.f));
        this->setTitle("Import Macro");
        m_files = allMacros();
        m_list = CCMenu::create();
        m_list->setPosition({ 0.f, 0.f });
        m_mainLayer->addChild(m_list);
        fill();
        return true;
    }
    void fill() {
        m_list->removeAllChildren();
        int count = static_cast<int>(m_files.size());
        for (int i = m_page * 6; i < count && i < m_page * 6 + 6; i++) {
            auto& file = m_files[i];
            auto name = file.stem().string() + (file.extension() == ".gdr2" ? " (Eclipse)" : "");
            add(name, 230, { 150.f, 210.f - (i % 6) * 29.f }, i, menu_selector(MacroList::onPick));
        }
        if (!count) add("No macros yet", 200, { 150.f, 140.f }, -1, menu_selector(MacroList::onPick));
        if (m_page > 0) add("<", 40, { 100.f, 25.f }, -1, menu_selector(MacroList::onPage));
        if ((m_page + 1) * 6 < count) add(">", 40, { 200.f, 25.f }, 1, menu_selector(MacroList::onPage));
    }
    void onPage(CCObject* s) {
        m_page += static_cast<CCNode*>(s)->getTag();
        // wait a frame so the tapped button is not deleted while in use
        this->scheduleOnce(schedule_selector(MacroList::refill), 0.f);
    }
    void refill(float) { fill(); }
    void onPick(CCObject* s) {
        int i = static_cast<CCNode*>(s)->getTag();
        if (i < 0) return;
        bool ok = importMacro(m_files[i]);
        FLAlertLayer::create("Macros", ok ? "Loaded! Tap Measure or Play, then restart."
            : "Could not read that macro (240 TPS only).", "OK")->show();
    }
public:
    static MacroList* create() {
        auto ret = new MacroList();
        if (ret->init()) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

static int s_openTab = 0;

class GavenPopup : public Popup {
protected:
    CCNode* m_pages[9] = {};
    CCLabelBMFont* m_botText = nullptr;
    CCMenu* m_menus[9] = {};
    CCMenuItemSpriteExtra* m_tabs[9] = {};
    CCLabelBMFont* m_count = nullptr;
    CCLayerColor* m_side = nullptr;
    CCLayerColor* m_marker = nullptr;
    CCLayerColor* m_line = nullptr;
    CCMenuItemSpriteExtra* m_styleButton = nullptr;
    CCMenuItemSpriteExtra* m_edges[2] = {};
    int m_current = 0;
    CCLabelBMFont* m_speedText = nullptr;

    static ButtonSprite* sprite(char const* text, int width, bool active) {
        return ButtonSprite::create(text, width, true, "bigFont.fnt",
            "GJ_button_04.png", 28.f, 0.55f);
    }
    CCMenuItemSpriteExtra* button(CCMenu* menu, char const* text, int width,
                                  CCPoint pos, int tag, SEL_MenuHandler callback) {
        auto item = CCMenuItemSpriteExtra::create(sprite(text, width, false), this, callback);
        item->setTag(tag);
        item->setPosition(pos);
        menu->addChild(item);
        return item;
    }

    bool init() {
        if (!Popup::init(420.f, 270.f, "square02b_001.png")) return false;
        m_bgSprite->setColor(shade(accent(), 0.28f));
        m_mainLayer->addChild(NeonFrame::create(420.f, 270.f));
        this->setTitle("GAVEN MENU", "bigFont.fnt");
        m_line = CCLayerColor::create(ccc4(255, 255, 255, 255), 230.f, 2.f);
        m_line->setPosition({ 95.f, 232.f });
        m_line->runAction(CCRepeatForever::create(CCSequence::create(
            CCFadeTo::create(0.8f, 70), CCFadeTo::create(0.8f, 255), nullptr)));
        m_mainLayer->addChild(m_line);
        m_marker = CCLayerColor::create(ccc4(255, 255, 255, 255), 5.f, 22.f);
        m_marker->setPosition({ 12.f, 201.f });
        m_mainLayer->addChild(m_marker);
        auto logo = createModLogo(Mod::get());
        logo->setScale(30.f / logo->getContentSize().width);
        logo->setPosition({ 100.f, 248.f });
        m_mainLayer->addChild(logo);

        m_side = CCLayerColor::create(ccc4(0, 0, 0, 90), 100.f, 215.f);
        m_side->setPosition({ 10.f, 12.f });
        m_mainLayer->addChild(m_side, -1);

        for (int t = 0; t < 9; t++) {
            m_tabs[t] = button(m_buttonMenu, TABS[t], 80, { 60.f, 214.f - t * 24.f },
                t, menu_selector(GavenPopup::onTab));
            m_pages[t] = CCNode::create();
            m_mainLayer->addChild(m_pages[t]);
            m_menus[t] = CCMenu::create();
            m_menus[t]->setPosition({ 0.f, 0.f });
            m_pages[t]->addChild(m_menus[t]);
        }

        for (int i = 0; i < 16; i++) { // floating sparkles
            auto dot = CCLayerColor::create(ccc4(255, 255, 255, 45), 3.f, 3.f);
            dot->setPosition({ 15.f + (i * 97) % 390, 15.f + (i * 53) % 225 });
            float time = 1.5f + i % 3;
            dot->runAction(CCRepeatForever::create(CCSequence::create(
                CCMoveBy::create(time, { 0.f, 12.f }), CCMoveBy::create(time, { 0.f, -12.f }), nullptr)));
            m_mainLayer->addChild(dot, -1);
        }
        int rows[9] = {};
        m_count = CCLabelBMFont::create("", "chatFont.fnt");
        m_count->setPosition({ 230.f, 22.f });
        m_mainLayer->addChild(m_count);
        for (int i = 0; i < COUNT; i++) {
            int t = FEATURES[i].tab;
            int n = rows[t]++;
            bool wide = t <= 2 || t == 4 || t == 8; // two columns
            float x = wide && n % 2 ? 275.f : 135.f;
            float y = t == 5 ? 45.f : 205.f - (wide ? n / 2 : n) * 24.f;
            auto toggle = CCMenuItemToggler::createWithStandardSprites(
                this, menu_selector(GavenPopup::onToggle), 0.65f);
            auto card = CCLayerColor::create(ccc4(255, 255, 255, 18), wide ? 136.f : 276.f, 22.f);
            card->setPosition({ x - 14.f, y - 11.f });
            m_pages[t]->addChild(card, -1);
            toggle->setTag(i);
            toggle->toggle(on(FEATURES[i].key));
            toggle->setPosition({ x, y });
            m_menus[t]->addChild(toggle);
            auto label = CCLabelBMFont::create(FEATURES[i].name, "bigFont.fnt");
            label->limitLabelWidth(wide ? 100.f : 220.f, 0.45f, 0.1f);
            label->setAnchorPoint({ 0.f, 0.5f });
            label->setPosition({ x + 23.f, y });
            m_pages[t]->addChild(label);
        }

        m_speedText = CCLabelBMFont::create("", "goldFont.fnt");
        m_speedText->setPosition({ 260.f, 205.f });
        m_pages[3]->addChild(m_speedText);
        for (int i = 0; i < 9; i++) {
            auto text = fmt::format("{}x", SPEEDS[i]);
            button(m_menus[3], text.c_str(), 60,
                { 180.f + (i % 3) * 80.f, 165.f - (i / 3) * 36.f },
                i, menu_selector(GavenPopup::onPreset));
        }
        button(m_menus[3], "-0.05", 60, { 220.f, 45.f }, -1, menu_selector(GavenPopup::onStep));
        button(m_menus[3], "+0.05", 60, { 300.f, 45.f }, 1, menu_selector(GavenPopup::onStep));

        for (int i = 0; i < 6; i++) {
            paint(button(m_menus[5], COLOR_NAMES[i], 100, { 200.f + (i % 2) * 120.f, 195.f - (i / 2) * 34.f },
                i, menu_selector(GavenPopup::onColor)), COLORS[i]);
        }
        m_botText = CCLabelBMFont::create("", "goldFont.fnt");
        m_botText->setPosition({ 260.f, 200.f });
        m_botText->setScale(0.7f);
        m_pages[6]->addChild(m_botText);
        static constexpr char const* MODES[] = { "Off", "Record", "Play" };
        for (int i = 0; i < 3; i++) {
            button(m_menus[6], MODES[i], 80, { 170.f + i * 90.f, 150.f },
                i, menu_selector(GavenPopup::onBot));
        }
        auto help = CCLabelBMFont::create(
            "1. Tap Record or Play\n2. Restart the level\nBeat it once to save a macro", "bigFont.fnt");
        help->setScale(0.38f);
        help->setPosition({ 260.f, 90.f });
        m_pages[6]->addChild(help);

        static constexpr char const* FW[] = { "Measure", "Stop", "Results" };
        for (int i = 0; i < 3; i++) {
            button(m_menus[7], FW[i], 80, { 170.f + i * 90.f, 170.f },
                i, menu_selector(GavenPopup::onWindows));
        }
        auto info = CCLabelBMFont::create(
            "1. Record a run in the Bot tab\n2. Tap Measure, then restart\n3. Wait for the results\n"
            "Then Play in the Bot tab\nto see each window", "bigFont.fnt");
        info->setScale(0.38f);
        info->setPosition({ 260.f, 95.f });
        m_pages[7]->addChild(info);

        button(m_menus[6], "Save Macro", 120, { 260.f, 45.f }, 0, menu_selector(GavenPopup::onSave));
        button(m_menus[7], "Import Macro", 150, { 260.f, 45.f }, 0, menu_selector(GavenPopup::onImport));

        m_styleButton = button(m_menus[1], "Keys", 170, { 260.f, 48.f },
            0, menu_selector(GavenPopup::onStyle));

        for (int i = 0; i < 2; i++) {
            m_edges[i] = button(m_menus[5], "Outline", 110, { 200.f + i * 120.f, 86.f },
                i, menu_selector(GavenPopup::onEdge));
        }

        button(m_buttonMenu, "All Off", 70, { 375.f, 24.f }, 0, menu_selector(GavenPopup::onReset));

        for (int t = 0; t < 9; t++) { // tabs fly in one by one
            auto home = m_tabs[t]->getPosition();
            m_tabs[t]->setPosition({ home.x - 120.f, home.y });
            m_tabs[t]->runAction(CCSequence::create(CCDelayTime::create(t * 0.04f),
                CCEaseBackOut::create(CCMoveTo::create(0.3f, home)), nullptr));
        }
        for (auto tab : m_tabs) { // nine tabs need to be a bit smaller
            tab->setScale(0.85f);
            tab->m_baseScale = 0.85f;
        }
        refresh();
        showTab(s_openTab);
        colorButtons();
        return true;
    }

    void refresh() {
        auto text = fmt::format("Speed: {:.2f}x", speed());
        m_speedText->setString(text.c_str());
        m_side->setColor(accent());
        m_marker->setColor(accent());
        m_line->setColor(accent());
        m_bgSprite->setColor(shade(accent(), 0.28f));
        m_title->setColor(accent());
        static constexpr char const* STYLES[] = { "Keys: Latest", "Keys: Version 2", "Keys: Version 1" };
        int style = std::clamp<int>(Mod::get()->getSavedValue<int>("key-style"), 0, 2);
        m_styleButton->setNormalImage(sprite(STYLES[style], 170, false));
        m_styleButton->updateSprite();
        for (int i = 0; i < 2; i++) {
            auto text = fmt::format("{}: {}", i + 1, EDGE_NAMES[edgeIndex(i)]);
            m_edges[i]->setNormalImage(sprite(text.c_str(), 110, false));
            m_edges[i]->updateSprite();
            paint(m_edges[i], EDGES[edgeIndex(i)]);
        }
        int active = 0;
        for (auto& f : FEATURES) if (on(f.key)) active++;
        auto count = fmt::format("{} mods on", active);
        m_count->setString(count.c_str());
        static constexpr char const* STATE[] = { "Bot: Off", "Bot: Record", "Bot: Play" };
        m_botText->setString(STATE[s_armed]);
        m_title->stopAllActions();
        m_title->setColor(accent());
        if (on("rainbow")) {
            m_title->runAction(CCRepeatForever::create(CCSequence::create(
                CCTintTo::create(0.6f, 255, 80, 80), CCTintTo::create(0.6f, 80, 255, 80),
                CCTintTo::create(0.6f, 80, 160, 255), nullptr)));
        }
    }
    void showTab(int tab) {
        m_current = tab;
        m_marker->stopAllActions();
        m_marker->runAction(CCEaseExponentialOut::create(
            CCMoveTo::create(0.3f, { 12.f, 203.f - tab * 24.f })));
        m_pages[tab]->stopAllActions();
        m_pages[tab]->setPosition({ 30.f, 0.f });
        m_pages[tab]->runAction(CCEaseExponentialOut::create(CCMoveTo::create(0.3f, { 0.f, 0.f })));
        for (int t = 0; t < 9; t++) {
            m_pages[t]->setVisible(t == tab);
            m_tabs[t]->setNormalImage(sprite(TABS[t], 80, t == tab));
            m_tabs[t]->updateSprite();
        }
        colorButtons();
    }

    void colorButtons() {
        for (int t = 0; t < 9; t++) {
            if (t == 5) continue; // theme buttons keep their own colors
            for (auto node : CCArrayExt<CCNode*>(m_menus[t]->getChildren())) paint(node, accent());
        }
        for (auto node : CCArrayExt<CCNode*>(m_buttonMenu->getChildren())) paint(node, shade(accent(), 0.6f));
        paint(m_tabs[m_current], accent());
    }
    void onTab(CCObject* s) { showTab(static_cast<CCNode*>(s)->getTag()); }
    void onToggle(CCObject* s) {
        auto toggle = static_cast<CCMenuItemToggler*>(s);
        bool now = !toggle->isToggled();
        Mod::get()->setSavedValue<std::string>("recent2", Mod::get()->getSavedValue<std::string>("recent"));
        Mod::get()->setSavedValue<std::string>("recent", std::string(FEATURES[toggle->getTag()].name));
        put(FEATURES[toggle->getTag()].key, now);
        refresh();
        auto note = fmt::format("{}: {}", FEATURES[toggle->getTag()].name, now ? "ON" : "OFF");
        m_count->setString(note.c_str());
        m_count->setColor(now ? ccColor3B{90, 255, 120} : ccColor3B{255, 90, 90});
        m_count->stopAllActions();
        m_count->setScale(1.4f);
        m_count->runAction(CCEaseBackOut::create(CCScaleTo::create(0.3f, 1.f)));
    }
    void onPreset(CCObject* s) { setSpeed(SPEEDS[static_cast<CCNode*>(s)->getTag()]); refresh(); }
    void onStep(CCObject* s) { setSpeed(speed() + 0.05 * static_cast<CCNode*>(s)->getTag()); refresh(); }
    void onBot(CCObject* s) {
        s_armed = static_cast<CCNode*>(s)->getTag();
        if (s_armed == 0) s_bot = 0;
        refresh();
    }
    void onWindows(CCObject* s) {
        int tag = static_cast<CCNode*>(s)->getTag();
        if (tag == 0) s_fwRequest = true;
        if (tag == 1) {
            if (s_fw) s_macro = s_fwBase;
            s_fw = s_fwRequest = false;
            s_bot = s_armed = 0;
        }
        if (tag == 2) FLAlertLayer::create("Frame Windows", s_fwSummary, "OK")->show();
        else this->onClose(nullptr);
    }
    void onSave(CCObject*) { exportMacro(); }
    void onImport(CCObject*) { MacroList::create()->show(); }
    void onStyle(CCObject*) {
        int next = (Mod::get()->getSavedValue<int>("key-style") + 1) % 3;
        Mod::get()->setSavedValue<int>("key-style", next);
        refresh();
    }
    void onEdge(CCObject* s) {
        int which = static_cast<CCNode*>(s)->getTag();
        Mod::get()->setSavedValue<int>(which ? "edge-2" : "edge-1", (edgeIndex(which) + 1) % 9);
        refresh();
    }
    void onColor(CCObject* s) {
        Mod::get()->setSavedValue<int>("theme", static_cast<CCNode*>(s)->getTag());
        refresh();
        colorButtons();
    }
    void onReset(CCObject*) {
        for (auto& f : FEATURES) put(f.key, false);
        setSpeed(1.0);
        s_bot = s_armed = 0;
        this->onClose(nullptr);
    }

public:
    static GavenPopup* create() {
        auto ret = new GavenPopup();
        if (ret->init()) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

class SearchPopup : public Popup {
protected:
    std::string m_query;
    // not cached by on(), since these names are built at run time
    static std::string starKey(int i) { return std::string("fav-") + FEATURES[i].key; }
    static bool starred(int i) { return Mod::get()->getSavedValue<bool>(starKey(i)); }
    void onStar(CCObject* s) {
        int i = static_cast<CCNode*>(s)->getTag();
        Mod::get()->setSavedValue<bool>(starKey(i), !starred(i));
        this->scheduleOnce(schedule_selector(SearchPopup::redraw), 0.f);
    }
    void redraw(float) { fill(m_query); }
    CCMenu* m_list = nullptr;
    CCNode* m_names = nullptr;
    bool init() {
        if (!Popup::init(300.f, 270.f, "square02b_001.png")) return false;
        m_bgSprite->setColor(shade(accent(), 0.28f));
        m_mainLayer->addChild(NeonFrame::create(300.f, 270.f));
        this->setTitle("Search Mods");
        auto input = TextInput::create(220.f, "Type a mod name");
        input->setPosition({ 150.f, 212.f });
        input->setCallback([this](std::string const& text) { this->fill(text); });
        m_mainLayer->addChild(input);
        m_names = CCNode::create();
        m_mainLayer->addChild(m_names);
        m_list = CCMenu::create();
        m_list->setPosition({ 0.f, 0.f });
        m_mainLayer->addChild(m_list);
        this->fill("");
        return true;
    }
    static std::string lower(std::string text) {
        for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    }
    void fill(std::string const& query) {
        m_query = std::string(query);
        m_list->removeAllChildren();
        m_names->removeAllChildren();
        int shown = 0;
        for (int n = 0; n < COUNT * 2 && shown < 6; n++) {
            int i = n % COUNT;
            if (starred(i) != (n < COUNT)) continue;
            if (lower(FEATURES[i].name).find(lower(query)) == std::string::npos) continue;
            float y = 175.f - shown++ * 28.f;
            auto toggle = CCMenuItemToggler::createWithStandardSprites(
                this, menu_selector(SearchPopup::onToggle), 0.65f);
            toggle->setTag(i);
            toggle->toggle(on(FEATURES[i].key));
            toggle->setPosition({ 45.f, y });
            m_list->addChild(toggle);
            auto label = CCLabelBMFont::create(FEATURES[i].name, "bigFont.fnt");
            label->limitLabelWidth(200.f, 0.45f, 0.1f);
            label->setAnchorPoint({ 0.f, 0.5f });
            label->setPosition({ 68.f, y });
            m_names->addChild(label);
            auto icon = CCSprite::createWithSpriteFrameName("GJ_starsIcon_001.png");
            icon->setOpacity(n < COUNT ? 255 : 60);
            auto star = CCMenuItemSpriteExtra::create(icon, this, menu_selector(SearchPopup::onStar));
            star->setTag(i);
            star->setPosition({ 275.f, y });
            m_list->addChild(star);
        }
    }
    void onToggle(CCObject* s) {
        auto toggle = static_cast<CCMenuItemToggler*>(s);
        put(FEATURES[toggle->getTag()].key, !toggle->isToggled());
    }
public:
    static SearchPopup* create() {
        auto ret = new SearchPopup();
        if (ret->init()) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

class HomePopup : public Popup {
protected:
    CCMenu* m_cards = nullptr;
    CCMenuItemSpriteExtra* make(std::string const& text, int width, CCPoint pos, int tag, SEL_MenuHandler call) {
        auto item = CCMenuItemSpriteExtra::create(ButtonSprite::create(text.c_str(), width, true,
            "bigFont.fnt", "GJ_button_04.png", 30.f, 0.45f), this, call);
        item->setPosition(pos);
        item->setTag(tag);
        m_cards->addChild(item);
        paint(item, accent());
        return item;
    }
    void line(std::string const& text, CCPoint pos, float scale, ccColor3B color) {
        auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        label->setPosition(pos);
        label->limitLabelWidth(380.f, scale, 0.1f);
        label->setColor(color);
        m_mainLayer->addChild(label);
    }
    bool init() {
        if (!Popup::init(420.f, 280.f, "square02b_001.png")) return false;
        m_bgSprite->setColor(shade(accent(), 0.28f));
        m_mainLayer->addChild(NeonFrame::create(420.f, 280.f));
        this->setTitle("GAVEN MENU", "bigFont.fnt");
        line("v2.75  -  GEOMETRY DASH ENHANCEMENT SYSTEM", { 210.f, 236.f }, 0.3f, accent());
        m_cards = CCMenu::create();
        m_cards->setPosition({ 0.f, 0.f });
        m_mainLayer->addChild(m_cards);
        for (int t = 0; t < 9; t++) {
            int count = 0;
            for (auto& f : FEATURES) if (f.tab == t) count++;
            auto text = std::string(TABS[t]);
            if (count && t != 5) text += fmt::format(" - {}", count);
            auto card = make(text, 110, { 80.f + (t % 3) * 130.f, 200.f - (t / 3) * 38.f },
                t, menu_selector(HomePopup::onCard));
            card->setScale(0.f); // cards pop in one by one
            card->runAction(CCSequence::create(CCDelayTime::create(t * 0.03f),
                CCEaseBackOut::create(CCScaleTo::create(0.25f, 1.f)), nullptr));
        }
        make("Search", 90, { 80.f, 80.f }, 0, menu_selector(HomePopup::onSearch));
        make("Export", 90, { 210.f, 80.f }, 0, menu_selector(HomePopup::onExport));
        make("Import", 90, { 340.f, 80.f }, 0, menu_selector(HomePopup::onImport));
        static constexpr char const* SPOTS[] = { "GM: Left", "GM: Right", "GM: Top" };
        make(SPOTS[std::clamp<int>(Mod::get()->getSavedValue<int>("button-pos"), 0, 2)], 90,
            { 340.f, 24.f }, 0, menu_selector(HomePopup::onSpot));
        auto recent = Mod::get()->getSavedValue<std::string>("recent");
        auto older = Mod::get()->getSavedValue<std::string>("recent2");
        if (!recent.empty()) line("Recent: " + recent + (older.empty() ? "" : ", " + older),
            { 210.f, 52.f }, 0.3f, { 200, 200, 200 });
        m_title->setColor(accent());
        this->schedule(schedule_selector(HomePopup::recolor), 0.2f);
        make("History", 70, { 250.f, 24.f }, 0, menu_selector(HomePopup::onHistory));
        line("STATUS: OPERATIONAL - ACTIVE", { 120.f, 22.f }, 0.3f, { 90, 255, 120 });
        return true;
    }
    void recolor(float) { // follows the theme while the home screen is open
        m_bgSprite->setColor(shade(accent(), 0.28f));
        m_title->setColor(accent());
        for (auto node : CCArrayExt<CCNode*>(m_cards->getChildren())) paint(node, accent());
    }
    void onHistory(CCObject*) {
        auto history = Mod::get()->getSavedValue<std::string>("history");
        FLAlertLayer::create("Completions", history.empty() ? "No wins saved yet." : history, "OK")->show();
    }
    void onCard(CCObject* s) {
        s_openTab = static_cast<CCNode*>(s)->getTag();
        GavenPopup::create()->show();
    }
    void onSearch(CCObject*) { SearchPopup::create()->show(); }
    void onExport(CCObject*) {
        std::string code = "GM2";
        for (auto& f : FEATURES) if (on(f.key)) code += std::string(" ") + f.key;
        geode::utils::clipboard::write(code);
        FLAlertLayer::create("Config", "Your setup was copied.", "OK")->show();
    }
    void onImport(CCObject*) {
        std::istringstream in(geode::utils::clipboard::read());
        std::string word;
        if (!(in >> word) || word != "GM2") {
            FLAlertLayer::create("Config", "Copy a Gaven Menu setup first.", "OK")->show();
            return;
        }
        for (auto& f : FEATURES) put(f.key, false);
        while (in >> word) for (auto& f : FEATURES) if (word == f.key) put(f.key, true);
        FLAlertLayer::create("Config", "Setup loaded!", "OK")->show();
    }
    void onSpot(CCObject*) {
        int next = (Mod::get()->getSavedValue<int>("button-pos") + 1) % 3;
        Mod::get()->setSavedValue<int>("button-pos", next);
        FLAlertLayer::create("GM Button", "It moves next time you pause.", "OK")->show();
    }
public:
    static HomePopup* create() {
        auto ret = new HomePopup();
        if (ret->init()) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }
};

static void addOpenButton(CCNode* parent, CCObject* target, SEL_MenuHandler callback) {
    auto face = CCNode::create();
    face->setContentSize({ 44.f, 44.f });
    auto logo = createModLogo(Mod::get());
    float base = 42.f / logo->getContentSize().width;
    logo->setScale(base);
    logo->setPosition({ 22.f, 22.f });
    logo->runAction(CCRepeatForever::create(CCSequence::create(
        CCScaleTo::create(0.8f, base * 1.1f), CCScaleTo::create(0.8f, base), nullptr)));
    face->addChild(logo);
    auto button = CCMenuItemSpriteExtra::create(face, target, callback);
    auto menu = CCMenu::create();
    menu->addChild(button);
    auto win = CCDirector::get()->getWinSize();
    int spot = Mod::get()->getSavedValue<int>("button-pos"); // left, right, top
    menu->setPosition({ spot == 1 ? win.width - 35.f : spot == 2 ? win.width / 2.f : 35.f,
        spot == 2 ? win.height - 28.f : win.height / 2.f });
    parent->addChild(menu, 100);
}

class $modify(GavenMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        addOpenButton(this, this, menu_selector(GavenMenuLayer::onGaven));
        if (on("menu-sparkle")) {
            auto win = CCDirector::get()->getWinSize();
            for (int i = 0; i < 18; i++) {
                auto gem = CCDrawNode::create();
                auto c = EDGES[edgeIndex(i % 2)];
                float size = 3.f + i % 4;
                CCPoint v[] = { { 0.f, size }, { size, 0.f }, { 0.f, -size }, { -size, 0.f } };
                gem->drawPolygon(v, 4, ccc4f(c.r / 400.f, c.g / 400.f, c.b / 400.f, 0.6f), 0.f, ccc4f(0.f, 0.f, 0.f, 0.f));
                gem->setPosition({ std::fmod(i * 97.f, win.width), std::fmod(i * 61.f, win.height) });
                float time = 2.f + i % 3;
                gem->runAction(CCRepeatForever::create(CCSequence::create(
                    CCMoveBy::create(time, { 0.f, 25.f }), CCMoveBy::create(time, { 0.f, -25.f }), nullptr)));
                this->addChild(gem, -1);
            }
        }
        return true;
    }
    void onGaven(CCObject*) { HomePopup::create()->show(); }
};

class $modify(GavenPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        addOpenButton(this, this, menu_selector(GavenPauseLayer::onGaven));
    }
    void onGaven(CCObject*) { HomePopup::create()->show(); }
};

// some level numbers are protected values, others are plain numbers
static int levelNumber(auto& v) {
    if constexpr (requires { v.value(); }) return v.value();
    else return static_cast<int>(v);
}
static std::pair<char const*, ccColor3B> levelDifficulty(GJGameLevel* level) {
    int id = levelNumber(level->m_levelID);
    bool official = id > 0 && id < 128;
    if (levelNumber(level->m_autoLevel)) return { "Auto", {255, 190, 80} };
    if (levelNumber(level->m_demon) > 0 && !official) {
        switch (levelNumber(level->m_demonDifficulty)) {
            case 3: return { "Easy Demon", {190, 120, 255} };
            case 4: return { "Medium Demon", {255, 100, 220} };
            case 5: return { "Insane Demon", {255, 70, 130} };
            case 6: return { "Extreme Demon", {255, 40, 40} };
            default: return { "Hard Demon", {255, 90, 90} };
        }
    }
    int votes = levelNumber(level->m_ratings);
    int stars = votes > 0 ? levelNumber(level->m_ratingsSum) / votes : levelNumber(level->m_difficulty);
    switch (stars) {
        case 1: return { "Easy", {90, 200, 255} };
        case 2: return { "Normal", {90, 255, 120} };
        case 3: return { "Hard", {255, 220, 60} };
        case 4: return { "Harder", {255, 140, 40} };
        case 5: return { "Insane", {255, 100, 200} };
        case 6: return { "Demon", {255, 60, 60} };
        default: return { "Unrated", {200, 200, 200} };
    }
}

static void useLowDetail(auto* level) {
    if constexpr (requires { level->m_lowDetailModeToggled; }) level->m_lowDetailModeToggled = true;
}
static bool playerHolding(auto* player) {
    if constexpr (requires { player->m_holdingButtons; }) {
        if (!player) return false;
        auto it = player->m_holdingButtons.find(1);
        return it != player->m_holdingButtons.end() && it->second;
    }
    else return false;
}

class $modify(GavenPlayLayer, PlayLayer) {
    struct Fields {
        bool cheated = false, hit = false;
        int attempts = 0, frames = 0, hits = 0;
        float fps = 60.f, refresh = 1.f, time = 0.f, best = 0.f;
        bool practiced = false, colored = false;
        ccColor3B color1, color2;
        CCDrawNode* trail = nullptr;
        std::deque<CCPoint> points;
        CCLayerColor *top = nullptr, *bottom = nullptr, *night = nullptr, *bar = nullptr, *key = nullptr;
        CCLabelBMFont* mark = nullptr;
        CCDrawNode* fx = nullptr;
        CCLabelBMFont *big = nullptr, *pop = nullptr;
        int mile = 0;
        float run = 0.f;
        bool hidden = false;
        float deadFor = 0.f;
        std::vector<GameObject*> starts; // StartPos objects in this level
        int startIndex = 0;
        bool switched = false;
        CCLabelBMFont* diff = nullptr;
        CCSprite* face = nullptr;
        CCDrawNode* keyDraw = nullptr;
        CCLabelBMFont* keyCount = nullptr;
        CCLabelBMFont* keyCps = nullptr;
        int peak = 0;
        float press = 0.f;
        int lastClicks = 0;
        std::deque<std::pair<float, float>> bars; // start, end (-1 while held)
        int seen[12] = {}, lastWindow = 0;
        CCLabelBMFont* rows[10] = {};
        CCLabelBMFont *ms = nullptr, *progress = nullptr;
        std::vector<CCPoint> deathSpots;
        CCLabelBMFont* hud = nullptr;
        CCLayerColor* flash = nullptr;
    };

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (on("auto-ldm") && level) useLowDetail(level);
        return PlayLayer::init(level, dontCreateObjects);
    }

    void addObject(GameObject* object) {
        PlayLayer::addObject(object);
        if (object && object->m_objectID == 31) m_fields->starts.push_back(object);
    }

    void resetLevel() {
        if (s_fwRequest && !m_isPracticeMode) {
            s_fwRequest = false;
            if (!s_picked) loadMacro(m_level->m_levelID.value());
            s_fwBase = s_macro;
            s_fwPresses.clear();
            for (size_t i = 0; i < s_fwBase.size(); i++) {
                auto& in = s_fwBase[i];
                s_fwPresses.push_back(i);
            }
            if (s_fwPresses.empty()) s_fwSummary = "Record a run of this level first.";
            else {
                s_fw = true;
                s_armed = 2;
                s_fwStart = m_fields->time;
                s_fwResults.clear();
                s_fwClick = -1;
                s_fwDir = -1;
                s_fwShift = s_fwGood = 1;
                s_fwTarget = s_fwBase.back().tick + 60;
            }
        }
        s_fwDead = s_fwPassed = false;
        s_bot = m_isPracticeMode && s_armed != 1 ? 0 : s_armed;
        m_fields->cheated = cheating();
        m_fields->attempts++;
        m_fields->frames = m_fields->hits = 0;
        s_clicks = 0;
        s_recent.clear();
        s_held = false;
        s_counted = s_wasHeld = false;
        m_fields->points.clear();
        m_fields->mile = 0;
        m_fields->bars.clear();
        m_fields->lastClicks = 0;
        m_fields->peak = 0;
        for (int i = 0; i < 12; i++) m_fields->seen[i] = 0;
        m_fields->lastWindow = 0;
        m_fields->run = 0.f;
        if (m_fields->trail) m_fields->trail->clear();
        PlayLayer::resetLevel();
        s_tick = 0;
        s_next = 0;
        if (s_bot == 2) {
            s_feeding = true;
            this->handleButton(false, 1, true);
            this->handleButton(false, 1, false);
            s_feeding = false;
        }
        int level = m_level->m_levelID.value();
        if (s_picked) s_macroLevel = level;
        if (s_bot == 1) {
            int now = m_gameState.m_currentProgress; // 0, or the checkpoint
            std::erase_if(s_macro, [&](auto& in) { return now == 0 || in.tick >= now || s_macroLevel != level; });
            if (!s_macro.empty() && s_macro.back().down)
                s_macro.push_back({ now, false, s_macro.back().button, s_macro.back().p1 });
            s_picked = false;
            s_macroLevel = level;
        } else if (s_bot == 2 && (s_macro.empty() || s_macroLevel != level)) loadMacro(level);
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (s_fw && (s_fwDead || s_fwPassed)) {
            fwAdvance(s_fwPassed);
            bool done = !s_fw;
            this->resetLevel();
            if (done && s_armed == 2) {
                auto msg = fmt::format("Analysis done - playback starting ({} clicks)", s_fwResults.size());
                Notification::create(msg, NotificationIcon::Success)->show();
            } else if (done) FLAlertLayer::create("Frame Windows", s_fwSummary, "OK")->show();
            return;
        }
        if (s_fwShow && m_player1) {
            auto color = fwColor(s_fwShow);
            auto col = ccc4f(color.r / 255.f, color.g / 255.f, color.b / 255.f, 1.f);
            auto ring = CCDrawNode::create();
            for (int i = 0; i < 24; i++) {
                float t = i * 0.2618f, u = t + 0.2618f;
                ring->drawSegment({ std::cos(t) * 22.f, std::sin(t) * 22.f },
                    { std::cos(u) * 22.f, std::sin(u) * 22.f }, 1.2f, col);
            }
            ring->setPosition(m_player1->getPosition());
            ring->setScale(0.5f);
            ring->runAction(CCSequence::create(CCEaseExponentialOut::create(CCScaleTo::create(0.5f, 1.f)),
                CCDelayTime::create(0.8f), CCCallFunc::create(ring, callfunc_selector(CCNode::removeFromParent)), nullptr));
            m_objectLayer->addChild(ring, 100);
            auto text = fmt::format("{}{}", s_fwShow, s_fwShow >= 20 ? "+" : "");
            auto tag = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
            tag->setScale(0.55f);
            tag->setColor(color);
            tag->setPosition(m_player1->getPosition() + ccp(34.f, 14.f));
            m_objectLayer->addChild(tag, 101);
            tag->runAction(CCSequence::create(CCDelayTime::create(1.2f), CCFadeOut::create(0.4f),
                CCCallFunc::create(tag, callfunc_selector(CCNode::removeFromParent)), nullptr));
            m_fields->seen[std::min(s_fwShow, 11)]++;
            m_fields->lastWindow = s_fwShow;
            s_fwShow = 0;
        }
        auto f = m_fields.self();
        if (cheating() || f->switched) f->cheated = true;
        if (on("instant-respawn") && !s_fw && m_player1 && m_player1->m_isDead) {
            f->deadFor += CCDirector::get()->getDeltaTime();
            if (f->deadFor > 0.1f) {
                f->deadFor = 0.f;
                this->resetLevel();
                return;
            }
        } else f->deadFor = 0.f;
        if (m_attemptLabel) m_attemptLabel->setVisible(!on("hide-attempts"));
        if (on("hide-bar") && m_progressBar) m_progressBar->setVisible(false);
        if (on("accurate-percent") && m_percentageLabel) {
            auto text = fmt::format("{:.2f}%", this->getCurrentPercent());
            m_percentageLabel->setString(text.c_str());
        }

        auto size = CCDirector::get()->getWinSize();
        if (!f->hud) {
            f->hud = CCLabelBMFont::create("", "bigFont.fnt");
            f->hud->setScale(0.35f);
            f->hud->setOpacity(180);
            f->hud->setAnchorPoint({ 0.f, 1.f });
            f->hud->setPosition({ 5.f, size.height - 5.f });
            this->addChild(f->hud, 1000);
            f->flash = CCLayerColor::create(ccc4(255, 0, 0, 0), size.width, size.height);
            this->addChild(f->flash, 999);
            auto make = [this](float x, float y, float scale) {
                auto label = CCLabelBMFont::create("", "bigFont.fnt");
                label->setScale(scale);
                label->setAnchorPoint({ 0.f, 0.5f });
                label->setPosition({ x, y });
                this->addChild(label, 1003);
                return label;
            };
            for (int i = 0; i < 10; i++) f->rows[i] = make(6.f, size.height - 28.f - i * 11.f, 0.3f);
            f->ms = make(6.f, size.height - 142.f, 0.28f);
            f->progress = make(size.width / 2, size.height - 30.f, 0.4f);
            f->progress->setAnchorPoint({ 0.5f, 0.5f });
            f->diff = make(6.f, size.height - 11.f, 0.45f);
            auto rating = levelDifficulty(m_level);
            f->diff->setString(rating.first);
            f->diff->setColor(rating.second);
            // the game's own difficulty faces, numbered 00 to 10
            static constexpr char const* FACES[] = { "Unrated", "Easy", "Normal", "Hard", "Harder",
                "Insane", "Hard Demon", "Easy Demon", "Medium Demon", "Insane Demon", "Extreme Demon" };
            std::string_view name = rating.first;
            std::string frame = "difficulty_auto_btn_001.png";
            for (int i = 0; i < 11; i++) {
                if (name == FACES[i]) frame = fmt::format("difficulty_{:02}_btn_001.png", i);
            }
            if (name == "Demon") frame = "difficulty_06_btn_001.png";
            f->face = CCSprite::createWithSpriteFrameName(frame.c_str());
            if (f->face) {
                f->face->setScale(28.f / f->face->getContentSize().height);
                f->face->setPosition({ 20.f, size.height - 18.f });
                this->addChild(f->face, 1003);
                f->diff->setPosition({ 38.f, size.height - 18.f });
            }
            f->keyDraw = CCDrawNode::create();
            this->addChild(f->keyDraw, 1003);
            f->keyCount = make(size.width - 32.f, 32.f, 0.4f);
            f->keyCount->setAnchorPoint({ 0.5f, 0.5f });
            f->keyCps = make(size.width - 46.f, 8.f, 0.28f);
            f->keyCps->setAnchorPoint({ 0.5f, 0.5f });
            auto layer = [this](ccColor4B c, float w, float h, float x, float y, int z) {
                auto node = CCLayerColor::create(c, w, h);
                node->setPosition({ x, y });
                this->addChild(node, z);
                return node;
            };
            f->night = layer(ccc4(0, 0, 30, 90), size.width, size.height, 0.f, 0.f, 990);
            f->top = layer(ccc4(0, 0, 0, 255), size.width, 22.f, 0.f, size.height - 22.f, 991);
            f->bottom = layer(ccc4(0, 0, 0, 255), size.width, 22.f, 0.f, 0.f, 991);
            f->bar = layer(ccc4(255, 255, 255, 230), 0.f, 3.f, 0.f, 0.f, 1001);
            f->key = layer(ccc4(255, 255, 255, 60), 44.f, 44.f, size.width - 54.f, 10.f, 1001);
            f->mark = CCLabelBMFont::create("Gaven Menu", "goldFont.fnt");
            f->mark->setScale(0.45f);
            f->mark->setOpacity(160);
            f->mark->setAnchorPoint({ 1.f, 1.f });
            f->mark->setPosition({ size.width - 6.f, size.height - 14.f });
            this->addChild(f->mark, 1001);
            f->trail = CCDrawNode::create();
            m_objectLayer->addChild(f->trail, 10);
            f->fx = CCDrawNode::create();
            this->addChild(f->fx, 998);
            f->big = CCLabelBMFont::create("", "bigFont.fnt");
            f->big->setPosition({ size.width / 2, size.height - 45.f });
            f->big->setOpacity(90);
            this->addChild(f->big, 997);
            f->pop = CCLabelBMFont::create("", "goldFont.fnt");
            f->pop->setPosition({ size.width / 2, size.height * 0.68f });
            f->pop->setOpacity(0);
            this->addChild(f->pop, 1002);
        }

        f->frames++;
        if (f->hit) f->hits++;
        float real = CCDirector::get()->getDeltaTime();
        f->time += real;
        s_time = f->time;
        while (!s_recent.empty() && s_time - s_recent.front() > 1.f) s_recent.pop_front();

        if (!f->practiced) {
            f->practiced = true;
            if (on("auto-practice") && !m_isPracticeMode) this->togglePracticeMode(true);
        }
        bool red = f->hit && on("noclip-flash");
        bool disco = on("disco");
        f->flash->setColor(red || !disco ? ccColor3B{255, 0, 0} : hue(f->time * 0.25f));
        f->flash->setOpacity(red ? 70 : disco ? 30 : 0);

        if ((on("rainbow-player") || on("custom-colors")) && m_player1) {
            if (!f->colored) {
                f->color1 = m_player1->m_playerColor1;
                f->color2 = m_player1->m_playerColor2;
                f->colored = true;
            }
            bool rainbow = on("rainbow-player"); // custom uses the two outline colors
            m_player1->setColor(rainbow ? hue(f->time * 0.5f) : EDGES[edgeIndex(0)]);
            m_player1->setSecondColor(rainbow ? hue(f->time * 0.5f + 0.5f) : EDGES[edgeIndex(1)]);
        } else if (f->colored && m_player1) {
            m_player1->setColor(f->color1);
            m_player1->setSecondColor(f->color2);
            f->colored = false;
        }
        f->hud->setColor(on("rainbow-hud") ? hue(f->time * 0.3f) : ccColor3B{255, 255, 255});
        f->best = std::max(f->best, static_cast<float>(this->getCurrentPercent()));

        f->run += real;
        f->big->setVisible(on("big-percent"));
        int mile = static_cast<int>(this->getCurrentPercent()) / 25;
        if (mile > f->mile && mile < 4) {
            f->mile = mile;
            if (on("milestones")) {
                auto msg = fmt::format("{}%!", mile * 25);
                f->pop->setString(msg.c_str());
                f->pop->stopAllActions();
                f->pop->runAction(CCSequence::create(CCFadeIn::create(0.1f),
                    CCDelayTime::create(0.7f), CCFadeOut::create(0.4f), nullptr));
            }
        }
        f->fx->clear();
        if (on("border")) {
            auto c = hue(f->time * 0.2f);
            auto col = ccc4f(c.r / 255.f, c.g / 255.f, c.b / 255.f, 1.f);
            CCPoint q[] = { {1.f, 1.f}, {size.width - 1.f, 1.f},
                {size.width - 1.f, size.height - 1.f}, {1.f, size.height - 1.f} };
            for (int i = 0; i < 4; i++) f->fx->drawSegment(q[i], q[(i + 1) % 4], 2.f, col);
        }
        if (on("snow")) {
            for (int i = 0; i < 40; i++) {
                float x = std::fmod(i * 97.f + std::sin(f->time + i) * 15.f + size.width, size.width);
                float y = size.height - std::fmod(f->time * (20.f + i % 5 * 9.f) + i * 53.f, size.height);
                f->fx->drawDot({ x, y }, 1.f + i % 3 * 0.5f, ccc4f(0.7f, 0.7f, 0.7f, 0.7f));
            }
        }

        bool hide = on("hide-player");
        if (hide || f->hidden) {
            if (m_player1) m_player1->setVisible(!hide);
            if (m_player2 && m_gameState.m_isDualMode) m_player2->setVisible(!hide);
            f->hidden = hide;
        }
        if (on("no-rotation") && m_player1) m_player1->setRotation(0.f);

        bool overview = s_bot == 2 && !s_fw && !s_fwResults.empty();
        for (int i = 0; i < 10; i++) {
            f->rows[i]->setVisible(overview);
            if (!overview) continue;
            int n = 10 - i; // top row is 11+, then 9-10, 8 ... 1
            std::string name = i == 0 ? "11+" : i == 1 ? "9-10" : std::to_string(n);
            int count = i == 0 ? f->seen[11] : i == 1 ? f->seen[9] + f->seen[10] : f->seen[n];
            auto row = fmt::format("{}:   {}", name, count);
            f->rows[i]->setString(row.c_str());
            f->rows[i]->setColor(fwColor(i == 0 ? 11 : n));
        }
        f->ms->setVisible(overview && f->lastWindow);
        if (f->lastWindow) {
            auto info = fmt::format("{:.2f}ms  {}Hz", f->lastWindow * 1000.f / 240.f, 240 / f->lastWindow);
            f->ms->setString(info.c_str());
        }
        f->hud->setPositionX(overview ? 75.f : 5.f);
        f->diff->setVisible(on("difficulty"));
        if (f->face) f->face->setVisible(on("difficulty"));
        float shift = on("difficulty") ? 18.f : 0.f;
        for (int i = 0; i < 10; i++) f->rows[i]->setPositionY(size.height - 28.f - shift - i * 11.f);
        f->ms->setPositionY(size.height - 142.f - shift);
        // labels move down so they don't cover the marker
        f->hud->setPositionY(size.height - (on("difficulty") ? 36.f : 5.f));
        f->progress->setVisible(s_fw);
        if (s_fw) {
            int done = std::max(s_fwClick, 0), count = static_cast<int>(s_fwPresses.size());
            int eta = done ? static_cast<int>((f->time - s_fwStart) / done * (count - done)) : 0;
            auto line = done ? fmt::format("Analysis {}/{} - ETA {}s", done, count, eta)
                : std::string("Checking the replay...");
            f->progress->setString(line.c_str());
            f->progress->setColor(hue(f->time * 0.5f));
        }

        f->night->setVisible(on("night"));
        f->top->setVisible(on("cinema"));
        f->bottom->setVisible(on("cinema"));
        f->mark->setVisible(on("watermark"));
        f->bar->setVisible(on("neon-bar"));
        f->bar->setColor(accent());
        float done = std::clamp(static_cast<float>(this->getCurrentPercent()) / 100.f, 0.f, 1.f);
        f->bar->setContentSize({ size.width * done, 3.f });
        if (s_fw && !s_fwPresses.empty()) { // rainbow analysis progress
            f->bar->setVisible(true);
            f->bar->setColor(hue(f->time * 0.5f));
            float part = std::max(s_fwClick, 0) / static_cast<float>(s_fwPresses.size());
            f->bar->setContentSize({ size.width * part, 5.f });
        }
        // key style: 0 = latest, 1 = version 2, 2 = version 1
        int style = std::clamp<int>(Mod::get()->getSavedValue<int>("key-style"), 0, 2);
        bool keys = on("keys");
        bool held = s_held || playerHolding(m_player1);
        f->key->setVisible(keys && style == 2);
        f->key->setColor(held ? accent() : ccColor3B{255, 255, 255});
        f->key->setOpacity(held ? 230 : 60);
        f->keyCount->setVisible(keys && style != 2);
        f->keyCps->setVisible(keys && style == 0);
        f->keyDraw->clear();
        if (s_clicks != f->lastClicks) { // catches taps shorter than a frame
            if (!f->bars.empty() && f->bars.back().second < 0.f) f->bars.back().second = f->time;
            if (s_clicks > f->lastClicks) f->bars.push_back({ f->time, -1.f });
            f->lastClicks = s_clicks;
        }
        if (held && (f->bars.empty() || f->bars.back().second >= 0.f))
            f->bars.push_back({ f->time, -1.f }); // a hold with no new click
        if (!held && !f->bars.empty() && f->bars.back().second < 0.f)
            f->bars.back().second = f->time + 0.03f;
        f->press += ((held ? 1.f : 0.f) - f->press) * std::min(1.f, real * 18.f);
        while (!f->bars.empty() && f->bars.front().second >= 0.f && f->time - f->bars.front().second > 1.f)
            f->bars.pop_front();
        if (keys && style == 1) {
            float cx = size.width - 32.f, cy = 32.f;
            auto base = accent();
            auto tint = [&](float a) {
                return ccc4f(base.r / 255.f * a, base.g / 255.f * a, base.b / 255.f * a, a);
            };
            auto square = [&](float y0, float y1, float half, ccColor4F fill, float width, ccColor4F edge) {
                CCPoint v[] = { { cx - half, y0 }, { cx + half, y0 }, { cx + half, y1 }, { cx - half, y1 } };
                f->keyDraw->drawPolygon(v, 4, fill, width, edge);
            };
            for (auto& bar : f->bars) {
                float top = std::min(58.f + (f->time - bar.first) * 120.f, 180.f);
                float low = 58.f + (bar.second < 0.f ? 0.f : std::max(0.f, f->time - bar.second) * 120.f);
                float fade = std::clamp(1.f - (low - 58.f) / 120.f, 0.f, 1.f);
                if (top > low) square(low, top, 9.f, tint(0.7f * fade), 0.8f, tint(fade));
                float age = f->time - bar.first;
                if (age < 0.35f) {
                    float grow = 22.f + age * 60.f;
                    square(cy - grow, cy + grow, grow, tint(0.f), 1.2f, tint(1.f - age / 0.35f));
                }
            }
            float half = 22.f - 4.f * f->press;
            square(cy - half, cy + half, half, tint(0.15f + 0.75f * f->press), 1.5f, tint(1.f));
            auto count = std::to_string(s_clicks);
            f->keyCount->setPosition({ cx, cy });
            f->keyCount->setString(count.c_str());
            f->keyCount->setScale(0.4f + 0.15f * f->press);
        }
        if (keys && style == 0) {
            float cx = size.width - 34.f, cy = 40.f;
            auto paint = [](ccColor3B c, float a) {
                return ccc4f(c.r / 255.f * a, c.g / 255.f * a, c.b / 255.f * a, a);
            };
            auto box = [&](float x, float y0, float y1, float half, ccColor4F fill, float width, ccColor4F edge) {
                // rounded corners: four points around each corner
                float round = std::min(half * 0.35f, (y1 - y0) * 0.4f);
                if (round < 0.2f) return;
                CCPoint v[16];
                for (int i = 0; i < 16; i++) {
                    int corner = i / 4;
                    float a = (corner + (i % 4) / 3.f) * 1.5708f;
                    float px = corner == 0 || corner == 3 ? x + half - round : x - half + round;
                    float py = corner < 2 ? y1 - round : y0 + round;
                    v[i] = CCPoint(px + std::cos(a) * round, py + std::sin(a) * round);
                }
                f->keyDraw->drawPolygon(v, 16, fill, width, edge);
            };
            auto live = held ? hue(f->time * 0.8f) : accent();
            for (auto& bar : f->bars) {
                auto color = hue(bar.first * 0.45f); // each tap gets its own color
                float top = std::min(cy + 28.f + (f->time - bar.first) * 140.f, 210.f);
                float low = cy + 28.f + (bar.second < 0.f ? 0.f : std::max(0.f, f->time - bar.second) * 140.f);
                float fade = std::clamp(1.f - (low - cy - 28.f) / 140.f, 0.f, 1.f);
                if (top > low) {
                    box(cx, low - 2.f, top + 2.f, 13.f, paint(color, 0.2f * fade), 0.f, paint(color, 0.f));
                    box(cx, low, top, 9.f, paint(color, 0.75f * fade), 0.8f, paint(color, fade));
                }
                float age = f->time - bar.first;
                if (age < 0.4f) {
                    float left = 1.f - age / 0.4f, grow = 22.f + age * 70.f;
                    box(cx, cy - grow, cy + grow, grow, paint(color, 0.f), 1.5f * left, paint(color, left));
                    for (int i = 0; i < 6; i++) { // a few sparks
                        float angle = i * 1.0472f + bar.first * 3.f, far = 24.f + age * 120.f;
                        f->keyDraw->drawDot({ cx + std::cos(angle) * far, cy + std::sin(angle) * far },
                            2.8f * left, paint(color, left));
                    }
                }
            }
            float half = 22.f - 4.f * f->press;
            for (int i = 3; i >= 1; i--) { // soft glow
                float wide = half + i * 3.f;
                box(cx, cy - wide, cy + wide, wide, paint(live, (0.04f + 0.08f * f->press) / i), 0.f, paint(live, 0.f));
            }
            box(cx, cy - half, cy + half, half, paint(live, 0.15f + 0.75f * f->press), 1.8f, paint(live, 1.f));
            auto count = std::to_string(s_clicks);
            f->keyCount->setPosition({ cx, cy });
            f->keyCount->setString(count.c_str());
            f->keyCount->setScale(0.4f + 0.18f * f->press);
            f->peak = std::max(f->peak, static_cast<int>(s_recent.size()));
            auto cps = fmt::format("{} CPS  max {}", s_recent.size(), f->peak);
            f->keyCps->setString(cps.c_str());
            f->keyCps->setColor(live);
        }

        f->trail->clear();
        if (on("rainbow-trail") && m_player1) {
            f->points.push_front(m_player1->getPosition());
            if (f->points.size() > 30) f->points.pop_back();
            for (size_t i = 0; i < f->points.size(); i++) {
                float fade = 1.f - i / 30.f;
                auto c = hue(f->time + i / 30.f);
                f->trail->drawDot(f->points[i], 6.f * fade,
                    ccc4f(c.r / 255.f * fade, c.g / 255.f * fade, c.b / 255.f * fade, fade));
            }
        } else f->points.clear();

        if (on("death-marks")) {
            for (auto& spot : f->deathSpots) f->trail->drawDot(spot, 5.f, ccc4f(0.8f, 0.f, 0.f, 0.8f));
        }
        if (on("lines") && m_player1) {
            auto p = m_player1->getPosition();
            auto col = ccc4f(0.5f, 0.5f, 0.5f, 0.5f);
            f->trail->drawSegment({ p.x - 700.f, p.y }, { p.x + 700.f, p.y }, 0.5f, col);
            f->trail->drawSegment({ p.x, p.y - 400.f }, { p.x, p.y + 400.f }, 0.5f, col);
        }
        if (on("rings") && m_player1) {
            auto p = m_player1->getPosition();
            for (float clicked : s_recent) {
                float age = f->time - clicked;
                if (age > 0.3f) continue;
                float radius = 12.f + age * 120.f, fade = 1.f - age / 0.3f;
                auto col = ccc4f(fade, fade, fade, fade);
                for (int i = 0; i < 16; i++) {
                    float a = i * 0.3927f, b = a + 0.3927f;
                    f->trail->drawSegment({ p.x + std::cos(a) * radius, p.y + std::sin(a) * radius },
                        { p.x + std::cos(b) * radius, p.y + std::sin(b) * radius }, 0.8f, col);
                }
            }
        }

        if (on("obj-hitbox") && m_player1) { // only objects near you, to stay fast
            float px = m_player1->getPositionX();
            for (auto object : CCArrayExt<GameObject*>(m_objects)) {
                float dx = object->getPositionX() - px;
                if (dx < -250.f || dx > 500.f || object->m_objectType == GameObjectType::Decoration) continue;
                auto box = object->getObjectRect();
                CCPoint v[] = {
                    { box.getMinX(), box.getMinY() }, { box.getMaxX(), box.getMinY() },
                    { box.getMaxX(), box.getMaxY() }, { box.getMinX(), box.getMaxY() }
                };
                bool danger = object->m_objectType == GameObjectType::Hazard;
                f->trail->drawPolygon(v, 4, ccc4f(0.f, 0.f, 0.f, 0.f), 0.5f,
                    danger ? ccc4f(1.f, 0.2f, 0.2f, 1.f) : ccc4f(0.2f, 0.5f, 1.f, 1.f));
            }
        }
        if (on("hitbox") && m_player1) {
            auto box = m_player1->getObjectRect();
            CCPoint v[] = {
                { box.getMinX(), box.getMinY() }, { box.getMaxX(), box.getMinY() },
                { box.getMaxX(), box.getMaxY() }, { box.getMinX(), box.getMaxY() }
            };
            f->trail->drawPolygon(v, 4, ccc4f(0.f, 0.f, 0.f, 0.f), 0.6f, ccc4f(1.f, 0.f, 0.f, 1.f));
        }
        f->hit = false;

        if (real > 0.f) f->fps += (1.f / real - f->fps) * 0.05f;

        bool clean = on("record-mode"); // hides every overlay for recording
        f->hud->setVisible(!clean);
        if (clean) {
            CCNode* overlays[] = { f->mark, f->diff, f->face, f->keyDraw, f->keyCount, f->keyCps,
                f->key, f->big, f->bar, f->progress, f->ms };
            for (auto node : overlays) if (node) node->setVisible(false);
            for (auto row : f->rows) row->setVisible(false);
        } else f->keyDraw->setVisible(true);
        // redraw text only 10 times a second
        f->refresh += real;
        if (f->refresh < 0.1f) return;
        f->refresh = 0.f;
        std::string text;
        auto big = fmt::format("{:.0f}%", this->getCurrentPercent());
        f->big->setString(big.c_str());
        if (on("level-id")) text += fmt::format("ID: {}\n", levelNumber(m_level->m_levelID));
        if (on("creator")) text += fmt::format("By: {}\n", m_level->m_creatorName);
        if (on("objects")) text += fmt::format("Objects: {}\n", levelNumber(m_level->m_objectCount));
        if (on("physics") && m_player1) text += fmt::format("Y Speed: {:.2f}\nGravity: {}\n",
            static_cast<double>(m_player1->m_yVelocity), m_player1->m_isUpsideDown ? "Flipped" : "Normal");
        if (on("frametime")) text += fmt::format("Frame: {:.1f}ms\n", 1000.f / std::max(f->fps, 1.f));
        if (on("total-deaths")) text += fmt::format("Total Deaths: {}\n",
            Mod::get()->getSavedValue<int>("total-deaths-count"));
        if (on("completions")) text += fmt::format("Completions: {}\n",
            Mod::get()->getSavedValue<int>("completions-count"));
        if (on("hud-mode") && m_player1) {
            auto p = m_player1;
            auto mode = p->m_isShip ? "Ship" : p->m_isBall ? "Ball" : p->m_isBird ? "UFO"
                : p->m_isDart ? "Wave" : p->m_isRobot ? "Robot" : p->m_isSpider ? "Spider"
                : p->m_isSwing ? "Swing" : "Cube";
            text += fmt::format("Mode: {}\n", mode);
        }
        if (on("hud-run")) text += fmt::format("Run: {:.1f}s\n", f->run);
        if (on("hud-x") && m_player1) text += fmt::format("X: {:.0f}\n", m_player1->getPositionX());
        if (on("hud-speed")) text += fmt::format("Speed: {:.2f}x\n", speed());
        if (on("hud-name")) text += fmt::format("{}\n", m_level->m_levelName);
        if (on("hud-fps")) text += fmt::format("FPS: {:.0f}\n", f->fps);
        if (on("hud-clock")) {
            std::time_t now = std::time(nullptr);
            char buf[16];
            std::strftime(buf, sizeof(buf), "%H:%M", std::localtime(&now));
            text += fmt::format("Time: {}\n", buf);
        }
        if (on("hud-attempts")) text += fmt::format("Attempt: {}\n", f->attempts);
        if (on("hud-percent")) text += fmt::format("{:.2f}%\n", this->getCurrentPercent());
        if (on("hud-clicks")) text += fmt::format("Clicks: {}\n", s_clicks);
        if (on("hud-accuracy"))
            text += fmt::format("Accuracy: {:.2f}%\n", 100.f - 100.f * f->hits / f->frames);
        if (on("hud-cps")) text += fmt::format("CPS: {}\n", s_recent.size());
        if (on("hud-best")) text += fmt::format("Best: {}% (now {:.0f}%)\n",
            m_level->m_normalPercent.value(), f->best);
        if (on("hud-deaths")) text += fmt::format("Deaths: {}\n", s_deaths);
        if (on("hud-session")) {
            int secs = static_cast<int>(f->time);
            text += fmt::format("Session: {}:{:02}\n", secs / 60, secs % 60);
        }
        if (s_fw) text += fmt::format("Measuring input {}/{}\n", s_fwClick + 1, s_fwPresses.size());
        if (s_bot) text += s_bot == 1 ? "Bot Recording\n" : "Bot Playing\n";
        if (f->cheated) text += "Safe Mode\n";
        f->hud->setString(text.c_str());
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (s_fw && object != m_anticheatSpike) {
            if (!s_fwPassed) s_fwDead = true;
            return; // no death animation or saving during a trial
        }
        bool tooMany = on("noclip-limit") && m_fields->frames > 120
            && m_fields->hits * 10 > m_fields->frames;
        if (object != m_anticheatSpike && on("noclip") && !tooMany) {
            m_fields->cheated = true;
            m_fields->hit = true;
            return;
        }
        bool testMode = m_isTestMode;
        if (m_fields->cheated) m_isTestMode = true;
        auto& spots = m_fields->deathSpots;
        if (object != m_anticheatSpike && player
            && (spots.empty() || ccpDistance(spots.back(), player->getPosition()) > 5.f)) {
            if (spots.size() >= 100) spots.erase(spots.begin());
            spots.push_back(player->getPosition());
        }
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = testMode;
    }

    void onQuit() {
        if (s_fw) {
            s_macro = s_fwBase;
            s_fw = false;
            s_bot = s_armed = 0;
        }
        PlayLayer::onQuit();
    }

    void levelComplete() {
        if (s_fw) {
            if (!s_fwDead) s_fwPassed = true;
            return;
        }
        bool testMode = m_isTestMode;
        if (m_fields->cheated || cheating()) m_isTestMode = true;
        if (s_bot == 1) {
            saveMacro();
            s_bot = s_armed = 0;
        }
        if (!m_isTestMode && !m_isPracticeMode) { // save the win in the history
            char date[16];
            std::time_t today = std::time(nullptr);
            std::strftime(date, sizeof(date), "%m/%d", std::localtime(&today));
            auto history = fmt::format("{}  {}\n{}", date, m_level->m_levelName,
                Mod::get()->getSavedValue<std::string>("history"));
            size_t end = 0;
            for (int i = 0; i < 8 && end < history.size(); i++) end = history.find('\n', end) + 1;
            Mod::get()->setSavedValue<std::string>("history", history.substr(0, end));
        }
        if (on("fireworks")) {
            auto win = CCDirector::get()->getWinSize();
            for (int n = 0; n < 8; n++) {
                auto burst = CCDrawNode::create();
                auto c = hue(n * 0.13f);
                auto col = ccc4f(c.r / 255.f, c.g / 255.f, c.b / 255.f, 1.f);
                for (int i = 0; i < 16; i++) {
                    float a = i * 0.3927f;
                    burst->drawSegment({ std::cos(a) * 14.f, std::sin(a) * 14.f },
                        { std::cos(a) * 30.f, std::sin(a) * 30.f }, 1.5f, col);
                }
                burst->setPosition({ win.width * (0.15f + (n * 37 % 70) / 100.f),
                    win.height * (0.4f + (n * 23 % 50) / 100.f) });
                burst->setScale(0.1f);
                burst->setVisible(false);
                burst->runAction(CCSequence::create(CCDelayTime::create(n * 0.18f), CCShow::create(),
                    CCEaseExponentialOut::create(CCScaleTo::create(0.6f, 1.6f)),
                    CCCallFunc::create(burst, callfunc_selector(CCNode::removeFromParent)), nullptr));
                this->addChild(burst, 2000);
            }
        }
        if (!m_isTestMode && !m_isPracticeMode) // real wins only
            Mod::get()->setSavedValue<int>("completions-count",
                Mod::get()->getSavedValue<int>("completions-count") + 1);
        PlayLayer::levelComplete();
        m_isTestMode = testMode;
    }
};

// 2.2091 renamed setStartPosObject to setActiveStartPosObject
static bool useStartPos(auto* play, GameObject* object) {
    auto start = static_cast<StartPosObject*>(object);
    if constexpr (requires { play->setActiveStartPosObject(start); }) {
        play->setActiveStartPosObject(start);
        return true;
    } else if constexpr (requires { play->setStartPosObject(start); }) {
        play->setStartPosObject(start);
        return true;
    } else if constexpr (requires { play->m_startPosObject = start; }) {
        play->m_startPosObject = start;
        return true;
    } else return false;
}

// StartPos arrows in the pause menu
class $modify(StartPosPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto play = static_cast<GavenPlayLayer*>(PlayLayer::get());
        if (!play || !on("startpos-switch")) return;
        auto win = CCDirector::get()->getWinSize();
        int count = static_cast<int>(play->m_fields->starts.size());
        auto text = count ? fmt::format("StartPos {}/{}", play->m_fields->startIndex, count)
            : std::string("No StartPos here");
        auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        label->setScale(0.45f);
        label->setPosition({ win.width / 2.f, 22.f });
        this->addChild(label, 100);
        if (!count) return;
        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        for (int way : { -1, 1 }) {
            auto arrow = CCMenuItemSpriteExtra::create(ButtonSprite::create(way < 0 ? "<" : ">"),
                this, menu_selector(StartPosPause::onStartPos));
            arrow->setTag(way);
            arrow->setPosition({ win.width / 2.f + way * 100.f, 22.f });
            menu->addChild(arrow);
        }
        this->addChild(menu, 100);
    }
    void onStartPos(CCObject* sender) {
        int way = static_cast<CCNode*>(sender)->getTag();
        auto play = static_cast<GavenPlayLayer*>(PlayLayer::get());
        if (!play) return;
        auto fields = play->m_fields.self();
        std::sort(fields->starts.begin(), fields->starts.end(),
            [](GameObject* a, GameObject* b) { return a->getPositionX() < b->getPositionX(); });
        int count = static_cast<int>(fields->starts.size()) + 1; // 0 is the level start
        fields->startIndex = (fields->startIndex + way + count) % count;
        fields->switched = true; // no progress is saved after switching
        auto target = fields->startIndex ? fields->starts[fields->startIndex - 1] : nullptr;
        this->onResume(nullptr);
        if (play->m_isPracticeMode) play->togglePracticeMode(false);
        play->m_isTestMode = true;
        if (!useStartPos(play, target)) {
            FLAlertLayer::create("StartPos", "This game version is not supported.", "OK")->show();
            return;
        }
        play->resetLevel();
        play->startMusic();
    }
};

class $modify(GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        bool playing = static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this;
        if (playing) {
            s_tick = m_gameState.m_currentProgress;
            while (s_bot == 2 && s_next < s_macro.size() && s_macro[s_next].tick <= s_tick) {
                auto in = s_macro[s_next++];
                s_feeding = true;
                this->handleButton(in.down, in.button, in.p1);
                s_feeding = false;
            }
            s_inTick = true;
            if (on("auto-click") && s_bot != 2 && s_tick % 12 == 0) {
                this->handleButton(s_tick % 24 == 0, 1, true);
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (playing) {
            // other bots can press the icon directly, so count those presses too
            bool held = playerHolding(m_player1);
            if (held && !s_wasHeld && !s_counted) {
                s_clicks++;
                s_recent.push_back(s_time);
            }
            s_wasHeld = held;
            s_counted = false;
            s_inTick = false;
            if (s_fw && !s_fwDead && s_tick >= s_fwTarget) s_fwPassed = true;
        }
    }
    void handleButton(bool down, int button, bool isPlayer1) {
        if (static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) {
            if (s_bot == 2 && !s_feeding) return;
            if (s_bot == 1) s_macro.push_back({ s_inTick ? s_tick : static_cast<int>(m_gameState.m_currentProgress), down, button, isPlayer1 });
            if (s_feeding && s_next && s_bot == 2 && !s_fw) {
                for (auto& res : s_fwResults) if (res.first == s_macro[s_next - 1].tick) s_fwShow = res.second;
            }
            if (down && button == 1 && on("jump-hack") && !s_fw) {
                if (m_player1) m_player1->m_isOnGround = true;
                if (m_player2) m_player2->m_isOnGround = true;
            }
        }
        if (button == 1) s_held = down;
        if (down) {
            s_counted = true;
            s_clicks++;
            s_recent.push_back(s_time);
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
    void shakeCamera(float duration, float strength, float interval) {
        if (on("no-shake")) return;
        GJBaseGameLayer::shakeCamera(duration, strength, interval);
    }
};

class $modify(HardStreak) {
    void updateStroke(float dt) {
        if (on("no-trail")) { this->clear(); return; }
        if (on("rainbow-wave")) this->setColor(hue(s_time * 0.6f));
        HardStreak::updateStroke(dt);
    }
};

class $modify(PlayerObject) {
    void playDeathEffect() {
        auto play = PlayLayer::get();
        if (play && play->m_player1 == this) {
            s_deaths++;
            Mod::get()->setSavedValue<int>("total-deaths-count",
                Mod::get()->getSavedValue<int>("total-deaths-count") + 1);
        }
        if (on("no-death-fx")) return;
        if (on("ring-death") && play && this->getParent()) {
            for (int ring = 0; ring < 3; ring++) {
                auto node = CCDrawNode::create();
                auto c = hue(s_time + ring * 0.33f);
                auto col = ccc4f(c.r / 255.f, c.g / 255.f, c.b / 255.f, 1.f);
                for (int i = 0; i < 20; i++) {
                    float a = i * 0.314159f, b = a + 0.314159f;
                    node->drawSegment({ std::cos(a) * 20.f, std::sin(a) * 20.f },
                        { std::cos(b) * 20.f, std::sin(b) * 20.f }, 1.5f, col);
                }
                node->setPosition(this->getPosition());
                node->setScale(0.2f);
                node->runAction(CCSequence::create(
                    CCEaseExponentialOut::create(CCScaleTo::create(0.5f, 2.f + ring)),
                    CCCallFunc::create(node, callfunc_selector(CCNode::removeFromParent)), nullptr));
                this->getParent()->addChild(node, 100);
            }
            return;
        }
        PlayerObject::playDeathEffect();
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        if (PlayLayer::get()) dt *= s_fw ? 8.f : static_cast<float>(speed()); // time-lapse analysis
        CCScheduler::update(dt);
    }
};
