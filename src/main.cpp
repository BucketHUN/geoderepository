// Frame Window Counter v1.1
//
// A "frame window" is the number of consecutive frames in which a click would
// still have passed the obstacle. For every jump you make, the mod re-simulates
// the level from a saved game state with the click moved earlier / later and
// checks whether the player survives. The result (1..10 frames) is counted.
//
// How it works:
//  * a ring buffer keeps game-state checkpoints (one per frame, last ~11 frames)
//  * on every click we remember the oldest state we may need (a click can only
//    be moved earlier until the previous input)
//  * when the NEXT click arrives (or after ~0.6 s) the previous click is analysed:
//    current state is saved, the level is re-simulated with the click shifted by
//    -N..+N frames, then the current state is restored.

#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <vector>

using namespace geode::prelude;

namespace {

constexpr int MAX_WINDOW = 10;       // lists never show more than this
constexpr int RING_SIZE = 12;        // saved states (one per frame)
constexpr int64_t TIMEOUT_STEPS = 150; // analyse a click at the latest after this many physics steps

struct Ev {
    int64_t step;
    bool down;
    bool p2;
};

struct Pending {
    bool active = false;
    int64_t step = 0;
    CCPoint pos = {0, 0};
    int eCap = 0;              // how many frames earlier the click may be moved
    int64_t s0 = 0;            // step of the saved state we restart from
    CheckpointObject* ckpt = nullptr;
};

struct RingEntry {
    int64_t step;
    CheckpointObject* cp;
};

struct State {
    bool simulating = false;
    bool simDied = false;
    bool simDone = false;
    bool inStep = false;

    int64_t counter = -1;
    float dt = 1.f / 240.f;

    std::vector<Ev> log;
    std::deque<RingEntry> ring;
    Pending pending;

    bool hasNext = false;
    int64_t nextStep = 0;
    CCPoint nextPos = {0, 0};

