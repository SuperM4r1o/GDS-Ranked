#include <Geode/Geode.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/VersusPopup.hpp>
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace geode::prelude;

// ---------------------------------------------------------------------------
// Data Structures
// ---------------------------------------------------------------------------

struct PlayerSyncState {
    float x = 0.f;
    float y = 0.f;
    float rotation = 0.f;
    int gamemode = 0;
    bool isDead = false;
    int percent = 0;
    uint64_t timestamp = 0;

    std::string serialize() const {
        auto raw = fmt::format("{:.1f}|{:.1f}|{:.1f}|{}|{}|{}|{}",
            x, y, rotation, gamemode, isDead ? 1 : 0, percent, timestamp);
        return ZipUtils::base64URLEncode(raw);
    }

    static std::optional<PlayerSyncState> deserialize(std::string const& b64) {
        if (b64.empty()) return std::nullopt;
        auto raw = ZipUtils::base64URLDecode(b64);
        auto parts = utils::string::split(raw, "|");
        if (parts.size() < 7) return std::nullopt;

        PlayerSyncState s;
        s.x = numFromString<float>(parts[0]).unwrapOr(0.f);
        s.y = numFromString<float>(parts[1]).unwrapOr(0.f);
        s.rotation = numFromString<float>(parts[2]).unwrapOr(0.f);
        s.gamemode = numFromString<int>(parts[3]).unwrapOr(0);
        s.isDead = parts[4] == "1";
        s.percent = numFromString<int>(parts[5]).unwrapOr(0);
        s.timestamp = numFromString<uint64_t>(parts[6]).unwrapOr(0);
        return s;
    }
};

struct MatchConfig {
    bool active = false;
    int targetLevelID = 0;      // Any valid ID > 99 and != 124
    int maxAttempts = 5;        // Random int in [3, 10]
    int opponentAccountID = 0;
    std::string opponentName;
    int mySyncLevelID = 0;
    int opponentSyncLevelID = 0;
};

struct LobbyPeer {
    int accountID = 0;
    std::string username;
    uint64_t lastSeenMs = 0;
    int matchedWith = 0;
    int levelID = 0;
    int maxAttempts = 0;
    int syncLevelID = 0;
};

// ---------------------------------------------------------------------------
// Standalone GDPS Ranked & Matchmaking Manager
// ---------------------------------------------------------------------------

class StandaloneRankedManager {
public:
    static StandaloneRankedManager& get() {
        static StandaloneRankedManager instance;
        return instance;
    }

    MatchConfig currentMatch;
    std::vector<LobbyPeer> peers;
    std::function<void(MatchConfig)> onMatchFound;

    std::string getBaseUrl() const {
        auto url = Mod::get()->getSettingValue<std::string>("gdps-url");
        if (!url.empty() && url.back() == '/') {
            url.pop_back();
        }
        return url;
    }

