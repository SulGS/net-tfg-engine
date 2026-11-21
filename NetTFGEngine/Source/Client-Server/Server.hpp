#pragma once

#include <deque>
#include <set>
#include <GameNetworkingSockets/steam/steamnetworkingtypes.h>
#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>
#include "netcode/netcode_common.hpp"
#include "netcode/server_netcode.hpp"
#include "netcode/valve_sockets_session.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Utils/PlayerKey.hpp"
#include "Utils/GameVersion.hpp"
#include <set>
#include <map>
#include <vector>
#include <memory>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <functional>
#include <optional>
#include <atomic>
#include <mutex>
#include <thread>

#include <string>
#include <sstream>
#include <cstdint>

std::string HashToString(const uint8_t hash[SHA256_DIGEST_LENGTH]) {
    static const char hexDigits[] = "0123456789abcdef";
    std::string str;
    str.reserve(SHA256_DIGEST_LENGTH * 2); // 64 chars for SHA-256

    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        uint8_t byte = hash[i];
        str.push_back(hexDigits[byte >> 4]);      // high nibble
        str.push_back(hexDigits[byte & 0x0F]);    // low nibble
    }

    return str;
}


struct ServerConfig {
    uint16_t port;
    size_t minPlayers;
    size_t maxPlayers;
    bool allowMidGameJoin;
    bool stopOnBelowMin;
    bool allowReconnection;
    bool requireClientId;
    int maxFrames;
    std::chrono::seconds reconnectionTimeout;
    // Only these client ids may join (empty = anyone). Set by the matchmaker to the matched players.
    std::vector<std::string> allowedClientIds;
    // Every hello (reconnections included) must carry the PlayerKey registered for its
    // client id in playerKeys. Turn off only for direct connections during development.
    bool checkPlayerKeys;
    std::map<std::string, std::string> playerKeys;  // client id -> PlayerKey
    // Give up if minPlayers haven't joined within this time (0 = wait forever).
    std::chrono::seconds joinTimeout;
    // Stop once no player has been connected for this long during the game (0 = never).
    std::chrono::seconds emptyTimeout;
    // Called once the listen socket is open, before waiting for players.
    std::function<void()> onListening;

    ServerConfig(uint16_t p = 7777)
        : port(p)
        , minPlayers(2)
        , maxPlayers(2)
        , allowMidGameJoin(false)
        , stopOnBelowMin(true)
        , allowReconnection(false)
        , requireClientId(false)
        , maxFrames(0)
        , reconnectionTimeout(30)
        , checkPlayerKeys(true)
        , joinTimeout(0)
        , emptyTimeout(0)
    {
    }
};

class Server {
public:
    Server(std::unique_ptr<IGameLogic> gameLogic,
        const ServerConfig& config = ServerConfig())
        : server_(std::move(gameLogic))
        , config_(config)
        , running_(true)
        , activePlayerCount_(0)
    {
    }

    int RunServer() {

        if (!net_.InitGNS()) {
            return 1;
        }

        if (!net_.InitHost(config_.port)) {
            return 1;
        }

        PrintServerConfig();

        if (config_.onListening) {
            config_.onListening();
        }

        if (!WaitForClients()) {
            return 1;
        }

        // The lobby's names in one round, ahead of GAME_START on the same reliable channel.
        BroadcastPlayerNames();
        BroadcastGameStart();
        gameRunning_.store(true);
        gameStartTime_ = std::chrono::steady_clock::now();

        Debug::Info("Server") << "Starting server game loop.\n";
        RunServerLoop();

        return 0;
    }

private:
    GNSSession net_;
    ServerNetcode server_;
    ServerConfig config_;
    // Once the game loop runs, the network thread (ServerNetworkThread) and the tick loop (RunServerLoop) both read and
    // modify peerInfo_, allPlayers_ and pendingReconnections_: every access from then on holds peersMutex_. Lock order is
    // peersMutex_ -> ServerNetcode's mutex (never the other way round).
    std::mutex peersMutex_;

    // Input relay (peersMutex_): each player's last RELAY_REDUNDANCY inputs, sent to every peer once per tick; the
    // frames of each player already received (to drop the repeats of the unreliable bundles).
    std::map<int, std::deque<InputEntry>> relayRing_;
    std::map<int, std::set<int>> seenInputFrames_;
    bool relayDirty_ = false;
    // Per-tick serialization buffers, reused.
    std::vector<uint8_t> relayBuf_, deltaBuf_, eventBuf_;
    std::vector<InputEntry> relayEntries_;
    std::map<HSteamNetConnection, PeerInfo> peerInfo_;
    std::vector<PeerInfo> allPlayers_;
    std::atomic<bool> running_;
    std::atomic<size_t> activePlayerCount_;
    std::set<int> pendingReconnections_;

    std::vector<long long> tickDurations_;
    const size_t MAX_SAMPLES = 30;

    // True from GAME_START on. Before it, a returning player is just a player again (it waits for GAME_START like the
    // rest); after it, anyone joining needs the full state, so it is accepted as a reconnection.
    std::atomic<bool> gameRunning_{ false };

