#pragma once
#include "ecs/Deltas/ecs_iecs_delta_handler.hpp"
#include "ecs/ecs_common.hpp"
#include "GameState.hpp"
#include "Deltas.hpp"
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>

class GamePositionsDeltaHandler : public IDeltaHandler {
public:
	void Apply(const DeltaStateBlob& delta, GameStateBlob& currentState) override
	{
		GamePositionsDelta gpd = *reinterpret_cast<const GamePositionsDelta*>(delta.data);
		AsteroidShooterGameState* gs = reinterpret_cast<AsteroidShooterGameState*>(currentState.data);

		for (int i = 0; i < NUM_PLAYERS; i++)
		{
			gs->posX[i] = gpd.posX[i];
			gs->posY[i] = gpd.posY[i];
			gs->rot[i] = gpd.rot[i];
			gs->dashTicks[i] = gpd.dashTicks[i];
			gs->dashCooldown[i] = gpd.dashCooldown[i];
			gs->shieldTicks[i] = gpd.shieldTicks[i];
			gs->shieldCooldown[i] = gpd.shieldCooldown[i];
			gs->health[i] = gpd.health[i];
			gs->velX[i] = gpd.velX[i];
			gs->velY[i] = gpd.velY[i];
			gs->angularVel[i] = gpd.angularVel[i];
		}
		gs->startCountdownTicks = gpd.startCountdownTicks;
		gs->startWaitingForPlayers = gpd.startWaitingForPlayers;
	}
	void Check(const GameStateBlob& prevState,
		const GameStateBlob& currentState,
		std::vector<DeltaStateBlob>& outDeltas) override
	{
		// Always send positions every tick so interpolation always has
		// prev and curr data, even when players are stationary.
		AsteroidShooterGameState currGS = *reinterpret_cast<const AsteroidShooterGameState*>(currentState.data);
		GamePositionsDelta gpd;

		for (int i = 0; i < NUM_PLAYERS; i++)
		{
			gpd.posX[i] = currGS.posX[i];
			gpd.posY[i] = currGS.posY[i];
			gpd.rot[i] = currGS.rot[i];
			gpd.dashTicks[i] = static_cast<uint16_t>(currGS.dashTicks[i]);
			gpd.dashCooldown[i] = static_cast<uint16_t>(currGS.dashCooldown[i]);
			gpd.shieldTicks[i] = static_cast<uint16_t>(currGS.shieldTicks[i]);
			gpd.shieldCooldown[i] = static_cast<uint16_t>(currGS.shieldCooldown[i]);
			gpd.health[i] = static_cast<uint8_t>(currGS.health[i]);
			gpd.velX[i] = currGS.velX[i];
			gpd.velY[i] = currGS.velY[i];
			gpd.angularVel[i] = currGS.angularVel[i];
		}
		gpd.startCountdownTicks = currGS.startCountdownTicks;
		gpd.startWaitingForPlayers = currGS.startWaitingForPlayers;

		DeltaStateBlob deltaBlob;
		deltaBlob.delta_type = DELTA_GAME_POSITIONS;
		std::memcpy(deltaBlob.data, &gpd, sizeof(GamePositionsDelta));
		deltaBlob.len = sizeof(GamePositionsDelta);
		outDeltas.push_back(deltaBlob);
	}

	bool Compare(const DeltaStateBlob& delta,
		const GameStateBlob& currentState) override
	{
		GamePositionsDelta gpd = *reinterpret_cast<const GamePositionsDelta*>(delta.data);
		AsteroidShooterGameState gs = *reinterpret_cast<const AsteroidShooterGameState*>(currentState.data);

		return FindMismatch(gpd, gs, nullptr);
	}

	// Re-simulate only when the LOCAL ship is off by more than float noise, or a shared field (countdown) differs. Other
	// players' ships are drawn at server time (AsteroidShooterGameRenderer::Interpolate) and nothing in the client's
	// simulation reads them (bullets spawn from server events at the event's position; collisions run on the server), so
	// re-running the predicted frames for them only cost CPU: that was most of the reconciliations, since their inputs
	// arrive a round trip late. The deltas still go into the confirmed snapshot, which stays the server's truth; the
	// predicted frames after it keep their small error until the next delta compares them (and re-simulates if it grew).
	// Health doesn't ask for it either: no predicted movement depends on it and it's drawn from the confirmed state.
	static constexpr float kPosTolerance = 1e-3f;      // world units
	static constexpr float kRotTolerance = 1e-2f;      // degrees
	static constexpr float kVelTolerance = 1e-4f;      // world units per tick
	static constexpr float kAngVelTolerance = 1e-3f;   // degrees per tick