    std::array<int, 7> counts{};
    CCNode* ui = nullptr;
    std::array<CCLabelBMFont*, 7> labels{}; // count labels
};

State g;

const char* ROW_NAMES[7] = {"1", "2", "3", "4", "5-6", "7-8", "9-10"};
const ccColor3B ROW_COLORS[7] = {
    {255, 60, 60},   // 1  red
    {255, 140, 40},  // 2  orange
    {255, 235, 50},  // 3  yellow
    {255, 255, 255}, // 4  white
    {90, 255, 90},   // 5-6 green
    {70, 150, 255},  // 7-8 blue
    {180, 120, 255}, // 9-10 purple
};

int bucketOf(int w) {
    if (w <= 4) return std::max(0, w - 1);
    if (w <= 6) return 4;
    if (w <= 8) return 5;
    return 6;
}

int stepsPerFrame() {
    auto fps = static_cast<double>(Mod::get()->getSettingValue<int64_t>("fps"));
    double tps = 1.0 / std::max(1e-6f, g.dt);
    return std::max(1, static_cast<int>(std::lround(tps / std::max(1.0, fps))));
}

void releaseCp(CheckpointObject*& cp) {
    if (cp) {
        cp->release();
        cp = nullptr;
    }
}

void clearRun() {
    for (auto& r : g.ring) {
        if (r.cp) r.cp->release();
    }
    g.ring.clear();
    releaseCp(g.pending.ckpt);
    g.pending = Pending{};
    g.hasNext = false;
    g.log.clear();
    g.counter = -1;
}

void updateUI() {
    for (int i = 0; i < 7; i++) {
        if (g.labels[i]) g.labels[i]->setString(std::to_string(g.counts[i]).c_str());
    }
}

void buildUI(PlayLayer* pl) {
    g.ui = nullptr;
    g.labels = {};
    auto mod = Mod::get();
    float scale = static_cast<float>(mod->getSettingValue<double>("scale"));
    float rowH = static_cast<float>(mod->getSettingValue<double>("row-spacing")) * scale;
    auto opacity = static_cast<GLubyte>(mod->getSettingValue<int64_t>("opacity"));
    bool right = mod->getSettingValue<std::string>("side") == "Right";

    auto winSize = CCDirector::get()->getWinSize();
    auto root = CCNode::create();
    root->setID("frame-window-counter"_spr);

    float colX = 112.f * scale; // distance between the name and the number (was 175)
    for (int row = 0; row < 7; row++) {
        int i = 6 - row; // top to bottom: 9-10 ... 1
        float y = (6 - row) * rowH;

        auto name = CCLabelBMFont::create((std::string(ROW_NAMES[i]) + ":").c_str(), "bigFont.fnt");
        name->setScale(scale);
        name->setColor(ROW_COLORS[i]);
        name->setOpacity(opacity);

        auto cnt = CCLabelBMFont::create("0", "bigFont.fnt");
        cnt->setScale(scale);
        cnt->setColor({255, 255, 255});
        cnt->setOpacity(opacity);

        if (right) {
            cnt->setAnchorPoint({1.f, 0.5f});
            cnt->setPosition({0.f, y});
            name->setAnchorPoint({1.f, 0.5f});
            name->setPosition({-(colX - 40.f * scale), y});
        } else {
            name->setAnchorPoint({0.f, 0.5f});
            name->setPosition({0.f, y});
            cnt->setAnchorPoint({0.f, 0.5f});
            cnt->setPosition({colX, y});
        }
        root->addChild(name);
        root->addChild(cnt);
        g.labels[i] = cnt;
    }
    root->setPosition({right ? winSize.width - 6.f : 6.f, winSize.height / 2.f});
    pl->m_uiLayer->addChild(root, 100);
    g.ui = root;
    updateUI();
}

void showMarker(PlayLayer* pl, CCPoint pos, int w) {
    if (!pl->m_objectLayer) return;
    auto col = ROW_COLORS[bucketOf(w)];
    auto node = CCNode::create();
    node->setPosition(pos);

    auto ring = CCDrawNode::create();
    ring->drawCircle({0, 0}, 14.f, ccc4f(0, 0, 0, 0), 1.5f,
                     ccc4f(col.r / 255.f, col.g / 255.f, col.b / 255.f, 1.f), 24);
    node->addChild(ring);

    auto lbl = CCLabelBMFont::create(std::to_string(std::min(w, MAX_WINDOW)).c_str(), "bigFont.fnt");
    lbl->setScale(0.35f);
    lbl->setColor(col);
    lbl->setPosition({0, 24});
    node->addChild(lbl);

    node->runAction(CCSequence::create(CCDelayTime::create(1.f), CCRemoveSelf::create(), nullptr));
    pl->m_objectLayer->addChild(node, 1000);
}

// Picks the saved state we restart the analysis from for a click at `step`.
void startPending(PlayLayer* pl, int64_t step, CCPoint pos) {
    releaseCp(g.pending.ckpt);
    g.pending = Pending{};
    if (g.ring.empty()) return;

    int spf = stepsPerFrame();

    // previous input before this click: the click cannot be moved earlier than that
    int64_t prev = -1;
    for (auto const& e : g.log) {
        if (e.step < step) prev = std::max(prev, e.step);
    }
    int eCap = static_cast<int>((step - prev - 1) / spf);
    eCap = std::clamp(eCap, 0, MAX_WINDOW - 1);

    int64_t target = step - static_cast<int64_t>(eCap) * spf;
    RingEntry const* pick = nullptr;
    for (auto const& r : g.ring) {
        if (r.step <= target) pick = &r;
    }
    if (!pick) {
        // oldest state is newer than we wanted: use it and shrink the early range
        pick = &g.ring.front();
        if (pick->step > step) return;
        eCap = static_cast<int>((step - pick->step) / spf);
        eCap = std::clamp(eCap, 0, MAX_WINDOW - 1);
    }
    pick->cp->retain();
    g.pending.active = true;
    g.pending.step = step;
    g.pending.pos = pos;
    g.pending.eCap = eCap;
    g.pending.s0 = pick->step;
    g.pending.ckpt = pick->cp;
}

} // namespace

// ---------------------------------------------------------------------------

class $modify(FWCBase, GJBaseGameLayer) {
    // Re-simulates from `start` (state at step s0) up to step H with the given inputs.
    // Returns true when the player survives.
    bool runSim(PlayLayer* pl, CheckpointObject* start, int64_t s0, int64_t H,
                std::vector<Ev> const& evs) {
        g.simulating = true;
        g.simDied = false;
        g.simDone = false;
        pl->loadFromCheckpoint(start);
        size_t i = 0;
        for (int64_t s = s0; s <= H; ++s) {
            while (i < evs.size() && evs[i].step <= s) {
                GJBaseGameLayer::handleButton(evs[i].down, 1, !evs[i].p2);
                ++i;
            }
            GJBaseGameLayer::processCommands(g.dt, false, true);
            if (pl->m_player1 && pl->m_player1->m_isDead) g.simDied = true;
            if (g.simDied || g.simDone) break;
        }
        g.simulating = false;
        return !g.simDied;
    }

