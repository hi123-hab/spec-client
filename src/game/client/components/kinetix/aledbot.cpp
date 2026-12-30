#include "aled_prediction.h"
#include "attack/block_zone.h"
#include "attack/route_memory.h"

#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <game/client/prediction/entities/projectile.h>

#include <algorithm>
#include <array>
#include <cmath>

// v6.9: AledBot — greedy per-tick aled controller.
//
// The algorithm was validated on a physics polygon (DDNet-PyEngine) against
// 1- and 2-tile horizontal / vertical / diagonal aled maps.
//
// Every tick, while a frozen (or, with Trigger Ticks, an about-to-freeze)
// dummy exists:
//   1. target dummy = best frozen dummy by kx_aled_sort (nearest to us etc.)
//      kx_aled_trigger_ticks > 0 also accepts a dummy that will enter a freeze
//      within that many ticks - it is treated exactly as if it were frozen
//   2. simulate KxAledTicks ticks of the target with everyone holding their
//      input; the tiles before the first freeze tile are ignored (the target
//      may still be falling through the air) -> the first NON-freeze tile
//      after the freeze run is the target tile (a stationary target: the
//      nearest non-freeze tile around the freeze, on the actor's side)
//   3. enumerate EVERY valid single-tick input of the acting dummy:
//      direction x jump, hook steering while attached, 24 ray-validated hook
//      fire angles and one dedicated ray at the target dummy
//   4. simulate each candidate one tick and score it:
//        closeness(actor, target) + closeness(target, target tile)
//      (hooking the target scores slightly better - it is what closes a
//      vertical gap or drags the target through a 2-tile freeze)
//   5. the best candidate is the input for this tick
//   6. if the target's centre is in a non-freeze tile AND the engine confirms
//      the hammer hit really unfreezes it for good (hit lands, the target is
//      not re-frozen within 3 ticks) -> aim at it and press, else do NOT
//      press (a press that cannot hit only wastes the hammer reload)
//
// No plan buffer, no tree, no backtracking: one decision per tick, re-derived
// from the live predicted world every tick. Hitting through 1-2 freeze tiles
// works because the hammer resolves against the predicted world - a freeze
// tile between the tees neither blocks the strike nor the hook.

static bool AledIsFreezeTile(CGameClient *pGame, vec2 Pos)
{
	CCollision *pCollision = pGame->Collision();
	if(!pCollision)
		return false;
	const int Index = pCollision->GetMapIndex(Pos);
	if(Index < 0)
		return false;
	// HandleTiles checks both layers (game tile and front tile), so the aled
	// validation has to as well.
	const int Tile = pCollision->GetTileIndex(Index);
	const int Front = pCollision->GetFrontTileIndex(Index);
	auto IsFreeze = [](int T) { return T == TILE_FREEZE || T == TILE_DFREEZE || T == TILE_LFREEZE; };
	return IsFreeze(Tile) || IsFreeze(Front);
}

// Frozen target detection. The predicted character's freeze timer alone is not
// enough: for the ACTIVE dummy the client prediction can already run the last
// freeze ticks (m_CanMoveInFreeze) while the server still has the tee frozen,
// so the same snapshot check the dummy helpers / freeze flakes use is applied
// as well (m_FreezeEnd / m_LiveFrozen / m_DeepFrozen).
static bool AledIsFrozen(CGameClient *pGame, int Cid, const CCharacter *pChar)
{
	if(!pChar || pChar->Core()->m_DeepFrozen || pChar->Core()->m_LiveFrozen)
		return false;
	if(Cid < 0 || Cid >= MAX_CLIENTS)
		return pChar->m_FreezeTime > 0;
	if(pGame->m_aClients[Cid].m_DeepFrozen)
		return false;
	if(pChar->m_FreezeTime > 0)
		return true;
	return pGame->m_aClients[Cid].m_FreezeEnd != 0 || pGame->m_aClients[Cid].m_LiveFrozen;
}

static void AledSort(int *pSlots, long long *pKeys, int Count)
{
	for(int i = 1; i < Count; i++)
	{
		const int CS = pSlots[i];
		const long long CK = pKeys[i];
		int j = i;
		while(j > 0 && (pKeys[j - 1] > CK || (pKeys[j - 1] == CK && pSlots[j - 1] > CS)))
		{
			pKeys[j] = pKeys[j - 1];
			pSlots[j] = pSlots[j - 1];
			j--;
		}
		pKeys[j] = CK;
		pSlots[j] = CS;
	}
}

// Drop a held input: stop the tee, release the hammer and clear the direct
// weapon request so nothing leaks into the dummy-swap pipeline.
// m_NextWeapon / m_PrevWeapon are deliberately left untouched: they are 6-bit
// counters and HandleWeaponSwitch turns any discontinuity into a burst of
// CountInput "presses", which cycles the dummy's weapon (usually to the gun).
static void AledDropInput(CNetObj_PlayerInput *pInput)
{
	pInput->m_Direction = 0;
	pInput->m_Jump = 0;
	pInput->m_Hook = 0;
	pInput->m_Fire = (pInput->m_Fire + 1) & (INPUT_STATE_MASK & ~1);
	pInput->m_WantedWeapon = 0;
}

// One predicted-world tick: every character applies its own input, the actor
// uses the candidate input when one is given. Matches the client prediction
// sequence (OnDirectInput -> advance tick -> OnPredictedInput -> Tick).
static void AledTickWorld(CGameWorld *pWorld, int ActorCid, const CNetObj_PlayerInput *pActorIn)
{
	for(int c = 0; c < MAX_CLIENTS; c++)
	{
		CCharacter *pChar = pWorld->GetCharacterById(c);
		if(!pChar)
			continue;
		CNetObj_PlayerInput In = pChar->Core()->m_Input;
		if(c == ActorCid && pActorIn)
			In = *pActorIn;
		pChar->OnDirectInput(&In);
	}
	pWorld->m_GameTick = pWorld->GameTick() + 1;
	for(int c = 0; c < MAX_CLIENTS; c++)
	{
		CCharacter *pChar = pWorld->GetCharacterById(c);
		if(!pChar)
			continue;
		CNetObj_PlayerInput In = pChar->Core()->m_Input;
		if(c == ActorCid && pActorIn)
			In = *pActorIn;
		pChar->OnPredictedInput(&In);
	}
	pWorld->Tick();
}

// Manual per-tee state copy (the TAS playground pattern). CopyWorld copies the
// entity, but the state of the two tees the search depends on is restored
// explicitly: CCharacterFullState (input queues, reload, tune zone, weapon
// switch, hammer hit list) plus the whole CCharacterCore (position, velocity,
// hook, freeze, and the jump counters m_Jumped / m_JumpedTotal / m_Jumps).
// SetCoreWorld is what keeps the copied core bound to the COPY: hook drags and
// player-vs-player collision inside the simulation then resolve against the
// copied tees instead of the live ones.
static void AledCopyTee(CGameWorld *pDst, CGameWorld *pSrc, int Cid)
{
	CCharacter *pD = pDst->GetCharacterById(Cid);
	CCharacter *pS = pSrc->GetCharacterById(Cid);
	if(!pD || !pS)
		return;
	CCharacterFullState Full;
	pS->SaveFullState(&Full);
	pD->LoadFullState(Full);
	pD->SetCore(pS->GetCore());
	pD->SetCoreWorld(pDst);
	pD->m_Pos = pS->m_Pos;
}

// Probe a detached copy: a speculative deletion must never invalidate the
// live prediction, and effects from this world will never be rendered.
static void AledCopyWorld(CGameWorld &World, CGameWorld *pSource)
{
	World.CopyWorldIsolated(pSource);
	World.m_WorldConfig.m_PredictEvents = false;
	World.m_PredictedEvents.clear();
	World.m_WorldConfig.m_PredictWeapons = true;
	World.m_WorldConfig.m_PredictDDRace = true;
	World.m_WorldConfig.m_PredictFreeze = 1;
}

// All rescuers look ahead from the same predicted world. A single probe
// covers every potential target, including their interactions with each other.
static std::array<bool, MAX_CLIENTS> s_aWillFreeze{};
static int s_ProbeTick = -1;
static int s_ProbeLength = -1;

void AledPrediction::Invalidate()
{
	s_ProbeLength = -1;
}

static bool AledWillFreeze(CGameClient *pGame, int TargetCid, int Ticks)
{
	if(Ticks <= 0 || !in_range(TargetCid, MAX_CLIENTS - 1))
		return false;
	const int Tick = pGame->m_PredictedWorld.GameTick();
	if(s_ProbeTick == Tick && s_ProbeLength == Ticks)
		return s_aWillFreeze[TargetCid];
	s_ProbeTick = Tick;
	s_ProbeLength = Ticks;
	s_aWillFreeze.fill(false);
	CGameWorld World;
	AledCopyWorld(World, &pGame->m_PredictedWorld);
	for(int t = 0; t < Ticks; t++)
	{
		AledTickWorld(&World, -1, nullptr);
		for(int Id : pGame->m_aLocalIds)
		{
			const CCharacter *pT = World.GetCharacterById(Id);
			if(pT && !s_aWillFreeze[Id])
				s_aWillFreeze[Id] = pT->m_FreezeTime > 0 || pT->Core()->m_DeepFrozen || AledIsFreezeTile(pGame, pT->GetPos());
		}
	}
	return s_aWillFreeze[TargetCid];
}

// The aled target predicate: frozen now, standing on a freeze tile, or about
// to be frozen within Trigger Ticks. In the last case the non-freeze state is
// ignored on purpose — the zone, the plan and the press are all built as if
// the dummy were already frozen.
static bool AledTargetEngaged(CGameClient *pGame, int Cid, CCharacter *pChar)
{
	if(!pChar || pChar->Core()->m_DeepFrozen || pChar->Core()->m_LiveFrozen)
		return false;
	if(Cid >= 0 && Cid < MAX_CLIENTS && pGame->m_aClients[Cid].m_DeepFrozen)
		return false;
	if(AledIsFrozen(pGame, Cid, pChar))
		return true;
	if(AledIsFreezeTile(pGame, pChar->GetPos()))
		return true;
	return AledWillFreeze(pGame, Cid, g_Config.m_KxAledTriggerTicks);
}

// Distance-based freeze avoidance for the acting tee. Touching a freeze tile
// locks the tee for three seconds and disables its hammer, so the actor must
// never hug the freeze. The binary penalty in the candidate score only fires
// once the tee is already inside; in the client prediction that happens a tick
// or two before the server sees it, and then EVERY candidate carries the same
// penalty and it stops discriminating — the tee keeps walking deeper toward
// the target (or gets dragged in by its own hook). This margin starts pushing
// one tee radius before the freeze and ranks candidates by how far they get
// back out if the tee already ended up on one.
static float AledFreezeMarginPenalty(CGameClient *pGame, vec2 Pos)
{
	const float Margin = 20.0f; // a little more than the tee radius (14)
	float Best = Margin;
	const int Tx = (int)floorf(Pos.x / 32.0f);
	const int Ty = (int)floorf(Pos.y / 32.0f);
	for(int dy = -1; dy <= 1; dy++)
	{
		for(int dx = -1; dx <= 1; dx++)
		{
			const int X = Tx + dx;
			const int Y = Ty + dy;
			if(!AledIsFreezeTile(pGame, vec2((float)(X * 32 + 16), (float)(Y * 32 + 16))))
				continue;
			const float MinX = (float)(X * 32);
			const float MinY = (float)(Y * 32);
			const float Dx = Pos.x < MinX ? MinX - Pos.x : (Pos.x > MinX + 32.0f ? Pos.x - (MinX + 32.0f) : 0.0f);
			const float Dy = Pos.y < MinY ? MinY - Pos.y : (Pos.y > MinY + 32.0f ? Pos.y - (MinY + 32.0f) : 0.0f);
			const float D = sqrtf(Dx * Dx + Dy * Dy);
			if(D < Best)
				Best = D;
		}
	}
	return (Margin - Best) * 50.0f;
}

// Nearest non-freeze, non-solid tile around the target, tie-broken toward the
// actor: the hook drag is the primary mover, it pulls the target toward us.
static bool AledNearestFreeTile(CGameClient *pGame, vec2 TargetPos, vec2 ActorPos, int &OutX, int &OutY, int Skip = 0)
{
	CCollision *pColl = pGame->Collision();
	if(!pColl)
		return false;
	const int Tx = (int)floorf(TargetPos.x / 32.0f);
	const int Ty = (int)floorf(TargetPos.y / 32.0f);
	for(int r = 1; r <= 8; r++)
	{
		float aD[64];
		int aX[64], aY[64];
		int Num = 0;
		for(int dy = -r; dy <= r; dy++)
		{
			for(int dx = -r; dx <= r; dx++)
			{
				const int Adx = dx < 0 ? -dx : dx; const int Ady = dy < 0 ? -dy : dy; const int Ring = Adx > Ady ? Adx : Ady;
				if(Ring != r)
					continue;
				const int x = Tx + dx, y = Ty + dy;
				const vec2 C((float)(x * 32 + 16), (float)(y * 32 + 16));
				if(pColl->CheckPoint(C))
					continue; // solid
				if(AledIsFreezeTile(pGame, C))
					continue;
				const int Index = pColl->GetMapIndex(C);
				if(Index >= 0 && pColl->GetTileIndex(Index) == TILE_DEATH)
					continue;
				if(Num >= 64)
					break;
				aD[Num] = distance(C, ActorPos);
				aX[Num] = x;
				aY[Num] = y;
				Num++;
			}
		}
		if(Num == 0)
			continue;
		// sorted by distance to the actor: the first cell is the natural
		// target, the next ones are the retry targets
		for(int i = 1; i < Num; i++)
		{
			const float D = aD[i];
			const int X = aX[i], Y = aY[i];
			int j = i;
			while(j > 0 && aD[j - 1] > D)
			{
				aD[j] = aD[j - 1];
				aX[j] = aX[j - 1];
				aY[j] = aY[j - 1];
				j--;
			}
			aD[j] = D;
			aX[j] = X;
			aY[j] = Y;
		}
		if(Skip < Num)
		{
			OutX = aX[Skip];
			OutY = aY[Skip];
			return true;
		}
		Skip -= Num;
	}
	return false;
}

