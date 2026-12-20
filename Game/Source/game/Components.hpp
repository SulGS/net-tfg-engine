#ifndef COMPONENTS_ASTEROIDS
#define COMPONENTS_ASTEROIDS

#include "ecs/ecs_common.hpp"
#include "OpenAL/AudioComponents.hpp"
#include "GameState.hpp"
#include <unordered_set>

enum class CellCardinalDirection {
	None,
	Up,
	Right,
	Down,
	Left
};

inline CellCardinalDirection OppositeDirection(CellCardinalDirection dir)
{
	switch (dir)
	{
	case CellCardinalDirection::Left:  return CellCardinalDirection::Right;
	case CellCardinalDirection::Right: return CellCardinalDirection::Left;
	case CellCardinalDirection::Down:  return CellCardinalDirection::Up;
	case CellCardinalDirection::Up:    return CellCardinalDirection::Down;
	default: return CellCardinalDirection::None;
	}
}

// Returns the neighbouring cell id sharing an edge with `cellId` in `dir`,
// or -1 if that neighbour would fall outside the MAP_SIZE x MAP_SIZE grid.
inline int NeighborCellId(int cellId, CellCardinalDirection dir)
{
	int cx = cellId / MAP_SIZE;
	int cy = cellId % MAP_SIZE;

	int nx = cx, ny = cy;
	switch (dir)
	{
	case CellCardinalDirection::Left:  nx = cx - 1; break;
	case CellCardinalDirection::Right: nx = cx + 1; break;
	case CellCardinalDirection::Down:  ny = cy - 1; break;
	case CellCardinalDirection::Up:    ny = cy + 1; break;
	default: break;
	}

	if (nx < 0 || nx >= MAP_SIZE || ny < 0 || ny >= MAP_SIZE)
		return -1;

	return nx * MAP_SIZE + ny;
}

// Every cell side is two independent half-walls, one per subtile it borders: `half` 0 = lower/left half, 1 = upper/right
// half (Down/Up sides split along X, Left/Right sides along Y). Returns that half's slot in the hWalls/vWalls-shaped
// arrays (state enabled flags, warning codes, ArenaSystem's working maps). Both cells sharing the edge name the same
// slot: Up of (cx,cy) half h == Down of (cx,cy+1) half h, Right of (cx,cy) half h == Left of (cx+1,cy) half h.
template <typename T>
inline T& EdgeWallSlot(T (*hWalls)[2 * MAP_SIZE], T (*vWalls)[2 * MAP_SIZE + 1],
	int cellId, CellCardinalDirection dir, int half)
{
	const int cx = cellId / MAP_SIZE;
	const int cy = cellId % MAP_SIZE;
	switch (dir)
	{
	case CellCardinalDirection::Down:  return vWalls[2 * cx + half][2 * cy];
	case CellCardinalDirection::Up:    return vWalls[2 * cx + half][2 * cy + 2];
	case CellCardinalDirection::Left:  return hWalls[2 * cx][2 * cy + half];
	case CellCardinalDirection::Right:
	default:                           return hWalls[2 * cx + 2][2 * cy + half];
	}
}

// Spoke index in cWalls[cx][cy][...]: 0=Down, 1=Up, 2=Left, 3=Right.
inline int SpokeIndex(CellCardinalDirection dir)
{
	switch (dir)
	{
	case CellCardinalDirection::Down:  return 0;
	case CellCardinalDirection::Up:    return 1;
	case CellCardinalDirection::Left:  return 2;
	case CellCardinalDirection::Right: return 3;
	default:                           return 0;
	}
}

// A shared interior edge is ONE LaserWallID entity per half, owned by whichever of its two cells was visited first, so
// classification must check BOTH cells: both alive -> Interior (random toggling); one alive -> SoleBorder (forced solid,
// protects the survivor from the void); none alive (or a map-edge wall whose cell died) -> Dead (off, hidden, no collider).
enum class WallEdgeState { Interior, SoleBorder, Dead };

inline WallEdgeState ClassifyWallEdge(int cellId, CellCardinalDirection dir,
	const std::unordered_set<int>& activeCellIds)
{
	bool selfActive = activeCellIds.count(cellId) > 0;
	int neighborId = NeighborCellId(cellId, dir);

	if (neighborId == -1)
		return selfActive ? WallEdgeState::SoleBorder : WallEdgeState::Dead;

	bool neighborActive = activeCellIds.count(neighborId) > 0;
	if (selfActive && neighborActive) return WallEdgeState::Interior;
	if (selfActive != neighborActive) return WallEdgeState::SoleBorder;
	return WallEdgeState::Dead;
}

struct CenterSpoke : public IComponent {
	// Marker component for walls that go from cell center to edge midpoint
};

