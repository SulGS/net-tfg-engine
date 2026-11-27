#ifndef GNS_SESSION_H
#define GNS_SESSION_H

#include "netcode_common.hpp"
#include <GameNetworkingSockets/steam/steamnetworkingtypes.h>
#include <GameNetworkingSockets/steam/steamnetworkingsockets.h>
#include <queue>
#include <functional>
#include "Utils/Debug/Debug.hpp"

enum ConnectionCode : uint8_t {
	CONN_SUCCESS = 0,
	CONN_SOCKETS_FAILED = 1,
	CONN_PARSE_ERROR = 2,
	CONN_TIMEOUT = 3,
	CONN_DENIED = 4,
	CONN_VERSION_MISMATCH = 5, // the server runs another game version (OnlineClient::GetServerGameVersion)
	CONN_MATCH_ABORTED = 6,    // the match was called off before starting: another matched player never joined
	CONN_BUSY = 7              // this client is already connecting or active; the request was ignored
};

std::ostream& operator<<(std::ostream& os, ConnectionCode code) {
    switch (code) {
    case CONN_SUCCESS: return os << "CONN_SUCCESS";
    case CONN_SOCKETS_FAILED: return os << "CONN_SOCKETS_FAILED";
    case CONN_PARSE_ERROR: return os << "CONN_PARSE_ERROR";
    case CONN_TIMEOUT: return os << "CONN_TIMEOUT";
    case CONN_DENIED: return os << "CONN_DENIED";
    case CONN_VERSION_MISMATCH: return os << "CONN_VERSION_MISMATCH";
    case CONN_MATCH_ABORTED: return os << "CONN_MATCH_ABORTED";
    case CONN_BUSY: return os << "CONN_BUSY";
    default: return os << "UNKNOWN(" << static_cast<int>(code) << ")";
    }
}

class GNSSession {
public:
    enum ConnectionEventType {
        CONNECTION_STATE_CONNECTING = 0,
        CONNECTION_STATE_CONNECTED = 1,
        CONNECTION_STATE_CLOSED_BY_PEER = 2,
        CONNECTION_STATE_PROBLEM_DETECTED = 3,
        CONNECTION_STATE_NONE = 4
    };

    using ConnectionCallback = std::function<void(HSteamNetConnection, ConnectionEventType)>;

    GNSSession()
        : sockets(nullptr),
        listenSocket(k_HSteamListenSocket_Invalid),
        pollGroup(k_HSteamNetPollGroup_Invalid),
        connectedConnection(k_HSteamNetConnection_Invalid),
        isServer(false),
        onConnectionStateChanged(nullptr) {
    }

    ~GNSSession() {
        Shutdown();
    }

    bool InitGNS() {
        if (socketsInitialized) {
            Debug::Info("Sockets") << "GameNetworkingSockets already initialized\n";
            return true;
        }

        SteamNetworkingErrMsg errMsg;
        if (!GameNetworkingSockets_Init(nullptr, errMsg)) {
            Debug::Error("Sockets") << "GameNetworkingSockets initialization failed: " << errMsg << "\n";
            return false;
        }

        socketsInitialized = true;
        sockets = SteamNetworkingSockets();
        if (!sockets) {
            Debug::Error("Sockets") << "Failed to get SteamNetworkingSockets interface\n";
            return false;
        }

        return true;
    }

    void SetConnectionStateCallback(ConnectionCallback cb) {
        onConnectionStateChanged = cb;
    }

    bool InitHost(uint16_t port) {
        if (!sockets) {
            Debug::Error("Sockets") << "GNS not initialized\n";
            return false;
        }

        SteamNetworkingIPAddr serverAddr;
        serverAddr.Clear();
        serverAddr.m_port = port;

        SteamNetworkingConfigValue_t opt;
        opt.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
            (void*)SteamNetConnectionStatusChangedCallback);

        listenSocket = sockets->CreateListenSocketIP(serverAddr, 1, &opt);
        if (listenSocket == k_HSteamListenSocket_Invalid) {
            Debug::Error("Sockets") << "Failed to create listen socket on port " << port << "\n";
            return false;
        }

