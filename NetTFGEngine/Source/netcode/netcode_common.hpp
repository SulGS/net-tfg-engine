#ifndef NETCODE_COMMON_H
#define NETCODE_COMMON_H

#include <GameNetworkingSockets/steam/steamnetworkingtypes.h>
#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>
#include <GameNetworkingSockets/steam/isteamnetworkingutils.h>
#include <functional>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <deque>
#include <optional>
#include <atomic>
#include <cstdint>
#include <algorithm>
#include <string>
#include <openssl/sha.h>

#if defined(_WIN32) || defined(_WIN64)
#pragma comment(lib, "ws2_32.lib")
// Without it windows.h defines min/max macros that break std::min/std::max in every header after this one. glm's
// _fixes.hpp #undefs them only if glm is first included after here, so any other include order failed to compile.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <conio.h>
#else
#include <arpa/inet.h>
#endif

using namespace std::chrono_literals;

const int TICKS_PER_SECOND = 30;
const int MS_PER_TICK = 1000 / TICKS_PER_SECOND;
// Exact tick period for the server and client tick loops: MS_PER_TICK truncates (33 ms at 30 Hz), which ran the server at
// ~30.3 Hz against the client's 30 Hz and made the client drift behind, corrected only by reconciliation jumps.
const std::chrono::microseconds TICK_DURATION(1000000 / TICKS_PER_SECOND);
const int MAX_ROLLBACK_FRAMES = 90;

// Tama�os ajustables seg�n tus necesidades
constexpr size_t GAME_EVENT_BLOB_SIZE = 128;
constexpr size_t STATE_DELTA_BLOB_SIZE = 1024;

struct GameEventBlob {
	int type = 0;
    uint8_t data[GAME_EVENT_BLOB_SIZE];
    int len = 0; // longitud real de datos v�lidos
};

struct EventEntry {
    int frame;
    GameEventBlob event;
};

inline GameEventBlob MakeEmptyGameEventBlob() {
	GameEventBlob blob;
	std::memset(blob.data, 0, sizeof(blob.data));
	blob.len = 0;
	return blob;
}

inline bool operator==(const GameEventBlob& a, const GameEventBlob& b) {
	if (a.len != b.len || a.type != b.type) return false;
	return std::memcmp(a.data, b.data, a.len) == 0;
}

inline bool operator!=(const GameEventBlob& a, const GameEventBlob& b) {
	return !(a == b);
}

inline bool operator==(const EventEntry& a, const EventEntry& b) {
	return a.frame == b.frame && a.event == b.event;
}

inline bool operator!=(const EventEntry& a, const EventEntry& b) {
	return !(a == b);
}

enum PacketType : uint8_t {
	PACKET_HASH = 0x00,
    PACKET_INPUT = 0x01,
    PACKET_STATE_UPDATE = 0x02,
    PACKET_INPUT_UPDATE = 0x03,
    PACKET_GAME_START = 0x04,
    PACKET_INPUT_ACK = 0x05,
    PACKET_INPUT_DELAY = 0x06,
	PACKET_DELTA_STATE_UPDATE = 0x07,
	PACKET_EVENT_UPDATE = 0x08,
	// playerId -> display name of every player that joined, see IGameLogic::SetPlayerNames and GNSSession::SendPlayerNames.
	PACKET_PLAYER_NAMES = 0x09
};

struct HashPacket {
	int frame;
	uint8_t hash[SHA256_DIGEST_LENGTH];
};

struct DeltaStateBlob {
    int frame = 0;
    int delta_type = 0;
    uint8_t data[1024];
    int len = 0;
};

struct InputBlob {
    uint8_t data[4];
};

// Lag compensation (see ecs/Collisions/LagCompensation.hpp): a point in server time with sub-tick precision, in
// 1/VIEW_TIME_SCALE of a tick. Frame numbers are those of GameStateBlob::frame, i.e. the state the server sends after
// simulating frame - 1, so viewTime = 120 * VIEW_TIME_SCALE means "exactly state 120 was on screen".
constexpr int VIEW_TIME_SCALE = 256;
constexpr int VIEW_TIME_UNKNOWN = -1;

struct InputEntry {
    int frame;
    InputBlob input;
    int playerId;
    // Server time the client was DRAWING when it generated this input (VIEW_TIME_SCALE units): the interpolated server
    // state, not its own prediction. Only the server reads it, for lag-compensated collision queries; it is not part of
    // the simulation's input (operator== ignores it, the input relay doesn't forward it, prediction never uses it).
    int viewTime = VIEW_TIME_UNKNOWN;
};

struct InputDelayPacket {
    int playerId;
    uint32_t timestamp;
};

inline InputBlob MakeZeroInputBlob() {
    InputBlob blob;
    std::memset(blob.data, 0, sizeof(blob.data));
    return blob;
}