// Singleton (one entity, both worlds): pre-match freeze countdown (see MatchStartSystem). Synced via
// AsteroidShooterGameState::startCountdownTicks (piggybacked on GamePositionsDelta, sent every tick) so client
// prediction blocks input in lockstep with the server.
//
// The countdown only starts once the server has every player's level loaded (waitingForPlayers, released by
// AsteroidShooterGame::OnAllPlayersReady); until then the match is frozen and the HUD says it waits for the others.
class MatchStartTimer : public IComponent {
public:
	int ticksRemaining;
	bool waitingForPlayers;
	MatchStartTimer() : ticksRemaining(0), waitingForPlayers(false) {}
	MatchStartTimer(int t, bool waiting = true) : ticksRemaining(t), waitingForPlayers(waiting) {}
};

// Laser walls: each half of a shared edge is ONE entity, stored from one of its
// two bordering cells' point of view (see ClassifyWallEdge above for why both
// sides still matter); border walls start enabled, interior ones disabled.
struct WallDef
{
	int                   cellX, cellY;
	CellCardinalDirection dir;
	glm::vec3             pos;
	glm::vec3             rot;
	bool                  onBorder;
	int                   half = 0;   // see EdgeWallSlot
};

class LaserWallID : public IComponent {
public:
	int cellId;
	CellCardinalDirection dir;
	// Which half of the cell side (EdgeWallSlot); always 0 for spokes.
	int half = 0;
	float timer;
	bool enabled;
	bool warning;
	// Server: state frame this off wall turns on in while warning (-1 = none/unknown); ArenaSystem folds it and `warning`
	// into warnCode. warnCode is what goes on the wire (EncodeWallWarning); clients copy it verbatim so the prediction
	// round-trip through ECSWorld_To_GameState writes back exactly what the server sent.
	int onFrame = -1;
	uint16_t warnCode = 0;
	LaserWallID() : cellId(-1), dir(CellCardinalDirection::None), enabled(true), timer(0.0f), warning(false) {}
	LaserWallID(int c, CellCardinalDirection d, int h = 0) : cellId(c), dir(d), half(h), enabled(true), timer(0.0f), warning(false) {}
};

// Render-only animation state of a laser wall/spoke mesh (never synced/predicted). LaserWallRenderSystem eases it
// toward the replicated LaserWallID so walls power up/down and stutter instead of popping — see laser_wall.frag.
class LaserWallVisual : public IComponent {
public:
	float power = 0.0f;     // 0 = off, 1 = fully energised beam
	float warning = 0.0f;   // 0..1 blend towards the amber "about to energise" look
	float warnTime = 0.0f;  // seconds spent in the current warning window
	float flash = 0.0f;     // 1 the instant the beam energises, decays to 0
	bool  wasSolid = false;
	float seed = 0.0f;      // = the material's uSeed: the beam's lights (PointLightGroupComponent) stutter in step
};

class PillarID : public IComponent {
public:
	std::vector<int> cellsIsIn; // List of cell IDs this pillar is part of (max 4)
	PillarID() {}
	void addCell(int cellId) {
		if (cellsIsIn.size() < 4) {
			cellsIsIn.push_back(cellId);
		}
	}
};

class TileID : public IComponent {
public:
	int id;
	bool warning = false;
	bool active = true;
	float warningFallAccum = 0.0f; // renderer-only: accumulates fall distance during warning
	TileID() : id(0), warning(false), active(true), warningFallAccum(0.0f) {}
	TileID(int id) : id(id), warning(false), active(true), warningFallAccum(0.0f) {}
};

class ThrusterOwner : public IComponent {
public:
	int shipEntity;
	bool isLeftEngine;
	bool isSmoke = false;
	ThrusterOwner() : shipEntity(-1), isSmoke(false), isLeftEngine(false) {}
	ThrusterOwner(int se, bool isSm, bool isLeftE) : shipEntity(se), isSmoke(isSm), isLeftEngine(isLeftE) {}
};

// Muzzle offset (along heading) shared by the charge-up orb (ChargingBulletRenderSystem) and the bullet spawn
// (InputServerSystem), so the bolt continues exactly from where the orb was, not from the ship's center.
inline constexpr float SHIP_MUZZLE_OFFSET = 2.0f;

// ---- Abilities (InputSystem simulates them on client and server alike; all in ticks) ----
// Each one is "active" while its *Ticks counter runs, and its cooldown only starts counting down once it has ended
// (expired, or for the shield also broken by a bullet: see BulletCollidesHandler).
//
// Propulsion: an impulse to DASH_PEAK_SPEED along the heading the moment it fires, then the speed decays over DASH_TICKS
// along an ease-out curve down to the ship's normal top speed, arriving with zero slope so the end of the dash can't
// be felt (DashSpeed below). ~48 units in all. DASH_PEAK_SPEED must stay below the narrowest thing the ship could skip
// in one tick, a wall (4 thick) plus the ship's collider (1.8 half-extent): 7.6 per tick.
inline constexpr int   DASH_TICKS = 4;
inline constexpr int   DASH_COOLDOWN_TICKS = 10 * TICKS_PER_SECOND;
inline constexpr float DASH_PEAK_SPEED = 6.5f;
inline constexpr float DASH_STEER = 0.2f;   // per tick, how far the dash's direction turns towards the current heading

