#include <game/client/components/kinetix/avoid_freeze.h>
#include <game/client/components/kinetix/aled_prediction.h>
#include <game/client/components/kinetix/attack/block_zone.h>
#include <game/client/components/kinetix/attack/route_memory.h>

#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>

#include <game/mapitems.h>

#include <base/mem.h>
#include <base/time.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace
{
	vec2 InputAim(const CNetObj_PlayerInput &Input)
	{
		return vec2((float)Input.m_TargetX, (float)Input.m_TargetY);
	}

	void AimAt(CNetObj_PlayerInput &Input, vec2 Point, vec2 Position)
	{
		const vec2 Aim = Point - Position;
		Input.m_TargetX = (int)Aim.x;
		Input.m_TargetY = (int)Aim.y;
		if(!Input.m_TargetX && !Input.m_TargetY)
			Input.m_TargetY = -1;
	}

	bool FreezeTile(int Tile)
	{
		return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
	}

	bool FreezeAt(const CGameWorld &World, int Team, int Index)
	{
		const auto *pCollision = World.Collision();
		if(FreezeTile(pCollision->GetTileIndex(Index)) || FreezeTile(pCollision->GetFrontTileIndex(Index)))
			return true;
		if(!FreezeTile(pCollision->GetSwitchType(Index)))
			return false;
		const int Number = pCollision->GetSwitchNumber(Index);
		const auto &vSwitchers = World.m_Core.m_vSwitchers;
		return in_range(Team, NUM_DDRACE_TEAMS - 1) && (Number == 0 ||
			(Number > 0 && (size_t)Number < vSwitchers.size() && vSwitchers[Number].m_aStatus[Team]));
	}

	// A tee can stand still at the last safe pixel. Make room only if a
	// collidable player is actually closing in, lining up a hammer or pulling
	// towards this specific edge. Never back away into the opposite wall.
	int RetreatDirection(const CGameWorld &Source, int Id, const CNetObj_PlayerInput &Input)
	{
		const auto *pLocal = Source.GetCharacterById(Id);
		if(!pLocal || pLocal->m_FreezeTime || pLocal->Core()->m_Solo ||
			pLocal->Core()->m_Super || pLocal->Core()->m_Invincible || pLocal->Core()->m_DeepFrozen || Input.m_Jump)
			return 0;
		const auto &Core = *pLocal->Core();
		const auto *pCollision = Source.Collision();
		const int Team = Source.m_Teams.Team(Id);
		const auto Edge = [&](int Side) {
			const vec2 Point = Core.m_Pos + vec2(24.0f * Side, 0);
			return FreezeAt(Source, Team, pCollision->GetPureMapIndex(Point)) ||
				(!pCollision->CheckPoint(Point + vec2(0, 16)) && FreezeAt(Source, Team, pCollision->GetPureMapIndex(Point + vec2(0, 24))));
		};
		const bool Left = Edge(-1), Right = Edge(1);
		if(Left == Right)
			return 0;
		const int Side = Right ? 1 : -1;
		if(Input.m_Direction == -Side || Core.m_Vel.x * Side < -3.0f)
			return 0;
		for(int Other = 0; Other < MAX_CLIENTS; ++Other)
		{
			const CCharacter *pOther = Source.GetCharacterById(Other);
			if(!pOther || Other == Id || pOther->Core()->m_Solo || !Source.m_Teams.CanCollide(Other, Id))
				continue;
			const vec2 Diff = Core.m_Pos - pOther->m_Pos;
			const auto &OtherCore = *pOther->Core();
			if(OtherCore.HookedPlayer() == Id && Diff.x * Side < -12 && !OtherCore.m_HookHitDisabled && OtherCore.m_Tuning.m_PlayerHooking)
				return -Side;
			if(Diff.x * Side <= 0 || length_squared(Diff) > 84 * 84)
				continue;
			if(!Core.m_CollisionDisabled && !OtherCore.m_CollisionDisabled && Core.m_Tuning.m_PlayerCollision &&
				(length_squared(Diff) < 35 * 35 || (OtherCore.m_Vel.x * Side > 0.5f && length_squared(Diff - OtherCore.m_Vel * 3.0f) < 42 * 42)))
				return -Side;
			if(pOther->GetActiveWeapon() != WEAPON_HAMMER || pOther->HammerHitDisabled() || pOther->m_FreezeTime || pOther->GetReloadTimer() > 3)
				continue;
			const vec2 Aim = normalize(InputAim(pOther->GetCurrentInput()));
			if(dot(Aim, Diff) > 0 && length_squared(Diff - Aim * 21.0f) < 42 * 42)
				return -Side;
		}
		return 0;
	}
}

CAvoidFreeze::CWorld::CWorld(const CWorld &Other)
{
	// Isolated copy: the source world is never written to, so several threads
	// may clone the same avoid world concurrently. CopyWorld would link the
	// copy as the source's child — entity removals in the speculative ticks
	// would then destroy entities in the live world.
	m_World.CopyWorldIsolated(&Other.m_World);
	m_LocalId = Other.m_LocalId;
	m_pGame = Other.m_pGame;
	m_NumPlayers = Other.m_NumPlayers;
	m_pLocal = m_World.GetCharacterById(m_LocalId);
	m_AvoidFreeze = Other.m_AvoidFreeze;
	m_AvoidTeleport = Other.m_AvoidTeleport;
	m_AvoidDeath = Other.m_AvoidDeath;
	m_Ultra = Other.m_Ultra;
}

void CAvoidFreeze::CWorld::CopyFrom(const CGameWorld &Source, int LocalId, CGameClient *pGame, bool PredictPlayers, bool Ultra)
{
	// See the copy constructor: the snapshot must be isolated from the live
	// predicted world.
	m_World.CopyWorldIsolated(&Source);
	m_LocalId = LocalId;
	m_pGame = pGame;
	m_NumPlayers = 0;
	m_Ultra = Ultra;
	m_pLocal = m_World.GetCharacterById(LocalId);
	if(!m_pLocal)
		return;
	const float Radius = HookLength() + (Ultra ? 4096.0f : 56.0f);
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		CCharacter *pCharacter = m_World.GetCharacterById(Id);
		if(!pCharacter)
			continue;
		// Keep interacting opponents even on team-coloured block servers.
		// Stale snapshots beyond 10 ticks drop.
		// Even with broad player prediction off, dropping an attached hook or
		// an immediate body contact would erase forces already in the snapshot.
		const float DistanceSq = length_squared(m_pLocal->m_Pos - pCharacter->m_Pos);
		const float Reach = 84.f + std::min(96.f, 3.f * length(pCharacter->Core()->m_Vel - m_pLocal->Core()->m_Vel));
		const bool Contact = pCharacter->Core()->HookedPlayer() == LocalId || m_pLocal->Core()->HookedPlayer() == Id ||
			(DistanceSq <= Reach * Reach && pCharacter->CanCollide(LocalId));
		if(Id != LocalId && !pCharacter->m_IsLocal && ((!Contact && (!PredictPlayers || DistanceSq > Radius * Radius)) ||
			(pGame && ((!pGame->m_Snap.m_aCharacters[Id].m_Active && pCharacter->m_SnapTicks > 10) || (!Contact && !Ultra && pGame->IsOtherTeam(Id))))))
			delete pCharacter;
		else
			++m_NumPlayers;
	}
	// This is a physics probe. Replaying sounds, particles or partial visual
	// prediction in each branch is both expensive and misleading.
	m_World.m_WorldConfig.m_PredictEvents = false;
	m_World.m_PredictedEvents.clear();
	m_World.m_WorldConfig.m_PredictFreeze = 1;
	if(m_NumPlayers > 1)
		m_World.m_WorldConfig.m_PredictWeapons = true;
	m_pLocal->m_CanMoveInFreeze = false;
	if(m_AvoidTeleport)
		m_World.m_WorldConfig.m_PredictTeleports = false;
	// Reference speculative-world setup: death-tile contact does not put the
	// tee into m_IsInFreeze, and explosions use the local tuning slot instead
	// of the projectile owner's tune zone. Clones inherit these flags through
	// the copied world config.
	m_World.m_WorldConfig.m_KxAfNoDeathContact = true;
	m_World.m_WorldConfig.m_KxAfExplosionTuning = true;
	m_World.m_WorldConfig.m_KxAfExplosionStrength = Source.GlobalTuning() ? Source.GlobalTuning()->m_ExplosionStrength : 6.0f;
	if(Ultra)
	{
		// Ultra deliberately tests a pessimistic opponent scenario on this
		// isolated world: remote tees may hook and fire at the local tee.
		m_World.m_WorldConfig.m_PredictFreeze = 1;
		m_World.m_WorldConfig.m_PredictDDRace = true;
		m_World.m_WorldConfig.m_PredictWeapons = true;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pCharacter = m_World.GetCharacterById(Id);
			if(!pCharacter || Id == LocalId || pCharacter->m_IsLocal)
				continue;
			const int Weapon = pCharacter->GetActiveWeapon();
			if(Weapon >= WEAPON_HAMMER && Weapon < NUM_WEAPONS && m_World.GameTick() > m_World.GameTickSpeed())
			{
				const int FireDelayTicks = (int)(pCharacter->GetTuning(pCharacter->GetOverriddenTuneZone())->GetWeaponFireDelay(Weapon) * m_World.GameTickSpeed());
				const int SnapshotReload = std::max(0, pCharacter->GetAttackTick() + FireDelayTicks - m_World.GameTick());
				pCharacter->SetReloadTimer(std::max(pCharacter->GetReloadTimer(), SnapshotReload));
			}
			// Read() keeps the current snapshot aim in m_Input for remote tees;
			// m_LatestInput can be stale because remote players have no live input.
			CNetObj_PlayerInput ThreatInput = pCharacter->GetCurrentInput();
			ThreatInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			ThreatInput.m_Fire = pCharacter->GetLatestInput().m_Fire & ~1;
			pCharacter->OnDirectInput(&ThreatInput);
			pCharacter->OnDirectInput(&ThreatInput);
		}
	}
}

void CAvoidFreeze::CWorld::Tick(const CNetObj_PlayerInput &Input)
{
	if(!m_pLocal)
		return;
	if(!m_Ultra)
	{
		m_pLocal->OnDirectInput(&Input);
		++m_World.m_GameTick;
		m_pLocal->OnPredictedInput(&Input);
		m_World.Tick();
		m_pLocal = m_World.GetCharacterById(m_LocalId);
		return;
	}
	std::array<CNetObj_PlayerInput, MAX_CLIENTS> aThreatInputs{};
	std::array<bool, MAX_CLIENTS> aThreatInputValid{};
	if(m_Ultra)
	{
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pThreat = m_World.GetCharacterById(Id);
			if(!pThreat || Id == m_LocalId || pThreat->m_IsLocal || !pThreat->CanCollide(m_LocalId))
				continue;

			CNetObj_PlayerInput ThreatInput = pThreat->GetLatestInput();
			ThreatInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			ThreatInput.m_Jump = 0;
			ThreatInput.m_Hook = 1;
			const int Weapon = pThreat->GetActiveWeapon();
			const bool FullAuto = Weapon == WEAPON_GRENADE || Weapon == WEAPON_SHOTGUN || Weapon == WEAPON_LASER ||
				(Weapon == WEAPON_GUN && pThreat->Core()->m_Jetpack) || pThreat->m_FrozenLastTick;
			// Full-auto weapons stay held through reload. For a single-shot
			// weapon, wait until it is ready before sending the one attack edge,
			// otherwise OnDirectInput would consume the press during reload.
			if(!(ThreatInput.m_Fire & 1) &&
				(FullAuto || (pThreat->GetReloadTimer() == 0 && pThreat->m_FreezeTime == 0)))
				ThreatInput.m_Fire = (ThreatInput.m_Fire + 1) & INPUT_STATE_MASK;
			pThreat->OnDirectInput(&ThreatInput);
			aThreatInputs[Id] = ThreatInput;
			aThreatInputValid[Id] = true;
		}
	}
	CNetObj_PlayerInput Copy = Input;
	m_pLocal->OnDirectInput(&Copy);
	++m_World.m_GameTick;
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		if(aThreatInputValid[Id])
		{
			if(CCharacter *pThreat = m_World.GetCharacterById(Id))
				pThreat->OnPredictedInput(&aThreatInputs[Id]);
		}
	}
	m_pLocal->OnPredictedInput(&Copy);
	m_World.Tick();
	m_pLocal = m_World.GetCharacterById(m_LocalId);
}

int CAvoidFreeze::CWorld::SearchBudget() const
{
	// Bound optional refinements by simulated work, independently of frame
	// rate or worker availability. A full straight-line check always runs.
	return std::max(48, 960 / (1 + m_NumPlayers * (m_Ultra ? 2 : 1)));
}

int CAvoidFreeze::CWorld::EdgeRetreat(const CNetObj_PlayerInput &Input) const
{
	return m_AvoidFreeze && m_NumPlayers > 1 ? RetreatDirection(m_World, m_LocalId, Input) : 0;
}

bool CAvoidFreeze::CWorld::Incapacitated() const
{
	return !m_pLocal || m_pLocal->m_FreezeTime > 0 || m_pLocal->Core()->m_DeepFrozen;
}

static bool HazardAlong(const CGameWorld &World, int Team, vec2 Prev, vec2 Pos, bool Freeze, bool Teleport, bool Death)
{
	const CCollision *pCollision = World.Collision();
	if(!pCollision)
		return false;
	// DDRaceTick samples tiles *before* TickDeferred moves the tee. Check the
	// landing position immediately; otherwise a last-tick freeze looks safe.
	const auto Hazard = [&](int Index) {
		if(Death && (pCollision->GetTileIndex(Index) == TILE_DEATH || pCollision->GetFrontTileIndex(Index) == TILE_DEATH))
			return true;
		if(Teleport && (pCollision->IsTeleport(Index) || pCollision->IsEvilTeleport(Index) ||
			pCollision->IsCheckTeleport(Index) || pCollision->IsCheckEvilTeleport(Index)))
			return true;
		return Freeze && FreezeAt(World, Team, Index);
	};
	const int Index = pCollision->GetPureMapIndex(Pos);
	if(Hazard(Index))
		return true;
	if(Death)
	{
		const float R = CCharacterCore::PhysicalSize() / 3.0f;
		for(float X : {-R, R})
			for(float Y : {-R, R})
				if(pCollision->GetCollisionAt(Pos.x + X, Pos.y + Y) == TILE_DEATH ||
					pCollision->GetFrontCollisionAt(Pos.x + X, Pos.y + Y) == TILE_DEATH)
					return true;
	}
	// Check intermediate tiles only if the segment can cross a third tile.
	if((Freeze || Teleport || Death) && (std::abs(Prev.x - Pos.x) > 32 || std::abs(Prev.y - Pos.y) > 32 ||
		((int)Prev.x / 32 != (int)Pos.x / 32 && (int)Prev.y / 32 != (int)Pos.y / 32)))
	{
		int aIndices[64];
		const int Count = pCollision->GetMapIndicesBuf(Prev, Pos, aIndices, std::size(aIndices));
		if(Count < 0)
		{
			for(int Crossed : pCollision->GetMapIndices(Prev, Pos))
				if(Hazard(Crossed))
					return true;
		}
		for(int i = 0; i < Count; ++i)
			if(Hazard(aIndices[i]))
				return true;
	}
	return false;
}

bool CAvoidFreeze::CWorld::Frozen() const
{
	if(!m_pLocal)
		return true;
	const auto *pCore = m_pLocal->Core();
	if(pCore->m_Super || pCore->m_Invincible)
		return false;
	return (m_AvoidFreeze && (Incapacitated() || pCore->m_LiveFrozen)) ||
		HazardAlong(m_World, m_pLocal->Team(), m_pLocal->m_PrevPos, m_pLocal->m_Pos, m_AvoidFreeze, m_AvoidTeleport, m_AvoidDeath);
}

bool AledPrediction::GuardHazard(const CGameWorld &World, int Id)
{
	const auto *pTee = World.GetCharacterById(Id);
	return !pTee || HazardAlong(World, World.m_Teams.Team(Id), pTee->m_PrevPos, pTee->m_Pos, true, true, true);
}