// Trajectory phase: first non-freeze tile the frozen target's centre enters
// within Ticks ticks. Everyone but the acting dummy holds their input (the
// player's hook drag is the target's motor); the actor is idled so its own
// movement cannot affect the trajectory.
static bool AledFindTargetTile(CGameClient *pGame, int ActorCid, int TargetCid, int Ticks, int &OutX, int &OutY, int Skip = 0)
{
	CCharacter *pTarget = pGame->m_PredictedWorld.GetCharacterById(TargetCid);
	CCharacter *pActor = pGame->m_PredictedWorld.GetCharacterById(ActorCid);
	if(!pTarget || !pActor)
		return false;

	// frozen but already off every freeze tile: its own tile is the target
	if(pTarget->m_FreezeTime > 0 && !AledIsFreezeTile(pGame, pTarget->GetPos()))
	{
		OutX = (int)floorf(pTarget->GetPos().x / 32.0f);
		OutY = (int)floorf(pTarget->GetPos().y / 32.0f);
		return true;
	}

	CGameWorld World;
	AledCopyWorld(World, &pGame->m_PredictedWorld);
	AledCopyTee(&World, &pGame->m_PredictedWorld, ActorCid);
	AledCopyTee(&World, &pGame->m_PredictedWorld, TargetCid);

	bool SeenFreeze = false;
	// Skip selects which tile along the trajectory becomes the target: 0 = the
	// first non-freeze tile, 1 = the next one, ... Only a tile CHANGE counts,
	// so a target resting in one free tile is not counted over and over.
	int Crossings = 0;
	bool HaveLast = false;
	int LastTx = 0, LastTy = 0;
	for(int t = 0; t < Ticks; t++)
	{
		CCharacter *pT = World.GetCharacterById(TargetCid);
		CCharacter *pA = World.GetCharacterById(ActorCid);
		if(!pT || !pA)
			break;
		const bool WasFrozen = pT->m_FreezeTime > 0;
		const bool WasOnFreeze = AledIsFreezeTile(pGame, pT->GetPos());
		CNetObj_PlayerInput Idle = pA->Core()->m_Input;
		Idle.m_Direction = 0;
		Idle.m_Jump = 0;
		Idle.m_Hook = 0;
		AledTickWorld(&World, ActorCid, &Idle);
		pT = World.GetCharacterById(TargetCid);
		if(!pT)
			break;
		if(WasFrozen && WasOnFreeze)
			SeenFreeze = true;
		if(WasFrozen && pT->m_FreezeTime == 0 && !AledIsFreezeTile(pGame, pT->GetPos()))
			return false; // unfreezes on its own — nothing to aled
		if(WasFrozen && pT->m_FreezeTime > 0 && SeenFreeze && !AledIsFreezeTile(pGame, pT->GetPos()))
		{
			const int Cx = (int)floorf(pT->GetPos().x / 32.0f);
			const int Cy = (int)floorf(pT->GetPos().y / 32.0f);
			if(!HaveLast || Cx != LastTx || Cy != LastTy)
			{
				HaveLast = true;
				LastTx = Cx;
				LastTy = Cy;
				if(Crossings == Skip)
				{
					OutX = Cx;
					OutY = Cy;
					return true;
				}
				Crossings++;
			}
		}
	}
	return AledNearestFreeTile(pGame, pTarget->GetPos(), pActor->GetPos(), OutX, OutY, Skip);
}

// Every valid single-tick input of the acting dummy (the same set the physics
// pathfinder expands): direction x jump, hook steering while attached, 24
// ray-validated hook fire angles and one dedicated ray at the target.
#define ALED_MAX_CANDS 96

static int AledBuildCandidates(CGameClient *pGame, CGameWorld *pWorld, int ActorCid, int TargetCid, CNetObj_PlayerInput *pOut, int Max)
{
	CCharacter *pActor = pWorld->GetCharacterById(ActorCid);
	CCharacter *pTarget = pWorld->GetCharacterById(TargetCid);
	if(!pActor || !pTarget)
		return 0;
	CCollision *pColl = pGame->Collision();
	if(!pColl)
		return 0;

	const vec2 AP = pActor->GetPos();
	const vec2 TP = pTarget->GetPos();
	const float Dx = TP.x - AP.x;
	const int Toward = Dx > 6.0f ? 1 : (Dx < -6.0f ? -1 : 0);
	const int Ax = (int)(TP.x - AP.x);
	const int Ay = (int)(TP.y - AP.y);
	const CCharacterCore *pCore = pActor->Core();

	int n = 0;
	auto Add = [&](int Dir, int Jump, int Hook, int Tx, int Ty) {
		if(n >= Max)
			return;
		CNetObj_PlayerInput In;
		mem_zero(&In, sizeof(In));
		In.m_Direction = Dir;
		In.m_Jump = Jump;
		In.m_Hook = Hook;
		In.m_TargetX = Tx;
		In.m_TargetY = Ty;
		In.m_WantedWeapon = WEAPON_HAMMER + 1;
		for(int i = 0; i < n; i++)
			if(mem_comp(&pOut[i], &In, sizeof(In)) == 0)
				return;
		pOut[n++] = In;
	};

	// 1) base movement, aim at the target (hammer stays ready)
	for(int d = -1; d <= 1; d++)
		for(int j = 0; j <= 1; j++)
			Add(d, j, 0, Ax, Ay);

	// 2) hook steering while attached
	if(pCore->m_HookState == HOOK_FLYING || pCore->m_HookState == HOOK_GRABBED)
	{
		const int Hx = (int)(pCore->m_HookPos.x - AP.x);
		const int Hy = (int)(pCore->m_HookPos.y - AP.y);
		for(int d = -1; d <= 1; d++)
			for(int j = 0; j <= 1; j++)
				Add(d, j, 1, Hx, Hy);
	}

	// 3) 24 ray-validated hook fire angles
	if(pCore->m_HookState == HOOK_IDLE)
	{
		const float HookLen = pCore->m_Tuning.m_HookLength;
		for(int a = 0; a < 24; a++)
		{
			const float t = (float)a / 23.0f;
			const float Ang = (-5.0f / 6.0f) * pi + t * (10.0f / 6.0f) * pi;
			const vec2 End = AP + vec2(cosf(Ang), sinf(Ang)) * HookLen;
			vec2 HitPos;
			const int Hit = pColl->IntersectLineTeleHook(AP, End, &HitPos, nullptr);
			if(!(Hit == TILE_SOLID || Hit == TILE_TELEINHOOK || (Hit > 0 && Hit != TILE_NOHOOK && Hit != TILE_DEATH)))
				continue;
			const int Tx = (int)(cosf(Ang) * 256.0f);
			const int Ty = (int)(sinf(Ang) * 256.0f);
			Add(0, 0, 1, Tx, Ty);
			if(Toward != 0)
				Add(Toward, 0, 1, Tx, Ty);
		}
		// 4) the dedicated ray at the target dummy
		vec2 HitPos;
		const int Hit = pColl->IntersectLineTeleHook(AP, TP, &HitPos, nullptr);
		const bool Blocked = Hit != 0 && distance(AP, HitPos) < distance(AP, TP) - 32.0f;
		if(!Blocked)
		{
			Add(0, 0, 1, Ax, Ay);
			if(Toward != 0)
				Add(Toward, 0, 1, Ax, Ay);
		}
	}
	return n;
}

// ---------------------------------------------------------------------------
// Rescue zone.
//
// The frozen target is simulated along its own trajectory. When its centre
// reaches the first non-freeze tile, the wall thickness is known (how many
// freeze tiles it crossed). For a 1-tile wall a small BFS is grown from that
// exit tile (radius 5), keeping only free cells 4-directionally adjacent to a
// freeze tile - the edge of the freeze, where the rescued tee cannot fall
// straight back in. For a 2-tile wall the exit tile alone is used. Every cell
// carries a score (BFS depth, the exit tile is best).
// ---------------------------------------------------------------------------

struct SAledZoneCell
{
	int X, Y;
	int Score;
};

struct SAledZone
{
	int Thickness;
	int ExitX, ExitY;
	SAledZoneCell aCells[64];
	int Num;
};

static bool AledTileAdjacentToFreeze(CGameClient *pGame, int X, int Y)
{
	return AledIsFreezeTile(pGame, vec2((float)(X * 32 + 16), (float)(Y * 32 + 16 - 32))) ||
		AledIsFreezeTile(pGame, vec2((float)(X * 32 + 16), (float)(Y * 32 + 16 + 32))) ||
		AledIsFreezeTile(pGame, vec2((float)(X * 32 + 16 - 32), (float)(Y * 32 + 16))) ||
		AledIsFreezeTile(pGame, vec2((float)(X * 32 + 16 + 32), (float)(Y * 32 + 16)));
}

static bool AledBuildZoneIn(CGameClient *pGame, CGameWorld *pSrcWorld, int ActorCid, int TargetCid, int Ticks, SAledZone *pOut)
{
	pOut->Num = 0;
	pOut->Thickness = 1;
	pOut->ExitX = 0;
	pOut->ExitY = 0;
	CCharacter *pTarget = pSrcWorld->GetCharacterById(TargetCid);
	CCharacter *pActor = pSrcWorld->GetCharacterById(ActorCid);
	if(!pTarget || !pActor)
		return false;

	CGameWorld World;
	AledCopyWorld(World, pSrcWorld);
	AledCopyTee(&World, pSrcWorld, ActorCid);
	AledCopyTee(&World, pSrcWorld, TargetCid);

	// Trigger Ticks: the target may still be in the air on its way into the
	// freeze, so the tiles before the first freeze tile are ignored. Only the
	// freeze run defines the wall; the first tile after it is the exit.
	bool InFreeze = false;
	int Thickness = 0;
	int LastFx = -9999, LastFy = -9999;
	bool HaveExit = false;
	int Ex = 0, Ey = 0;
	for(int t = 0; t < Ticks; t++)
	{
		CCharacter *pT = World.GetCharacterById(TargetCid);
		CCharacter *pA = World.GetCharacterById(ActorCid);
		if(!pT || !pA)
			break;
		const bool OnFreeze = AledIsFreezeTile(pGame, pT->GetPos());
		const int Px = (int)floorf(pT->GetPos().x / 32.0f);
		const int Py = (int)floorf(pT->GetPos().y / 32.0f);
		if(OnFreeze)
		{
			InFreeze = true;
			if(Px != LastFx || Py != LastFy)
			{
				LastFx = Px;
				LastFy = Py;
				Thickness++;
			}
		}
		else if(InFreeze)
		{
			Ex = Px;
			Ey = Py;
			HaveExit = true;
			break;
		}
		// the hook drag is the target's motor: keep it in the simulation
		CNetObj_PlayerInput Idle = pA->Core()->m_Input;
		Idle.m_Direction = 0;
		Idle.m_Jump = 0;
		if(pA->Core()->m_HookState == HOOK_FLYING || pA->Core()->m_HookState == HOOK_GRABBED)
		{
			Idle.m_Hook = 1;
			Idle.m_TargetX = (int)(pA->Core()->m_HookPos.x - pA->GetPos().x);
			Idle.m_TargetY = (int)(pA->Core()->m_HookPos.y - pA->GetPos().y);
		}
		else
		{
			Idle.m_Hook = 0;
			Idle.m_TargetX = 0;
			Idle.m_TargetY = 0;
		}
		AledTickWorld(&World, ActorCid, &Idle);
	}

	if(!HaveExit)
	{
		// The target's trajectory does not cross freeze within the horizon
		// (it is frozen while already off the freeze, e.g. after being
		// dragged out).  The press spot is still STRICTLY the BFS area
		// hugging the nearest freeze boundary; if no freeze tile is within
		// the BFS radius there is no zone and no press at all.
		const int Tx = (int)floorf(pTarget->GetPos().x / 32.0f);
		const int Ty = (int)floorf(pTarget->GetPos().y / 32.0f);
		int BestX = 0, BestY = 0, BestD = 1 << 30;
		for(int dy = -5; dy <= 5; dy++)
			for(int dx = -5; dx <= 5; dx++)
			{
				const int X = Tx + dx, Y = Ty + dy;
				if(!AledIsFreezeTile(pGame, vec2((float)(X * 32 + 16), (float)(Y * 32 + 16))))
					continue;
				const int D = dx * dx + dy * dy;
				if(D < BestD)
				{
					BestD = D;
					BestX = X;
					BestY = Y;
				}
			}
		if(BestD == (1 << 30))
			return false;
		static const int aDX[4] = {1, -1, 0, 0};
		static const int aDY[4] = {0, 0, 1, -1};
		CCollision *pColl = pGame->Collision();
		int SeedX = 0, SeedY = 0, SeedD = 1 << 30;
		for(int i = 0; i < 4; i++)
		{
			const int X = BestX + aDX[i], Y = BestY + aDY[i];
			const vec2 C((float)(X * 32 + 16), (float)(Y * 32 + 16));
			if(AledIsFreezeTile(pGame, C) || (pColl && pColl->CheckPoint(C)))
				continue;
			const int D = (X - Tx) * (X - Tx) + (Y - Ty) * (Y - Ty);
			if(D < SeedD)
			{
				SeedD = D;
				SeedX = X;
				SeedY = Y;
			}
		}
		if(SeedD == (1 << 30))
			return false;
		Ex = SeedX;
		Ey = SeedY;
		Thickness = 1;
	}

	pOut->Thickness = Thickness;
	pOut->ExitX = Ex;
	pOut->ExitY = Ey;

	if(Thickness >= 2)
	{
		// 2-tile wall: the exit tile alone
		pOut->aCells[0].X = Ex;
		pOut->aCells[0].Y = Ey;
		pOut->aCells[0].Score = 0;
		pOut->Num = 1;
		return true;
	}

	// 1-tile wall: BFS around the exit (radius 5), only free cells 4-adjacent
	// to a freeze tile
	struct SAledQueue
	{
		int X, Y, D;
	};
	SAledQueue aQueue[256];
	int Head = 0, Tail = 0;
	bool aSeen[11 * 11];
	mem_zero(aSeen, sizeof(aSeen));
	aQueue[Tail].X = Ex;
	aQueue[Tail].Y = Ey;
	aQueue[Tail].D = 0;
	Tail++;
	aSeen[5 * 11 + 5] = true;
	CCollision *pColl = pGame->Collision();
	while(Head < Tail && pOut->Num < 64)
	{
		const SAledQueue C = aQueue[Head++];
		const vec2 Center((float)(C.X * 32 + 16), (float)(C.Y * 32 + 16));
		if(pColl && !pColl->CheckPoint(Center) && !AledIsFreezeTile(pGame, Center) &&
			AledTileAdjacentToFreeze(pGame, C.X, C.Y))
		{
			pOut->aCells[pOut->Num].X = C.X;
			pOut->aCells[pOut->Num].Y = C.Y;
			pOut->aCells[pOut->Num].Score = C.D;
			pOut->Num++;
		}
		static const int aDX[4] = {1, -1, 0, 0};
		static const int aDY[4] = {0, 0, 1, -1};
		for(int i = 0; i < 4; i++)
		{
			const int Nx = C.X + aDX[i];
			const int Ny = C.Y + aDY[i];
			const int Rx = Nx - Ex;
			const int Ry = Ny - Ey;
			const int Adx = Rx < 0 ? -Rx : Rx;
			const int Ady = Ry < 0 ? -Ry : Ry;
			if(Adx > 5 || Ady > 5)
				continue;
			const int Idx = (Ry + 5) * 11 + (Rx + 5);
			if(aSeen[Idx])
				continue;
			aSeen[Idx] = true;
			aQueue[Tail].X = Nx;
			aQueue[Tail].Y = Ny;
			aQueue[Tail].D = C.D + 1;
			Tail++;
		}
	}
	if(pOut->Num == 0)
	{
		pOut->aCells[0].X = Ex;
		pOut->aCells[0].Y = Ey;
		pOut->aCells[0].Score = 0;
		pOut->Num = 1;
	}
	return true;
}

