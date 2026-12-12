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
#include <chrono>
#include <deque>
#include <vector>

using namespace geode::prelude;

namespace {

constexpr int MAX_WINDOW = 10;          // windows above this are not shown at all
constexpr int RING_SIZE = 12;           // saved states (one per frame)
constexpr int64_t TIMEOUT_STEPS = 150;  // a jump is judged at most this many steps after the click
constexpr size_t MAX_JOBS = 250;        // clicks remembered per attempt
constexpr int BUDGET_MS = 3000;         // max analysis time at the end of an attempt
constexpr int BIG = 99;

struct Ev {
    int64_t step;
    bool down;
    bool p2;
};

struct Job {
    int64_t step = 0;           // step of the click
    CCPoint pos = {0, 0};
    int eCap = 0;               // frames the click may be moved earlier
    int64_t s0 = 0;             // step of the saved state we restart from
    CheckpointObject* ckpt = nullptr;
    bool done = false;          // horizon known
    int64_t H = 0;              // last step of the analysis
    CCPoint endPos = {0, 0};    // live player position after step H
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
    bool allowEnd = false;      // lets a deferred death / finish through

    int64_t counter = -1;
    float dt = 1.f / 240.f;

    std::vector<Ev> log;
    std::deque<RingEntry> ring;
    std::vector<Job> jobs;

    bool hasNext = false;
    int64_t nextStep = 0;
    CCPoint nextPos = {0, 0};

    // deferred end of attempt (death / level complete)
    int deferred = 0;           // 0 none, 1 death, 2 complete
    PlayerObject* defPlayer = nullptr;
    GameObject* defObj = nullptr;
    CheckpointObject* defCp = nullptr;

    std::array<int, 7> counts{};
    CCNode* ui = nullptr;
    CCLabelBMFont* status = nullptr;
    std::array<CCLabelBMFont*, 7> labels{};
    std::vector<CCNode*> markers;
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
    for (auto& j : g.jobs) releaseCp(j.ckpt);
    g.jobs.clear();
    releaseCp(g.defCp);
    g.deferred = 0;
    g.hasNext = false;
    g.log.clear();
    g.counter = -1;
}

void updateUI() {
    for (int i = 0; i < 7; i++) {
        if (g.labels[i]) g.labels[i]->setString(std::to_string(g.counts[i]).c_str());
    }
}

void setStatus(std::string const& text) {
    if (g.status) g.status->setString(text.c_str());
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
    g.status = CCLabelBMFont::create("", "bigFont.fnt");
    g.status->setScale(scale * 0.55f);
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

void showMarker(PlayLayer* pl, CCPoint pos, int w) {
    if (!pl->m_objectLayer) return;
    auto col = ROW_COLORS[bucketOf(w)];
    auto node = CCNode::create();
    node->setPosition(pos);

    auto ring = CCDrawNode::create();
    ring->drawCircle({0, 0}, 14.f, ccc4f(0, 0, 0, 0), 1.5f,
                     ccc4f(col.r / 255.f, col.g / 255.f, col.b / 255.f, 1.f), 24);
    node->addChild(ring);

    auto lbl = CCLabelBMFont::create(std::to_string(w).c_str(), "bigFont.fnt");
    lbl->setScale(0.35f);
    lbl->setColor(col);
    lbl->setPosition({0, 24});
    node->addChild(lbl);

    pl->m_objectLayer->addChild(node, 1000);
    g.markers.push_back(node);
}

// Remembers a click: picks the saved state we restart the analysis from.
void startJob(int64_t step, CCPoint pos) {
    if (g.ring.empty()) return;
    int spf = stepsPerFrame();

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
        pick = &g.ring.front();
        if (pick->step > step) return;
        eCap = std::clamp(static_cast<int>((step - pick->step) / spf), 0, MAX_WINDOW - 1);
    }
    pick->cp->retain();
    Job j;
    j.step = step;
    j.pos = pos;
    j.eCap = eCap;
    j.s0 = pick->step;
    j.ckpt = pick->cp;
    g.jobs.push_back(j);
    if (g.jobs.size() > MAX_JOBS) {
        releaseCp(g.jobs.front().ckpt);
        g.jobs.erase(g.jobs.begin());
    }
}

} // namespace