bool AledPrediction::GuardFrozen(const CGameClient &Game, CCharacter &Tee)
{
	// A positive end tick in the current snapshot still means frozen, even
	// when client prediction has run past it or simulated an unfreeze hit.
	const auto &Client = Game.m_aClients[Tee.GetCid()];
	const auto &Snap = Game.m_Snap.m_aCharacters[Tee.GetCid()];
	return Tee.m_FreezeTime || Tee.Core()->m_FreezeEnd != 0 || Tee.Core()->m_DeepFrozen || Tee.Core()->m_LiveFrozen ||
		Client.m_DeepFrozen || Client.m_LiveFrozen || Client.m_FreezeEnd != 0 ||
		(Snap.m_Active && Snap.m_HasExtendedData && (Snap.m_ExtendedData.m_FreezeEnd != 0 ||
			(Snap.m_ExtendedData.m_Flags & (CHARACTERFLAG_IN_FREEZE | CHARACTERFLAG_MOVEMENTS_DISABLED))));
}

bool AledPrediction::BlockProtected(const CGameClient &Game, CCharacter &Tee)
{
	// Contact vetoes both the hammer and hook. A positive, finite countdown
	// by itself does not mean the tee is still touching the strip.
	const auto &World = Game.m_PredictedWorld;
	const auto &Client = Game.m_aClients[Tee.GetCid()];
	const auto &Snap = Game.m_Snap.m_aCharacters[Tee.GetCid()];
	if(Tee.Core()->m_IsInFreeze || Tee.Core()->m_DeepFrozen || Tee.Core()->m_LiveFrozen ||
		Client.m_DeepFrozen || Client.m_LiveFrozen || Client.m_FreezeEnd == -1 ||
		(Snap.m_Active && Snap.m_HasExtendedData && (Snap.m_ExtendedData.m_FreezeEnd == -1 ||
			(Snap.m_ExtendedData.m_Flags & (CHARACTERFLAG_IN_FREEZE | CHARACTERFLAG_MOVEMENTS_DISABLED)))))
		return true;
	const int Team = World.m_Teams.Team(Tee.GetCid());
	return HazardAlong(World, Team, Tee.m_PrevPos, Tee.m_Pos, true, false, false) ||
		(Snap.m_Active && FreezeAt(World, Team, World.Collision()->GetPureMapIndex(vec2(Snap.m_Cur.m_X, Snap.m_Cur.m_Y))));
}

// This is the last check before handing an input to the connection, including
// a terrain hook or a previously computed plan. A different tee can enter the
// swing or the next hook segment while the original target is still valid.
bool AledPrediction::CanHookThaw(CGameClient &Game, CCharacter &Actor, CCharacter &Target, int Slot, const CNetObj_PlayerInput &Input)
{
	if(!HelpersZone::Aggressive || !Input.m_Hook || Target.m_IsLocal || BlockProtected(Game, Target) ||
		Actor.Core()->m_HookState == HOOK_GRABBED || !Game.Client())
		return false;
	int Remaining = Target.m_FreezeTime;
	const auto Deadline = [&](int End, int Tick) {
		if(End < 0)
			return false;
		if(End > 0)
			Remaining = std::max(Remaining, End - Tick);
		return true;
	};
	const int Id = Target.GetCid();
	const auto &Snap = Game.m_Snap.m_aCharacters[Id];
	if(!Deadline(Game.m_aClients[Id].m_FreezeEnd, Game.Client()->GameTick(0)) ||
		(Snap.m_HasExtendedData && !Deadline(Snap.m_ExtendedData.m_FreezeEnd, Game.Client()->GameTick(0))))
		return false;
	const auto *pExt = static_cast<const CNetObj_DDNetCharacter *>(Game.Client()->SnapFindItemConn(
		Slot, IClient::SNAP_CURRENT, NETOBJTYPE_DDNETCHARACTER, Id));
	if(pExt && (!Deadline(pExt->m_FreezeEnd, Game.Client()->GameTick(Slot)) ||
		(pExt->m_Flags & (CHARACTERFLAG_IN_FREEZE | CHARACTERFLAG_MOVEMENTS_DISABLED))))
		return false;
	// Unknown/stale freeze state never authorizes a precast. Only the final
	// six finite countdown ticks on dry ground are eligible.
	if(Remaining <= 0 || Remaining > 6)
		return false;
	auto &World = Game.m_PredictedWorld;
	CWorldCore Probe;
	Probe.m_vSwitchers = World.m_Core.m_vSwitchers;
	auto Self = *Actor.Core(), Other = *Target.Core();
	for(auto *pBody : {&Self, &Other})
	{
		pBody->SetCoreWorld(&Probe, World.Collision(), World.Teams());
		pBody->SetAntiPingInterfereCallback([](int, bool) {});
	}
	Probe.m_apCharacters[Actor.GetCid()] = &Self;
	Probe.m_apCharacters[Id] = &Other;
	Self.m_Input = Input;
	const auto Moving = Other.m_Input;
	for(int Tick = 1; Tick <= 8; ++Tick)
	{
		Other.m_Input = Tick <= Remaining ? CNetObj_PlayerInput{} : Moving;
		Self.Tick(true);
		Other.Tick(true);
		Self.Move();
		Other.Move();
		Self.Quantize();
		Other.Quantize();
		if(ActiveFreeze(World, World.m_Teams.Team(Id), Other.m_Pos) ||
			ActiveFreeze(World, World.m_Teams.Team(Actor.GetCid()), Self.m_Pos))
			return false;
		if(Self.HookedPlayer() == Id)
			return Tick > Remaining + 1;
		if(Self.m_HookState == HOOK_GRABBED || Self.m_HookState == HOOK_RETRACTED)
			return false;
	}
	return false;
}

void AledPrediction::ProtectFrozen(CGameClient &Game, CCharacter &Actor, int Slot, int RescueId, CNetObj_PlayerInput &Input)
{
	ProtectFrozen(Game, Actor, Slot, RescueId, Input, -1);
}

void AledPrediction::ProtectFrozen(CGameClient &Game, CCharacter &Actor, int Slot, int RescueId, CNetObj_PlayerInput &Input, int ThawTarget)
{
	if(!Input.m_Hook && !(Input.m_Fire & 1))
		return;
	auto &World = Game.m_PredictedWorld;
	const auto &Core = *Actor.Core();
	const vec2 Dir = normalize(InputAim(Input));
	const vec2 Swing = Actor.m_Pos + Dir * 21.f;
	// The dummy can see a frozen bystander outside the main tee's view.
	// Compare positions from the same snapshot as well as the prediction.
	const auto SlotPosition = [&](int Id) {
		return static_cast<const CNetObj_Character *>(Game.Client()->SnapFindItemConn(Slot, IClient::SNAP_CURRENT, NETOBJTYPE_CHARACTER, Id));
	};
	const bool Flying = Core.m_HookState == HOOK_FLYING;
	const bool Casting = Input.m_Hook && (Flying || Core.m_HookState == HOOK_IDLE);
	const auto *pSelf = ((Input.m_Fire & 1) || Casting) && Game.Client() ? SlotPosition(Actor.GetCid()) : nullptr;
	const vec2 SlotSelf = pSelf ? vec2(pSelf->m_X, pSelf->m_Y) : Actor.m_Pos;
	const vec2 SlotSwing = SlotSelf + Dir * 21.f;
	const vec2 Start = Flying ? Core.m_HookPos : Actor.m_Pos + Dir * 42.f;
	const vec2 End = Start + (Flying ? Core.m_HookDir : Dir) * Core.m_Tuning.m_HookFireSpeed;
	const auto Intercept = [&](vec2 Position) {
		vec2 Closest;
		return closest_point_on_line(Start, End, Position, Closest) && length_squared(Closest - Position) < 31.f * 31.f;
	};
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		if(Id == Actor.GetCid() || Id == RescueId)
			continue;
		auto *pOther = World.GetCharacterById(Id);
		const auto &Snap = Game.m_Snap.m_aCharacters[Id];
		// Snapshot lookup is linear. For casts only look up extra positions
		// for connected tees outside the prediction, not every vacant ID.
		const bool Missing = !pOther && !Snap.m_Active;
		const auto *pSlotPos = pSelf && ((Input.m_Fire & 1) || (Casting && Missing && Game.m_aClients[Id].m_Active)) ? SlotPosition(Id) : nullptr;
		if((Missing && !pSlotPos && Core.HookedPlayer() != Id) || !Actor.CanCollide(Id))
			continue;
		const vec2 Confirmed(Snap.m_Cur.m_X, Snap.m_Cur.m_Y);
		const vec2 SlotPos = pSlotPos ? vec2(pSlotPos->m_X, pSlotPos->m_Y) : Confirmed;
		const vec2 Pos = pOther ? pOther->m_Pos : SlotPos;
		const bool Hit = (Input.m_Fire & 1) && (length_squared(Pos - Swing) < 45.f * 45.f ||
			(Snap.m_Active && length_squared(Confirmed - Swing) < 45.f * 45.f) ||
			(pSlotPos && (length_squared(SlotPos - SlotSwing) < 45.f * 45.f || length_squared(SlotPos - Swing) < 45.f * 45.f)));
		const bool Catch = Input.m_Hook && (Core.HookedPlayer() == Id || (Casting &&
			(Intercept(Pos) || (Snap.m_Active && Intercept(Confirmed)) || (pSlotPos && !Flying && Intercept(SlotPos - SlotSelf + Actor.m_Pos)))));
		if(!Hit && !Catch)
			continue;
		// A dummy can receive the server's freeze notification before the
		// main connection. Check both, including for collateral hammer hits.
		const auto *pExt = Game.Client() ? static_cast<const CNetObj_DDNetCharacter *>(Game.Client()->SnapFindItemConn(
			Slot, IClient::SNAP_CURRENT, NETOBJTYPE_DDNETCHARACTER, Id)) : nullptr;
		const bool Protected = !pOther || (!Snap.m_Active && !pExt) || BlockProtected(Game, *pOther) || GuardFrozen(Game, *pOther) ||
			(pSlotPos && FreezeAt(World, World.m_Teams.Team(Id), World.Collision()->GetPureMapIndex(SlotPos))) ||
			(pExt && (pExt->m_FreezeEnd != 0 || (pExt->m_Flags & (CHARACTERFLAG_IN_FREEZE | CHARACTERFLAG_MOVEMENTS_DISABLED))));
		if(Hit && Protected)
			Input.m_Fire = (Input.m_Fire - 1) & INPUT_STATE_MASK; // cancel the unsent press
		if(Catch && Protected && !(Id == ThawTarget && pOther && CanHookThaw(Game, Actor, *pOther, Slot, Input)))
			Input.m_Hook = 0;
		if(!Input.m_Hook && !(Input.m_Fire & 1))
			break;
	}
}

static bool ForecastFreeze(CGameWorld &World, int Id, int Lead, vec2 Impulse)
{
	const auto *pTee = World.GetCharacterById(Id);
	if(!pTee || !World.Collision())
		return false;
	const int Team = World.m_Teams.Team(Id);
	vec2 Pos = pTee->m_Pos;
	if(FreezeAt(World, Team, World.Collision()->GetPureMapIndex(Pos)))
		return true;
	if(Lead <= 0)
		return false;
	// A ballistic guess can go through floors and walls. Use a detached
	// character so the hammer is only reserved for a plausible freeze.
	CWorldCore Probe;
	Probe.m_vSwitchers = World.m_Core.m_vSwitchers;
	auto Body = *pTee->Core();
	if(pTee->m_FreezeTime || Body.m_DeepFrozen || Body.m_LiveFrozen)
		Body.m_Input = {};
	if(length_squared(Impulse) > 0.f)
		Body.m_Vel = ClampVel(World.Collision()->GetMoveRestrictions(Pos), Body.m_Vel + Impulse);
	Body.SetCoreWorld(&Probe, World.Collision(), World.Teams());
	Body.SetAntiPingInterfereCallback([](int, bool) {});
	Probe.m_apCharacters[Id] = &Body;
	for(int T = 0; T < Lead; ++T)
	{
		Body.Tick(true);
		Body.Move();
		Body.Quantize();
		if(HazardAlong(World, Team, Pos, Body.m_Pos, true, false, false))
		{
			// A pit below the floor needs the full descent. For a wall leave
			// some margin instead of counting on the last pixel of a slide.
			return length_squared(Impulse) == 0.f || T < 26 || Body.m_Pos.y > pTee->m_Pos.y + 24.f;
		}
		Pos = Body.m_Pos;
	}
	return false;
}

bool AledPrediction::GuardFreeze(CGameWorld &World, int Id, int Lead)
{
	return ForecastFreeze(World, Id, Lead, vec2(0, 0));
}

bool AledPrediction::ActiveFreeze(const CGameWorld &World, int Team, vec2 Pos)
{
	return FreezeAt(World, Team, World.Collision()->GetPureMapIndex(Pos));
}

bool AledPrediction::OnSameBank(const CGameWorld &World, int Actor, vec2 From, vec2 To)
{
	if(World.Collision()->IntersectLine(From, To, nullptr, nullptr))
		return false;
	// GetMapIndicesBuf skips plain death tiles. Sample the whole short
	// approach with the tee's death hitbox, including both endpoints.
	const int Team = World.m_Teams.Team(Actor);
	const int Steps = 1 + (int)(distance(From, To) / 16.f);
	vec2 Prev = From;
	for(int I = 0; I <= Steps; ++I)
	{
		const vec2 Pos = mix(From, To, (float)I / Steps);
		if(HazardAlong(World, Team, Prev, Pos, true, true, true))
			return false;
		Prev = Pos;
	}
	return true;
}

namespace
{
	bool OrdinaryStrip(const CCollision &Map, int Index)
	{
		for(int Tile : {Map.GetTileIndex(Index), Map.GetFrontTileIndex(Index), Map.GetSwitchType(Index)})
			if(Tile == TILE_DFREEZE || Tile == TILE_LFREEZE || Tile == TILE_DEATH)
				return false;
		return Map.GetSwitchType(Index) != TILE_FREEZE &&
			(Map.GetTileIndex(Index) == TILE_FREEZE || Map.GetFrontTileIndex(Index) == TILE_FREEZE);
	}

	// Locate a drop onto the destination platform. Centre the descent in
	// the opening, away from frozen lips on either side of the shaft.
	std::optional<vec2> FrozenShaft(const CGameWorld &World, int Id, vec2 From, vec2 Point, int MaxFreeze, AledPrediction::CZoneRuns *pRuns)
	{
		const auto &Map = *World.Collision();
		const int Team = World.m_Teams.Team(Id);
		const vec2 Base = Map.GetPos(Map.GetPureMapIndex(Point));
		const int Depth = std::min(24, (int)((Base.y - From.y + 16.f) / 32.f));
		// The shaft depends on the depth to inspect, not the approach X.
		// Share only this static scan; each tee still verifies its own jump.
		if(pRuns && pRuns->m_ShaftTick == World.GameTick() && pRuns->m_ShaftTeam == Team &&
			pRuns->m_ShaftPoint == Point && pRuns->m_ShaftDepth == Depth && pRuns->m_ShaftMaxFreeze == MaxFreeze)
			return pRuns->m_Shaft;
		int Run = 0, Width = 0;
		std::optional<vec2> Best;
		for(int X = -5; X <= 5; ++X)
		{
			const vec2 Floor = Base + vec2(X * 32, 0);
			int Layers = 0;
			bool Open = Floor.x >= 16 && Floor.x < Map.GetWidth() * 32 && Map.CheckPoint(Floor + vec2(0, 18));
			for(int N = 0; Open && N <= Depth; ++N)
			{
				const vec2 Pos = Floor - vec2(0, N * 32);
				const int I = Map.GetPureMapIndex(Pos);
				Open = !Map.CheckPoint(Pos) && !HazardAlong(World, Team, Pos, Pos, false, true, true);
				if(FreezeAt(World, Team, I))
					Open &= N > 1 && OrdinaryStrip(Map, I) && ++Layers <= MaxFreeze;
			}
			if(!Open || (!Layers && MaxFreeze <= 3) || !AledPrediction::OnSameBank(World, Id, Floor, Point))
			{
				Run = 0;
				continue;
			}
			if(++Run > Width)
			{
				Width = Run;
				Best = Floor - vec2((Width - 1) * 16, 0);
			}
		}
		if(pRuns)
		{
			pRuns->m_ShaftTick = World.GameTick();
			pRuns->m_ShaftTeam = Team;
			pRuns->m_ShaftDepth = Depth;
			pRuns->m_ShaftMaxFreeze = MaxFreeze;
			pRuns->m_ShaftPoint = Point;
			pRuns->m_Shaft = Best;
		}
		return Best;
	}