    int getLobbyLevelID() const {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>("lobby-level-id"));
    }

    int getSyncIntervalMs() const {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>("sync-interval-ms"));
    }

    uint64_t nowMs() const {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()
            ).count()
        );
    }

    int randomInt(int minVal, int maxVal) {
        static std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<int> dist(minVal, maxVal);
        return dist(rng);
    }

    // Generates a fallback ID strictly > 99 and != 124
    int randomFallbackLevelID() {
        int id = 124;
        while (id <= 99 || id == 124) {
            id = randomInt(100, 999999);
        }
        return id;
    }

    // Ensures we have a persistent unlisted level on GDPS for pushing live positions
    void ensureMySyncLevel(std::function<void(int)> callback) {
        int savedID = Mod::get()->getSavedValue<int>("ranked-sync-level-id", 0);
        if (savedID > 0) {
            currentMatch.mySyncLevelID = savedID;
            if (callback) callback(savedID);
            return;
        }

        auto acc = GJAccountManager::get();
        if (acc->m_accountID <= 0) {
            if (callback) callback(0);
            return;
        }

        std::string levelName = fmt::format("RNK_SYNC_{}", acc->m_accountID);
        PlayerSyncState initState;
        initState.timestamp = nowMs();

        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = fmt::format(
            "accountID={}&gjp2={}&levelName={}&levelDesc={}&levelVersion=1&levelLength=0&audioTrack=0&auto=0&password=0&original=0&twoPlayer=0&songID=0&objects=0&coins=0&requestedStars=0&unlisted=1&wt=0&wt2=0&levelString=kS1,40,kS2,125,kS3,255;&secret=Wmfd2893gb7",
            acc->m_accountID,
            acc->m_GJP2,
            levelName,
            initState.serialize()
        );

        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/uploadGJLevel21.php", getBaseUrl())),
            [this, callback](web::WebResponse res) {
                int createdID = 0;
                if (res.ok()) {
                    auto txt = res.string().unwrapOr("");
                    createdID = numFromString<int>(txt).unwrapOr(0);
                }

                Loader::get()->queueInMainThread([this, createdID, callback]() {
                    if (createdID > 0) {
                        Mod::get()->setSavedValue("ranked-sync-level-id", createdID);
                        currentMatch.mySyncLevelID = createdID;
                    }
                    if (callback) callback(createdID);
                });
            });
    }

    // Fetches valid level IDs from GDPS (> 99 and != 124) and selects one at random
    void pickValidMatchLevelID(std::function<void(int)> callback) {
        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = "str=&type=0&diff=-&len=-&page=0&total=0&uncompleted=0&onlyCompleted=0&featured=0&original=0&twoPlayer=0&coins=0&epic=0&secret=Wmfd2893gb7";
        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/getGJLevels21.php", getBaseUrl())),
            [this, callback](web::WebResponse res) {
                std::vector<int> validIDs;
                if (res.ok()) {
                    auto raw = res.string().unwrapOr("");
                    // Level entries are separated by '|', with '#' separating levels from creators/songs
                    auto mainPart = utils::string::split(raw, "#")[0];
                    for (auto const& entry : utils::string::split(mainPart, "|")) {
                        auto kvs = utils::string::split(entry, ":");
                        for (size_t i = 0; i + 1 < kvs.size(); i += 2) {
                            if (kvs[i] == "1") { // Key 1 = levelID
                                int id = numFromString<int>(kvs[i + 1]).unwrapOr(0);
                                if (id > 99 && id != 124) {
                                    validIDs.push_back(id);
                                }
                                break;
                            }
                        }
                    }
                }

                Loader::get()->queueInMainThread([this, validIDs, callback]() {
                    int chosen = 0;
                    if (!validIDs.empty()) {
                        chosen = validIDs[randomInt(0, static_cast<int>(validIDs.size()) - 1)];
                    } else {
                        chosen = randomFallbackLevelID();
                    }
                    if (chosen <= 99 || chosen == 124) {
                        chosen = randomFallbackLevelID();
                    }
                    if (callback) callback(chosen);
                });
            });
    }

    void postLobbyPacket(std::string const& payload) {
        auto acc = GJAccountManager::get();
        if (acc->m_accountID <= 0) return;

        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = fmt::format(
            "accountID={}&gjp2={}&userName={}&levelID={}&comment={}&percent=0&secret=Wmfd2893gb7",
            acc->m_accountID,
            acc->m_GJP2,
            acc->m_username,
            getLobbyLevelID(),
            ZipUtils::base64URLEncode(payload)
        );

        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/uploadGJComment21.php", getBaseUrl())), [](web::WebResponse) {});
    }

    // Format: LOBBY|<accID>|<name>|<tsMs>|<matchedWith>|<levelID>|<maxAttempts>|<syncLevelID>
    void sendHeartbeat(int matchedWith = 0, int levelID = 0, int maxAttempts = 0) {
        auto acc = GJAccountManager::get();
        int mySync = Mod::get()->getSavedValue<int>("ranked-sync-level-id", 0);
        auto payload = fmt::format("LOBBY|{}|{}|{}|{}|{}|{}|{}",
            acc->m_accountID,
            acc->m_username,
            nowMs(),
            matchedWith,
            levelID,
            maxAttempts,
            mySync
        );
        postLobbyPacket(payload);
    }

    void pollLobbyAndMaybeMatch(std::function<void()> onUIUpdated) {
        auto acc = GJAccountManager::get();
        int myID = acc->m_accountID;
        uint64_t cutoff = nowMs() - 15000;

        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = fmt::format("levelID={}&page=0&count=50&mode=0&secret=Wmfd2893gb7", getLobbyLevelID());
        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/getGJComments21.php", getBaseUrl())),
            [this, myID, cutoff, onUIUpdated](web::WebResponse res) {
                if (!res.ok()) return;
                auto raw = res.string().unwrapOr("");
                if (raw.empty() || raw == "-1") return;

                std::map<int, LobbyPeer> latestByPlayer;

                for (auto const& entry : utils::string::split(raw, "|")) {
                    std::string b64Comment;
                    auto kvs = utils::string::split(entry, "~");
                    for (size_t i = 0; i + 1 < kvs.size(); i += 2) {
                        if (kvs[i] == "2") {
                            b64Comment = kvs[i + 1];
                            break;
                        }
                    }
                    if (b64Comment.empty()) continue;

                    auto decoded = ZipUtils::base64URLDecode(b64Comment);
                    auto parts = utils::string::split(decoded, "|");
                    if (parts.size() < 8 || parts[0] != "LOBBY") continue;

                    LobbyPeer p;
                    p.accountID = numFromString<int>(parts[1]).unwrapOr(0);
                    p.username = parts[2];
                    p.lastSeenMs = numFromString<uint64_t>(parts[3]).unwrapOr(0);
                    p.matchedWith = numFromString<int>(parts[4]).unwrapOr(0);
                    p.levelID = numFromString<int>(parts[5]).unwrapOr(0);
                    p.maxAttempts = numFromString<int>(parts[6]).unwrapOr(0);
                    p.syncLevelID = numFromString<int>(parts[7]).unwrapOr(0);

                    if (p.accountID <= 0 || p.lastSeenMs < cutoff) continue;
                    if (latestByPlayer.find(p.accountID) == latestByPlayer.end() ||
                        p.lastSeenMs > latestByPlayer[p.accountID].lastSeenMs) {
                        latestByPlayer[p.accountID] = p;
                    }
                }

                Loader::get()->queueInMainThread([this, myID, latestByPlayer, onUIUpdated]() {
                    peers.clear();
                    std::vector<LobbyPeer> candidates;

                    for (auto const& [id, peer] : latestByPlayer) {
                        peers.push_back(peer);
                        if (id != myID && peer.matchedWith == 0) {
                            candidates.push_back(peer);
                        }
                    }

                    // 1. Check if a host peer already matched with us
                    for (auto const& peer : peers) {
                        if (peer.accountID != myID && peer.matchedWith == myID &&
                            peer.levelID > 99 && peer.levelID != 124 &&
                            peer.maxAttempts >= 3 && peer.maxAttempts <= 10) {
                            startMatch(peer.accountID, peer.username, peer.levelID, peer.maxAttempts, peer.syncLevelID);
                            return;
                        }
                    }

                    // 2. Otherwise roll a random other player in the lobby
                    if (!candidates.empty() && !currentMatch.active) {
                        int idx = randomInt(0, static_cast<int>(candidates.size()) - 1);
                        auto chosen = candidates[idx];

                        if (myID < chosen.accountID) {
                            int attempts = randomInt(3, 10);
                            pickValidMatchLevelID([this, chosen, attempts](int lvlID) {
                                if (currentMatch.active) return;
                                sendHeartbeat(chosen.accountID, lvlID, attempts);
                                startMatch(chosen.accountID, chosen.username, lvlID, attempts, chosen.syncLevelID);
                            });
                            return;
                        }
                    }

                    if (onUIUpdated) onUIUpdated();
                });
            });
    }

    void startMatch(int oppID, std::string const& oppName, int lvlID, int attempts, int oppSyncID) {
        if (currentMatch.active) return;
        if (lvlID <= 99 || lvlID == 124) {
            lvlID = randomFallbackLevelID();
        }
        currentMatch.active = true;
        currentMatch.opponentAccountID = oppID;
        currentMatch.opponentName = oppName;
        currentMatch.targetLevelID = lvlID;
        currentMatch.maxAttempts = std::clamp(attempts, 3, 10);
        currentMatch.opponentSyncLevelID = oppSyncID;

        if (onMatchFound) {
            onMatchFound(currentMatch);
        }
    }

    void pushStateToLevel(PlayerSyncState const& state) {
        int syncID = currentMatch.mySyncLevelID;
        if (syncID <= 0) return;

        auto acc = GJAccountManager::get();
        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = fmt::format(
            "accountID={}&gjp2={}&levelID={}&levelName=RNK_SYNC_{}&levelDesc={}&levelVersion=1&levelLength=0&audioTrack=0&auto=0&password=0&original=0&twoPlayer=0&songID=0&objects=0&coins=0&requestedStars=0&unlisted=1&wt=0&wt2=0&levelString=kS1,40,kS2,125,kS3,255;&secret=Wmfd2893gb7",
            acc->m_accountID,
            acc->m_GJP2,
            syncID,
            acc->m_accountID,
            state.serialize()
        );

        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/uploadGJLevel21.php", getBaseUrl())), [](web::WebResponse) {});
    }

    void pullOpponentState(std::function<void(PlayerSyncState)> callback) {
        int oppSyncID = currentMatch.opponentSyncLevelID;
        if (oppSyncID <= 0) return;

        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = fmt::format("levelID={}&secret=Wmfd2893gb7", oppSyncID);
        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/downloadGJLevel22.php", getBaseUrl())), [callback](web::WebResponse res) {
            if (!res.ok()) return;
            auto text = res.string().unwrapOr("");
            if (text.empty() || text == "-1") return;

            auto tokens = utils::string::split(text, ":");
            for (size_t i = 0; i + 1 < tokens.size(); i += 2) {
                if (tokens[i] == "3") {
                    if (auto parsed = PlayerSyncState::deserialize(tokens[i + 1])) {
                        callback(*parsed);
                    }
                    break;
                }
            }
        });
    }
};

