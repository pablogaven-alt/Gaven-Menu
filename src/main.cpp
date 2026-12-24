#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <ctime>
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
static bool cheating() { return on("noclip") || speed() != 1.0 || on("safe-mode"); }
static int s_clicks = 0;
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
    {"no-death-fx", "No Death Effect", 0}, {"safe-mode", "Always Safe Mode", 0},
    {"auto-practice", "Auto Practice", 0},
    {"no-trail", "No Wave Trail", 1}, {"no-shake", "No Camera Shake", 1},
    {"hide-attempts", "Hide Attempts", 1}, {"hide-bar", "Hide Progress Bar", 1},
    {"accurate-percent", "Accurate %", 1},
    {"hud-fps", "FPS", 2}, {"hud-clock", "Clock", 2}, {"hud-attempts", "Attempts", 2},
    {"hud-percent", "Progress", 2}, {"hud-clicks", "Clicks", 2}, {"hud-accuracy", "Noclip Accuracy", 2},
    {"hud-cps", "CPS", 2}, {"hud-best", "Best %", 2}, {"hud-name", "Level Name", 2},
    {"hud-session", "Session Time", 2},
    {"rainbow-player", "Rainbow Player", 4}, {"rainbow-hud", "Rainbow Labels", 4},
    {"disco", "Disco Mode", 4},
    {"rainbow", "Rainbow Title", 5},
};
static constexpr int COUNT = sizeof(FEATURES) / sizeof(Feature);
static constexpr char const* TABS[] = { "Player", "Visual", "Labels", "Speed", "Fun", "Theme" };
static constexpr double SPEEDS[] = { 0.1, 0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0 };
static const ccColor3B COLORS[] = { {0,200,255}, {255,70,90}, {90,255,120}, {200,110,255}, {255,160,40}, {255,110,200} };
static constexpr char const* COLOR_NAMES[] = { "Blue", "Red", "Green", "Purple", "Orange", "Pink" };

static ccColor3B accent() {
    return COLORS[std::clamp<int>(Mod::get()->getSavedValue<int>("theme"), 0, 5)];
}

class GavenPopup : public Popup {
protected:
    CCNode* m_pages[6] = {};
    CCMenu* m_menus[6] = {};
    CCMenuItemSpriteExtra* m_tabs[6] = {};
    CCLabelBMFont* m_count = nullptr;
    CCLayerColor* m_side = nullptr;
    CCLabelBMFont* m_speedText = nullptr;

    static ButtonSprite* sprite(char const* text, int width, bool active) {
        return ButtonSprite::create(text, width, true, "bigFont.fnt",
            active ? "GJ_button_01.png" : "GJ_button_04.png", 28.f, 0.55f);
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
        if (!Popup::init(420.f, 270.f, "GJ_square05.png")) return false;
        this->setTitle("GAVEN MENU");

        m_side = CCLayerColor::create(ccc4(0, 0, 0, 90), 100.f, 215.f);
        m_side->setPosition({ 10.f, 12.f });
        m_mainLayer->addChild(m_side, -1);

        for (int t = 0; t < 6; t++) {
            m_tabs[t] = button(m_buttonMenu, TABS[t], 80, { 60.f, 208.f - t * 36.f },
                t, menu_selector(GavenPopup::onTab));
            m_pages[t] = CCNode::create();
            m_mainLayer->addChild(m_pages[t]);
            m_menus[t] = CCMenu::create();
            m_menus[t]->setPosition({ 0.f, 0.f });
            m_pages[t]->addChild(m_menus[t]);
        }

        int rows[6] = {};
        m_count = CCLabelBMFont::create("", "chatFont.fnt");
        m_count->setPosition({ 230.f, 22.f });
        m_mainLayer->addChild(m_count);
        for (int i = 0; i < COUNT; i++) {
            int t = FEATURES[i].tab;
            int n = rows[t]++;
            bool wide = t == 2; // Labels tab uses two columns
            float x = wide && n % 2 ? 275.f : 135.f;
            float y = t == 5 ? 45.f : 205.f - (wide ? n / 2 : n) * 30.f;
            auto toggle = CCMenuItemToggler::createWithStandardSprites(
                this, menu_selector(GavenPopup::onToggle), 0.65f);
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
            button(m_menus[5], COLOR_NAMES[i], 100, { 200.f + (i % 2) * 120.f, 180.f - (i / 2) * 42.f },
                i, menu_selector(GavenPopup::onColor));
        }
        button(m_buttonMenu, "All Off", 70, { 375.f, 24.f }, 0, menu_selector(GavenPopup::onReset));

        refresh();
        showTab(0);
        return true;
    }

