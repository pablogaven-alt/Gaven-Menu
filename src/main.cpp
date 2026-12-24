#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>

using namespace geode::prelude;

static bool on(char const* key) {
    return Mod::get()->getSavedValue<bool>(key);
}
static double speed() {
    return Mod::get()->getSavedValue<double>("speed", 1.0);
}
static bool cheating() {
    return on("noclip") || speed() != 1.0;
}

static constexpr char const* KEYS[] = { "noclip", "no-death-fx", "hide-attempts", "accurate-percent" };
static constexpr char const* NAMES[] = { "Noclip", "No Death Effect", "Hide Attempts", "Accurate %" };

class GavenPopup : public Popup {
protected:
    CCMenuItemSpriteExtra* m_speedButton = nullptr;

    bool init() {
        if (!Popup::init(280.f, 240.f)) return false;
        this->setTitle("Gaven Menu");

        for (int i = 0; i < 4; i++) {
            float y = 180.f - i * 33.f;
            auto toggle = CCMenuItemToggler::createWithStandardSprites(
                this, menu_selector(GavenPopup::onToggle), 0.7f);
            toggle->setTag(i);
            toggle->toggle(on(KEYS[i]));
            toggle->setPosition({ 50.f, y });
            m_buttonMenu->addChild(toggle);

            auto label = CCLabelBMFont::create(NAMES[i], "bigFont.fnt");
            label->setScale(0.5f);
            label->setAnchorPoint({ 0.f, 0.5f });
            label->setPosition({ 75.f, y });
            m_mainLayer->addChild(label);
        }

        m_speedButton = CCMenuItemSpriteExtra::create(
            speedSprite(), this, menu_selector(GavenPopup::onSpeed));
        m_speedButton->setPosition({ 140.f, 35.f });
        m_buttonMenu->addChild(m_speedButton);
        return true;
    }

    static ButtonSprite* speedSprite() {
        auto text = fmt::format("Speed: {}x", speed());
        return ButtonSprite::create(text.c_str());
    }

    void onToggle(CCObject* sender) {
        auto toggle = static_cast<CCMenuItemToggler*>(sender);
        // isToggled() still holds the old value during the callback
        Mod::get()->setSavedValue<bool>(KEYS[toggle->getTag()], !toggle->isToggled());
    }

    void onSpeed(CCObject*) {
        constexpr double speeds[] = { 0.5, 0.75, 1.0, 1.25, 1.5, 2.0 };
        int next = 0;
        for (int i = 0; i < 6; i++) {
            if (speeds[i] == speed()) next = (i + 1) % 6;
        }
        Mod::get()->setSavedValue<double>("speed", speeds[next]);
        m_speedButton->setNormalImage(speedSprite());
        m_speedButton->updateSprite();
    }

public:
    static GavenPopup* create() {
        auto ret = new GavenPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

static void addOpenButton(CCNode* parent, CCObject* target, SEL_MenuHandler callback) {
    auto button = CCMenuItemSpriteExtra::create(ButtonSprite::create("GM"), target, callback);
    auto menu = CCMenu::create();
    menu->addChild(button);
    auto size = CCDirector::get()->getWinSize();
    menu->setPosition({ 35.f, size.height / 2.f });
    menu->setID("open-menu"_spr);
    parent->addChild(menu, 100);
}

class $modify(GavenMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        addOpenButton(this, this, menu_selector(GavenMenuLayer::onGaven));
        return true;
    }
    void onGaven(CCObject*) {
        GavenPopup::create()->show();
    }
};

class $modify(GavenPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        addOpenButton(this, this, menu_selector(GavenPauseLayer::onGaven));
    }
    void onGaven(CCObject*) {
        GavenPopup::create()->show();
    }
};

class $modify(GavenPlayLayer, PlayLayer) {
    struct Fields {
        bool cheated = false;
    };

    void resetLevel() {
        m_fields->cheated = cheating();
        PlayLayer::resetLevel();
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (cheating()) m_fields->cheated = true;
        if (m_attemptLabel) m_attemptLabel->setVisible(!on("hide-attempts"));
        if (on("accurate-percent") && m_percentageLabel) {
            auto text = fmt::format("{:.2f}%", this->getCurrentPercent());
            m_percentageLabel->setString(text.c_str());
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // the anticheat spike must always go through
        bool real = object != m_anticheatSpike;
        if (real && on("noclip")) {
            m_fields->cheated = true;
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