    // Start gate: the game's start countdown waits (IGameLogic::OnAllPlayersReady) until every connected player sent
    // PACKET_CLIENT_READY, or READY_WAIT_CAP after GAME_START so one stuck loader can't hold the match forever.
    static constexpr std::chrono::seconds READY_WAIT_CAP{ 30 };
    bool allReadyAnnounced_ = false;
    std::chrono::steady_clock::time_point gameStartTime_;

    // Fewest players a match starts with when the join timeout runs out before everyone joined.
    static constexpr size_t MIN_PLAYERS_TO_START_EARLY = 2;

    // Ticks slower than this are logged with where the time went (alpha test 2026-11-11: 0.4-0.9 s stalls hit every
    // client of a match at once, and there were no server logs to say why).
    static constexpr long long SLOW_TICK_US = 50000;
    // Longest the network thread held peersMutex_ in one pass since the last slow-tick report (the tick loop waits on it).
    std::atomic<long long> netLockMaxUs_{ 0 };
    std::atomic<long long> netPumpMaxUs_{ 0 };   // longest PumpCallbacks (GNS connection callbacks), same window

    static void StoreMax(std::atomic<long long>& target, long long value) {
        long long prev = target.load();
        while (value > prev && !target.compare_exchange_weak(prev, value)) {}
    }