    void refresh() {
        auto text = fmt::format("Speed: {:.2f}x", speed());
        m_speedText->setString(text.c_str());
        m_side->setColor(accent());
        int active = 0;
        for (auto& f : FEATURES) if (on(f.key)) active++;
        auto count = fmt::format("{} mods on", active);
        m_count->setString(count.c_str());
        m_title->stopAllActions();
        m_title->setColor(accent());
        if (on("rainbow")) {
            m_title->runAction(CCRepeatForever::create(CCSequence::create(
                CCTintTo::create(0.6f, 255, 80, 80), CCTintTo::create(0.6f, 80, 255, 80),
                CCTintTo::create(0.6f, 80, 160, 255), nullptr)));
        }
    }
    void showTab(int tab) {
        m_pages[tab]->stopAllActions();
        m_pages[tab]->setPosition({ 30.f, 0.f });
        m_pages[tab]->runAction(CCEaseExponentialOut::create(CCMoveTo::create(0.3f, { 0.f, 0.f })));
        for (int t = 0; t < 6; t++) {
            m_pages[t]->setVisible(t == tab);
            m_tabs[t]->setNormalImage(sprite(TABS[t], 80, t == tab));
            m_tabs[t]->updateSprite();
        }
    }

    void onTab(CCObject* s) { showTab(static_cast<CCNode*>(s)->getTag()); }
    void onToggle(CCObject* s) {
        auto toggle = static_cast<CCMenuItemToggler*>(s);
        put(FEATURES[toggle->getTag()].key, !toggle->isToggled());
        refresh();
    }
    void onPreset(CCObject* s) { setSpeed(SPEEDS[static_cast<CCNode*>(s)->getTag()]); refresh(); }
    void onStep(CCObject* s) { setSpeed(speed() + 0.05 * static_cast<CCNode*>(s)->getTag()); refresh(); }
    void onColor(CCObject* s) {
        Mod::get()->setSavedValue<int>("theme", static_cast<CCNode*>(s)->getTag());
        refresh();
    }
    void onReset(CCObject*) {
        for (auto& f : FEATURES) put(f.key, false);
        setSpeed(1.0);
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

static void addOpenButton(CCNode* parent, CCObject* target, SEL_MenuHandler callback) {
    auto button = CCMenuItemSpriteExtra::create(ButtonSprite::create("GM"), target, callback);
    auto menu = CCMenu::create();
    menu->addChild(button);
    menu->setPosition({ 35.f, CCDirector::get()->getWinSize().height / 2.f });
    parent->addChild(menu, 100);
}

class $modify(GavenMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        addOpenButton(this, this, menu_selector(GavenMenuLayer::onGaven));
        return true;
    }
    void onGaven(CCObject*) { GavenPopup::create()->show(); }
};

class $modify(GavenPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        addOpenButton(this, this, menu_selector(GavenPauseLayer::onGaven));
    }
    void onGaven(CCObject*) { GavenPopup::create()->show(); }
};

class $modify(GavenPlayLayer, PlayLayer) {
    struct Fields {
        bool cheated = false, hit = false;
        int attempts = 0, frames = 0, hits = 0;
        float fps = 60.f, refresh = 1.f, time = 0.f, best = 0.f;
        bool practiced = false, colored = false;
        ccColor3B color1, color2;
        CCLabelBMFont* hud = nullptr;
        CCLayerColor* flash = nullptr;
    };

    void resetLevel() {
        m_fields->cheated = cheating();
        m_fields->attempts++;
        m_fields->frames = m_fields->hits = 0;
        s_clicks = 0;
        s_recent.clear();
        PlayLayer::resetLevel();
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        auto f = m_fields.self();
        if (cheating()) f->cheated = true;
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

        if (on("rainbow-player") && m_player1) {
            if (!f->colored) {
                f->color1 = m_player1->m_playerColor1;
                f->color2 = m_player1->m_playerColor2;
                f->colored = true;
            }
            m_player1->setColor(hue(f->time * 0.5f));
            m_player1->setSecondColor(hue(f->time * 0.5f + 0.5f));
        } else if (f->colored && m_player1) {
            m_player1->setColor(f->color1);
            m_player1->setSecondColor(f->color2);
            f->colored = false;
        }
        f->hud->setColor(on("rainbow-hud") ? hue(f->time * 0.3f) : ccColor3B{255, 255, 255});
        f->best = std::max(f->best, static_cast<float>(this->getCurrentPercent()));
        f->hit = false;

        if (real > 0.f) f->fps += (1.f / real - f->fps) * 0.05f;

        // redraw text only 10 times a second
        f->refresh += real;
        if (f->refresh < 0.1f) return;
        f->refresh = 0.f;
        std::string text;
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
        if (on("hud-session")) {
            int secs = static_cast<int>(f->time);
            text += fmt::format("Session: {}:{:02}\n", secs / 60, secs % 60);
        }
        if (f->cheated) text += "Safe Mode\n";
        f->hud->setString(text.c_str());
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (object != m_anticheatSpike && on("noclip")) {
            m_fields->cheated = true;
            m_fields->hit = true;
            return;
        }
        bool testMode = m_isTestMode;
        if (m_fields->cheated) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = testMode;
    }

    void levelComplete() {
        bool testMode = m_isTestMode;
        if (m_fields->cheated || cheating()) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = testMode;
    }
};

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        if (down) {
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
        HardStreak::updateStroke(dt);
    }
};

class $modify(PlayerObject) {
    void playDeathEffect() {
        if (on("no-death-fx")) return;
        PlayerObject::playDeathEffect();
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        if (PlayLayer::get()) dt *= static_cast<float>(speed());
        CCScheduler::update(dt);
    }
};