// ---------------------------------------------------------------------------
// Lobby Popup (Spawns on Versus Button Press, Rolls Match Every 10s)
// ---------------------------------------------------------------------------

class RankedLobbyPopup : public FLAlertLayer {
protected:
    CCLabelBMFont* m_statusLabel = nullptr;
    CCLabelBMFont* m_countdownLabel = nullptr;
    CCLabelBMFont* m_playersLabel = nullptr;
    float m_matchmakerTimer = 0.f;
    bool m_launched = false;

    bool init() {
        if (!FLAlertLayer::init(nullptr, "RANKED LOBBY", "Searching for players...", "Leave", nullptr, 360.f, false, 220.f, 1.f)) {
            return false;
        }

        auto winSize = CCDirector::get()->getWinSize();

        m_playersLabel = CCLabelBMFont::create("Players in lobby: 1 (You)", "bigFont.fnt");
        m_playersLabel->setScale(0.45f);
        m_playersLabel->setPosition({winSize.width / 2.f, winSize.height / 2.f + 25.f});
        m_mainLayer->addChild(m_playersLabel);

        m_countdownLabel = CCLabelBMFont::create("Random match roll in: 10.0s", "goldFont.fnt");
        m_countdownLabel->setScale(0.55f);
        m_countdownLabel->setPosition({winSize.width / 2.f, winSize.height / 2.f - 5.f});
        m_mainLayer->addChild(m_countdownLabel);

        m_statusLabel = CCLabelBMFont::create("Joined lobby. Matching every 10s...", "chatFont.fnt");
        m_statusLabel->setScale(0.75f);
        m_statusLabel->setPosition({winSize.width / 2.f, winSize.height / 2.f - 35.f});
        m_mainLayer->addChild(m_statusLabel);

        StandaloneRankedManager::get().currentMatch.active = false;
        StandaloneRankedManager::get().onMatchFound = [this](MatchConfig cfg) {
            if (m_launched) return;
            m_launched = true;
            this->launchRankedLevel(cfg);
        };

        StandaloneRankedManager::get().ensureMySyncLevel([this](int) {
            StandaloneRankedManager::get().sendHeartbeat();
            StandaloneRankedManager::get().pollLobbyAndMaybeMatch([this]() { refreshLobbyUI(); });
        });

        this->schedule(schedule_selector(RankedLobbyPopup::tickLobby), 0.1f);
        return true;
    }

