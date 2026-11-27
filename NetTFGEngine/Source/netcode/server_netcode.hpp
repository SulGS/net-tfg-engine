#ifndef SERVER_NETCODE_H
#define SERVER_NETCODE_H
#include "netcode_common.hpp"
#include <set>
#include <algorithm>
#include <cmath>
#include <queue>

// Server-side rollback netcode
class ServerNetcode {
public:
    ServerNetcode(std::unique_ptr<IGameLogic> logic) {
        SetGameLogic(std::move(logic));
    }

    void OnClientInputReceived(InputEntry input) {
        std::lock_guard<std::mutex> lk(mtx);
        appliedInputs[input.frame][input.playerId] = input;
    }

    void OnPlayerConnected(int playerId) {
        std::lock_guard<std::mutex> lk(mtx);
        connectedPlayers.insert(playerId);
        disconnectedPlayers.erase(playerId);
    }

    void OnPlayerReconnected(int playerId) {
        std::lock_guard<std::mutex> lk(mtx);
        connectedPlayers.insert(playerId);
        disconnectedPlayers.erase(playerId);
    }

    void OnPlayerDisconnected(int playerId) {
        std::lock_guard<std::mutex> lk(mtx);
        connectedPlayers.erase(playerId);
        disconnectedPlayers.insert(playerId);
    }

    InputEntry GetInputForPlayerAtFrame(int playerId, int frame) {
        std::lock_guard<std::mutex> lk(mtx);
        auto frameIt = appliedInputs.find(frame);
        if (frameIt == appliedInputs.end()) {
            return InputEntry{ frame, MakeZeroInputBlob(), playerId };
        }

        auto playerIt = frameIt->second.find(playerId);
        return playerIt != frameIt->second.end() ?
            playerIt->second :
            InputEntry{ frame, MakeZeroInputBlob(), playerId };
    }

    int GetSizeOfInputsAtFrame(int frame) {
        std::lock_guard<std::mutex> lk(mtx);
        auto frameIt = appliedInputs.find(frame);
        if (frameIt == appliedInputs.end()) return 0;
        return static_cast<int>(frameIt->second.size());
    }

   

    StateUpdate Tick() {
        std::lock_guard<std::mutex> lk(mtx);

        SimulateFrame(currentFrame);

        currentFrame++;

        StateUpdate update;
        update.frame = currentFrame;
        update.state = gameState;

        if (currentFrame % 60 == 0) {
            CleanupOldFramesInternal();
        }

        return update;
    }

    int GetCurrentFrame() {
        std::lock_guard<std::mutex> lk(mtx);
        return currentFrame;
    }

    GameStateBlob GetCurrentState() {
        std::lock_guard<std::mutex> lk(mtx);
        return gameState;
    }

	// Hash of the state at `frame` (IGameLogic::HashState), computed once when that frame was simulated. Frames older than
	// the history (or not simulated yet) get the current state's hash, as before. O(1), nothing copied: it used to copy
	// the whole history (up to 300 x 4 KB) per PACKET_HASH, under the lock Tick() needs.
	void GetHashAtFrame(int frame, uint8_t (&outHash)[SHA256_DIGEST_LENGTH]) {
		std::lock_guard<std::mutex> lk(mtx);

		if (frame >= 0) {
			const HistoryEntry& e = stateHistory[static_cast<size_t>(frame) % kStateHistorySize];
			if (e.frame == frame) {
				std::memcpy(outHash, e.hash, SHA256_DIGEST_LENGTH);
				return;
			}
		}
		gameLogic->HashState(gameState, outHash);
	}

    void SetGameLogic(std::unique_ptr<IGameLogic> logic) {
        std::lock_guard<std::mutex> lk(mtx);
        gameLogic = std::move(logic);
        gameLogic->isServer = true;
        gameLogic->Init(gameState);
        gameState.frame = 0;
        std::fill(stateHistory.begin(), stateHistory.end(), HistoryEntry{});
    }

    IGameLogic* GetGameLogic() {
        std::lock_guard<std::mutex> lk(mtx);
        return gameLogic.get();
    }

    

private:
    std::mutex mtx;
    int currentFrame = 0;
    GameStateBlob gameState;
	// Ring of the last kStateHistorySize simulated frames, slot = frame % size. Only the hash is kept: it is all anyone
	// reads back (the hash check), and 32 bytes per frame instead of a 4 KB state.
	static constexpr size_t kStateHistorySize = 300;
	struct HistoryEntry {
		int frame = -1;
		uint8_t hash[SHA256_DIGEST_LENGTH]{};
	};
	std::vector<HistoryEntry> stateHistory = std::vector<HistoryEntry>(kStateHistorySize);
    std::unique_ptr<IGameLogic> gameLogic;
    InputHistory appliedInputs;
    EventsHistory appliedEvents;
    std::set<int> connectedPlayers;
    // Players that dropped mid-game (and haven't reconnected): SimulateFrame feeds them a neutral input.
    std::set<int> disconnectedPlayers;

    // Assumes caller already holds mtx (not locked internally)
    void SimulateFrame(int frame) {
        std::map<int, InputEntry> inputs;
        auto frameInIt = appliedInputs.find(frame);
        if (frameInIt != appliedInputs.end()) {
            inputs = frameInIt->second;
        }

        // A missing input is filled with the player's last one (IECSGameLogic::ProcessInputs), which covers a late packet
        // but, for a player who dropped, kept flying their ship blind with whatever keys were held when the connection
        // went, until they were back and ticking again (after the reconnect's asset load). Neutral input instead; it also
        // becomes their last known input, so the gap until the reconnected client's first input stays neutral too.
        for (int playerId : disconnectedPlayers) {
            inputs[playerId] = InputEntry{ frame, MakeZeroInputBlob(), playerId };
        }

        std::vector<EventEntry> events;
        auto frameEvIt = appliedEvents.find(frame);
        if (frameEvIt != appliedEvents.end()) {
            events = frameEvIt->second;
        }

        // The logic needs the frame it simulates for lag compensation (input view times, collider history).
        gameLogic->frame = frame;
        gameLogic->SimulateFrame(gameState, events, inputs);

        for (auto& event : gameLogic->generatedEvents) {
            event.frame = frame + 1;
        }
        appliedEvents[frame + 1] = gameLogic->generatedEvents;
        gameState.frame = frame+1;

		HistoryEntry& slot = stateHistory[static_cast<size_t>(gameState.frame) % kStateHistorySize];
		slot.frame = gameState.frame;
		gameLogic->HashState(gameState, slot.hash);
    }

    // Called from Tick() (lock already held); keeps memory bounded
    void CleanupOldFramesInternal() {
        // Keep last 300 frames (5 seconds at 60fps)
        const int FRAMES_TO_KEEP = 300;
        int minFrameToKeep = currentFrame - FRAMES_TO_KEEP;

        for (auto it = appliedInputs.begin(); it != appliedInputs.end(); ) {
            if (it->first < minFrameToKeep) {
                it = appliedInputs.erase(it);
            }
            else {
                ++it;
            }
        }

        for (auto it = appliedEvents.begin(); it != appliedEvents.end(); ) {
            if (it->first < minFrameToKeep) {
                it = appliedEvents.erase(it);
            }
            else {
                ++it;
            }
        }
    }
};

#endif // SERVER_NETCODE_H