// How much of the dash is left with `ticksLeft` ticks of it remaining (DASH_TICKS on the tick it fires, 1 on its last):
// 1 .. 0, quadratic, so it sheds most of the speed early and settles gently (zero slope at the end).
inline float DashStrength(int ticksLeft)
{
	const float r = static_cast<float>(ticksLeft - 1) / static_cast<float>(DASH_TICKS - 1);
	return r * r;
}

// Dash speed: from DASH_PEAK_SPEED down to `cruiseSpeed` (the normal top speed) along DashStrength.
inline float DashSpeed(int ticksLeft, float cruiseSpeed)
{
	return cruiseSpeed + (DASH_PEAK_SPEED - cruiseSpeed) * DashStrength(ticksLeft);
}
// Laser shield: absorbs one bullet hit, then breaks. Walls and the void still kill through it.
inline constexpr int   SHIELD_TICKS = 5 * TICKS_PER_SECOND;
inline constexpr int   SHIELD_COOLDOWN_TICKS = 30 * TICKS_PER_SECOND;

// Bullet hits a ship takes before it's destroyed. Walls and the void still kill at once, whatever is left.
inline constexpr int SHIP_MAX_HEALTH = 3;
inline constexpr int SHIP_SMOKE_HEALTH = 2;   // smokes with this many hits left or fewer (ShipDamageRenderSystem)
inline constexpr int SHIP_FIRE_HEALTH = 1;    // and burns with this many

class SpaceShip : public IComponent {
public:
	int health;
	bool isShooting;
	bool isMovingForward;
	int shipInclination;
	float velX;
	float velY;
	float angularVel;

	int remainingShootFrames;
	int shootCooldown; // frames until can shoot again
	bool isAlive;

	int shipZRotation;

	int dashTicks = 0;        // > 0 while the propulsion burst lasts
	int dashCooldown = 0;     // ticks until it can be used again (counts once the burst ends)
	int shieldTicks = 0;      // > 0 while the shield is up
	int shieldCooldown = 0;   // ticks until it can be raised again (counts once it's down)

	SpaceShip() : health(SHIP_MAX_HEALTH), isShooting(false), remainingShootFrames(0), shootCooldown(0), isAlive(true), isMovingForward(false), shipInclination(0), shipZRotation(0), velX(0.0f), velY(0.0f), angularVel(0.0f) {}
	SpaceShip(int h, int rsf, int cd, bool al) : health(h), isShooting(false), remainingShootFrames(rsf), shootCooldown(cd), isAlive(al), isMovingForward(false), shipInclination(0), shipZRotation(0), velX(0.0f), velY(0.0f), angularVel(0.0f) {}
};

// Tracks which player a dead local player is currently spectating.
// Only present on the local player's entity (renderer side).
class SpectatorState : public IComponent {
public:
	int watchedPlayerId;
	bool prevLeftHeld;   // edge-detection for left arrow
	bool prevRightHeld;  // edge-detection for right arrow

	SpectatorState() : watchedPlayerId(0), prevLeftHeld(false), prevRightHeld(false) {}
};

class ECSBullet : public IComponent {
public:
	int id;
	float velX;
	float velY;
	int ownerId;    // Which player shot it
	int lifetime;   // Frames remaining (for cleanup)

	ECSBullet() : id(-1), velX(0), velY(0), ownerId(-1), lifetime(0) {}
	ECSBullet(int i, float vx, float vy, int oid, int lt) : id(i), velX(vx), velY(vy), ownerId(oid), lifetime(lt) {}
};

// Render-only state of a bullet's mesh (never synced or predicted): its age
// drives the spawn flash / ramp-in in laser_bolt.frag. See BulletRenderSystem.
class BulletVisual : public IComponent {
public:
	float age = 0.0f; // seconds since the bullet's mesh appeared
};

// Render-only: the laser shield bubble of one ship (laser_shield.frag), driven by ShieldRenderSystem from the replicated
// SpaceShip::shieldTicks. Outlives the shield by a moment so it can collapse or shatter instead of popping.
class ShieldEffect : public IComponent {
public:
	int playerId = -1;
	float power = 0.0f;      // 0..1 spin-up when raised
	float fadeOut = -1.0f;   // < 0 while up; then seconds since it went down
	bool broken = false;     // went down to a bullet (shatters) rather than expiring (fades)
	int lastTicks = 0;       // shieldTicks seen last frame, to tell a break from an expiry
	ShieldEffect() {}
	ShieldEffect(int pid) : playerId(pid) {}
};

