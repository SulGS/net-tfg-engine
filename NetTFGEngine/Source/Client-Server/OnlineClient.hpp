#pragma once

#include <GameNetworkingSockets/steam/steamnetworkingtypes.h>
#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>
#include "netcode/netcode_common.hpp"
#include "netcode/client_netcode.hpp"
#include "netcode/client_window.hpp"
#include "netcode/valve_sockets_session.hpp"
#include "OpenGL/IGameRenderer.hpp"
#include "OpenGL/IECSGameRenderer.hpp"
#include <memory>
#include <string>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cmath>    // for std::ceil
#include <cstring>  // for std::memcpy
#include <algorithm> // for std::min
#include "Utils/Debug/Debug.hpp"
#include "Utils/PlayerKey.hpp"
#include "Utils/GameVersion.hpp"

#include "Client-Server/Client.hpp"
#include "Client-Server/InputDelayCalculator.hpp"
#include "Client-Server/NetworkStats.hpp"

#include "NetTFG_Engine.hpp"



class OnlineClient : public Client {
public:
    OnlineClient(std::unique_ptr<IGameLogic> gameLogic,
        std::unique_ptr<IGameRenderer> gameRenderer, std::string binFileName)
        : gameLogic_(std::move(gameLogic))
        , gameRenderer_(std::move(gameRenderer))
        , assignedPlayerId_(-1)
        , isReconnection_(false)
        , serverConnection_(k_HSteamNetConnection_Invalid)
    {
        binName = binFileName;
    }

    ConnectionCode SetupClient(const std::string& hostStr = "0.0.0.0", uint16_t port = 0, const std::string& customClientId = "") override {
        if (!net_.InitGNS()) {
            return CONN_SOCKETS_FAILED;
        }

        clientId_ = customClientId.empty() ? GenerateClientId() : customClientId;
        // Nicknames (matchmaking) keep their key across restarts so a crashed game can reconnect;
        // generated ids are new every session, so a throwaway key is enough.
        playerKey_ = customClientId.empty() ? PlayerKey::Generate() : PlayerKey::ForName(clientId_);

        versionRejected_ = false;
        serverGameVersion_.clear();

        // Guard against a live previous session; routed through RunOnRenderThread — see OfflineClient::SetupClient.
        if (cWindow_) {
            ClientWindow::RunOnRenderThread([this]() {
                cWindow_->deactivate();
                delete cWindow_;
                cWindow_ = nullptr;
                });
        }

		if (prediction_) {
			gameLogic_ = prediction_->ReleaseGameLogic();
			delete prediction_;
			prediction_ = nullptr;
		}

        // Every failure path below goes through AbortSetup, which hands the logic back; if it is still missing here
        // something else lost it, and SetPlayerNames would crash on it (alpha test 2026-11-11, indar).
        if (!gameLogic_) {
            Debug::Error("OnlineClient") << "SetupClient: game logic missing (lost by an earlier setup), refusing to connect\n";
            return CONN_DENIED;
        }

        // The previous match's names would otherwise label this one's ships until the server sends the new list.
        gameLogic_->SetPlayerNames({});
        matchAborted_ = false;

        cWindow_ = new ClientWindow(
            [this](LoadPlan& plan, const GameStateBlob& state, OpenGLWindow* win) {
                gameRenderer_->BuildLoadPlan(plan, state, win);
            },
            [this](GameStateBlob& state, OpenGLWindow* win) {
                gameRenderer_->Render(state, win);
            },
            [this](const GameStateBlob& previousServerState, const GameStateBlob& currentServerState, const GameStateBlob& previousLocalState, const GameStateBlob& currentLocalState, GameStateBlob& renderState, float serverInterpolation, float localInterpolation) {
                gameRenderer_->Interpolate(previousServerState, currentServerState, previousLocalState, currentLocalState, renderState, serverInterpolation, localInterpolation);
            }
        );
        cWindow_->waitsForServer = true;   // set before activate(): the render thread reads it once the scene loads

        ConnectionCode connCode = net_.ConnectTo(hostStr, port);

        if (connCode != CONN_SUCCESS) {
            return AbortSetup(connCode);
        }

        Debug::Info("OnlineClient") << "Using client ID: " << clientId_ << "\n";
        Debug::Info("OnlineClient") << "Waiting for connection to server...\n";

        if (!WaitForConnectionAndAuth()) {
            return AbortSetup(versionRejected_ ? CONN_VERSION_MISMATCH : CONN_DENIED);
        }

        if (isReconnection_) {
            Debug::Info("OnlineClient") << "Successfully reconnected!\n";
        }
        else {
            Debug::Info("OnlineClient") << "Successfully authenticated!\n";

            if (!WaitForGameStart()) {
                return AbortSetup(matchAborted_ ? CONN_MATCH_ABORTED : CONN_TIMEOUT);
            }
        }

        Debug::Info("OnlineClient") << "Before creating prediction netcode\n";

        gameRenderer_->playerId = assignedPlayerId_;

        prediction_ = new ClientPredictionNetcode(assignedPlayerId_, std::move(gameLogic_));

        if (isReconnection_)
        {
            Debug::Info("OnlineClient") << "Waiting for state update after reconnection...\n";
            if (!WaitForStateUpdateAfterReconnection(*prediction_)) {
                return AbortSetup(CONN_TIMEOUT);
            }
        }

        cWindow_->activate();

        networkRunning_.store(true);
        networkThread_ = std::thread([this]() {
            Debug::SetThreadName("ClientNet");
            NetworkThread(*prediction_, *cWindow_, networkRunning_);
            });

        prediction_->UpdateCurrentFrame(1);
        sentInputs_.clear();
        delaySyncTick_ = 0;
        readySent_ = false;

        Debug::Info("OnlineClient") << "Online Client setup OK\n";

        return CONN_SUCCESS;
    }