	// A lower marked bank may require two jumps with a landing between
	// them. Test one whole leg before committing even the run-up. Ordinary
	// freeze removes steering until an unfreeze tile or a dry landing.
	bool ZoneDescent(CGameWorld &World, CCharacter &Actor, vec2 Point, CNetObj_PlayerInput &Input, AledPrediction::CZoneRuns *pRuns)
	{
		const auto &Map = *World.Collision();
		const int Id = Actor.GetCid(), Team = Actor.Team();
		const auto &Core = *Actor.Core();
		const vec2 From = Core.m_Pos;
		const int MaxFreeze = pRuns ? pRuns->m_MaxFreezeDepth : 3;
		const bool AllowStaging = !pRuns || pRuns->m_AllowStaging;
		if(std::abs(Point.x - From.x) > 36 * 32 || Point.y - From.y > 48 * 32)
			return false;
		if(!World.m_Core.m_vSwitchers.empty() || Input.m_Hook || Core.m_HookState != HOOK_IDLE)
			pRuns = nullptr;
		if(pRuns)
			for(auto *p = World.FindFirst(CGameWorld::ENTTYPE_CHARACTER); p; p = p->TypeNext())
				if(p != &Actor && length_squared(p->m_Pos - From) < 192.f * 192.f)
				{
					pRuns = nullptr;
					break;
				}
		const auto Shaft = FrozenShaft(World, Id, From, Point, MaxFreeze, pRuns);
		if(!Shaft)
			return false;
		CWorldCore Probe;
		Probe.m_vSwitchers = World.m_Core.m_vSwitchers;
		const int StartTune = Map.IsTune(Map.GetPureMapIndex(From));
		const auto Reaches = [&](vec2 Goal, int JumpDelay) {
			// Different slots can arrive with identical physics. Reuse only
			// the exact, pre-freeze portion, never the estimated landing alone.
			if(pRuns)
			{
				for(const auto &Run : pRuns->m_aRuns)
				{
					const int64_t Age = (int64_t)World.GameTick() - Run.m_Tick;
					if(Age < 0 || Age >= Run.m_Count || Goal != Run.m_Goal || Team != Run.m_Team || Core.m_Jumps != Run.m_Jumps || Run.m_MaxFreezeDepth != MaxFreeze)
						continue;
					const auto &Step = Run.m_aSteps[Age];
					if(From != Step.m_Pos || Core.m_Vel != Step.m_Vel || Core.m_Jumped != Step.m_Jumped || Core.m_JumpedTotal != Step.m_JumpedTotal ||
						mem_comp(&Core.m_Tuning, &Run.m_Tuning, sizeof(Core.m_Tuning)) != 0)
						continue;
					Input.m_Direction = Step.m_Direction;
					Input.m_Jump = Step.m_Jump;
					return true;
				}
			}
			AledPrediction::CZoneRuns::CRun Candidate{};
			auto Body = Core;
			// This probe has no neighbours. An empty world without switches
			// can also skip the two MAX_CLIENTS scans on every physics tick.
			Body.SetCoreWorld(Probe.m_vSwitchers.empty() && !Input.m_Hook ? nullptr : &Probe, World.Collision(), World.Teams());
			Body.SetAntiPingInterfereCallback([](int, bool) {});
			Probe.m_apCharacters[Id] = &Body;
			Body.m_Input = Input;
			bool Frozen = false;
			int Settled = 0;
			std::optional<vec2> Entry;
			for(int T = 0; T < 128; ++T)
			{
				const vec2 Prev = Body.m_Pos;
				const int I = Map.GetPureMapIndex(Prev);
				if(FreezeAt(World, Team, I))
				{
					if(!OrdinaryStrip(Map, I))
						return false;
					if(!Entry)
						Entry = Map.GetPos(I);
					const vec2 Offset = Map.GetPos(I) - *Entry;
					if(std::abs(Offset.x) >= MaxFreeze * 32 || std::abs(Offset.y) >= MaxFreeze * 32)
						return false;
					Frozen = true;
				}
				else
					Entry.reset();
				const float Dx = Goal.x - Prev.x;
				const float Error = Dx - Body.m_Vel.x * 6.f;
				const bool Grounded = Map.IsOnGround(Prev, CCharacterCore::PhysicalSize());
				Body.m_Input.m_Direction = Frozen || (Grounded && std::abs(Dx) <= 10.f) || std::abs(Error) < 4.f ? 0 : Error > 0 ? 1 : -1;
				Body.m_Input.m_Jump = !Frozen && T >= JumpDelay && std::abs(Dx) > 100.f && (Grounded ?
					Dx * Body.m_Vel.x > 0 && std::abs(Body.m_Vel.x) >= 7.f : !(Body.m_Jumped & 3) && Body.m_Vel.y > 8.f);
				// Stagger refreshes when a large group starts together.
				const int Prefix = MaxFreeze > 3 ? (int)Candidate.m_aSteps.size() : 4 + Id % 5;
				if(!T || (pRuns && !Frozen && T == Candidate.m_Count && T < Prefix))
					Candidate.m_aSteps[Candidate.m_Count++] = {Prev, Body.m_Vel, Body.m_Jumped, Body.m_JumpedTotal, Body.m_Input.m_Direction, Body.m_Input.m_Jump};
				Body.Tick(true);
				if(Map.GetTileIndex(I) == TILE_UNFREEZE || Map.GetFrontTileIndex(I) == TILE_UNFREEZE)
					Frozen = false;
				Body.Move();
				Body.Quantize();
				const vec2 Pos = Body.m_Pos;
				const bool Fast = length_squared(Pos - Prev) > 31.f * 31.f;
				if(Pos.x < 14 || Pos.x >= Map.GetWidth() * 32 - 14 || Pos.y < 14 || Pos.y > Goal.y + 28.f ||
					length_squared(Pos - Prev) > 48.f * 48.f || HazardAlong(World, Team, Prev, Pos, false, true, true) ||
					(Fast && HazardAlong(World, Team, Prev, (Prev + Pos) * .5f, false, true, true)) ||
					Map.IsSpeedup(I) || Map.IsTune(I) != StartTune)
					return false;
				// Fast falls and diagonals can cross a tile between two clear centres.
				if(Fast || ((int)Pos.x / 32 != (int)Prev.x / 32 && (int)Pos.y / 32 != (int)Prev.y / 32))
				{
					int aTiles[4];
					const int Count = Map.GetMapIndicesBuf(Prev, Pos, aTiles, std::size(aTiles));
					if(Count < 0)
						return false;
					for(int N = 0; N < Count; ++N)
						if(aTiles[N] != I && aTiles[N] != Map.GetPureMapIndex(Pos) && FreezeAt(World, Team, aTiles[N]))
						{
							// A diagonal inside a wide ordinary funnel can touch
							// three frozen cells. Account for the contact instead
							// of mistaking it for an unmodelled instant crossing.
							if(MaxFreeze <= 3 || !OrdinaryStrip(Map, aTiles[N]))
								return false;
							if(!Entry)
								Entry = Map.GetPos(aTiles[N]);
							const vec2 Offset = Map.GetPos(aTiles[N]) - *Entry;
							if(std::max(std::abs(Offset.x), std::abs(Offset.y)) >= MaxFreeze * 32)
								return false;
							Frozen = true;
						}
				}
				const bool Dry = !FreezeAt(World, Team, Map.GetPureMapIndex(Pos));
				Settled = Dry && Map.IsOnGround(Pos, CCharacterCore::PhysicalSize()) && std::abs(Body.m_Vel.y) <= .5f &&
					std::abs(Body.m_Vel.x) < 1.f ? Settled + 1 : 0;
				if(Settled >= 4)
				{
					if(distance(Pos, Goal) > 28.f || !AledPrediction::OnSameBank(World, Id, Pos, Goal))
						return false;
					if(pRuns)
					{
						Candidate.m_Tick = World.GameTick();
						Candidate.m_MaxFreezeDepth = MaxFreeze;
						Candidate.m_Goal = Goal;
						Candidate.m_Team = Team;
						Candidate.m_Jumps = Core.m_Jumps;
						Candidate.m_Tuning = Core.m_Tuning;
						pRuns->m_aRuns[Id] = Candidate;
					}
					Input.m_Direction = Candidate.m_aSteps[0].m_Direction;
					Input.m_Jump = Candidate.m_aSteps[0].m_Jump;
					return true;
				}
			}
			return false;
		};
		const auto Try = [&](vec2 Goal) {
			for(int Delay : {0, 6, 10, 128})
				if(Reaches(Goal, Delay))
					return true;
			return false;
		};
		if(std::abs(Shaft->x - From.x) <= 18 * 32 && Try(*Shaft))
			return true;
		if(!AllowStaging)
			return false;
		// Find a launch platform with enough space to brake and run again.
		const int Dir = Shaft->x > From.x ? 1 : -1;
		const vec2 Origin = Map.GetPos(Map.GetPureMapIndex(From));
		for(int X = 4; X <= 16; ++X)
		{
			const float PadX = Shaft->x - Dir * X * 32;
			if((PadX - From.x) * Dir < -32)
				break;
			for(int Y = -1; Y <= 10; ++Y)
			{
				const vec2 Pad(PadX, Origin.y + Y * 32);
				if(Pad.y < 16 || Pad.y >= Point.y - 64 || distance(From, Pad) < 96.f ||
					distance(Pad, *Shaft) + 32.f >= distance(From, *Shaft) || !Map.CheckPoint(Pad + vec2(0, 18)))
					continue;
				bool Room = true;
				for(int N = -1; N <= 2 && Room; ++N)
				{
					const vec2 P = Pad + vec2(N * Dir * 32, 0);
					Room = Map.CheckPoint(P + vec2(0, 18)) && !Map.TestBox(P, CCharacterCore::PhysicalSizeVec2()) &&
						!HazardAlong(World, Team, P, P, true, true, true);
				}
				if(Room && Try(Pad))
					return true;
			}
		}
		return false;
	}
}

// A marked destination can be on the other side of a full-height freeze
// curtain. Prove that momentum alone carries us out and onto dry ground.
// Fixed-zone travel and explicitly enabled target chases can use this.
bool AledPrediction::ZoneCrossing(CGameWorld &World, CCharacter &Actor, vec2 Point, CNetObj_PlayerInput &Input, CZoneRuns *pRuns)
{
	const auto *pMap = World.Collision();
	const auto &Core = *Actor.Core();
	const int Team = Actor.Team();
	const vec2 From = Core.m_Pos;
	const int Dir = Point.x < From.x ? -1 : 1;
	const int X = (int)From.x / 32, Y = (int)From.y / 32;
	const int Tiles = ((int)Point.x / 32 - X) * Dir;
	if(Core.HookedPlayer() >= 0 || RetreatDirection(World, Actor.GetCid(), Input))
		return false;
	if(Point.y - From.y > 256.f || (pRuns && pRuns->m_MaxFreezeDepth > 3 && Point.y - From.y > 48.f))
		return ZoneDescent(World, Actor, Point, Input, pRuns);
	if(Tiles < 2 || From.y - Point.y > 256.f || FreezeAt(World, Team, pMap->GetPureMapIndex(From)))
		return false;
	int First = 0, Last = 0;
	for(int Step = 1; Step <= std::min(Tiles, 18); ++Step)
	{
		const vec2 Pos((X + Step * Dir) * 32 + 16, Y * 32 + 16);
		if(pMap->CheckPoint(Pos))
			return false;
		if(OrdinaryStrip(*pMap, pMap->GetPureMapIndex(Pos)))
		{
			if(!First)
				First = Step;
			Last = Step;
		}
		else if(First && Step - First >= 3)
			break;
	}
	if(!First || Last >= Tiles || Last - First >= 3)
		return false;
	const float Near = (X + First * Dir) * 32 + 16 - Dir * 16;
	const float Far = (X + Last * Dir) * 32 + 16 + Dir * 16;
	const bool Grounded = Actor.IsGrounded();
	// A short strip is a normal obstacle. Let the existing landing probe
	// jump it without getting frozen if there is room above it.
	if(Grounded && !pMap->CheckPoint(vec2(Near + Dir * 16, From.y - 96)) &&
		!FreezeAt(World, Team, pMap->GetPureMapIndex(vec2(Near + Dir * 16, From.y - 96))))
		return false;
	CWorldCore Probe;
	Probe.m_vSwitchers = World.m_Core.m_vSwitchers;
	if(!Probe.m_vSwitchers.empty() || Input.m_Hook || Core.m_HookState != HOOK_IDLE)
		pRuns = nullptr;
	if(pRuns)
		for(auto *p = World.FindFirst(CGameWorld::ENTTYPE_CHARACTER); p; p = p->TypeNext())
			if(p != &Actor && length_squared(p->m_Pos - From) < 192.f * 192.f)
			{
				pRuns = nullptr;
				break;
			}
	if(pRuns)
		for(const auto &Run : pRuns->m_aRuns)
		{
			const int64_t Age = (int64_t)World.GameTick() - Run.m_Tick;
			if(Age < 0 || Age >= Run.m_Count || Point != Run.m_Goal || Team != Run.m_Team || Core.m_Jumps != Run.m_Jumps || Run.m_MaxFreezeDepth)
				continue;
			const auto &Step = Run.m_aSteps[Age];
			if(From != Step.m_Pos || Core.m_Vel != Step.m_Vel || Core.m_Jumped != Step.m_Jumped || Core.m_JumpedTotal != Step.m_JumpedTotal ||
				mem_comp(&Core.m_Tuning, &Run.m_Tuning, sizeof(Core.m_Tuning)))
				continue;
			Input.m_Direction = Step.m_Direction;
			Input.m_Jump = Step.m_Jump;
			return true;
		}
	const auto ReachesBank = [&](int JumpTick) {
		CZoneRuns::CRun Candidate{};
		auto Body = Core;
		Body.SetCoreWorld(Probe.m_vSwitchers.empty() && !Input.m_Hook ? nullptr : &Probe, World.Collision(), World.Teams());
		Body.SetAntiPingInterfereCallback([](int, bool) {});
		Probe.m_apCharacters[Actor.GetCid()] = &Body;
		Body.m_Input = Input;
		bool Frozen = false, Exited = false;
		int Settled = 0;
		for(int T = 0; T < 96; ++T)
		{
			const vec2 Prev = Body.m_Pos;
			const int Before = pMap->GetPureMapIndex(Prev);
			Body.m_Input.m_Direction = !Frozen && (Point.x - Prev.x) * Dir > 12.f ? Dir : 0;
			Body.m_Input.m_Jump = !Frozen && T == JumpTick;
			if(!Frozen && T == Candidate.m_Count && T < 12)
				Candidate.m_aSteps[Candidate.m_Count++] = {Prev, Body.m_Vel, Body.m_Jumped, Body.m_JumpedTotal, Body.m_Input.m_Direction, Body.m_Input.m_Jump};
			Body.Tick(true);
			if(pMap->GetTileIndex(Before) == TILE_UNFREEZE || pMap->GetFrontTileIndex(Before) == TILE_UNFREEZE)
				Frozen = false;
			Body.Move();
			Body.Quantize();
			const vec2 Pos = Body.m_Pos;
			if(Pos.x < 14 || Pos.x >= pMap->GetWidth() * 32 - 14 || Pos.y < 14 || Pos.y >= pMap->GetHeight() * 32 - 14 ||
				Pos.y > std::max(From.y, Point.y) + 32 || length_squared(Pos - Prev) > 31.f * 31.f ||
				HazardAlong(World, Team, Prev, Pos, false, true, true))
				return false;
			const int Index = pMap->GetPureMapIndex(Pos);
			if(HazardAlong(World, Team, Prev, Pos, true, false, false))
			{
				if(Exited || !OrdinaryStrip(*pMap, Index) || (Pos.x - Far) * Dir >= 0.f)
					return false;
				Frozen = true;
			}
			else if((Pos.x - Far) * Dir >= 0.f)
				Exited = true;
			if(Exited && (Pos.x - Far) * Dir >= 12.f && pMap->IsOnGround(Pos, CCharacterCore::PhysicalSize()) && std::abs(Body.m_Vel.y) <= .5f)
			{
				if(++Settled >= 4 && std::abs(Body.m_Vel.x) < 1.f)
				{
					if(pRuns)
					{
						Candidate.m_Tick = World.GameTick();
						Candidate.m_Goal = Point;
						Candidate.m_Team = Team;
						Candidate.m_Jumps = Core.m_Jumps;
						Candidate.m_Tuning = Core.m_Tuning;
						pRuns->m_aRuns[Actor.GetCid()] = Candidate;
					}
					return true;
				}
			}
			else
				Settled = 0;
			if(Frozen && !Exited && std::abs(Body.m_Vel.x) < .25f)
				return false;
		}
		return false;
	};
	const int Run = Grounded ? std::clamp((int)(((Near - From.x) * Dir - 64.f) / 10.f), 0, 10) : -1;
	int JumpTick = Run;
	if(!ReachesBank(Run))
	{
		JumpTick = -2;
		// A gap before the curtain can end the runway before the usual
		// ten-tick launch. Prove earlier launches instead of braking forever.
		for(int Earlier = 0; Earlier < Run; ++Earlier)
			if(ReachesBank(Earlier))
			{
				JumpTick = Earlier;
				break;
			}
		if(JumpTick == -2)
			return false;
	}
	Input.m_Direction = Dir;
	Input.m_Jump = JumpTick == 0;
	return true;
}