static bool AledBuildZone(CGameClient *pGame, int ActorCid, int TargetCid, int Ticks, SAledZone *pOut)
{
	return AledBuildZoneIn(pGame, &pGame->m_PredictedWorld, ActorCid, TargetCid, Ticks, pOut);
}

static float AledZoneNearestDist(const SAledZone *pZone, vec2 Pos)
{
	float Best = 1e18f;
	for(int i = 0; i < pZone->Num; i++)
	{
		const vec2 C((float)(pZone->aCells[i].X * 32 + 16), (float)(pZone->aCells[i].Y * 32 + 16));
		const float S = distance(Pos, C) + (float)pZone->aCells[i].Score * 12.0f;
		if(S < Best)
			Best = S;
	}
	return Best;
}

static bool AledZoneContains(const SAledZone *pZone, int X, int Y)
{
	for(int i = 0; i < pZone->Num; i++)
		if(pZone->aCells[i].X == X && pZone->aCells[i].Y == Y)
			return true;
	return false;
}

// A knock press on a still-frozen target: the hammer unfreezes it for a moment
// and the knock pushes it toward the rescue zone. Only useful when the hook is
// not already dragging it (otherwise the reload is wasted and the final press
// gets blocked).
static bool AledKnockWouldHelp(CGameClient *pGame, int ActorCid, int TargetCid, const SAledZone *pZone)
{
	CCharacter *pActor = pGame->m_PredictedWorld.GetCharacterById(ActorCid);
	CCharacter *pTarget = pGame->m_PredictedWorld.GetCharacterById(TargetCid);
	if(!pActor || !pTarget || pActor->GetReloadTimer() != 0)
		return false;
	if(pActor->Core()->m_HookState == HOOK_GRABBED && pActor->Core()->HookedPlayer() == TargetCid)
		return false;
	CGameWorld World;
	AledCopyWorld(World, &pGame->m_PredictedWorld);
	AledCopyTee(&World, &pGame->m_PredictedWorld, ActorCid);
	AledCopyTee(&World, &pGame->m_PredictedWorld, TargetCid);
	CCharacter *pA = World.GetCharacterById(ActorCid);
	CCharacter *pT = World.GetCharacterById(TargetCid);
	if(!pA || !pT)
		return false;
	CNetObj_PlayerInput In = pA->Core()->m_Input;
	In.m_Direction = 0;
	In.m_Jump = 0;
	In.m_Hook = 0;
	In.m_WantedWeapon = WEAPON_HAMMER + 1;
	In.m_TargetX = (int)(pT->GetPos().x - pA->GetPos().x);
	In.m_TargetY = (int)(pT->GetPos().y - pA->GetPos().y);
	In.m_Fire = (pA->Core()->m_Input.m_Fire + 1) | 1;
	const int ReloadBefore = pA->GetReloadTimer();
	const float DistBefore = AledZoneNearestDist(pZone, pTarget->GetPos());
	AledTickWorld(&World, ActorCid, &In);
	pA = World.GetCharacterById(ActorCid);
	pT = World.GetCharacterById(TargetCid);
	if(!pA || !pT)
		return false;
	if(pA->GetReloadTimer() <= ReloadBefore)
		return false; // no hit
	const float DistAfter = AledZoneNearestDist(pZone, pT->GetPos());
	return DistAfter < DistBefore - 8.0f;
}

// Engine-verified press: the hammer hit lands, the target ends the tick
// unfrozen off every freeze tile and is not re-frozen within 3 more ticks.
// A press that cannot hit yet (out of reach, blocked, reload not ready)
// returns false, so the bot never wastes the 320 ms hammer reload.
static bool AledPressWouldWorkIn(CGameClient *pGame, CGameWorld *pSrcWorld, int ActorCid, int TargetCid, const SAledZone *pZone, const CNetObj_PlayerInput *pGuard = nullptr)
{
	CCharacter *pActor = pSrcWorld->GetCharacterById(ActorCid);
	CCharacter *pTarget = pSrcWorld->GetCharacterById(TargetCid);
	if(!pActor || !pTarget)
		return false;
	if(pActor->GetReloadTimer() != 0)
		return false;

	// The hammer resolves before movement. Reject an out-of-zone attempt
	// before cloning the entire world for its hit test.
	if(pZone && !AledZoneContains(pZone, (int)floorf(pTarget->GetPos().x / 32.0f), (int)floorf(pTarget->GetPos().y / 32.0f)))
		return false;

	CGameWorld World;
	AledCopyWorld(World, pSrcWorld);
	AledCopyTee(&World, pSrcWorld, ActorCid);
	AledCopyTee(&World, pSrcWorld, TargetCid);
	if(pGuard)
	{
		// Keep nearby contacts and actual hook links for the six-tick test.
		// Distant, unrelated tees otherwise give quadratic work per swing.
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pOther = World.GetCharacterById(Id);
			if(!pOther || Id == ActorCid || Id == TargetCid || pOther->Core()->HookedPlayer() == ActorCid ||
				pOther->Core()->HookedPlayer() == TargetCid || pTarget->Core()->HookedPlayer() == Id)
				continue;
			const float Reach = 192.f + 6.f * length(pOther->Core()->m_Vel);
			if(length_squared(pOther->m_Pos - pActor->m_Pos) > Reach * Reach)
				delete pOther;
		}
	}

	CCharacter *pA = World.GetCharacterById(ActorCid);
	CCharacter *pT = World.GetCharacterById(TargetCid);
	if(!pA || !pT)
		return false;

	CNetObj_PlayerInput In = pA->GetLatestInput();
	In.m_Direction = 0;
	In.m_Jump = 0;
	In.m_Hook = 0;
	In.m_WantedWeapon = WEAPON_HAMMER + 1;
	In.m_TargetX = (int)(pT->GetPos().x - pA->GetPos().x);
	In.m_TargetY = (int)(pT->GetPos().y - pA->GetPos().y);
	if(pGuard)
	{
		In.m_Direction = pGuard->m_Direction;
		In.m_Jump = pGuard->m_Jump;
		In.m_TargetX = pGuard->m_TargetX;
		In.m_TargetY = pGuard->m_TargetY;
	}
	In.m_Fire = ((In.m_Fire + 1) | 1) & INPUT_STATE_MASK;

	const int ReloadBefore = pA->GetReloadTimer();
	AledTickWorld(&World, ActorCid, &In);

	pA = World.GetCharacterById(ActorCid);
	pT = World.GetCharacterById(TargetCid);
	if(!pA || !pT)
		return false;
	// only a hammer hit sets the reload timer
	if(pA->Core()->m_ActiveWeapon != WEAPON_HAMMER || pA->GetReloadTimer() <= ReloadBefore)
		return false;
	if(pT->m_FreezeTime != 0 || pT->Core()->m_DeepFrozen)
		return false;
	if(AledIsFreezeTile(pGame, pT->GetPos()))
		return false;
	// a frozen actor cannot swing the hammer: such a press never reaches the
	// server and only burns the reload
	if(pA->m_FreezeTime > 0 || AledIsFreezeTile(pGame, pA->GetPos()))
		return false;
	for(int i = 0; i < 5; i++)
	{
		AledTickWorld(&World, ActorCid, nullptr);
		pT = World.GetCharacterById(TargetCid);
		if(!pT || pT->m_FreezeTime != 0 || (pGuard && AledPrediction::GuardFreeze(World, TargetCid, 0)))
			return false;
	}
	return true;
}

static bool AledHookRayBlocked(CGameClient *pGame, vec2 From, vec2 To)
{
	CCollision *pColl = pGame->Collision();
	vec2 HitPos;
	return pColl && pColl->IntersectLineTeleHook(From, To, &HitPos, nullptr) != 0;
}

enum
{
	ALED_PLAN_TICKS = 25,
	ALED_BUFFER_MAX = 32,
	ALED_PRESS_GATE = 63,
};

// Deterministic input policies: one whole plan each. The search simulates
// every policy to the end and keeps the plan whose engine-verified press
// (target STRICTLY inside the BFS zone) happens earliest; jumps break ties.
enum
{
	ALED_POL_WAIT,
	ALED_POL_WAIT_LEFT,
	ALED_POL_WAIT_RIGHT,
	ALED_POL_HOOK,
	ALED_POL_HOOK_LEFT,
	ALED_POL_HOOK_RIGHT,
	ALED_POL_HOOK_JUMP,
	ALED_POL_HOOK_JUMP_LEFT,
	ALED_POL_HOOK_JUMP_RIGHT,
	ALED_POL_HOOK_JUMP6,
	ALED_POL_CREEP_LEFT,
	ALED_POL_CREEP_RIGHT,
	ALED_POL_HOOK_RAY_FIRST,
	ALED_POL_HOOK_RAY_LAST = ALED_POL_HOOK_RAY_FIRST + 23,
	ALED_POL_CEILING21 = ALED_POL_HOOK_RAY_LAST + 1,
	ALED_POL_COUNT,
};

struct SAledStep
{
	CNetObj_PlayerInput In;
	vec2 ActorPos;
	vec2 TargetPos;
	bool Press;
};

struct SAledPlan
{
	SAledStep aSteps[ALED_BUFFER_MAX];
	int Num;
	int Next;
	int TargetCid;
	int Policy;
	bool Valid;
};

static SAledPlan s_aAledPlan[MAX_DUMMIES];
// Policies whose plan already failed against the current target (the press
// did not unfreeze it in the predicted world). The next search must not pick
// them again, otherwise the bot keeps replaying the same failing plan while
// the world around the target has not changed at all.
static unsigned long long s_aAledSkipMask[MAX_DUMMIES];

// One plan per trigger. `Built` marks that this dummy already planned for the
// current trigger (the target entered the freeze, or the player switched the
// current dummy); `Zone` is the BFS zone filled exactly ONCE at that moment
// and never rebuilt afterwards.
struct SAledSession
{
	bool Built;
	bool ZoneValid;
	int Cur;
	int TargetCid;
	SAledZone Zone;
};
static SAledSession s_aAledSession[MAX_DUMMIES];
static bool s_AledRetryInit[MAX_DUMMIES] = {};

namespace AledPrediction
{
int GuardMode = OFF;
bool GuardHit = false;

namespace
{
	struct CGuardState
	{
		int m_Actor = -1;
		int m_Main = -1;
		int m_Tick = -1;
		int m_Mode = OFF;
		int m_Chase = -1;
		int m_LastPress = -100;
		int m_Skipped = -1;
		const char *m_pAction = "waiting for prediction";
		CNetObj_PlayerInput m_Output{};
	};
	CGuardState s_aGuard[MAX_DUMMIES];
	CZoneRuns s_GuardRuns;

	bool CanInteract(CCharacter &Actor, CCharacter &Other)
	{
		return Actor.CanCollide(Other.GetCid()) && (Actor.Core()->m_Super || Other.Core()->m_Super ||
			(!Actor.Core()->m_Solo && !Other.Core()->m_Solo));
	}

	// The server tests the hammer's circle, not a sight ray. A thin wall
	// can prevent both walking and hooking but still permit a hammer hit.
	bool AcrossBarrier(CGameClient &Game, CCharacter &Actor, CCharacter &Other)
	{
		const vec2 Mid = (Actor.m_Pos + Other.m_Pos) * .5f;
		const auto *pCollision = Game.Collision();
		return pCollision->IntersectLine(Actor.m_Pos, Other.m_Pos, nullptr, nullptr) ||
			pCollision->GetMoveRestrictions(Mid, 0.f) || AledIsFreezeTile(&Game, Mid);
	}