    static long long UsSince(std::chrono::steady_clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t).count();
    }

    bool IsValidClientId(const std::string& clientId) {
        if (clientId.empty() || clientId.length() > 63) {
            return false;
        }

        for (char c : clientId) {
            if (!std::isalnum(c) && c != '-' && c != '_') {
                return false;
            }
        }
        return true;
    }

    void SendServerAccept(HSteamNetConnection conn, int playerId, bool isReconnection) {
        ServerAcceptPacket accept;
        accept.type = PACKET_SERVER_ACCEPT;
        accept.playerId = playerId;
        accept.isReconnection = isReconnection;

        ISteamNetworkingSockets* sockets = net_.GetSockets();
        if (sockets) {
            sockets->SendMessageToConnection(conn, &accept,
                sizeof(accept), k_nSteamNetworkingSend_Reliable, nullptr);
        }
    }

    void SendServerReject(HSteamNetConnection conn, ServerRejectReason reason) {
        ServerRejectPacket reject{};
        reject.type = PACKET_SERVER_REJECT;
        reject.reason = reason;
        const std::string version = GameVersion::Get();
        static_assert(sizeof(reject.serverGameVersion) == GameVersion::MAX_LENGTH + 1, "reject must fit a full game version");
        std::memcpy(reject.serverGameVersion, version.data(), version.size());

        ISteamNetworkingSockets* sockets = net_.GetSockets();
        if (sockets) {
            sockets->SendMessageToConnection(conn, &reject, sizeof(reject), k_nSteamNetworkingSend_Reliable, nullptr);
        }
    }

    // Every player that ever joined keeps its name (and slot) while disconnected, so its ship stays labelled.
    std::map<int, std::string> CollectPlayerNames() const {
        std::map<int, std::string> names;
        for (const PeerInfo& p : allPlayers_) {
            names[p.playerId] = p.clientId;
        }
        return names;
    }

    // Into the server's own logic (Playable::name) and out to every connected client. Called on each accept, so a
    // (re)joining client gets the full list and the others learn the newcomer's name. Sent after the accept on the
    // same reliable connection, so it never overtakes it.
    void BroadcastPlayerNames() {
        const std::map<int, std::string> names = CollectPlayerNames();
        server_.GetGameLogic()->SetPlayerNames(names);
        for (const auto& [conn, info] : peerInfo_) {
            if (info.isConnected) {
                net_.SendPlayerNames(conn, names);
            }
        }
    }

    PeerInfo* FindPlayerByClientId(const std::string& clientId) {
        auto it = std::find_if(allPlayers_.begin(), allPlayers_.end(),
            [&clientId](const PeerInfo& p) { return p.clientId == clientId; });

        if (it == allPlayers_.end()) {
            return nullptr;
        }

        return &(*it);
    }

    bool IsClientIdInUse(const std::string& clientId) {
        auto it = std::find_if(peerInfo_.begin(), peerInfo_.end(),
            [&clientId](const auto& p) {
                return p.second.clientId == clientId;
            });

        return it != peerInfo_.end();
    }

    bool HandleNewConnectionInGame(HSteamNetConnection conn, const std::string& clientId) {
        if (!config_.allowMidGameJoin) {
            Debug::Info("Server") << "New connection rejected (mid-game join disabled): " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        if (peerInfo_.size() >= config_.maxPlayers) {
            Debug::Info("Server") << "New connection rejected: server full ("
                << peerInfo_.size() << "/" << config_.maxPlayers << ")\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        if (config_.requireClientId && !IsValidClientId(clientId)) {
            Debug::Info("Server") << "New connection rejected (invalid client ID): " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        if (IsClientIdInUse(clientId)) {
            Debug::Info("Server") << "New connection rejected (duplicate ID): " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        PeerInfo info;
        info.connection = conn;
        info.clientId = clientId;
        info.isConnected = true;
        info.playerId = static_cast<int>(allPlayers_.size());
        allPlayers_.push_back(info);
        peerInfo_[conn] = info;

        Debug::Info("Server") << "Player " << info.playerId
            << " (" << clientId << ") joined mid-game\n";

        SendServerAccept(conn, info.playerId, false);
        BroadcastPlayerNames();
        // Only now: the tick loop sends the full state as soon as it sees this, and it must not overtake the accept.
        peerInfo_[conn].pendingReceiveFullState = true;
        activePlayerCount_++;

        return true;
    }

    bool HandleReconnection(HSteamNetConnection conn, const std::string& clientId) {
        PeerInfo* playerInfo = FindPlayerByClientId(clientId);

        if (!playerInfo || playerInfo->isConnected) {
            Debug::Info("Server") << "Unknown client attempted reconnection: " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            now - playerInfo->disconnectTime);

        if (elapsed > config_.reconnectionTimeout && config_.reconnectionTimeout.count() > 0) {
            Debug::Info("Server") << "Reconnection timeout exceeded for " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        if (!playerInfo->isConnected)
            activePlayerCount_++;

        playerInfo->connection = conn;
        playerInfo->isConnected = true;
        peerInfo_[conn] = *playerInfo;

        Debug::Info("Server") << "Player " << playerInfo->playerId << " (" << clientId
            << ") reconnected after " << elapsed.count() << "s\n";

        SendServerAccept(conn, playerInfo->playerId, true);
        BroadcastPlayerNames();
        server_.OnPlayerReconnected(playerInfo->playerId);   // back to real input (see ServerNetcode::SimulateFrame)
        peerInfo_[conn].pendingReceiveFullState = true;       // sent by the tick loop, see the CLIENT_HELLO reconnection path

        return true;
    }

    // Network thread, peersMutex_ held. A bundle repeats the sender's last inputs (unreliable + redundancy): only frames
    // not seen before count. Each one is applied as before (a late one at the current frame) and queued for the relay
    // the tick loop sends to everyone.
    void HandleInputBundle(const PeerInfo& sender, const uint8_t* data, int len) {
        static thread_local std::vector<InputEntry> entries;
        if (!net_.ParseInputBundle(data, static_cast<size_t>(len), entries)) {
            Debug::Info("Server") << "[SERVER] Malformed input bundle, len=" << len << "\n";
            return;
        }
        std::sort(entries.begin(), entries.end(), [](const InputEntry& a, const InputEntry& b) { return a.frame < b.frame; });

        std::set<int>& seen = seenInputFrames_[sender.playerId];
        for (InputEntry ie : entries) {
            if (!seen.insert(ie.frame).second) continue;   // a repeat
            ie.playerId = sender.playerId;

            const int currentFrame = server_.GetCurrentFrame();
            if (ie.frame < currentFrame)
                ie.frame = currentFrame;

            server_.OnClientInputReceived(ie);

            std::deque<InputEntry>& ring = relayRing_[ie.playerId];
            ring.push_back(ie);
            while (ring.size() > static_cast<size_t>(RELAY_REDUNDANCY)) ring.pop_front();
            relayDirty_ = true;
        }
        // Only a window of recent frames is needed to spot repeats.
        if (!seen.empty()) {
            const int newest = *seen.rbegin();
            while (!seen.empty() && *seen.begin() < newest - 4 * INPUT_REDUNDANCY) seen.erase(seen.begin());
        }
    }

    void HandleClientHelloDuringGame(HSteamNetConnection conn, const uint8_t* data, int len) {
        if (!config_.allowReconnection) {
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return;
        }

        if (len < sizeof(ClientHelloPacket)) {
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return;
        }

        const ClientHelloPacket* hello = (const ClientHelloPacket*)data;
        std::string clientId(hello->clientId, strnlen(hello->clientId, sizeof(hello->clientId)));
        std::string playerKey(hello->playerKey, strnlen(hello->playerKey, sizeof(hello->playerKey)));
        std::string gameVersion(hello->gameVersion, strnlen(hello->gameVersion, sizeof(hello->gameVersion)));

        Debug::Info("Server") << "Client attempting connection/reconnection during game: " << clientId << "\n";

        net_.AddConnectionToPollGroup(conn);

        // Reuse the normal handler for consistency
        HandleNewClient(conn, clientId, playerKey, gameVersion);
    }

    void HandleReceiveEventInGame(HSteamNetConnection conn, const uint8_t* data, int len) {
        if (len < 1) {
            return;
        }

        uint8_t type = data[0];

        if (type == PACKET_CLIENT_HELLO) {
            Debug::Info("Server") << "Received CLIENT_HELLO during game, len=" << len << "\n";
            HandleClientHelloDuringGame(conn, data, len);
            return;
        }

        // Every other packet needs a connection that passed CLIENT_HELLO (id + player key). GNS accepts any incoming
        // connection, and peerInfo_[conn] on an unknown one inserted a zeroed PeerInfo: playerId 0, so anyone could
        // drive player 0's ship without a key, and closing that connection then disconnected the real player 0.
        auto peerIt = peerInfo_.find(conn);
        if (peerIt == peerInfo_.end() || !peerIt->second.isConnected) {
            return;
        }
        PeerInfo& sender = peerIt->second;

        if (type == PACKET_INPUT_BUNDLE) {
            HandleInputBundle(sender, data, len);
            return;
        }

        if (type == PACKET_CLIENT_READY) {
            if (!sender.levelReady) {
                sender.levelReady = true;
                const auto loadS = std::chrono::duration<double>(std::chrono::steady_clock::now() - gameStartTime_).count();
                Debug::Info("Server") << "Player " << sender.playerId << " (" << sender.clientId << ") loaded the level "
                    << std::fixed << std::setprecision(1) << loadS << " s after game start\n";
            }
            return;
        }

        if (type == PACKET_INPUT_DELAY) {
            InputDelayPacket packet = net_.ParseInputDelaySync(data, len);

            net_.SendInputDelaySync(conn, packet);


            return;
        }

		if (type == PACKET_HASH) 
        {
			HashPacket packet = net_.ParseHashPacket(data, len);

			uint8_t computedHash[SHA256_DIGEST_LENGTH];
			server_.GetHashAtFrame(packet.frame, computedHash);

			bool match = (std::memcmp(packet.hash, computedHash, SHA256_DIGEST_LENGTH) == 0);

            if (!match) 
            {
				sender.pendingReceiveFullState = true;
				Debug::Info("Server") << "[SERVER] Hash mismatch from player "
					<< sender.playerId << " at frame " << packet.frame << "\n";

				Debug::Info("Server") << "Received hash: " << HashToString(packet.hash) << " Server hash: " << HashToString(computedHash) << "\n";
            }

			return;
		}

        Debug::Info("Server") << "[SERVER] Received unknown packet type " << (int)type << ", len=" << len << "\n";
    }

    int HandleDisconnectInGame(HSteamNetConnection conn) {
        auto it = peerInfo_.find(conn);

        if (it == peerInfo_.end()) {
            return -1;
        }

        int playerId = it->second.playerId;
        Debug::Info("Server") << "Player " << playerId << " disconnected\n";

        if (config_.allowReconnection) {
            // Mark as disconnected but keep in allPlayers_ for reconnection
            it->second.isConnected = false;
            it->second.disconnectTime = std::chrono::steady_clock::now();

            for (auto& p : allPlayers_) {
                if (p.playerId == playerId) {
                    p.isConnected = false;
                    p.disconnectTime = it->second.disconnectTime;
                    break;
                }
            }

            if (config_.reconnectionTimeout.count() > 0) {
                Debug::Info("Server") << "Player " << playerId
                    << " can reconnect within "
                    << config_.reconnectionTimeout.count() << " seconds\n";
            }
            else {
                Debug::Info("Server") << "Player " << playerId
                    << " can reconnect indefinitely\n";
            }
        }

        peerInfo_.erase(it);
        if (activePlayerCount_ > 0) {
            activePlayerCount_--;
        }

        if (config_.stopOnBelowMin && activePlayerCount_ < config_.minPlayers) {
            Debug::Info("Server") << "Not enough active clients (" << activePlayerCount_.load()
                << " < " << config_.minPlayers << "). Stopping server.\n";
            running_ = false;
        }

		return playerId;
    }

    void HandleConnectInGame(HSteamNetConnection conn) {
        Debug::Info("Server") << "New connection during game, waiting for identification...\n";
    }

    size_t CountActivePlayers() {
        return std::count_if(peerInfo_.begin(), peerInfo_.end(),
            [](const auto& p) { return p.second.isConnected; });
    }

    void PollConnectionEvents() {
        ISteamNetworkingSockets* sockets = net_.GetSockets();
        if (!sockets) return;

        while (sockets->GetConnectionUserData(net_.GetListenSocket())) {
            // This is a simplified approach; in production you'd use proper callbacks
            // For now we rely on message polling to detect connection state changes
            break;
        }
    }

    

    bool HandleNewClient(HSteamNetConnection conn, const std::string& clientId, const std::string& playerKey,
        const std::string& gameVersion) {
        // First: a client built from another game version would desync (different logic/packets) even if all else matches.
        if (!GameVersion::IsCompatibleWithLocal(gameVersion)) {
            Debug::Info("Server") << "Rejected " << clientId << ": game version " << (gameVersion.empty() ? "unset" : gameVersion)
                << " differs from the server's " << GameVersion::Get() << "\n";
            // Reject packet first so the client can tell the player which versions differ; linger = true flushes it
            // before the close, whose end reason repeats the cause in case the packet is lost anyway.
            SendServerReject(conn, REJECT_GAME_VERSION);
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Min + REJECT_GAME_VERSION,
                "game version mismatch", true);
            return false;
        }

        if (config_.requireClientId && !IsValidClientId(clientId)) {
            Debug::Info("Server") << "Invalid client ID format: " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        if (!config_.allowedClientIds.empty() &&
            std::find(config_.allowedClientIds.begin(), config_.allowedClientIds.end(), clientId) == config_.allowedClientIds.end()) {
            Debug::Info("Server") << "Client ID not assigned to this match: " << clientId << "\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        // Before the reconnection handling below, which would drop the current connection
        // of this id: only the install matched with this nickname may take its place.
        if (config_.checkPlayerKeys) {
            auto keyIt = config_.playerKeys.find(clientId);
            if (keyIt == config_.playerKeys.end() || !PlayerKey::Equals(keyIt->second, playerKey)) {
                Debug::Info("Server") << "Rejected " << clientId << ": wrong or missing player key\n";
                net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
                return false;
            }
        }

        PeerInfo* existingPlayer = FindPlayerByClientId(clientId);

        bool isReconnection = (existingPlayer != nullptr && !existingPlayer->isConnected);
        bool isAlreadyConnected = (existingPlayer != nullptr && existingPlayer->isConnected);

        if (isAlreadyConnected) {
            Debug::Info("Server") << "Duplicate client ID already connected: " << clientId << "\n";
            Debug::Info("Server") << "DEBUG: Existing connection is " << existingPlayer->connection << ", new is " << conn << "\n";

            // Force close the old connection and accept the new one as reconnection
            auto oldConnIt = peerInfo_.find(existingPlayer->connection);
            if (oldConnIt != peerInfo_.end()) {
                Debug::Info("Server") << "Forcing old connection closed and treating as reconnection\n";
                peerInfo_.erase(oldConnIt);
                net_.GetSockets()->CloseConnection(existingPlayer->connection, 0, nullptr, false);
                isReconnection = true;
            }
        }

        if (isReconnection && config_.allowReconnection) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                now - existingPlayer->disconnectTime);

            if (elapsed > config_.reconnectionTimeout && config_.reconnectionTimeout.count() > 0) {
                Debug::Info("Server") << "Reconnection timeout exceeded for " << clientId << "\n";
                net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
                return false;
            }

            existingPlayer->connection = conn;
            existingPlayer->isConnected = true;
            peerInfo_[conn] = *existingPlayer;
            peerInfo_[conn].levelReady = false;
            activePlayerCount_++;

            Debug::Info("Server") << "Player " << existingPlayer->playerId
                << " (" << clientId << ") reconnected after "
                << elapsed.count() << "s\n";

            // Back before the game started (left the lobby and came back): nothing to resync, it waits for GAME_START
            // like everyone else. As a reconnection it would wait for a full state the tick loop doesn't send yet.
            if (!gameRunning_.load()) {
                SendServerAccept(conn, existingPlayer->playerId, false);
                // Names go out once, right before GAME_START (RunServer): not one round per player joining the lobby.
                return true;
            }

            SendServerAccept(conn, existingPlayer->playerId, true);
            BroadcastPlayerNames();
            server_.OnPlayerReconnected(existingPlayer->playerId);   // back to real input (see ServerNetcode::SimulateFrame)

            // The full state goes out from the tick loop (RunServerLoop), not from here: this runs on the network thread,
            // so a tick could slip between reading the state and sending it, and that tick's deltas/events would reach
            // the client BEFORE the state they follow; the client drops everything until the state arrives
            // (WaitForStateUpdateAfterReconnection), so they were lost (e.g. a wall change, stale until the next keyframe).
            // Set after the accept so the state can't overtake it.
            peerInfo_[conn].pendingReceiveFullState = true;
            Debug::Info("Server") << "Queued full state for reconnected player " << existingPlayer->playerId << "\n";

            return true;
        }

        if (peerInfo_.size() >= config_.maxPlayers) {
            Debug::Info("Server") << "Connection rejected: server full\n";
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return false;
        }

        PeerInfo info;
        info.connection = conn;
        info.clientId = clientId;
        info.isConnected = true;
        info.playerId = static_cast<int>(allPlayers_.size());

        allPlayers_.push_back(info);
        peerInfo_[conn] = info;
        activePlayerCount_++;

        Debug::Info("Server") << "Client accepted as Player " << info.playerId
            << " (ID: " << clientId << ")"
            << ". Total clients: " << peerInfo_.size() << "/"
            << config_.maxPlayers << "\n";

        if (gameRunning_.load()) {
            // Joined after the match started (e.g. it started without this player at the join timeout). There is no
            // GAME_START left to wait for and it needs the current state: to the client that is a reconnection.
            Debug::Info("Server") << "Player " << info.playerId << " joined the running match, sending it the full state\n";
            SendServerAccept(conn, info.playerId, true);
            BroadcastPlayerNames();
            server_.OnPlayerConnected(info.playerId);
            peerInfo_[conn].pendingReceiveFullState = true;   // sent by the tick loop, after the accept
            return true;
        }

        SendServerAccept(conn, info.playerId, false);
        // Names go out once, right before GAME_START (RunServer): broadcasting on every join sent 12 rounds to a full lobby.

        if (peerInfo_.size() == config_.minPlayers) {
            Debug::Info("Server") << "Minimum players reached. Game will start.\n";
        }

        return true;
    }

    void HandleClientHello(HSteamNetConnection conn, const uint8_t* data, int len) {
        if (len < sizeof(ClientHelloPacket)) {
            net_.GetSockets()->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            return;
        }

        const ClientHelloPacket* hello = (const ClientHelloPacket*)data;
        std::string clientId(hello->clientId,strnlen(hello->clientId, sizeof(hello->clientId)));
        std::string playerKey(hello->playerKey, strnlen(hello->playerKey, sizeof(hello->playerKey)));
        std::string gameVersion(hello->gameVersion, strnlen(hello->gameVersion, sizeof(hello->gameVersion)));

        Debug::Info("Server") << "Received CLIENT_HELLO from " << clientId << "\n";

        // Add to poll group BEFORE handling (in case it's already connected via callback)
        net_.AddConnectionToPollGroup(conn);

        HandleNewClient(conn, clientId, playerKey, gameVersion);
    }

    bool WaitForClients() {
        bool running = true;
        const auto waitStart = std::chrono::steady_clock::now();

        while (peerInfo_.size() < config_.minPlayers && running) {
            net_.PumpCallbacks();  // CRITICAL: Pump callbacks to process connection state changes
            net_.Poll([&](const uint8_t* data, int len, HSteamNetConnection conn) {
                if (len < 1) {
                    return;
                }

                if (data[0] != PACKET_CLIENT_HELLO) {
                    return;
                }

                HandleClientHello(conn, data, len);
                }, false);

            DropClosedPeersWhileWaiting();

            std::this_thread::sleep_for(std::chrono::milliseconds(100));

            if (config_.joinTimeout.count() > 0 &&
                std::chrono::steady_clock::now() - waitStart > config_.joinTimeout) {
                // A matched player that crashed or never came used to leave the rest waiting until this ran out, then
                // the server just stopped and they saw a CONN_TIMEOUT (alpha test 2026-11-11). Start with whoever came
                // (the missing ones can still join the running match), or tell them the match is off.
                if (peerInfo_.size() >= MIN_PLAYERS_TO_START_EARLY) {
                    Debug::Info("Server") << "Only " << peerInfo_.size() << "/" << config_.minPlayers
                        << " players joined within " << config_.joinTimeout.count() << "s. Starting without the rest.\n";
                    return true;
                }

                Debug::Info("Server") << "Only " << peerInfo_.size() << "/" << config_.minPlayers
                    << " players joined within " << config_.joinTimeout.count() << "s. Calling the match off.\n";
                AbortWaitingPeers();
                running = false;
            }
        }

        return running && peerInfo_.size() >= config_.minPlayers;
    }

    // Before the game: a player that left (crashed, closed the game) frees its place so the count is real. It keeps its
    // player id in allPlayers_, so coming back reuses it (HandleNewClient's reconnection path).
    void DropClosedPeersWhileWaiting() {
        ISteamNetworkingSockets* sockets = net_.GetSockets();
        if (!sockets) return;

        std::vector<HSteamNetConnection> gone;
        for (const auto& [conn, info] : peerInfo_) {
            SteamNetConnectionInfo_t connInfo;
            if (!sockets->GetConnectionInfo(conn, &connInfo) ||
                connInfo.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                connInfo.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally ||
                connInfo.m_eState == k_ESteamNetworkingConnectionState_Dead) {
                gone.push_back(conn);
            }
        }

        for (HSteamNetConnection conn : gone) {
            auto it = peerInfo_.find(conn);
            const int playerId = it->second.playerId;
            Debug::Info("Server") << "Player " << playerId << " (" << it->second.clientId << ") left before the game started\n";
            for (auto& p : allPlayers_) {
                if (p.playerId == playerId) {
                    p.isConnected = false;
                    p.disconnectTime = std::chrono::steady_clock::now();
                }
            }
            peerInfo_.erase(it);
            if (activePlayerCount_ > 0) activePlayerCount_--;
            sockets->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
        }
    }

    // Tells everyone still waiting that the match won't start, then gives GNS a moment to deliver it before exiting.
    void AbortWaitingPeers() {
        ISteamNetworkingSockets* sockets = net_.GetSockets();
        if (!sockets) return;

        const uint8_t packet = PACKET_MATCH_ABORTED;
        for (const auto& [conn, info] : peerInfo_) {
            sockets->SendMessageToConnection(conn, &packet, sizeof(packet), k_nSteamNetworkingSend_Reliable, nullptr);
            sockets->CloseConnection(conn, k_ESteamNetConnectionEnd_App_Min + REJECT_MATCH_ABORTED, "match called off", true);
        }

        const auto flushUntil = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (std::chrono::steady_clock::now() < flushUntil) {
            net_.PumpCallbacks();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    // Tick thread, peersMutex_ held. Releases the game's start once every connected player has loaded, or at the cap.
    void CheckAllPlayersReady() {
        if (allReadyAnnounced_) return;

        std::vector<int> missing;
        for (const auto& [conn, info] : peerInfo_) {
            if (info.isConnected && !info.levelReady) missing.push_back(info.playerId);
        }

        const auto waited = std::chrono::steady_clock::now() - gameStartTime_;
        if (!missing.empty() && waited < READY_WAIT_CAP) return;

        if (missing.empty()) {
            Debug::Info("Server") << "Every player loaded the level, starting the countdown\n";
        }
        else {
            std::ostringstream ids;
            for (int id : missing) ids << " " << id;
            Debug::Warning("Server") << "Players" << ids.str() << " still loading after " << READY_WAIT_CAP.count()
                << " s, starting the countdown without them\n";
        }

        allReadyAnnounced_ = true;
        server_.GetGameLogic()->OnAllPlayersReady();
    }

    void BroadcastGameStart() {
        for (const auto& [conn, info] : peerInfo_) {
            net_.BroadcastGameStart(conn, info.playerId);
        }
    }

    void ServerNetworkThread(std::atomic<bool>& running) {
        while (running.load()) {
            const auto pumpStart = std::chrono::steady_clock::now();
            net_.PumpCallbacks();  // CRITICAL: process connection state changes
            StoreMax(netPumpMaxUs_, UsSince(pumpStart));

            {
                // The handlers below insert/erase peers while RunServerLoop iterates them on the tick thread.
                std::lock_guard<std::mutex> lock(peersMutex_);
                const auto lockedAt = std::chrono::steady_clock::now();
                struct HoldTimer {
                    Server* s; std::chrono::steady_clock::time_point t;
                    ~HoldTimer() { StoreMax(s->netLockMaxUs_, UsSince(t)); }
                } holdTimer{ this, lockedAt };

                net_.Poll([&](const uint8_t* data, int len, HSteamNetConnection conn) {
                    HandleReceiveEventInGame(conn, data, len);
                    }, false);

                ISteamNetworkingSockets* sockets = net_.GetSockets();
                std::vector<HSteamNetConnection> toRemove;

                for (auto& [conn, info] : peerInfo_) {
                    SteamNetConnectionInfo_t connInfo;
                    // An unknown handle counts as gone too: GNSSession closes the handle itself as
                    // soon as the peer drops (ClosedByPeer/ProblemDetectedLocally), so by now
                    // GetConnectionInfo usually fails rather than reporting those states.
                    if (!sockets->GetConnectionInfo(conn, &connInfo) ||
                        connInfo.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                        connInfo.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally ||
                        connInfo.m_eState == k_ESteamNetworkingConnectionState_Dead) {
                        toRemove.push_back(conn);
                    }
                }

                for (auto conn : toRemove) {
                    int pID = HandleDisconnectInGame(conn);
                    if (pID == -1)
                        continue;
                    server_.OnPlayerDisconnected(pID);
                }
            }

            // Small sleep to prevent busy-waiting (outside the lock, so the tick loop gets its turn)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void RunServerLoop() {
        auto nextTick = std::chrono::high_resolution_clock::now();
        activePlayerCount_ = CountActivePlayers();
        std::optional<std::chrono::steady_clock::time_point> emptySince;

        for (auto [conn, info] : peerInfo_) {
            server_.OnPlayerConnected(info.playerId);
        }

        std::atomic<bool> networkRunning(true);
        std::thread networkThread([this, &networkRunning]() {
            Debug::SetThreadName("ServerNet");
            ServerNetworkThread(networkRunning);
            });

        while (running_ && (activePlayerCount_ >= config_.minPlayers || !config_.stopOnBelowMin) && !server_.GetGameLogic()->gameFinished) {

            const auto tickStart = std::chrono::steady_clock::now();
            StateUpdate update = server_.Tick();
            const long long simulateUs = UsSince(tickStart);
            long long lockWaitUs = 0;
            long long sendUs = 0;
            size_t fullStatesSent = 0;

            {
                // Held while walking peerInfo_: the network thread inserts/erases peers (hello, disconnect) concurrently.
                const auto lockRequested = std::chrono::steady_clock::now();
                std::lock_guard<std::mutex> peersLock(peersMutex_);
                lockWaitUs = UsSince(lockRequested);
                const auto sendStart = std::chrono::steady_clock::now();

                CheckAllPlayersReady();

                for (auto& [conn, info] : peerInfo_) {
                    if (!info.isConnected) {
                        continue;
                    }
                    if (pendingReconnections_.find(info.playerId) != pendingReconnections_.end()) {
                        server_.OnPlayerReconnected(info.playerId);
                        pendingReconnections_.erase(info.playerId);
                    }
                }

                std::vector<EventEntry> generatedEvents;
                server_.GetGameLogic()->GetGeneratedEvents(generatedEvents);

                // Full states go out first, ahead of this tick's events and deltas. The state is frame N, and this tick's
                // events are stamped N (applied when frame N is simulated, so they aren't in the state yet). A client waiting
                // for a state after (re)connecting drops every packet before it, so nothing that follows the state may precede it.
                std::set<HSteamNetConnection> sentFullState;
                for (auto& [conn, info] : peerInfo_) {
                    if (!info.isConnected || !info.pendingReceiveFullState) {
                        continue;
                    }
                    if (pendingReconnections_.find(info.playerId) == pendingReconnections_.end()) {
                        info.pendingReceiveFullState = false;
                        net_.SendStateUpdate(conn, update);
                        sentFullState.insert(conn);
                    }
                }

                // Every packet below is serialized once and the same bytes go to each peer.
                for (const EventEntry& event : generatedEvents) {
                    GNSSession::BuildEventUpdate(eventBuf_, event);
                    for (auto& [conn, info] : peerInfo_) {
                        if (!info.isConnected) {
                            continue;
                        }
                        if (pendingReconnections_.find(info.playerId) == pendingReconnections_.end()) {
                            net_.SendSerialized(conn, eventBuf_, k_nSteamNetworkingSend_Reliable);
                        }
                    }
                }

                std::vector<DeltaStateBlob> generatedDeltas;
                server_.GetGameLogic()->GetGeneratedDeltas(generatedDeltas);
                GNSSession::BuildDeltasUpdate(deltaBuf_, generatedDeltas, server_.GetCurrentFrame());

                for (auto& [conn, info] : peerInfo_) {
                    if (!info.isConnected) {
                        continue;
                    }
                    // Got the whole state above: this tick's deltas are already in it.
                    if (sentFullState.count(conn)) {
                        continue;
                    }
                    if (pendingReconnections_.find(info.playerId) == pendingReconnections_.end()) {
                        net_.SendSerialized(conn, deltaBuf_, k_nSteamNetworkingSend_Reliable);
                    }
                }

                // Every player's last inputs, unreliable: a lost relay is covered by the next ones (they repeat the
                // last RELAY_REDUNDANCY inputs), and the deltas correct the state anyway. Each client skips its own.
                if (relayDirty_) {
                    relayEntries_.clear();
                    for (const auto& [playerId, ring] : relayRing_)
                        relayEntries_.insert(relayEntries_.end(), ring.begin(), ring.end());
                    GNSSession::BuildInputRelay(relayBuf_, relayEntries_);
                    for (auto& [conn, info] : peerInfo_) {
                        if (!info.isConnected) {
                            continue;
                        }
                        if (pendingReconnections_.find(info.playerId) == pendingReconnections_.end()) {
                            net_.SendSerialized(conn, relayBuf_, k_nSteamNetworkingSend_UnreliableNoNagle);
                        }
                    }
                }

                fullStatesSent = sentFullState.size();
                sendUs = UsSince(sendStart);
            }

            // Where a slow tick went, plus what the network thread did meanwhile (its longest lock hold and GNS pump).
            const long long tickUs = UsSince(tickStart);
            if (tickUs > SLOW_TICK_US) {
                Debug::Warning("Server") << "Slow tick at frame " << server_.GetCurrentFrame() << ": " << tickUs / 1000.0
                    << " ms (simulate " << simulateUs / 1000.0 << " ms, wait for peers lock " << lockWaitUs / 1000.0
                    << " ms, send " << sendUs / 1000.0 << " ms, " << fullStatesSent << " full states) | network thread max lock hold "
                    << netLockMaxUs_.exchange(0) / 1000.0 << " ms, max GNS pump " << netPumpMaxUs_.exchange(0) / 1000.0 << " ms\n";
            }
            // Ticks that were on time but late to start (sleep_until woke late, or the process was descheduled) show
            // up as a gap between ticks instead.
            const long long behindUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::high_resolution_clock::now() - nextTick).count();
            if (behindUs > SLOW_TICK_US + std::chrono::duration_cast<std::chrono::microseconds>(TICK_DURATION).count()) {
                Debug::Warning("Server") << "Tick loop " << behindUs / 1000.0 << " ms behind schedule at frame "
                    << server_.GetCurrentFrame() << " (this tick took " << tickUs / 1000.0 << " ms)\n";
            }

            if (server_.GetCurrentFrame() % 30 == 0) {
                auto now = std::chrono::high_resolution_clock::now();
                auto duration = std::chrono::duration_cast<std::chrono::microseconds>(now - nextTick);
                long long durationUs = duration.count();

                tickDurations_.push_back(durationUs);

                if (tickDurations_.size() > MAX_SAMPLES) {
                    tickDurations_.erase(tickDurations_.begin());
                }

                long long sum = 0;
                for (long long d : tickDurations_) {
                    sum += d;
                }
                double mean = static_cast<double>(sum) / tickDurations_.size();

                double currentMs = durationUs / 1000.0 / TICKS_PER_SECOND;
                double meanMs = mean / 1000.0 / TICKS_PER_SECOND;

                GameStateBlob s = server_.GetCurrentState();

                Debug::Info("Server") << "Current: " << std::fixed << std::setprecision(5) << currentMs << " ms | "
                    << "Mean (last " << tickDurations_.size() << "): "
                    << meanMs << " ms" << "\n";
            }

            nextTick += TICK_DURATION;
            std::this_thread::sleep_until(nextTick);

            if (config_.maxFrames > 0 && server_.GetCurrentFrame() > config_.maxFrames) {
                Debug::Info("Server") << "Reached maximum frames. Stopping server.\n";
                running_ = false;
            }

            if (config_.emptyTimeout.count() > 0) {
                if (activePlayerCount_ > 0) {
                    emptySince.reset();
                }
                else if (!emptySince) {
                    emptySince = std::chrono::steady_clock::now();
                }
                else if (std::chrono::steady_clock::now() - *emptySince > config_.emptyTimeout) {
                    Debug::Info("Server") << "No players connected for " << config_.emptyTimeout.count()
                        << "s. Stopping server.\n";
                    running_ = false;
                }
            }
        }

        networkRunning.store(false);
        networkThread.join();
    }

    void PrintServerConfig() {
        Debug::Info("Server") << "Waiting for " << config_.minPlayers << " clients to connect...\n";

        if (config_.requireClientId) {
            Debug::Info("Server") << "Client ID validation is ENABLED\n";
        }

        if (config_.checkPlayerKeys) {
            Debug::Info("Server") << "Player key check is ENABLED (" << config_.playerKeys.size() << " keys)\n";
        }
        else {
            Debug::Warning("Server") << "Player key check is DISABLED: any client can join under any allowed id\n";
        }

        if (!config_.allowedClientIds.empty()) {
            std::string ids;
            for (const auto& id : config_.allowedClientIds) {
                ids += " " + id;
            }
            Debug::Info("Server") << "Allowed client IDs:" << ids << "\n";
        }

        if (config_.allowReconnection) {

            if (config_.reconnectionTimeout.count() > 0) {
                Debug::Info("Server") << "Reconnection is ENABLED (timeout: " << config_.reconnectionTimeout.count() << "s)\n";
            }
            else {
                Debug::Info("Server") << "Reconnection is ENABLED (timeout: infinity)\n";
            }

        }
    }
};