    void analyze(PlayLayer* pl, int64_t H) {
        Pending P = g.pending;
        if (!P.active || !P.ckpt) return;

        CheckpointObject* live = pl->createCheckpoint();
        if (!live) return;
        live->retain();

        int spf = stepsPerFrame();

        std::vector<Ev> base;
        for (auto const& e : g.log) {
            if (e.step >= P.s0 && e.step <= H) base.push_back(e);
        }
        int pi = -1, ri = -1;
        for (size_t i = 0; i < base.size(); i++) {
            if (pi < 0 && base[i].down && !base[i].p2 && base[i].step == P.step) pi = static_cast<int>(i);
            else if (pi >= 0 && ri < 0 && !base[i].down && !base[i].p2 && base[i].step >= P.step) ri = static_cast<int>(i);
        }

        int window = -1;
        if (pi >= 0) {
            auto test = [&](int64_t shift) {
                auto evs = base;
                evs[pi].step += shift;
                if (ri >= 0) evs[ri].step += shift;
                std::stable_sort(evs.begin(), evs.end(),
                                 [](Ev const& a, Ev const& b) { return a.step < b.step; });
                return this->runSim(pl, P.ckpt, P.s0, H, evs);
            };

            // sanity check: the unchanged replay must survive, otherwise the
            // simulation does not match reality and the sample is thrown away
            if (test(0)) {
                int E = 0, L = 0;
                for (int e = 1; e <= P.eCap && E < MAX_WINDOW; e++) {
                    if (test(-static_cast<int64_t>(e) * spf)) E++;
                    else break;
                }
                for (int l = 1; l < MAX_WINDOW && E + L + 1 < MAX_WINDOW; l++) {
                    int64_t sh = static_cast<int64_t>(l) * spf;
                    if (P.step + sh >= H) break; // can't click after the next click
                    if (test(sh)) L++;
                    else break;
                }
                window = std::min(MAX_WINDOW, 1 + E + L);
            }
        }

        pl->loadFromCheckpoint(live);
        live->release();
        g.simulating = false;

        if (window > 0) {
            g.counts[bucketOf(window)]++;
            updateUI();
            if (Mod::get()->getSettingValue<bool>("markers")) showMarker(pl, P.pos, window);
            if (Mod::get()->getSettingValue<bool>("sound")) {
                FMODAudioEngine::get()->playEffect("counter003.ogg");
            }
        }
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
        if (g.simulating || button != 1) return;
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return;
        // a click made between two physics steps is processed in the next step
        int64_t step = g.inStep ? g.counter : g.counter + 1;
        g.log.push_back({step, down, !isPlayer1});
        if (down && isPlayer1 && m_player1) {
            g.hasNext = true;
            g.nextStep = step;
            g.nextPos = m_player1->getPosition();
        }
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (g.simulating || isHalfTick || !pl || static_cast<GJBaseGameLayer*>(pl) != this) {
            GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
            return;
        }

        g.dt = dt;
        g.counter++;

        // one saved state per frame
        if (m_player1 && !m_player1->m_isDead && g.counter % stepsPerFrame() == 0) {
            if (auto cp = pl->createCheckpoint()) {
                cp->retain();
                g.ring.push_back({g.counter, cp});
                while (static_cast<int>(g.ring.size()) > RING_SIZE) {
                    g.ring.front().cp->release();
                    g.ring.pop_front();
                }
            }
        }

        g.inStep = true;
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g.inStep = false;

        if (!m_player1 || m_player1->m_isDead) return;

        bool timeout = g.pending.active && (g.counter - g.pending.step >= TIMEOUT_STEPS);
        if (g.pending.active && (g.hasNext || timeout)) {
            this->analyze(pl, g.counter);
            releaseCp(g.pending.ckpt);
            g.pending = Pending{};
        }
        if (g.hasNext) {
            startPending(pl, g.nextStep, g.nextPos);
            g.hasNext = false;
        }

        // drop log entries nobody needs any more
        int64_t lo = g.ring.empty() ? g.counter : g.ring.front().step;
        if (g.pending.active) lo = std::min(lo, g.pending.s0);
        g.log.erase(std::remove_if(g.log.begin(), g.log.end(),
                                   [lo](Ev const& e) { return e.step < lo; }),
                    g.log.end());
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        clearRun();
        g.counts = {};
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        buildUI(this);
        return true;
    }

    void onQuit() {
        clearRun();
        g.ui = nullptr;
        g.labels = {};
        PlayLayer::onQuit();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (g.simulating) return;
        clearRun();
        if (Mod::get()->getSettingValue<bool>("reset-on-death")) {
            g.counts = {};
            updateUI();
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        if (g.simulating) {
            g.simDied = true; // the simulated attempt died: swallow the death
            return;
        }
        releaseCp(g.pending.ckpt);
        g.pending = Pending{};
        g.hasNext = false;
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