AledPrediction::EBlockAction AledPrediction::BlockAction(CGameClient &Game, CCharacter &Actor, CCharacter &Target, bool Hammer, bool Hook,
	const HelpersZone::CPlatform *pPost)
{
	auto &World = Game.m_PredictedWorld;
	const int Id = Target.GetCid();
	const vec2 Delta = Target.m_Pos - Actor.m_Pos;
	const float Dist = length(Delta);
	const auto &Body = *Target.Core();
	if(BlockProtected(Game, Target))
		return EBlockAction::RELEASE;
	// A dry tile does not end an ordinary freeze. Even one remaining tick
	// would let our hammer unfreeze the opponent. Approach without contact.
	if(GuardFrozen(Game, Target))
		return EBlockAction::WAIT_THAW;
	// A pull can also send a tee towards freeze. Release before it crosses
	// the strip, irrespective of the sign of its velocity relative to us.
	if(GuardFreeze(World, Id, length_squared(Body.m_Vel) > 1.f || !Target.IsGrounded() ? (pPost ? 40 : 16) : 0))
		return EBlockAction::RELEASE;
	const int Team = World.m_Teams.Team(Id);
	const auto *pMap = World.Collision();
	if(Hook && Dist > 42.f && HazardAlong(World, Team, Target.m_Pos, Actor.m_Pos, true, false, false) &&
		!pMap->IntersectLine(Actor.m_Pos, Target.m_Pos, nullptr, nullptr))
		return EBlockAction::PULL;
	if(!Hammer || (!pPost && Dist > 400.f))
		return EBlockAction::CHASE;

	if(Dist > .01f && Dist < 63.f && !Actor.GetReloadTimer())
	{
		// Use the same upward bias, strength, collision and friction as the
		// predicted hammer. Check the arc before deciding to switch banks.
		const vec2 Kick = normalize(Delta / Dist + vec2(0, -1.1f)) * 10.f;
		vec2 Force = ClampVel(pMap->GetMoveRestrictions(Target.m_Pos), Body.m_Vel + Kick) - Body.m_Vel - vec2(0, 1);
		if(World.m_WorldConfig.m_IsFNG)
			Force = vec2(Force.x * 3.2f, Force.y * 1.2f);
		else
			Force *= (float)Actor.Core()->m_Tuning.m_HammerStrength;
		if(ForecastFreeze(World, Id, 48, Force))
			return EBlockAction::PUSH;
	}
	// Under overhead freeze we need to get below the falling tee. A side
	// swing can miss the strip or even turn a falling tee loose. Wait for
	// the successful arc above; never drag the tee away from this column.
	const vec2 Origin = pMap->GetPos(pMap->GetPureMapIndex(Target.m_Pos));
	for(int H = 1; H <= 4; ++H)
	{
		const vec2 Above = Origin - vec2(0, H * 32);
		if(Above.y < 0 || pMap->CheckPoint(Above))
			break;
		if(FreezeAt(World, Team, pMap->GetPureMapIndex(Above)))
			return EBlockAction::PRESS;
	}
	// Find an actual opening into freeze on both sides. A single tile at
	// ankle height can lie entirely below the hammer arc. Walk the target
	// to it, or pull from the near bank before switching sides for a throw.
	const int Forward = Delta.x < 0 ? -1 : 1;
	int Side = 0, Best = 385;
	// At a marked post the only useful freeze can be at the *other*
	// end. Pull a tee off the dry lip before getting behind it. A pit
	// between us and another platform needs a pull from this side.
	if(pPost && (pPost->m_LeftFreeze || pPost->m_RightFreeze))
	{
		const bool Beyond = Target.m_Pos.x < pPost->m_Left - 32.f || Target.m_Pos.x > pPost->m_Right + 32.f;
		if(Beyond && Hook && Dist > 42.f && Target.IsGrounded())
			return EBlockAction::PULL;
		Side = pPost->m_LeftFreeze && pPost->m_RightFreeze ? Forward : pPost->m_LeftFreeze ? -1 : 1;
		Best = (int)std::abs((Side < 0 ? pPost->m_Left : pPost->m_Right) - Target.m_Pos.x) + 16;
		// With ice on both sides a runner going over us still lands in
		// danger. On a one-sided platform keep them in front of us until
		// the simulated hammer arc above reaches the strip.
		if(pPost->m_LeftFreeze && pPost->m_RightFreeze && Dist < 63.f && !Actor.GetReloadTimer() && Actor.IsGrounded() && Target.IsGrounded() &&
			Body.m_Direction * Forward < 0 && Body.m_Vel.x * Forward > -2.f)
			return EBlockAction::PUSH;
		// Don't reel a runner back over the post as it leaves on the
		// open side. Continue to guard the inside of the platform.
		if(Side != Forward && Body.m_Direction == Forward && (Target.m_Pos.x - pPost->m_Centre.x) * Forward > 0.f)
			return Dist < 63.f && Actor.IsGrounded() ? EBlockAction::PUSH : EBlockAction::PRESS;
	}
	else for(int Sign : {Forward, -Forward})
	{
		for(int X = 1; X <= 12; ++X)
		{
			const vec2 Point = Origin + vec2(Sign * X * 32, 0);
			const int Dx = (int)std::abs(Point.x - Target.m_Pos.x) - 16;
			if(Dx >= Best || Point.x < 0 || Point.x >= pMap->GetWidth() * 32 || pMap->CheckPoint(Point))
				break;
			for(int Y : {0, -1, 1, 2, 3, 4, 5})
			{
				const vec2 Cell = Point + vec2(0, Y * 32);
				if(pMap->CheckPoint(Cell))
				{
					if(Y > 0)
						break;
					continue;
				}
				if(!FreezeAt(World, Team, pMap->GetPureMapIndex(Cell)))
					continue;
				const int Cost = Dx + 8 * std::abs(Y);
				if(Cost < Best)
				{
					Side = Sign;
					Best = Cost;
				}
				break;
			}
		}
	}
	if(!Side)
	{
		// On a descent a downward swing can produce a shallow glancing
		// blow. Land alongside the tee first. Keep
		// through-platform hits and verified freeze throws available.
		if(Dist < 112.f && Delta.y > 12.f && !Actor.IsGrounded() && Target.IsGrounded() &&
			!pMap->IntersectLine(Actor.m_Pos, Target.m_Pos, nullptr, nullptr))
			return EBlockAction::PRESS;
		return EBlockAction::CHASE;
	}
	if(Side != Forward)
	{
		if(Hook && Best > (HelpersZone::Aggressive ? 80 : 140) && Best - std::abs(Delta.x) > 52 && std::abs(Delta.y) < 64.f)
			return EBlockAction::DRAG;
		return Dist < 108.f || (Delta.y > 0 && Delta.y < 220 && std::abs(Delta.x) < 90.f) ? EBlockAction::CHANGE_SIDE : EBlockAction::CHASE;
	}
	return EBlockAction::PRESS;
}

bool AledPrediction::GuardNeedsRoom(CGameWorld &World, int Actor, int Main)
{
	const auto *pTarget = World.GetCharacterById(Main);
	const auto *pSelf = World.GetCharacterById(Actor);
	if(!pTarget || !pSelf || !World.Collision())
		return false;
	const float Dx = pTarget->m_Pos.x - pSelf->m_Pos.x;
	if(std::abs(Dx) < 12)
		return false;
	// Pull clear of a vertical strip before closing in. The horizontal
	// component of a hammer would otherwise push the tee straight back in.
	for(int X = 8; X <= 104; X += 16)
	{
		const vec2 Point = pTarget->m_Pos + vec2(Dx < 0 ? -X : X, 0);
		if(World.Collision()->CheckPoint(Point))
			break;
		if(FreezeAt(World, World.m_Teams.Team(Main), World.Collision()->GetPureMapIndex(Point)))
			return true;
	}
	return false;
}

// Find a nearby opening on the current platform. The scan is only a hint:
// GuardMovement still has to prove that the tee can get down and land safely.
static std::optional<float> DropColumn(CGameWorld &World, int Team, vec2 From, vec2 To)
{
	const auto *pCollision = World.Collision();
	if(To.y <= From.y + 64.f || To.y > From.y + 480.f || std::abs(To.x - From.x) > 320.f)
		return std::nullopt;
	std::optional<float> Best;
	float Cost = 1e9f;
	const float Origin = pCollision->GetPos(pCollision->GetPureMapIndex(From)).x;
	for(int Offset = -7; Offset <= 7; ++Offset)
	{
		const float X = Origin + 32.f * Offset;
		const float Score = std::abs(X - From.x) + .75f * std::abs(X - To.x);
		if(Score >= Cost || X < 16 || X >= pCollision->GetWidth() * 32 ||
			pCollision->IsOnGround(vec2(X, From.y), CCharacterCore::PhysicalSize()))
			continue;
		bool Clear = true;
		for(float Y = From.y; Y < To.y - 16.f; Y += 16.f)
		{
			const vec2 Pos(X, Y);
			if(pCollision->TestBox(Pos, CCharacterCore::PhysicalSizeVec2()) || HazardAlong(World, Team, Pos, Pos, true, true, true))
			{
				Clear = false;
				break;
			}
		}
		if(Clear && !pCollision->IntersectLine(From, vec2(X, From.y), nullptr, nullptr))
		{
			Best = X;
			Cost = Score;
		}
	}
	return Best;
}

namespace
{
	struct CGuardTurn
	{
		vec2 m_Pos;
		int m_Exit; // horizontal direction after the climb or drop
	};
	// Broad phase for crowded, flat parts of the map. A continuous floor
	// under the entire corridor and no hazardous tiles above it let us skip
	// replaying every nearby body until touchdown. Recheck on every tick.
	bool GuardClearFloor(const CGameWorld &World, int Team, const CCharacterCore &Core, bool Short = false)
	{
		const auto *pMap = World.Collision();
		const vec2 Pos = Core.m_Pos;
		const int X = (int)Pos.x / 32, Y = (int)Pos.y / 32, Width = pMap->GetWidth();
		// Cover a full walking forecast plus a two-tile margin on either
		// side. Increase the margin at speed and on fast tuning zones.
		const float Speed = std::max({std::abs(Core.m_Vel.x), (float)Core.m_Tuning.m_GroundControlSpeed, (float)Core.m_Tuning.m_AirControlSpeed});
		const int Radius = Short ? 1 + (int)std::ceil(3.f * Speed / 32.f) : 2 + (int)std::ceil(12.f * Speed / 32.f);
		if(X < Radius || X + Radius >= Width || Y < 10)
			return false;
		int Floor = Y + 1;
		while(Floor < pMap->GetHeight() && Floor <= Y + 14 && !pMap->CheckPoint(X * 32 + 16, Floor * 32 + 16))
			++Floor;
		if(Floor >= pMap->GetHeight() || Floor > Y + 14)
			return false;
		for(int Col = X - Radius; Col <= X + Radius; ++Col)
		{
			if(!pMap->CheckPoint(Col * 32 + 16, Floor * 32 + 16))
				return false;
			for(int Row = Y - (Short ? 2 : 10); Row <= Floor; ++Row)
			{
				const int I = Row * Width + Col;
				if(FreezeAt(World, Team, I) || pMap->GetTileIndex(I) == TILE_DEATH || pMap->GetFrontTileIndex(I) == TILE_DEATH ||
					pMap->IsTeleport(I) || pMap->IsEvilTeleport(I) || pMap->IsCheckTeleport(I) || pMap->IsCheckEvilTeleport(I))
					return false;
			}
		}
		return true;
	}

	// Find the first vertical leg of a local detour. A tee under a shelf may
	// have to run *away* from its target to reach the open side. Air cells
	// are only waypoints: the movement probe below decides what is feasible.
	std::optional<CGuardTurn> GuardDetour(const CGameWorld &World, int Team, vec2 From, vec2 To, bool &Sealed)
	{
		const auto *pMap = World.Collision();
		constexpr int Radius = 25, Width = Radius * 2 + 1, Center = Width * Radius + Radius;
		const vec2 Origin = pMap->GetPos(pMap->GetPureMapIndex(From));
		const vec2 Delta = (pMap->GetPos(pMap->GetPureMapIndex(To)) - Origin) / 32.f;
		// The target may be much further away than the local search window.
		// Aim for its side of the window and re-evaluate after the turn.
		const float Extent = std::max(std::abs(Delta.x), std::abs(Delta.y));
		const vec2 Local = Extent > Radius ? Delta * (Radius / Extent) : Delta;
		const vec2 Probe = Extent > Radius ? Origin + Local * 32.f : To;
		const bool Wall = pMap->IntersectLine(From, Probe, nullptr, nullptr);
		if(distance(From, To) < 66.f || (!Wall && !HazardAlong(World, Team, From, Probe, true, true, true)))
			return std::nullopt;
		int End = Center + round_to_int(Local.x) + round_to_int(Local.y) * Width;
		const auto Position = [&](int Index) {
			return Origin + vec2(Index % Width - Radius, Index / Width - Radius) * 32.f;
		};
		std::array<int, Width * Width> aParent;
		aParent.fill(-1);
		std::array<int, Width * Width> aQueue;
		aParent[Center] = aQueue[0] = Center;
		int Tail = 1;
		const int Side = Delta.x < 0 ? -1 : 1;
		for(int Head = 0; Head < Tail && aParent[End] == -1; ++Head)
		{
			const int Index = aQueue[Head];
			for(int Step : {Side, -Side, -Width, Width})
			{
				const int Next = Index + Step;
				if(!in_range(Next, Width * Width - 1) || aParent[Next] != -1 ||
					(std::abs(Step) == 1 && Next / Width != Index / Width))
					continue;
				const vec2 Pos = Position(Next);
				if(Pos.x < 0 || Pos.y < 0 || Pos.x >= pMap->GetWidth() * 32 || Pos.y >= pMap->GetHeight() * 32 ||
					pMap->CheckPoint(Pos) || HazardAlong(World, Team, Pos, Pos, true, true, true))
				{
					aParent[Next] = -2;
					continue;
				}
				aParent[Next] = Index;
				aQueue[Tail++] = Next;
			}
		}
		if(aParent[End] < 0)
		{
			// An unreachable local tile is a dead end. For a distant target
			// the projection itself can be inside stone; use a reachable cell
			// along the same boundary of the search window instead.
			if(Extent <= Radius)
			{
				Sealed = Wall;
				return std::nullopt;
			}
			const int Edge = End;
			End = Center;
			const int Along = std::abs(Delta.x) >= std::abs(Delta.y) ? Width : 1;
			for(int N = 1; N <= Radius && End == Center; ++N)
				for(int Sign : {-1, 1})
				{
					const int I = Edge + Sign * N * Along;
					if(in_range(I, Width * Width - 1) && (Along == Width || I / Width == Edge / Width) && aParent[I] >= 0)
					{
						End = I;
						break;
					}
				}
			if(End == Center)
			{
				Sealed = Wall;
				return std::nullopt;
			}
		}
		std::optional<CGuardTurn> Turn;
		int NextStep = 0;
		for(int I = End; I != Center; I = aParent[I])
		{
			const int Step = I - aParent[I];
			if(std::abs(Step) == Width && Step != NextStep)
				Turn = CGuardTurn{Position(I), NextStep};
			NextStep = Step;
		}
		return Turn;
	}