	int Opponent(CGameClient &Game, CCharacter &Actor, CCharacter &Main, CGuardState &State, float Range, CTargets &aEligible)
	{
		const auto &Bot = Game.m_BotNet;
		const float Radius = (float)std::clamp(g_Config.m_KxTargetDist, 0, 10000);
		if(Radius == 0)
			return -1;
		const bool CanChase = distance(Actor.m_Pos, Main.m_Pos) <= Radius;
		// Helpers updates kx_main only while enabled. With Auto Main the saved
		// number may belong to a different player on this server.
		const int ProtectedMain = g_Config.m_KxAutoMain ? Main.GetCid() : g_Config.m_KxMain;
		CTargets aLocal{};
		for(int Id : Game.m_aLocalIds)
			if(in_range(Id, MAX_CLIENTS - 1))
				aLocal[Id] = true;
		int Best = -1;
		float Score = 1e9f;
		float NearestSkip = Radius + 1.f;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			if(aLocal[Id] || !Game.m_aClients[Id].m_Active || !Game.m_Snap.m_aCharacters[Id].m_Active)
				continue;
			auto *pT = Game.m_PredictedWorld.GetCharacterById(Id);
			if(!pT)
				continue;
			const float Dist = distance(Actor.m_Pos, pT->m_Pos);
			if(Dist > Radius)
				continue;
			const float Threat = distance(Main.m_Pos, pT->m_Pos);
			const bool InReach = Dist < (float)ALED_PRESS_GATE && (Dist <= Range || AcrossBarrier(Game, Actor, *pT));
			const bool ExplicitEnemy = Game.m_aClients[Id].m_Foe || (GuardMode == LIST && Bot.m_TargetList[Id]);
			// A distant main limits pursuit, not an immediate defensive swing.
			const char *pSkip = Id == ProtectedMain ? "protected by kx_main" : !ExplicitEnemy && Game.m_aClients[Id].m_Friend ? "friend" :
				!ExplicitEnemy && Bot.m_BotsList[Id] ? "ally in kx_bots" : !ExplicitEnemy && Bot.m_RescueList[Id] ? "ally in kx_rescue_ids" :
				!ExplicitEnemy && Bot.m_TargetList[Id] != (GuardMode == LIST) ? (GuardMode == LIST ? "not in kx_targets" : "excluded by kx_targets") :
				!CanInteract(Actor, *pT) ? "solo or separate teams" :
				BlockProtected(Game, *pT) ? "opponent frozen" :
				!InReach && (!CanChase || Threat > Radius) ? "outside main's radius" : nullptr;
			if(pSkip)
			{
				if(Dist < NearestSkip)
				{
					NearestSkip = Dist;
					State.m_Skipped = Id;
					State.m_pAction = pSkip;
				}
				continue;
			}
			aEligible[Id] = !GuardFrozen(Game, *pT);
			const float Cost = Dist + std::min(Threat, Radius) * .35f + (!aEligible[Id] ? 320.f : InReach ? -512.f : 0.f) - (State.m_Chase == Id ? 22.f : 0.f) -
				(pT->Core()->HookedPlayer() == Main.GetCid() ? 90.f : 0.f);
			if(Cost >= Score)
				continue;
			const bool Blocked = !InReach && Game.Collision()->IntersectLine(Actor.m_Pos, pT->m_Pos, nullptr, nullptr);
			const float Rank = Cost + (Blocked ? 120.f : 0.f);
			if(Rank < Score)
			{
				Best = Id;
				Score = Rank;
			}
		}
		return Best;
	}
}

	// DDNet hits everyone in a circle centred 0.75 tee diameters along aim.
	// Try glancing blows before giving up on a crowded target.
	bool ClearSwing(CGameWorld &World, CCharacter &Actor, CCharacter &Target, CNetObj_PlayerInput &Input, const CTargets &aEligible)
	{
		const float Size = Actor.GetProximityRadius();
		const float Radius = Size * .5f + Target.GetProximityRadius();
		const vec2 Delta = Target.m_Pos - Actor.m_Pos;
		const vec2 Dir = length_squared(Delta) > 0 ? normalize(Delta) : vec2(0, -1);
		for(float Angle : {0.f, .35f, -.35f, .68f, -.68f, 1.f, -1.f, 1.32f, -1.32f, 1.57f, -1.57f, 1.85f, -1.85f})
		{
			const vec2 Aim = (Dir * std::cos(Angle) + vec2(-Dir.y, Dir.x) * std::sin(Angle)) * 256.f;
			const int X = round_to_int(Aim.x), Y = round_to_int(Aim.y);
			const vec2 Hit = Actor.m_Pos + normalize(vec2(X, Y)) * (Size * .75f);
			if(length_squared(Target.m_Pos - Hit) >= Radius * Radius)
				continue;
			bool Clear = true;
			for(int Id = 0; Id < MAX_CLIENTS; ++Id)
			{
				auto *pOther = World.GetCharacterById(Id);
				if(!pOther || pOther == &Actor || pOther == &Target || aEligible[Id] || !Actor.CanCollide(Id))
					continue;
				if(length_squared(pOther->m_Pos - Hit) < (Radius + 2.f) * (Radius + 2.f))
				{
					Clear = false;
					break;
				}
			}
			if(Clear)
			{
				Input.m_TargetX = X;
				Input.m_TargetY = Y;
				return true;
			}
		}
		return false;
	}

	bool RescueSwing(CGameClient &Game, CCharacter &Actor, CCharacter &Target, const CNetObj_PlayerInput &Input)
	{
		// Native hammer, freeze timing, nearby contacts and a six-tick dry
		// exit check. A hit that immediately refreezes the ally is no rescue.
		return AledPressWouldWorkIn(&Game, &Game.m_PredictedWorld, Actor.GetCid(), Target.GetCid(), nullptr, &Input);
	}

	bool RangedInput(CGameClient &Game, CCharacter &Actor, CCharacter &Target, CNetObj_PlayerInput &Input, bool Rescue, const CTargets &aEligible)
	{
		auto &Source = Game.m_PredictedWorld;
		const int Id = Actor.GetCid(), TargetId = Target.GetCid();
		const auto &Core = *Actor.Core();
		const float Dist = distance(Actor.m_Pos, Target.m_Pos);
		if(!HelpersZone::UseWeapons || Actor.GetReloadTimer() || Actor.GetWeaponGot(WEAPON_NINJA) || (Input.m_Fire & 1) ||
			(Actor.GetLatestInput().m_Fire & 1) || GuardFrozen(Game, Actor) || !CanInteract(Actor, Target) ||
			Dist > 900.f || (!Rescue && (Dist <= 80.f || BlockProtected(Game, Target) || GuardFrozen(Game, Target))) ||
			(Rescue && (Target.m_FreezeTime <= 1 || Target.Core()->m_DeepFrozen || Target.Core()->m_LiveFrozen)))
			return false;
		// A fresh/flying hook shares its aim with the weapon. Never redirect
		// the movement controller's cast to chase a projectile lead angle.
		if(Input.m_Hook && Core.m_HookState != HOOK_GRABBED)
			return false;
		const bool Pending = Actor.GetCurrentInput().m_WantedWeapon > WEAPON_GUN && Actor.GetCurrentInput().m_WantedWeapon <= WEAPON_LASER + 1;
		if(!Pending && (Source.GameTick() + Id) % 5)
			return false;
		const auto *pTune = Source.GetTuning(Actor.GetOverriddenTuneZone());
		for(int Weapon : {WEAPON_LASER, WEAPON_SHOTGUN, WEAPON_GRENADE, WEAPON_GUN})
		{
			if(!Actor.GetWeaponGot(Weapon) || !Actor.GetWeaponAmmo(Weapon) ||
				(Rescue ? Weapon != WEAPON_LASER : Source.m_WorldConfig.m_IsDDRace && (Weapon == WEAPON_LASER || Weapon == WEAPON_GUN)) ||
				(Weapon == WEAPON_LASER && Actor.LaserHitDisabled()) || (Weapon == WEAPON_SHOTGUN && Actor.ShotgunHitDisabled()) ||
				(Weapon == WEAPON_GRENADE && Actor.GrenadeHitDisabled()) || (Weapon == WEAPON_GUN && Core.m_Jetpack))
				continue;
			const bool Beam = Weapon == WEAPON_LASER || (Weapon == WEAPON_SHOTGUN && Source.m_WorldConfig.m_IsDDRace);
			if(Beam && Dist > (float)pTune->m_LaserReach)
				continue;
			const float Speed = Weapon == WEAPON_GRENADE ? (float)pTune->m_GrenadeSpeed : Weapon == WEAPON_GUN ? (float)pTune->m_GunSpeed : (float)pTune->m_ShotgunSpeed;
			if(!Beam && Speed <= 0.f)
				continue;
			const float Flight = Beam ? 0.f : std::max(0.f, Dist - 21.f) / Speed;
			const float Curve = Weapon == WEAPON_GRENADE ? (float)pTune->m_GrenadeCurvature : Weapon == WEAPON_GUN ? (float)pTune->m_GunCurvature : (float)pTune->m_ShotgunCurvature;
			vec2 Aim = Target.m_Pos - Actor.m_Pos + Target.Core()->m_Vel * (Flight * Source.GameTickSpeed());
			if(!Beam)
				Aim.y -= Curve / 10000.f * Speed * Speed * Flight * Flight;
			if(length_squared(Aim) < 1.f)
				continue;
			const int Horizon = Beam ? (Rescue ? 8 : 30) : std::clamp((int)std::ceil(Flight * Source.GameTickSpeed()) + 10, 12, 40);
			for(float Offset : {0.f, -.045f, .045f})
			{
				CNetObj_PlayerInput Shot = Input;
				const vec2 Dir = direction(angle(Aim) + Offset);
				Shot.m_TargetX = round_to_int(Dir.x * 512.f);
				Shot.m_TargetY = round_to_int(Dir.y * 512.f);
				Shot.m_WantedWeapon = Weapon + 1;
				Shot.m_NextWeapon = Shot.m_PrevWeapon = 0;
				const bool Prepare = Actor.GetActiveWeapon() != Weapon && Actor.GetCurrentInput().m_WantedWeapon != Weapon + 1;
				CGameWorld Hit, Baseline;
				AledCopyWorld(Hit, &Source);
				AledCopyWorld(Baseline, &Source);
				for(CGameWorld *pWorld : {&Hit, &Baseline})
				{
					for(int Other = 0; Other < MAX_CLIENTS; ++Other)
						if(auto *pTee = pWorld->GetCharacterById(Other))
							pTee->m_CanMoveInFreeze = false;
					if(Prepare)
						AledTickWorld(pWorld, Id, &Shot);
				}
				if(!Hit.GetCharacterById(Id) || !Hit.GetCharacterById(TargetId) || !Baseline.GetCharacterById(Id) || !Baseline.GetCharacterById(TargetId))
					continue;
				const int ShotTick = Hit.GameTick();
				bool Safe = true, Changed = false, Useful = false, Fired = false;
				int Dry = 0;
				for(int T = 0; T < Horizon && Safe; ++T)
				{
					if(T == 0)
					{
						// Non-DDRace damage is not modelled by CCharacter. Still
						// require its real first collision, including intervening tees.
						if(Beam && !Source.m_WorldConfig.m_IsDDRace)
						{
							auto *pSelf = Hit.GetCharacterById(Id);
							vec2 End = pSelf->m_Pos + Dir * (float)pTune->m_LaserReach, At;
							Hit.Collision()->IntersectLineTeleWeapon(pSelf->m_Pos, End, nullptr, &End);
							auto *pFirst = Hit.IntersectCharacter(pSelf->m_Pos, End, 0.f, At, pSelf, Id);
							if(!pFirst || pFirst->GetCid() != TargetId)
								break;
							Useful = true;
						}
						Shot.m_Fire = ((Shot.m_Fire + 1) | 1) & INPUT_STATE_MASK;
					}
					else
					{
						if(Shot.m_Fire & 1)
							Shot.m_Fire = (Shot.m_Fire + 1) & INPUT_STATE_MASK;
						Shot.m_Direction = Shot.m_Jump = 0;
					}
					// Check the native projectile's next segment before Tick can
					// destroy it. Plain gun hits do not alter predicted velocity.
					for(auto *p = Hit.FindFirst(CGameWorld::ENTTYPE_PROJECTILE); p; p = p->TypeNext())
					{
						auto *pShot = static_cast<CProjectile *>(p);
						if(pShot->GetOwner() != Id || pShot->GetStartTick() != ShotTick || pShot->GetType() != Weapon)
							continue;
						const float Time = (Hit.GameTick() - ShotTick) / (float)Hit.GameTickSpeed();
						const vec2 Start = pShot->GetPos(Time);
						vec2 End = pShot->GetPos(Time + 1.f / Hit.GameTickSpeed()), At;
						Hit.Collision()->IntersectLine(Start, End, &End, nullptr);
						auto *pFirst = Hit.IntersectCharacter(Start, End, 6.f, At, Hit.GetCharacterById(Id), Id);
						if(pFirst && (pFirst->GetCid() == TargetId || aEligible[pFirst->GetCid()]))
							Useful |= Weapon == WEAPON_GUN || (!Source.m_WorldConfig.m_IsDDRace && Weapon == WEAPON_SHOTGUN);
						else if(pFirst)
							Safe = false;
					}
					CNetObj_PlayerInput Wait = Shot;
					Wait.m_Fire = Input.m_Fire;
					AledTickWorld(&Baseline, Id, &Wait);
					AledTickWorld(&Hit, Id, &Shot);
					const auto *pA = Hit.GetCharacterById(Id);
					auto *pT = Hit.GetCharacterById(TargetId);
					auto *pB = Baseline.GetCharacterById(TargetId);
					if(!pA || !pT || !pB || pA->m_FreezeTime || pA->Core()->m_DeepFrozen || pA->Core()->m_LiveFrozen || GuardHazard(Hit, Id))
					{
						Safe = false;
						break;
					}
					Fired |= pA->GetActiveWeapon() == Weapon && pA->GetAttackTick() == ShotTick;
					for(int Other = 0; Other < MAX_CLIENTS && Safe; ++Other)
					{
						if(Other == Id || Other == TargetId || aEligible[Other])
							continue;
						auto *pH = Hit.GetCharacterById(Other);
						auto *pW = Baseline.GetCharacterById(Other);
						Safe = (!pH && !pW) || (pH && pW && pH->m_FreezeTime == pW->m_FreezeTime &&
							length_squared(pH->m_Pos - pW->m_Pos) < .01f && length_squared(pH->Core()->m_Vel - pW->Core()->m_Vel) < .01f);
					}
					Changed |= length_squared(pT->Core()->m_Vel - pB->Core()->m_Vel) > .25f || pT->m_FreezeTime != pB->m_FreezeTime;
					if(!Rescue && pB->m_FreezeTime && !pT->m_FreezeTime)
						Safe = false; // Never pull an opponent out of an already successful throw.
					if(Rescue)
					{
						Dry = Changed && !pT->m_FreezeTime && !GuardFreeze(Hit, TargetId, 0) ? Dry + 1 : 0;
						Useful = Dry >= 6 && pB->m_FreezeTime > 0;
					}
					else if(Changed)
					{
						Useful |= pT->m_FreezeTime > 0 && !pB->m_FreezeTime;
						if(Weapon == WEAPON_SHOTGUN)
							Useful |= distance(pA->m_Pos, pT->m_Pos) + 4.f < distance(pA->m_Pos, pB->m_Pos);
						else if(Weapon == WEAPON_GRENADE)
							Useful |= dot(pT->m_Pos - pB->m_Pos, normalize(Target.m_Pos - Actor.m_Pos)) > 12.f;
					}
				}
				if(!Safe || !Useful || !Fired)
					continue;
				Input.m_WantedWeapon = Weapon + 1;
				Input.m_NextWeapon = Input.m_PrevWeapon = 0;
				Input.m_TargetX = round_to_int(Dir.x * 512.f);
				Input.m_TargetY = round_to_int(Dir.y * 512.f);
				if(!Prepare)
					Input.m_Fire = ((Input.m_Fire + 1) | 1) & INPUT_STATE_MASK;
				return true;
			}
		}
		return false;
	}

	bool AimPlayerHook(CGameWorld &World, CCharacter &Actor, CCharacter &Target, CNetObj_PlayerInput &Input)
	{
		const auto &Core = *Actor.Core();
		if(Core.m_HookHitDisabled || !Core.m_Tuning.m_PlayerHooking || !CanInteract(Actor, Target))
			return false;
		if(Core.m_HookState == HOOK_GRABBED)
			return Core.HookedPlayer() == Target.GetCid();
		const bool Flying = Core.m_HookState == HOOK_FLYING;
		const float Reach = Core.m_Tuning.m_HookLength;
		const float Speed = Core.m_Tuning.m_HookFireSpeed;
		const float Dist = distance(Actor.m_Pos, Target.m_Pos);
		if((!Flying && Core.m_HookState != HOOK_IDLE) || Dist > Reach || Speed <= 0.f || Reach <= 42.f)
			return false;

		// The core casts from 42 px forward, then advances by one segment
		// per tick. Test the quantized ray against the first tee on each
		// segment, including a moving blocker on a later segment.
		constexpr int MaxFlight = 8;
		constexpr float Radius = CCharacterCore::PhysicalSize() + 2.f;
		const float Offset = Flying ? distance(Core.m_HookPos, Core.m_Pos) : 42.f;
		const int Ticks = std::clamp((int)std::ceil((Reach - Offset) / Speed), 1, MaxFlight);
		std::array<vec2, MaxFlight> aPos;
		aPos[0] = Target.m_Pos;
		if(Ticks > 1)
		{
			CWorldCore Probe;
			Probe.m_vSwitchers = World.m_Core.m_vSwitchers;
			auto Body = *Target.Core();
			Body.SetCoreWorld(&Probe, World.Collision(), World.Teams());
			Body.SetAntiPingInterfereCallback([](int, bool) {});
			if(Target.m_FreezeTime || Body.m_LiveFrozen || Body.m_DeepFrozen)
				Body.m_Input = {};
			Probe.m_apCharacters[Target.GetCid()] = &Body;
			for(int T = 1; T < Ticks; ++T)
			{
				Body.Tick(true);
				Body.Move();
				Body.Quantize();
				aPos[T] = Body.m_Pos;
			}
		}
		const auto Connects = [&](vec2 Dir) {
			vec2 Start = Flying ? Core.m_HookPos : Actor.m_Pos + Dir * 42.f;
			if(!Flying && World.Collision()->IntersectLineTeleHookFast(Actor.m_Pos, Start, nullptr, nullptr))
				return false;
			for(int T = 0; T < Ticks; ++T)
			{
				vec2 End = Start + Dir * Speed;
				if(distance(Actor.m_Pos, End) > Reach)
					End = Actor.m_Pos + normalize(End - Actor.m_Pos) * Reach;
				const int Tile = World.Collision()->IntersectLineTeleHookFast(Start, End, &End, nullptr);
				int First = -1;
				float Nearest = 1e20f;
				for(int Id = 0; Id < MAX_CLIENTS; ++Id)
				{
					auto *pOther = World.GetCharacterById(Id);
					if(!pOther || pOther == &Actor || !CanInteract(Actor, *pOther))
						continue;
					const vec2 Pos = pOther == &Target ? aPos[T] : pOther->m_Pos + pOther->Core()->m_Vel * T;
					vec2 Closest;
					if(length_squared(Pos - Start) < Nearest && closest_point_on_line(Start, End, Pos, Closest) &&
						length_squared(Closest - Pos) < Radius * Radius)
					{
						First = Id;
						Nearest = length_squared(Pos - Start);
					}
				}
				if(First >= 0)
					return First == Target.GetCid();
				if(Tile)
					return false;
				Start = End;
			}
			return false;
		};
		if(Flying)
			return Connects(Core.m_HookDir);
		int Lead = 0;
		while(Lead + 1 < Ticks && distance(Actor.m_Pos, aPos[Lead]) > 42.f + (Lead + 1) * Speed)
			++Lead;
		const vec2 Centre = aPos[Lead] - Actor.m_Pos;
		if(length_squared(Centre) < 1.f)
			return false;
		const vec2 Normal = normalize(vec2(-Centre.y, Centre.x));
		for(float Edge : {0.f, 14.f, -14.f, 24.f, -24.f, 28.f, -28.f})
		{
			const vec2 Aim = normalize(Centre + Normal * Edge) * 512.f;
			const int X = round_to_int(Aim.x), Y = round_to_int(Aim.y);
			if(!Connects(normalize(vec2(X, Y))))
				continue;
			Input.m_TargetX = X;
			Input.m_TargetY = Y;
			return true;
		}
		return false;
	}