// ---- sounds: 10 = highest pitch ... 1 = deepest; custom file per number optional ----
void playWindowSound(int w) {
    auto mod = Mod::get();
    float vol = static_cast<float>(mod->getSettingValue<double>("volume"));
    auto engine = FMODAudioEngine::get();
    std::filesystem::path path;
    if (auto setting = std::static_pointer_cast<FileSettingV3>(mod->getSetting(fmt::format("sound-{}", w)))) {
        path = setting->getValue();
    }
    std::error_code ec;
    if (!path.empty() && std::filesystem::exists(path, ec)) {
        engine->playEffect(path.string(), 1.f, 0.f, vol);
    } else {
        // default pack: one game sound, pitched from deep (1) to high (10)
        engine->playEffect("counter003.ogg", 0.55f + 0.11f * static_cast<float>(w - 1), 0.f, vol);
    }
}

// plays the sounds of the analysed jumps one after another
class FWCSoundQueue : public CCNode {
public:
    std::vector<int> q;
    size_t i = 0;
    float t = 1.f;

    static FWCSoundQueue* create(std::vector<int> list) {
        auto n = new FWCSoundQueue();
        if (n && n->init()) {
            n->q = std::move(list);
            n->autorelease();
            n->scheduleUpdate();
            return n;
        }
        delete n;
        return nullptr;
    }

    void update(float dt) override {
        t += dt;
        if (t < 0.09f) return;
        t = 0.f;
        if (i >= q.size()) {
            this->removeFromParent();
            return;
        }
        playWindowSound(q[i++]);
    }
};

// ---------------------------------------------------------------------------

class $modify(FWCBase, GJBaseGameLayer) {
    // Re-simulates from `start` (state at step s0) up to step H with the given inputs.
    // Returns true when the player survives; endOut = player position after step H.
    bool runSim(PlayLayer* pl, CheckpointObject* start, int64_t s0, int64_t H,
                std::vector<Ev> const& evs, CCPoint* endOut) {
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
        if (endOut && pl->m_player1) *endOut = pl->m_player1->getPosition();
        return !g.simDied;
    }

    // returns 1..10 (window), BIG (more than 10) or -1 (simulation did not match reality)
    int analyzeJob(PlayLayer* pl, Job const& P) {
        int spf = stepsPerFrame();
        std::vector<Ev> base;
        for (auto const& e : g.log) {
            if (e.step >= P.s0 && e.step <= P.H) base.push_back(e);
        }
        int pi = -1, ri = -1;
        for (size_t i = 0; i < base.size(); i++) {
            if (pi < 0 && base[i].down && !base[i].p2 && base[i].step == P.step) pi = static_cast<int>(i);
            else if (pi >= 0 && ri < 0 && !base[i].down && !base[i].p2 && base[i].step >= P.step) ri = static_cast<int>(i);
        }
        if (pi < 0) return -1;

        CCPoint endPos;
        auto test = [&](int64_t shift) {
            auto evs = base;
            evs[pi].step += shift;
            if (ri >= 0) evs[ri].step += shift;
            std::stable_sort(evs.begin(), evs.end(),
                             [](Ev const& a, Ev const& b) { return a.step < b.step; });
            return this->runSim(pl, P.ckpt, P.s0, P.H, evs, &endPos);
        };

        // the unchanged replay must survive AND end where the real attempt was
        if (!test(0)) return -1;
        if (std::abs(endPos.x - P.endPos.x) > 0.5f || std::abs(endPos.y - P.endPos.y) > 0.5f) return -1;

        int Lmax = 0;
        while (Lmax < MAX_WINDOW && P.step + static_cast<int64_t>(Lmax + 1) * spf < P.H) Lmax++;

        // quick exit for wide windows: both extremes survive
        if (P.eCap + Lmax + 1 > MAX_WINDOW) {
            bool eOk = P.eCap == 0 || test(-static_cast<int64_t>(P.eCap) * spf);
            bool lOk = Lmax == 0 || test(static_cast<int64_t>(Lmax) * spf);
            if (eOk && lOk) return BIG;
        }

        int E = 0, L = 0;
        for (int e = 1; e <= P.eCap; e++) {
            if (test(-static_cast<int64_t>(e) * spf)) E++;
            else break;
        }
        for (int l = 1; l <= Lmax; l++) {
            if (E + L + 1 > MAX_WINDOW) break;
            if (test(static_cast<int64_t>(l) * spf)) L++;
            else break;
        }
        int w = 1 + E + L;
        return w > MAX_WINDOW ? BIG : w;
    }