	// Aim at the upper lip first, then search for an overhead anchor. Trace
	// the quantized input and reject nohook, hook teleports and intervening tees.
	std::optional<vec2> GuardAnchor(CGameWorld &World, CCharacter &Actor, vec2 Destination, int Exit)
	{
		const auto &Body = *Actor.Core();
		const vec2 Pos = Body.m_Pos;
		if(Body.m_HookState == HOOK_GRABBED)
		{
			if(Body.HookedPlayer() < 0 && Body.m_HookPos.y < Pos.y - 46.f)
				return Body.m_HookPos - Pos;
			return std::nullopt;
		}
		if(Body.m_HookState == HOOK_FLYING)
			return Body.m_HookDir.y < -.25f ? std::optional<vec2>(Body.m_HookDir * 512.f) : std::nullopt;
		if(Body.m_HookState != HOOK_IDLE || Body.m_Tuning.m_HookDragAccel <= 0)
			return std::nullopt;
		const float Reach = (float)Body.m_Tuning.m_HookLength - 4.f;
		if(Reach < 60.f)
			return std::nullopt;
		const vec2 Lip = Destination + vec2(Exit * 17.f, 22.f) - Pos;
		// On tall cliffs the upper lip can be outside the hook's range. Aim
		// lower on the same face, then cast again as the tee rises.
		const vec2 Face(Lip.x, -Reach * .76f);
		for(vec2 Ray : {Lip, Lip + vec2(Exit * 4.f, 16.f), Face, vec2(0, -1), vec2(.25f, -1.f), vec2(-.25f, -1.f), vec2(.65f, -1.f), vec2(-.65f, -1.f)})
		{
			const vec2 Raw = normalize(Ray) * 512.f;
			const vec2 Aim(round_to_int(Raw.x), round_to_int(Raw.y));
			vec2 Hit, Contact;
			int Tele = 0;
			if(World.Collision()->IntersectLineTeleHookFast(Pos, Pos + normalize(Aim) * Reach, &Hit, nullptr, &Tele) != TILE_SOLID ||
				Hit.y > Pos.y - 60.f || (!Body.m_HookHitDisabled && Body.m_Tuning.m_PlayerHooking &&
					World.IntersectCharacter(Pos, Hit, 2.f, Contact, &Actor, Actor.GetCid())))
				continue;
			return Aim;
		}
		return std::nullopt;
	}
}

void AledPrediction::GuardMovement(CGameWorld &World, int Actor, int Target, float StandDistance, CNetObj_PlayerInput &Input, bool Pull,
	const vec2 *pWaypoint, EBlockAction Action, const HelpersZone::CPlatform *pPost)
{
	bool ChangeSide = Action == EBlockAction::CHANGE_SIDE;
	auto *pSelf = World.GetCharacterById(Actor);
	auto *pOther = World.GetCharacterById(Target);
	if(!pSelf || (!pOther && Target != -1) || !World.Collision())
		return;
	const int Team = pSelf->Team();
	const int Retreat = RetreatDirection(World, Actor, Input);
	const bool Grounded = pSelf->IsGrounded();
	const bool Moving = pOther || pWaypoint;
	const vec2 Destination = pWaypoint ? *pWaypoint : pOther ? pOther->m_Pos : pSelf->m_Pos;
	const bool Cover = Action == EBlockAction::COVER || (pPost && !World.Collision()->IntersectLine(pSelf->m_Pos, Destination, nullptr, nullptr));
	auto Drop = Moving && !Cover && !pPost && !Retreat && !Input.m_Hook && Grounded ? DropColumn(World, Team, pSelf->m_Pos, Destination) : std::nullopt;
	const auto Align = [](const CCharacterCore &Body, float X) {
		const float Remaining = X - Body.m_Pos.x;
		if(std::abs(Remaining) <= 1.f || (Remaining * Body.m_Vel.x > 0.f && std::abs(Remaining) <= std::abs(Body.m_Vel.x) + 1.f))
			return 0;
		return Remaining < 0 ? -1 : 1;
	};
	const float Dx = Moving ? Destination.x - pSelf->m_Pos.x + (pOther && !pWaypoint ? pOther->Core()->m_Vel.x * 3 : 0.f) : (float)Input.m_Direction;
	const int Toward = (Moving || Input.m_Direction ? Dx : pSelf->Core()->m_Vel.x) < 0 ? -1 : 1;
	// A hook stops pulling at 42 px. Create room on the safe side and lift
	// a tee out of a horizontal strip, instead of pinning it at our feet.
	const float Travel = std::min(184.f, (float)pSelf->Core()->m_Tuning.m_HookLength * .65f);
	const bool MakeRoom = Pull && Input.m_Hook && std::abs(Dx) < Travel && std::abs(Destination.y - pSelf->m_Pos.y) < 48;
	if(Action == EBlockAction::PRESS)
		StandDistance = 0.f;
	int Walk = Retreat ? Retreat : MakeRoom ? -Toward : (std::abs(Dx) > StandDistance ? Toward : 0);
	if(pPost && !Retreat && Action == EBlockAction::PUSH && Grounded)
		Walk = 0;
	// While passing over an opponent, land beside them. Centring the tee
	// over their head can leave both bouncing in place indefinitely.
	if(Action == EBlockAction::PRESS && !Retreat && !Grounded && Destination.y > pSelf->m_Pos.y + 16.f)
	{
		StandDistance = 48.f;
		const float Lead = std::abs(Dx) - pSelf->Core()->m_Vel.x * Toward * 5.f;
		Walk = Lead < 38.f ? -Toward : Lead > 54.f ? Toward : 0;
	}
	bool Climb = Moving && !Cover && (Destination.y < pSelf->m_Pos.y - 52 ||
		(Walk && World.Collision()->CheckPoint(pSelf->m_Pos + vec2(22 * Walk, 0))));
	const auto &Core = *pSelf->Core();
	bool Sealed = false;
	auto Turn = Moving && !Cover && !Retreat && !Input.m_Hook && !Drop && !Pull ? GuardDetour(World, Team, Core.m_Pos, Destination, Sealed) : std::nullopt;
	if(pPost && Turn && (Turn->m_Pos.x < pPost->m_Left || Turn->m_Pos.x > pPost->m_Right || Turn->m_Pos.y > pPost->m_Centre.y + 16.f))
		Turn.reset();
	if(Sealed && Walk && World.Collision()->CheckPoint(Core.m_Pos + vec2(22 * Walk, 0)))
	{
		Walk = 0;
		Climb = false;
		ChangeSide = false;
	}
	// Keep guarding a nearby partner if the only way down is a distant
	// edge. Long climbs and routes to opponents or marked zones stay open.
	if(Turn && pOther && pOther->m_IsLocal && !pWaypoint && Turn->m_Pos.y > Core.m_Pos.y &&
		(Turn->m_Pos.x < std::min(Core.m_Pos.x, Destination.x) - 224.f || Turn->m_Pos.x > std::max(Core.m_Pos.x, Destination.x) + 224.f))
		Turn.reset();
	const vec2 Goal = Turn ? Turn->m_Pos : Destination;
	const float Rise = Core.m_Pos.y - Goal.y;
	if(Turn)
	{
		const float ToCorner = Goal.x - Core.m_Pos.x;
		Walk = Align(Core, Goal.x);
		Climb = Rise > 16 && std::abs(ToCorner) < (Rise > 125.f ? 125.f : 64.f);
		if(Rise < -32.f && Grounded)
			Drop = Goal.x;
		// Clear the underside with the whole tee before jumping back in.
		for(int Side : {-1, 1})
		{
			const vec2 Start = Core.m_Pos + vec2(Side * 14, 0);
			if(Climb && World.Collision()->IntersectLine(Start, vec2(Start.x, Goal.y), nullptr, nullptr))
			{
				Climb = false;
				Walk = ToCorner < 0 ? -1 : 1;
			}
		}
		if(Climb && std::abs(ToCorner) < 32.f && Turn->m_Exit)
		{
			const vec2 Side = Core.m_Pos + vec2(Turn->m_Exit * 22, 0);
			if(World.Collision()->CheckPoint(Side) || Rise < 18.f)
				Walk = Turn->m_Exit;
			else if(std::abs(ToCorner) <= 12.f)
				Walk = std::abs(Core.m_Vel.x) < 1.f ? 0 : Core.m_Vel.x < 0 ? 1 : -1;
		}
	}
	// A body in the walking lane can stop the approach even on flat tiles.
	// Keep the nearest contacts and incoming hooks in a private core world.
	constexpr int MaxContacts = 3;
	std::array<int, MaxContacts + 2> aIds{Actor, Target};
	std::array<float, MaxContacts> aCosts{};
	const int FirstContact = 1 + (pOther != nullptr);
	int Contacts = 0;
	bool Blocked = false;
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		const auto *pChar = World.GetCharacterById(Id);
		if(!pChar || Id == Actor || Id == Target || !pSelf->CanCollide(Id))
			continue;
		const vec2 Delta = pChar->m_Pos - Core.m_Pos;
		const bool Incoming = pChar->Core()->HookedPlayer() == Actor;
		const float Cost = Incoming ? -1.f : length_squared(Delta);
		if(Cost > 112.f * 112.f)
			continue;
		Blocked |= Walk && Delta.x * Walk > 0 && Delta.x * Walk < 52 && std::abs(Delta.y) < 28.f &&
			Core.m_Tuning.m_PlayerCollision && !Core.m_CollisionDisabled && !pChar->Core()->m_CollisionDisabled;
		int Index = Contacts;
		while(Index && Cost < aCosts[Index - 1])
			--Index;
		if(Index == MaxContacts)
			continue;
		Contacts = std::min(Contacts + 1, MaxContacts);
		for(int I = Contacts - 1; I > Index; --I)
		{
			aCosts[I] = aCosts[I - 1];
			aIds[FirstContact + I] = aIds[FirstContact + I - 1];
		}
		aCosts[Index] = Cost;
		aIds[FirstContact + Index] = Id;
	}
	const int Count = FirstContact + Contacts;
	// A covering tee never has to jump after the target. Only skip the
	// rollout over a continuous safe floor with room to brake, checking
	// again every tick. Keep the full simulation near ledges and hooks.
	if(Cover && !pPost && !Retreat && (!Contacts || aCosts[0] >= 0.f) && std::abs(Core.m_Vel.x) <= 12.f &&
		std::abs(Core.m_Vel.y) <= 16.f && GuardClearFloor(World, Team, Core, true))
	{
		Input.m_Direction = Blocked ? 0 : Walk;
		return;
	}
	if(ChangeSide && !Retreat && !Turn)
		Walk = Toward;
	if(pPost && !Retreat)
	{
		if(Action == EBlockAction::PRESS && pOther && Grounded && pOther->IsGrounded() && pPost->m_LeftFreeze != pPost->m_RightFreeze)
		{
			const int Side = pPost->m_RightFreeze ? 1 : -1;
			if(pOther->Core()->m_Direction == -Side && (Destination.x - Core.m_Pos.x) * Side > 0.f)
			{
				// At contact both tees accelerating into one another rebound
				// equally. Absorb our recoil, then close the gap again. Use
				// the actual separation here: velocity lead can flip the sign.
				const float V = Core.m_Vel.x * Side;
				const float Accel = Core.m_Tuning.m_GroundControlAccel;
				constexpr float Contact = CCharacterCore::PhysicalSize() * 1.25f;
				Walk = V < -2.f * Accel ? 0 : Side;
				if(length_squared(Destination - Core.m_Pos) < Contact * Contact && V < .75f * Accel && pOther->Core()->m_Vel.x * Side < 2.f * Accel)
					Walk = V < 0.f ? 0 : -Side;
			}
		}
		// Aim and hook at the real tee, but approach only as far as the
		// last safe tile on our own platform. Allow room to coast to a stop.
		const float Stop = Core.m_Pos.x + Core.m_Vel.x * (Grounded ? 1.f : 3.f);
		if((Walk < 0 && Stop <= pPost->m_Left) || (Walk > 0 && Stop >= pPost->m_Right))
			Walk = 0;
		if(Core.m_Pos.x < pPost->m_Left - 8.f || Core.m_Pos.x > pPost->m_Right + 8.f)
			Walk = Core.m_Pos.x < pPost->m_Left ? 1 : -1;
		if(!pOther && !Climb && !Turn && !ChangeSide && Grounded && (!Contacts || aCosts[0] >= 0.f) && std::abs(Core.m_Vel.x) <= 12.f && GuardClearFloor(World, Team, Core, true))
		{
			Input.m_Direction = Blocked ? 0 : Walk;
			return;
		}
	}
	const bool Hop = ChangeSide || (Blocked && !Cover && Moving && !Pull && !Input.m_Hook && std::abs(Dx) > 64.f);
	const bool AirJump = !Grounded && Climb && Rise > 48.f && Core.m_Vel.y >= -2.f && !(Core.m_Jumped & 3);
	const bool Jump = !Retreat && (AirJump || (Grounded && (Climb || Hop || (!pPost && Pull && Input.m_Hook && Destination.y > pSelf->m_Pos.y + 14 && std::abs(Dx) < 80))));
	if(!Drop && !Retreat && !Turn && !Pull && Contacts && aCosts[0] >= 0.f &&
		!(HelpersZone::Aggressive && pOther && !pOther->m_IsLocal && Action == EBlockAction::CHASE) &&
		std::abs(Core.m_Vel.x) <= 13.f && std::abs(Core.m_Vel.y) <= 16.f && GuardClearFloor(World, Team, Core))
	{
		Input.m_Direction = Walk;
		Input.m_Jump = Jump;
		return;
	}
	if(Grounded && !Walk && !Jump && !Input.m_Hook && !Drop && !Contacts && !pOther && std::abs(Core.m_Vel.x) < .01f && std::abs(Core.m_Vel.y) <= .5f)
	{
		Input.m_Direction = 0;
		return;
	}
	CWorldCore Probe;
	Probe.m_vSwitchers = World.m_Core.m_vSwitchers;
	constexpr int Horizon = 12;
	constexpr int LandingLimit = 96;
	// A landing below both platforms can leave us trapped under the route.
	const float LowestLanding = pPost ? pPost->m_Centre.y + 16.f : std::max(pSelf->m_Pos.y, Destination.y) + 64.f;
	// On an open fighting lane compare short native forecasts instead of
	// accepting the first survivable direction. This is shared by Helpers and
	// Bodyguard, including the latter's exclusive input slot. Traversal, posts,
	// rescue and proven throws retain their dedicated controllers.
	const bool Tactical = HelpersZone::Aggressive && pOther && !pOther->m_IsLocal && !pOther->m_FreezeTime &&
		Action == EBlockAction::CHASE && !pPost && !pWaypoint && !Retreat && !Turn && !Drop && !Pull && !Climb &&
		Grounded && std::abs(Destination.y - Core.m_Pos.y) < 64.f &&
		// Match the full twelve-tick forecast, not the short covering probe.
		// Otherwise "stand still" wins before a pit and bypasses the existing
		// run-up/jump/landing controller indefinitely.
		GuardClearFloor(World, Team, Core);
	const bool Experience = Tactical && HelpersZone::Combat.Active(World, Actor);
	const auto ExperienceKey = HelpersZone::CRouteMemory::Key(World.Collision()->GetPureMapIndex(Core.m_Pos), Destination - Core.m_Pos, Grounded, Core.m_Vel.y);
	const auto ExperienceScores = Experience ? HelpersZone::Combat.Scores(ExperienceKey) : HelpersZone::CRouteMemory::TScores{};
	int BestLife = -1;
	float BestScore = -1e9f;
	bool BestSafe = false;
	const auto Original = Input;
	auto Try = [&](int Dir, int JumpNow, int Hook, bool CheckLanding = false, bool Descend = false, const vec2 *pAnchor = nullptr, int Runup = 0) {
		CCharacterCore aBody[MaxContacts + 2];
		std::array<CCharacterCore *, MaxContacts + 2> apActive;
		int Active = Count;
		for(int i = 0; i < Count; ++i)
		{
			auto *pChar = World.GetCharacterById(aIds[i]);
			auto &Body = aBody[i];
			Body = *pChar->Core();
			Body.SetCoreWorld(&Probe, World.Collision(), World.Teams());
			Body.SetAntiPingInterfereCallback([](int, bool) {});
			if(pChar->m_FreezeTime || Body.m_DeepFrozen || Body.m_LiveFrozen)
				Body.m_Input = {};
			apActive[i] = Probe.m_apCharacters[aIds[i]] = &Body;
		}
		auto &Self = aBody[0];
		Self.m_Input = Original;
		Self.m_Input.m_Direction = Dir;
		Self.m_Input.m_Jump = JumpNow;
		Self.m_Input.m_Hook = Hook;
		if(pAnchor)
			AimAt(Self.m_Input, *pAnchor, vec2(0, 0));
		bool Attached = false;
		int Life = 0;
		int GroundTicks = 0;
		bool TookOff = false;
		int Limit = CheckLanding ? LandingLimit : Horizon;
		bool Safe = false;
		float TacticalScore = -1e9f;
		for(; Life < Limit; ++Life)
		{
			const vec2 Prev = Self.m_Pos;
			if(Runup && Life == Runup)
			{
				if(!World.Collision()->IsOnGround(Prev, CCharacterCore::PhysicalSize()))
					return false;
				Self.m_Input.m_Jump = 1;
			}
			// Resolve the whole crowd for the short forecast. Beyond that,
			// holding every neighbour's input can pin a tee on a speculative
			// stack indefinitely. Require a landing on the map, keeping the
			// momentum from contacts and both ends of any live hook.
			if(Life == Horizon && Contacts >= 2 && Self.m_HookState != HOOK_FLYING)
			{
				Active = 1;
				for(int i = 1; i < Count; ++i)
				{
					if(Self.HookedPlayer() == aIds[i] || aBody[i].HookedPlayer() == Actor)
						apActive[Active++] = &aBody[i];
					else
						Probe.m_apCharacters[aIds[i]] = nullptr;
				}
			}
			for(int i = 0; i < Active; ++i)
				apActive[i]->Tick(true);
			for(int i = 0; i < Active; ++i)
			{
				apActive[i]->Move();
				apActive[i]->Quantize();
			}
			if(HazardAlong(World, Team, Prev, Self.m_Pos, true, true, true))
				break;
			if(Grounded && Self.m_Pos.y > LowestLanding)
				break;
			Self.m_Input.m_Jump = 0;
			if(Tactical && Life + 1 == Horizon)
			{
				const auto &Other = aBody[1];
				const float Separation = distance(Self.m_Pos, Other.m_Pos);
				const float Closing = std::abs(Self.m_Vel.x - Other.m_Vel.x);
				const float Near = Separation < StandDistance + 64.f ? 2.5f : .25f;
				// Predict the moving opponent, and brake alongside them while
				// reloading rather than rushing through their previous position.
				TacticalScore = -std::abs(Separation - StandDistance) - Near * Closing - 15.f * JumpNow;
			}
			// Simulate braking at a waypoint. Continuing for all twelve ticks
			// would reject otherwise reachable points near a platform edge.
			if(pWaypoint && !Turn && !Retreat && !Hook && !CheckLanding && Dir && (Destination.x - Self.m_Pos.x) * Dir <= StandDistance)
				Self.m_Input.m_Direction = 0;
			if(pPost && !Retreat && ((Dir < 0 && Self.m_Pos.x <= pPost->m_Left) || (Dir > 0 && Self.m_Pos.x >= pPost->m_Right)))
				Self.m_Input.m_Direction = 0;
			if(pAnchor && Self.m_Input.m_Hook)
			{
				if(Self.HookedPlayer() >= 0)
					return false;
				Attached |= Self.m_HookState == HOOK_GRABBED;
				if(Life >= 9 || (Climb && Self.m_Pos.y - Goal.y < 48.f) || (Attached && Self.m_HookPos.y >= Self.m_Pos.y - 46.f))
					Self.m_Input.m_Hook = 0;
			}
			// A drop can take much longer than the short walking forecast.
			// Before leaving firm ground, check where the tee would land.
			if(!CheckLanding && Life + 1 == Horizon)
			{
				if(std::abs(Self.m_Vel.y) <= .5f && World.Collision()->IsOnGround(Self.m_Pos, CCharacterCore::PhysicalSize()))
				{
					Safe = true;
					break;
				}
				Limit = LandingLimit;
			}
			if(Limit == LandingLimit)
			{
				TookOff |= !CheckLanding || (Descend ? Self.m_Pos.y > pSelf->m_Pos.y + 32.f : Self.m_Pos.y < pSelf->m_Pos.y - 16.f);
				const bool Ground = World.Collision()->IsOnGround(Self.m_Pos, CCharacterCore::PhysicalSize());
				// IsOnGround also sees the side of a platform as we fall past it.
				// Rounding leaves a half-tick of gravity on alternate floor ticks.
				const bool Settled = Self.m_Vel.y == 0.f || (GroundTicks && std::abs(Self.m_Vel.y) <= .5f);
				GroundTicks = TookOff && Ground && Settled ? GroundTicks + 1 : 0;
				const float Remaining = ((pOther && !pWaypoint ? aBody[1].m_Pos.x : Destination.x) - Self.m_Pos.x) * Dir;
				if(Descend)
					Self.m_Input.m_Direction = GroundTicks ? 0 : Align(Self, *Drop);
				else if(!Hook && !Retreat)
					Self.m_Input.m_Direction = Remaining > StandDistance && !GroundTicks && (!pPost ||
						(Dir > 0 ? Self.m_Pos.x < pPost->m_Right : Self.m_Pos.x > pPost->m_Left)) ? Dir : 0;
				if(GroundTicks >= 4)
				{
					Safe = !CheckLanding || Descend || (Self.m_Pos.x - pSelf->m_Pos.x) * Dir > 48.f;
					break;
				}
			}
		}
		if((CheckLanding && !Safe) || (pAnchor && (!Safe || !Attached)))
			return false;
		const auto Style = Hook ? HelpersZone::CRouteMemory::HOOK : !Dir || Dir * Core.m_Vel.x < -1.f ? HelpersZone::CRouteMemory::BRAKE : HelpersZone::CRouteMemory::APPROACH;
		const float Score = Tactical ? TacticalScore + .25f * ExperienceScores[Style] : -distance(Self.m_Pos, pOther ? aBody[1].m_Pos : Destination) - 15.0f * JumpNow - 6.0f * Hook;
		const bool Better = Tactical ? (Safe && (!BestSafe || Score > BestScore)) ||
			(!Safe && !BestSafe && (Life > BestLife || (Life == BestLife && Score > BestScore))) :
			Safe || Life > BestLife || (Life == BestLife && Score > BestScore);
		if(Better)
		{
			BestSafe = Safe;
			BestLife = Life;
			BestScore = Score;
			Input.m_Direction = Dir;
			Input.m_Jump = JumpNow;
			Input.m_Hook = Hook;
			if(pAnchor)
				AimAt(Input, *pAnchor, vec2(0, 0));
		}
		return Safe;
	};
	if(Tactical)
	{
		// Six short choices at most, independent of render FPS and crowd size.
		// Each includes collision contacts and proves the actor's landing.
		for(int Hook : {Original.m_Hook, 0})
		{
			for(int Direction : {Walk, 0, -Walk})
			{
				Try(Direction, 0, Hook);
				if(!Walk)
					break;
			}
			if(!Original.m_Hook)
				break;
		}
		if(BestSafe)
		{
			if(Experience)
				HelpersZone::Combat.Record(Actor, World.GameTick(), ExperienceKey, Core.m_Pos, Destination,
					Input.m_Hook ? HelpersZone::CRouteMemory::HOOK : !Input.m_Direction || Input.m_Direction * Core.m_Vel.x < -1.f ? HelpersZone::CRouteMemory::BRAKE : HelpersZone::CRouteMemory::APPROACH, Target);
			return;
		}
	}
	if(Drop && Try(Align(*pSelf->Core(), *Drop), 0, 0, true, true))
		return;
	const bool Cast = Climb && !Retreat && !Original.m_Hook && Rise > (Core.m_HookState == HOOK_IDLE ? 125.f : 48.f);
	const bool Step = Turn && Jump && Grounded && Walk;
	// Rank only physically available options. Learning never changes the
	// target, a combat input, the hazard checks or the landing requirement.
	if((Climb || Turn) && !Retreat && !Drop && !Pull && !Original.m_Hook && Action == EBlockAction::CHASE &&
		HelpersZone::Routes.Active(World, Actor))
	{
		using CMemory = HelpersZone::CRouteMemory;
		const auto Key = CMemory::Key(World.Collision()->GetPureMapIndex(Core.m_Pos), Goal - Core.m_Pos, Grounded, Core.m_Vel.y);
		const auto Scores = HelpersZone::Routes.Scores(Key);
		std::array<CMemory::EMove, 3> aOptions{CMemory::HOOK, CMemory::JUMP, CMemory::WALK};
		std::sort(aOptions.begin(), aOptions.end(), [&](auto A, auto B) { return Scores[A] == Scores[B] ? A > B : Scores[A] > Scores[B]; });
		for(auto Move : aOptions)
		{
			if(Move == CMemory::HOOK)
			{
				if(!Cast)
					continue;
				const auto Anchor = GuardAnchor(World, *pSelf, Goal, Turn ? Turn->m_Exit : 0);
				if(!Anchor || !Try(Walk, Jump, 1, false, false, &*Anchor))
					continue;
			}
			else if(Move == CMemory::JUMP ? !Jump || !Try(Walk, 1, 0) : (Jump && !Step) || !Try(Walk, 0, 0))
				continue;
			HelpersZone::Routes.Record(Actor, World.GameTick(), Key, Core.m_Pos, Goal, Move);
			return;
		}
	}
	else
	{
		if(Cast)
		{
			const auto Anchor = GuardAnchor(World, *pSelf, Goal, Turn ? Turn->m_Exit : 0);
			if(Anchor && Try(Walk, Jump, 1, false, false, &*Anchor))
				return;
		}
		if(Try(Walk, Jump, Original.m_Hook))
			return;
		if(Step && Try(Walk, 0, 0))
			return;
	}
	// Only spend the longer rollout at an actual obstruction. A jump is
	// useful for traversal only when it reaches stable ground beyond it.
	if(Moving && !Cover && !Jump && !Retreat && !Pull && !Original.m_Hook && Walk && Grounded)
	{
		if(Try(Walk, 1, 0, true))
			return;
		// A standing jump can fall short of the opposite bank. Take a step
		// only after verifying a run-up, a ground jump and a stable landing.
		for(int Lead : {2, 5, 8})
			if(Try(Walk, 0, 0, true, false, nullptr, Lead))
				return;
	}
	// A stopped or reversed approach takes priority over a blind leap.
	if(Original.m_Hook && (Try(0, 0, 1) || Try(-Toward, 0, 1)))
		return;
	if(Try(0, 0, 0) || Try(-Toward, 0, 0))
		return;
	// No safe coast or brake. A falling tee may have already used its air
	// jump. A ceiling or wall hook can still arrest the fall.
	if(!Grounded && Core.m_Vel.y > 0.f)
	{
		const auto Anchor = GuardAnchor(World, *pSelf, Core.m_Pos - vec2(0, 200), 0);
		if(Anchor && (Try(Walk, 0, 1, false, false, &*Anchor) || Try(-Toward, 0, 1, false, false, &*Anchor)))
			return;
	}
	if(Try(Toward, 1, 0) || Try(0, 1, 0))
		return;
	Try(-Toward, 1, 0);
}

