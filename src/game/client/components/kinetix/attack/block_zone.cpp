#include "block_zone.h"
#include "route_memory.h"
#include "helpers.h"

#include <base/bytes.h>
#include <base/io.h>
#include <engine/config.h>
#include <engine/console.h>
#include <engine/map.h>
#include <engine/shared/config.h>
#include <engine/storage.h>
#include <game/client/components/kinetix/aled_prediction.h>
#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>
#include <game/collision.h>
#include <game/mapitems.h>

#include <algorithm>
#include <array>
#include <map>
#include <queue>
#include <vector>

namespace HelpersZone
{
int Mode = TARGET;
int Radius = DEFAULT_RADIUS;
bool GuardZone = true;
bool ActivePlayer = false;
bool ChaseFreeze = true;
bool TeamRescue = true;
bool Aggressive = true;
bool UseWeapons = true;
bool KillOnFall = true;
bool LearnRoutes = true;
CRouteMemory Routes;
CRouteMemory Combat(true);

void CRouteMemory::Record(int Actor, int Tick, unsigned Key, vec2 From, vec2 Goal, EMove Move)
{
	Record(Actor, Tick, Key, From, Goal, Move, -1);
}

void CRouteMemory::Record(int Actor, int Tick, unsigned Key, vec2 From, vec2 Goal, EMove Move, int Target)
{
	if(!in_range(Actor, MAX_CLIENTS - 1) || !in_range((int)Move, NUM_MOVES - 1))
		return;
	auto &Trial = m_aTrials[Actor];
	if(m_Combat && Trial.m_Target != Target)
		Trial = {};
	if(Trial.m_Tick < 0 && (m_Combat || distance(From, Goal) >= 40.f))
		Trial = {Tick, Key, From, Goal, Move, Target};
}

void CRouteMemory::Observe(int Actor, int Tick, vec2 Pos, bool Frozen)
{
	if(!in_range(Actor, MAX_CLIENTS - 1))
		return;
	auto &Trial = m_aTrials[Actor];
	if(Trial.m_Tick < 0)
		return;
	// Credits come from the connection's server snapshots, never a replay
	// of our own prediction. Ignore gaps, respawns and large position jumps.
	const int64_t Age = (int64_t)Tick - Trial.m_Tick;
	if(Age < 0 || (!Frozen && !Trial.m_TargetFrozen && Age < (m_Combat ? 64 : 12)))
		return;
	Trial.m_Tick = -1;
	if(Age > (m_Combat ? 80 : 35) || distance(Trial.m_From, Pos) > 32.f * (Age + 2))
		return;
	const float Progress = distance(Trial.m_From, Trial.m_Goal) - distance(Pos, Trial.m_Goal);
	// Closing distance is useful route feedback, but is not a combat win.
	// In particular, do not penalize a deliberate brake during hammer reload.
	const int Reward = Frozen ? -5 : Trial.m_TargetFrozen ? 4 : m_Combat ? 0 : Progress >= 24.f ? 1 : Progress < 6.f ? -3 : 0;
	if(!Reward)
		return;
	if(m_Scores.size() >= LIMIT && m_Scores.count(Trial.m_Key) == 0)
	{
		const auto Next = m_Scores.lower_bound(Trial.m_Key);
		m_Scores.erase(Next == m_Scores.end() ? m_Scores.begin() : Next);
	}
	auto &Score = m_Scores[Trial.m_Key][Trial.m_Move];
	const int Updated = std::clamp(Score + Reward, -6, 6);
	m_Dirty |= Score != Updated;
	Score = Updated;
}

void CRouteMemory::Load(IStorage &Storage, unsigned Crc)
{
	Close(Storage);
	str_format(m_aPath, sizeof(m_aPath), "Kinetix/Helpers/%08x.%s", Crc, m_Combat ? "combat" : "routes");
	IOHANDLE File = Storage.OpenFile(m_aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return;
	// Each record is a big-endian key and three signed scores biased by 6.
	constexpr int Record = 4 + NUM_MOVES;
	std::array<unsigned char, LIMIT * Record + 1> aBytes;
	const unsigned Size = io_read(File, aBytes.data(), aBytes.size());
	io_close(File);
	if(Size % Record || Size >= aBytes.size())
		return;
	for(unsigned Off = 0; Off < Size; Off += Record)
	{
		TScores Scores;
		for(int I = 0; I < NUM_MOVES; ++I)
			Scores[I] = (int)aBytes[Off + 4 + I] - 6;
		if(std::any_of(Scores.begin(), Scores.end(), [](int Score) { return std::abs(Score) > 6; }))
		{
			m_Scores.clear();
			return;
		}
		m_Scores[bytes_be_to_uint(&aBytes[Off])] = Scores;
	}
}

void CRouteMemory::Save(IStorage &Storage)
{
	if(!m_Dirty || !m_aPath[0])
		return;
	Storage.CreateFolder("Kinetix", IStorage::TYPE_SAVE);
	Storage.CreateFolder("Kinetix/Helpers", IStorage::TYPE_SAVE);
	char aTmp[128];
	IOHANDLE File = Storage.OpenFile(IStorage::FormatTmpPath(aTmp, sizeof(aTmp), m_aPath), IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return;
	std::array<unsigned char, LIMIT * (4 + NUM_MOVES)> aBytes;
	unsigned Size = 0;
	for(const auto &[Key, Scores] : m_Scores)
	{
		uint_to_bytes_be(&aBytes[Size], Key);
		Size += 4;
		for(int Score : Scores)
			aBytes[Size++] = (unsigned char)(Score + 6);
	}
	const bool Written = io_write(File, aBytes.data(), Size) == Size;
	if(io_close(File) == 0 && Written && Storage.RenameFile(aTmp, m_aPath, IStorage::TYPE_SAVE))
		m_Dirty = false;
	else
		Storage.RemoveFile(aTmp, IStorage::TYPE_SAVE);
}

void CRouteMemory::Close(IStorage &Storage)
{
	Save(Storage);
	const bool IsCombat = m_Combat;
	*this = CRouteMemory(IsCombat);
}

void CRouteMemory::Update(CGameClient &Game, bool Enabled)
{
	if(!Enabled || !LearnRoutes || !Game.Map() || !Game.Map()->IsLoaded() || Game.Client()->State() != IClient::STATE_ONLINE)
	{
		if(m_pWorld)
			Close(*Game.Storage());
		return;
	}
	const int Tick = Game.Client()->GameTick(g_Config.m_ClDummy);
	if(!m_pWorld)
	{
		Load(*Game.Storage(), Game.Map()->Crc());
		m_pWorld = &Game.m_PredictedWorld;
		m_aSlots.fill(-1);
		m_LastSave = Tick;
	}
	if(Tick == m_LastTick)
		return;
	if(Tick < m_LastTick)
		m_aTrials = {};
	m_LastTick = Tick;
	if(Tick < m_LastSave || Tick - m_LastSave > 30 * Game.m_PredictedWorld.GameTickSpeed())
	{
		Save(*Game.Storage());
		m_LastSave = Tick;
	}
	std::array<int, MAX_CLIENTS> aSlots;
	aSlots.fill(-1);
	for(int D = 0; D < MAX_DUMMIES; ++D)
	{
		const int Id = Game.m_aLocalIds[D];
		const auto &Slot = Game.m_BotNet.m_aDummies[D];
		if(!in_range(Id, MAX_CLIENTS - 1) || (D == g_Config.m_ClDummy && !ActivePlayer) || (D && !Game.Client()->DummyConnected(D)) ||
			Slot.m_PathfinderGoActive || Slot.m_MacroPlaying || Slot.m_MacroRecording || Slot.m_AledOwnsInput ||
			!Game.m_aClients[Id].m_Active || Game.m_aClients[Id].m_Paused)
			continue;
		const bool Guard = AledPrediction::GuardSlot(Game, D);
		if(!Guard && (!g_Config.m_KxHelpers || !Game.m_BotNet.IsHelpersDummy(D)))
			continue;
		if(m_aGuard[Id] != Guard)
			Cancel(Id);
		m_aGuard[Id] = Guard;
		aSlots[Id] = D;
	}
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		const int D = aSlots[Id];
		if(D != m_aSlots[Id])
			m_aTrials[Id] = {};
		if(D < 0 || m_aTrials[Id].m_Tick < 0)
			continue;
		const auto *pSnap = static_cast<const CNetObj_Character *>(Game.Client()->SnapFindItemConn(D, IClient::SNAP_CURRENT, NETOBJTYPE_CHARACTER, Id));
		if(!pSnap)
		{
			m_aTrials[Id] = {};
			continue;
		}
		const auto *pExt = static_cast<const CNetObj_DDNetCharacter *>(Game.Client()->SnapFindItemConn(D, IClient::SNAP_CURRENT, NETOBJTYPE_DDNETCHARACTER, Id));
		const bool Frozen = pExt ? pExt->m_FreezeEnd != 0 || (pExt->m_Flags & (CHARACTERFLAG_IN_FREEZE | CHARACTERFLAG_MOVEMENTS_DISABLED)) : Game.m_aClients[Id].m_FreezeEnd != 0;
		if(m_Combat)
		{
			const int Target = m_aTrials[Id].m_Target;
			const auto *pOther = in_range(Target, MAX_CLIENTS - 1) ? static_cast<const CNetObj_Character *>(Game.Client()->SnapFindItemConn(
				D, IClient::SNAP_CURRENT, NETOBJTYPE_CHARACTER, Target)) : nullptr;
			const auto *pOtherExt = pOther ? static_cast<const CNetObj_DDNetCharacter *>(Game.Client()->SnapFindItemConn(
				D, IClient::SNAP_CURRENT, NETOBJTYPE_DDNETCHARACTER, Target)) : nullptr;
			// Do not learn wins from the private predictor, missing opponents,
			// teleport/spawn jumps or a target that became an ally.
			const bool Local = std::find(std::begin(Game.m_aLocalIds), std::end(Game.m_aLocalIds), Target) != std::end(Game.m_aLocalIds);
			if(!pOther || !pOtherExt || Local || (Game.m_aClients[Target].m_Friend && !Game.m_aClients[Target].m_Foe) ||
				distance(vec2(pOther->m_X, pOther->m_Y), m_aTrials[Id].m_Goal) > 512.f)
			{
				m_aTrials[Id] = {};
				continue;
			}
			const bool TargetFrozen = pOtherExt->m_FreezeEnd != 0 || (pOtherExt->m_Flags & CHARACTERFLAG_IN_FREEZE);
			// An opponent already frozen in our first confirmed observation
			// cannot prove this trial caused the outcome. Require clear -> frozen.
			if(TargetFrozen && !m_aTrials[Id].m_TargetObserved)
			{
				m_aTrials[Id] = {};
				continue;
			}
			m_aTrials[Id].m_TargetObserved = true;
			m_aTrials[Id].m_TargetFrozen = TargetFrozen;
			m_aTrials[Id].m_Goal = vec2(pOther->m_X, pOther->m_Y);
		}
		Observe(Id, Game.Client()->GameTick(D), vec2(pSnap->m_X, pSnap->m_Y), Frozen);
	}
	m_aSlots = aSlots;
}

namespace
{
	int s_Revision = 0;
	std::map<std::pair<unsigned, int>, vec2> s_Points;

	bool Hazard(int Tile, bool AllowStrip)
	{
		return (!AllowStrip && Tile == TILE_FREEZE) || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE || Tile == TILE_DEATH;
	}

	bool Freeze(const CCollision &Map, vec2 Pos)
	{
		const int I = Map.GetPureMapIndex(Pos);
		for(int Tile : {Map.GetTileIndex(I), Map.GetFrontTileIndex(I), Map.GetSwitchType(I)})
			if(Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE)
				return true;
		return false;
	}

	bool Open(const CCollision &Map, vec2 Pos, bool AllowStrip = false)
	{
		if(Pos.x < 14.f || Pos.y < 14.f || Pos.x >= Map.GetWidth() * 32.f - 14.f || Pos.y >= Map.GetHeight() * 32.f - 14.f ||
			Map.TestBox(Pos, CCharacterCore::PhysicalSizeVec2()))
			return false;
		const int I = Map.GetPureMapIndex(Pos);
		return !Hazard(Map.GetTileIndex(I), AllowStrip) && !Hazard(Map.GetFrontTileIndex(I), AllowStrip) && !Hazard(Map.GetSwitchType(I), false) &&
			!Map.IsTeleport(I) && !Map.IsEvilTeleport(I) && !Map.IsCheckTeleport(I) && !Map.IsCheckEvilTeleport(I);
	}

	// Restrict both searches to the connected air around the seed. A nearby
	// spawn entity may be inside a sealed room or on another floor entirely.
	template<typename F>
	void VisitAir(const CCollision &Map, vec2 Origin, F Visit, bool CrossStrips = false)
	{
		constexpr int R = 24, W = 2 * R + 1, Center = R * W + R;
		std::array<int, W * W> aQueue;
		std::array<bool, W * W> aSeen{};
		aQueue[0] = Center;
		aSeen[Center] = true;
		int Tail = 1;
		for(int Head = 0; Head < Tail; ++Head)
		{
			const int I = aQueue[Head];
			const int X = I % W - R, Y = I / W - R;
			const vec2 Pos = Origin + vec2(X * 32, Y * 32);
			if(!Open(Map, Pos))
				continue;
			Visit(Pos, X, Y);
			for(int D : {1, -1, W, -W})
			{
				int J = I + D;
				// Only connect opposite banks of a narrow, ordinary strip.
				// Never use a freeze tile as a floor, spawn or turning point.
				if(CrossStrips && std::abs(D) == 1)
				{
					for(int N = 1; N <= 3; ++N)
					{
						const vec2 Next = Pos + vec2(D * 32 * N, 0);
						if(!Freeze(Map, Next) || !Open(Map, Next, true))
							break;
						J += D;
					}
				}
				if(J < 0 || J >= W * W || aSeen[J] || (std::abs(D) == 1 && J / W != I / W))
					continue;
				aSeen[J] = true;
				aQueue[Tail++] = J;
			}
		}
	}

	vec2 SpawnOrigin(const CCollision &Map, vec2 From)
	{
		vec2 Best = Map.GetPos(Map.GetPureMapIndex(From));
		std::vector<vec2> vSpawns;
		float Cost = 1e10f;
		// Split lobbies can have two spawn rooms farther apart than the
		// local air search. Their shared landing below the centre is the
		// playing spawn, not the floor of whichever room this tee got.
		std::vector<vec2> vEntities;
		for(int I = 0; I < Map.GetWidth() * Map.GetHeight(); ++I)
			if(Map.GetTileIndex(I) == ENTITY_OFFSET + ENTITY_SPAWN || Map.GetFrontTileIndex(I) == ENTITY_OFFSET + ENTITY_SPAWN)
				vEntities.push_back(Map.GetPos(I));
		if(vEntities.size() > 1)
		{
			const auto Near = *std::min_element(vEntities.begin(), vEntities.end(), [&](vec2 A, vec2 B) { return length_squared(A - From) < length_squared(B - From); });
			vec2 Sum(0, 0);
			int Count = 0;
			float Left = Near.x, Right = Near.x;
			for(vec2 P : vEntities)
				if(std::abs(P.x - Near.x) <= 48 * 32 && std::abs(P.y - Near.y) <= 4 * 32)
				{
					Sum += P;
					++Count;
					Left = std::min(Left, P.x);
					Right = std::max(Right, P.x);
				}
			const vec2 Centre = Map.GetPos(Map.GetPureMapIndex(Sum / (float)Count));
			if(Right - Left > 16 * 32 && Open(Map, Centre))
				for(int N = 1; N <= 32; ++N)
				{
					const vec2 Below = Centre + vec2(0, N * 32);
					if(Map.CheckPoint(Below))
					{
						if(N > 8 && Open(Map, Below - vec2(0, 32)))
							return Below - vec2(0, 32);
						break;
					}
					if(!Open(Map, Below))
						break;
				}
		}
		VisitAir(Map, Best, [&](vec2 Spawn, int, int) {
			const int I = Map.GetPureMapIndex(Spawn);
			if(Map.GetTileIndex(I) != ENTITY_OFFSET + ENTITY_SPAWN && Map.GetFrontTileIndex(I) != ENTITY_OFFSET + ENTITY_SPAWN)
				return;
			vSpawns.push_back(Spawn);
			const float Score = length_squared(Spawn - From);
			if(Score < Cost)
			{
				Best = Spawn;
				Cost = Score;
			}
		});
		if(vSpawns.empty())
		{
			// Some servers drop tees from a lobby into a tall open shaft.
			// Below double-jump height prefer the nearest platform: the tee
			// can still step onto an adjoining ledge above a lower floor.
			for(int N = 1; N <= 40; ++N)
			{
				const vec2 Below = Best + vec2(0, N * 32);
				if(Map.CheckPoint(Below))
					return N > 10 ? Below - vec2(0, 32) : Best;
				if(!Open(Map, Below))
					break;
			}
		}
		else if(vSpawns.size() > 1)
		{
			// Pick a central spawn entity within the nearest cluster, never
			// a solid tile at its arithmetic centre or an unrelated spawn.
			const vec2 Nearest = Best;
			vec2 Sum(0, 0);
			int Count = 0;
			for(vec2 Pos : vSpawns)
				if(distance(Pos, Nearest) <= 16 * 32)
				{
					Sum += Pos;
					++Count;
				}
			const vec2 Centre = Sum / (float)Count;
			for(vec2 Pos : vSpawns)
				if(distance(Pos, Nearest) <= 16 * 32 && length_squared(Pos - Centre) < length_squared(Best - Centre))
					Best = Pos;
		}
		return Best;
	}

	// Search the connected air cells only once per selection. Prefer a ledge
	// beside a freeze strip; fall back to an ordinary platform on that side.
	std::optional<vec2> FindPlatform(const CCollision &Map, vec2 Origin, int Side)
	{
		float Cost = 1e10f;
		std::optional<vec2> Best;
		VisitAir(Map, Origin, [&](vec2 Pos, int X, int Y) {
			if((Side && Side * X < 5) || !Map.CheckPoint(Pos + vec2(0, 18)))
				return;
			float Score = std::abs(X - Side * 13) + std::abs(Y) * (Side ? 1.6f : 1.f);
			// A wayblock often starts just past the first strip out of spawn.
			// Prefer the far bank if both sides have a floor near the objective.
			for(int N = 1; Side && N <= 5; ++N)
			{
				const vec2 Behind = Pos - vec2(Side * N * 32, 0);
				if(!Open(Map, Behind, true))
					break;
				if(Freeze(Map, Behind))
				{
					Score -= N == 1 ? 4.f : 10.f;
					break;
				}
			}
			for(int N = 1; Side && N <= 4; ++N)
			{
				const vec2 Ahead = Pos + vec2(Side * N * 32, 0);
				if(Ahead.x < 0 || Ahead.x >= Map.GetWidth() * 32.f || Map.CheckPoint(Ahead))
					break;
				if(Freeze(Map, Ahead) || Freeze(Map, Ahead + vec2(0, 32)))
				{
					Score -= N == 1 ? 2.f : 7.f;
					break;
				}
			}
			if(Score < Cost)
			{
				Cost = Score;
				Best = Pos;
			}
		}, Side != 0);
		return Best;
	}
}

vec2 Waypoint(CBotNet &Bot, CBotNetDummy &State, vec2 From, vec2 Point)
{
	const int X = (int)From.x / 32, Y = (int)From.y / 32;
	const int Tx = (int)Point.x / 32, Ty = (int)Point.y / 32;
	if(std::abs(X - Tx) <= 24 && std::abs(Y - Ty) <= 24)
		return Point;
	if(!Bot.m_MapGridLoaded)
		Bot.LoadMapGrid();
	if(!Bot.m_MapGridLoaded || !Bot.IsTileWalkable(Tx, Ty) || Bot.IsTileFreeze(Tx, Ty) || !Bot.IsTileWalkable(X, Y))
		return Point;
	// All slots use the same distance field. A zero at our destination
	// identifies its source; a slot's last target alone cannot do that.
	if(Bot.m_pfDist[Ty * Bot.m_MapWidth + Tx] != 0.f)
		Bot.ComputePathfinder(X, Y, Tx, Ty, State);
	else if(!State.m_PathFound || State.m_LastBotTX != X || State.m_LastBotTY != Y || State.m_LastTargetTX != Tx || State.m_LastTargetTY != Ty)
	{
		State.m_LastBotTX = X;
		State.m_LastBotTY = Y;
		State.m_LastTargetTX = Tx;
		State.m_LastTargetTY = Ty;
		State.m_PathFound = Bot.m_pfDist[Y * Bot.m_MapWidth + X] < 1e17f;
		if(State.m_PathFound)
			Bot.ComputeFlowForTile(Y, X, State);
	}
	return State.m_PathFound && length_squared(State.m_FlowDir) > .01f ? From + State.m_FlowDir * 160.f : Point;
}

std::optional<vec2> CZone::Resolve(CGameClient &Game, int Actor)
{
	if(Mode == TARGET)
		return std::nullopt;
	const int Tick = Game.m_PredictedWorld.GameTick();
	const bool Same = m_Mode == Mode && m_Revision == s_Revision;
	if(Same && (m_Point || Tick < m_RetryTick))
		return m_Point;
	const auto *pTee = Game.m_PredictedWorld.GetCharacterById(Actor);
	const auto *pMap = Game.m_PredictedWorld.Collision();
	if(!pTee || !pMap || !Open(*pMap, pTee->m_Pos))
		return std::nullopt;
	if(Same && m_Origin)
	{
		// A small lobby can have a floor but no room for either side.
		// Search again only after a slot has moved out of that area.
		if(distance(pTee->m_Pos, m_FailedAt) < 3.f * 32.f)
			return std::nullopt;
		m_Origin.reset();
	}
	m_Mode = Mode;
	m_Revision = s_Revision;
	m_RetryTick = Tick + Game.m_PredictedWorld.GameTickSpeed() / 3;
	const unsigned Crc = Game.Map() && Game.Map()->IsLoaded() ? Game.Map()->Crc() : 0;
	m_Spawn.reset();
	const auto Spawn = s_Points.find({Crc, SPAWN});
	if(Spawn != s_Points.end() && Open(*pMap, Spawn->second))
		m_Spawn = Spawn->second;
	const auto Marked = s_Points.find({Crc, Mode});
	const bool HasMark = Marked != s_Points.end() && Open(*pMap, Marked->second);
	// Keep one origin across mode switches. A server can place the real
	// arena outside a sealed spawn room surrounded entirely by freeze.
	if(!m_Origin)
	{
		const auto Start = SpawnOrigin(*pMap, pTee->m_Pos);
		m_Origin = FindPlatform(*pMap, Start, 0);
		const vec2 Here = pMap->GetPos(pMap->GetPureMapIndex(pTee->m_Pos));
		if(!m_Origin && Here != Start)
			m_Origin = FindPlatform(*pMap, Here, 0);
		if(!m_Origin)
		{
			if(HasMark)
				return m_Point = Marked->second;
			// A transient spawn chamber may have no walkable floor at all.
			// Retry after the server places us in the arena, once per group.
			return m_Point = std::nullopt;
		}
	}
	// A user can move Spawn to another floor. Keep the mark, but do not
	// lose the actual lobby exit as a guide to other marked platforms.
	m_Approach = m_Spawn && std::abs(m_Spawn->y - m_Origin->y) <= 8 * 32 ? m_Spawn : m_Origin;
	if(HasMark)
		return m_Point = Marked->second;
	const vec2 Origin = pMap->GetPos(pMap->GetPureMapIndex(*m_Approach));
	m_Point = FindPlatform(*pMap, Origin, Mode - SPAWN);
	if(!m_Point)
	{
		m_FailedAt = pTee->m_Pos;
		if(!Same && Game.Console())
			Game.Echo("Helpers: no safe platform for this zone. Stand at the desired point and press Set here.");
	}
	return m_Point;
}

std::optional<vec2> CZone::SpawnApproach(vec2 From) const
{
	// In a high lobby the exit can be on the opposite side from the WB.
	// Descend towards the saved spawn first. Do not turn an ordinary jump
	// out of the arena back towards spawn.
	if(m_Point && m_Approach && m_Point->y >= m_Approach->y - 64.f &&
		m_Approach->y - From.y > 10 * 32 && distance(From, *m_Approach) <= 24 * 32)
		return m_Approach;
	return std::nullopt;
}

vec2 CZone::Guide(CGameWorld &World, int Actor, vec2 Point)
{
	auto *pTee = World.GetCharacterById(Actor);
	const auto &Map = *World.Collision();
	if(!pTee)
		return Point;
	const vec2 From = pTee->m_Pos;
	if(m_GuidePoint != Point)
	{
		m_GuidePoint = Point;
		m_vGuide.clear();
		m_GuideStages.clear();
		m_DeepRoute = Point.y - From.y > 48 * 32;
	}
	m_DeepRoute |= Point.y - From.y > 48 * 32;
	if(!m_DeepRoute || distance(From, Point) < 128.f)
		return Point;
	if(const auto Stage = m_GuideStages.find(Actor); Stage != m_GuideStages.end())
	{
		const bool Reached = Map.IsOnGround(From, CCharacterCore::PhysicalSize()) && std::abs(From.y - Stage->second.y) < 32.f &&
			distance(From, Stage->second) < 6 * 32.f &&
			AledPrediction::OnSameBank(World, Actor, From, Stage->second);
		if(!Reached && From.y <= Stage->second.y + 64.f && distance(From, Stage->second) < 48 * 32)
			return Stage->second;
		m_GuideStages.erase(Stage);
	}
	const int W = Map.GetWidth(), H = Map.GetHeight();
	const int64_t Size = (int64_t)W * H;
	if(Size <= 0 || Size > 1024 * 1024)
		return Point;
	const int Goal = Map.GetPureMapIndex(Point);
	constexpr int INF = 1 << 28;
	if(m_vGuide.empty())
	{
		// This is guidance, not permission to cross ice: every leg still
		// goes through the native landing proof. Never guide through deep,
		// live, switch freeze, teleporters or death, even with a short path.
		m_vGuide.assign(Size, INF);
		std::vector<unsigned char> vCost(Size);
		for(int I = 0; I < Size; ++I)
		{
			const vec2 Pos = Map.GetPos(I);
			vCost[I] = Open(Map, Pos, true) ? (Freeze(Map, Pos) ? 64 : 1) : 0;
		}
		using CNode = std::pair<int, int>;
		std::priority_queue<CNode, std::vector<CNode>, std::greater<CNode>> Queue;
		m_vGuide[Goal] = 0;
		Queue.push({0, Goal});
		while(!Queue.empty())
		{
			const auto [Cost, I] = Queue.top();
			Queue.pop();
			if(Cost != m_vGuide[I])
				continue;
			for(int D : {-1, 1, -W, W})
			{
				const int J = I + D;
				if(J < 0 || J >= Size || (std::abs(D) == 1 && J / W != I / W) || !vCost[J])
					continue;
				const int Next = Cost + vCost[J];
				if(Next >= m_vGuide[J])
					continue;
				m_vGuide[J] = Next;
				Queue.push({Next, J});
			}
		}
	}
	if(!Map.IsOnGround(From, CCharacterCore::PhysicalSize()))
		return Point;
	// Air-cell shortest paths can turn halfway through a fall. Rank actual
	// landing pads instead, and accept a leg only after the native proof.
	const int Here = Map.GetPureMapIndex(From);
	std::vector<std::pair<float, vec2>> vPads;
	for(int Y = std::max(1, (int)From.y / 32 - 2); Y <= std::min(H - 2, (int)From.y / 32 + 40); ++Y)
	for(int X = std::max(2, (int)From.x / 32 - 36); X <= std::min(W - 3, (int)From.x / 32 + 36); ++X)
	{
		const int I = Y * W + X;
		const vec2 Pad = Map.GetPos(I);
		if(m_vGuide[I] >= m_vGuide[Here] || distance(Pad, From) < 128.f)
			continue;
		bool Wide = true;
		for(int Side : {-1, 0, 1})
		{
			const vec2 P = Pad + vec2(Side * 32, 0);
			Wide &= Open(Map, P) && Map.CheckPoint(P + vec2(0, 18));
		}
		if(Wide)
			vPads.emplace_back(m_vGuide[I] + distance(From, Pad) / 32.f, Pad);
	}
	std::stable_sort(vPads.begin(), vPads.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
	AledPrediction::CZoneRuns Runs;
	Runs.m_MaxFreezeDepth = 12;
	Runs.m_AllowStaging = false;
	for(const auto &[Cost, Pad] : vPads)
	{
		CNetObj_PlayerInput Input{};
		Input.m_TargetX = round_to_int(Pad.x - From.x);
		Input.m_TargetY = round_to_int(Pad.y - From.y);
		// The movement controller can build speed and choose a different
		// launch before its full crossing proof succeeds. A visible bank
		// across an ordinary strip is guidance only, never a freeze override.
		const vec2 Approach(Pad.x, std::min(From.y, Pad.y));
		bool Bank = std::abs(Pad.y - From.y) < 64.f && std::abs(Pad.x - From.x) <= 24 * 32 && !Map.IntersectLine(From, Approach, nullptr, nullptr) &&
			!Map.IntersectLine(Approach, Pad, nullptr, nullptr);
		int Strips = 0, Previous = -1;
		for(int N = 0, Steps = 1 + (int)(distance(From, Pad) / 16.f); Bank && N <= Steps; ++N)
		{
			const vec2 P = mix(From, Approach, (float)N / Steps);
			const int I = Map.GetPureMapIndex(P);
			Bank = Open(Map, P, true) && (I == Previous || !Freeze(Map, P) || ++Strips <= 3);
			Previous = I;
		}
		if(Bank ||
			AledPrediction::ZoneCrossing(World, *pTee, Pad, Input, &Runs))
			return m_GuideStages[Actor] = Pad;
	}
	return Point;
}

const CPlatform &CZone::Platform(const CGameWorld &World, int Actor, vec2 Centre, int Tiles)
{
	// Every defender sees the same platform. Recompute the two ends once
	// per prediction tick, including when the mark or patrol radius changes.
	const int Team = World.m_Teams.Team(Actor);
	if(m_PlatformTick == World.GameTick() && m_PlatformTeam == Team && m_PlatformRadius == Tiles && m_Platform.m_Centre == Centre)
		return m_Platform;
	m_PlatformTick = World.GameTick();
	m_PlatformTeam = Team;
	m_PlatformRadius = Tiles;
	m_Platform = {Centre, Centre.x, Centre.x};
	const auto &Map = *World.Collision();
	const vec2 Base = Map.GetPos(Map.GetPureMapIndex(Centre));
	for(int Side : {-1, 1})
	{
		float &Limit = Side < 0 ? m_Platform.m_Left : m_Platform.m_Right;
		bool &Ice = Side < 0 ? m_Platform.m_LeftFreeze : m_Platform.m_RightFreeze;
		for(int X = 1; X <= Tiles + 1; ++X)
		{
			const vec2 Pos(Base.x + Side * X * 32, Base.y);
			if(Pos.x < 16 || Pos.x >= Map.GetWidth() * 32)
				break;
			if(Map.CheckPoint(Pos))
			{
				// A short wall on the post is an obstacle to climb, not an
				// edge to stop at. The movement rollout verifies the actual jump.
				bool Step = false;
				for(int H = 1; H <= 4 && !Step; ++H)
				{
					const vec2 Top = Pos - vec2(0, H * 32);
					Step = Open(Map, Top) && Map.CheckPoint(Top + vec2(0, 18));
				}
				if(!Step)
					break;
				Limit = Centre.x + Side * std::min(Tiles * 32.f, std::abs(Pos.x - Centre.x));
				continue;
			}
			if(!Open(Map, Pos) || !Map.CheckPoint(Pos + vec2(0, 18)))
			{
				// A dry drop and a freeze pit need opposite tactics. Ignore
				// ice below solid ground, even on a one-tile platform.
				for(int Y = 0; Y <= 5; ++Y)
				{
					const vec2 Below = Pos + vec2(0, Y * 32);
					if(Map.CheckPoint(Below) || Below.y >= Map.GetHeight() * 32)
						break;
					if(AledPrediction::ActiveFreeze(World, Team, Below))
					{
						Ice = true;
						break;
					}
					if(!Open(Map, Below))
						break;
				}
				break;
			}
			Limit = Centre.x + Side * std::min(Tiles * 32.f, std::abs(Pos.x - Centre.x));
			if(std::abs(Pos.x - Centre.x) >= Tiles * 32.f)
				break;
		}
	}
	return m_Platform;
}

void RestorePoint(unsigned Crc, int Zone, vec2 Pos)
{
	if(Zone > TARGET && Zone < COUNT)
	{
		s_Points[{Crc, Zone}] = Pos;
		++s_Revision;
	}
}

void Mark(CGameClient &Game, bool Clear)
{
	if(Mode == TARGET || !Game.Map() || !Game.Map()->IsLoaded() || Game.Client()->State() != IClient::STATE_ONLINE)
	{
		Game.Echo("Helpers: select a fixed block zone while playing.");
		return;
	}
	const auto Key = std::make_pair(Game.Map()->Crc(), Mode);
	if(Clear)
	{
		s_Points.erase(Key);
		++s_Revision;
		Game.Echo("Helpers: automatic platform selection restored.");
		return;
	}
	auto *pTee = Game.m_PredictedWorld.GetCharacterById(Game.m_aLocalIds[g_Config.m_ClDummy]);
	if(!pTee || !pTee->IsGrounded() || !Open(*Game.Collision(), pTee->m_Pos) || AledPrediction::GuardFrozen(Game, *pTee) || Game.m_Snap.m_SpecInfo.m_Active)
	{
		Game.Echo("Helpers: stand on a safe platform to mark this zone.");
		return;
	}
	RestorePoint(Key.first, Mode, pTee->m_Pos);
	char aLine[128];
	str_format(aLine, sizeof(aLine), "Helpers: %s saved at tile %d, %d.", NAMES[Mode], (int)pTee->m_Pos.x / 32, (int)pTee->m_Pos.y / 32);
	Game.Echo(aLine);
}

void Register(IConsole *pConsole, IConfigManager *pConfig, CGameClient *pGame)
{
	struct COption { const char *m_pName; bool *m_pValue; const char *m_pHelp; IConsole *m_pConsole = nullptr; };
	static COption s_aOptions[] = {
		{"kx_helpers_active", &ActivePlayer, "Let Helpers drive the active player too; 0 immediately returns manual control"},
		{"kx_helpers_cross_freeze", &ChaseFreeze, "Chase targets across ordinary freeze only after proving a dry landing"},
		{"kx_helpers_team_rescue", &TeamRescue, "Rescue local players and trusted allies, including while guarding or travelling"},
		{"kx_helpers_aggressive", &Aggressive, "Close on opponents and use tactical hooks and repeat throws"},
		{"kx_helpers_weapons", &UseWeapons, "Use available ranged weapons for verified attacks and teammate rescue"},
	};
	for(auto &Option : s_aOptions)
	{
		Option.m_pConsole = pConsole;
		pConsole->Register(Option.m_pName, "?i[on]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
			auto &Opt = *static_cast<COption *>(pUser);
			if(pResult->NumArguments())
				*Opt.m_pValue = pResult->GetInteger(0) != 0;
			Opt.m_pConsole->Print(IConsole::OUTPUT_LEVEL_STANDARD, Opt.m_pName, *Opt.m_pValue ? "on" : "off");
		}, &Option, Option.m_pHelp);
	}
	pConsole->Register("kx_helpers_status", "?i[slot]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
		auto &Game = *static_cast<CGameClient *>(pUser);
		if(Game.m_BotNet.m_pHelpersController)
			Game.m_BotNet.m_pHelpersController->Status(Game.m_BotNet, Game, pResult->NumArguments() ? pResult->GetInteger(0) : g_Config.m_ClDummy);
		else
			Game.Echo("Helpers: enable kx_helpers 1 first.");
	}, pGame, "Show map, objective, position, input ownership and target for one local slot");
	pConsole->Register("kx_block_zone", "?i[mode]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
		if(pResult->NumArguments())
			Mode = std::clamp(pResult->GetInteger(0), 0, COUNT - 1);
		static_cast<IConsole *>(pUser)->Print(IConsole::OUTPUT_LEVEL_STANDARD, "kx_block_zone", NAMES[Mode]);
	}, pConsole, "Helpers: 0 target, 1 left WB, 2 spawn, 3 right WB");
	pConsole->Register("kx_block_guard", "?i[on]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
		if(pResult->NumArguments())
			GuardZone = pResult->GetInteger(0) != 0;
		static_cast<IConsole *>(pUser)->Print(IConsole::OUTPUT_LEVEL_STANDARD, "kx_block_guard", GuardZone ? "on" : "off");
	}, pConsole, "Defend the selected WB or spawn against all opponents and stay on its platform");
	pConsole->Register("kx_block_radius", "?i[tiles]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
		if(pResult->NumArguments())
			Radius = std::clamp(pResult->GetInteger(0), MIN_RADIUS, MAX_RADIUS);
		char aText[32];
		str_format(aText, sizeof(aText), "%d tiles", Radius);
		static_cast<IConsole *>(pUser)->Print(IConsole::OUTPUT_LEVEL_STANDARD, "kx_block_radius", aText);
	}, pConsole, "Helpers: radius of Left WB, Spawn and Right WB in tiles");
	pConsole->Register("kx_helpers_learn", "?i[on]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
		if(pResult->NumArguments())
			LearnRoutes = pResult->GetInteger(0) != 0;
		char aText[96];
		str_format(aText, sizeof(aText), "%s, %d route entries, %d combat entries for this map", LearnRoutes ? "on" : "off", (int)Routes.Size(), (int)Combat.Size());
		static_cast<IConsole *>(pUser)->Print(IConsole::OUTPUT_LEVEL_STANDARD, "kx_helpers_learn", aText);
	}, pConsole, "Learn from confirmed Helpers movement on this map");
	pConsole->Register("kx_block_fall_kill", "i[on]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *) {
		KillOnFall = pResult->GetInteger(0) != 0;
	}, nullptr, "Respawn helpers that fall below the objective");
	pConsole->Register("kx_block_mark", "?i[clear]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUser) {
		Mark(*static_cast<CGameClient *>(pUser), pResult->NumArguments() && pResult->GetInteger(0));
	}, pGame, "Mark this map's selected zone here; 1 to return to automatic placement");
	pConsole->Register("kx_block_point", "i[map crc] i[zone] i[x] i[y]", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *) {
		RestorePoint((unsigned)pResult->GetInteger(0), pResult->GetInteger(1), vec2(pResult->GetInteger(2), pResult->GetInteger(3)));
	}, nullptr, "Restore a saved Helpers point in world coordinates");
	pConfig->RegisterCallback([](IConfigManager *pManager, void *) {
		char aLine[128];
		for(const auto &Option : s_aOptions)
		{
			str_format(aLine, sizeof(aLine), "%s %d", Option.m_pName, (int)*Option.m_pValue);
			pManager->WriteLine(aLine);
		}
		str_format(aLine, sizeof(aLine), "kx_block_zone %d", Mode);
		pManager->WriteLine(aLine);
		str_format(aLine, sizeof(aLine), "kx_block_radius %d", Radius);
		pManager->WriteLine(aLine);
		str_format(aLine, sizeof(aLine), "kx_block_guard %d", (int)GuardZone);
		pManager->WriteLine(aLine);
		str_format(aLine, sizeof(aLine), "kx_helpers_learn %d", (int)LearnRoutes);
		pManager->WriteLine(aLine);
		str_format(aLine, sizeof(aLine), "kx_block_fall_kill %d", (int)KillOnFall);
		pManager->WriteLine(aLine);
		for(const auto &[Key, Pos] : s_Points)
		{
			str_format(aLine, sizeof(aLine), "kx_block_point %d %d %d %d", (int)Key.first, Key.second, round_to_int(Pos.x), round_to_int(Pos.y));
			pManager->WriteLine(aLine);
		}
	}, nullptr);
}

bool CFallTracker::Update(int Actor, int Goal, float GoalY, float Y, int Tick, int Speed)
{
	if(Actor != m_Actor || Goal != m_Goal || Tick < m_Last || (int64_t)Tick - m_Last > Speed)
	{
		*this = {};
		m_Actor = Actor;
		m_Goal = Goal;
		m_Level = std::max(GoalY, Y);
	}
	m_Last = Tick;
	// Never count the target's own jump or our spawn below the destination
	// as a fall. Track the highest level actually reached up to the goal.
	m_Level = std::max(GoalY, std::min(m_Level, Y));
	if(Y < m_Level + DROP)
		m_Since = -1;
	else if(m_Since < 0)
		m_Since = Tick;
	if(m_Sent || m_Since < 0 || Tick - m_Since < Speed)
		return false;
	m_Sent = true;
	return true;
}
}