    void TickClient() override {


        InputBlob localInput = prediction_->GetGameLogic()->GenerateLocalInput();
        int frameToSubmit = prediction_->SubmitLocalInput(localInput);
        // Unreliable, with the previous INPUT_REDUNDANCY - 1 inputs repeated: a lost packet is covered by the next one
        // instead of stalling everything behind it until a retransmission (see PACKET_INPUT_BUNDLE).
        // Stamped with the server time on screen right now, so the server can rewind lag-compensated colliders to what
        // this player was looking at (see ecs/Collisions/LagCompensation.hpp).
        sentInputs_.push_back(InputEntry{ frameToSubmit, localInput, assignedPlayerId_, cWindow_->GetDisplayedServerTime() });
        while (sentInputs_.size() > static_cast<size_t>(INPUT_REDUNDANCY)) sentInputs_.erase(sentInputs_.begin());
        net_.SendInputBundle(serverConnection_, sentInputs_);

        // Predict to current frame (mutex-protected)
        prediction_->Tick();
        cWindow_->setLocalState(prediction_->GetCurrentState());

        // Once: the level is loaded and renders smoothly, so the server can start the countdown (see Server's start gate).
        if (!readySent_ && cWindow_->IsLevelLoaded()) {
            const uint8_t ready = PACKET_CLIENT_READY;
            if (ISteamNetworkingSockets* sockets = net_.GetSockets()) {
                sockets->SendMessageToConnection(serverConnection_, &ready, sizeof(ready), k_nSteamNetworkingSend_Reliable, nullptr);
            }
            readySent_ = true;
            Debug::Info("OnlineClient") << "Level loaded, sent ready to the server\n";
        }

        HashPacket hashPacket;
        GameStateBlob currentServerState = prediction_->GetLatestServerState();
        hashPacket.frame = currentServerState.frame;
        prediction_->GetGameLogic()->HashState(currentServerState, hashPacket.hash);

        net_.SendHashPacket(serverConnection_, hashPacket, hashPacket.frame);

        // Counted in local ticks, not frameToSubmit: the first reconciliation jumps the frame to an arbitrary value, so a
        // frame % 30 check could hold the first ping (and framesAheadOfServer at its placeholder 1) for up to a second.
        if (delaySyncTick_++ % DELAY_SYNC_INTERVAL_TICKS == 0) {
            GameStateBlob s = prediction_->GetCurrentState();
            Debug::Info("OnlineClient") << "[CLIENT] Frame: " << frameToSubmit
                << " | Latency: " << inputDelayCalc.GetLastLatencyMs()
                << "ms | InputDelayFrames: " << inputDelayCalc.GetInputDelayFrames() << "\n";

            InputDelayPacket packet;
            packet.playerId = assignedPlayerId_;
            packet.timestamp = inputDelayCalc.GetTimestampMs();
            net_.SendInputDelaySync(serverConnection_, packet);
        }


    }

