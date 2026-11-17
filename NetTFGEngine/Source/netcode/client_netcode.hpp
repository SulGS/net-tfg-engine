#ifndef CLIENT_NETCODE_H
#define CLIENT_NETCODE_H
#include "netcode_common.hpp"
#include "Utils/Debug/Debug.hpp"
#include <functional>
#include <map>
#include <deque>
#include <algorithm>
#include <chrono>
#include <string>

// Client-side prediction with server reconciliation and lag compensation
class ClientPredictionNetcode {
public:
	ClientPredictionNetcode(int playerId, std::unique_ptr<IGameLogic> logic)
		: localPlayerId(playerId) {
		SetGameLogic(std::move(logic));
	}

	int SubmitLocalInput(const InputBlob& input)
	{
		std::lock_guard<std::mutex> lock(mtx);
		Snapshot& currentSnapshot = GetSnapshot(currentFrame);
		currentSnapshot.inputs[localPlayerId] = InputEntry{ currentFrame, input, localPlayerId };

		return currentFrame;
	}

	void OnServerEventUpdate(const EventEntry& event)
	{
		std::lock_guard<std::mutex> lock(mtx);
		Snapshot& snapshot = GetSnapshot(event.frame);
		snapshot.events.push_back(event);

		// Already predicted past this frame: that prediction ran without this late event and later snapshots are stale.
		// Re-simulate forward so it takes effect; otherwise late events (e.g. DESTROY_TILE, DEATH) are silently dropped.
		if (event.frame < currentFrame)
		{
			gameLogic->Synchronize(snapshot.state);
			for (int frame = event.frame; frame < currentFrame; ++frame) {
				SimulateFrame(frame, true);
			}

			Snapshot& lastSnapshot = GetSnapshot(currentFrame);
			currentState.len = lastSnapshot.state.len;
			memcpy(currentState.data, lastSnapshot.state.data, currentState.len);
		}
	}

	void OnServerInputUpdate(const InputEntry& inputEntry) {
		std::lock_guard<std::mutex> lock(mtx);
		Snapshot& snapshot = GetSnapshot(inputEntry.frame);
		snapshot.inputs[inputEntry.playerId] = inputEntry;
	}

	void UpdateCurrentFrame(int framesAboveServer)
	{
		std::lock_guard<std::mutex> lock(mtx);
		framesAheadOfServer = framesAboveServer;
	}

	void OnServerDeltasUpdate(std::vector<DeltaStateBlob>& deltas, int& deltaFrame)
	{
		std::lock_guard<std::mutex>lock(mtx);
		Snapshot& snapshot = GetSnapshot(deltaFrame);
		lastConfirmedFrame = deltaFrame;
		snapshot.stateConfirmed = true;


		bool needsCorrection = false;

		if (!(gameLogic->CompareStateWithDeltas(snapshot.state, deltas)))
		{
			// Only a difference the local prediction depends on is worth re-running the predicted frames for (see
			// IDeltaHandler::NeedsResimulation); float noise and other players' ships are just patched in below.
			needsCorrection = gameLogic->PredictionNeedsResimulation(snapshot.state, deltas, localPlayerId);
			// Before the deltas overwrite the prediction: which field it got wrong (the first one per log window).
			if (needsCorrection && reconcileStats_.firstMismatch.empty()) {
				reconcileStats_.firstMismatch = gameLogic->DescribeDeltaMismatch(snapshot.state, deltas);
				reconcileStats_.firstMismatchFrame = deltaFrame;
			}
			if (!needsCorrection)
				reconcileStats_.patched++;
			// Always: the confirmed snapshot is the server's state (what other ships are drawn from, and where any later
			// re-simulation starts).
			gameLogic->ApplyDeltasToGameState(snapshot.state, deltas);
		}

		latestServerState = snapshot.state;
		latestServerState.frame = deltaFrame;

		if (needsCorrection)
		{
			currentFrame = lastConfirmedFrame + framesAheadOfServer;

			gameLogic->Synchronize(snapshot.state);

			for (int frame = deltaFrame; frame < currentFrame; ++frame) {
				SimulateFrame(frame, true);
			}

			Snapshot& lastSnapshot = GetSnapshot(currentFrame);
			currentState.len = lastSnapshot.state.len;
			memcpy(currentState.data, lastSnapshot.state.data, currentState.len);

			reconcileStats_.reconciled++;
			reconcileStats_.maxRollback = std::max(reconcileStats_.maxRollback, currentFrame - deltaFrame);
		}

		reconcileStats_.serverFrames++;
		LogReconcileStatsIfDue();

		RemoveYetConfirmedSnapshots();
	}

	void OnServerStateUpdate(const StateUpdate& update)
	{
		std::lock_guard<std::mutex>lock(mtx);

		Snapshot& snapshot = GetSnapshot(update.frame);
		lastConfirmedFrame = update.frame;
		snapshot.stateConfirmed = true;
		latestServerState = update.state;
		latestServerState.frame = update.frame;




		if (gameLogic->CompareStates(snapshot.state, update.state))
		{
			RemoveYetConfirmedSnapshots();
			return; // No reconciliation needed
		}

		currentFrame = lastConfirmedFrame + framesAheadOfServer;

		snapshot.state.len = update.state.len;
		if (snapshot.state.len > sizeof(snapshot.state.data))
			snapshot.state.len = sizeof(snapshot.state.data);
		memcpy(snapshot.state.data, update.state.data, snapshot.state.len);

		gameLogic->Synchronize(snapshot.state);

		for (int frame = update.frame; frame < currentFrame; ++frame) {
			SimulateFrame(frame, true);
		}

		Snapshot& lastSnapshot = GetSnapshot(currentFrame);
		currentState.len = lastSnapshot.state.len;
		memcpy(currentState.data, lastSnapshot.state.data, currentState.len);

		Debug::Info("ClientNetcode") << "[CLIENT] Reconciled to server state at frame " << update.frame
			<< ". Current frame: " << currentFrame << "\n";

		RemoveYetConfirmedSnapshots();

	}