inline bool operator==(const InputBlob& a, const InputBlob& b) {
    return std::memcmp(a.data, b.data, sizeof(a.data)) == 0;
}

inline bool operator!=(const InputBlob& a, const InputBlob& b) {
    return !(a == b);
}

inline bool operator==(const InputEntry& a, const InputEntry& b) {
    return a.frame == b.frame && a.playerId == b.playerId && a.input == b.input;
}

inline bool operator!=(const InputEntry& a, const InputEntry& b) {
    return !(a == b);
}

static_assert(std::is_trivially_copyable<InputBlob>::value,
    "InputBlob must be trivially copyable");

struct GameStateBlob {
    int frame = 0;
    // Zeroed: a blob that was never written (e.g. a fresh ClientWindow's Previous*State) used to hold heap garbage, and
    // interpolating from a garbage rotation (~3e35) hung the render thread in an angle-wrapping loop.
    uint8_t data[4096]{};
    int len = 0;
};

static_assert(std::is_trivially_copyable<GameStateBlob>::value,
    "Blob must be trivially copyable");

class IGameLogic {
public:
	bool isServer = false;
    int frame = 0;
    int playerId = -1;
	bool gameFinished = false;
	std::vector<EventEntry> generatedEvents;
    std::vector<DeltaStateBlob> generatedDeltas;

    virtual ~IGameLogic() = default;
    virtual std::unique_ptr<IGameLogic> Clone() const = 0;
    virtual InputBlob GenerateLocalInput() = 0;
    virtual void SimulateFrame(GameStateBlob& state, std::vector<EventEntry> events, std::map<int, InputEntry> inputs) = 0;
	virtual void Synchronize(GameStateBlob& state) = 0;
    virtual void GetGeneratedEvents(std::vector<EventEntry>& events) { events = generatedEvents; }
    virtual void GetGeneratedDeltas(std::vector<DeltaStateBlob>& deltas) { deltas = generatedDeltas; }
    virtual bool CompareStates(const GameStateBlob& a, const GameStateBlob& b) const = 0;
    virtual bool CompareStateWithDeltas(const GameStateBlob& state, const std::vector<DeltaStateBlob>& deltas)  const = 0;
    // Client prediction, when CompareStateWithDeltas found a difference: whether it is worth re-simulating the predicted
    // frames (see IDeltaHandler::NeedsResimulation). Default: any difference is.
    virtual bool PredictionNeedsResimulation(const GameStateBlob& state, const std::vector<DeltaStateBlob>& deltas,
        int localPlayerId) const {
        (void)localPlayerId;
        return !CompareStateWithDeltas(state, deltas);
    }
    // For the reconciliation log: which part of state differs from the deltas ("" if not known). Diagnostic only.
    virtual std::string DescribeDeltaMismatch(const GameStateBlob& state, const std::vector<DeltaStateBlob>& deltas) const { return ""; }
    virtual void GenerateDeltas(const GameStateBlob& previousState, const GameStateBlob& newState) = 0;
    virtual void ApplyDeltasToGameState(GameStateBlob& state, const std::vector<DeltaStateBlob>& deltas) = 0;
    virtual void Init(GameStateBlob& state) = 0;
	virtual void HashState(const GameStateBlob& state, uint8_t (& outHash)[SHA256_DIGEST_LENGTH]) const = 0;
    virtual void PrintState(const GameStateBlob& state) const = 0;

    // Releases AssetManager-backed resources held by this logic's components; must run before the owning Client's asset bin is unloaded.
    virtual void ReleaseECSAssets() {}

    // Server only, called once from the tick thread between ticks: every connected player has loaded the level
    // (PACKET_CLIENT_READY) or the wait for them timed out. A game holding its start for slow loaders releases it here,
    // through its own state so clients predict it like anything else.
    virtual void OnAllPlayersReady() {}

    // Display name of each player by player id: the client id it joined with (the nickname under matchmaking). Not
    // simulation state (never in a GameStateBlob, so no deltas, hashes or rollbacks involved): the server sends it apart,
    // in PACKET_PLAYER_NAMES, whenever a player joins or reconnects. IECSGameLogic copies it into Playable::name.
    // Written from the network thread, read from the tick and render threads.
    void SetPlayerNames(const std::map<int, std::string>& names) {
        {
            std::lock_guard<std::mutex> lock(playerNamesMutex_);
            playerNames_ = names;
            playerNamesVersion_++;
        }
        OnPlayerNamesChanged();
    }

    std::map<int, std::string> GetPlayerNames() const {
        std::lock_guard<std::mutex> lock(playerNamesMutex_);
        return playerNames_;
    }