    void CloseClient() override {
        networkRunning_.store(false);
        if (networkThread_.joinable())
            networkThread_.join();

        NetworkStats::SetConnected(false);

        // Recover gameLogic_ (moved into prediction_ by SetupClient) before deleting prediction_, or the next SetupClient crashes on a null gameLogic_.
        if (prediction_) {
            gameLogic_ = prediction_->ReleaseGameLogic();
            delete prediction_;
            prediction_ = nullptr;
        }

        // Runs as ONE task on the render thread so deactivate/delete can't race renderLoop() — see OfflineClient::CloseClient.
        ClientWindow::RunOnRenderThread([this]() {
            if (cWindow_) {
                cWindow_->deactivate();
                delete cWindow_;
                cWindow_ = nullptr;
            }

            // Release ECS-held AssetManager refs (gameLogic_ is back from prediction_ now) before the caller unloads this client's asset bin.
            if (gameRenderer_) gameRenderer_->ReleaseECSAssets();
            if (gameLogic_)    gameLogic_->ReleaseECSAssets();
            });

        if (serverConnection_ != k_HSteamNetConnection_Invalid) {
            net_.GetSockets()->CloseConnection(serverConnection_,
                k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            serverConnection_ = k_HSteamNetConnection_Invalid;
        }

        // Reset per-session state so the next SetupClient starts clean
        assignedPlayerId_ = -1;
        isReconnection_ = false;

        Debug::Info("OnlineClient") << "[ONLINE] Online client finished\n";
    }

    EntityManager* GetEntityManager() override {
        IECSGameLogic* ecsLogic = dynamic_cast<IECSGameLogic*>(gameLogic_.get());
        if (ecsLogic) {
            return &ecsLogic->world.GetEntityManager();
        }
		return nullptr;
    }

    EntityManager* GetRendererEntityManager() override {
        IECSGameRenderer* ecsRenderer = dynamic_cast<IECSGameRenderer*>(gameRenderer_.get());
        if (ecsRenderer) {
            return &ecsRenderer->GetEntityManager();
        }
        return nullptr;
    }

    const std::string& GetClientId() const { return clientId_; }

    // Game version of the server that refused the last SetupClient with CONN_VERSION_MISMATCH ("" if it didn't say).
    // Written by SetupClient, so read it from the ActivateClientAsync callback (same thread) or after it returned.
    const std::string& GetServerGameVersion() const { return serverGameVersion_; }

private:
    GNSSession net_;
    InputDelayCalculator inputDelayCalc;
    std::unique_ptr<IGameLogic> gameLogic_;
    std::unique_ptr<IGameRenderer> gameRenderer_;
    std::string clientId_;
    std::string playerKey_;
    int assignedPlayerId_;
    std::vector<InputEntry> sentInputs_;   // the last INPUT_REDUNDANCY local inputs, repeated in every bundle
    bool isReconnection_;
    HSteamNetConnection serverConnection_;

    // Set when the server refused the hello for a game version mismatch (reject packet or close end reason).
    bool versionRejected_ = false;
    std::string serverGameVersion_;

    ClientPredictionNetcode* prediction_ = nullptr;
    ClientWindow* cWindow_ = nullptr;

    // Ticks since setup; 0 makes the first TickClient send the input delay ping immediately.
    static constexpr int DELAY_SYNC_INTERVAL_TICKS = 30;
    int delaySyncTick_ = 0;

    std::atomic<bool> networkRunning_;
    std::thread networkThread_;

    // Set when the server reports that the match was called off before starting (PACKET_MATCH_ABORTED).
    bool matchAborted_ = false;

    // PACKET_CLIENT_READY already sent for this session (tick thread only).
    bool readySent_ = false;

    // Undoes a SetupClient that failed half way, so the next one starts from a clean client: gives the logic back
    // from prediction_ (a missing gameLogic_ crashed the next setup), deletes the never-activated window on the render
    // thread like everywhere else, and closes the connection (left open, the server kept this id connected and took
    // the next attempt for a reconnection).
    ConnectionCode AbortSetup(ConnectionCode code) {
        if (prediction_) {
            gameLogic_ = prediction_->ReleaseGameLogic();
            delete prediction_;
            prediction_ = nullptr;
        }

        if (cWindow_) {
            ClientWindow* window = cWindow_;
            cWindow_ = nullptr;
            if (ClientWindow::isWindowThreadRunning()) {
                ClientWindow::RunOnRenderThread([window]() { delete window; });
            }
            else {
                delete window;
            }
        }

        if (serverConnection_ != k_HSteamNetConnection_Invalid) {
            if (ISteamNetworkingSockets* sockets = net_.GetSockets()) {
                sockets->CloseConnection(serverConnection_, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
            }
            serverConnection_ = k_HSteamNetConnection_Invalid;
        }

        assignedPlayerId_ = -1;
        isReconnection_ = false;

        Debug::Info("OnlineClient") << "Setup aborted: " << code << "\n";
        return code;
    }

    std::string GenerateClientId() {
        auto now = std::chrono::system_clock::now();
        auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count();

        return "client_" + std::to_string(timestamp);
    }

    bool SendClientHello() {
        ClientHelloPacket hello;
        hello.type = PACKET_CLIENT_HELLO;

        // Copia truncada portable: strncpy_s/_TRUNCATE es solo MSVC y strncpy
        // esta deprecado en MSVC, esto evita ambos sin depender de plataforma.
        const size_t copyLen = std::min(clientId_.size(), sizeof(hello.clientId) - 1);
        std::memcpy(hello.clientId, clientId_.data(), copyLen);
        hello.clientId[copyLen] = '\0';

        const std::string& key = playerKey_;
        static_assert(sizeof(hello.playerKey) == PlayerKey::LENGTH + 1, "hello must fit a full player key");
        std::memcpy(hello.playerKey, key.data(), key.size());
        hello.playerKey[key.size()] = '\0';

        const std::string version = GameVersion::Get();
        static_assert(sizeof(hello.gameVersion) == GameVersion::MAX_LENGTH + 1, "hello must fit a full game version");
        std::memcpy(hello.gameVersion, version.data(), version.size());
        hello.gameVersion[version.size()] = '\0';

        ISteamNetworkingSockets* sockets = net_.GetSockets();
        if (!sockets || serverConnection_ == k_HSteamNetConnection_Invalid) {
            Debug::Info("OnlineClient") << "Failed to send client hello: invalid connection\n";
            return false;
        }

        sockets->SendMessageToConnection(serverConnection_, &hello,
            sizeof(hello), k_nSteamNetworkingSend_Reliable, nullptr);

        Debug::Info("OnlineClient") << "Sent CLIENT_HELLO with ID: " << clientId_
            << " (game version " << (version.empty() ? "unset" : version) << ")\n";
        return true;
    }

    bool WaitForStateUpdateAfterReconnection(ClientPredictionNetcode& prediction) {
        bool stateReceived = false;
        bool running = true;
        auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!stateReceived && running) {
            if (std::chrono::steady_clock::now() > timeout) {
                Debug::Info("OnlineClient") << "Timeout waiting for state update after reconnection\n";
                return false;
            }
            net_.PumpCallbacks();
            net_.Poll([&](const uint8_t* data, int len, HSteamNetConnection conn) {
                if (len < 1) {
                    return;
                }
                uint8_t type = data[0];
                if (type == PACKET_STATE_UPDATE) {
                    StateUpdate update = net_.ParseStateUpdate(data, len);
                    prediction.OnServerStateUpdate(update);
                    stateReceived = true;
                    Debug::Info("OnlineClient") << "Received state update after reconnection\n";
                }
                else if (type == PACKET_PLAYER_NAMES) {
                    HandlePlayerNames(data, len);
                }
                }, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return running && stateReceived;
    }

    bool HandleServerAccept(const uint8_t* data, int len) {
        if (len < sizeof(ServerAcceptPacket)) {
            Debug::Info("OnlineClient") << "Malformed SERVER_ACCEPT packet\n";
            return false;
        }

        const ServerAcceptPacket* accept = (const ServerAcceptPacket*)data;
        assignedPlayerId_ = accept->playerId;
        isReconnection_ = accept->isReconnection;

        if (isReconnection_) {
            Debug::Info("OnlineClient") << "Reconnected as Player ID: " << assignedPlayerId_ << "\n";
        }
        else {
            Debug::Info("OnlineClient") << "Assigned Player ID: " << assignedPlayerId_ << "\n";
        }

        return true;
    }

    // Any phase: before the game starts (gameLogic_) or during it (moved into prediction_). Same object either way.
    void HandlePlayerNames(const uint8_t* data, int len) {
        std::map<int, std::string> names;
        if (!net_.ParsePlayerNames(data, static_cast<size_t>(len), names)) {
            return;
        }
        IGameLogic* logic = prediction_ ? prediction_->GetGameLogic() : gameLogic_.get();
        if (logic) {
            logic->SetPlayerNames(names);
        }
        Debug::Info("OnlineClient") << "Received " << names.size() << " player names\n";
    }

    bool HandleServerReject(const uint8_t* data, int len) {
        if (len >= static_cast<int>(sizeof(ServerRejectPacket))) {
            ServerRejectPacket reject;
            std::memcpy(&reject, data, sizeof(reject));
            if (reject.reason == REJECT_GAME_VERSION) {
                versionRejected_ = true;
                serverGameVersion_.assign(reject.serverGameVersion,
                    strnlen(reject.serverGameVersion, sizeof(reject.serverGameVersion)));
                Debug::Error("OnlineClient") << "Server rejected connection: game version "
                    << (GameVersion::IsSet() ? GameVersion::Get() : "unset") << ", server runs "
                    << (serverGameVersion_.empty() ? "unknown" : serverGameVersion_) << "\n";
                return false;
            }
        }
        Debug::Info("OnlineClient") << "Server rejected connection\n";
        return false;
    }

    bool HandleGameStart(const uint8_t* data, int len, bool& gameStarted) {
        if (len < 1 + 4) {
            Debug::Info("OnlineClient") << "Malformed GAME_START packet\n";
            return false;
        }

        if (data[0] != PACKET_GAME_START) {
            return false;
        }

        uint32_t playerIdNet = 0;
        std::memcpy(&playerIdNet, data + 1, 4);
        int playerIdFromStart = bigEndianToHost32(playerIdNet);

        if (assignedPlayerId_ != -1 && assignedPlayerId_ != playerIdFromStart) {
            Debug::Info("OnlineClient") << "WARNING: GAME_START player ID mismatch ("
                << playerIdFromStart << " vs " << assignedPlayerId_ << ")\n";
        }

        assignedPlayerId_ = playerIdFromStart;
        gameStarted = true;

        Debug::Info("OnlineClient") << "Game starting with Player ID: " << assignedPlayerId_ << "\n";
        return true;
    }

    bool HandleReceiveEvent(const uint8_t* data, int len, bool& gameStarted, bool& serverAccepted) {
        if (len < 1) {
            return true;
        }

        uint8_t type = data[0];

        if (type == PACKET_SERVER_ACCEPT) {
            if (!HandleServerAccept(data, len)) {
                return false;
            }
            serverAccepted = true;
            return true;
        }

        if (type == PACKET_SERVER_REJECT) {
            return HandleServerReject(data, len);
        }

        if (type == PACKET_GAME_START) {
            if (!HandleGameStart(data, len, gameStarted)) {
                return false;
            }
            return true;
        }

        if (type == PACKET_PLAYER_NAMES) {
            HandlePlayerNames(data, len);
            return true;
        }

        if (type == PACKET_MATCH_ABORTED) {
            Debug::Info("OnlineClient") << "Server called the match off: not enough players joined in time\n";
            matchAborted_ = true;
            return false;
        }

        Debug::Info("OnlineClient") << "Received unknown packet type: " << (int)type << "\n";
        return true;
    }

    bool WaitForConnectionAndAuth() {
        bool connected = false;
        bool serverAccepted = false;
        bool running = true;

        while (!connected && running && ClientWindow::isWindowThreadRunning()) {
            ISteamNetworkingSockets* sockets = net_.GetSockets();
            if (!sockets) {
                running = false;
                break;
            }

            serverConnection_ = net_.GetConnectedConnection();
            if (serverConnection_ != k_HSteamNetConnection_Invalid) {
                SteamNetConnectionInfo_t connInfo;
                if (sockets->GetConnectionInfo(serverConnection_, &connInfo)) {
                    if (connInfo.m_eState == k_ESteamNetworkingConnectionState_Connected) {
                        connected = true;
                        Debug::Info("OnlineClient") << "Connected to server\n";

                        if (!SendClientHello()) {
                            running = false;
                        }
                        break;
                    }
                    else if (connInfo.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                        connInfo.m_eState == k_ESteamNetworkingConnectionState_Dead) {
                        Debug::Info("OnlineClient") << "Connection to server failed\n";
                        running = false;
                        break;
                    }
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        if (!running || !connected || !ClientWindow::isWindowThreadRunning()) {
            return false;
        }

        Debug::Info("OnlineClient") << "Waiting for server acceptance...\n";
        auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(10);

        while (!serverAccepted && running) {
            if (std::chrono::steady_clock::now() > timeout) {
                Debug::Info("OnlineClient") << "Timeout waiting for server acceptance\n";
                return false;
            }
            net_.PumpCallbacks();
            net_.Poll([&](const uint8_t* data, int len, HSteamNetConnection conn) {
                if (!serverAccepted) {
                    bool gameStarted = false;
                    if (!HandleReceiveEvent(data, len, gameStarted, serverAccepted)) {
                        running = false;
                    }
                }
                }, true);

            // Checked after Poll so a reject packet sent before the close is read first. Without this a refused
            // client only noticed after the 10 s timeout.
            if (running && !serverAccepted) {
                ISteamNetworkingSockets* sockets = net_.GetSockets();
                SteamNetConnectionInfo_t info;
                if (sockets && sockets->GetConnectionInfo(serverConnection_, &info) &&
                    (info.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                     info.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)) {
                    if (info.m_eEndReason == k_ESteamNetConnectionEnd_App_Min + REJECT_GAME_VERSION) {
                        versionRejected_ = true;
                    }
                    Debug::Info("OnlineClient") << "Server closed the connection before accepting: " << info.m_szEndDebug << "\n";
                    running = false;
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        return running && serverAccepted && assignedPlayerId_ != -1;
    }

    bool WaitForGameStart() {
        bool gameStarted = false;
        bool running = true;

        Debug::Info("OnlineClient") << "Waiting for game to start...\n";
        // Only a fallback: the server either starts or sends PACKET_MATCH_ABORTED when its join timeout runs out.
        auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(60);

        while (!gameStarted && running && ClientWindow::isWindowThreadRunning()) {
            if (std::chrono::steady_clock::now() > timeout) {
                Debug::Info("OnlineClient") << "Timeout waiting for game start\n";
                return false;
            }

            net_.PumpCallbacks();
            net_.Poll([&](const uint8_t* data, int len, HSteamNetConnection conn) {
                if (!gameStarted && running) {
                    bool serverAccepted = false;
                    if (!HandleReceiveEvent(data, len, gameStarted, serverAccepted)) {
                        running = false;
                    }
                }
                }, true);

            // A server that stopped (or dropped us) would otherwise leave the player waiting the whole fallback.
            if (running && !gameStarted) {
                ISteamNetworkingSockets* sockets = net_.GetSockets();
                SteamNetConnectionInfo_t info;
                if (sockets && (!sockets->GetConnectionInfo(serverConnection_, &info) ||
                    info.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                    info.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)) {
                    Debug::Info("OnlineClient") << "Server closed the connection before the game started\n";
                    if (sockets->GetConnectionInfo(serverConnection_, &info) &&
                        info.m_eEndReason == k_ESteamNetConnectionEnd_App_Min + REJECT_MATCH_ABORTED) {
                        matchAborted_ = true;
                    }
                    running = false;
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        return running && gameStarted;
    }

    void ProcessIncomingPacket(ClientPredictionNetcode& prediction,
        ClientWindow& cWin,
        const uint8_t* data,
        int len,
        HSteamNetConnection conn)
    {
        if (len < 1) {
            return;
        }

        uint8_t type = data[0];

        if (type == PACKET_STATE_UPDATE) {
            bool correctPacket = false;
            uint32_t lenVector = 0;
            uint32_t lenState = 0;

            std::memcpy(&lenState, data + 1 + 4, sizeof(uint32_t));
            lenState = bigEndianToHost32(lenState);

            if (static_cast<uint32_t>(len) >= 1 + 4 + 4 + lenState) {
                correctPacket = true;
            }

            if (correctPacket) {
                StateUpdate update = net_.ParseStateUpdate(data, len);

                prediction.OnServerStateUpdate(update);
                cWin.setServerState(prediction.GetLatestServerState());
            }
            else {
                Debug::Info("OnlineClient") << "[CLIENT] Received malformed PACKET_STATE_UPDATE, len=" << len << "\n";
            }
        }
        else if (type == PACKET_DELTA_STATE_UPDATE) {
            std::vector<DeltaStateBlob> deltas;
            int frame;

            net_.ParseDeltasUpdate(data, len, deltas, frame);

            prediction.OnServerDeltasUpdate(deltas, frame);
            cWin.setServerState(prediction.GetLatestServerState());
        }
        else if (type == PACKET_INPUT_RELAY) {
            // Every player's last inputs (repeats included: storing one again changes nothing). Not our own: the local
            // prediction already has those, at the frames it used them.
            static thread_local std::vector<InputEntry> relayed;
            if (!net_.ParseInputRelay(data, static_cast<size_t>(len), relayed)) {
                Debug::Info("OnlineClient") << "[CLIENT] Malformed input relay, len=" << len << "\n";
            }
            else {
                for (const InputEntry& ie : relayed)
                    if (ie.playerId != assignedPlayerId_)
                        prediction.OnServerInputUpdate(ie);
            }
        }
        else if (type == PACKET_EVENT_UPDATE) {
            const size_t EXPECTED_MIN_LEN = 1 + 4 + 4 + 4;
            if (len < EXPECTED_MIN_LEN) {
                Debug::Info("OnlineClient") << "[CLIENT] Malformed event packet, len=" << len << "\n";
            }
            else {
                EventEntry event = net_.ParseEventEntryPacket(data, len);
                prediction.OnServerEventUpdate(event);
            }
        }
        else if (type == PACKET_PLAYER_NAMES) {
            HandlePlayerNames(data, len);
        }
        else if (type == PACKET_INPUT_DELAY) {
            InputDelayPacket packet = net_.ParseInputDelaySync(data, len);
            inputDelayCalc.UpdateRtt(packet.timestamp, TICKS_PER_SECOND);
            NetworkStats::SetLatencyMs(inputDelayCalc.GetLastLatencyMs());
            NetworkStats::SetConnected(true);

            prediction.UpdateCurrentFrame(inputDelayCalc.GetInputDelayFrames());
        }
    }

    void NetworkThread(ClientPredictionNetcode& prediction,
        ClientWindow& cWindow,
        std::atomic<bool>& running) {
        while (running.load()) {
            net_.PumpCallbacks();

            // ClientPredictionNetcode's mutex protects shared state
            net_.Poll([&](const uint8_t* data, int len, HSteamNetConnection conn) {
                ProcessIncomingPacket(prediction, cWindow, data, len, conn);
                }, false);

            // 1ms sleep to avoid busy-waiting
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};