    // Runs at the end of an attempt (death / finish), outside any collision code.
    void analyzeAll(PlayLayer* pl) {
        auto t0 = std::chrono::steady_clock::now();
        clearMarkers();
        if (Mod::get()->getSettingValue<bool>("reset-on-death")) g.counts = {};

        int analysed = 0, skipped = 0, total = 0;
        std::vector<int> played;
        for (int i = static_cast<int>(g.jobs.size()) - 1; i >= 0; i--) {
            auto& j = g.jobs[i];
            if (!j.done) continue; // last click of the attempt: no outcome to judge
            total++;
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
            if (ms > BUDGET_MS) continue;
            int w = this->analyzeJob(pl, j);
            if (w < 0) {
                skipped++;
            } else {
                analysed++;
                if (w <= MAX_WINDOW) {
                    g.counts[bucketOf(w)]++;
                    played.push_back(w);
                    if (Mod::get()->getSettingValue<bool>("markers")) showMarker(pl, j.pos, w);
                }
            }
        }
        updateUI();
        setStatus(fmt::format("analyzed {}/{}", analysed, total));
        if (!played.empty() && Mod::get()->getSettingValue<bool>("sound")) {
            std::reverse(played.begin(), played.end()); // chronological order
            if (auto sq = FWCSoundQueue::create(played)) pl->addChild(sq);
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

        bool enabled = Mod::get()->getSettingValue<bool>("analysis");
        g.dt = dt;
        g.counter++;

        // one saved state per frame
        if (enabled && m_player1 && !m_player1->m_isDead && g.counter % stepsPerFrame() == 0) {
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

        if (!enabled || !m_player1) return;

        // the attempt ended this step: analyse now, then let the death / finish happen
        if (g.deferred != 0) {
            int kind = g.deferred;
            auto player = g.defPlayer;
            auto obj = g.defObj;
            g.deferred = 0;
            this->analyzeAll(pl);
            if (g.defCp) pl->loadFromCheckpoint(g.defCp);
            releaseCp(g.defCp);
            g.allowEnd = true;
            if (kind == 1) pl->destroyPlayer(player, obj);
            else pl->levelComplete();
            g.allowEnd = false;
            return;
        }
        if (m_player1->m_isDead) return;

        // a click was processed in this step: close the previous job, open a new one
        if (g.hasNext && g.nextStep <= g.counter) {
            if (!g.jobs.empty() && !g.jobs.back().done) {
                auto& j = g.jobs.back();
                j.done = true;
                j.H = g.counter;
                j.endPos = m_player1->getPosition();
            }
            startJob(g.nextStep, g.nextPos);
            g.hasNext = false;
        } else if (!g.jobs.empty() && !g.jobs.back().done &&
                   g.counter - g.jobs.back().step >= TIMEOUT_STEPS) {
            auto& j = g.jobs.back();
            j.done = true;
            j.H = g.counter;
            j.endPos = m_player1->getPosition();
        }

        // drop log entries nobody needs any more
        int64_t lo = g.ring.empty() ? g.counter : g.ring.front().step;
        if (!g.jobs.empty()) lo = std::min(lo, g.jobs.front().s0);
        g.log.erase(std::remove_if(g.log.begin(), g.log.end(),
                                   [lo](Ev const& e) { return e.step < lo; }),
                    g.log.end());
    }
};

class $modify(FWCPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        clearRun();
        g.markers.clear();
        g.counts = {};
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        buildUI(this);
        return true;
    }

    void onQuit() {
        clearRun();
        g.markers.clear();
        g.ui = nullptr;
        g.status = nullptr;
        g.labels = {};
        PlayLayer::onQuit();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (g.simulating) return;
        clearRun();
        // the numbers of the finished attempt stay visible until the next one ends
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        if (g.simulating) {
            g.simDied = true; // the simulated attempt died: swallow the death
            return;
        }
        if (!g.allowEnd && Mod::get()->getSettingValue<bool>("analysis") && !g.jobs.empty()) {
            if (g.deferred == 0) {
                g.deferred = 1;
                g.defPlayer = player;
                g.defObj = obj;
                releaseCp(g.defCp);
                g.defCp = this->createCheckpoint();
                if (g.defCp) g.defCp->retain();
            }
            return; // the death is carried out after the analysis (end of this step)
        }
        PlayLayer::destroyPlayer(player, obj);
    }

    void levelComplete() {
        if (g.simulating) {
            g.simDone = true;
            return;
        }
        if (!g.allowEnd && Mod::get()->getSettingValue<bool>("analysis") && !g.jobs.empty()) {
            if (g.deferred == 0) {
                g.deferred = 2;
                releaseCp(g.defCp);
                g.defCp = this->createCheckpoint();
                if (g.defCp) g.defCp->retain();
            }
            return;
        }
        PlayLayer::levelComplete();
    }
};