	bool NeedsResimulation(const DeltaStateBlob& delta, const GameStateBlob& predictedState, int localPlayerId) override
	{
		const GamePositionsDelta& gpd = *reinterpret_cast<const GamePositionsDelta*>(delta.data);
		const AsteroidShooterGameState& gs = *reinterpret_cast<const AsteroidShooterGameState*>(predictedState.data);

		if (gs.startCountdownTicks != gpd.startCountdownTicks || gs.startWaitingForPlayers != gpd.startWaitingForPlayers)
			return true;

		// Unknown local player (spectator, offline): keep the exact rule.
		if (localPlayerId < 0 || localPlayerId >= NUM_PLAYERS)
			return !FindMismatch(gpd, gs, nullptr);

		const int i = localPlayerId;
		auto off = [](float a, float b, float tol) { return !(std::fabs(a - b) <= tol); };   // NaN counts as off
		return off(gs.posX[i], gpd.posX[i], kPosTolerance)
			|| off(gs.posY[i], gpd.posY[i], kPosTolerance)
			|| off(std::remainder(gs.rot[i] - gpd.rot[i], 360.0f), 0.0f, kRotTolerance)
			|| off(gs.velX[i], gpd.velX[i], kVelTolerance)
			|| off(gs.velY[i], gpd.velY[i], kVelTolerance)
			|| off(gs.angularVel[i], gpd.angularVel[i], kAngVelTolerance)
			|| gs.dashTicks[i] != gpd.dashTicks[i]
			|| gs.dashCooldown[i] != gpd.dashCooldown[i]
			|| gs.shieldTicks[i] != gpd.shieldTicks[i]
			|| gs.shieldCooldown[i] != gpd.shieldCooldown[i];
	}

	// First field where the predicted state differs from the server's, described into *what (if given): field, player,
	// both values and, for floats, how many ULP apart. Used by Compare and by the reconciliation diagnostic.
	static bool FindMismatch(const GamePositionsDelta& gpd, const AsteroidShooterGameState& gs, std::string* what)
	{
		auto describeF = [&](const char* field, int i, float predicted, float server) {
			if (!what) return;
			int32_t a, b;
			std::memcpy(&a, &predicted, 4);
			std::memcpy(&b, &server, 4);
			const long long ulp = static_cast<long long>(a) - static_cast<long long>(b);
			*what = std::string(field) + "[" + std::to_string(i) + "] predicted " + FloatText(predicted) + " server "
				+ FloatText(server) + " (" + std::to_string(ulp < 0 ? -ulp : ulp) + " ULP)";
		};
		auto describeI = [&](const char* field, int i, long long predicted, long long server) {
			if (!what) return;
			*what = std::string(field) + (i >= 0 ? "[" + std::to_string(i) + "]" : std::string()) + " predicted "
				+ std::to_string(predicted) + " server " + std::to_string(server);
		};

		for (int i = 0; i < NUM_PLAYERS; i++)
		{
			if (gs.posX[i] != gpd.posX[i]) { describeF("posX", i, gs.posX[i], gpd.posX[i]); return false; }
			if (gs.posY[i] != gpd.posY[i]) { describeF("posY", i, gs.posY[i], gpd.posY[i]); return false; }
			if (gs.rot[i] != gpd.rot[i]) { describeF("rot", i, gs.rot[i], gpd.rot[i]); return false; }
			if (gs.velX[i] != gpd.velX[i]) { describeF("velX", i, gs.velX[i], gpd.velX[i]); return false; }
			if (gs.velY[i] != gpd.velY[i]) { describeF("velY", i, gs.velY[i], gpd.velY[i]); return false; }
			if (gs.angularVel[i] != gpd.angularVel[i]) { describeF("angularVel", i, gs.angularVel[i], gpd.angularVel[i]); return false; }
			if (gs.dashTicks[i] != gpd.dashTicks[i]) { describeI("dashTicks", i, gs.dashTicks[i], gpd.dashTicks[i]); return false; }
			if (gs.dashCooldown[i] != gpd.dashCooldown[i]) { describeI("dashCooldown", i, gs.dashCooldown[i], gpd.dashCooldown[i]); return false; }
			if (gs.shieldTicks[i] != gpd.shieldTicks[i]) { describeI("shieldTicks", i, gs.shieldTicks[i], gpd.shieldTicks[i]); return false; }
			if (gs.shieldCooldown[i] != gpd.shieldCooldown[i]) { describeI("shieldCooldown", i, gs.shieldCooldown[i], gpd.shieldCooldown[i]); return false; }
			if (gs.health[i] != gpd.health[i]) { describeI("health", i, gs.health[i], gpd.health[i]); return false; }
		}
		if (gs.startCountdownTicks != gpd.startCountdownTicks) { describeI("startCountdownTicks", -1, gs.startCountdownTicks, gpd.startCountdownTicks); return false; }
		if (gs.startWaitingForPlayers != gpd.startWaitingForPlayers) { describeI("startWaitingForPlayers", -1, gs.startWaitingForPlayers, gpd.startWaitingForPlayers); return false; }

		return true;
	}