namespace
{
	void Decide(CGameClient &Game, CGuardState &State, CCharacter &Actor, CCharacter &Main, CNetObj_PlayerInput &Input)
	{
		CGameWorld &World = Game.m_PredictedWorld;
		const auto &Core = *Actor.Core();
		if(Core.m_DeepFrozen || Core.m_LiveFrozen || Actor.m_FreezeTime || GuardFreeze(World, State.m_Actor, 0))
		{
			State.m_pAction = "dummy frozen";
			State.m_Chase = -1;
			return;
		}
		const bool OnStrip = GuardFreeze(World, State.m_Main, 0);
		const int FreezeEnd = Game.m_aClients[State.m_Main].m_FreezeEnd;
		const bool Frozen = Main.m_FreezeTime > 0 || Main.Core()->m_LiveFrozen || Main.Core()->m_DeepFrozen ||
			FreezeEnd == -1 || FreezeEnd > World.GameTick();
		const bool Rescue = Frozen || OnStrip || GuardFreeze(World, State.m_Main, std::clamp(g_Config.m_KxAledTriggerTicks, 0, 12));
		const bool Request = GuardHit && !Rescue;
		// A server without DDNetCharacter only reports the selected weapon.
		// Request the hammer there, but wait for selection before pressing.
		const bool Hammer = !Actor.HammerHitDisabled() && !Actor.GetWeaponGot(WEAPON_NINJA) &&
			(Core.m_ActiveWeapon == WEAPON_HAMMER || Actor.GetWeaponGot(WEAPON_HAMMER) ||
				(!Game.m_Snap.m_aCharacters[State.m_Actor].m_HasExtendedData && Core.m_ActiveWeapon != WEAPON_NINJA));
		const float Range = (float)std::clamp(g_Config.m_KxFireDist, 32, 63);
		CTargets aEligible{};
		const bool RangedAttack = HelpersZone::UseWeapons && !Actor.GetWeaponGot(WEAPON_NINJA) &&
			((Actor.GetWeaponGot(WEAPON_SHOTGUN) && !Actor.ShotgunHitDisabled()) || (Actor.GetWeaponGot(WEAPON_GRENADE) && !Actor.GrenadeHitDisabled()) ||
				(!World.m_WorldConfig.m_IsDDRace && (Actor.GetWeaponGot(WEAPON_GUN) || Actor.GetWeaponGot(WEAPON_LASER))));
		State.m_Chase = !Rescue && !Request && (Hammer || RangedAttack) && GuardMode >= LIST ? Opponent(Game, Actor, Main, State, Range, aEligible) : -1;
		const bool Attack = State.m_Chase != -1;
		if(Attack)
			State.m_Skipped = -1;
		CCharacter &Target = Attack ? *World.GetCharacterById(State.m_Chase) : Main;
		const vec2 Delta = Target.m_Pos - Actor.m_Pos;
		const float Dist = length(Delta);
		Input.m_WantedWeapon = Hammer ? WEAPON_HAMMER + 1 : 0;
		Input.m_TargetX = round_to_int(Delta.x);
		Input.m_TargetY = round_to_int(Delta.y);
		if(!Input.m_TargetX && !Input.m_TargetY)
			Input.m_TargetY = -1;
		const bool Interact = CanInteract(Actor, Target);
		// Once clear, close the last few pixels for the hammer. Continuing
		// to backpedal here would hold a frozen tee just beyond hammer reach.
		const bool CanHook = !Core.m_HookHitDisabled && Core.m_Tuning.m_PlayerHooking && Dist <= (float)Core.m_Tuning.m_HookLength;
		const auto Action = Attack ? BlockAction(Game, Actor, Target, Hammer, CanHook) : EBlockAction::CHASE;
		if((Attack || Rescue) && Action != EBlockAction::RELEASE && Action != EBlockAction::WAIT_THAW && Dist > 80.f && HelpersZone::UseWeapons && !Actor.GetReloadTimer() &&
			(Rescue ? Actor.GetWeaponGot(WEAPON_LASER) : Actor.GetWeaponGot(WEAPON_SHOTGUN) || Actor.GetWeaponGot(WEAPON_GRENADE) ||
				(!World.m_WorldConfig.m_IsDDRace && (Actor.GetWeaponGot(WEAPON_GUN) || Actor.GetWeaponGot(WEAPON_LASER)))))
		{
			CNetObj_PlayerInput Ranged = Input;
			GuardMovement(World, State.m_Actor, Target.GetCid(), std::min(300.f, Dist), Ranged, false, nullptr, EBlockAction::COVER);
			if(RangedInput(Game, Actor, Target, Ranged, !Attack, aEligible))
			{
				Input = Ranged;
				if(Input.m_Fire & 1)
					State.m_LastPress = State.m_Tick;
				State.m_pAction = Attack ? "ranged attack" : "laser rescue";
				return;
			}
		}
		if(Attack && HelpersZone::ChaseFreeze && Dist > 96.f && Action != EBlockAction::PULL && Action != EBlockAction::DRAG &&
			Action != EBlockAction::WAIT_THAW && Action != EBlockAction::RELEASE && ZoneCrossing(World, Actor, Target.m_Pos, Input, &s_GuardRuns))
		{
			State.m_pAction = "crossing freeze towards opponent";
			return;
		}
		if(Action == EBlockAction::RELEASE)
		{
			GuardMovement(World, State.m_Actor, -1, 0.f, Input, false);
			State.m_pAction = "releasing opponent into freeze";
			return;
		}
		const bool MakeRoom = Action == EBlockAction::PULL || Action == EBlockAction::DRAG || OnStrip || (Frozen && GuardNeedsRoom(World, State.m_Actor, State.m_Main));
		const bool Pull = Interact && (MakeRoom || (Frozen && Dist >= 60.f) || (Attack && Action == EBlockAction::CHASE && Dist >= Range));
		Input.m_Hook = Pull && AimPlayerHook(World, Actor, Target, Input);
		// At 61 px of vertical separation there are only 15 px of lateral
		// hammer reach left. Standing 40 px to the side can never work.
		float Stand = (float)std::clamp(g_Config.m_KxMainStandDist, 48, 320);
		if(MakeRoom && Input.m_Hook)
			Stand = std::min(215.f, (float)Core.m_Tuning.m_HookLength * .8f);
		else if(Rescue || Attack || Request)
		{
			const float Reach = Attack ? Range : 62.f;
			Stand = std::clamp(std::sqrt(std::max(0.f, Reach * Reach - Delta.y * Delta.y)) - 6.f, 3.f, 36.f);
		}
		const bool PlayerHook = Input.m_Hook;
		if(Action == EBlockAction::WAIT_THAW)
		{
			Stand = std::clamp(Range - 7.f, 25.f, 45.f);
			auto Precast = Input;
			Precast.m_Hook = 1;
			if(Attack && CanHook && AimPlayerHook(World, Actor, Target, Precast) && CanHookThaw(Game, Actor, Target, 1 - g_Config.m_ClDummy, Precast))
				Input = Precast;
		}
		GuardMovement(World, State.m_Actor, Target.GetCid(), Stand, Input, MakeRoom, nullptr, Action);
		if(Action == EBlockAction::WAIT_THAW)
		{
			State.m_pAction = "waiting for opponent to thaw";
			return;
		}
		if(Action == EBlockAction::PRESS)
		{
			State.m_pAction = "waiting for a throw into freeze";
			return;
		}
		if(Action == EBlockAction::CHANGE_SIDE || Action == EBlockAction::PULL || Action == EBlockAction::DRAG)
		{
			State.m_pAction = MakeRoom ? "pulling into freeze" : "moving behind opponent";
			return;
		}
		if(State.m_Skipped >= 0)
			return; // Escort movement is ready. Keep the closest exclusion reason for kx_guard.
		State.m_pAction = !Hammer ? "no hammer or hits disabled" : !Interact ? "solo or separate teams" :
			Input.m_Hook && !PlayerHook ? "hooking terrain" : Attack && Input.m_Hook ? "pulling opponent" :
			Rescue ? "rescuing main" : Request ? "approaching main for hit" : Attack ? "chasing" :
			GuardMode == RESCUE ? "rescue only: use kx_guard 3 to attack" : !g_Config.m_KxTargetDist ? "kx_target_dist 0" :
			GuardMode == LIST && !Game.m_BotNet.m_aTargetIDsStr[0] ? "empty kx_targets" : "no eligible target nearby";
		if(!Hammer || !Interact || (!Attack && !Request && (Main.m_FreezeTime <= 1 || Main.Core()->m_DeepFrozen || Main.Core()->m_LiveFrozen)))
			return;
		if(Actor.GetReloadTimer() || Core.m_ActiveWeapon != WEAPON_HAMMER || State.m_Tick - State.m_LastPress < 3)
		{
			State.m_pAction = "reload or weapon switch";
			return;
		}
		if(Dist >= (float)ALED_PRESS_GATE || (Attack && Dist > Range && !AcrossBarrier(Game, Actor, Target)))
			return;
		CNetObj_PlayerInput Swing = Input;
		Swing.m_Hook = 0;
		if(!ClearSwing(World, Actor, Target, Swing, aEligible))
		{
			// A protected tee beside the nearest enemy need not prevent a
			// safe hit on the other side. Never substitute a rescue target.
			int Alternative = -1;
			for(int Id = 0; Attack && Id < MAX_CLIENTS; ++Id)
			{
				if(!aEligible[Id] || Id == State.m_Chase)
					continue;
				auto &Other = *World.GetCharacterById(Id);
				const float OtherDist = distance(Actor.m_Pos, Other.m_Pos);
				if(OtherDist >= (float)ALED_PRESS_GATE || (OtherDist > Range && !AcrossBarrier(Game, Actor, Other)))
					continue;
				const auto OtherAction = BlockAction(Game, Actor, Other, Hammer, CanHook);
				if((OtherAction == EBlockAction::PUSH || OtherAction == EBlockAction::CHASE) &&
					ClearSwing(World, Actor, Other, Swing, aEligible))
				{
					Alternative = Id;
					break;
				}
			}
			if(Alternative < 0)
			{
				State.m_pAction = "protected tee in hammer area";
				return;
			}
			State.m_Chase = Alternative;
		}
		if(!Attack && !Request && !AledPressWouldWorkIn(&Game, &World, State.m_Actor, State.m_Main, nullptr, &Swing))
		{
			State.m_pAction = "rescue would fail";
			return;
		}
		Input = Swing;
		Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		State.m_pAction = Attack ? "attack" : Request ? "requested hit" : "rescue hit";
	}
}