        pollGroup = sockets->CreatePollGroup();
        if (pollGroup == k_HSteamNetPollGroup_Invalid) {
            Debug::Error("Sockets") << "Failed to create poll group\n";
            return false;
        }

        // Store this instance for the static callback
        s_pInstance = this;

        isServer = true;
        Debug::Info("Sockets") << "Server listening on port " << port << "\n";
        return true;
    }

    ConnectionCode ConnectTo(const std::string& hostStr, uint16_t port)
    {
        if (!sockets)
            return CONN_SOCKETS_FAILED;

        SteamNetworkingIPAddr serverAddr;
        serverAddr.Clear();
        if (!serverAddr.ParseString(hostStr.c_str()))
            return CONN_PARSE_ERROR;

        serverAddr.m_port = port;

        SteamNetworkingConfigValue_t opt;
        opt.SetInt32(k_ESteamNetworkingConfig_TimeoutInitial, 10000);

        HSteamNetConnection conn =
            sockets->ConnectByIPAddress(serverAddr, 1, &opt);

        if (conn == k_HSteamNetConnection_Invalid)
            return CONN_SOCKETS_FAILED;

        const uint64 start = SteamNetworkingUtils()->GetLocalTimestamp();
        const uint64 timeoutUS = 10 * 1000 * 1000; // 10 seconds

        while (true)
        {
            // REQUIRED: pump callbacks
			PumpCallbacks();

            SteamNetConnectionInfo_t info;
            sockets->GetConnectionInfo(conn, &info);

            switch (info.m_eState)
            {
            case k_ESteamNetworkingConnectionState_Connected:
                connectedConnection = conn;
                return CONN_SUCCESS;

            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            case k_ESteamNetworkingConnectionState_ClosedByPeer:
                sockets->CloseConnection(conn, 0, nullptr, false);
                return CONN_TIMEOUT;

            default:
                break;
            }

            // User-level timeout safety net
            if (SteamNetworkingUtils()->GetLocalTimestamp() - start > timeoutUS)
            {
                sockets->CloseConnection(conn, 0, "User timeout", false);
                return CONN_TIMEOUT;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }


    void PumpCallbacks() {
        if (sockets) {
            sockets->RunCallbacks();
        }
    }

    void Poll(const std::function<void(const uint8_t*, int, HSteamNetConnection)>& handler, bool fetchOnlyOne) {
        if (!sockets) return;

        ISteamNetworkingMessage* pMsgs[64];
        int numMsgs = 0;
		int messagesToFetch = fetchOnlyOne ? 1 : 64;

        if (isServer && pollGroup != k_HSteamNetPollGroup_Invalid) {
            numMsgs = sockets->ReceiveMessagesOnPollGroup(pollGroup, pMsgs, messagesToFetch);
        }
        else if (!isServer && connectedConnection != k_HSteamNetConnection_Invalid) {
            numMsgs = sockets->ReceiveMessagesOnConnection(connectedConnection, pMsgs, messagesToFetch);
        }

        for (int i = 0; i < numMsgs; i++) {
            handler(static_cast<const uint8_t*>(pMsgs[i]->m_pData),
                pMsgs[i]->m_cbSize, pMsgs[i]->m_conn);
            pMsgs[i]->Release();
        }
    }

    void SendInput(HSteamNetConnection conn, int playerId, int frame, const InputBlob& input) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

        uint8_t buf[1 + 4 + 4 + sizeof(InputBlob)];
        buf[0] = PACKET_INPUT;
        uint32_t pid = hostToBigEndian32(playerId);
        std::memcpy(buf + 1, &pid, sizeof(uint32_t));
        uint32_t f = hostToBigEndian32(frame);
        std::memcpy(buf + 5, &f, sizeof(uint32_t));
        std::memcpy(buf + 9, input.data, sizeof(InputBlob));

        sockets->SendMessageToConnection(conn, buf, sizeof(buf), k_nSteamNetworkingSend_Reliable, nullptr);
    }

    void SendInputUpdate(HSteamNetConnection conn, int playerId, int frame, const InputBlob& input) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

        uint8_t buf[1 + 4 + 4 + sizeof(InputBlob)];
        buf[0] = PACKET_INPUT_UPDATE;
        uint32_t pid = hostToBigEndian32(playerId);
        std::memcpy(buf + 1, &pid, sizeof(uint32_t));
        uint32_t f = hostToBigEndian32(frame);
        std::memcpy(buf + 5, &f, sizeof(uint32_t));
        std::memcpy(buf + 9, input.data, sizeof(InputBlob));

        sockets->SendMessageToConnection(conn, buf, sizeof(buf), k_nSteamNetworkingSend_Reliable, nullptr);
    }

    void SendInputDelaySync(HSteamNetConnection conn, InputDelayPacket InpDel_packet) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

        uint8_t buf[1 + sizeof(InputDelayPacket)];
        uint8_t offset = 0;

        buf[0] = PACKET_INPUT_DELAY;
        offset += 1;

        uint32_t pid = hostToBigEndian32(InpDel_packet.playerId);
        std::memcpy(buf + offset, &pid, sizeof(uint32_t));
        offset += sizeof(uint32_t);

        uint32_t timeSend = hostToBigEndian32(InpDel_packet.timestamp);
        std::memcpy(buf + offset, &timeSend, sizeof(uint32_t));
        offset += sizeof(uint32_t);


        sockets->SendMessageToConnection(conn, buf, sizeof(buf), k_nSteamNetworkingSend_Reliable, nullptr);
    }

    InputDelayPacket ParseInputDelaySync(const uint8_t* buf, size_t len) {

		const size_t EXPECTED_MIN_LEN = 1 + sizeof(InputDelayPacket);

        InputDelayPacket packet;

		if (len < EXPECTED_MIN_LEN) {
			Debug::Error("Sockets") << "Malformed input delay packet, len=" << len << "\n";
            return packet;
		}

        

        size_t offset = 0;

        offset += 1;

        uint32_t f = 0;

        uint32_t pid = 0;
        std::memcpy(&f, buf + offset, 4);
        packet.playerId = bigEndianToHost32(f);
        offset += sizeof(uint32_t);

        uint32_t timeSend = 0;
        std::memcpy(&f, buf + offset, 4);
        packet.timestamp = bigEndianToHost32(f);
        offset += sizeof(uint32_t);



        return packet;
    }

    inline InputEntry ParseInputEntryPacket(const uint8_t* buf, size_t len) {
        InputEntry entry;
        size_t offset = 0;

        offset += 1;

        uint32_t pid = 0;
        std::memcpy(&pid, buf + offset, sizeof(uint32_t));
        entry.playerId = bigEndianToHost32(pid);
        offset += sizeof(uint32_t);

        uint32_t f = 0;
        std::memcpy(&f, buf + offset, sizeof(uint32_t));
        entry.frame = bigEndianToHost32(f);
        offset += sizeof(uint32_t);

        std::memcpy(entry.input.data, buf + offset, sizeof(InputBlob));

        return entry;
    }

    // ---- Unreliable input bundles (see PACKET_INPUT_BUNDLE / PACKET_INPUT_RELAY in netcode_common.hpp) ----
    // Bundle: type, count (u8), count x { frame (u32 BE), viewTime (i32 BE, VIEW_TIME_UNKNOWN = -1), input }. The sender's
    // player comes from its connection.
    static constexpr size_t kBundleEntrySize = 4 + 4 + sizeof(InputBlob);

    void SendInputBundle(HSteamNetConnection conn, const std::vector<InputEntry>& entries) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid || entries.empty()) return;
        const size_t count = std::min<size_t>(entries.size(), 255);
        uint8_t buf[2 + 255 * kBundleEntrySize];
        size_t offset = 0;
        buf[offset++] = PACKET_INPUT_BUNDLE;
        buf[offset++] = static_cast<uint8_t>(count);
        for (size_t i = entries.size() - count; i < entries.size(); ++i) {
            const uint32_t f = hostToBigEndian32(static_cast<uint32_t>(entries[i].frame));
            std::memcpy(buf + offset, &f, 4);
            offset += 4;
            const uint32_t v = hostToBigEndian32(static_cast<uint32_t>(entries[i].viewTime));
            std::memcpy(buf + offset, &v, 4);
            offset += 4;
            std::memcpy(buf + offset, entries[i].input.data, sizeof(InputBlob));
            offset += sizeof(InputBlob);
        }
        sockets->SendMessageToConnection(conn, buf, static_cast<uint32>(offset), k_nSteamNetworkingSend_UnreliableNoNagle, nullptr);
    }

    // False on a malformed packet (out is then empty). playerId is left -1: the caller knows who sent it. viewTime is
    // passed through as the client sent it; it is only trusted after LagCompensation::ClampViewTime.
    bool ParseInputBundle(const uint8_t* buf, size_t len, std::vector<InputEntry>& out) {
        out.clear();
        if (len < 2 || buf[0] != PACKET_INPUT_BUNDLE) return false;
        const size_t count = buf[1];
        if (len < 2 + count * kBundleEntrySize) return false;
        size_t offset = 2;
        for (size_t i = 0; i < count; ++i) {
            InputEntry e{};
            uint32_t f = 0;
            std::memcpy(&f, buf + offset, 4);
            offset += 4;
            e.frame = static_cast<int>(bigEndianToHost32(f));
            uint32_t v = 0;
            std::memcpy(&v, buf + offset, 4);
            offset += 4;
            e.viewTime = static_cast<int>(bigEndianToHost32(v));
            std::memcpy(e.input.data, buf + offset, sizeof(InputBlob));
            offset += sizeof(InputBlob);
            e.playerId = -1;
            out.push_back(e);
        }
        return true;
    }

    // Relay: type, count (u16 BE), count x { playerId (u8), frame (u32 BE), input }. Built once per tick into `buf`.
    static void BuildInputRelay(std::vector<uint8_t>& buf, const std::vector<InputEntry>& entries) {
        buf.clear();
        const size_t count = std::min<size_t>(entries.size(), 65535);
        buf.reserve(3 + count * (1 + 4 + sizeof(InputBlob)));
        buf.push_back(PACKET_INPUT_RELAY);
        buf.push_back(static_cast<uint8_t>(count >> 8));
        buf.push_back(static_cast<uint8_t>(count & 0xFF));
        for (size_t i = 0; i < count; ++i) {
            buf.push_back(static_cast<uint8_t>(entries[i].playerId));
            const uint32_t f = hostToBigEndian32(static_cast<uint32_t>(entries[i].frame));
            const uint8_t* fb = reinterpret_cast<const uint8_t*>(&f);
            buf.insert(buf.end(), fb, fb + 4);
            buf.insert(buf.end(), entries[i].input.data, entries[i].input.data + sizeof(InputBlob));
        }
    }

    bool ParseInputRelay(const uint8_t* buf, size_t len, std::vector<InputEntry>& out) {
        out.clear();
        if (len < 3 || buf[0] != PACKET_INPUT_RELAY) return false;
        const size_t count = (static_cast<size_t>(buf[1]) << 8) | buf[2];
        const size_t entrySize = 1 + 4 + sizeof(InputBlob);
        if (len < 3 + count * entrySize) return false;
        size_t offset = 3;
        for (size_t i = 0; i < count; ++i) {
            InputEntry e{};
            e.playerId = buf[offset++];
            uint32_t f = 0;
            std::memcpy(&f, buf + offset, 4);
            offset += 4;
            e.frame = static_cast<int>(bigEndianToHost32(f));
            std::memcpy(e.input.data, buf + offset, sizeof(InputBlob));
            offset += sizeof(InputBlob);
            out.push_back(e);
        }
        return true;
    }

    // A packet serialized once (relay, deltas, events) to one peer. GNS copies the bytes.
    void SendSerialized(HSteamNetConnection conn, const std::vector<uint8_t>& buf, int sendFlags) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid || buf.empty()) return;
        sockets->SendMessageToConnection(conn, buf.data(), static_cast<uint32>(buf.size()), sendFlags, nullptr);
    }

	void SendEventUpdate(HSteamNetConnection conn, const EventEntry& event) {
		std::vector<uint8_t> buf;
		BuildEventUpdate(buf, event);
		SendSerialized(conn, buf, k_nSteamNetworkingSend_Reliable);
	}

	static void BuildEventUpdate(std::vector<uint8_t>& buf, const EventEntry& event) {
		size_t bufSize = 1 + 4 + 4 + 4 + event.event.len;
		buf.assign(bufSize, 0);
		size_t offset = 0;
		buf[offset++] = PACKET_EVENT_UPDATE;
		uint32_t f = hostToBigEndian32(event.frame);
		std::memcpy(&buf[offset], &f, 4);
		offset += 4;

		uint32_t eventType = hostToBigEndian32(event.event.type);
		std::memcpy(&buf[offset], &eventType, 4);
		offset += 4;

		uint32_t eventLen = hostToBigEndian32(event.event.len);
		std::memcpy(&buf[offset], &eventLen, 4);
		offset += 4;
		std::memcpy(&buf[offset], event.event.data, event.event.len);
		offset += event.event.len;
	}

	EventEntry ParseEventEntryPacket(const uint8_t* buf, size_t len) {
		EventEntry eventEntry;
		size_t offset = 0;
		offset += 1;
		uint32_t f = 0;
		std::memcpy(&f, buf + offset, 4);
		eventEntry.frame = bigEndianToHost32(f);
		offset += 4;

		uint32_t eventType = 0;
		std::memcpy(&eventType, buf + offset, 4);
		eventEntry.event.type = bigEndianToHost32(eventType);
		offset += 4;

		uint32_t eventLen = 0;
		std::memcpy(&eventLen, buf + offset, 4);
		eventLen = bigEndianToHost32(eventLen);
		offset += 4;
		eventEntry.event.len = eventLen;
        
		if (eventLen > len - offset) {
			Debug::Error("Sockets") << "Event length exceeds buffer size\n";
			eventEntry.event.len = 0;
			return eventEntry;
		}

		if (eventLen > sizeof(eventEntry.event.data)) {
			Debug::Error("Sockets") << "Event length exceeds buffer size\n";
			eventEntry.event.len = 0;
			return eventEntry;
		}

		std::memcpy(eventEntry.event.data, buf + offset, eventLen);
		offset += eventLen;
		return eventEntry;
	}

    void SendStateUpdate(HSteamNetConnection conn, const StateUpdate& update) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

        size_t bufSize = 1 + 4 + 4 + update.state.len;

        std::vector<uint8_t> buf(bufSize);
        size_t offset = 0;

        buf[offset++] = PACKET_STATE_UPDATE;

        uint32_t f = hostToBigEndian32(update.frame);
        std::memcpy(&buf[offset], &f, 4);
        offset += 4;

        uint32_t stateLen = hostToBigEndian32(update.state.len);
        std::memcpy(&buf[offset], &stateLen, 4);
        offset += 4;

        std::memcpy(&buf[offset], update.state.data, update.state.len);
        offset += update.state.len;

        sockets->SendMessageToConnection(conn, buf.data(), static_cast<uint32>(buf.size()), k_nSteamNetworkingSend_Reliable, nullptr);
    }

    StateUpdate ParseStateUpdate(const uint8_t* buf, size_t len) {
        StateUpdate update;
        size_t offset = 0;

        offset += 1;

        uint32_t f = 0;
        std::memcpy(&f, buf + offset, 4);
        update.frame = bigEndianToHost32(f);
        offset += 4;

        uint32_t stateLen = 0;
        std::memcpy(&stateLen, buf + offset, 4);
        stateLen = bigEndianToHost32(stateLen);
        offset += 4;
        update.state.len = stateLen;

		if (stateLen > len - offset) {
			Debug::Error("Sockets") << "State length exceeds buffer size\n";
			update.state.len = 0;
			return update;
		}

		if (stateLen > sizeof(update.state.data)) {
			Debug::Error("Sockets") << "State length exceeds buffer size\n";
			update.state.len = 0;
			return update;
		}

        std::memcpy(update.state.data, buf + offset, stateLen);
        offset += stateLen;

        return update;
    }

    // type(1) + frame(4) + num of deltas(4) + N * delta
    void SendDeltasUpdate(HSteamNetConnection conn, const std::vector<DeltaStateBlob>& deltas, const int frame) {
        std::vector<uint8_t> buf;
        BuildDeltasUpdate(buf, deltas, frame);
        SendSerialized(conn, buf, k_nSteamNetworkingSend_Reliable);
    }

    static void BuildDeltasUpdate(std::vector<uint8_t>& buf, const std::vector<DeltaStateBlob>& deltas, const int frame) {
        size_t bufSize = 1 + 4 + 4;

        for (const DeltaStateBlob& delta : deltas) {
            bufSize += 4;         // delta_type
            bufSize += 4;         // delta.len
            bufSize += delta.len; // delta payload
        }

        buf.assign(bufSize, 0);

        size_t offset = 0;

        buf[offset++] = PACKET_DELTA_STATE_UPDATE;

        uint32_t f = hostToBigEndian32(frame);
        std::memcpy(&buf[offset], &f, 4);
        offset += 4;

        uint32_t numDeltas = hostToBigEndian32(static_cast<uint32_t>(deltas.size()));
        std::memcpy(&buf[offset], &numDeltas, 4);
        offset += 4;

        for (const DeltaStateBlob& delta : deltas) 
        {
            uint32_t type = hostToBigEndian32(delta.delta_type);
            std::memcpy(&buf[offset], &type, 4);
            offset += 4;

            uint32_t deltaLen = hostToBigEndian32(delta.len);
            std::memcpy(&buf[offset], &deltaLen, 4);
            offset += 4;

            std::memcpy(&buf[offset], delta.data, delta.len);
            offset += delta.len;
        }
    }

    void ParseDeltasUpdate(const uint8_t* buf, size_t len, std::vector<DeltaStateBlob>& deltas, int& frame)
    {
        deltas.clear();
        size_t offset = 0;

        if (offset + 1 > len) return;
        uint8_t packetType = buf[offset++];
        if (packetType != PACKET_DELTA_STATE_UPDATE)
            return;

        if (offset + 4 > len) return;
        uint32_t frameBE;
        std::memcpy(&frameBE, &buf[offset], 4);
        offset += 4;
        frame = bigEndianToHost32(frameBE);

        if (offset + 4 > len) return;
        uint32_t numDeltasBE;
        std::memcpy(&numDeltasBE, &buf[offset], 4);
        offset += 4;
        uint32_t numDeltas = bigEndianToHost32(numDeltasBE);

        deltas.reserve(numDeltas);

        for (uint32_t i = 0; i < numDeltas; i++)
        {
            DeltaStateBlob d{};

            d.frame = frame;

            if (offset + 4 > len) return;
            uint32_t typeBE;
            std::memcpy(&typeBE, &buf[offset], 4);
            offset += 4;
            d.delta_type = bigEndianToHost32(typeBE);

            if (offset + 4 > len) return;
            uint32_t deltaLenBE;
            std::memcpy(&deltaLenBE, &buf[offset], 4);
            offset += 4;
            d.len = bigEndianToHost32(deltaLenBE);

			if (d.len > sizeof(d.data)) {
				Debug::Error("Sockets") << "Delta length exceeds buffer size\n";
				return;
			}

            if (offset + d.len > len) return;
            std::memcpy(d.data, &buf[offset], d.len);
            offset += d.len;

            deltas.push_back(d);
        }
    }

    void SendHashPacket(HSteamNetConnection conn, const HashPacket packet, const int frame) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

		uint8_t buf[1 + 4 + SHA256_DIGEST_LENGTH];

		buf[0] = PACKET_HASH;
		uint32_t f = hostToBigEndian32(frame);
		std::memcpy(buf + 1, &f, sizeof(uint32_t));
		std::memcpy(buf + 5, packet.hash, SHA256_DIGEST_LENGTH);
		sockets->SendMessageToConnection(conn, buf, sizeof(buf), k_nSteamNetworkingSend_Reliable, nullptr);
    }

	HashPacket ParseHashPacket(const uint8_t* buf, size_t len) {

		if (len < 1 + 4 + SHA256_DIGEST_LENGTH) {
			Debug::Error("Sockets") << "Hash packet length is too short\n";
			return HashPacket{};
		}

		HashPacket packet;

		size_t offset = 0;
		offset += 1;
		uint32_t f = 0;
		std::memcpy(&f, buf + offset, 4);
		packet.frame = bigEndianToHost32(f);
		offset += 4;
		std::memcpy(packet.hash, buf + offset, SHA256_DIGEST_LENGTH);
		offset += SHA256_DIGEST_LENGTH;

		return packet;
	}


    // Layout: type, count (u8), then per player: playerId (u32 BE), name length (u8), name bytes (no terminator).
    static constexpr size_t MAX_PLAYER_NAME_BYTES = 63;   // same bound as a client id (ClientHelloPacket::clientId)

    void SendPlayerNames(HSteamNetConnection conn, const std::map<int, std::string>& names) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

        std::vector<uint8_t> buf;
        buf.push_back(PACKET_PLAYER_NAMES);
        buf.push_back(0);   // count, patched below

        uint8_t count = 0;
        for (const auto& [playerId, name] : names) {
            if (count == UINT8_MAX) break;
            const size_t len = std::min(name.size(), MAX_PLAYER_NAME_BYTES);
            uint32_t pid = hostToBigEndian32(static_cast<uint32_t>(playerId));
            const uint8_t* pidBytes = reinterpret_cast<const uint8_t*>(&pid);
            buf.insert(buf.end(), pidBytes, pidBytes + 4);
            buf.push_back(static_cast<uint8_t>(len));
            buf.insert(buf.end(), name.begin(), name.begin() + len);
            count++;
        }
        buf[1] = count;

        sockets->SendMessageToConnection(conn, buf.data(), static_cast<uint32_t>(buf.size()), k_nSteamNetworkingSend_Reliable, nullptr);
    }

    // False (and names left empty) on a malformed packet: every entry is bounds-checked against len.
    bool ParsePlayerNames(const uint8_t* buf, size_t len, std::map<int, std::string>& names) {
        names.clear();
        if (len < 2 || buf[0] != PACKET_PLAYER_NAMES) {
            Debug::Error("Sockets") << "Player names packet too short\n";
            return false;
        }

        const uint8_t count = buf[1];
        size_t offset = 2;
        for (uint8_t i = 0; i < count; i++) {
            if (offset + 5 > len) {
                names.clear();
                Debug::Error("Sockets") << "Player names packet truncated\n";
                return false;
            }
            uint32_t pid = 0;
            std::memcpy(&pid, buf + offset, 4);
            offset += 4;
            const size_t nameLen = buf[offset++];
            if (nameLen > MAX_PLAYER_NAME_BYTES || offset + nameLen > len) {
                names.clear();
                Debug::Error("Sockets") << "Player names packet truncated\n";
                return false;
            }
            names[static_cast<int>(bigEndianToHost32(pid))] = std::string(reinterpret_cast<const char*>(buf + offset), nameLen);
            offset += nameLen;
        }
        return true;
    }

    void BroadcastGameStart(HSteamNetConnection conn, int playerId) {
        if (!sockets || conn == k_HSteamNetConnection_Invalid) return;

        uint8_t buf[1 + 4];
        buf[0] = PACKET_GAME_START;
        uint32_t pid = hostToBigEndian32(playerId);
        std::memcpy(buf + 1, &pid, sizeof(uint32_t));

        sockets->SendMessageToConnection(conn, buf, sizeof(buf), k_nSteamNetworkingSend_Reliable, nullptr);
    }

    void AddConnectionToPollGroup(HSteamNetConnection conn) {
        if (sockets && isServer && pollGroup != k_HSteamNetPollGroup_Invalid) {
            if (!sockets->SetConnectionPollGroup(conn, pollGroup)) {
                Debug::Error("Sockets") << "Warning: Failed to add connection to poll group\n";
            }
        }
    }

    HSteamListenSocket GetListenSocket() { return listenSocket; }
    HSteamNetConnection GetConnectedConnection() { return connectedConnection; }
    ISteamNetworkingSockets* GetSockets() { return sockets; }
    HSteamNetPollGroup GetPollGroup() { return pollGroup; }