	std::string DescribeMismatch(const DeltaStateBlob& delta, const GameStateBlob& currentState) const override
	{
		GamePositionsDelta gpd = *reinterpret_cast<const GamePositionsDelta*>(delta.data);
		AsteroidShooterGameState gs = *reinterpret_cast<const AsteroidShooterGameState*>(currentState.data);
		std::string what;
		FindMismatch(gpd, gs, &what);
		return what;
	}

private:
	static std::string FloatText(float v)
	{
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%.9g", v);
		return buf;
	}

};

// Walls/tiles aren't predicted (ArenaSystem is server-only): this delta is the client's only source of truth. Wire format
// (deltaBlob.len bytes): byte 0 = mode; mode 0 = full WallStateDelta at data+1; mode 1 = byte 1 count N, N x WallEdgeChange at
// data+2. Most ticks send a tiny sparse list or nothing; full keyframes go out periodically or on overflow, as defence in depth.
class WallStateDeltaHandler : public IDeltaHandler {
	static constexpr int kFullSnapshotIntervalTicks = 90; // ~3s at 30 TPS
	int ticksSinceFullSnapshot = kFullSnapshotIntervalTicks; // force one on the first Check()

	static void WriteFullSnapshot(DeltaStateBlob& deltaBlob, const AsteroidShooterGameState* gs)
	{
		WallStateDelta wsd;
		std::memcpy(wsd.tilesActive, gs->tilesActive, sizeof(wsd.tilesActive));
		std::memcpy(wsd.tilesWarning, gs->tilesWarning, sizeof(wsd.tilesWarning));
		std::memcpy(wsd.hWalls, gs->hWalls, sizeof(wsd.hWalls));
		std::memcpy(wsd.vWalls, gs->vWalls, sizeof(wsd.vWalls));
		std::memcpy(wsd.cWalls, gs->cWalls, sizeof(wsd.cWalls));
		std::memcpy(wsd.hWallsWarning, gs->hWallsWarning, sizeof(wsd.hWallsWarning));
		std::memcpy(wsd.vWallsWarning, gs->vWallsWarning, sizeof(wsd.vWallsWarning));
		std::memcpy(wsd.cWallsWarning, gs->cWallsWarning, sizeof(wsd.cWallsWarning));

		deltaBlob.data[0] = 0;
		std::memcpy(deltaBlob.data + 1, &wsd, sizeof(WallStateDelta));
		deltaBlob.len = 1 + (int)sizeof(WallStateDelta);
	}

public:
	void Apply(const DeltaStateBlob& delta, GameStateBlob& currentState) override
	{
		AsteroidShooterGameState* gs = reinterpret_cast<AsteroidShooterGameState*>(currentState.data);
		if (delta.len < 1) return;

		if (delta.data[0] == 0)
		{
			if ((size_t)delta.len < 1 + sizeof(WallStateDelta)) return; // malformed, ignore
			const WallStateDelta* wsd = reinterpret_cast<const WallStateDelta*>(delta.data + 1);
			std::memcpy(gs->tilesActive, wsd->tilesActive, sizeof(gs->tilesActive));
			std::memcpy(gs->tilesWarning, wsd->tilesWarning, sizeof(gs->tilesWarning));
			std::memcpy(gs->hWalls, wsd->hWalls, sizeof(gs->hWalls));
			std::memcpy(gs->vWalls, wsd->vWalls, sizeof(gs->vWalls));
			std::memcpy(gs->cWalls, wsd->cWalls, sizeof(gs->cWalls));
			std::memcpy(gs->hWallsWarning, wsd->hWallsWarning, sizeof(gs->hWallsWarning));
			std::memcpy(gs->vWallsWarning, wsd->vWallsWarning, sizeof(gs->vWallsWarning));
			std::memcpy(gs->cWallsWarning, wsd->cWallsWarning, sizeof(gs->cWallsWarning));
			return;
		}

		if (delta.len < 2) return;
		uint8_t count = delta.data[1];
		size_t needed = 2 + (size_t)count * sizeof(WallEdgeChange);
		if ((size_t)delta.len < needed) return; // malformed, ignore

		const WallEdgeChange* changes = reinterpret_cast<const WallEdgeChange*>(delta.data + 2);
		for (uint8_t i = 0; i < count; i++)
		{
			const WallEdgeChange& c = changes[i];
			switch (c.kind)
			{
			case WallEdgeKind::Tile:
				gs->tilesActive[c.x][c.y] = c.enabled;
				gs->tilesWarning[c.x][c.y] = c.warning != 0;
				break;
			case WallEdgeKind::HWall:
				gs->hWalls[c.x][c.y] = c.enabled;
				gs->hWallsWarning[c.x][c.y] = c.warning;
				break;
			case WallEdgeKind::VWall:
				gs->vWalls[c.x][c.y] = c.enabled;
				gs->vWallsWarning[c.x][c.y] = c.warning;
				break;
			case WallEdgeKind::CWall:
				gs->cWalls[c.x][c.y][c.z] = c.enabled;
				gs->cWallsWarning[c.x][c.y][c.z] = c.warning;
				break;
			}
		}
	}