    void refreshLobbyUI() {
        if (!m_playersLabel || m_launched) return;
        auto const& peers = StandaloneRankedManager::get().peers;
        int myID = GJAccountManager::get()->m_accountID;

        std::vector<std::string> names;
        for (auto const& p : peers) {
            if (p.accountID == myID) {
                names.push_back(fmt::format("{} (You)", p.username));
            } else {
                names.push_back(p.username);
            }
        }
        if (names.empty()) {
            names.push_back(fmt::format("{} (You)", GJAccountManager::get()->m_username));
        }

        m_playersLabel->setString(fmt::format("Lobby ({}): {}", names.size(), fmt::join(names, ", ")).c_str());
        m_playersLabel->limitLabelWidth(310.f, 0.45f, 0.2f);
    }

    void tickLobby(float dt) {
        if (m_launched) return;

        m_matchmakerTimer += dt;
        float remaining = std::max(0.f, 10.f - m_matchmakerTimer);
        m_countdownLabel->setString(fmt::format("Random match roll in: {:.1f}s", remaining).c_str());

        if (m_matchmakerTimer >= 10.f) {
            m_matchmakerTimer = 0.f;
            m_statusLabel->setString("Rolling random player in lobby...");
            StandaloneRankedManager::get().sendHeartbeat();
            StandaloneRankedManager::get().pollLobbyAndMaybeMatch([this]() {
                refreshLobbyUI();
                if (!m_launched) {
                    m_statusLabel->setString("No opponent matched this roll.");
                }
            });
        }
    }

