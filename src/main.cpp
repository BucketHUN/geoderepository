// Frame Window Counter v1.2
//
// Frame window = how many frames you still have before you die if you do NOT
// make this jump. At every click the mod saves the game state, lets the level
// run a few frames WITHOUT the click (a short, hidden simulation) and counts
// the frames until the player would die. Then the state is restored and your
// click goes through normally. Only windows of 1..10 frames are shown.

#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

using namespace geode::prelude;

namespace {

constexpr int MAX_WINDOW = 10; // bigger windows are not shown at all

struct State {
    bool simulating = false;
    bool simDied = false;
    bool simDone = false;
    bool inStep = false;
    float dt = 1.f / 240.f;

    int clicks = 0;
    int tracked = 0;
    bool pendFlag = false;
    CheckpointObject* pendCp = nullptr;
    CCPoint pendPos = {0, 0};
    int dbgBtn = 0, dbgInStep = 0, dbgNoDeath = 0, dbgLastSteps = -1, dbgHooks = 0;
    std::array<int, 8> counts{};
    CCNode* ui = nullptr;
    CCLabelBMFont* status = nullptr;
    std::array<CCLabelBMFont*, 8> labels{};
    std::vector<CCNode*> markers;
};

State g;

constexpr int ROWS = 8;
const char* ROW_NAMES[ROWS] = {"0-1", "1-2", "2-3", "3-4", "4-5", "5-6", "6-8", "8-10"};
const ccColor3B ROW_COLORS[ROWS] = {
    {255, 60, 60},   // 0-1  red
    {255, 110, 40},  // 1-2
    {255, 160, 40},  // 2-3  orange
    {255, 225, 50},  // 3-4  yellow
    {190, 235, 60},  // 4-5
    {90, 240, 90},   // 5-6  green
    {70, 160, 255},  // 6-8  blue
    {180, 120, 255}, // 8-10 purple
};

// frame window (in frames, may be fractional) -> list row
int bucketOf(float v) {
    if (v <= 6.f) return std::clamp(static_cast<int>(std::ceil(v)) - 1, 0, 5);
    if (v <= 8.f) return 6;
    return 7;
}

// number shown in the circle: 8.5 -> "8.5", 4.0 -> "4", 2.25 -> "2.25"
std::string fmtWindow(float v) {
    auto t = fmt::format("{:.2f}", v);
    while (!t.empty() && t.back() == '0') t.pop_back();
    if (!t.empty() && t.back() == '.') t.pop_back();
    return t;
}

float framesPerStep() { // frames (of the "fps" setting) per physics step
    auto fps = static_cast<double>(Mod::get()->getSettingValue<int64_t>("fps"));
    double tps = 1.0 / std::max(1e-6f, g.dt);
    return static_cast<float>(std::max(1.0, fps) / tps);
}

void updateUI() {
    for (int i = 0; i < ROWS; i++) {
        if (g.labels[i]) {
            g.labels[i]->setString(fmt::format("{}: {}", ROW_NAMES[i], g.counts[i]).c_str());
        }
    }
    if (g.status) {
        bool dbg = Mod::get()->getSettingValue<bool>("debug");
        (void)dbg;
        g.status->setString(fmt::format("btn {} inStep {} noDeath {} last {} tracked {}/{} step {}",
            g.dbgBtn, g.dbgInStep, g.dbgNoDeath, g.dbgLastSteps, g.tracked, g.clicks, g.dbgHooks).c_str());
    }
}

void buildUI(PlayLayer* pl) {
    g.ui = nullptr;
    g.status = nullptr;
    g.labels = {};
    auto mod = Mod::get();
    float scale = static_cast<float>(mod->getSettingValue<double>("scale"));
    float rowH = static_cast<float>(mod->getSettingValue<double>("row-spacing")) * scale;
    auto opacity = static_cast<GLubyte>(mod->getSettingValue<int64_t>("opacity"));
    bool right = mod->getSettingValue<std::string>("side") == "Right";

    auto winSize = CCDirector::get()->getWinSize();
    auto root = CCNode::create();
    root->setID("frame-window-counter"_spr);

    for (int row = 0; row < ROWS; row++) {
        int i = ROWS - 1 - row; // top to bottom: 8-10 ... 0-1
        auto lbl = CCLabelBMFont::create("", "bigFont.fnt");
        lbl->setScale(scale);
        lbl->setColor(ROW_COLORS[i]);
        lbl->setOpacity(opacity);
        lbl->setAnchorPoint({right ? 1.f : 0.f, 0.5f});
        lbl->setPosition({0.f, (ROWS - 1 - row) * rowH});
        root->addChild(lbl);
        g.labels[i] = lbl;
    }
    g.status = CCLabelBMFont::create("", "bigFont.fnt");
    g.status->setScale(scale * 0.7f);
    g.status->setColor({150, 150, 150});
    g.status->setOpacity(opacity);
    g.status->setAnchorPoint({right ? 1.f : 0.f, 0.5f});
    g.status->setPosition({0.f, -rowH});
    root->addChild(g.status);

    root->setPosition({right ? winSize.width - 6.f : 6.f, winSize.height / 2.f});
    pl->m_uiLayer->addChild(root, 100);
    g.ui = root;
    updateUI();
}

void clearMarkers() {
    for (auto m : g.markers) {
        if (m && m->getParent()) m->removeFromParent();
    }
    g.markers.clear();
}

void showMarker(PlayLayer* pl, CCPoint pos, float v) {
    if (!pl->m_objectLayer) return;
    auto col = ROW_COLORS[bucketOf(v)];
    auto node = CCNode::create();
    node->setPosition(pos);

    auto ring = CCDrawNode::create();
    ring->drawCircle({0, 0}, 11.f, ccc4f(col.r / 255.f, col.g / 255.f, col.b / 255.f, 0.35f), 1.5f,
                     ccc4f(col.r / 255.f, col.g / 255.f, col.b / 255.f, 1.f), 24);
    node->addChild(ring);

    auto lbl = CCLabelBMFont::create(fmtWindow(v).c_str(), "bigFont.fnt");
    lbl->setScale(0.28f);
    lbl->setColor({255, 255, 255});
    node->addChild(lbl);

    pl->m_objectLayer->addChild(node, 1000);
    g.markers.push_back(node);
}

// ---- sounds: 10 = highest pitch ... 1 = deepest; custom file per number optional ----
void playWindowSound(int w) {
    auto mod = Mod::get();
    float vol = static_cast<float>(mod->getSettingValue<double>("volume"));
    auto engine = FMODAudioEngine::get();
    std::string path;
    if (auto setting = std::static_pointer_cast<FileSettingV3>(mod->getSetting(fmt::format("sound-{}", w)))) {
        path = setting->getValue().string();
    }
    if (!path.empty()) {
        engine->playEffect(path, 1.f, 0.f, vol);
    } else {
        // default pack: one game sound, pitched from deep (1) to high (10)
        engine->playEffect("counter003.ogg", 0.55f + 0.11f * static_cast<float>(w - 1), 0.f, vol);
    }
}

} // namespace