	void Check(const GameStateBlob& prevState,
		const GameStateBlob& currentState,
		std::vector<DeltaStateBlob>& outDeltas) override
	{
		const AsteroidShooterGameState* prevGS = reinterpret_cast<const AsteroidShooterGameState*>(prevState.data);
		const AsteroidShooterGameState* currGS = reinterpret_cast<const AsteroidShooterGameState*>(currentState.data);

		ticksSinceFullSnapshot++;
		if (ticksSinceFullSnapshot >= kFullSnapshotIntervalTicks)
		{
			ticksSinceFullSnapshot = 0;
			DeltaStateBlob deltaBlob;
			deltaBlob.delta_type = DELTA_WALL_STATE;
			WriteFullSnapshot(deltaBlob, currGS);
			outDeltas.push_back(deltaBlob);
			return;
		}

		WallEdgeChange changes[WALL_DELTA_MAX_SPARSE_CHANGES];
		int changeCount = 0;
		bool overflowed = false;

		auto note = [&](WallEdgeKind kind, int x, int y, int z, bool enabled, uint16_t warning)
		{
			if (changeCount >= WALL_DELTA_MAX_SPARSE_CHANGES) { overflowed = true; return; }
			changes[changeCount++] = { kind, (uint8_t)x, (uint8_t)y, (uint8_t)z, enabled, warning };
		};

		for (int x = 0; x < MAP_SIZE; x++)
			for (int y = 0; y < MAP_SIZE; y++)
				if (prevGS->tilesActive[x][y] != currGS->tilesActive[x][y] ||
					prevGS->tilesWarning[x][y] != currGS->tilesWarning[x][y])
					note(WallEdgeKind::Tile, x, y, 0, currGS->tilesActive[x][y], currGS->tilesWarning[x][y]);

		for (int x = 0; x < 2 * MAP_SIZE + 1; x++)
			for (int y = 0; y < 2 * MAP_SIZE; y++)
				if (prevGS->hWalls[x][y] != currGS->hWalls[x][y] ||
					prevGS->hWallsWarning[x][y] != currGS->hWallsWarning[x][y])
					note(WallEdgeKind::HWall, x, y, 0, currGS->hWalls[x][y], currGS->hWallsWarning[x][y]);

		for (int x = 0; x < 2 * MAP_SIZE; x++)
			for (int y = 0; y < 2 * MAP_SIZE + 1; y++)
				if (prevGS->vWalls[x][y] != currGS->vWalls[x][y] ||
					prevGS->vWallsWarning[x][y] != currGS->vWallsWarning[x][y])
					note(WallEdgeKind::VWall, x, y, 0, currGS->vWalls[x][y], currGS->vWallsWarning[x][y]);

		for (int x = 0; x < MAP_SIZE; x++)
			for (int y = 0; y < MAP_SIZE; y++)
				for (int z = 0; z < 4; z++)
					if (prevGS->cWalls[x][y][z] != currGS->cWalls[x][y][z] ||
						prevGS->cWallsWarning[x][y][z] != currGS->cWallsWarning[x][y][z])
						note(WallEdgeKind::CWall, x, y, z, currGS->cWalls[x][y][z], currGS->cWallsWarning[x][y][z]);

		DeltaStateBlob deltaBlob;
		deltaBlob.delta_type = DELTA_WALL_STATE;

		if (overflowed)
		{
			// More edges changed than the sparse budget covers (e.g. a dying tile dragging its border walls):
			// a full snapshot is simpler and safer than growing the sparse list.
			WriteFullSnapshot(deltaBlob, currGS);
			ticksSinceFullSnapshot = 0;
			outDeltas.push_back(deltaBlob);
		}
		else if (changeCount > 0)
		{
			deltaBlob.data[0] = 1;
			deltaBlob.data[1] = (uint8_t)changeCount;
			std::memcpy(deltaBlob.data + 2, changes, changeCount * sizeof(WallEdgeChange));
			deltaBlob.len = 2 + (int)(changeCount * sizeof(WallEdgeChange));
			outDeltas.push_back(deltaBlob);
		}
		// else: nothing changed — the common case — send nothing this tick.
	}