    void launchRankedLevel(MatchConfig cfg) {
        m_statusLabel->setString(fmt::format("Matched vs {}! Level #{} ({} att)",
            cfg.opponentName, cfg.targetLevelID, cfg.maxAttempts).c_str());

        auto req = web::WebRequest();
        req.userAgent("");
        std::string body = fmt::format("levelID={}&secret=Wmfd2893gb7", cfg.targetLevelID);
        req.bodyString(body);
        req.header("Content-Type", "application/x-www-form-urlencoded");

        async::spawn(req.post(fmt::format("{}/downloadGJLevel22.php", StandaloneRankedManager::get().getBaseUrl())),
            [this, cfg](web::WebResponse res) {
                Loader::get()->queueInMainThread([this, cfg, res]() {
                    if (!res.ok()) {
                        m_launched = false;
                        StandaloneRankedManager::get().currentMatch.active = false;
                        Notification::create("Failed to download match level.", NotificationIcon::Error)->show();
                        return;
                    }

                    auto raw = res.string().unwrapOr("");
                    if (raw.empty() || raw == "-1") {
                        m_launched = false;
                        StandaloneRankedManager::get().currentMatch.active = false;
                        Notification::create(fmt::format("Level {} unavailable; waiting for next roll.", cfg.targetLevelID), NotificationIcon::Warning)->show();
                        return;
                    }

                    auto level = GJGameLevel::create();
                    level->m_levelID = cfg.targetLevelID;

                    auto tokens = utils::string::split(raw, ":");
                    for (size_t i = 0; i + 1 < tokens.size(); i += 2) {
                        if (tokens[i] == "2") {
                            level->m_levelName = tokens[i + 1];
                        } else if (tokens[i] == "4") {
                            level->m_levelString = ZipUtils::decompressString(tokens[i + 1], false, 0);
                        }
                    }

                    auto scene = PlayLayer::scene(level, false, false);
                    CCDirector::get()->replaceScene(CCTransitionFade::create(0.5f, scene));
                });
            });
    }