// ---------------------------------------------------------------------------

class $modify(FWCBase, GJBaseGameLayer) {
    // Physics steps until death if the player does nothing, starting from `start`
    // (the state right before the click); 0 = no death within MAX_WINDOW frames.
    // `live` is the current state, restored afterwards.
    int measureSteps(PlayLayer* pl, CheckpointObject* start, CheckpointObject* live) {
        int maxSteps = static_cast<int>(std::ceil(MAX_WINDOW / framesPerStep())) + 1;
        int steps = 0;
        bool died = false;

        g.simulating = true;
        g.simDied = false;
        g.simDone = false;
        pl->loadFromCheckpoint(start);
        for (int k = 0; k < maxSteps; k++) {
            GJBaseGameLayer::processCommands(g.dt, false, true);
            steps = k + 1;
            if (g.simDied || (pl->m_player1 && pl->m_player1->m_isDead)) {
                died = true;
                break;
            }
            if (g.simDone) break;
        }
        g.simulating = false;

        pl->loadFromCheckpoint(live);
        return died ? steps : 0;
    }

    // Called while the game processes the click (inside a physics step): only remember
    // the state right before the click. The measurement runs when the step is over.
    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (down && !g.simulating && pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            g.dbgBtn++;
            if (g.inStep) g.dbgInStep++;
            if (button == 1 && isPlayer1 && m_player1 && !m_player1->m_isDead && !g.pendFlag &&
                Mod::get()->getSettingValue<bool>("analysis")) {
                if (g.pendCp) {
                    g.pendCp->release();
                    g.pendCp = nullptr;
                }
                g.pendCp = pl->createCheckpoint();
                if (g.pendCp) {
                    g.pendCp->retain();
                    g.pendPos = m_player1->getPosition();
                    g.pendFlag = true;
                }
            }
            updateUI();
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (g.simulating) {
            GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
            return;
        }
        if (!isHalfTick) { g.dt = dt; g.dbgHooks++; }
        g.inStep = true;
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g.inStep = false;

        auto pl = PlayLayer::get();
        if (g.pendFlag && pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            g.pendFlag = false;
            if (g.pendCp && m_player1 && !m_player1->m_isDead) {
                CheckpointObject* live = pl->createCheckpoint();
                if (live) {
                    live->retain();
                    int steps = this->measureSteps(pl, g.pendCp, live);
                    live->release();
                    float v = static_cast<float>(steps) * framesPerStep();
                    g.dbgLastSteps = steps;
                    if (steps == 0) g.dbgNoDeath++;
                    g.clicks++;
                    if (v > 0.f && v <= static_cast<float>(MAX_WINDOW)) {
                        g.tracked++;
                        g.counts[bucketOf(v)]++;
                        if (Mod::get()->getSettingValue<bool>("markers")) showMarker(pl, g.pendPos, v);
                        if (Mod::get()->getSettingValue<bool>("sound")) {
                            playWindowSound(std::clamp(static_cast<int>(std::ceil(v)), 1, MAX_WINDOW));
                        }
                    }
                    updateUI();
                }
            }
            if (g.pendCp) {
                g.pendCp->release();
                g.pendCp = nullptr;
            }
        }
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        g.markers.clear();
        g.pendFlag = false;
        if (g.pendCp) { g.pendCp->release(); g.pendCp = nullptr; }
        g.counts = {};
        g.clicks = 0;
        g.tracked = 0;
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        buildUI(this);
        return true;
    }

    void onQuit() {
        g.markers.clear();
        g.ui = nullptr;
        g.status = nullptr;
        g.labels = {};
        PlayLayer::onQuit();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (g.simulating) return;
        clearMarkers();
        if (Mod::get()->getSettingValue<bool>("reset-on-death")) {
            g.counts = {};
            g.clicks = 0;
            g.tracked = 0;
            updateUI();
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        if (g.simulating) {
            g.simDied = true; // the hidden test run died: that is the measurement
            return;
        }
        PlayLayer::destroyPlayer(player, obj);
    }

    void levelComplete() {
        if (g.simulating) {
            g.simDone = true;
            return;
        }
        PlayLayer::levelComplete();
    }
};