	void Tick()
	{
		std::lock_guard<std::mutex> lock(mtx);

		SimulateFrame(currentFrame, false);
		currentFrame++;

		Snapshot& predictedSnapshot = GetSnapshot(currentFrame);
		currentState = predictedSnapshot.state;
		currentState.frame = currentFrame;


	}

	void SetGameLogic(std::unique_ptr<IGameLogic> logic) {
		std::lock_guard<std::mutex> lock(mtx);
		gameLogic = std::move(logic);
		gameLogic->isServer = false;
		gameLogic->Init(currentState);
		currentState.frame = 0;
		currentFrame = 0;
		lastConfirmedFrame = 0;
		Snapshot& initSnapshot = GetSnapshot(0);

	}

	GameStateBlob GetCurrentState() const {
		std::lock_guard<std::mutex> lock(mtx);
		return currentState;
	}

	GameStateBlob GetLatestServerState() const {
		std::lock_guard<std::mutex> lock(mtx);
		return latestServerState;
	}

	IGameLogic* GetGameLogic() const {
		return gameLogic.get();
	}

	// Transfers gameLogic ownership back to the caller; call before deleting this object if the logic must survive for the next session.
	std::unique_ptr<IGameLogic> ReleaseGameLogic() {
		std::lock_guard<std::mutex> lock(mtx);
		return std::move(gameLogic);
	}

private:

	std::unique_ptr<IGameLogic> gameLogic;
	int localPlayerId;

	GameStateBlob currentState;
	GameStateBlob latestServerState;
	int currentFrame = 0;
	int lastConfirmedFrame = 0;
	int framesAheadOfServer = 0;

	std::map<int, Snapshot> snapshots;

	mutable std::mutex mtx;

	// Reconciliations used to be one log line each: ~88 % of server frames, 60 % of all log volume. Now one summary a
	// second, with the field that differed first in that second (what tells a remote input apart from float drift).
	struct ReconcileStats {
		int serverFrames = 0;
		int reconciled = 0;
		int patched = 0;   // differed, but not enough to re-simulate (deltas applied to the confirmed snapshot only)
		int maxRollback = 0;
		std::string firstMismatch;
		int firstMismatchFrame = -1;
		std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
	} reconcileStats_;

	// Caller holds mtx.
	void LogReconcileStatsIfDue()
	{
		const auto now = std::chrono::steady_clock::now();
		if (now - reconcileStats_.windowStart < std::chrono::seconds(1))
			return;

		if (reconcileStats_.serverFrames > 0) {
			auto line = Debug::Info("ClientNetcode");
			line << "[CLIENT] Reconciled " << reconcileStats_.reconciled << "/" << reconcileStats_.serverFrames
				<< " server frames (" << (100 * reconcileStats_.reconciled / reconcileStats_.serverFrames) << " %)"
				<< " | Patched without resim: " << reconcileStats_.patched
				<< " | Max rollback: " << reconcileStats_.maxRollback << " frames";
			if (!reconcileStats_.firstMismatch.empty())
				line << " | First mismatch at frame " << reconcileStats_.firstMismatchFrame << ": " << reconcileStats_.firstMismatch;
			line << "\n";
		}

		reconcileStats_ = ReconcileStats{};
		reconcileStats_.windowStart = now;
	}

	// A new snapshot starts as a copy of the nearest earlier one. Not snapshots[frame - 1]: when the client has fallen
	// behind the server (a stall longer than the engine's catch-up window drops ticks), a delta or event can name a frame
	// past the last predicted one; operator[] then default-constructed frame - 1 as an all-zero state, and deltas were
	// applied over it. Sparse wall deltas only carry changed edges, so tiles/walls vanished (and every ship read as dead)
	// until the next wall keyframe. The nearest earlier snapshot always exists (lastConfirmedFrame's is never pruned).
	Snapshot& GetSnapshot(int frame)
	{
		auto it = snapshots.find(frame);
		if (it != snapshots.end())
			return it->second;

		Snapshot snapshot;
		snapshot.frame = frame;

		auto next = snapshots.lower_bound(frame);
		if (next != snapshots.begin())
			snapshot.state = std::prev(next)->second.state;
		else
			snapshot.state = currentState;

		return snapshots.emplace(frame, std::move(snapshot)).first->second;
	}

	void SimulateFrame(int frame, bool debug)
	{
		Snapshot& currentSnapshot = GetSnapshot(frame);

		gameLogic->Synchronize(currentSnapshot.state);

		GameStateBlob stateToSimulate;

		gameLogic->SimulateFrame(stateToSimulate, currentSnapshot.events, currentSnapshot.inputs);

		Snapshot& predictedSnapshot = GetSnapshot(frame + 1);
		predictedSnapshot.frame = frame + 1;
		predictedSnapshot.state = stateToSimulate;
		predictedSnapshot.stateConfirmed = false;
	}

	void RemoveYetConfirmedSnapshots()
	{
		for (auto it = snapshots.begin(); it != snapshots.end(); ) {
			if (it->first < lastConfirmedFrame) {
				it = snapshots.erase(it);
			}
			else {
				++it;
			}
		}
	}


};

#endif // CLIENT_NETCODE_H