bool CAvoidFreeze::CWorld::OnUnfreezeTile() const
{
	if(!m_pLocal)
		return false;
	// Raw game-layer tile: GetCollisionAt filters out the unfreeze tile.
	const vec2 Pos((float)(int)m_pLocal->m_Pos.x, (float)(int)m_pLocal->m_Pos.y);
	const CCollision *pCollision = m_World.Collision();
	const int Index = pCollision->GetPureMapIndex(Pos);
	return pCollision->GetTileIndex(Index) == TILE_UNFREEZE || pCollision->GetFrontTileIndex(Index) == TILE_UNFREEZE;
}

vec2 CAvoidFreeze::CWorld::Position() const
{
	return m_pLocal ? m_pLocal->m_Pos : vec2(0.0f, 0.0f);
}

float CAvoidFreeze::CWorld::HookLength() const
{
	return m_pLocal ? (float)m_pLocal->Core()->m_Tuning.m_HookLength : 380.0f;
}

std::optional<vec2> CAvoidFreeze::CWorld::HookPoint(vec2 Aim) const
{
	if(!m_pLocal)
		return std::nullopt;
	const vec2 QuantizedAim((float)(int)Aim.x, (float)(int)Aim.y);
	if(QuantizedAim == vec2(0.0f, 0.0f))
		return std::nullopt;
	const vec2 To = m_pLocal->m_Pos + normalize(QuantizedAim) * (HookLength() - 28.0f);
	vec2 HitPos = To;
	// The reference tests the live interpolated characters before tracing the
	// map, so the speculative world cannot hide a body in the way.
	if(m_pGame)
	{
		if(m_pGame->IntersectCharacter(m_pLocal->m_Pos, To, HitPos, m_LocalId) != -1)
			return std::nullopt;
	}
	else if(const_cast<CGameWorld &>(m_World).IntersectCharacter(m_pLocal->m_Pos, To, 0.0f, HitPos, m_pLocal, m_LocalId) != nullptr)
	{
		return std::nullopt;
	}
	int TeleNumber = 0;
	const int Hit = const_cast<CGameWorld &>(m_World).Collision()->IntersectLineTeleHook(m_pLocal->m_Pos, To, &HitPos, nullptr, &TeleNumber);
	if(Hit == TILE_SOLID && HitPos != vec2(0.0f, 0.0f))
		return HitPos;
	return std::nullopt;
}

CNetObj_PlayerInput CAvoidFreeze::Action(const CNetObj_PlayerInput &Input, int Direction, int Hook) const
{
	CNetObj_PlayerInput Result = Input;
	Result.m_Direction = Direction;
	Result.m_Hook = Hook;
	// Release the jump in future steering steps so a new press can register.
	Result.m_Jump = 0;
	return Result;
}

int CAvoidFreeze::ConstantLife(const CWorld &World, const CNetObj_PlayerInput &Input, int CheckTicks)
{
	CWorld Copy(World);
	if(!Copy.Valid())
		return -5;
	for(int Tick = 0; Tick <= CheckTicks; ++Tick)
	{
		Copy.Tick(Input);
		if(Copy.Frozen())
			return Tick;
	}
	return SPlan::SAFE;
}

int CAvoidFreeze::SequenceLife(const CWorld &World, const std::vector<CNetObj_PlayerInput> &vInputs)
{
	CWorld Copy(World);
	if(!Copy.Valid())
		return -5;
	for(size_t Tick = 0; Tick < vInputs.size(); ++Tick)
	{
		Copy.Tick(vInputs[Tick]);
		if(Copy.Frozen())
			return (int)Tick;
	}
	return (int)vInputs.size();
}

CAvoidFreeze::SPlan CAvoidFreeze::Greedy(const CWorld &World, CNetObj_PlayerInput Input, int CheckTicks,
	std::optional<vec2> Anchor, int Budget)
{
	CWorld Copy(World);
	SPlan Result;
	if(!Copy.Valid())
		return Result;
	if(Budget <= 0)
		Budget = World.SearchBudget();
	Result.m_vInputs.reserve(CheckTicks + 1);
	// The order is part of KRX's tie-breaking.
	static constexpr int ACTIONS[][2] = {{0, 0}, {0, 1}, {1, 0}, {-1, 0}, {1, 1}, {-1, 1}};
	for(int Tick = 0, Remaining = CheckTicks; Tick <= CheckTicks; ++Tick, --Remaining)
	{
		if(Anchor && *Anchor != vec2(0.0f, 0.0f))
			AimAt(Input, *Anchor, Copy.Position());
		if(Tick > 0)
		{
			int BestLife = -1;
			CNetObj_PlayerInput BestInput{};
			for(const auto &Next : ACTIONS)
			{
				const CNetObj_PlayerInput Candidate = Action(Input, Next[0], Next[1]);
				const int Life = ConstantLife(Copy, Candidate, Remaining);
				Budget -= std::min(Life, Remaining) + 1;
				if(Life > BestLife)
				{
					BestInput = Candidate;
					BestLife = Life;
				}
				if(Life > Remaining || Budget <= 0)
					break;
			}
			Input = BestInput;
			if(BestLife > Remaining)
			{
				Result.m_vInputs.insert(Result.m_vInputs.end(), Remaining + 1, Input);
				Result.m_Life = SPlan::SAFE;
				return Result;
			}
			if(Budget <= 0 || BestLife <= 0)
			{
				// Only credit the prefix that was actually simulated. Running out
				// of work must never turn an incomplete path into a safe result.
				Result.m_vInputs.insert(Result.m_vInputs.end(), std::max(0, BestLife), Input);
				Result.m_Life = (int)Result.m_vInputs.size();
				return Result;
			}
		}
		Copy.Tick(Input);
		if(Copy.Frozen())
		{
			Result.m_Life = Tick;
			return Result;
		}
		Result.m_vInputs.push_back(Input);
	}
	Result.m_Life = SPlan::SAFE;
	return Result;
}