void GuardStatus(CGameClient &Game, char *pText, int Size)
{
	const int Main = g_Config.m_ClDummy;
	const int Slot = Main == 0 ? 1 : 0;
	const auto &State = s_aGuard[Slot];
	const auto &Bot = Game.m_BotNet.m_aDummies[Slot];
	const char *pReason = GuardMode == OFF ? "off" : !g_Config.m_KxAledEnabled ? "need kx_aled_enabled 1" :
		Main > 1 ? "select slot 0 or 1" : Game.m_aLocalIds[Slot] < 0 ? "missing partner: dummy_connect 1" :
		!GuardSlot(Game, Slot) ? "holding Helpers block zone" :
		Game.m_Tas.IsJoined() || Game.m_Tas.IsRealPlaying() || Game.m_Tas.IsPreparing() ? "TAS" :
		Game.m_FastPractice.Enabled() ? "Fast Practice" : g_Config.m_ClDummyControl ? "cl_dummy_control" :
		g_Config.m_ClDummyHammer ? "cl_dummy_hammer" : g_Config.m_KxCopyMoves ? "kx_copy_moves" :
		g_Config.m_ClDummyCopyMoves && (!g_Config.m_KxSmartCopyMoves || Game.m_BotNet.m_aSmartCopyAllow[Slot]) ? "cl_dummy_copy_moves" :
		g_Config.m_KxFlyRide || (g_Config.m_KxTripleFly && !g_Config.m_KxHelpers) ? "fly" : Bot.m_MacroPlaying || Bot.m_MacroRecording ? "macro" :
		Bot.m_PathfinderGoActive ? "pathfinder" : State.m_Mode != GuardMode ? "waiting for tick" : State.m_pAction;
	char aSkip[32] = "";
	if(State.m_Skipped >= 0 && State.m_Mode == GuardMode)
		str_format(aSkip, sizeof(aSkip), " skipped=%d", State.m_Skipped);
	str_format(pText, Size, "mode=%d slot=%d actor=%d target=%d last_press=%d%s: %s (0 off, 1 rescue, 2 IDs, 3 nearby)",
		GuardMode, Slot, Game.m_aLocalIds[Slot], State.m_Chase, State.m_LastPress < 0 ? -1 : State.m_LastPress, aSkip, pReason);
}

bool GuardSlot(const CGameClient &Game, int Slot)
{
	return GuardMode != OFF && g_Config.m_KxAledEnabled && in_range(g_Config.m_ClDummy, 1) && Slot == 1 - g_Config.m_ClDummy &&
		!(g_Config.m_KxHelpers && HelpersZone::Mode != HelpersZone::TARGET && Game.m_BotNet.m_HelpersDummyList[Slot]);
}

int GuardTarget(const CGameClient &Game, int Slot)
{
	if(!GuardSlot(Game, Slot) || GuardMode < LIST)
		return -1;
	const auto &State = s_aGuard[Slot];
	return State.m_Mode == GuardMode && State.m_Actor == Game.m_aLocalIds[Slot] && State.m_Main == Game.m_aLocalIds[g_Config.m_ClDummy] ? State.m_Chase : -1;
}

bool GuardInput(CGameClient &Game, int Slot, int Tick, CNetObj_PlayerInput &Input)
{
	if(!in_range(Slot, 1) || Slot == g_Config.m_ClDummy)
		return false;
	auto &State = s_aGuard[Slot];
	const bool Enabled = GuardSlot(Game, Slot);
	if(!Enabled && State.m_Actor < 0)
		return false;
	const int Actor = Game.m_aLocalIds[Slot];
	const int Main = Game.m_aLocalIds[g_Config.m_ClDummy];
	const auto &Bot = Game.m_BotNet.m_aDummies[Slot];
	const bool Copy = (g_Config.m_ClDummyCopyMoves && (!g_Config.m_KxSmartCopyMoves || Game.m_BotNet.m_aSmartCopyAllow[Slot])) || g_Config.m_KxCopyMoves;
	const bool TripleFlyOwnsInput = g_Config.m_KxTripleFly && !g_Config.m_KxHelpers;
	if(!Enabled || Copy || g_Config.m_ClDummyControl || g_Config.m_ClDummyHammer || g_Config.m_KxFlyRide || TripleFlyOwnsInput ||
		Bot.m_MacroPlaying || Bot.m_MacroRecording || Bot.m_PathfinderGoActive)
	{
		if(Actor >= 0 && State.m_Actor == Actor && !Copy && !Bot.m_MacroPlaying && !Bot.m_PathfinderGoActive && !Bot.m_AledOwnsInput &&
			!g_Config.m_KxFlyRide && !TripleFlyOwnsInput)
		{
			// cl_dummy_control writes jump/hook/fire itself, but leaves direction and weapon untouched.
			if(!g_Config.m_ClDummyControl)
				AledDropInput(&Input);
			Input.m_Direction = Input.m_WantedWeapon = 0;
			Game.m_Controls.m_aInputData[Slot] = Input;
		}
		State = {};
		return false;
	}
	if(State.m_Actor != Actor || State.m_Main != Main || State.m_Mode != GuardMode || Tick < State.m_Tick)
		State = {};
	if(State.m_Actor >= 0 && State.m_Tick == Tick)
	{
		Input = State.m_Output;
		return true;
	}
	State.m_Actor = Actor;
	State.m_Main = Main;
	State.m_Tick = Tick;
	State.m_Mode = GuardMode;
	State.m_Skipped = -1;
	AledDropInput(&Input);
	Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
	Input.m_TargetX = 0;
	Input.m_TargetY = -1;
	CGameWorld &World = Game.m_PredictedWorld;
	auto *pSelf = World.GetCharacterById(Actor);
	auto *pMain = World.GetCharacterById(Main);
	if(pSelf && pMain && pSelf != pMain && World.Collision() && World.TuningList() && !Game.m_Snap.m_SpecInfo.m_Active &&
		Game.m_aClients[Actor].m_Active && Game.m_aClients[Main].m_Active && Game.m_Snap.m_aCharacters[Actor].m_Active && Game.m_Snap.m_aCharacters[Main].m_Active)
	{
		Decide(Game, State, *pSelf, *pMain, Input);
		const bool Press = Input.m_Fire & 1;
		ProtectFrozen(Game, *pSelf, Slot, State.m_Chase < 0 ? Main : -1, Input, State.m_Chase);
		if(Input.m_Fire & 1)
		{
			State.m_LastPress = Tick;
			if(State.m_Chase >= 0 && HelpersZone::Combat.Active(World, Actor))
			{
				const vec2 Goal = World.GetCharacterById(State.m_Chase)->m_Pos;
				const auto Key = HelpersZone::CRouteMemory::Key(World.Collision()->GetPureMapIndex(pSelf->m_Pos), Goal - pSelf->m_Pos, pSelf->IsGrounded(), pSelf->Core()->m_Vel.y);
				HelpersZone::Combat.Record(Actor, World.GameTick(), Key, pSelf->m_Pos, Goal, HelpersZone::CRouteMemory::HOOK, State.m_Chase);
			}
		}
		else if(Press)
			State.m_pAction = "protected tee in hammer area";
	}
	else
	{
		State.m_Chase = -1;
		State.m_pAction = "waiting for both characters in prediction";
	}
	State.m_Output = Input;
	return true;
}
}

void AledPrediction::ResetSlot(int Slot)
{
	if(!in_range(Slot, MAX_DUMMIES - 1))
		return;
	const int Actor = s_aGuard[Slot].m_Actor;
	if(in_range(Actor, MAX_CLIENTS - 1))
		s_GuardRuns.m_aRuns[Actor] = {};
	s_aGuard[Slot] = {};
	s_AledRetryInit[Slot] = false;
	s_aAledSession[Slot].Built = false;
	s_aAledPlan[Slot].Valid = false;
	s_aAledSkipMask[Slot] = 0;
}

// A hook ray that ends on a tile the hook can actually attach to (solid or
// teleport). nohook / death / nothing at all are not worth firing: the hook
// would only retract and waste ticks.
static bool AledHookRayHookable(CGameClient *pGame, vec2 From, vec2 To)
{
	CCollision *pColl = pGame->Collision();
	if(!pColl)
		return false;
	vec2 HitPos;
	const int Hit = pColl->IntersectLineTeleHook(From, To, &HitPos, nullptr);
	// a hook only attaches to solid ground (or a hook-teleporter); nohook,
	// death and every other special tile are not grab points
	return Hit == TILE_SOLID || Hit == TILE_TELEINHOOK;
}

static void AledPolicyInput(CGameClient *pGame, CGameWorld *pWorld, int ActorCid, int TargetCid, int Policy, int Tick, CNetObj_PlayerInput *pOut)
{
	mem_zero(pOut, sizeof(*pOut));
	pOut->m_WantedWeapon = WEAPON_HAMMER + 1;
	CCharacter *pA = pWorld->GetCharacterById(ActorCid);
	CCharacter *pT = pWorld->GetCharacterById(TargetCid);
	if(!pA || !pT)
		return;
	const vec2 AP = pA->GetPos();
	const vec2 TP = pT->GetPos();
	pOut->m_TargetX = (int)(TP.x - AP.x);
	pOut->m_TargetY = (int)(TP.y - AP.y);

	const bool JumpNow =
		((Policy == ALED_POL_HOOK_JUMP || Policy == ALED_POL_HOOK_JUMP_LEFT ||
		  Policy == ALED_POL_HOOK_JUMP_RIGHT) && Tick == 1) ||
		(Policy == ALED_POL_HOOK_JUMP6 && Tick == 6) ||
		(Policy == ALED_POL_CEILING21 && Tick == 21);
	pOut->m_Jump = JumpNow ? 1 : 0;

	// 24 ray-validated hook fire angles (the same sweep the old input
	// enumeration used); the plan builder only keeps rays that end on a
	// hookable tile
	if(Policy >= ALED_POL_HOOK_RAY_FIRST && Policy <= ALED_POL_HOOK_RAY_LAST)
	{
		if(pA->Core()->m_HookState == HOOK_IDLE)
		{
			const int Ray = Policy - ALED_POL_HOOK_RAY_FIRST;
			const float Ang = (-5.0f / 6.0f) * pi + ((float)Ray / 23.0f) * (10.0f / 6.0f) * pi;
			pOut->m_Hook = 1;
			pOut->m_TargetX = (int)(cosf(Ang) * 256.0f);
			pOut->m_TargetY = (int)(sinf(Ang) * 256.0f);
			return;
		}
		pOut->m_Hook = 1;
		pOut->m_TargetX = (int)(pA->Core()->m_HookPos.x - AP.x);
		pOut->m_TargetY = (int)(pA->Core()->m_HookPos.y - AP.y);
		return;
	}

	// ceiling anchor: hang on the solid ceiling so the actor never steps on a
	// freeze floor, release, then hook the target and drag it up
	if(Policy == ALED_POL_CEILING21 && Tick <= 3)
	{
		pOut->m_Hook = 1;
		pOut->m_TargetX = 0;
		pOut->m_TargetY = -256;
		return;
	}
	if(Policy == ALED_POL_CEILING21 && Tick == 4)
		return;

	int Dir = 0;
	bool Creep = false;
	switch(Policy)
	{
	case ALED_POL_WAIT_LEFT: Dir = -1; break;
	case ALED_POL_WAIT_RIGHT: Dir = 1; break;
	case ALED_POL_HOOK_LEFT: Dir = -1; break;
	case ALED_POL_HOOK_RIGHT: Dir = 1; break;
	case ALED_POL_HOOK_JUMP_LEFT: Dir = -1; break;
	case ALED_POL_HOOK_JUMP_RIGHT: Dir = 1; break;
	case ALED_POL_CREEP_LEFT: Dir = -1; Creep = true; break;
	case ALED_POL_CREEP_RIGHT: Dir = 1; Creep = true; break;
	default: Dir = 0; break;
	}

	const bool WantHook = Policy != ALED_POL_WAIT && Policy != ALED_POL_WAIT_LEFT &&
		Policy != ALED_POL_WAIT_RIGHT;
	pOut->m_Direction = Dir;
	if(!WantHook)
		return;
	if(pA->Core()->m_HookState == HOOK_IDLE)
	{
		if(!AledHookRayBlocked(pGame, AP, TP))
		{
			pOut->m_Hook = 1;
			return;
		}
		if(Creep)
		{
			int Step = Dir != 0 ? Dir : 1;
			if((pA->Core()->m_Vel.x > 2.0f && Step > 0) || (pA->Core()->m_Vel.x < -2.0f && Step < 0))
				Step = -Step;
			pOut->m_Direction = Step;
			return;
		}
		return;
	}
	pOut->m_Hook = 1;
	pOut->m_TargetX = (int)(pA->Core()->m_HookPos.x - AP.x);
	pOut->m_TargetY = (int)(pA->Core()->m_HookPos.y - AP.y);
}