    // Bumped by every SetPlayerNames, so a reader (the renderer, every frame) can tell its copy is stale without copying the map.
    int GetPlayerNamesVersion() const { return playerNamesVersion_.load(); }

protected:
    // Called after SetPlayerNames stores the new names, outside playerNamesMutex_.
    virtual void OnPlayerNamesChanged() {}

private:
    mutable std::mutex playerNamesMutex_;
    std::map<int, std::string> playerNames_;
    std::atomic<int> playerNamesVersion_{ 0 };
};

struct StateUpdate {
    int frame;
    GameStateBlob state;
};

struct Snapshot {
    int frame = -1;
    GameStateBlob state;
    std::map<int, InputEntry> inputs;
	std::vector<EventEntry> events;
    bool stateConfirmed = false;
};

using InputHistory = std::map<int, std::map<int, InputEntry>>;
using EventsHistory = std::map<int, std::vector<EventEntry>>;

// GameNetworkingSockets connection wrapper
// Replaces ENetPeer with HSteamNetConnection
struct PeerInfo {
    HSteamNetConnection connection = k_HSteamNetConnection_Invalid;  // GameNetworkingSockets handle
    int playerId = -1;
    int lastAckedFrame = -1;
    std::string clientId;
    bool isConnected = false;
	bool pendingReceiveFullState = true;
    bool levelReady = false;   // sent PACKET_CLIENT_READY (level loaded); see Server's start gate
    std::chrono::steady_clock::time_point disconnectTime;
};

// Connection state enum for consistency with Enet workflow
enum class ConnectionState {
    DISCONNECTED = 0,
    CONNECTING = 1,
    CONNECTED = 2,
    DISCONNECTING = 3
};

constexpr uint8_t PACKET_CLIENT_HELLO = 10;
constexpr uint8_t PACKET_SERVER_ACCEPT = 11;
constexpr uint8_t PACKET_SERVER_REJECT = 12;
// Server -> waiting clients, type byte only: the join timeout ran out with too few players, so the match won't start.
// Followed by a close with end reason k_ESteamNetConnectionEnd_App_Min + REJECT_MATCH_ABORTED.
constexpr uint8_t PACKET_MATCH_ABORTED = 13;
// Client -> server, type byte only: the level is loaded and rendering smoothly. The start countdown waits for every
// connected player's ready (or for a cap, see Server::READY_WAIT_CAP), so slow loaders don't join a match already running.
constexpr uint8_t PACKET_CLIENT_READY = 14;

// Inputs travel UNRELIABLE with redundancy (protocol of game version 0.3.0). Reliable, a lost packet held back
// everything behind it until its retransmission (an extra round trip of head-of-line blocking), and the server relayed
// every input as its own message to every peer (12 players x 11 x 30 Hz ~ 4,000 messages/s).
//   PACKET_INPUT_BUNDLE (client -> server, every tick): the last INPUT_REDUNDANCY local inputs, each with its frame
//     and the server time the client was drawing (InputEntry::viewTime, for lag compensation; protocol of 0.3.1).
//     A lost packet's inputs arrive in the next ones; the server drops frames it already has.
//   PACKET_INPUT_RELAY (server -> every client, once per tick): the last RELAY_REDUNDANCY inputs of every player,
//     serialized once for all peers; each client skips its own player's.
constexpr uint8_t PACKET_INPUT_BUNDLE = 15;
constexpr uint8_t PACKET_INPUT_RELAY = 16;
constexpr int INPUT_REDUNDANCY = 8;
constexpr int RELAY_REDUNDANCY = 4;

struct ClientHelloPacket {
    uint8_t type;
    char clientId[64];
    char playerKey[33];  // PlayerKey (32 hex chars) + '\0'; checked by the server unless disabled
    char gameVersion[32];  // GameVersion::Get() + '\0' (empty = unset); the server rejects a different version
};

// Why the server refused a CLIENT_HELLO. Sent in ServerRejectPacket and also, as k_ESteamNetConnectionEnd_App_Min +
// reason, as the GNS end reason of the close that follows (fallback if the packet doesn't make it).
enum ServerRejectReason : uint8_t {
    REJECT_GENERIC = 0,
    REJECT_GAME_VERSION = 1,
    REJECT_MATCH_ABORTED = 2   // only as an end reason, after PACKET_MATCH_ABORTED
};

struct ServerRejectPacket {
    uint8_t type;
    uint8_t reason;              // ServerRejectReason
    char serverGameVersion[32];  // the server's GameVersion::Get() + '\0', so the client can show both versions
};

struct ServerAcceptPacket {
    uint8_t type;
    int playerId;
    bool isReconnection;
};

// Helper to convert between host and network byte order (unchanged, still needed)
inline uint32_t hostToBigEndian32(uint32_t x) {
    return htonl(x);
}

inline uint32_t bigEndianToHost32(uint32_t x) {
    return ntohl(x);
}

#endif // NETCODE_COMMON_H