    void onExit() override {
        this->unschedule(schedule_selector(RankedLobbyPopup::tickLobby));
        FLAlertLayer::onExit();
    }

public:
    static RankedLobbyPopup* create() {
        auto ret = new RankedLobbyPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// ---------------------------------------------------------------------------
// Versus Button Hook -> Opens Ranked Lobby
// ---------------------------------------------------------------------------

class $modify(RankedVersusPopup, VersusPopup) {
    bool init(GJGameLevel* level) {
        if (!VersusPopup::init(level)) return false;
        return true;
    }

    // Intercept the Versus action trigger so it spawns into our lobby instead
    void onVersus(CCObject* sender) {
        if (GJAccountManager::get()->m_accountID <= 0) {
            FLAlertLayer::create("Account Required", "Log into a GDPS account first to enter the Ranked Lobby.", "OK")->show();
            return;
        }
        RankedLobbyPopup::create()->show();
    }
};

// ---------------------------------------------------------------------------
// Match PlayLayer: Enforces 3-10 Attempts & Syncs Opponent Position
// ---------------------------------------------------------------------------

class $modify(RankedMatchPlayLayer, PlayLayer) {
    struct Fields {
        bool isMatch = false;
        int maxAttempts = 0;
        int bestPercent = 0;
        int opponentPercent = 0;
        bool beatLevel = false;
        bool matchFinished = false;
        float syncTimer = 0.f;
        float lerpAlpha = 0.f;
        PlayerObject* opponentGhost = nullptr;
        PlayerSyncState prevState;
        PlayerSyncState targetState;
    };

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

        auto& cfg = StandaloneRankedManager::get().currentMatch;
        if (cfg.active && level && level->m_levelID == cfg.targetLevelID) {
            m_fields->isMatch = true;
            m_fields->maxAttempts = cfg.maxAttempts;

            auto ghost = PlayerObject::create(1, 1, this, this, true);
            ghost->setOpacity(160);
            ghost->setColor({0, 255, 200});
            ghost->setSecondColor({255, 255, 255});
            m_objectLayer->addChild(ghost, 10);
            m_fields->opponentGhost = ghost;

            Notification::create(
                fmt::format("Ranked vs {} ({} attempts)", cfg.opponentName, cfg.maxAttempts),
                NotificationIcon::Info
            )->show();
        }
        return true;
    }

    void finishMatch(std::string const& reason) {
        if (m_fields->matchFinished) return;
        m_fields->matchFinished = true;
        StandaloneRankedManager::get().currentMatch.active = false;

        std::string outcome;
        if (m_fields->beatLevel) {
            outcome = "You beat the level and won!";
        } else if (m_fields->bestPercent > m_fields->opponentPercent) {
            outcome = fmt::format("You got farther ({}% vs {}%)!", m_fields->bestPercent, m_fields->opponentPercent);
        } else if (m_fields->bestPercent < m_fields->opponentPercent) {
            outcome = fmt::format("{} got farther ({}% vs {}%)!",
                StandaloneRankedManager::get().currentMatch.opponentName,
                m_fields->opponentPercent,
                m_fields->bestPercent);
        } else {
            outcome = fmt::format("Tie at {}%!", m_fields->bestPercent);
        }

        FLAlertLayer::create("Match Complete", fmt::format("{}\n{}", reason, outcome).c_str(), "OK")->show();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (!m_fields->isMatch || m_fields->matchFinished) return;

        if (m_attempts > m_fields->maxAttempts) {
            finishMatch(fmt::format("Reached the {}-attempt limit.", m_fields->maxAttempts));
        }
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (!m_fields->isMatch || m_fields->matchFinished) return;

        int pct = this->getCurrentPercentInt();
        if (pct > m_fields->bestPercent) {
            m_fields->bestPercent = pct;
        }

        float interval = std::max(0.25f, StandaloneRankedManager::get().getSyncIntervalMs() / 1000.f);
        m_fields->syncTimer += dt;
        m_fields->lerpAlpha = std::min(1.f, m_fields->lerpAlpha + (dt / interval));

        if (m_fields->opponentGhost) {
            auto& prev = m_fields->prevState;
            auto& target = m_fields->targetState;
            float t = m_fields->lerpAlpha;

            m_fields->opponentGhost->setPosition({
                prev.x + (target.x - prev.x) * t,
                prev.y + (target.y - prev.y) * t
            });
            m_fields->opponentGhost->setRotation(prev.rotation + (target.rotation - prev.rotation) * t);
            m_fields->opponentGhost->setVisible(!target.isDead);
        }

        if (m_fields->syncTimer >= interval) {
            m_fields->syncTimer = 0.f;

            PlayerSyncState localState;
            localState.x = m_player1->getPositionX();
            localState.y = m_player1->getPositionY();
            localState.rotation = m_player1->getRotation();
            localState.isDead = m_player1->m_isDead;
            localState.percent = pct;
            localState.timestamp = StandaloneRankedManager::get().nowMs();

            StandaloneRankedManager::get().pushStateToLevel(localState);
            StandaloneRankedManager::get().pullOpponentState([this](PlayerSyncState newState) {
                Loader::get()->queueInMainThread([this, newState]() {
                    if (m_fields->matchFinished) return;
                    m_fields->prevState = m_fields->targetState;
                    m_fields->targetState = newState;
                    m_fields->lerpAlpha = 0.f;
                    if (newState.percent > m_fields->opponentPercent) {
                        m_fields->opponentPercent = newState.percent;
                    }
                });
            });
        }
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        if (!m_fields->isMatch || m_fields->matchFinished) return;

        m_fields->beatLevel = true;
        m_fields->bestPercent = 100;
        finishMatch("Level completed!");
    }
};