static bool AledBuildPlanIn(CGameClient *pGame, CGameWorld *pSrc, int ActorCid, int TargetCid, const SAledZone *pZone, unsigned long long SkipMask, SAledPlan *pOut)
{
	const CCharacter *pActor = pSrc->GetCharacterById(ActorCid);
	if(!pActor || !pSrc->GetCharacterById(TargetCid))
		return false;
	int BestKey = 1 << 30;
	SAledPlan Best;
	Best.Num = 0;
	Best.Policy = -1;
	Best.Valid = false;

	for(int Pol = 0; Pol < ALED_POL_COUNT; Pol++)
	{
		if(Pol < 64 && ((SkipMask >> Pol) & 1ull))
			continue; // this plan already failed against this target
		// Only hook rays that really end on a hookable tile are worth a plan:
		// firing at a nohook / death wall (or into empty space) only retracts
		// the hook and wastes ticks.
		{
			const vec2 From = pActor->m_Pos;
			const float HookLen = pActor->Core()->m_Tuning.m_HookLength;
			if(Pol == ALED_POL_CEILING21)
			{
				if(!AledHookRayHookable(pGame, From, From + vec2(0.0f, -HookLen)))
					continue;
			}
			else if(Pol >= ALED_POL_HOOK_RAY_FIRST && Pol <= ALED_POL_HOOK_RAY_LAST)
			{
				const int Ray = Pol - ALED_POL_HOOK_RAY_FIRST;
				const float Ang = (-5.0f / 6.0f) * pi + ((float)Ray / 23.0f) * (10.0f / 6.0f) * pi;
				const vec2 End = From + vec2(cosf(Ang), sinf(Ang)) * HookLen;
				if(!AledHookRayHookable(pGame, From, End))
					continue;
			}
		}

		CGameWorld World;
		AledCopyWorld(World, pSrc);
		AledCopyTee(&World, pSrc, ActorCid);
		AledCopyTee(&World, pSrc, TargetCid);
		SAledPlan Plan{};
		Plan.Policy = Pol;
		int HitTick = -1;
		int Jumps = 0;
		for(int i = 0; i < ALED_PLAN_TICKS; i++)
		{
			// Later hits and additional jumps can only increase this key.
			if((i * 100 + Jumps) * 100 + Pol >= BestKey)
				break;
			CCharacter *pA = World.GetCharacterById(ActorCid);
			CCharacter *pT = World.GetCharacterById(TargetCid);
			if(!pA || !pT)
				break;
			const float Dist = distance(pA->GetPos(), pT->GetPos());
			// a verified press needs the target off freeze, inside the strict
			// hammer reach and (by construction of the zone) on a free tile
			// next to a freeze tile - the gate only skips hopeless ticks
			if(pT->m_FreezeTime > 0 && !AledIsFreezeTile(pGame, pT->GetPos()) && Dist <= (float)ALED_PRESS_GATE)
			{
				// the zone was filled once at the trigger and never changes
				if(AledPressWouldWorkIn(pGame, &World, ActorCid, TargetCid, pZone))
				{
					SAledStep S;
					mem_zero(&S, sizeof(S));
					S.In.m_TargetX = (int)(pT->GetPos().x - pA->GetPos().x);
					S.In.m_TargetY = (int)(pT->GetPos().y - pA->GetPos().y);
					S.In.m_WantedWeapon = WEAPON_HAMMER + 1;
					S.ActorPos = pA->GetPos();
					S.TargetPos = pT->GetPos();
					S.Press = true;
					if(Plan.Num < ALED_BUFFER_MAX)
						Plan.aSteps[Plan.Num++] = S;
					HitTick = i;
					break;
				}
			}
			SAledStep S;
			mem_zero(&S, sizeof(S));
			AledPolicyInput(pGame, &World, ActorCid, TargetCid, Pol, i, &S.In);
			S.ActorPos = pA->GetPos();
			S.TargetPos = pT->GetPos();
			S.Press = false;
			if(S.In.m_Jump)
				Jumps++;
			if(Plan.Num < ALED_BUFFER_MAX)
				Plan.aSteps[Plan.Num++] = S;
			AledTickWorld(&World, ActorCid, &S.In);
			pA = World.GetCharacterById(ActorCid);
			if(pA && (pA->m_FreezeTime > 0 || AledIsFreezeTile(pGame, pA->GetPos())))
				break;
		}
		if(HitTick < 0)
			continue;
		const int Key = (HitTick * 100 + Jumps) * 100 + Pol;
		if(Key < BestKey)
		{
			BestKey = Key;
			Best = Plan;
			Best.Valid = true;
		}
	}
	if(!Best.Valid)
		return false;
	*pOut = Best;
	return true;
}

// Plan-based decision: whole input plans, executed open-loop. A plan is a
// sequence of inputs produced by one deterministic policy; it wins when it
// reaches an engine-verified hammer hit with the target's centre STRICTLY
// inside the BFS zone, and the earliest hit wins. The plan is regenerated
// when it runs out or the world stops matching its simulated continuation.
// A target already pulled clear can be outside the original exit zone.
// Check the actual hammer result before searching for a route to that zone.
static bool AledImmediate(CGameClient *pGame, CGameWorld *pWorld, CCharacter *pActor, CCharacter *pTarget, CNetObj_PlayerInput *pOut, bool *pPress)
{
	const vec2 Aim = pTarget->GetPos() - pActor->GetPos();
	if(pTarget->m_FreezeTime <= 1 || length_squared(Aim) >= float(ALED_PRESS_GATE * ALED_PRESS_GATE) || AledIsFreezeTile(pGame, pTarget->GetPos()) ||
		pActor->HammerHitDisabled() || !pActor->GetWeaponGot(WEAPON_HAMMER) || !pActor->CanCollide(pTarget->GetCid()))
		return false;
	// HandleWeaponSwitch reads the previous predicted weapon request. Prime
	// it before pressing so a freshly spawned dummy never fires its pistol.
	const bool Prime = pActor->Core()->m_ActiveWeapon != WEAPON_HAMMER &&
		pActor->GetCurrentInput().m_WantedWeapon != WEAPON_HAMMER + 1;
	if(!Prime && !AledPressWouldWorkIn(pGame, pWorld, pActor->GetCid(), pTarget->GetCid(), nullptr))
		return false;
	*pPress = !Prime;
	*pOut = {};
	pOut->m_TargetX = (int)Aim.x;
	pOut->m_TargetY = (int)Aim.y;
	pOut->m_WantedWeapon = WEAPON_HAMMER + 1;
	return true;
}

static bool AledDecide(CGameClient *pGame, int ActorCid, int TargetCid, CNetObj_PlayerInput *pOut, bool *pPress, int TileSkip, int Dummy)
{
	(void)TileSkip;
	CCharacter *pActor = pGame->m_PredictedWorld.GetCharacterById(ActorCid);
	CCharacter *pTarget = pGame->m_PredictedWorld.GetCharacterById(TargetCid);
	if(!pActor || !pTarget)
		return false;
	*pPress = false;
	if(Dummy < 0 || Dummy >= MAX_DUMMIES)
		return false;
	SAledPlan &Buf = s_aAledPlan[Dummy];

	// a frozen actor cannot swing the hammer: nothing to decide
	if(pActor->m_FreezeTime > 0 || AledIsFreezeTile(pGame, pActor->GetPos()))
	{
		Buf.Valid = false;
		return false;
	}

	SAledSession &Ses = s_aAledSession[Dummy];
	if(AledImmediate(pGame, &pGame->m_PredictedWorld, pActor, pTarget, pOut, pPress))
	{
		Ses.Built = Buf.Valid = false;
		return true;
	}
	const int Cur = g_Config.m_ClDummy;

	// ProcessAledBot has already validated this target against this world.
	// Reuse the rescue zone while replanning within the same freeze.
	if(Ses.Cur != Cur || Ses.TargetCid != TargetCid)
	{
		Ses.Built = false;
		Buf.Valid = false;
	}
	// The trigger fills the BFS zone exactly once - at the moment the target
	// enters the freeze - and it is never rebuilt afterwards.
	if(!Ses.Built)
	{
		Ses.Built = true;
		Ses.Cur = Cur;
		Ses.TargetCid = TargetCid;
		Ses.ZoneValid = AledBuildZone(pGame, ActorCid, TargetCid, g_Config.m_KxAledTicks, &Ses.Zone);
		Buf.Valid = false;
	}
	if(!Ses.ZoneValid)
		return false;

	// Open-loop execution: a valid plan is applied exactly as built, without
	// live re-verification.
	if(Buf.Valid && Buf.TargetCid == TargetCid && Buf.Next < Buf.Num)
	{
		const SAledStep &S = Buf.aSteps[Buf.Next];
		if(distance(pActor->GetPos(), S.ActorPos) < 2.0f &&
			distance(pTarget->GetPos(), S.TargetPos) < 2.0f)
		{
			Buf.Next++;
			*pOut = S.In;
			if(S.Press)
			{
				*pPress = true;
				Buf.Valid = false;
			}
			return true;
		}
		// drifted more than 2 px: the plan is dead, build a new one
		Buf.Valid = false;
	}

	// A new plan is built when the old one ran out or drifted; it is always
	// built against the SAME zone that was filled at the trigger.
	SAledPlan Plan;
	bool Have = AledBuildPlanIn(pGame, &pGame->m_PredictedWorld, ActorCid, TargetCid, &Ses.Zone, s_aAledSkipMask[Dummy], &Plan);
	if(!Have && s_aAledSkipMask[Dummy])
	{
		// every policy was already excluded by an earlier failure
		s_aAledSkipMask[Dummy] = 0;
		Have = AledBuildPlanIn(pGame, &pGame->m_PredictedWorld, ActorCid, TargetCid, &Ses.Zone, 0, &Plan);
	}
	if(!Have)
	{
		Buf.Valid = false;
		return false;
	}
	Buf = Plan;
	Buf.TargetCid = TargetCid;
	Buf.Next = 0;
	const SAledStep &S0 = Buf.aSteps[0];
	Buf.Next = 1;
	*pOut = S0.In;
	if(S0.Press)
	{
		*pPress = true;
		Buf.Valid = false;
	}
	return true;
}