private:
    void OnConnectionStateChanged(SteamNetConnectionStatusChangedCallback_t* pInfo) {
        ConnectionEventType eventType = CONNECTION_STATE_NONE;

        switch (pInfo->m_info.m_eState) {
        case k_ESteamNetworkingConnectionState_Connecting:
            eventType = CONNECTION_STATE_CONNECTING;
            break;
        case k_ESteamNetworkingConnectionState_Connected:
            eventType = CONNECTION_STATE_CONNECTED;
            break;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
            eventType = CONNECTION_STATE_CLOSED_BY_PEER;
            break;
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            eventType = CONNECTION_STATE_PROBLEM_DETECTED;
            break;
        default:
            eventType = CONNECTION_STATE_NONE;
            break;
        }

        if (onConnectionStateChanged) {
            onConnectionStateChanged(pInfo->m_hConn, eventType);
        }

        if (isServer) {
            switch (pInfo->m_info.m_eState) {
            case k_ESteamNetworkingConnectionState_Connecting:
                Debug::Info("Sockets") << "New connection attempt from " << pInfo->m_info.m_szConnectionDescription << "\n";
                if (sockets->AcceptConnection(pInfo->m_hConn) == k_EResultOK) {
                    Debug::Info("Sockets") << "Connection accepted, waiting to add to poll group...\n";
                }
                else {
                    Debug::Error("Sockets") << "Failed to accept connection\n";
                    sockets->CloseConnection(pInfo->m_hConn, 0, nullptr, false);
                }
                break;

            case k_ESteamNetworkingConnectionState_Connected:
                Debug::Info("Sockets") << "Connection now established, adding to poll group\n";
                if (!sockets->SetConnectionPollGroup(pInfo->m_hConn, pollGroup)) {
                    Debug::Error("Sockets") << "Failed to set poll group\n";
                    sockets->CloseConnection(pInfo->m_hConn, 0, nullptr, false);
                }
                break;

            case k_ESteamNetworkingConnectionState_ClosedByPeer:
                Debug::Info("Sockets") << "Connection closed by peer: " << pInfo->m_info.m_szEndDebug << "\n";
                sockets->CloseConnection(pInfo->m_hConn, 0, nullptr, false);
                break;

            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
                Debug::Error("Sockets") << "Connection problem detected locally: " << pInfo->m_info.m_szEndDebug << "\n";
                sockets->CloseConnection(pInfo->m_hConn, 0, nullptr, false);
                break;

            default:
                break;
            }
        }
    }

    static void SteamNetConnectionStatusChangedCallback(SteamNetConnectionStatusChangedCallback_t* pInfo) {
        if (s_pInstance) {
            s_pInstance->OnConnectionStateChanged(pInfo);
        }
    }

    void Shutdown() {
        if (sockets) {
            if (pollGroup != k_HSteamNetPollGroup_Invalid) {
                sockets->DestroyPollGroup(pollGroup);
                pollGroup = k_HSteamNetPollGroup_Invalid;
            }
            if (listenSocket != k_HSteamListenSocket_Invalid) {
                sockets->CloseListenSocket(listenSocket);
                listenSocket = k_HSteamListenSocket_Invalid;
            }
            if (connectedConnection != k_HSteamNetConnection_Invalid) {
                sockets->CloseConnection(connectedConnection, k_ESteamNetConnectionEnd_App_Generic, nullptr, false);
                connectedConnection = k_HSteamNetConnection_Invalid;
            }
        }

        if (socketsInitialized) {
            GameNetworkingSockets_Kill();
            socketsInitialized = false;
        }

        if (s_pInstance == this) 
        {
			s_pInstance = nullptr;
        }
    }


    ISteamNetworkingSockets* sockets;
    HSteamListenSocket listenSocket;
    HSteamNetPollGroup pollGroup;
    HSteamNetConnection connectedConnection;
    bool isServer;
    ConnectionCallback onConnectionStateChanged;

    static GNSSession* s_pInstance;

    static inline bool socketsInitialized = false;
};

GNSSession* GNSSession::s_pInstance = nullptr;


#endif // GNS_SESSION_H