std::vector<CNetObj_PlayerInput> CAvoidFreeze::AimCandidates(const CWorld &World, const CNetObj_PlayerInput &Input, vec2 MouseAim)
{
	std::vector<CNetObj_PlayerInput> vResult;
	m_AssistPoint.reset();
	m_AutoAimPoint.reset();
	if(!m_Settings.m_Aim || (!m_Settings.m_AimAssist && !m_Settings.m_AutoAim))
	{
		return vResult;
	}
	if(!World.Valid() || Input.m_Hook == 1)
		return vResult;

	CNetObj_PlayerInput BestAssist = Input;
	CNetObj_PlayerInput BestAuto = Input;
	BestAssist.m_Hook = 1;
	BestAuto.m_Hook = 1;
	int AssistLife = -1;
	int AutoLife = -1;
	const auto OutputsFixed = [&] { return AssistLife == SPlan::SAFE && AutoLife == SPlan::SAFE; };
	float AssistDot = -20.0f;
	const vec2 Mouse = normalize(InputAim(Input));
	float Fov = (float)m_Settings.m_Fov * pi / 180.0f;
	if(m_Settings.m_Fov == 360)
		Fov = 2.0f * pi;
	const int Angles = std::max(1, m_Settings.m_Angles);
	const float Step = Fov / (float)Angles;
	const int Probes = std::min(50, 300 / Angles);
	const float Center = angle(MouseAim);
	const float Radius = World.HookLength() - 28.0f;
	if(Radius <= 0.0f)
		return vResult;
	int Budget = World.SearchBudget();
	for(int i = 0; i < Angles && !OutputsFixed() && Budget > 0; ++i)
	{
		// Scan the closest sectors first, alternating sides of the cursor.
		const int Sector = Angles / 2 + (i % 2 == 0 ? i / 2 : -(i + 1) / 2);
		const float Angle = Center - Fov * 0.5f + Step * Sector;
		std::optional<vec2> Aim;
		vec2 Hit;
		for(int Probe = 0; Probe < Probes; ++Probe)
		{
			const float Offset = ((float)Probe + 0.5f) / Probes;
			const vec2 Candidate = direction(Angle + (Sector < Angles / 2 ? 1.0f - Offset : Offset) * Step) * Radius;
			const auto Point = World.HookPoint(Candidate);
			if(Point && *Point != vec2(0.0f, 0.0f))
			{
				Hit = Candidate;
				Aim = Point;
				break;
			}
		}
		if(!Aim)
			continue;
		for(const int Direction : {-1, 0, 1})
		{
			if(OutputsFixed())
				break;
			CNetObj_PlayerInput Candidate = Input;
			Candidate.m_Direction = Direction;
			Candidate.m_TargetX = (int)Hit.x;
			Candidate.m_TargetY = (int)Hit.y;
			Candidate.m_Hook = 1;
			const float Dot = dot(normalize(Hit), Mouse);
			if(AutoLife == SPlan::SAFE && !(Dot > AssistDot))
				continue;
			const int Life = ConstantLife(World, Candidate, m_Settings.m_CheckTicks);
			Budget -= std::min(Life, m_Settings.m_CheckTicks) + 1;
			if(Life > AssistLife || (Life == AssistLife && Dot > AssistDot))
			{
				AssistDot = Dot;
				AssistLife = Life;
				BestAssist = Candidate;
				m_AssistPoint = Aim;
			}
			if(Life > AutoLife)
			{
				AutoLife = Life;
				BestAuto = Candidate;
				m_AutoAimPoint = Aim;
			}
		}
	}
	if(m_Settings.m_AimAssist && m_AssistPoint && AssistLife > 0)
		vResult.push_back(BestAssist);
	if(m_Settings.m_AutoAim && m_AutoAimPoint && AutoLife > 0 && (vResult.empty() || mem_comp(&BestAuto, &BestAssist, sizeof(BestAuto))))
		vResult.push_back(BestAuto);
	return vResult;
}

CAvoidFreeze::SPlan CAvoidFreeze::SearchCandidates(const CWorld &World, const CNetObj_PlayerInput &Input, vec2 MouseAim)
{
	struct CChoice
	{
		CNetObj_PlayerInput m_Input;
		int m_Life;
	};
	// Six steering / hook pairs, two optional aims and up to six jumps.
	std::array<CChoice, 14> aChoices{};
	int Count = 0;
	const int Check = m_Settings.m_CheckTicks;
	SPlan Best;
	const auto Try = [&](const CNetObj_PlayerInput &Candidate) {
		const int Life = ConstantLife(World, Candidate, Check);
		if(Life <= 0)
			return false;
		if(Life == SPlan::SAFE)
		{
			Best.m_Life = Life;
			Best.m_vInputs.assign(m_Settings.m_Nsif ? Check + 1 : 1, Candidate);
			return true;
		}
		aChoices[Count++] = {Candidate, Life};
		return false;
	};
	const int Dir = Input.m_Direction;
	const int aDirections[] = {Dir, Dir ? 0 : -1, Dir ? -Dir : 1};
	for(int Hook : {Input.m_Hook, !Input.m_Hook ? 1 : 0})
	{
		for(int Direction : aDirections)
		{
			if(Direction == Dir && Hook == Input.m_Hook && !Input.m_Jump)
				continue;
			if(Try(Action(Input, Direction, Hook)))
				return Best;
		}
	}
	for(const auto &Aim : AimCandidates(World, Input, MouseAim))
		if(Try(Aim))
			return Best;
	// Try an actual jump before expanding losing steering branches. It may
	// require releasing a held hook or keeping the user's jump pressed.
	for(int Hook : {Input.m_Hook, !Input.m_Hook ? 1 : 0})
	{
		for(int Direction : aDirections)
		{
			if(Input.m_Jump && Direction == Dir && Hook == Input.m_Hook)
				continue;
			auto Jump = Action(Input, Direction, Hook);
			Jump.m_Jump = 1;
			if(Try(Jump))
				return Best;
		}
	}
	if(!Count)
		return Best;
	// Reuse the longest *proven* constant prefix if a more complex plan
	// cannot be found. No input-thread waits on unrelated engine jobs.
	const int Branches = std::min(Count, 3);
	for(int i = 0; i < Branches; ++i)
	{
		auto BestIt = std::max_element(aChoices.begin() + i, aChoices.begin() + Count,
			[](const CChoice &A, const CChoice &B) { return A.m_Life < B.m_Life; });
		std::iter_swap(aChoices.begin() + i, BestIt);
		const CChoice &Choice = aChoices[i];
		if(Choice.m_Life > Best.m_Life)
		{
			Best.m_Life = Choice.m_Life;
			Best.m_vInputs.assign(Choice.m_Life, Choice.m_Input);
		}
		auto Plan = Greedy(World, Choice.m_Input, Check, std::nullopt, World.SearchBudget() / Branches);
		if(Plan.m_Life == SPlan::SAFE)
			return Plan;
		if(Plan.m_Life > Best.m_Life)
			Best = std::move(Plan);
	}
	return Best;
}

void CAvoidFreeze::UpdateTracking(CWorld &World, CNetObj_PlayerInput &Input, vec2 MouseAim)
{
	if(World.Incapacitated())
	{
		m_TrackPoint.reset();
		return;
	}
	if(!m_Settings.m_TrackPoint || (m_TrackPoint && distance(World.Position(), *m_TrackPoint) >= World.HookLength()))
		m_TrackPoint.reset();
	if(!m_Settings.m_TrackPoint)
		return;
	if(m_TrackPoint)
		AimAt(Input, *m_TrackPoint, World.Position());
	const auto Point = World.HookPoint(MouseAim);
	if(!Point || *Point == vec2(0.0f, 0.0f))
		return;
	auto Candidate = Input;
	AimAt(Candidate, *Point, World.Position());
	if(!m_Settings.m_SafeTracking || m_Settings.m_Unfreeze ||
		Greedy(World, Candidate, m_Settings.m_CheckTicks, Point).m_Life == SPlan::SAFE)
	{
		m_TrackPoint = Point;
		Input = Candidate;
	}
}

void CAvoidFreeze::BeginTick(int Slot, int LocalId, int Tick, const CNetObj_PlayerInput &Input)
{
	const auto PreviousSettings = m_Settings;
	ReadSettings();
	if(Slot != m_LastSlot || LocalId != m_LastClientId || PreviousSettings != m_Settings ||
		Tick < m_LastEvalTick || Tick > m_LastEvalTick + 1)
		OnReset();
	// One entry per actual physics tick, even when input is sampled twice.
	if(!m_vLastPlan.empty() && Tick != m_LastEvalTick)
		m_vLastPlan.erase(m_vLastPlan.begin());
	for(auto &Step : m_vLastPlan)
	{
		Step.m_Fire = Input.m_Fire;
		Step.m_WantedWeapon = Input.m_WantedWeapon;
		Step.m_NextWeapon = Input.m_NextWeapon;
		Step.m_PrevWeapon = Input.m_PrevWeapon;
		Step.m_PlayerFlags = Input.m_PlayerFlags;
	}
	m_LastSlot = Slot;
	m_LastClientId = LocalId;
	m_LastEvalTick = Tick;
}

namespace
{
	// A hammer press (including press+release in one sample) or a manual
	// hook owns its angle. Do not let tracking, a new aim or a cached NSIF
	// step quietly turn it into a different attack.
	class CManualAim
	{
		CAvoidFreeze::SBlatantSettings &m_Settings;
		const bool m_Aim, m_Track;

	public:
		CManualAim(CAvoidFreeze::SBlatantSettings &Settings, const CNetObj_PlayerInput &Input, int PreviousFire, std::vector<CNetObj_PlayerInput> &vPlan) :
			m_Settings(Settings), m_Aim(Settings.m_Aim), m_Track(Settings.m_TrackPoint)
		{
			if(Input.m_Hook || (Input.m_Fire & 1) || CountInput(PreviousFire, Input.m_Fire).m_Presses)
			{
				Settings.m_Aim = Settings.m_TrackPoint = false;
				vPlan.clear();
			}
		}
		~CManualAim()
		{
			m_Settings.m_Aim = m_Aim;
			m_Settings.m_TrackPoint = m_Track;
		}
	};

	// A one-tile opening has hazards on both sides of an empty cell. Check
	// the strip the trajectory actually hit, including the front/switch layers.
	std::optional<vec2> Opening(const CGameWorld &Map, int Team, vec2 Hit, bool Vertical)
	{
		const auto *pCollision = Map.Collision();
		const vec2 Step = Vertical ? vec2(32.f, 0) : vec2(0, 32.f);
		const auto Freeze = [&](vec2 Pos) { return FreezeAt(Map, Team, pCollision->GetPureMapIndex(Pos)); };
		if(!Freeze(Hit))
			return std::nullopt;
		const vec2 Tile = pCollision->GetPos(pCollision->GetPureMapIndex(Hit));
		for(int Offset : {-1, 1, -2, 2})
		{
			const vec2 Center = Tile + Step * (float)Offset;
			if(!Freeze(Center) && !pCollision->CheckPoint(Center) && Freeze(Center - Step) && Freeze(Center + Step))
				return Center;
		}
		return std::nullopt;
	}

	// Look for a short steering pulse, or a timed jump, that actually exits
	// the opening. A long-lived path parked in front of it doesn't qualify.
	template<class TProbe>
	std::optional<CNetObj_PlayerInput> ThroughOpening(const TProbe &World, CNetObj_PlayerInput Input,
		vec2 Center, vec2 Hit, bool Vertical, int Life, int Check)
	{
		const auto Along = [Vertical](vec2 Pos) { return Vertical ? Pos.y : Pos.x; };
		const int Side = Along(Hit) > Along(World.Position()) ? 1 : -1;
		const int Horizon = std::max(Check + 1, Life + 6);
		int Budget = World.SearchBudget() / 2;
		const auto Try = [&](int Dir, int Length, int Jump, int Release) -> std::optional<CNetObj_PlayerInput> {
			TProbe Copy(World);
			CNetObj_PlayerInput First{};
			bool Passed = false;
			for(int T = 0; T < Horizon; ++T)
			{
				if(--Budget < 0)
					return std::nullopt;
				auto Step = Input;
				if(T < Length)
					Step.m_Direction = Dir;
				if(T == Jump)
					Step.m_Jump = 1;
				if(T >= Release)
					Step.m_Hook = 0;
				if(!T)
					First = Step;
				Copy.Tick(Step);
				if(Copy.Frozen())
					return std::nullopt;
				if(!Passed && (Along(Copy.Position()) - Along(Center)) * Side >= 16.f)
				{
					const vec2 Delta = Copy.Position() - Center;
					if(std::abs(Vertical ? Delta.x : Delta.y) > 32.f)
						return std::nullopt;
					Passed = true;
				}
			}
			return Passed ? std::optional(First) : std::nullopt;
		};
		if(Vertical)
		{
			const int Correct = Hit.x > Center.x ? -1 : 1;
			for(int T = 1; T <= Life + 3 && Budget > 0; ++T)
				for(int Dir : {Correct, 0})
					if(Dir != Input.m_Direction)
						if(auto Move = Try(Dir, T, -1, Horizon))
							return Move;
		}
		else
		{
			for(int T = Life; T >= 0 && Budget > 0; --T)
			{
				if(Hit.y > Center.y && !Input.m_Jump)
					if(auto Move = Try(Input.m_Direction, 0, T, Horizon))
						return Move;
				if(Input.m_Hook)
					if(auto Move = Try(Input.m_Direction, 0, -1, T))
						return Move;
			}
		}
		return std::nullopt;
	}

	// The source supplies map geometry only. All commands start at the
	// aligned prediction, including any inputs replayed after a late frame.
	template<class TProbe>
	std::optional<CNetObj_PlayerInput> DirectMove(const CGameWorld &Map, int Id, const TProbe &World,
		const CNetObj_PlayerInput &Input, const CAvoidFreeze::SBlatantSettings &Settings)
	{
		if(World.Incapacitated())
			return Input;
		const vec2 Start = World.Position();
		const bool Ground = Map.Collision()->IsOnGround(Start, CCharacterCore::PhysicalSize());
		const bool Walking = Ground && Input.m_Direction && !Input.m_Jump && !Settings.m_Unfreeze;
		// Gravity can take eight ticks to reach the row below a ledge.
		const int Kick = Walking ? std::max(12, Settings.m_KickTicks) : Settings.m_KickTicks;
		const int Check = Walking ? std::max(12, Settings.m_CheckTicks) : Settings.m_CheckTicks;
		const auto Safe = [&](const CNetObj_PlayerInput &Move, int Hold, int Limit) {
			TProbe Copy(World);
			for(int T = 0; T <= Limit; ++T)
			{
				Copy.Tick(T < Hold ? Input : Move);
				if(Copy.Frozen())
					return false;
			}
			return true;
		};
		if(const int Retreat = World.EdgeRetreat(Input))
		{
			auto Back = Input;
			Back.m_Direction = Retreat;
			if(Safe(Back, 0, Kick))
				return Back;
		}
		TProbe Straight(World);
		vec2 First = Start;
		int Life = 0;
		for(; Life <= Kick; ++Life)
		{
			Straight.Tick(Input);
			if(!Life)
				First = Straight.Position();
			if(Straight.Frozen())
				break;
		}
		if(Life > Kick)
			return Input;
		const vec2 Hit = Straight.Position();
		bool HasOpening = false;
		if(!Ground && Settings.m_AvoidFreeze && Life <= 16)
		{
			const vec2 Delta = Hit - Start;
			const bool Vertical = std::abs(Delta.y) > std::abs(Delta.x);
			if(auto Gap = Opening(Map, Map.m_Teams.Team(Id), Hit, Vertical))
			{
				HasOpening = true;
				if(auto Move = ThroughOpening(World, Input, *Gap, Hit, Vertical, Life, Check))
					return Move;
			}
		}
		if(Walking && First.y == Start.y && (Life <= 5 || Hit.y > Start.y || Input.m_Hook))
		{
			auto Brake = Input;
			Brake.m_Direction = 0;
			// At speed leave two repeated packets before coasting. Once slow,
			// test a single step and its complete coast to approach the edge.
			const int Hold = std::abs(First.x - Start.x) <= 3.f ? 1 : 3;
			if(Life >= Hold && Safe(Brake, Hold, Check))
				return Input;
			if(Safe(Brake, 0, Check))
				return Brake;
			if(Input.m_Hook)
			{
				Brake.m_Direction = -Input.m_Direction;
				if(Safe(Brake, 0, Check))
					return Brake;
			}
		}
		// Only shortcut a broad freeze floor. A gap can be farther from the
		// straight impact than Opening's local steering search, and an early
		// jump would abandon that gap before the player can line up with it.
		if(!Ground && First.y > Start.y + 4.f && !HasOpening && !Input.m_Jump && !Input.m_Hook &&
			Settings.m_AvoidFreeze && !Settings.m_Unfreeze && !Settings.m_TrackPoint)
		{
			bool BroadFloor = true;
			for(int X = -Check - 1; X <= Check + 1 && BroadFloor; ++X)
				BroadFloor = FreezeAt(Map, Map.m_Teams.Team(Id), Map.Collision()->GetPureMapIndex(Hit + vec2(X * 32.f, 0)));
			for(int Direction : {Input.m_Direction, 0})
			{
				if(!BroadFloor)
					break;
				auto Jump = Input;
				Jump.m_Direction = Direction;
				Jump.m_Jump = 1;
				if(Safe(Jump, 0, Check))
					return Jump;
				if(!Input.m_Direction)
					break;
			}
		}
		return std::nullopt;
	}
}