	bool Compare(const DeltaStateBlob& delta,
		const GameStateBlob& currentState) override
	{
		const AsteroidShooterGameState* gs = reinterpret_cast<const AsteroidShooterGameState*>(currentState.data);
		if (delta.len < 1) return true; // malformed: don't force a correction over garbage

		if (delta.data[0] == 0)
		{
			if ((size_t)delta.len < 1 + sizeof(WallStateDelta)) return true;
			const WallStateDelta* wsd = reinterpret_cast<const WallStateDelta*>(delta.data + 1);

			if (std::memcmp(wsd->tilesActive, gs->tilesActive, sizeof(wsd->tilesActive)) != 0) return false;
			if (std::memcmp(wsd->tilesWarning, gs->tilesWarning, sizeof(wsd->tilesWarning)) != 0) return false;
			if (std::memcmp(wsd->hWalls, gs->hWalls, sizeof(wsd->hWalls)) != 0) return false;
			if (std::memcmp(wsd->vWalls, gs->vWalls, sizeof(wsd->vWalls)) != 0) return false;
			if (std::memcmp(wsd->cWalls, gs->cWalls, sizeof(wsd->cWalls)) != 0) return false;
			if (std::memcmp(wsd->hWallsWarning, gs->hWallsWarning, sizeof(wsd->hWallsWarning)) != 0) return false;
			if (std::memcmp(wsd->vWallsWarning, gs->vWallsWarning, sizeof(wsd->vWallsWarning)) != 0) return false;
			if (std::memcmp(wsd->cWallsWarning, gs->cWallsWarning, sizeof(wsd->cWallsWarning)) != 0) return false;
			return true;
		}

		if (delta.len < 2) return true;
		uint8_t count = delta.data[1];
		size_t needed = 2 + (size_t)count * sizeof(WallEdgeChange);
		if ((size_t)delta.len < needed) return true;

		// Sparse: only listed edges are checked. Unlisted ones weren't touched this tick, so the client's
		// already-synced copy is trusted — the whole point of a diff.
		const WallEdgeChange* changes = reinterpret_cast<const WallEdgeChange*>(delta.data + 2);
		for (uint8_t i = 0; i < count; i++)
		{
			const WallEdgeChange& c = changes[i];
			switch (c.kind)
			{
			case WallEdgeKind::Tile:
				if (gs->tilesActive[c.x][c.y] != c.enabled || gs->tilesWarning[c.x][c.y] != (c.warning != 0)) return false;
				break;
			case WallEdgeKind::HWall:
				if (gs->hWalls[c.x][c.y] != c.enabled || gs->hWallsWarning[c.x][c.y] != c.warning) return false;
				break;
			case WallEdgeKind::VWall:
				if (gs->vWalls[c.x][c.y] != c.enabled || gs->vWallsWarning[c.x][c.y] != c.warning) return false;
				break;
			case WallEdgeKind::CWall:
				if (gs->cWalls[c.x][c.y][c.z] != c.enabled || gs->cWallsWarning[c.x][c.y][c.z] != c.warning) return false;
				break;
			}
		}
		return true;
	}
};