bool CBotNet::ProcessAledBot(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, CBotNetDummy &State, int LocalID)
{
	const int Cur = g_Config.m_ClDummy;
	const int NowTick = pGame->m_PredictedWorld.GameTick();

	// Reactive per-dummy state (one decision per game tick, reused by every
	// frame of that tick).
	static int s_AledLastTick[MAX_DUMMIES] = {};
	static bool s_AledNoPlan[MAX_DUMMIES] = {};
	static int s_AledActor[MAX_DUMMIES] = {};
	static int s_AledActive[MAX_DUMMIES] = {};
	static int s_AledFire[MAX_DUMMIES] = {};
	static bool s_AledFireInit[MAX_DUMMIES] = {};
	static CNetObj_PlayerInput s_AledOut[MAX_DUMMIES];
	static bool s_AledPress[MAX_DUMMIES] = {};
	// v6.9: tile-retry state (see the decision block below).
	static int s_AledRetryTarget[MAX_DUMMIES] = {};
	static int s_AledTileSkip[MAX_DUMMIES] = {};
	static int s_AledTileSwitches[MAX_DUMMIES] = {};
	static int s_AledAttemptStart[MAX_DUMMIES] = {};
	static int s_AledPressTick[MAX_DUMMIES] = {};
	static int s_AledPressPolicy[MAX_DUMMIES] = {};

	// The dummy input buffer can be overwritten by a dummy swap or by the
	// frozen handler; follow the last value the server knows so the press
	// stays a fire edge.
	if(!s_AledFireInit[Dummy] || s_AledFire[Dummy] != pInput->m_Fire)
	{
		s_AledFire[Dummy] = pInput->m_Fire;
		s_AledFireInit[Dummy] = true;
	}

	// Nothing to do: stop the dummy and release the hammer. Committed to BOTH
	// input arrays on purpose — cl_show_direction (nameplates) reads
	// m_Controls.m_aInputData[Dummy] while m_aDummyInput is what OnSnapInput
	// sends, so only committing both actually clears the HUD arrows and stops
	// the tee. No forced direction here: that was what kept the arrows on.
	// Returns false when another botnet feature owns the dummy so it can run.
	auto Neutral = [&](bool KeepAttempt = false) -> bool
	{
		s_aAledPlan[Dummy].Valid = false;
		s_AledNoPlan[Dummy] = KeepAttempt;
		s_AledPress[Dummy] = false;
		if(!KeepAttempt)
		{
			s_aAledSession[Dummy].Built = false;
			s_AledLastTick[Dummy] = -1;
			s_AledRetryInit[Dummy] = false;
		}
		if(g_Config.m_KxHelpers || g_Config.m_KxCopyMoves ||
			State.m_MacroPlaying || State.m_PathfinderGoActive)
			return false;
		AledDropInput(pInput);
		pGame->m_Controls.m_aInputData[Dummy] = *pInput;
		s_AledFire[Dummy] = pInput->m_Fire;
		return true;
	};

	if(!g_Config.m_KxAledEnabled)
		return Neutral();
	if(LocalID < 0 || LocalID >= MAX_CLIENTS)
		return false;
	if(g_Config.m_KxAledUseDummies == 0)
		return Neutral();

	// ---- frozen dummies -> sort -> target ------------------------------
	const int ActiveCid = pGame->m_aLocalIds[Cur];
	vec2 ActivePos(0.0f, 0.0f), AimPoint(0.0f, 0.0f);
	bool HaveRef = false;
	if(ActiveCid >= 0 && ActiveCid < MAX_CLIENTS && pGame->m_aClients[ActiveCid].m_Active)
	{
		ActivePos = pGame->m_aClients[ActiveCid].m_Predicted.m_Pos;
		HaveRef = true;
		const CNetObj_PlayerInput &In = pGame->m_Controls.m_aInputData[Cur];
		const vec2 Cam = pGame->m_Camera.m_Center;
		const float Zoom = pGame->m_Camera.m_Zoom;
		if(Zoom > 0.001f)
			AimPoint = Cam + (pGame->m_Controls.m_aTargetPos[Cur] - Cam) * Zoom;
		else
			AimPoint = ActivePos + vec2((float)In.m_TargetX, (float)In.m_TargetY);
	}

	int aCand[MAX_DUMMIES];
	long long aKey[MAX_DUMMIES];
	int NumCand = 0;
	for(int D = 0; D < MAX_DUMMIES; D++)
	{
		if(D == Dummy)
			continue;
		if(!(D == 0 || Client()->DummyConnected(D)))
			continue;
		const int Cid = pGame->m_aLocalIds[D];
		if(Cid < 0 || Cid >= MAX_CLIENTS)
			continue;
		if(!pGame->m_aClients[Cid].m_Active)
			continue;
		const bool IsActiveTarget = (D == Cur);
		if(g_Config.m_KxAledUseDummies == 1 && IsActiveTarget)
			continue; // Dummy Freezes: target must not be the active dummy
		if(g_Config.m_KxAledUseDummies == 2 && !IsActiveTarget)
			continue; // Active Dummy Freezes: target must be the active dummy
		if(!DummyPassesFilters(D, g_Config.m_KxAledTeam, g_Config.m_KxAledDdraceTeam,
			g_Config.m_KxAledDdraceTeamId, g_Config.m_KxAledFriend, g_Config.m_KxAledClanmate,
			g_Config.m_KxAledTargetsMode, g_Config.m_KxAledTargets, 0))
			continue;
		// Predict only eligible targets. The active tee is normally excluded.
		CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(Cid);
		if(!AledTargetEngaged(pGame, Cid, pChar))
			continue;

		long long Key = (long long)D;
		if(g_Config.m_KxAledSort == 3)
			Key = -(long long)(m_aDummyActiveSeq[D] + 1);
		else if(HaveRef)
		{
			const vec2 Ref = (g_Config.m_KxAledSort == 2) ? AimPoint : ActivePos;
			const vec2 d = pChar->GetPos() - Ref;
			Key = (long long)(d.x * d.x + d.y * d.y);
		}
		aCand[NumCand] = D;
		aKey[NumCand] = Key;
		NumCand++;
	}
	if(NumCand == 0)
		return Neutral();
	AledSort(aCand, aKey, NumCand);

	const int TargetD = aCand[0];
	const int TargetCid = pGame->m_aLocalIds[TargetD];
	CCharacter *pTarget = pGame->m_PredictedWorld.GetCharacterById(TargetCid);
	CCharacter *pSelf = pGame->m_PredictedWorld.GetCharacterById(LocalID);
	if(!pTarget || !pSelf || pTarget == pSelf)
		return Neutral();

	// ---- Apply Mode / Apply Dummies ------------------------------------
	// Trigger: only the top-N acting dummies work. Always: every acting dummy
	// works. The target dummy never acts on itself.
	if(g_Config.m_KxAledApplyMode == 0)
	{
		int aAct[MAX_DUMMIES];
		long long aActKey[MAX_DUMMIES];
		int NumAct = 0;
		for(int D = 0; D < MAX_DUMMIES; D++)
		{
			if(D == TargetD || D == Cur)
				continue;
			if(!(D == 0 || Client()->DummyConnected(D)))
				continue;
			const int Cid = pGame->m_aLocalIds[D];
			if(Cid < 0 || Cid >= MAX_CLIENTS)
				continue;
			if(!pGame->m_aClients[Cid].m_Active)
				continue;
			CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(Cid);
			if(!pChar || pChar->m_FreezeTime > 0)
				continue; // frozen dummies are targets, not actors
			long long Key = (long long)D;
			if(g_Config.m_KxAledSort != 3 && HaveRef)
			{
				const vec2 Ref = (g_Config.m_KxAledSort == 2) ? AimPoint : ActivePos;
				const vec2 d = pChar->GetPos() - Ref;
				Key = (long long)(d.x * d.x + d.y * d.y);
			}
			aAct[NumAct] = D;
			aActKey[NumAct] = Key;
			NumAct++;
		}
		AledSort(aAct, aActKey, NumAct);
		bool Allowed = false;
		const int MaxAct = g_Config.m_KxAledApplyDummies;
		for(int i = 0; i < NumAct && i < MaxAct; i++)
		{
			if(aAct[i] == Dummy)
			{
				Allowed = true;
				break;
			}
		}
		// The acting dummy must still be usable when, besides the target and
		// itself, there is nobody else left to act.
		if(!Allowed && NumAct <= 1)
			Allowed = true;
		if(!Allowed)
			return Neutral();
	}

	const bool NewAttempt = !s_AledRetryInit[Dummy] || s_AledRetryTarget[Dummy] != TargetCid ||
		s_AledActor[Dummy] != LocalID || s_AledActive[Dummy] != Cur || NowTick < s_AledLastTick[Dummy] ||
		NowTick > s_AledLastTick[Dummy] + 1;
	if(NewAttempt || s_AledLastTick[Dummy] != NowTick)
	{
		s_AledActor[Dummy] = LocalID;
		s_AledActive[Dummy] = Cur;
		s_AledLastTick[Dummy] = NowTick;
		if(NewAttempt)
		{
			s_AledRetryInit[Dummy] = true;
			s_AledRetryTarget[Dummy] = TargetCid;
			s_AledTileSkip[Dummy] = 0;
			s_AledTileSwitches[Dummy] = 0;
			s_AledAttemptStart[Dummy] = NowTick;
			s_AledPressTick[Dummy] = 0;
			s_aAledPlan[Dummy].Valid = false;
			s_aAledSession[Dummy].Built = false;
			s_aAledSkipMask[Dummy] = 0;
		}
		else
		{
			if(s_AledPress[Dummy])
				s_aAledSkipMask[Dummy] |= (1ull << (s_AledPressPolicy[Dummy] & 63));
			if((s_AledPressTick[Dummy] && NowTick - s_AledPressTick[Dummy] > 12) ||
				NowTick - s_AledAttemptStart[Dummy] > 200)
			{
				if(s_AledPressTick[Dummy])
					s_aAledSkipMask[Dummy] |= (1ull << (s_AledPressPolicy[Dummy] & 63));
				if(s_AledTileSwitches[Dummy] < 2)
					s_AledTileSkip[Dummy] = ++s_AledTileSwitches[Dummy];
				s_AledAttemptStart[Dummy] = NowTick;
				s_AledPressTick[Dummy] = 0;
				s_aAledSession[Dummy].Built = false;
			}
		}

		const int PrevFire = s_AledFire[Dummy];
		CNetObj_PlayerInput Decided{};
		bool Press = false;
		if(!AledDecide(pGame, LocalID, TargetCid, &Decided, &Press, s_AledTileSkip[Dummy], Dummy))
		{
			if(!s_aAledSession[Dummy].ZoneValid)
				s_aAledSession[Dummy].Built = false;
			return Neutral(true);
		}
		s_AledNoPlan[Dummy] = false;
		if(Press)
		{
			s_AledPressTick[Dummy] = NowTick;
			s_AledPressPolicy[Dummy] = s_aAledPlan[Dummy].Policy;
		}
		// Preserve the six-bit weapon counters across a rescue.
		Decided.m_NextWeapon = pInput->m_NextWeapon;
		Decided.m_PrevWeapon = pInput->m_PrevWeapon;
		Decided.m_Fire = (Press ? ((PrevFire + 1) | 1) : ((PrevFire + 1) & ~1)) & INPUT_STATE_MASK;
		s_AledOut[Dummy] = Decided;
		s_AledPress[Dummy] = Press;
		s_AledFire[Dummy] = Decided.m_Fire;
	}

	// A failed search is also a decision for this tick. Do not rebuild its
	// zone and all policies on every render, or replay the last good action.
	if(s_AledNoPlan[Dummy])
		return Neutral(true);
	*pInput = s_AledOut[Dummy];

	// OnSnapInput sends fire edges even when the dummy stands still.
	pGame->m_Controls.m_aInputData[Dummy] = *pInput;
	return true;
}
// ── v6.18: TAS playground adapter ─────────────────────────────────────────
// The same zone/plan machinery, but every world read comes from the sandbox
// (pSrc) instead of m_PredictedWorld, and the session/plan buffers are separate
// so the sandbox never consumes or pollutes the network bots' state.
static bool AledWillFreezeIn(CGameClient *pGame, CGameWorld *pSrc, int Cid, int Ticks)
{
	if(Ticks <= 0)
		return false;
	CCharacter *pTarget = pSrc->GetCharacterById(Cid);
	if(!pTarget || pTarget->Core()->m_DeepFrozen || pTarget->Core()->m_LiveFrozen)
		return false;
	CGameWorld World;
	AledCopyWorld(World, pSrc);
	AledCopyTee(&World, pSrc, Cid);
	for(int t = 0; t < Ticks; t++)
	{
		AledTickWorld(&World, -1, nullptr);
		CCharacter *pT = World.GetCharacterById(Cid);
		if(!pT)
			return false;
		if(pT->m_FreezeTime > 0 || pT->Core()->m_DeepFrozen)
			return true;
		if(AledIsFreezeTile(pGame, pT->GetPos()))
			return true;
	}
	return false;
}

static bool AledTargetEngagedIn(CGameClient *pGame, CGameWorld *pWorld, int Cid, CCharacter *pChar)
{
	if(!pChar || pChar->Core()->m_DeepFrozen || pChar->Core()->m_LiveFrozen)
		return false;
	if(pChar->m_FreezeTime > 0)
		return true;
	if(AledIsFreezeTile(pGame, pChar->GetPos()))
		return true;
	return AledWillFreezeIn(pGame, pWorld, Cid, g_Config.m_KxAledTriggerTicks);
}

static SAledPlan s_aPgAledPlan[MAX_DUMMIES];
static unsigned long long s_aPgAledSkipMask[MAX_DUMMIES];
static SAledSession s_aPgAledSession[MAX_DUMMIES];
static bool s_aPgAledOwned[MAX_DUMMIES];

static bool AledDecideIn(CGameClient *pGame, CGameWorld *pWorld, int ActorCid, int TargetCid, CNetObj_PlayerInput *pOut, bool *pPress, int Dummy)
{
	CCharacter *pActor = pWorld->GetCharacterById(ActorCid);
	CCharacter *pTarget = pWorld->GetCharacterById(TargetCid);
	if(!pActor || !pTarget)
		return false;
	*pPress = false;
	if(Dummy < 0 || Dummy >= MAX_DUMMIES)
		return false;
	SAledPlan &Buf = s_aPgAledPlan[Dummy];
	if(pActor->m_FreezeTime > 0 || AledIsFreezeTile(pGame, pActor->GetPos()))
	{
		Buf.Valid = false;
		return false;
	}
	SAledSession &Ses = s_aPgAledSession[Dummy];
	if(AledImmediate(pGame, pWorld, pActor, pTarget, pOut, pPress))
	{
		Ses.Built = Buf.Valid = false;
		return true;
	}
	if(Ses.Cur != -2 || Ses.TargetCid != TargetCid)
	{
		Ses.Built = false;
		Buf.Valid = false;
	}
	if(!AledTargetEngagedIn(pGame, pWorld, TargetCid, pTarget))
	{
		Ses.Built = false;
		Buf.Valid = false;
		return false;
	}
	if(!Ses.Built)
	{
		Ses.Built = true;
		Ses.Cur = -2;
		Ses.TargetCid = TargetCid;
		Ses.ZoneValid = AledBuildZoneIn(pGame, pWorld, ActorCid, TargetCid, g_Config.m_KxAledTicks, &Ses.Zone);
		Buf.Valid = false;
	}
	if(!Ses.ZoneValid)
		return false;
	if(Buf.Valid && Buf.TargetCid == TargetCid && Buf.Next < Buf.Num)
	{
		const SAledStep &S = Buf.aSteps[Buf.Next];
		if(distance(pActor->GetPos(), S.ActorPos) < 2.0f &&
			distance(pTarget->GetPos(), S.TargetPos) < 2.0f)
		{
			Buf.Next++;
			*pOut = S.In;
			if(S.Press)
			{
				*pPress = true;
				Buf.Valid = false;
			}
			return true;
		}
		Buf.Valid = false;
	}
	SAledPlan Plan;
	bool Have = AledBuildPlanIn(pGame, pWorld, ActorCid, TargetCid, &Ses.Zone, s_aPgAledSkipMask[Dummy], &Plan);
	if(!Have && s_aPgAledSkipMask[Dummy])
	{
		s_aPgAledSkipMask[Dummy] = 0;
		Have = AledBuildPlanIn(pGame, pWorld, ActorCid, TargetCid, &Ses.Zone, 0, &Plan);
	}
	if(!Have)
	{
		Buf.Valid = false;
		return false;
	}
	Buf = Plan;
	Buf.TargetCid = TargetCid;
	Buf.Next = 0;
	const SAledStep &S0 = Buf.aSteps[0];
	Buf.Next = 1;
	*pOut = S0.In;
	if(S0.Press)
	{
		*pPress = true;
		Buf.Valid = false;
	}
	return true;
}

void CBotNet::ResetPlaygroundAled()
{
	for(int D = 0; D < MAX_DUMMIES; ++D)
	{
		s_aPgAledPlan[D] = SAledPlan{};
		s_aPgAledSession[D] = SAledSession{};
		s_aPgAledOwned[D] = false;
		s_aPgAledSkipMask[D] = 0;
	}
}

bool CBotNet::ApplyPlaygroundAled(CGameWorld &World, int Dummy, int ActorId, CNetObj_PlayerInput &Input, const CNetObj_PlayerInput &Prev)
{
	if(!g_Config.m_KxAledEnabled || Dummy < 0 || Dummy >= MAX_DUMMIES)
		return false;
	if(s_aPgAledOwned[Dummy])
	{
		AledDropInput(&Input);
		s_aPgAledOwned[Dummy] = false;
	}
	CCharacter *pActor = World.GetCharacterById(ActorId);
	if(!pActor || pActor->m_FreezeTime > 0 || AledIsFreezeTile(GameClient(), pActor->GetPos()))
		return false;
	int TargetId = -1;
	float BestSq = 1e18f;
	for(int i = 0; i < MAX_CLIENTS; i++)
	{
		if(i == ActorId)
			continue;
		CCharacter *pT = World.GetCharacterById(i);
		if(!pT || !AledTargetEngagedIn(GameClient(), &World, i, pT))
			continue;
		const float dsq = length_squared(pT->GetPos() - pActor->GetPos());
		if(dsq < BestSq)
		{
			BestSq = dsq;
			TargetId = i;
		}
	}
	if(TargetId < 0)
	{
		s_aPgAledPlan[Dummy].Valid = false;
		s_aPgAledSession[Dummy].Built = false;
		return false;
	}
	CNetObj_PlayerInput Out{};
	bool Press = false;
	if(!AledDecideIn(GameClient(), &World, ActorId, TargetId, &Out, &Press, Dummy))
		return false;
	s_aPgAledOwned[Dummy] = true;
	Input.m_Direction = Out.m_Direction;
	Input.m_Jump = Out.m_Jump;
	Input.m_Hook = Out.m_Hook;
	Input.m_TargetX = Out.m_TargetX;
	Input.m_TargetY = Out.m_TargetY;
	Input.m_WantedWeapon = Out.m_WantedWeapon;
	Input.m_Fire = Press ? (((Prev.m_Fire + 1) | 1) & INPUT_STATE_MASK) : ((Prev.m_Fire + 1) & (INPUT_STATE_MASK & ~1));
	return true;
}