std::optional<CNetObj_PlayerInput> CAvoidFreeze::Decide(CWorld &World, CNetObj_PlayerInput Input, vec2 MouseAim)
{
	auto Guard = Greedy(World, Input, m_Settings.m_CheckTicks, m_TrackPoint, World.SearchBudget() / 3);
	if(Guard.m_Life == SPlan::SAFE)
	{
		if(m_Settings.m_Nsif)
			m_vLastPlan = std::move(Guard.m_vInputs);
		return Input;
	}

	if(m_Settings.m_Unfreeze)
	{
		CWorld Unfreeze(World);
		bool WasFrozen = Unfreeze.Frozen();
		for(int Tick = 0; Tick <= m_Settings.m_UnfreezeTicks; ++Tick)
		{
			Unfreeze.Tick(Input);
			const bool Frozen = Unfreeze.Frozen();
			if(!Frozen && WasFrozen && Unfreeze.OnUnfreezeTile())
			{
				if(Tick > 0)
				{
					const auto Plan = Greedy(Unfreeze, Input, m_Settings.m_CheckTicks, m_TrackPoint);
					if(Plan.m_Life == SPlan::SAFE && !Plan.m_vInputs.empty())
					{
						// The plan starts after the unfreeze tile, not on this tick.
						m_vLastPlan.clear();
						return Input;
					}
				}
				break;
			}
			WasFrozen |= Frozen;
		}
	}

	auto Best = SearchCandidates(World, Input, MouseAim);
	if(Best.m_Life == SPlan::SAFE)
	{
		const auto First = Best.m_vInputs.front();
		if(m_Settings.m_Nsif)
			m_vLastPlan = std::move(Best.m_vInputs);
		return First;
	}

	if(m_Settings.m_Nsif && !m_vLastPlan.empty() && (int)m_vLastPlan.size() > std::max(Best.m_Life, Guard.m_Life) &&
		SequenceLife(World, m_vLastPlan) == (int)m_vLastPlan.size())
		return m_vLastPlan.front();
	m_vLastPlan.clear();
	// NSIF controls plan reuse only. Even with it disabled, take a fresh
	// escape when it strictly outlasts the player's original action.
	if(Best.m_Life > Guard.m_Life && !Best.m_vInputs.empty())
		return Best.m_vInputs.front();
	return std::nullopt;
}

void CAvoidFreeze::OnReset()
{
	m_vLastPlan.clear();
	m_TrackPoint.reset();
	m_AssistPoint.reset();
	m_AutoAimPoint.reset();
	m_LastEvalTick = -1;
	m_LastClientId = -1;
	m_LastSlot = -1;
	m_LastEvalInput = {};
	m_LastInputChangeTime = 0.0;
}

void CAvoidFreeze::ApplyPlayground(CGameWorld &Source, int LocalId, CNetObj_PlayerInput &Input, vec2 MouseAim)
{
	if(!g_Config.m_KxAvoidFreeze || !(Input.m_PlayerFlags & PLAYERFLAG_PLAYING) || !Source.GetCharacterById(LocalId))
	{
		OnReset();
		return;
	}
	BeginTick(-2, LocalId, Source.GameTick(), Input);
	CWorld World;
	const bool Ultra = m_Settings.m_Mode == 1;
	World.m_AvoidFreeze = m_Settings.m_AvoidFreeze;
	World.m_AvoidTeleport = m_Settings.m_AvoidTeleport;
	World.m_AvoidDeath = m_Settings.m_AvoidDeath;
	World.CopyFrom(Source, LocalId, GameClient(), m_Settings.m_PlayerPrediction || Ultra, Ultra);
	CManualAim Lock(m_Settings, Input, Source.GetCharacterById(LocalId)->GetLatestInput().m_Fire, m_vLastPlan);
	UpdateTracking(World, Input, MouseAim);
	auto Decision = DirectMove(Source, LocalId, World, Input, m_Settings);
	if(Decision)
		m_vLastPlan.clear();
	else
		Decision = Decide(World, Input, MouseAim);
	if(Decision)
		Input = *Decision;
}

void CAvoidFreeze::ResetPlaygroundPlan()
{
	OnReset();
}

void CAvoidFreeze::OnRender()
{
	if(GameClient()->m_Tas.IsJoined())
		return;
	if(!g_Config.m_KxAvoidFreeze)
		return;
	CGameClient *pGame = GameClient();
	if(!pGame)
		return;
	const int Slot = g_Config.m_ClDummy;
	const vec2 From = pGame->m_LocalCharacterPos;
	const float HookLength = pGame->m_aTuning[Slot].m_HookLength;
	if(m_AssistPoint && distance(From, *m_AssistPoint) > HookLength)
		m_AssistPoint.reset();
	if(m_AutoAimPoint && distance(From, *m_AutoAimPoint) > HookLength)
		m_AutoAimPoint.reset();
	if(m_TrackPoint && distance(From, *m_TrackPoint) > HookLength)
		m_TrackPoint.reset();
	if(!m_TrackPoint && !m_AssistPoint && !m_AutoAimPoint)
		return;
	Graphics()->MapScreenToInterface(pGame->m_Camera.m_Center.x, pGame->m_Camera.m_Center.y, pGame->m_Camera.m_Zoom);
	auto Draw = [&](vec2 Point, ColorRGBA Circle, ColorRGBA Line) {
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(Circle);
		Graphics()->DrawCircle(Point.x, Point.y, 3.25f, 64);
		if(distance(From, Point) >= 1.0f)
		{
			const vec2 Offset = normalize(vec2(Point.y - From.y, From.x - Point.x)) * (1.5f * pGame->m_Camera.m_Zoom);
			Graphics()->SetColor(Line);
			IGraphics::CFreeformItem Quad(Point - Offset, Point + Offset, From - Offset, From + Offset);
			Graphics()->QuadsDrawFreeform(&Quad, 1);
		}
		Graphics()->QuadsEnd();
	};
	if(m_Settings.m_DrawAim && m_Settings.m_Aim)
	{
		if(m_Settings.m_AimAssist && m_AssistPoint)
			Draw(*m_AssistPoint, ColorRGBA(0.0f, 0.0f, 1.0f, 0.5f), ColorRGBA(1.0f, 1.0f, 1.0f, 0.5f));
		if(m_Settings.m_AutoAim && m_AutoAimPoint)
			Draw(*m_AutoAimPoint, ColorRGBA(1.0f, 0.0f, 0.0f, 0.5f), ColorRGBA(1.0f, 1.0f, 1.0f, 0.5f));
	}
	if(m_Settings.m_DrawTrackPoint && m_Settings.m_TrackPoint && m_TrackPoint)
	{
		bool Hookable = false;
		const vec2 Mouse = pGame->m_Controls.m_aMousePos[Slot];
		const vec2 Quantized((float)(int)Mouse.x, (float)(int)Mouse.y);
		if(Quantized != vec2(0.0f, 0.0f))
		{
			const vec2 To = From + normalize(Quantized) * (HookLength - 28.0f);
			vec2 Hit = To;
			CGameWorld &World = pGame->m_PredictedWorld;
			const int LocalId = pGame->m_aLocalIds[Slot];
			CCharacter *pLocal = World.GetCharacterById(LocalId);
			const bool Blocked = pLocal && World.IntersectCharacter(From, To, 0.0f, Hit, pLocal, LocalId) != nullptr;
			int Tele = 0;
			Hookable = !Blocked && World.Collision()->IntersectLineTeleHook(From, To, &Hit, nullptr, &Tele) == TILE_SOLID && Hit != vec2(0.0f, 0.0f);
		}
		Draw(*m_TrackPoint, ColorRGBA(0.0f, 1.0f, 0.0f, 0.7f), Hookable ? ColorRGBA(1.0f, 1.0f, 1.0f, 0.7f) : ColorRGBA(1.0f, 1.0f, 0.0f, 1.0f));
	}
}

void CAvoidFreeze::ApplyOverride()
{
	CGameClient *pGame = GameClient();
	const int Slot = g_Config.m_ClDummy;
	const int LocalId = pGame ? pGame->m_aLocalIds[Slot] : -1;
	CNetObj_PlayerInput *pInput = pGame ? &pGame->m_Controls.m_aInputData[Slot] : nullptr;
	if(!pGame || !pInput || !g_Config.m_KxAvoidFreeze || Client()->State() != IClient::STATE_ONLINE ||
		pGame->m_Snap.m_SpecInfo.m_Active || LocalId < 0 || LocalId >= MAX_CLIENTS || !pGame->m_Snap.m_aCharacters[LocalId].m_Active)
	{
		if(m_LastSlot != -1)
			OnReset();
		return;
	}

	const int Tick = Client()->PredGameTick(Slot);
	BeginTick(Slot, LocalId, Tick, *pInput);
	const bool InputChanged = mem_comp(pInput, &m_LastEvalInput, sizeof(*pInput)) != 0;
	m_LastEvalInput = *pInput;
	if(InputChanged)
		m_LastInputChangeTime = (double)time_get() / (double)time_freq();

	if(m_Settings.m_AfkProtectionMs > 0 && m_LastInputChangeTime > 0.0 &&
		((double)time_get() / (double)time_freq() - m_LastInputChangeTime) * 1000.0 > (double)m_Settings.m_AfkProtectionMs)
	{
		m_vLastPlan.clear();
		m_TrackPoint.reset();
		return;
	}

	// SendInput runs before OnPredict. A dropped render frame can leave the
	// last prediction several ticks behind, while Fast Input can be ahead.
	// Use the most recent usable snapshot and replay only the missing inputs.
	const int Before = Tick - 1;
	const auto &Predicted = pGame->m_PredictedWorld;
	const auto &Snapshot = pGame->m_GameWorld;
	const bool UsePredicted = Predicted.GameTick() <= Before && Predicted.GetCharacterById(LocalId) &&
		(Predicted.GameTick() >= Snapshot.GameTick() || !Snapshot.GetCharacterById(LocalId));
	const auto &Source = UsePredicted ? Predicted : Snapshot;
	const CCharacter *pLocal = Source.GetCharacterById(LocalId);
	if(!pLocal || Source.GameTick() > Before || Before - Source.GameTick() > Client()->GameTickSpeed() ||
		pLocal->m_FreezeTime > Before - Source.GameTick() + 1 || pLocal->Core()->m_DeepFrozen ||
		(Snapshot.m_WorldConfig.m_IsFNG && pGame->m_Snap.m_aCharacters[LocalId].m_Cur.m_Weapon == WEAPON_NINJA))
	{
		m_vLastPlan.clear();
		m_TrackPoint.reset();
		return;
	}

	CWorld World;
	const bool Ultra = m_Settings.m_Mode == 1;
	World.m_AvoidFreeze = m_Settings.m_AvoidFreeze;
	World.m_AvoidTeleport = m_Settings.m_AvoidTeleport;
	World.m_AvoidDeath = m_Settings.m_AvoidDeath;
	World.CopyFrom(Source, LocalId, pGame, m_Settings.m_PlayerPrediction || Ultra, Ultra);
	CNetObj_PlayerInput Previous = pLocal->GetLatestInput();
	for(int Missing = Source.GameTick() + 1; Missing <= Before; ++Missing)
	{
		if(const int *pSent = Client()->GetInput(Missing, Slot))
			mem_copy(&Previous, pSent, sizeof(Previous));
		World.Tick(Previous);
	}

	const int RawTargetX = pInput->m_TargetX;
	const int RawTargetY = pInput->m_TargetY;
	const vec2 MouseAim = pGame->m_Controls.m_aMousePos[Slot];
	CManualAim Lock(m_Settings, *pInput, Previous.m_Fire, m_vLastPlan);
	UpdateTracking(World, *pInput, MouseAim);
	auto Decision = DirectMove(Source, LocalId, World, *pInput, m_Settings);
	if(Decision)
		m_vLastPlan.clear();
	else
		Decision = Decide(World, *pInput, MouseAim);
	// The reference writes the whole decision slot verbatim: fire, jump and aim
	// come from the plan the simulation validated. Rewriting any of them makes
	// the sent input diverge from the simulated plan and the escape miss.
	if(Decision)
	{
		*pInput = *Decision;
		// Silent keeps the visible crosshair on the mouse: the avoid aim is
		// still carried to the server by the decision written above. Without
		// Silent the visible aim follows the decision (the reference behavior).
		if(!m_Settings.m_Silent && (Decision->m_TargetX != RawTargetX || Decision->m_TargetY != RawTargetY))
			pGame->m_Controls.m_aMousePos[Slot] = vec2((float)Decision->m_TargetX, (float)Decision->m_TargetY);
	}
}

void CAvoidFreeze::ReadSettings()
{
	m_Settings.m_Mode = g_Config.m_KxAfMode;
	m_Settings.m_AvoidFreeze = g_Config.m_KxAfAvoidFreeze != 0;
	m_Settings.m_AvoidTeleport = g_Config.m_KxAfAvoidTeleport != 0;
	m_Settings.m_AvoidDeath = g_Config.m_KxAfAvoidDeath != 0;
	m_Settings.m_Unfreeze = g_Config.m_KxAfUnfreeze != 0;
	m_Settings.m_UnfreezeTicks = g_Config.m_KxAfUnfreezeTicks;
	m_Settings.m_Nsif = g_Config.m_KxAfNsif != 0;
	m_Settings.m_PlayerPrediction = g_Config.m_KxAfPlayerPrediction != 0;
	m_Settings.m_AfkProtectionMs = g_Config.m_KxAfAfkProtection;
	m_Settings.m_CheckTicks = g_Config.m_KxAfCheckTicks;
	m_Settings.m_KickTicks = g_Config.m_KxAfKickTicks;
	m_Settings.m_Aim = g_Config.m_KxAfAim != 0;
	m_Settings.m_Angles = g_Config.m_KxAfAngles;
	m_Settings.m_Fov = g_Config.m_KxAfFov;
	m_Settings.m_Silent = g_Config.m_KxAfSilent != 0;
	m_Settings.m_AutoAim = g_Config.m_KxAfAutoAim != 0;
	m_Settings.m_AimAssist = g_Config.m_KxAfAimAssist != 0;
	m_Settings.m_TrackPoint = g_Config.m_KxAfTrackPoint != 0;
	m_Settings.m_SafeTracking = g_Config.m_KxAfSafeTracking != 0;
	m_Settings.m_DrawTrackPoint = g_Config.m_KxAfDrawTrackPoint != 0;
	m_Settings.m_DrawAim = g_Config.m_KxAfDrawAim != 0;

}