// Render-only: smoke or fire emitter of a damaged ship, switched on and off by ShipDamageRenderSystem.
class ShipDamageEmitter : public IComponent {
public:
	int playerId = -1;
	bool isFire = false;
	ShipDamageEmitter() {}
	ShipDamageEmitter(int pid, bool fire) : playerId(pid), isFire(fire) {}
};

// Render-only tag + state for the HUD icons of the local player's abilities (AbilityHudSystem).
class AbilityHudIcon : public IComponent {
public:
	int ability = 0;      // 0 = propulsion, 1 = shield
	int part = 0;         // 0 = dimmed base icon, 1 = recharge fill, 2 = key label, 3 = seconds left
	float readyPulse = 0.0f;
	bool wasReady = true;
	AbilityHudIcon() {}
	AbilityHudIcon(int a, int p) : ability(a), part(p) {}
};

class ChargingShootEffect : public IComponent {
public:
	int entity;
	ChargingShootEffect() : entity(0) {}
};

class DestroyTimer : public IComponent {
public:
	float secondsRemaining; // render-side real time (not frames: same lifetime at any frame rate)
	DestroyTimer() : secondsRemaining(0.0f) {}
	DestroyTimer(float s) : secondsRemaining(s) {}
};

// How long the camera stays on the local ship's explosion after it dies, before spectating (or the winner zoom).
inline constexpr float DEATH_CAM_SECONDS = 3.0f;

// Renderer-only death bookkeeping, per ship. Maintained by OnDeathRenderSystem.
class JustDeathChecker : public IComponent {
public:
	bool notExecuted;            // true until this death has been handled (explosion spawned)
	float secondsSinceDeath;     // 0 while alive
	glm::vec3 deathPosition;     // where the ship exploded (valid once notExecuted is false)
	JustDeathChecker() : notExecuted(true), secondsSinceDeath(0.0f), deathPosition(0.0f) {}

	// Still showing the explosion: the death hasn't been handled yet (this very frame) or happened < DEATH_CAM_SECONDS ago.
	bool InDeathCam() const { return notExecuted || secondsSinceDeath < DEATH_CAM_SECONDS; }
};

class ExplosionPlayerID : public IComponent {
public:
	int playerId; // Which player's explosion sound to play
	ExplosionPlayerID() : playerId(-1) {}
	ExplosionPlayerID(int pid) : playerId(pid) {}
};

// 3D sound falloff for the arena, in world units (tiles are 80 wide; the camera shows roughly 60 x 35 around its target,
// where the listener sits). Full volume within about a ship's length, still clearly audible at the screen edge, fading
// to silence a couple of tiles away. Linear model, see AudioSourceComponent.
inline constexpr float ARENA_SFX_REFERENCE_DISTANCE = 10.0f;
inline constexpr float ARENA_SFX_MAX_DISTANCE = 160.0f;
inline constexpr float ARENA_EXPLOSION_MAX_DISTANCE = 240.0f;   // a ship dying is worth hearing from further away

inline void ApplyArenaAttenuation(AudioSourceComponent& audio, float maxDistance = ARENA_SFX_MAX_DISTANCE)
{
	audio.referenceDistance = ARENA_SFX_REFERENCE_DISTANCE;
	audio.maxDistance = maxDistance;
	audio.rolloffFactor = 1.0f;
}

class ExitButtonChecker : public IComponent {
public:
	bool exitPressed;
	ExitButtonChecker() : exitPressed(false) {}
};

class ThrusterSound : public IComponent {
public:
	int shipEntity;
	// Smoothed engine drivers, 0..1 (speed can pass 1 during propulsion). Maintained by ThrustersSoundSystem.
	float throttle = 0.0f;
	float speedNorm = 0.0f;
	float aliveFade = 0.0f;   // ramps the whole engine in on spawn and out on death, no hard cut
	ThrusterSound() : shipEntity(-1) {}
	ThrusterSound(int se) : shipEntity(se) {}
};

// Tag: marks a mesh entity whose Material needs "uTime" refreshed every
// render frame (fluid.vert/water.frag/lava.frag animation). See
// RenderSystems/FluidAnimationSystem.hpp.
class FluidSurface : public IComponent {
public:
};

// Tag for the game's status label (health/"REMAINING"/"YOU DIED"/winner) so CreateQuery<UIElement, UIText>() in
// the render systems only matches it, and not other UIText such as the DebugOverlay label added by IECSGameRenderer::Init().
class GameStatusText : public IComponent {
public:
};

#endif // COMPONENTS_ASTEROIDS