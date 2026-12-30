#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <game/client/components/kinetix/aled_prediction.h>
#include <game/client/components/kinetix/attack/helpers.h>
#include <game/client/pickup_data.h>
#include <game/client/prediction/entities/pickup.h>
#include <game/mapitems.h>
#include <engine/external/lz4/lz4.h>
#include <base/io.h>
#include <engine/storage.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <deque>
#include <functional>
#if defined(__linux__)
#include <sys/resource.h>
#endif
#include <limits>
#include <set>
#include <thread>

// Pathfinder workers are CPU-bound. Leave at least one hardware core for the
// game/network loop: spawning more workers than cores-1 starves the main
// thread and shows up as ping spikes and input lag while a search runs.
static int PfEffectiveThreads(int Requested)
{
	const int Hw = (int)std::thread::hardware_concurrency();
	return pf_clamp(Requested, 1, std::max(1, std::min(32, Hw - 1)));
}

static void PfSearchLog(IStorage *pStorage, const char *pFmt, ...)
{
	if(!pStorage)
		return;
	char aMsg[1024];
	va_list Args;
	va_start(Args, pFmt);
	vsnprintf(aMsg, sizeof(aMsg), pFmt, Args);
	va_end(Args);
	IOHANDLE File = pStorage->OpenFile("Kinetix/pathfinder.log", IOFLAG_APPEND, IStorage::TYPE_SAVE);
	if(!File)
		return;
	char aLine[1200];
	const int Len = snprintf(aLine, sizeof(aLine), "%lld %s\n", (long long)time_get(), aMsg);
	if(Len > 0)
		io_write(File, aLine, (unsigned)Len < sizeof(aLine) ? (unsigned)Len : (unsigned)sizeof(aLine) - 1);
	io_close(File);
}

// =========================================================
// PHYSICS A* — v1.56.245: time-optimal per-tick search.
//
// Uniform-cost A* over simulated character states. Each expansion
// simulates EVERY valid single-tick input (direction x jump, hook
// steering while attached, ray-validated hook-fire angles) through
// the real CCharacter physics (PfSimulateChunk) and pushes each
// surviving end state as a child. The previous candidate generators
// (RHEA evolution, chunk beam search) and the score/penalty ranking
// are gone: G is pure simulated ticks, pruning is done only by the
// BestG state dedup and the flow-field heuristic, so the first
// finish found is the fastest path the quantized state space can
// express instead of the best-scoring sample of one.
// =========================================================

// State dedup key: quantized position (2px), velocity (3px), hook state,
// hook tick, grounded, frozen time, jump flags, hook offset.
// Near-finish stall fallback: if the best H sits within this many heuristic
// ticks of a finish (flow field: tiles × 2, so 30 ticks ≈ 15 tiles) and has
// not improved for this many seconds, the search parks the open set and
// switches to a greedy walk from the lowest-H branch.
static constexpr float PF_A_STALL_H_TICKS = 30.0f;
static constexpr float PF_A_STALL_SECONDS = 10.0f;

static uint64_t PfAStarKey(const CBotNet::PfAState &core, int freezeTime, bool grounded)
{
	uint64_t h = 1469598103934665603ull;
	auto mix = [&h](uint64_t v) {
		h ^= v * 1099511628211ull;
		h ^= h >> 27;
	};
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Pos.x / 2.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Pos.y / 2.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Vel.x / 3.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Vel.y / 3.0f));
	mix((uint64_t)(core.HookState + 8));
	mix((uint64_t)(uint16_t)pf_max(0, core.HookTick));
	mix((uint64_t)(grounded ? 1u : 0u));
	mix((uint64_t)(uint16_t)pf_max(0, freezeTime / 2));
	mix((uint64_t)(uint8_t)(core.Jumped & 0xF));
	mix((uint64_t)(uint8_t)(core.JumpedTotal & 0xFF));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf((core.HookPos.x - core.Pos.x) / 4.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf((core.HookPos.y - core.Pos.y) / 4.0f));
	return h;
}

static inline bool PfAOpenLess(const CBotNet::KxPfOpenEnt &a, const CBotNet::KxPfOpenEnt &b)
{
	if(a.F != b.F)
		return a.F < b.F;
	return a.H < b.H;
}

// Open-set heap over (idx, F, H) entries — nodes are immutable after push,
// so the stored F/H never diverge and heap sifting never touches the node
// store (compressed segments stay untouched during sift).
static void PfAStarHeapPush(std::vector<CBotNet::KxPfOpenEnt> &heap, CBotNet::KxPfOpenEnt ent)
{
	heap.push_back(ent);
	int i = (int)heap.size() - 1;
	while(i > 0)
	{
		int parent = (i - 1) / 2;
		if(!PfAOpenLess(heap[i], heap[parent]))
			break;
		std::swap(heap[parent], heap[i]);
		i = parent;
	}
}

static CBotNet::KxPfOpenEnt PfAStarHeapPop(std::vector<CBotNet::KxPfOpenEnt> &heap)
{
	CBotNet::KxPfOpenEnt top = heap[0];
	heap[0] = heap.back();
	heap.pop_back();
	int n = (int)heap.size();
	int i = 0;
	while(true)
	{
		int l = 2 * i + 1, r = 2 * i + 2, s = i;
		if(l < n && PfAOpenLess(heap[l], heap[s]))
			s = l;
		if(r < n && PfAOpenLess(heap[r], heap[s]))
			s = r;
		if(s == i)
			break;
		std::swap(heap[s], heap[i]);
		i = s;
	}
	return top;
}

// =========================================================
// v6.15 segmented compressed node store. Nodes are immutable after
// push; every PF_NODE_SEG_SIZE nodes the worker deep-serializes the
// active tail into one LZ4 block (real maps push node arrays past GBs
// — compression keeps the same node budgets feasible). Serialization
// is explicit: the vectors inside AStarNode are copied by value, never
// memcpy'd as pointers.
// =========================================================
static void PfNodeSerAppend(std::vector<uint8_t> &vOut, const void *pData, size_t Size)
{
	const uint8_t *pSrc = (const uint8_t *)pData;
	vOut.insert(vOut.end(), pSrc, pSrc + Size);
}

static void PfNodeSerialize(std::vector<uint8_t> &vOut, const CBotNet::AStarNode &Node)
{
	CBotNet::KxPfNodeSer s;
	s.Core = Node.Core;
	s.FreezeTime = Node.FreezeTime;
	s.Grounded = Node.Grounded;
	s.G = Node.G;
	s.H = Node.H;
	s.F = Node.F;
	s.ParentIdx = Node.ParentIdx;
	s.PrimIdx = Node.PrimIdx;
	s.PrimTicks = Node.PrimTicks;
	s.TickOffset = Node.TickOffset;
	s.AimX = Node.AimX;
	s.AimY = Node.AimY;
	s.FreezeChainTicks = Node.FreezeChainTicks;
	s.ForbiddenChainTicks = Node.ForbiddenChainTicks;
	s.TrajCount = (int)Node.Traj.size();
	s.InputsCount = (int)Node.Inputs.size();
	s.SegsCount = (int)Node.HookSegs.size();
	PfNodeSerAppend(vOut, &s, sizeof(s));
	if(!Node.Traj.empty())
		PfNodeSerAppend(vOut, Node.Traj.data(), Node.Traj.size() * sizeof(vec2));
	if(!Node.Inputs.empty())
		PfNodeSerAppend(vOut, Node.Inputs.data(), Node.Inputs.size() * sizeof(CNetObj_PlayerInput));
	if(!Node.HookSegs.empty())
		PfNodeSerAppend(vOut, Node.HookSegs.data(), Node.HookSegs.size() * sizeof(PfHookSeg));
}

static bool PfNodeDeserializeAll(const uint8_t *pData, size_t Size, int NodeCount, std::vector<CBotNet::AStarNode> &vOut)
{
	vOut.clear();
	if(NodeCount <= 0)
		return NodeCount == 0;
	vOut.reserve((size_t)NodeCount);
	const uint8_t *p = pData;
	size_t Left = Size;
	auto Read = [&p, &Left](void *dst, size_t sz) -> bool {
		if(Left < sz)
			return false;
		memcpy(dst, p, sz);
		p += sz;
		Left -= sz;
		return true;
	};
	for(int i = 0; i < NodeCount; i++)
	{
		CBotNet::KxPfNodeSer s;
		if(!Read(&s, sizeof(s)))
			return false;
		CBotNet::AStarNode n;
		n.Core = s.Core;
		n.FreezeTime = s.FreezeTime;
		n.Grounded = s.Grounded;
		n.G = s.G;
		n.H = s.H;
		n.F = s.F;
		n.ParentIdx = s.ParentIdx;
		n.PrimIdx = s.PrimIdx;
		n.PrimTicks = s.PrimTicks;
		n.TickOffset = s.TickOffset;
		n.AimX = s.AimX;
		n.AimY = s.AimY;
		n.FreezeChainTicks = s.FreezeChainTicks;
		n.ForbiddenChainTicks = s.ForbiddenChainTicks;
		n.Traj.resize((size_t)s.TrajCount);
		n.Inputs.resize((size_t)s.InputsCount);
		n.HookSegs.resize((size_t)s.SegsCount);
		if(s.TrajCount && !Read(n.Traj.data(), (size_t)s.TrajCount * sizeof(vec2)))
			return false;
		if(s.InputsCount && !Read(n.Inputs.data(), (size_t)s.InputsCount * sizeof(CNetObj_PlayerInput)))
			return false;
		if(s.SegsCount && !Read(n.HookSegs.data(), (size_t)s.SegsCount * sizeof(PfHookSeg)))
			return false;
		vOut.push_back(std::move(n));
	}
	return true;
}

// Append a node to the active tail; returns its GLOBAL index (compacted
// segments stay addressable by the same index space). Worker-thread only.
int CBotNet::PfNodeAppend(PfAStarSearchState &Search, AStarNode &&Node)
{
	Search.m_Nodes.push_back(std::move(Node));
	return Search.m_SegTotal + (int)Search.m_Nodes.size() - 1;
}

int CBotNet::PfNodeAppend(AStarNode &&Node) { return PfNodeAppend(m_PfSearch, std::move(Node)); }

// Read any node by GLOBAL index. Tail reads are lock-free (the worker is
// the only mutator, and renderer tail reads hold m_PfDataMutex); compressed
// reads take m_PfSearch.m_SegMutex for the segment list + 2-slot decompressed LRU.
// Returns a copy — safe against cache eviction.
CBotNet::AStarNode CBotNet::PfNodeGet(PfAStarSearchState &Search, int Idx)
{
	const AStarNode DefaultNode{};
	if(Idx < 0 || Idx >= PfNodeTotal(Search))
		return DefaultNode;
	if(Idx >= Search.m_SegTotal)
		return Search.m_Nodes[Idx - Search.m_SegTotal];
	std::lock_guard<std::mutex> Lock(Search.m_SegMutex);
	for(int s = (int)Search.m_Segs.size() - 1; s >= 0; s--)
	{
		const KxPfNodeSeg &Seg = Search.m_Segs[s];
		if(Idx < Seg.BaseIdx || Idx >= Seg.BaseIdx + Seg.NodeCount)
			continue;
		KxPfNodeSegCache *pSlot = nullptr;
		for(auto &Slot : Search.m_SegCache)
		{
			if(Slot.SegIdx == s)
			{
				pSlot = &Slot;
				break;
			}
		}
		if(!pSlot)
		{
			pSlot = &Search.m_SegCache[Search.m_SegCacheClock++ % 2];
			std::vector<uint8_t> vRaw;
			vRaw.resize(Seg.RawSize);
			if(LZ4_decompress_safe((const char *)Seg.Data.data(), (char *)vRaw.data(),
				(int)Seg.Data.size(), (int)Seg.RawSize) < 0)
				return DefaultNode;
			if(!PfNodeDeserializeAll(vRaw.data(), vRaw.size(), Seg.NodeCount, pSlot->Nodes))
				return DefaultNode;
			pSlot->SegIdx = s;
		}
		return pSlot->Nodes[Idx - Seg.BaseIdx];
	}
	return DefaultNode;
}

CBotNet::AStarNode CBotNet::PfNodeGet(int Idx) { return PfNodeGet(m_PfSearch, Idx); }

// Compress the active tail into a new segment. Called on the worker thread
// when the tail reaches PF_NODE_SEG_SIZE. Serialization runs outside any
// lock (nodes are immutable and readers hold the corresponding data mutex);
// publishing the segment takes Search.m_SegMutex, freeing the tail DataMutex.
void CBotNet::PfCompactNodeSegment(PfAStarSearchState &Search, std::mutex &DataMutex)
{
	if(Search.m_Nodes.empty())
		return;
	const int Count = (int)Search.m_Nodes.size();
	std::vector<uint8_t> vRaw;
	vRaw.reserve(Search.m_Nodes.size() * sizeof(KxPfNodeSer) + 64);
	for(const AStarNode &Node : Search.m_Nodes)
		PfNodeSerialize(vRaw, Node);
	std::vector<uint8_t> vComp;
	vComp.resize(LZ4_compressBound((int)vRaw.size()));
	const int CompSize = LZ4_compress_default((const char *)vRaw.data(), (char *)vComp.data(),
		(int)vRaw.size(), (int)vComp.size());
	if(CompSize <= 0)
		return; // keep the tail active and retry on the next trigger
	vComp.resize((size_t)CompSize);
	KxPfNodeSeg Seg;
	Seg.BaseIdx = Search.m_SegTotal;
	Seg.NodeCount = Count;
	Seg.RawSize = vRaw.size();
	Seg.Data = std::move(vComp);
	const float RawMB = (float)Seg.RawSize / 1048576.0f;
	const float CompMB = (float)Seg.Data.size() / 1048576.0f;
	{
		std::lock_guard<std::mutex> SegLock(Search.m_SegMutex);
		Search.m_Segs.push_back(std::move(Seg));
		Search.m_SegTotal += Count;
	}
	// The serialized deep copy owns everything now; free the live tail.
	{
		std::lock_guard<std::mutex> DataLock(DataMutex);
		Search.m_Nodes.clear();
	}
	dbg_msg("pathfinder", "node compaction: %d nodes, %.1f MB -> %.1f MB (%d segments)",
		Count, RawMB, CompMB, (int)Search.m_Segs.size());
}

void CBotNet::PfCompactNodeSegment(PfAStarSearchState &Search) { PfCompactNodeSegment(Search, m_PfDataMutex); }

void CBotNet::PfCompactNodeSegment() { PfCompactNodeSegment(m_PfSearch); }

void CBotNet::PfNodeStoreReset(PfAStarSearchState &Search)
{
	{
		std::lock_guard<std::mutex> SegLock(Search.m_SegMutex);
		Search.m_Segs.clear();
		Search.m_Segs.shrink_to_fit();
		Search.m_SegTotal = 0;
		Search.m_SegCacheClock = 0;
		for(auto &Slot : Search.m_SegCache)
		{
			Slot.SegIdx = -1;
			Slot.Nodes.clear();
			Slot.Nodes.shrink_to_fit();
		}
	}
	std::vector<AStarNode>().swap(Search.m_Nodes);
	Search.m_HookCells.clear();
	Search.m_HookCellOrder.clear();
	Search.m_HookCellOrderHead = 0;
	Search.m_Open.clear();
	Search.m_BeamReserve.clear();
	Search.m_BestG.Clear();
	Search.m_Greedy = false;
	Search.m_GreedyTried = false;
	Search.m_OpenBackup.clear();
	Search.m_GreedyG.Clear();
}

void CBotNet::PfNodeStoreReset() { PfNodeStoreReset(m_PfSearch); }

int PfEffortHookAngles()
{
	return (g_Config.m_KxPfEffort >= 2) ? 32 : 24;
}

static int PfEffortIndex()
{
	return g_Config.m_KxPfEffort < 0 ? 0 : (g_Config.m_KxPfEffort > 5 ? 5 : g_Config.m_KxPfEffort);
}

int PfEffortAStarWeight()
{
	if(g_Config.m_KxPfEffort == 6)
	{
		int v = g_Config.m_KxPfAStarWeight;
		return v < 100 ? 100 : (v > 2000 ? 2000 : v);
	}
	static const int s_aWeights[] = {200, 150, 130, 120, 110, 100};
	return s_aWeights[PfEffortIndex()];
}

bool PfEffortScoreDist() { return true; }
bool PfEffortScoreFlow() { return true; }
bool PfEffortFreezeSupport() { return g_Config.m_KxPfEffort == 6 ? g_Config.m_KxPfFreezeSupport != 0 : false; }
bool PfEffortFineDeath() { return true; }

static vec2 PfNearestFinishPos(const std::vector<vec2> &vFinishes, const vec2 &pos)
{
	vec2 best = vFinishes[0];
	float bestDist = 1e18f;
	for(const vec2 &fp : vFinishes)
	{
		float d = distance(fp, pos);
		if(d < bestDist)
		{
			bestDist = d;
			best = fp;
		}
	}
	return best;
}

// Goal test against ANY active finish tile — a candidate may legitimately
// reach a different finish than the one nearest to the run start.
static bool PfIsAtFinishPos(const std::vector<vec2> &vFinishes, const vec2 &pos)
{
	for(const vec2 &fp : vFinishes)
	{
		int tx = (int)floorf(fp.x / 32.0f);
		int ty = (int)floorf(fp.y / 32.0f);
		if(round_to_int(pos.x / 32.0f) == tx && round_to_int(pos.y / 32.0f) == ty)
			return true;
	}
	return false;
}

static bool PfAStarContextAtGoal(const CBotNet::PfAStarRunContext &Context, const vec2 &Pos)
{
	if(Context.ExactGoal)
		return distance(Pos, Context.ExactGoalPos) <= 1.0f;
	if(Context.TargetValid)
		return distance(Pos, Context.TargetPoint) <= Context.GoalRadius;
	if(Context.WholeFinishTile && Context.pGoalTiles)
	{
		const int X = (int)floorf(Pos.x / 32.0f);
		const int Y = (int)floorf(Pos.y / 32.0f);
		for(const vec2 &Finish : *Context.pGoalTiles)
		{
			if(X == (int)floorf(Finish.x / 32.0f) && Y == (int)floorf(Finish.y / 32.0f))
				return true;
		}
		return false;
	}
	return Context.pGoalTiles && PfIsAtFinishPos(*Context.pGoalTiles, Pos);
}

static vec2 PfAStarContextGoalPos(const CBotNet::PfAStarRunContext &Context, const vec2 &Pos)
{
	if(Context.ExactGoal)
		return Context.ExactGoalPos;
	if(Context.TargetValid)
		return Context.TargetPoint;
	if(!Context.pGoalTiles || Context.pGoalTiles->empty())
		return Pos;
	return PfNearestFinishPos(*Context.pGoalTiles, Pos);
}

static float PfAStarContextHeuristic(const CBotNet::PfAStarRunContext &Context, const vec2 &Pos)
{
	if(Context.TargetValid)
		return std::max(distance(Pos, Context.TargetPoint) - Context.GoalRadius, 0.0f) / 16.0f;
	if(Context.pFlowField && Context.MapWidth > 0 && Context.MapHeight > 0)
	{
		const int Tx = pf_clamp((int)(Pos.x / 32.0f), 0, Context.MapWidth - 1);
		const int Ty = pf_clamp((int)(Pos.y / 32.0f), 0, Context.MapHeight - 1);
		const float Field = Context.pFlowField[Ty * Context.MapWidth + Tx];
		if(Field < 1e17f)
			return Field * 2.0f;
	}
	return distance(Pos, PfAStarContextGoalPos(Context, Pos)) / 16.0f;
}

static float PfAStarContextPriority(const CBotNet::PfAStarRunContext &Context, const CBotNet::AStarNode &Node, float Weight)
{
	const float F = Node.G + Weight * Node.H;
	if(!Context.pGridPathDistance || Node.H <= 0.0f)
		return F;

	// MFF A* Grid (Sosvald & Gemrot): favor the coarse path without pruning
	// departures from it. Keep G as simulated ticks and H as goal progress.
	const int X = pf_clamp((int)(Node.Core.Pos.x / 32.0f), 0, Context.MapWidth - 1);
	const int Y = pf_clamp((int)(Node.Core.Pos.y / 32.0f), 0, Context.MapHeight - 1);
	const int Excess = Context.pGridPathDistance[Y * Context.MapWidth + X] - CBotNet::PfAStarRunContext::GRID_PATH_TOLERANCE;
	return Excess > 0 ? F + 5.0f + 5.0f * Excess : F;
}

static int PfAStarContextBeamWidth(const CBotNet::PfAStarRunContext &Context)
{
	if(Context.Effort == 6)
		return pf_clamp(Context.BeamWidth, 8, 4096);
	static const int s_aWidths[] = {2048, 2048, 4096, 4096, 4096, 4096};
	return s_aWidths[pf_clamp(Context.Effort, 0, 5)];
}

static int PfAStarContextWeight(const CBotNet::PfAStarRunContext &Context)
{
	if(Context.Effort == 6)
		return pf_clamp(Context.Weight, 100, 2000);
	static const int s_aWeights[] = {200, 150, 130, 120, 110, 100};
	return s_aWeights[pf_clamp(Context.Effort, 0, 5)];
}

// v6.18: TAS dummy preparation needs a unit-exact start position, not just a
// finish tile. These two wrappers keep the normal Pathfinder behaviour intact
// and only switch to the exact goal while m_PfUseExactGoal is set.
bool CBotNet::PfAtGoal(const vec2 &Pos) const
{
	if(m_PfUseExactGoal)
		return distance(Pos, m_PfExactGoal) <= 1.0f;
	return PfIsAtFinishPos(PfActiveFinishTiles(), Pos);
}

vec2 CBotNet::PfGoalPos(const std::vector<vec2> &vFinishes, const vec2 &Pos) const
{
	return m_PfUseExactGoal ? m_PfExactGoal : PfNearestFinishPos(vFinishes, Pos);
}

float CBotNet::PfAStarHeuristic(const vec2 &pos, const vec2 &endPos)
{
	// Wall-aware flow-field distance (tiles × ~2 ticks) when available,
	// otherwise straight-line air distance. The fallback keeps the search
	// directed even where the grid BFS cannot reach the position (jump gaps,
	// regions sealed by forbidden zones) instead of degenerating into blind
	// Dijkstra that burns the whole node budget.
	if(m_PfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
	{
		int tx = pf_clamp((int)(pos.x / 32.0f), 0, m_MapWidth - 1);
		int ty = pf_clamp((int)(pos.y / 32.0f), 0, m_MapHeight - 1);
		float fd = m_PfFlowField[ty * m_MapWidth + tx];
		if(fd < 1e17f)
			return fd * 2.0f;
	}
	return distance(pos, endPos) / 16.0f;
}

// Clone the base world and strip everything except the local character:
// other entities and players must not influence the simulation.
static void PfAStarSetupWorld(CGameWorld *pWorld, CGameWorld *pSrc, int LocalID)
{
	pWorld->CopyWorld(pSrc);
	for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; Type++)
	{
		if(Type == CGameWorld::ENTTYPE_CHARACTER)
			continue;
		std::vector<CEntity *> vRemove;
		for(CEntity *pEnt = pWorld->FindLast(Type); pEnt; pEnt = pEnt->TypePrev())
			vRemove.push_back(pEnt);
		// The copies are throwaway: delete them (the dtor unlinks from the
		// world), a bare RemoveEntity would orphan them and leak the snapshot.
		for(CEntity *pEnt : vRemove)
			delete pEnt;
	}
	for(int i = 0; i < MAX_CLIENTS; i++)
	{
		if(i == LocalID)
			continue;
		if(CCharacter *pChar = pWorld->GetCharacterById(i))
			delete pChar;
	}
}

static CCharacter *PfSimWorldBot(CGameWorld *pSimWorld, CGameWorld *pBaseWorld, int LocalID)
{
	if(CCharacter *pBot = pSimWorld->GetCharacterById(LocalID))
		return pBot;
	CCharacter *pBase = pBaseWorld->GetCharacterById(LocalID);
	if(!pBase)
		return nullptr;
	if(CCharacter *pDead = (CCharacter *)pSimWorld->FindFirst(CGameWorld::ENTTYPE_CHARACTER))
		delete pDead;
	CCharacter *pCopy = new CCharacter(*pBase);
	pCopy->m_pParent = pBase;
	pBase->m_pChild = pCopy;
	pSimWorld->InsertEntity(pCopy);
	return pCopy;
}

static int PfBuildTickCandidates(const CBotNet::PfAState &core, CCollision *pColl, float hookLength, const PfHookTargets *pTargets,
	CNetObj_PlayerInput aOut[128], int aCodes[128])
{
	int n = 0;
	static const int aDirs[] = {-1, 0, 1};
	auto add = [&](int dir, int jump, int hook, int tx, int ty) {
		if(n >= 128)
			return;
		if(aCodes)
			aCodes[n] = (2 + dir) | (jump << 2) | (hook << 3);
		CNetObj_PlayerInput &in = aOut[n];
		mem_zero(&in, sizeof(in));
		in.m_Direction = dir;
		in.m_Jump = jump;
		in.m_Hook = hook;
		in.m_TargetX = tx;
		in.m_TargetY = ty;
		n++;
	};
	for(int d = 0; d < 3; d++)
	{
		for(int j = 0; j < 2; j++)
			add(aDirs[d], j, 0, aDirs[d] * 256, -256);
	}
	const bool hookIdle = (core.HookState == HOOK_IDLE);
	const bool hookActive = (core.HookState == HOOK_FLYING || core.HookState == HOOK_GRABBED);
	if(hookActive)
	{
		int tx = (int)(core.HookPos.x - core.Pos.x);
		int ty = (int)(core.HookPos.y - core.Pos.y);
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				add(aDirs[d], j, 1, tx, ty);
		}
	}
	// Dynamic hook targets: aim at the cached segment hit coordinates, not
	// at a fan angle. A segment contributes candidates only while its ray
	// still lands on the same tile (validated by the caller's cache pass).
	if(hookIdle && pTargets)
	{
		for(int s = 0; s < 36; s++)
		{
			const PfHookTarget &t = pTargets->aSeg[s];
			if(!t.Valid)
				continue;
			const vec2 Aim = t.AimPos - core.Pos;
			const float d2 = Aim.x * Aim.x + Aim.y * Aim.y;
			if(d2 < 24.0f * 24.0f || d2 > hookLength * hookLength)
				continue;
			for(int d = 0; d < 3; d++)
				add(aDirs[d], 0, 2, (int)Aim.x, (int)Aim.y);
		}
	}
	return n;
}

// Per-cell dynamic hook target cache (built on the first node in a 64px
// cell, then re-validated segment by segment on every use: a live target
// must still land on its stored tile; dead or empty segments are re-scanned
// with 3 probes, empty ones only after the cache origin moved 8px+ so a
// stationary node does not burn 36 raycasts per expansion into the sky).
const PfHookTargets *CBotNet::PfAStarHookTargetsFor(PfAStarSearchState &Search, const PfAState &core, CCollision *pColl, float hookLength)
{
	if(!pColl)
		return nullptr;
	const int CellX = (int)floorf(core.Pos.x / 64.0f);
	const int CellY = (int)floorf(core.Pos.y / 64.0f);
	const uint64_t Key = ((uint64_t)(uint32_t)CellX << 32) | (uint32_t)(uint32_t)CellY;
	auto it = Search.m_HookCells.find(Key);
	if(it == Search.m_HookCells.end())
	{
		constexpr size_t MAX_HOOK_CELLS = 2048;
		if(Search.m_HookCellOrder.size() - Search.m_HookCellOrderHead >= MAX_HOOK_CELLS)
		{
			Search.m_HookCells.erase(Search.m_HookCellOrder[Search.m_HookCellOrderHead]);
			Search.m_HookCellOrderHead++;
		}
		PfHookCell Cell;
		PfBuildHookTargets(pColl, core.Pos, hookLength, Cell.Targets);
		Search.m_HookCells[Key] = Cell;
		Search.m_HookCellOrder.push_back(Key);
		it = Search.m_HookCells.find(Key);
	}
	PfHookTargets &T = it->second.Targets;
	const bool RescanEmpty = distance(T.Origin, core.Pos) > 8.0f;
	for(int s = 0; s < 36; s++)
	{
		if(T.aSeg[s].Valid)
		{
			if(!PfHookTargetAlive(pColl, core.Pos, hookLength, T.aSeg[s]))
				PfRescanHookSeg(pColl, core.Pos, hookLength, s, T.aSeg[s]);
		}
		else if(RescanEmpty)
			PfRescanHookSeg(pColl, core.Pos, hookLength, s, T.aSeg[s]);
	}
	T.Origin = core.Pos;
	T.HookLength = hookLength;
	T.Built = true;
	return &T;
}

CBotNet::PfAStarRunContext CBotNet::PfMakeAStarRunContext()
{
	PfAStarRunContext Context;
	Context.pSearch = &m_PfSearch;
	Context.pBaseWorld = m_PfBaseWorld;
	Context.pSimWorld = m_PfSimWorld;
	Context.ppSimWorld = &m_PfSimWorld;
	Context.LocalID = m_PfLocalID;
	Context.RootCore.Pos = m_PfCurPos;
	Context.RootCore.Vel = m_PfCurVel;
	Context.RootCore.HookState = m_PfCurHookState;
	Context.RootCore.HookPos = m_PfCurHookPos;
	Context.RootCore.HookDir = m_PfCurHookDir;
	Context.RootCore.HookTick = m_PfCurHookTick;
	Context.RootCore.Jumped = m_PfCurJumped;
	if(m_PfBaseWorld)
	{
		if(CCharacter *pChar = m_PfBaseWorld->GetCharacterById(m_PfLocalID))
			Context.RootJumpedTotal = pChar->GetCore().m_JumpedTotal;
	}
	Context.RootFreeze = m_PfCurFreezeTime;
	Context.pGoalTiles = &PfActiveFinishTiles();
	Context.pFlowField = m_PfFlowField;
	Context.pForbiddenGrid = m_pForbiddenGrid;
	Context.pCustomFinishGrid = PfCustomFinishSimGrid();
	Context.MapWidth = m_MapWidth;
	Context.MapHeight = m_MapHeight;
	Context.ExactGoal = m_PfUseExactGoal;
	Context.ExactGoalPos = m_PfExactGoal;
	Context.Algorithm = 0;
	Context.Effort = g_Config.m_KxPfEffort;
	Context.Weight = g_Config.m_KxPfAStarWeight;
	Context.NodeBudget = g_Config.m_KxPfAStarNodeBudget;
	Context.HookAngles = PfEffortHookAngles();
	Context.FreezeSupport = PfEffortFreezeSupport() ? 1 : 0;
	Context.FastSim = g_Config.m_KxPfFastSim;
	Context.ChunkSize = m_PfUseExactGoal ? 8 : 1;
	Context.PolishPasses = m_PfUseExactGoal ? 2 : 0;
	Context.Threads = m_PfUseExactGoal ? 0 : PfEffectiveThreads(g_Config.m_KxPfThreads);
	Context.Performance = pf_clamp(g_Config.m_KxPfPerf, 1, 100);
	Context.GoalIdx = m_PfAGoalIdx;
	Context.pExpandCount = &m_PfAExpandCount;
	Context.pBestH = &m_PfABestH;
	Context.pRootH = &m_PfAHRoot;
	Context.pDataMutex = &m_PfDataMutex;
	Context.pCancel = &m_PfThreadCancel;
	Context.LegacyPreview = true;
	Context.SimStartTick = !m_PfUseExactGoal && m_PfBaseWorld ? m_PfBaseWorld->GameTick() : m_PfSimStartTick;
	return Context;
}

bool CBotNet::PfAStarInit()
{
	PfAStarRunContext Context = PfMakeAStarRunContext();
	const bool Success = PfAStarInit(Context);
	m_PfAGoalIdx = Context.GoalIdx;
	m_PfSimStartTick = Context.SimStartTick;
	if(Success)
	{
		m_PfARefined = false;
		m_PfARefinedInputs.clear();
		m_PfARefinedPath.clear();
		m_PfARefinedSegs.clear();
	}
	return Success;
}

bool CBotNet::PfAStarInit(PfAStarRunContext &Context)
{
	if(!Context.pBaseWorld)
		return false;
	if(!Context.pSearch || (!Context.ppSimWorld && !Context.ppOwnedSimWorld) ||
		!Context.pExpandCount || !Context.pBestH || !Context.pRootH ||
		!Context.pDataMutex || !Context.pGoalTiles)
		return false;
	int LocalID = Context.LocalID;
	if(LocalID < 0)
		return false;
	if(!Context.pBaseWorld->GetCharacterById(LocalID))
		return false;
	const std::vector<vec2> &vFinishes = *Context.pGoalTiles;
	if(vFinishes.empty() && !Context.TargetValid && !Context.ExactGoal)
		return false;

	if(Context.ppOwnedSimWorld)
	{
		Context.ppOwnedSimWorld->reset(new CGameWorld());
		Context.pSimWorld = Context.ppOwnedSimWorld->get();
	}
	else
	{
		delete *Context.ppSimWorld;
		*Context.ppSimWorld = new CGameWorld();
		Context.pSimWorld = *Context.ppSimWorld;
	}
	PfAStarSetupWorld(Context.pSimWorld, Context.pBaseWorld, LocalID);
	if(!Context.pSimWorld->Collision())
	{
		if(Context.ppOwnedSimWorld)
		{
			Context.ppOwnedSimWorld->reset();
			Context.pSimWorld = nullptr;
		}
		else
		{
			delete *Context.ppSimWorld;
			*Context.ppSimWorld = nullptr;
			Context.pSimWorld = nullptr;
		}
		return false;
	}
	if(!Context.ppOwnedSimWorld)
		Context.SimStartTick = Context.pSimWorld->GameTick();

	PfNodeStoreReset(*Context.pSearch);
	Context.pSearch->m_Nodes.reserve(4096);
	Context.pSearch->m_Open.reserve(4096);
	Context.pSearch->m_BeamReserve.reserve(4096);
	Context.pSearch->m_BestG.Reserve(1 << 14);
	Context.pSearch->m_Greedy = false;
	Context.pSearch->m_GreedyTried = false;
	Context.pSearch->m_OpenBackup.clear();
	Context.pSearch->m_GreedyG.Clear();
	Context.GoalIdx = -1;
	*Context.pExpandCount = 0;

	float W = PfAStarContextWeight(Context) / 100.0f;
if(W < 1.0f)
	W = 1.0f;
if(W > 20.0f)
	W = 20.0f;

	AStarNode root;
	root.Core.Pos = Context.RootCore.Pos;
	root.Core.Vel = Context.RootCore.Vel;
	root.Core.HookState = Context.RootCore.HookState;
	root.Core.HookPos = Context.RootCore.HookPos;
	root.Core.HookDir = Context.RootCore.HookDir;
	root.Core.HookTick = Context.RootCore.HookTick;
	root.Core.Jumped = Context.RootCore.Jumped;
	root.Core.JumpedTotal = Context.RootJumpedTotal;
	root.FreezeTime = Context.RootFreeze;
	CCollision *pColl = Context.pBaseWorld->Collision();
	root.Grounded = pColl ? pColl->IsOnGround(root.Core.Pos, CCharacterCore::PhysicalSize()) : false;
	root.G = 0.0f;
	root.H = PfAStarContextHeuristic(Context, root.Core.Pos);
	*Context.pRootH = root.H;
	Context.pBestH->store(root.H, std::memory_order_relaxed);
	root.F = PfAStarContextPriority(Context, root, W);
	root.ParentIdx = -1;
	root.PrimIdx = -1;
	root.PrimTicks = 0;
	root.TickOffset = 0;
	const float RootF = root.F;
	const float RootH = root.H;
	dbg_msg("pathfinder", "A* start: pos=(%.0f,%.0f) finishes=%d h=%.1f",
		root.Core.Pos.x, root.Core.Pos.y, (int)vFinishes.size(), RootH);
	Context.pSearch->m_BestG.Set(PfAStarKey(root.Core, root.FreezeTime, root.Grounded), 0.0f);
	{
		std::lock_guard<std::mutex> lock(*Context.pDataMutex);
		const int RootIdx = PfNodeAppend(*Context.pSearch, std::move(root));
		Context.pSearch->m_Open.push_back({RootIdx, RootF, RootH});
	}

	if(PfAStarContextAtGoal(Context, root.Core.Pos))
		Context.GoalIdx = 0;
	return true;
}

int CBotNet::PfAStarStep(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pSimWorld || !Context.pBaseWorld ||
		!Context.pGoalTiles || !Context.pExpandCount || !Context.pBestH || !Context.pDataMutex)
		return -1;
	CGameWorld *pSimWorld = Context.pSimWorld;
	if(Context.pSearch->m_Open.empty())
	{
		if(Context.Algorithm == 1 && !Context.pSearch->m_BeamReserve.empty())
		{
			int cap = PfAStarContextBeamWidth(Context) * 4;
			std::sort(Context.pSearch->m_BeamReserve.begin(), Context.pSearch->m_BeamReserve.end(), PfAOpenLess);
			int take = (cap < (int)Context.pSearch->m_BeamReserve.size()) ? cap : (int)Context.pSearch->m_BeamReserve.size();
			std::lock_guard<std::mutex> lock((*Context.pDataMutex));
			for(int i = 0; i < take; i++)
				PfAStarHeapPush(Context.pSearch->m_Open, Context.pSearch->m_BeamReserve[i]);
			Context.pSearch->m_BeamReserve.erase(Context.pSearch->m_BeamReserve.begin(), Context.pSearch->m_BeamReserve.begin() + take);
			return 0;
		}
		dbg_msg("pathfinder", "A* exhausted: open set empty (no route to a finish tile — blocked by walls/forbidden zones?)");
		return -1;
	}

	int maxNodes = pf_clamp(Context.NodeBudget, 1000, 100000000);
	float W = PfAStarContextWeight(Context) / 100.0f;
if(W < 1.0f)
	W = 1.0f;
if(W > 20.0f)
	W = 20.0f;

	if(PfNodeTotal(*Context.pSearch) > maxNodes)
	{
		dbg_msg("pathfinder", "A* aborted: node budget exhausted (%d nodes)", PfNodeTotal(*Context.pSearch));
		return -1;
	}

	++*Context.pExpandCount;
	if(*Context.pExpandCount % 4096 == 0)
		dbg_msg("pathfinder", "A* progress: %d expansions, %d nodes, open=%zu",
			*Context.pExpandCount, PfNodeTotal(*Context.pSearch), Context.pSearch->m_Open.size());

	const std::vector<vec2> &vFinishes = *Context.pGoalTiles;
	if(vFinishes.empty() && !Context.TargetValid && !Context.ExactGoal)
		return -1;

	CBotNet::KxPfOpenEnt curEnt = PfAStarHeapPop(Context.pSearch->m_Open);
	int curIdx = curEnt.Idx;
	AStarNode cur = PfNodeGet(*Context.pSearch, curIdx);

	uint64_t curKey = PfAStarKey(cur.Core, cur.FreezeTime, cur.Grounded);
	const float *pCurG = Context.pSearch->m_Greedy ? Context.pSearch->m_GreedyG.Find(curKey) : Context.pSearch->m_BestG.Find(curKey);
	if(!pCurG || *pCurG < cur.G - 0.001f)
		return 0; // stale — a cheaper path to this state exists

	if(PfAStarContextAtGoal(Context, cur.Core.Pos))
	{
		if(!(Context.FreezeSupport != 0) && cur.FreezeChainTicks > 0)
			return 0;
		if(cur.ForbiddenChainTicks > 0)
			return 0;
		Context.GoalIdx = curIdx;
		return 1;
	}

	int LocalID = Context.LocalID;

	if(!pSimWorld)
		return 0;
	pSimWorld->m_Teams = Context.pBaseWorld->m_Teams;
	pSimWorld->m_Core.m_vSwitchers = Context.pBaseWorld->m_Core.m_vSwitchers;
	pSimWorld->m_PredictedEvents.clear();
	CCollision *pColl = pSimWorld->Collision();
	if(!pColl)
		return 0;

	int RootStartTick = Context.SimStartTick;

	// Shared child push. G is pure simulated ticks — nothing else leaks
	// into the cost. Dedup via BestG with a monotonic G keeps the search
	// loop-free; the open set does all the pruning.
	std::vector<AStarNode> vPending;
	auto fnPushChild = [&](const PfAState &endCore, int endFreezeTime,
		const std::vector<CNetObj_PlayerInput> &inputs, const std::vector<vec2> &traj,
		const std::vector<PfHookSeg> &hookSegs, int ticks, int chunkFreezeTicks, int chunkForbiddenTicks, int primIdx,
		int aimX, int aimY) -> bool
	{
		if(!(Context.FreezeSupport != 0) && cur.FreezeChainTicks + chunkFreezeTicks > 0)
			return false;
		if(cur.ForbiddenChainTicks + chunkForbiddenTicks > 0)
			return false;
		vec2 childPos = endCore.Pos;
		bool endGrounded = pColl->IsOnGround(childPos, CCharacterCore::PhysicalSize());
		uint64_t key = PfAStarKey(endCore, endFreezeTime, endGrounded);
		float newG = cur.G + (float)ticks;
		// Greedy walk dedups against its own visited map: plateau-fan states
		// already blocked by the global BestG are allowed again, otherwise
		// the walk would die on the first revisit of the stalled front.
		const float *pOldG = Context.pSearch->m_Greedy ? Context.pSearch->m_GreedyG.Find(key) : Context.pSearch->m_BestG.Find(key);
		if(pOldG && *pOldG <= newG)
			return false;
		if(Context.pSearch->m_Greedy)
			Context.pSearch->m_GreedyG.Set(key, newG);
		else
			Context.pSearch->m_BestG.Set(key, newG);
		AStarNode child;
		child.Core = endCore;
		child.FreezeTime = endFreezeTime;
		child.Grounded = endGrounded;
		child.G = newG;
		child.H = PfAStarContextHeuristic(Context, childPos);
		if(child.H < Context.pBestH->load(std::memory_order_relaxed))
			Context.pBestH->store(child.H, std::memory_order_relaxed);
		child.F = PfAStarContextPriority(Context, child, W);
		child.ParentIdx = curIdx;
		child.PrimIdx = primIdx;
		child.PrimTicks = ticks;
		child.TickOffset = cur.TickOffset + ticks;
		child.AimX = aimX;
		child.AimY = aimY;
		child.FreezeChainTicks = cur.FreezeChainTicks + chunkFreezeTicks;
		child.ForbiddenChainTicks = cur.ForbiddenChainTicks + chunkForbiddenTicks;
		child.Traj = traj;
		child.HookSegs = hookSegs;
		child.Inputs = inputs;
		vPending.push_back(std::move(child));
		return true;
	};
	// Context.pSearch->m_Nodes is appended by the worker and read by the renderer —
	// guard the mutation so a concurrent render snapshot never sees a
	// reallocation mid-read.
	auto fnFlushPending = [&]() {
		if(vPending.empty())
			return;
		std::lock_guard<std::mutex> lock((*Context.pDataMutex));
		for(AStarNode &pending : vPending)
		{
			const float PendingF = pending.F;
			const float PendingH = pending.H;
			const int PendingIdx = PfNodeAppend(*Context.pSearch, std::move(pending));
			// Greedy walk pushes F = H: the heap then pops pure best-first by
			// distance to the finish — the walk follows its best branch and
			// never rolls back to an older one.
			PfAStarHeapPush(Context.pSearch->m_Open, {PendingIdx, Context.pSearch->m_Greedy ? PendingH : PendingF, PendingH});
		}
		vPending.clear();
	};

	// Spawn (or re-spawn after a death) the sim bot at the given state.
	auto fnSpawnBot = [&](const PfAState &core, const vec2 &pos, int freezeTime, int tickOffset) -> CCharacter *
	{
		if(!PfSimWorldBot(pSimWorld, Context.pBaseWorld, LocalID))
			return nullptr;
		pSimWorld->m_GameTick = RootStartTick + tickOffset;
		CCharacter *pBot = PfSpawnSimBot(pSimWorld, LocalID, pos, core.Vel,
			core.HookState, core.HookPos, core.HookDir, core.HookTick,
			freezeTime, core.Jumped);
		if(pBot)
		{
			CCharacterCore c = pBot->GetCore();
			c.m_JumpedTotal = core.JumpedTotal;
			pBot->SetCore(c);
		}
		return pBot;
	};

	// ── Frozen node: fast-forward through all freeze ticks as one chunk ──
	if(cur.FreezeTime > 0)
	{
		CCharacter *pBot = fnSpawnBot(cur.Core, cur.Core.Pos, cur.FreezeTime, cur.TickOffset);
		if(!pBot)
			return 0;
		int ft = pBot->m_FreezeTime;
		if(ft <= 0)
			ft = 1;
		std::vector<CNetObj_PlayerInput> emptyInputs;
		emptyInputs.resize(ft);
		for(int t = 0; t < ft; t++)
		{
			mem_zero(&emptyInputs[t], sizeof(CNetObj_PlayerInput));
			emptyInputs[t].m_TargetY = -1; // aim up, avoid (0,0) target
		}
		PfChunkResult res;
		PfSimulateChunk(pSimWorld, LocalID, pBot, emptyInputs, RootStartTick + cur.TickOffset, res,
			Context.pForbiddenGrid, Context.pCustomFinishGrid, false, Context.ExactGoal, Context.ExactGoalPos,
			Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
		if(res.died && !res.reachedFinish)
			return 0;
		PfAState endCore = cur.Core;
		endCore.Pos = res.endPos;
		endCore.Vel = res.endVel;
		endCore.HookState = res.endHookState;
		endCore.HookPos = res.endHookPos;
		endCore.HookDir = res.endHookDir;
		endCore.HookTick = res.endHookTick;
		endCore.Jumped = res.endJumped;
		endCore.JumpedTotal = res.endJumpedTotal;
		const int Ticks = res.ticksSimulated;
		if(Ticks > 0)
			res.inputs.resize(Ticks);
		if(Ticks > 0)
			fnPushChild(endCore, res.endFreezeTime, res.inputs, res.traj, res.hookSegs, Ticks,
				ft, res.forbiddenTicks, 0, 0, 0);
		fnFlushPending();
		return 0;
	}

		float hookLength = 380.0f;
		if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
		{
			float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
			if(hl > 1.0f && hl < 10000.0f)
				hookLength = hl;
		}

		// Dynamic hook targets for this node (36 segments over 360°, cached per
		// 64px cell and re-validated against the stored tile from this position).
		const PfHookTargets *pHookTargets = nullptr;
		if(cur.Core.HookState == HOOK_IDLE)
			pHookTargets = PfAStarHookTargetsFor(*Context.pSearch, cur.Core, pColl, hookLength);

		bool hookIdle = (cur.Core.HookState == HOOK_IDLE);
		bool hookActive = (cur.Core.HookState == HOOK_FLYING || cur.Core.HookState == HOOK_GRABBED);

		// Per-tick systematic expansion: build EVERY valid single-tick input for
		// this state, simulate each one tick and push each surviving end state.
		// No candidate scoring, no beam width — the A* open set + BestG dedup
		// decide which branches survive, so G stays pure time and the first
		// finish reached is the fastest path the search can express.
		static const int aDirs[] = {-1, 0, 1};
		CNetObj_PlayerInput aCands[128];
		int aCandCodes[128];
		int nCands = 0;
		auto fnAddCand = [&](int dirIdx, int jump, int mode, vec2 aim) {
			if(nCands >= 128)
				return;
			mem_zero(&aCands[nCands], sizeof(CNetObj_PlayerInput));
			aCands[nCands].m_Direction = aDirs[dirIdx];
			aCands[nCands].m_Jump = jump;
			aCands[nCands].m_Hook = (mode != 0) ? 1 : 0;
			aCands[nCands].m_TargetX = (int)aim.x;
			aCands[nCands].m_TargetY = (int)aim.y;
			aCandCodes[nCands] = (1 + dirIdx) | (jump << 2) | (mode << 3);
			nCands++;
		};
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				fnAddCand(d, j, 0, vec2((float)aDirs[d] * 256.0f, -256.0f));
		}
		if(hookActive)
		{
			vec2 aimRel = cur.Core.HookPos - cur.Core.Pos;
			for(int d = 0; d < 3; d++)
			{
				for(int j = 0; j < 2; j++)
					fnAddCand(d, j, 1, aimRel);
			}
		}
		if(hookIdle && pHookTargets)
		{
			for(int s = 0; s < 36; s++)
			{
				const PfHookTarget &t = pHookTargets->aSeg[s];
				if(!t.Valid)
					continue;
				vec2 aim = t.AimPos - cur.Core.Pos;
				float d2 = aim.x * aim.x + aim.y * aim.y;
				if(d2 < 24.0f * 24.0f || d2 > hookLength * hookLength)
					continue;
				for(int d = 0; d < 3; d++)
					fnAddCand(d, 0, 2, aim);
			}
		}

		// Fast Sim (v6.15): one shared chunk result + one reusable input buffer
		// across all candidates — no per-candidate heap traffic — and the light
		// simulation path skips recording the trajectory/inputs/hook segs the
		// expansion never reads. Event-chunked rollout: each candidate holds its
		// input up to Context.ChunkSize ticks but the chunk is cut short at every
		// decision point (PfSimulateHold), so coarse search keeps the per-tick
		// decision granularity. G stays pure simulated ticks.
		const bool FastSim = Context.FastSim != 0;
		const int Chunk = pf_max(1, Context.ChunkSize);
		PfChunkResult res;
		const std::vector<CNetObj_PlayerInput> emptyInputs;
		const std::vector<vec2> emptyTraj;
		const std::vector<PfHookSeg> emptySegs;
		for(int ci = 0; ci < nCands; ci++)
		{
			if(Context.pRebuildPending && (ci & 15) == 0 && Context.pRebuildPending->load(std::memory_order_relaxed))
				return 0;
			CCharacter *pBot = fnSpawnBot(cur.Core, cur.Core.Pos, cur.FreezeTime, cur.TickOffset);
			if(!pBot)
				continue;
			PfSimulateHold(pSimWorld, LocalID, pBot, aCands[ci],
				RootStartTick + cur.TickOffset, Chunk, res,
				Context.pForbiddenGrid, Context.pCustomFinishGrid, FastSim, Context.ExactGoal, Context.ExactGoalPos,
				Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
			if(res.died && !res.reachedFinish)
				continue;
			const PfChunkResult &Result = res;
			PfAState endCore = cur.Core;
			PfSeqApplyEnd(endCore, Result);
			// Chunk edges (more than 1 tick) carry their per-tick trajectory +
			// hook segments so the renderer draws the real arc (old chunk
			// rendering scheme); 1-tick edges stay exact chords.
			const bool ChunkEdge = Result.ticksSimulated > 1;
			const std::vector<vec2> &TrajUse = ChunkEdge ? Result.traj : emptyTraj;
			const std::vector<PfHookSeg> &SegsUse = ChunkEdge ? Result.hookSegs : emptySegs;
			fnPushChild(endCore, Result.endFreezeTime, emptyInputs, TrajUse, SegsUse, Result.ticksSimulated, Result.freezeTicks, Result.forbiddenTicks, aCandCodes[ci],
				aCands[ci].m_TargetX, aCands[ci].m_TargetY);
		}
	if(Context.Algorithm == 1)
	{
		int beamK = PfAStarContextBeamWidth(Context);
		if((int)vPending.size() > beamK)
		{
			std::sort(vPending.begin(), vPending.end(), [](const AStarNode &a, const AStarNode &b) { return a.F < b.F; });
			std::lock_guard<std::mutex> lock((*Context.pDataMutex));
			for(int i = beamK; i < (int)vPending.size(); i++)
			{
				const float PendingF = vPending[i].F;
				const float PendingH = vPending[i].H;
				const int PendingIdx = PfNodeAppend(*Context.pSearch, std::move(vPending[i]));
				Context.pSearch->m_BeamReserve.push_back({PendingIdx, PendingF, PendingH});
			}
			vPending.resize(beamK);
		}
	}
	fnFlushPending();
	// v6.15: beam trim with slack. The open set sits at the cap for most of a
	// Beam run, and the old full std::sort of all cap entries ran on EVERY
	// expansion (open pinned at beamWidth*4 = ~230k comparisons per expansion
	// — that alone collapsed the expansion rate near the finish). nth_element
	// partitions in O(n), the kept prefix is re-heapified (reversed comparator
	// — the manual heap functions keep a min-heap), the reserve order is
	// irrelevant (it is sorted on re-seed). The trim now fires once per cap
	// new entries instead of once per expansion.
	if(Context.Algorithm == 1 && (int)Context.pSearch->m_Open.size() > PfAStarContextBeamWidth(Context) * 8)
	{
		const int cap = PfAStarContextBeamWidth(Context) * 4;
		std::lock_guard<std::mutex> lock((*Context.pDataMutex));
		std::nth_element(Context.pSearch->m_Open.begin(), Context.pSearch->m_Open.begin() + cap, Context.pSearch->m_Open.end(), PfAOpenLess);
		Context.pSearch->m_BeamReserve.insert(Context.pSearch->m_BeamReserve.end(), Context.pSearch->m_Open.begin() + cap, Context.pSearch->m_Open.end());
		Context.pSearch->m_Open.resize(cap);
		auto HeapGreater = [](const CBotNet::KxPfOpenEnt &a, const CBotNet::KxPfOpenEnt &b) { return PfAOpenLess(b, a); };
		std::make_heap(Context.pSearch->m_Open.begin(), Context.pSearch->m_Open.end(), HeapGreater);
	}

	return 0;
}


int CBotNet::PfAStarStep()
{
	PfAStarRunContext Context = PfMakeAStarRunContext();
	Context.GoalIdx = m_PfAGoalIdx;
	const int Result = PfAStarStep(Context);
	m_PfAGoalIdx = Context.GoalIdx;
	return Result;
}

const PfHookTargets *CBotNet::PfAStarHookTargetsFor(const PfAState &core, CCollision *pColl, float hookLength)
{
	return PfAStarHookTargetsFor(m_PfSearch, core, pColl, hookLength);
}

// Build the visual path + hook segments along the parent chain (no
// re-simulation): frozen nodes replay their cached per-tick trajectory,
// single-tick nodes derive the parent.Pos → Pos segment and the grab seg.
void CBotNet::PfBuildNodePath(PfAStarSearchState &Search, int targetIdx, std::vector<vec2> &newPath, std::vector<PfHookSeg> &newHookSegs)
{
	newPath.clear();
	newHookSegs.clear();
	if(targetIdx < 0 || targetIdx >= PfNodeTotal(Search))
		return;

	std::vector<int> vPathIdx;
	for(int idx = targetIdx; idx >= 0;)
	{
		AStarNode Node = PfNodeGet(Search, idx);
		vPathIdx.push_back(idx);
		idx = Node.ParentIdx;
	}
	std::reverse(vPathIdx.begin(), vPathIdx.end());

	// Chunk edges carry their stored per-tick trajectory (v6.15, same scheme
	// as the old chunk pathfinder): the renderer replays node.Traj so the
	// drawn path follows the real arc instead of a straight parent→child
	// chord that looked like a gap. 1-tick edges stay exact chords.
	newPath.push_back(PfNodeGet(Search, vPathIdx[0]).Core.Pos);
	for(size_t i = 1; i < vPathIdx.size(); i++)
	{
		const AStarNode node = PfNodeGet(Search, vPathIdx[i]);
		if(!node.Traj.empty())
		{
			for(size_t k = 1; k < node.Traj.size(); k++)
				newPath.push_back(node.Traj[k]);
			for(const auto &seg : node.HookSegs)
				newHookSegs.push_back(seg);
			continue;
		}
		newPath.push_back(node.Core.Pos);
		const AStarNode parent = PfNodeGet(Search, vPathIdx[i - 1]);
		if(node.Core.HookState == HOOK_GRABBED && parent.Core.HookState != HOOK_GRABBED)
			newHookSegs.push_back({node.Core.Pos, node.Core.HookPos});
	}
}

void CBotNet::PfAStarResimulatePath(int targetIdx)
{
	if(targetIdx < 0 || targetIdx >= PfNodeTotal())
		return;
	std::vector<vec2> newPath;
	std::vector<PfHookSeg> newHookSegs;
	PfBuildNodePath(m_PfSearch, targetIdx, newPath, newHookSegs);
	std::lock_guard<std::mutex> lock(m_PfDataMutex);
	m_PfVPath = std::move(newPath);
	m_PfVHookSegs = std::move(newHookSegs);
}

// Live preview while searching: show the path to the open node closest
// to a finish (lowest H). Throttled by the caller.
void CBotNet::PfAStarUpdatePreview()
{
	if(PfNodeTotal() == 0 || m_PfSearch.m_Open.empty())
		return;

	// The open heap stores (idx, F, H) — the scan needs no node reads.
	int bestIdx = -1;
	float bestH = 1e18f;
	for(const KxPfOpenEnt &ent : m_PfSearch.m_Open)
	{
		if(ent.Idx < 0 || ent.Idx >= PfNodeTotal())
			continue;
		if(ent.H < bestH)
		{
			bestH = ent.H;
			bestIdx = ent.Idx;
		}
	}
	if(bestIdx < 0)
		return;

	PfAStarResimulatePath(bestIdx);
}

// Same preview for a caller-supplied search (the RT worker): pick the open
// node closest to a finish and write its parent-chain path into the caller's
// buffer under the caller's mutex. No re-simulation — the node chain already
// carries the per-tick trajectory, exactly like the final reconstruction.
void CBotNet::PfAStarUpdatePreviewFor(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pPreviewPath)
		return;
	PfAStarSearchState &Search = *Context.pSearch;
	if(PfNodeTotal(Search) == 0 || Search.m_Open.empty())
		return;

	int bestIdx = -1;
	float bestH = 1e18f;
	for(const KxPfOpenEnt &ent : Search.m_Open)
	{
		if(ent.Idx < 0 || ent.Idx >= PfNodeTotal(Search))
			continue;
		if(ent.H < bestH)
		{
			bestH = ent.H;
			bestIdx = ent.Idx;
		}
	}
	if(bestIdx < 0)
		return;

	std::vector<vec2> vPath;
	std::vector<PfHookSeg> vSegs;
	PfBuildNodePath(Search, bestIdx, vPath, vSegs);
	if(vPath.empty())
		return;
	if(Context.LivePrefix && Context.pOwner)
	{
		std::vector<CNetObj_PlayerInput> vInputs;
		PfBuildNodeInputs(Search, bestIdx, vInputs);
		Context.pOwner->RtPfPublishLivePrefix(Context, std::move(vInputs));
	}
	if(Context.pPreviewMutex)
	{
		std::lock_guard<std::mutex> Lock(*Context.pPreviewMutex);
		*Context.pPreviewPath = std::move(vPath);
	}
	else
		*Context.pPreviewPath = std::move(vPath);
}

bool CBotNet::RtPfReplayInputs(PfAStarRunContext &Context, const std::vector<CNetObj_PlayerInput> &vInputs, PfChunkResult &Result)
{
	if(vInputs.empty() || PfSearchCancelled(Context))
		return false;
	// Search edges restore only the lattice state and are simulated in a
	// reused world. Playback positions must come from one continuous run
	// with the entire character and world state of this anchor.
	CGameWorld World;
	World.CopyWorldIsolated(Context.pBaseWorld);
	CCharacter *pChar = World.GetCharacterById(Context.LocalID);
	if(!pChar)
		return false;
	const CNetObj_PlayerInput Previous = pChar->GetLatestInput();
	std::vector<CNetObj_PlayerInput> vReplay = vInputs;
	for(auto &Input : vReplay)
	{
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Fire = (Previous.m_Fire + (Previous.m_Fire & 1)) & 0x3f;
		Input.m_NextWeapon = Previous.m_NextWeapon;
		Input.m_PrevWeapon = Previous.m_PrevWeapon;
		Input.m_WantedWeapon = 0;
	}
	PfSimulateChunk(&World, Context.LocalID, pChar, vReplay, Context.SimStartTick, Result,
		Context.pForbiddenGrid, Context.pCustomFinishGrid, false, Context.ExactGoal, Context.ExactGoalPos,
		Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
	if(PfSearchCancelled(Context) || Result.died || Result.forbiddenTicks > 0 ||
		(!Context.FreezeSupport && Result.freezeTicks > 0 && Context.RootFreeze == 0) || Result.traj.size() < 2)
		return false;
	Result.inputs.resize(Result.traj.size() - 1);
	return true;
}

// Replace only the future tail, and only with a replay-checked extension
// of the inputs we already sent.
void CBotNet::RtPfPublishLivePrefix(PfAStarRunContext &Context, std::vector<CNetObj_PlayerInput> vInputs)
{
	if(vInputs.empty())
		return;
	{
		std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
		const int Played = m_RtPfPlayIdx;
		const int End = Context.LiveBufferLimit > 0 ?
			std::min((int)vInputs.size(), Played + Context.LiveBufferLimit) : (int)vInputs.size();
		const int BufferedEnd = m_RtPfOutValid && m_RtPfOutTruncateTo >= 0 ?
			m_RtPfOutTruncateTo + (int)m_RtPfOutInputs.size() : (int)m_RtPfInputs.size();
		if(End <= std::max(Played, BufferedEnd))
			return;
		vInputs.resize(End);
	}
	PfChunkResult Replay;
	if(!RtPfReplayInputs(Context, vInputs, Replay))
		return;
	std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
	if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
		return;
	const int Played = pf_clamp(m_RtPfPlayIdx, 0, (int)m_RtPfInputs.size());
	const int End = (int)Replay.inputs.size();
	if(End <= Played || End <= (int)m_RtPfInputs.size())
		return;
	for(int I = 0; I < Played; ++I)
	{
		const auto &A = m_RtPfInputs[I];
		const auto &B = Replay.inputs[I];
		if(A.m_Direction != B.m_Direction || A.m_Jump != B.m_Jump || A.m_Hook != B.m_Hook ||
			A.m_TargetX != B.m_TargetX || A.m_TargetY != B.m_TargetY)
			return;
	}
	m_RtPfOutInputs.assign(Replay.inputs.begin() + Played, Replay.inputs.end());
	m_RtPfOutPath.assign(Replay.traj.begin() + Played + 1, Replay.traj.end());
	m_RtPfOutSegs.clear();
	for(const PfHookSeg &Seg : Replay.hookSegs)
	{
		for(int I = Played; I < End; ++I)
			if(Replay.traj[I + 1] == Seg.teePos)
			{
				m_RtPfOutSegs.push_back({Seg.teePos, Seg.hookPos, I - Played});
				break;
			}
	}
	m_RtPfOutTruncateTo = Played;
	m_RtPfOutValid = true;
}

// The native kernel has already replayed this package from its immutable root.
// Publish only an extension of the exact inputs consumed by the main thread.
static bool PfNativeSameInput(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
{
	return A.m_Direction == B.m_Direction && A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY &&
	       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
	       A.m_PlayerFlags == B.m_PlayerFlags && A.m_WantedWeapon == B.m_WantedWeapon &&
	       A.m_NextWeapon == B.m_NextWeapon && A.m_PrevWeapon == B.m_PrevWeapon;
}

void CBotNet::RtPfPublishVerifiedPrefix(PfAStarRunContext &Context, const PfChunkResult &Replay)
{
	if(!Context.LivePrefix || PfSearchCancelled(Context) || Replay.inputs.empty() || Replay.died ||
		Replay.freezeTicks != 0 || Replay.forbiddenTicks != 0 || Replay.endFreezeTime != 0 ||
		Replay.inputs.size() > (size_t)std::numeric_limits<int>::max() ||
		Replay.traj.size() != Replay.inputs.size() + 1 || Replay.ticksSimulated != (int)Replay.inputs.size() ||
		Replay.states.size() != Replay.inputs.size() || Replay.freezes.size() != Replay.inputs.size() ||
		Replay.hookTicks.size() != Replay.hookSegs.size() || Replay.traj.front() != Context.RootCore.Pos)
		return;
	std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
	if(PfSearchCancelled(Context) || m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
		m_RtPfRebuildPending.load(std::memory_order_relaxed) ||
		m_RtPfFreshRootRequested.load(std::memory_order_relaxed) || Context.SimStartTick != m_RtPfAnchorTick ||
		m_RtPfInputs.size() > (size_t)std::numeric_limits<int>::max())
		return;
	const int Played = m_RtPfPlayIdx;
	if(Played < 0 || (size_t)Played > m_RtPfInputs.size())
		return;
	const int Keep = m_RtPfReady ?
				 (int)std::min<int64_t>((int64_t)m_RtPfInputs.size(), (int64_t)Played + std::max(0, Context.RtCommitTicks)) :
				 Played;
	if((size_t)Keep > Replay.inputs.size() || (int64_t)Context.SimStartTick + Keep > std::numeric_limits<int>::max() ||
		(!m_RtPfReady && (!m_RtPfAnchorPosted || m_RtPfStartupInputs.size() != (size_t)Played)))
		return;
	const int End = Context.LiveBufferLimit > 0 ?
				(int)std::min<int64_t>((int64_t)Replay.inputs.size(), (int64_t)Played + Context.LiveBufferLimit) :
				(int)Replay.inputs.size();
	int64_t BufferedEnd = (int64_t)m_RtPfInputs.size();
	if(m_RtPfOutValid)
	{
		if(m_RtPfOutTruncateTo < 0 || (size_t)m_RtPfOutTruncateTo > m_RtPfInputs.size() ||
			m_RtPfOutInputs.size() > (size_t)std::numeric_limits<int>::max())
			return;
		BufferedEnd = std::max(BufferedEnd, (int64_t)m_RtPfOutTruncateTo + (int64_t)m_RtPfOutInputs.size());
	}
	if(End <= Keep || End <= BufferedEnd)
		return;
	for(int I = 0; I < Keep; ++I)
		if(!PfNativeSameInput(m_RtPfInputs[I], Replay.inputs[I]) ||
			Replay.states[I].Pos != Replay.traj[(size_t)I + 1] || Replay.freezes[I] != 0)
			return;
	for(int I = Keep; I < End; ++I)
		if(Replay.states[I].Pos != Replay.traj[(size_t)I + 1] || Replay.freezes[I] != 0)
			return;
	std::vector<RtPfHookSeg> Segments;
	int PreviousHookTick = -1;
	for(size_t I = 0; I < Replay.hookSegs.size(); ++I)
	{
		const int Tick = Replay.hookTicks[I];
		const PfHookSeg &Seg = Replay.hookSegs[I];
		if(Tick <= PreviousHookTick || Tick < 0 || (size_t)Tick >= Replay.inputs.size() ||
			Seg.teePos != Replay.states[Tick].Pos || Seg.hookPos != Replay.states[Tick].HookPos ||
			Replay.states[Tick].HookState != HOOK_GRABBED ||
			(Tick > 0 ? Replay.states[Tick - 1].HookState : Context.RootCore.HookState) == HOOK_GRABBED)
			return;
		PreviousHookTick = Tick;
		if(Tick >= Keep && Tick < End)
			Segments.push_back({Seg.teePos, Seg.hookPos, Tick - Keep});
	}
	if(PfSearchCancelled(Context) || m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
		m_RtPfRebuildPending.load(std::memory_order_relaxed) ||
		m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
		return;
	m_RtPfOutInputs.assign(Replay.inputs.begin() + Keep, Replay.inputs.begin() + End);
	m_RtPfOutPath.assign(Replay.traj.begin() + (size_t)Keep + 1, Replay.traj.begin() + (size_t)End + 1);
	m_RtPfOutStates.assign(Replay.states.begin() + Keep, Replay.states.begin() + End);
	m_RtPfOutFreeze.assign(Replay.freezes.begin() + Keep, Replay.freezes.begin() + End);
	m_RtPfOutSegs = std::move(Segments);
	m_RtPfOutTruncateTo = Keep;
	m_RtPfOutRoot = {m_RtPfEpoch, Context.SimStartTick + Keep, Keep,
		Keep > 0 ? Replay.states[Keep - 1] : Context.RootCore,
		Keep > 0 ? Replay.freezes[Keep - 1] : Context.RootFreeze};
	m_RtPfOutValid = true;
}

// Final reconstruction: full input package + trajectory from the root to
// the goal node. Stops the worker first — it is called from the main
// thread after the search result arrives (or from the Stop button).
void CBotNet::PfAStarReconstruct()
{
	PfThreadStop();
	// v6.15: the replay-verified refined package replaces the chunked node chain.
	if(m_PfARefined)
	{
		std::lock_guard<std::mutex> lock(m_PfDataMutex);
		m_PfVPath = m_PfARefinedPath;
		m_PfVHookSegs = m_PfARefinedSegs;
		m_PfFullInputs = m_PfARefinedInputs;
		m_PfFullInputsIdx = 0;
		m_PfCurPos = m_PfARefinedEnd.Pos;
		m_PfCurVel = m_PfARefinedEnd.Vel;
		m_PfCurHookState = m_PfARefinedEnd.HookState;
		m_PfCurHookPos = m_PfARefinedEnd.HookPos;
		m_PfCurHookDir = m_PfARefinedEnd.HookDir;
		m_PfCurHookTick = m_PfARefinedEnd.HookTick;
		m_PfCurJumped = m_PfARefinedEnd.Jumped;
		m_PfCurFreezeTime = m_PfARefinedEndFreeze;
		return;
	}
	// Ordinary routes come only from the new kernel's native-verified package.
	// An incomplete or rejected package must never fall back to the legacy tree.
	if(!m_PfUseExactGoal)
	{
		m_PfAGoalIdx = -1;
		m_PfAPathReady = false;
		m_PfFullInputs.clear();
		std::lock_guard<std::mutex> Lock(m_PfDataMutex);
		m_PfVPath.clear();
		m_PfVHookSegs.clear();
		return;
	}
	if(m_PfAGoalIdx < 0 || m_PfAGoalIdx >= PfNodeTotal())
		return;
	const AStarNode GoalNode = PfNodeGet(m_PfAGoalIdx);
	const bool FreezeSupport = PfEffortFreezeSupport();
	if(!FreezeSupport && GoalNode.FreezeChainTicks > 0)
	{
		dbg_msg("pathfinder", "reconstruction rejected: goal node carries %d freeze ticks", GoalNode.FreezeChainTicks);
		m_PfAGoalIdx = -1;
		return;
	}
	if(GoalNode.ForbiddenChainTicks > 0)
	{
		dbg_msg("pathfinder", "reconstruction rejected: goal node carries %d forbidden ticks", GoalNode.ForbiddenChainTicks);
		m_PfAGoalIdx = -1;
		return;
	}

	PfBuildNodeInputs(m_PfSearch, m_PfAGoalIdx, m_PfFullInputs);
	PfAStarResimulatePath(m_PfAGoalIdx);
	m_PfFullInputsIdx = 0;
	m_PfCurPos = GoalNode.Core.Pos;
	m_PfCurVel = GoalNode.Core.Vel;
	m_PfCurHookState = GoalNode.Core.HookState;
	m_PfCurHookPos = GoalNode.Core.HookPos;
	m_PfCurHookDir = GoalNode.Core.HookDir;
	m_PfCurHookTick = GoalNode.Core.HookTick;
	m_PfCurJumped = GoalNode.Core.Jumped;
	m_PfCurFreezeTime = GoalNode.FreezeTime;
}

void CBotNet::PfBuildNodeInputs(PfAStarSearchState &Search, int GoalIdx, std::vector<CNetObj_PlayerInput> &vInputs)
{
	vInputs.clear();
	if(GoalIdx < 0 || GoalIdx >= PfNodeTotal(Search))
		return;
	std::vector<int> vPathIdx;
	for(int idx = GoalIdx; idx >= 0;)
	{
		AStarNode Node = PfNodeGet(Search, idx);
		vPathIdx.push_back(idx);
		idx = Node.ParentIdx;
	}
	std::reverse(vPathIdx.begin(), vPathIdx.end());

	for(size_t i = 1; i < vPathIdx.size(); i++)
	{
		const AStarNode node = PfNodeGet(Search, vPathIdx[i]);
		if(node.PrimIdx == 0)
		{
			for(size_t k = 0; k < node.Inputs.size(); k++)
				vInputs.push_back(node.Inputs[k]);
			continue;
		}
		const int bits = node.PrimIdx - 1;
		const int dirIdx = bits & 3;
		const int jump = (bits >> 2) & 1;
		const int mode = (bits >> 3) & 3;
		CNetObj_PlayerInput in;
		mem_zero(&in, sizeof(in));
		in.m_Direction = dirIdx - 1;
		in.m_Jump = jump;
		in.m_Hook = (mode != 0) ? 1 : 0;
		if(mode == 0)
		{
			in.m_TargetX = (dirIdx - 1) * 256;
			in.m_TargetY = -256;
		}
		else if(mode == 1)
		{
			const AStarNode parent = PfNodeGet(Search, vPathIdx[i - 1]);
			in.m_TargetX = (int)(parent.Core.HookPos.x - parent.Core.Pos.x);
			in.m_TargetY = (int)(parent.Core.HookPos.y - parent.Core.Pos.y);
		}
		else
		{
			// Hook fire: aim at the exact coordinates the search validated
			// (dynamic hook target hit point), stored on the node itself.
			in.m_TargetX = node.AimX;
			in.m_TargetY = node.AimY;
		}
		// v6.15: chunked rollout — the held input was validated for PrimTicks
		// ticks (1 for per-tick nodes / refined edges).
		const int Repeat = pf_max(1, node.PrimTicks);
		for(int t = 0; t < Repeat; t++)
			vInputs.push_back(in);
	}
}

// =========================================================
// v6.15 windowed per-tick refinement ("polish"). The chunked search finds a
// path fast, then every window (adjacent chunk-edge pair) is re-searched with
// an exact per-tick W=1 A* to the SAME bit-exact end state — a replacement is
// accepted only when strictly fewer ticks are found, and the assembled input
// package is replay-verified from the root before it replaces the chunk
// result (verify failure → the chunk path is kept, refinement discarded).
// =========================================================
bool CBotNet::PfRefStateEq(const PfAState &a, const PfAState &b)
{
	return a.Pos.x == b.Pos.x && a.Pos.y == b.Pos.y &&
		a.Vel.x == b.Vel.x && a.Vel.y == b.Vel.y &&
		a.HookState == b.HookState &&
		a.HookPos.x == b.HookPos.x && a.HookPos.y == b.HookPos.y &&
		a.HookDir.x == b.HookDir.x && a.HookDir.y == b.HookDir.y &&
		a.HookTick == b.HookTick &&
		a.Jumped == b.Jumped && a.JumpedTotal == b.JumpedTotal;
}

int CBotNet::PfRefineWindowSearch(PfAStarRunContext &Context, const PfAState &Start, int StartFreeze, bool StartGrounded, int StartTickOffset,
	const PfAState &Target, int TargetFreeze, bool TargetGrounded, bool ToFinish, int NodeBudget, int64_t &TickBudget,
	std::vector<CNetObj_PlayerInput> &OutInputs, std::vector<PfAState> &OutStates)
{
	OutInputs.clear();
	OutStates.clear();
	CGameWorld *pSimWorld = Context.pSimWorld;
	if(TickBudget <= 0 || NodeBudget <= 0 || !pSimWorld)
		return -1;
	if(Context.pGoalTiles->empty() && !Context.TargetValid && !Context.ExactGoal)
		return -1;
	const int LocalID = Context.LocalID;
	CCollision *pColl = pSimWorld->Collision();
	if(!pColl || !Context.pBaseWorld->GetCharacterById(LocalID))
		return -1;
	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}
	const bool freezeSupport = Context.FreezeSupport != 0;
	const bool FastSim = Context.FastSim != 0;

	std::vector<AStarNode> vNodes;
	std::vector<KxPfOpenEnt> vOpen;
	KxPfGMap BestG;
	vNodes.reserve(1024);
	vOpen.reserve(1024);

	AStarNode root;
	root.Core = Start;
	root.FreezeTime = StartFreeze;
	root.Grounded = StartGrounded;
	root.G = 0.0f;
	root.H = PfAStarContextHeuristic(Context, Start.Pos);
	root.F = root.G + root.H; // W = 1: the window replacement is locally optimal
	root.ParentIdx = -1;
	root.PrimIdx = -1;
	root.PrimTicks = 0;
	root.TickOffset = 0;
	root.AimX = 0;
	root.AimY = 0;
	root.FreezeChainTicks = 0;
	root.ForbiddenChainTicks = 0;
	vNodes.push_back(std::move(root));
	BestG.Set(PfAStarKey(Start, StartFreeze, StartGrounded), 0.0f);
	PfAStarHeapPush(vOpen, {0, vNodes[0].F, vNodes[0].H});

	const uint64_t TargetKey = PfAStarKey(Target, TargetFreeze, TargetGrounded);
	int GoalIdx = -1;

	auto fnSpawn = [&](const PfAState &st, int freezeTime) -> CCharacter * {
		CCharacter *pBot = PfSimWorldBot(pSimWorld, Context.pBaseWorld, LocalID);
		if(!pBot)
			return nullptr;
		pBot = PfSpawnSimBot(pSimWorld, LocalID, st.Pos, st.Vel,
			st.HookState, st.HookPos, st.HookDir, st.HookTick, freezeTime, st.Jumped);
		if(!pBot)
			return nullptr;
		CCharacterCore c = pBot->GetCore();
		c.m_JumpedTotal = st.JumpedTotal;
		pBot->SetCore(c);
		return pBot;
	};

	PfChunkResult res;
	std::vector<CNetObj_PlayerInput> oneInput(1);

	while(!vOpen.empty() && !PfSearchCancelled(Context) &&
		(int)vNodes.size() < NodeBudget && TickBudget > 0)
	{
		const KxPfOpenEnt ent = PfAStarHeapPop(vOpen);
		const int curIdx = ent.Idx;
		AStarNode cur = vNodes[curIdx];
		{
			const float *pG = BestG.Find(PfAStarKey(cur.Core, cur.FreezeTime, cur.Grounded));
			if(!pG || *pG < cur.G - 0.001f)
				continue; // stale
		}

		if(ToFinish)
		{
			if(PfAStarContextAtGoal(Context, cur.Core.Pos) && (freezeSupport || cur.FreezeChainTicks == 0) && cur.ForbiddenChainTicks == 0)
			{
				GoalIdx = curIdx;
				break;
			}
		}
		else if(cur.FreezeTime == TargetFreeze && PfRefStateEq(cur.Core, Target))
		{
			GoalIdx = curIdx;
			break;
		}

		pSimWorld->m_Teams = Context.pBaseWorld->m_Teams;
		pSimWorld->m_Core.m_vSwitchers = Context.pBaseWorld->m_Core.m_vSwitchers;
		pSimWorld->m_PredictedEvents.clear();

		static const int aDirs[] = {-1, 0, 1};
		CNetObj_PlayerInput aCands[128];
		int aCandCodes[128];
		int nCands = 0;
		auto fnAddCand = [&](int dirIdx, int jump, int mode, vec2 aim) {
			if(nCands >= 128)
				return;
			mem_zero(&aCands[nCands], sizeof(CNetObj_PlayerInput));
			aCands[nCands].m_Direction = aDirs[dirIdx];
			aCands[nCands].m_Jump = jump;
			aCands[nCands].m_Hook = (mode != 0) ? 1 : 0;
			aCands[nCands].m_TargetX = (int)aim.x;
			aCands[nCands].m_TargetY = (int)aim.y;
			aCandCodes[nCands] = (1 + dirIdx) | (jump << 2) | (mode << 3);
			nCands++;
		};
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				fnAddCand(d, j, 0, vec2((float)aDirs[d] * 256.0f, -256.0f));
		}
		const bool hookIdle = (cur.Core.HookState == HOOK_IDLE);
		const bool hookActive = (cur.Core.HookState == HOOK_FLYING || cur.Core.HookState == HOOK_GRABBED);
		if(hookActive)
		{
			vec2 aimRel = cur.Core.HookPos - cur.Core.Pos;
			for(int d = 0; d < 3; d++)
			{
				for(int j = 0; j < 2; j++)
					fnAddCand(d, j, 1, aimRel);
			}
		}
		if(hookIdle)
		{
			const PfHookTargets *pHookTargets = PfAStarHookTargetsFor(*Context.pSearch, cur.Core, pColl, hookLength);
			if(pHookTargets)
			{
				for(int s = 0; s < 36; s++)
				{
					const PfHookTarget &t = pHookTargets->aSeg[s];
					if(!t.Valid)
						continue;
					vec2 aim = t.AimPos - cur.Core.Pos;
					float d2 = aim.x * aim.x + aim.y * aim.y;
					if(d2 < 24.0f * 24.0f || d2 > hookLength * hookLength)
						continue;
					for(int d = 0; d < 3; d++)
						fnAddCand(d, 0, 2, aim);
				}
			}
		}

		for(int ci = 0; ci < nCands; ci++)
		{
			CCharacter *pBot = fnSpawn(cur.Core, cur.FreezeTime);
			if(!pBot)
				continue;
			oneInput[0] = aCands[ci];
			PfSimulateChunk(pSimWorld, LocalID, pBot, oneInput,
				Context.SimStartTick + StartTickOffset + cur.TickOffset, res,
				Context.pForbiddenGrid, Context.pCustomFinishGrid, FastSim, Context.ExactGoal, Context.ExactGoalPos,
				Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
			TickBudget -= pf_max(1, res.ticksSimulated);
			if(res.died && !res.reachedFinish)
				continue;
			if(res.forbiddenTicks > 0)
				continue;
			if(res.freezeTicks > 0)
				continue; // conservative: windows never pass through freeze
			PfAState endCore = cur.Core;
			endCore.Pos = res.endPos;
			endCore.Vel = res.endVel;
			endCore.HookState = res.endHookState;
			endCore.HookPos = res.endHookPos;
			endCore.HookDir = res.endHookDir;
			endCore.HookTick = res.endHookTick;
			endCore.Jumped = res.endJumped;
			endCore.JumpedTotal = res.endJumpedTotal;
			const bool endGrounded = pColl->IsOnGround(endCore.Pos, CCharacterCore::PhysicalSize());
			const float newG = cur.G + (float)pf_max(1, res.ticksSimulated);
			const uint64_t key = PfAStarKey(endCore, res.endFreezeTime, endGrounded);
			const float *pOldG = BestG.Find(key);
			if(pOldG && *pOldG <= newG)
				continue;
			BestG.Set(key, newG);
			AStarNode child;
			child.Core = endCore;
			child.FreezeTime = res.endFreezeTime;
			child.Grounded = endGrounded;
			child.G = newG;
			child.H = PfAStarContextHeuristic(Context, endCore.Pos);
			child.F = child.G + child.H;
			child.ParentIdx = curIdx;
			child.PrimIdx = aCandCodes[ci];
			child.PrimTicks = pf_max(1, res.ticksSimulated);
			child.TickOffset = cur.TickOffset + child.PrimTicks;
			child.AimX = aCands[ci].m_TargetX;
			child.AimY = aCands[ci].m_TargetY;
			child.FreezeChainTicks = cur.FreezeChainTicks;
			child.ForbiddenChainTicks = cur.ForbiddenChainTicks;
			child.Traj.clear();
			child.Inputs.clear();
			child.HookSegs.clear();
			vNodes.push_back(std::move(child));
			PfAStarHeapPush(vOpen, {(int)vNodes.size() - 1, vNodes.back().F, vNodes.back().H});
		}
	}

	if(GoalIdx < 0)
		return -1;
	// Reconstruct the window inputs + per-tick states (root → goal).
	std::vector<int> vPath;
	for(int idx = GoalIdx; idx >= 0; idx = vNodes[idx].ParentIdx)
		vPath.push_back(idx);
	std::reverse(vPath.begin(), vPath.end());
	for(size_t k = 1; k < vPath.size(); k++)
	{
		const AStarNode &node = vNodes[vPath[k]];
		const int bits = node.PrimIdx - 1;
		const int dirIdx = bits & 3;
		const int jump = (bits >> 2) & 1;
		const int mode = (bits >> 3) & 3;
		CNetObj_PlayerInput in;
		mem_zero(&in, sizeof(in));
		in.m_Direction = dirIdx - 1;
		in.m_Jump = jump;
		in.m_Hook = (mode != 0) ? 1 : 0;
		in.m_TargetX = node.AimX;
		in.m_TargetY = node.AimY;
		const int Repeat = pf_max(1, node.PrimTicks);
		for(int t = 0; t < Repeat; t++)
		{
			OutInputs.push_back(in);
			OutStates.push_back(node.Core);
		}
	}
	return (int)vNodes[GoalIdx].G;
}

bool CBotNet::PfRefineFoundPath(PfAStarRunContext &Context, PfChunkResult &Result)
{
	if(Context.GoalIdx < 0 || Context.GoalIdx >= PfNodeTotal(*Context.pSearch))
		return false;
	struct RefEnt
	{
		PfAState Core;
		int FreezeTime;
		bool Grounded;
		int Ticks;   // edge ticks from the previous entry
		int PrimIdx; // packed input (+1), 0 = frozen fast-forward, -1 = root
		int AimX, AimY;
		int TickOffset;
	};
	std::vector<RefEnt> vChain;
	{
		for(int idx = Context.GoalIdx; idx >= 0;)
		{
			const AStarNode Node = PfNodeGet(*Context.pSearch, idx);
			RefEnt e;
			e.Core = Node.Core;
			e.FreezeTime = Node.FreezeTime;
			e.Grounded = Node.Grounded;
			e.Ticks = Node.PrimTicks;
			e.PrimIdx = Node.PrimIdx;
			e.AimX = Node.AimX;
			e.AimY = Node.AimY;
			e.TickOffset = 0;
			vChain.push_back(e);
			idx = Node.ParentIdx;
		}
		std::reverse(vChain.begin(), vChain.end());
	}
	if(vChain.empty() || vChain[0].PrimIdx != -1)
		return false;
	for(const RefEnt &e : vChain)
	{
		if(e.PrimIdx == 0)
		{
			// frozen fast-forward edges carry per-tick zero inputs stored on the
			// node — refinement does not touch freeze routes (conservative).
			dbg_msg("pathfinder", "refinement skipped: path passes through freeze");
			return false;
		}
	}

	int64_t TickBudget = 1500000;
	const int Passes = pf_clamp(Context.PolishPasses, 0, 8);
	int SavedTicks = 0;
	for(int pass = 0; pass < Passes && TickBudget > 0; pass++)
	{
		bool Improved = false;
		size_t i = 0;
		while(i + 1 < vChain.size() && TickBudget > 0 && !PfSearchCancelled(Context))
		{
			const size_t j = (i + 2 < vChain.size()) ? i + 2 : vChain.size() - 1;
			if(j <= i + 1)
			{
				i++;
				continue;
			}
			int windowTicks = 0;
			for(size_t k = i + 1; k <= j; k++)
				windowTicks += vChain[k].Ticks;
			if(windowTicks <= 1)
			{
				i++;
				continue;
			}
			std::vector<CNetObj_PlayerInput> vWinInputs;
			std::vector<PfAState> vWinStates;
			const bool ToFinish = (j == vChain.size() - 1);
			const int NodeBudget = pf_clamp(windowTicks * 4000, 20000, 120000);
			const int found = PfRefineWindowSearch(Context, vChain[i].Core, vChain[i].FreezeTime, vChain[i].Grounded, vChain[i].TickOffset,
				vChain[j].Core, vChain[j].FreezeTime, vChain[j].Grounded, ToFinish, NodeBudget, TickBudget,
				vWinInputs, vWinStates);
			if(found >= 0 && found < windowTicks && (int)vWinStates.size() == found)
			{
				std::vector<RefEnt> vNew;
				vNew.reserve(vWinStates.size());
				CCollision *pColl = Context.pSimWorld->Collision();
				for(size_t k = 0; k < vWinStates.size(); k++)
				{
					const CNetObj_PlayerInput &in = vWinInputs[k];
					RefEnt e;
					e.Core = vWinStates[k];
					e.FreezeTime = vChain[j].FreezeTime;
					e.Grounded = pColl ? pColl->IsOnGround(e.Core.Pos, CCharacterCore::PhysicalSize()) : false;
					e.Ticks = 1;
					const int dirIdx = in.m_Direction + 1;
					const int jump = in.m_Jump ? 1 : 0;
					int mode = 0;
					if(in.m_Hook)
					{
						const PfAState &Prev = (k == 0) ? vChain[i].Core : vWinStates[k - 1];
						mode = (Prev.HookState == HOOK_FLYING || Prev.HookState == HOOK_GRABBED) ? 1 : 2;
					}
					e.PrimIdx = 1 + (dirIdx | (jump << 2) | (mode << 3));
					e.AimX = in.m_TargetX;
					e.AimY = in.m_TargetY;
					e.TickOffset = 0;
					vNew.push_back(e);
				}
				vChain.erase(vChain.begin() + (i + 1), vChain.begin() + (j + 1));
				vChain.insert(vChain.begin() + (i + 1), vNew.begin(), vNew.end());
				SavedTicks += windowTicks - found;
				Improved = true;
			}
			i += 1;
		}
		if(!Improved)
			break; // fixpoint: a full pass without a strict improvement
		int Offset = 0;
		for(RefEnt &e : vChain)
		{
			e.TickOffset = Offset;
			Offset += e.Ticks;
		}
	}

	// Assemble + replay-verify the whole refined package.
	std::vector<CNetObj_PlayerInput> vInputs;
	int ChainTicks = 0;
	for(size_t k = 1; k < vChain.size(); k++)
	{
		const RefEnt &e = vChain[k];
		ChainTicks += e.Ticks;
		const int bits = e.PrimIdx - 1;
		const int dirIdx = bits & 3;
		const int jump = (bits >> 2) & 1;
		const int mode = (bits >> 3) & 3;
		CNetObj_PlayerInput in;
		mem_zero(&in, sizeof(in));
		in.m_Direction = dirIdx - 1;
		in.m_Jump = jump;
		in.m_Hook = (mode != 0) ? 1 : 0;
		in.m_TargetX = e.AimX;
		in.m_TargetY = e.AimY;
		const int Repeat = pf_max(1, e.Ticks);
		for(int t = 0; t < Repeat; t++)
			vInputs.push_back(in);
	}
	PfChunkResult res;
	if(PfSearchCancelled(Context) || vInputs.empty() ||
		!PfEvalSequence(Context, vChain[0].Core, vChain[0].FreezeTime, 0, vInputs, res, false) || !res.reachedFinish)
	{
		dbg_msg("pathfinder", "refinement discarded: replay verification failed");
		return false;
	}
	res.inputs.resize(res.traj.size() - 1);
	Result = std::move(res);
	dbg_msg("pathfinder", "refinement ok: %d ticks (saved %d, chunk path %d ticks)",
		(int)Result.inputs.size(), SavedTicks, ChainTicks);
	return true;
}

// =========================================================
// Worker thread
// =========================================================

bool CBotNet::PfSearchCancelled(const PfAStarRunContext &Context) const
{
	return (Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
		(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed));
}

namespace PfOrdinary
{
	using TClock = std::chrono::steady_clock;

	struct SMotion
	{
		CNetObj_CharacterCore m_Net{};
		vec2 m_Prev{};
		int m_JumpedTotal = 0;
		int m_Tick = 0;
		int m_Start = -1;
		int m_Finish = -1;
		int m_RaceFinish = -1; // telemetry: real TILE_FINISH, independent of a painted/point goal
		// Weapon state is part of the search state: paths that pick up a
		// weapon and fire it (grenade jump / shotgun boost / jetpack) must not
		// merge with paths that have a different loadout or cooldown.
		int m_ActiveWeapon = 0;
		int m_QueuedWeapon = -1;
		int m_ReloadTimer = 0;
		int m_AttackTick = 0;
		int m_FireCounter = 0;
		int m_aShots[NUM_WEAPONS]{};
		float m_SlowTicks = 0.0f;
		float m_Risk = 0.0f;
		bool m_RunningStart = false;
		float m_PendingGain = 0.0f;
		float m_HookLead = 0.0f;
		uint32_t m_GotMask = 0;
		uint32_t m_UsedMask = 0;
		int m_aAmmo[NUM_WEAPONS]{};
		bool m_Jetpack = false;
	};

	struct SAction
	{
		int16_t m_X = 0;
		int16_t m_Y = -1000;
		int8_t m_Direction = 0;
		uint8_t m_Jump = 0;
		uint8_t m_Hook = 0;
		uint8_t m_Fire = 0;
		float m_ProbeGain = 0.0f;
		float m_HookLead = 0.0f;
		int8_t m_FireCounter = -1;
		uint8_t m_WantedWeapon = 0;

		CNetObj_PlayerInput Input(const CNetObj_PlayerInput &Counters) const
		{
			CNetObj_PlayerInput Input = Counters;
			Input.m_TargetX = m_X;
			Input.m_TargetY = m_Y;
			Input.m_Direction = m_Direction;
			Input.m_Jump = m_Jump;
			Input.m_Hook = m_Hook;
			// Counters always have bit 0 cleared (released state); setting it
			// produces a fresh press on the next tick / keeps full-auto going.
			Input.m_Fire = m_FireCounter >= 0 ? m_FireCounter : ((Input.m_Fire & ~1) | (m_Fire ? 1 : 0));
			Input.m_WantedWeapon = m_WantedWeapon;
			Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
			return Input;
		}
	};

	static vec2 Position(const SMotion &State) { return vec2(State.m_Net.m_X, State.m_Net.m_Y); }
	static vec2 Velocity(const SMotion &State) { return vec2(State.m_Net.m_VelX / 256.0f, State.m_Net.m_VelY / 256.0f); }
	static int PickupBonus(const SMotion &State)
	{
		int Bonus = 0;
		for(int Weapon : {WEAPON_SHOTGUN, WEAPON_GRENADE, WEAPON_LASER})
			if(State.m_GotMask & (1u << Weapon))
				Bonus += 250;
		return Bonus;
	}

	static int UsedBonus(const SMotion &State)
	{
		int Bonus = 0;
		for(int Weapon : {WEAPON_SHOTGUN, WEAPON_GRENADE, WEAPON_LASER})
			if(State.m_UsedMask & (1u << Weapon))
				Bonus += 150;
		if(State.m_Jetpack && (State.m_UsedMask & (1u << WEAPON_GUN)))
			Bonus += 100;
		return Bonus;
	}

	// Collecting a weapon is worth more than a random shot with it: the old
	// single 400-tick "used" bonus made the route fire into thin air (and
	// detour across the map) just to flip the used bit. The total reward for
	// a collected AND used weapon stays 400, but only 150 depends on firing,
	// so shots happen where they actually help.
	static int WeaponBonus(const SMotion &State)
	{
		return PickupBonus(State) + UsedBonus(State);
	}

	// Guide the beam search toward uncollected weapon pickups. Without a
	// distance gradient the shortest finish route stays lower-ranked than
	// every detour and the 512-entry frontier prunes all weapon paths before
	// they can reach a pickup. The potential is only used for ranking; the
	// finish objective still counts real simulated ticks minus WeaponBonus.
	struct SPickupTarget
	{
		vec2 m_Pos;
		int m_Weapon;
	};

	static float PickupPotential(const SMotion &State, const std::vector<SPickupTarget> &Targets)
	{
		float Bonus = 0.0f;
		for(int Weapon : {WEAPON_SHOTGUN, WEAPON_GRENADE, WEAPON_LASER})
		{
			if(State.m_GotMask & (1u << Weapon))
				continue;
			float Best = 1e20f;
			const vec2 Pos = Position(State);
			for(const SPickupTarget &Target : Targets)
				if(Target.m_Weapon == Weapon)
					Best = std::min(Best, distance(Pos, Target.m_Pos));
			if(Best < 280.0f)
			{
				// Short-range quadratic well: passing a pickup 150-200px away
				// must not collect nearly the same rank as actually touching it.
				const float T = 1.0f - Best / 280.0f;
				Bonus += 250.0f * T * T;
			}
		}
		return Bonus;
	}

	static void RouteInfo(CBotNet::SPfUiStats &Stats, const SMotion &End, bool HasEndpoint, bool Found, float RootDistance, float Remaining)
	{
		if(!HasEndpoint)
			return;
		Stats.Time = End.m_Tick / 50.0;
		Stats.Started = End.m_Start >= 0;
		Stats.ReachedFinish = End.m_RaceFinish >= 0;
		if(Stats.Started)
			Stats.RaceTime = ((Stats.ReachedFinish ? End.m_RaceFinish : End.m_Tick + 1) - End.m_Start) / 50.0;
		if(std::isfinite(RootDistance) && RootDistance > 0.001f && RootDistance < 1e19f && Remaining < 1e19f)
		{
			Stats.TotalTiles = (int)std::min(std::ceil(RootDistance / 32.0), (double)std::numeric_limits<int>::max());
			Stats.Percent = (float)(100.0 * std::clamp(1.0 - Remaining / RootDistance, 0.0, 1.0));
			Stats.DoneTiles = (int)std::clamp(std::round((RootDistance - Remaining) / 32.0), 0.0, (double)Stats.TotalTiles);
		}
		if(Found)
		{
			Stats.Percent = 100.0f;
			Stats.DoneTiles = Stats.TotalTiles;
		}
	}

	static bool Cancelled(const CBotNet::PfAStarRunContext &Context)
	{
		return (Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
		       (Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)) ||
		       (Context.LivePrefix && Context.pOwner &&
			       (Context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
				       Context.pOwner->m_RtPfFreshRootRequested.load(std::memory_order_relaxed)));
	}

	// A state represents the next server tile phase, before that phase's movement.
	// Finishing therefore consumes no extra input or movement tick.
	class CPhase
	{
		const CCollision &m_Collision;
		const unsigned char *m_pForbidden;
		const unsigned char *m_pFinish;
		const bool m_TargetValid;
		const vec2 m_TargetPoint;
		const float m_GoalRadius;

		bool Unsupported(int Index) const
		{
			return m_Collision.IsTeleport(Index) || m_Collision.IsEvilTeleport(Index) ||
			       m_Collision.IsCheckTeleport(Index) || m_Collision.IsCheckEvilTeleport(Index);
		}

	public:
		CPhase(const CCollision &Collision, const CBotNet::PfAStarRunContext &Context) :
			m_Collision(Collision), m_pForbidden(Context.pForbiddenGrid), m_pFinish(Context.TargetValid ? nullptr : Context.pCustomFinishGrid), m_TargetValid(Context.TargetValid), m_TargetPoint(Context.TargetPoint), m_GoalRadius(Context.GoalRadius)
		{
		}

		bool Corners(vec2 Pos, int Tile) const
		{
			constexpr float Delta = CCharacterCore::PhysicalSize() / 3.0f;
			for(float x : {-Delta, Delta})
				for(float y : {-Delta, Delta})
				{
					const int Index = m_Collision.GetPureMapIndex(Pos + vec2(x, y));
					if(m_Collision.GetTileIndex(Index) == Tile || m_Collision.GetFrontTileIndex(Index) == Tile)
						return true;
				}
			return false;
		}

		bool Apply(SMotion &State) const
		{
			if(State.m_Tick == std::numeric_limits<int>::max())
				return false;
			const vec2 Pos = Position(State);
			const int Width = m_Collision.GetWidth(), Height = m_Collision.GetHeight();
			if(Pos.x < -200 * 32.0f || Pos.y < -200 * 32.0f ||
				Pos.x > (Width + 200.0f) * 32 || Pos.y > (Height + 200.0f) * 32)
				return false;
			std::array<int, 256> aIndices;
			int Count = m_Collision.GetMapIndicesBuf(State.m_Prev, Pos, aIndices.data(), (int)aIndices.size());
			std::vector<int> Overflow;
			const int *pIndices = aIndices.data();
			if(Count < 0)
			{
				Overflow = m_Collision.GetMapIndices(State.m_Prev, Pos);
				Count = (int)Overflow.size();
				pIndices = Overflow.data();
			}
			if(Count == 0)
			{
				aIndices[0] = m_Collision.GetMapIndex(Pos);
				pIndices = aIndices.data();
				Count = 1;
			}
			bool Valid = false, Start = false, Finish = false, Hazard = false;
			for(int i = 0; i < Count; ++i)
			{
				const int Index = pIndices[i];
				if(Index < 0)
					continue;
				Valid = true;
				for(int Tile : {m_Collision.GetTileIndex(Index), m_Collision.GetFrontTileIndex(Index)})
				{
					Start |= Tile == TILE_START;
					Finish |= Tile == TILE_FINISH;
					Hazard |= Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
				}
				Hazard |= Unsupported(Index);
			}
			Start |= Valid && Corners(Pos, TILE_START);
			Finish |= Valid && Corners(Pos, TILE_FINISH);
			// Keep the first start crossing sticky: re-crossing the start tile
			// must not reset the race clock, otherwise high-effort searches
			// prefer absurd loops through the start tile just to shrink the
			// reported race time.
			const bool FirstStart = Start && State.m_Start < 0;
			if(FirstStart)
				State.m_RaceFinish = -1;
			if(Finish && State.m_RaceFinish < 0)
				State.m_RaceFinish = State.m_Tick + 1;
			// Painted masks also apply in plain air, where GetMapIndex returns -1.
			if(m_pFinish)
				Finish = PfLineTouchesForbidden(m_pFinish, Width, Height, State.m_Prev, Pos);
			if(m_TargetValid)
				Finish = distance(Pos, m_TargetPoint) <= m_GoalRadius;
			if(FirstStart)
				State.m_Start = State.m_Tick + 1;
			if(Finish)
				State.m_Finish = State.m_Tick + 1;
			return !Hazard && !Corners(Pos, TILE_DEATH) &&
			       !Unsupported(m_Collision.GetPureMapIndex(Pos)) &&
			       !PfLineTouchesForbidden(m_pForbidden, Width, Height, State.m_Prev, Pos);
		}
	};

	struct SSample
	{
		CNetObj_CharacterCore m_Net{};
		int m_JumpedTotal = 0;
	};

	static bool SameSample(const SSample &A, const SSample &B)
	{
		const auto &X = A.m_Net;
		const auto &Y = B.m_Net;
		return X.m_X == Y.m_X && X.m_Y == Y.m_Y && X.m_VelX == Y.m_VelX && X.m_VelY == Y.m_VelY &&
		       X.m_HookState == Y.m_HookState && X.m_HookTick == Y.m_HookTick &&
		       X.m_HookX == Y.m_HookX && X.m_HookY == Y.m_HookY && X.m_HookDx == Y.m_HookDx && X.m_HookDy == Y.m_HookDy &&
		       X.m_HookedPlayer == Y.m_HookedPlayer && X.m_Jumped == Y.m_Jumped &&
		       X.m_Direction == Y.m_Direction && X.m_Angle == Y.m_Angle && A.m_JumpedTotal == B.m_JumpedTotal;
	}

	static bool Capture(CGameWorld &World, int LocalID, SMotion &State)
	{
		CCharacter *pCharacter = World.GetCharacterById(LocalID);
		if(!pCharacter)
			return false;
		const CCharacterCore &Core = *pCharacter->Core();
		if(pCharacter->m_FreezeTime != 0 || Core.m_IsInFreeze || Core.m_DeepFrozen || Core.m_LiveFrozen || Core.m_NewHook)
			return false;
		Core.Write(&State.m_Net);
		State.m_Prev = pCharacter->m_PrevPos;
		State.m_JumpedTotal = Core.m_JumpedTotal;
		State.m_ActiveWeapon = Core.m_ActiveWeapon;
		State.m_QueuedWeapon = pCharacter->GetQueuedWeapon();
		State.m_ReloadTimer = pCharacter->GetReloadTimer();
		State.m_AttackTick = pCharacter->GetAttackTick();
		State.m_GotMask = 0;
		for(int i = 0; i < NUM_WEAPONS; ++i)
		{
			if(Core.m_aWeapons[i].m_Got)
				State.m_GotMask |= (1u << i);
			State.m_aAmmo[i] = Core.m_aWeapons[i].m_Ammo;
		}
		State.m_Jetpack = Core.m_Jetpack;
		return Core.m_Pos == Position(State) && pCharacter->m_Pos == Core.m_Pos;
	}

	// All physical steps use the existing prediction world. SMotion is only a
	// search key and race-clock projection; it is never used to restore physics.
	class CNativeSimulation
	{
		CGameWorld m_World;
		const CBotNet::PfAStarRunContext &m_Context;
		const int m_RootInputCount;

	public:
		CNativeSimulation(const CBotNet::PfAStarRunContext &Context, int RootInputCount) :
			m_Context(Context), m_RootInputCount(RootInputCount)
		{
		}

		bool Restore(const CGameWorld &Parent)
		{
			return m_Context.FastSim ? m_World.RestoreWorldForSimulation(Parent) :
						   m_World.CopyWorldForSimulation(Parent);
		}
		CGameWorld &World() { return m_World; }
		const CGameWorld &World() const { return m_World; }

		bool Step(SMotion &State, const CNetObj_PlayerInput &Input)
		{
			CCharacter *pCharacter = m_World.GetCharacterById(m_Context.LocalID);
			if(!pCharacter || State.m_Finish >= 0 || m_World.GameTick() == std::numeric_limits<int>::max() ||
				State.m_Tick >= std::numeric_limits<int>::max() - 1 ||
				(int64_t)m_RootInputCount + State.m_Tick >= std::numeric_limits<int>::max())
				return false;
			const CCharacterCore &Core = *pCharacter->Core();
			if(Input.m_Hook && (Core.m_HookState == HOOK_FLYING || Core.m_HookState == HOOK_GRABBED) &&
				Core.m_HookTick == std::numeric_limits<int>::max())
				return false;
			if(Input.m_Jump && !(Core.m_Jumped & 3) &&
				Core.m_JumpedTotal == std::numeric_limits<int>::max() &&
				!m_World.Collision()->IsOnGround(Core.m_Pos, CCharacterCore::PhysicalSize()))
				return false;
			const int BeforeAttackTick = pCharacter->GetAttackTick();
			if(m_Context.LivePrefix && m_Context.pRtExternalInputs)
			{
				const auto &External = *m_Context.pRtExternalInputs;
				const int NextTick = m_World.GameTick() + 1;
				const auto HeldEnd = std::lower_bound(External.begin(), External.end(), 0,
					[](const auto &Entry, int Tick) { return Entry.Tick < Tick; });
				const auto RemoteBegin = std::lower_bound(HeldEnd, External.end(), NextTick,
					[](const auto &Entry, int Tick) { return Entry.Tick < Tick; });
				auto Dispatch = [&](bool Direct) {
					auto Apply = [&](int ID, const CNetObj_PlayerInput &Value) {
						if(CCharacter *pOther = m_World.GetCharacterById(ID))
						{
							if(Direct)
								pOther->OnDirectInput(&Value);
							else
								pOther->OnPredictedInput(&Value);
						}
					};
					bool LocalApplied = false;
					for(auto It = External.begin(); It != HeldEnd; ++It)
					{
						if(!LocalApplied && m_Context.LocalID < It->ClientId)
						{
							Apply(m_Context.LocalID, Input);
							LocalApplied = true;
						}
						Apply(It->ClientId, It->Input);
					}
					if(!LocalApplied)
						Apply(m_Context.LocalID, Input);
					for(auto It = RemoteBegin; It != External.end() && It->Tick == NextTick; ++It)
						Apply(It->ClientId, It->Input);
				};
				Dispatch(true);
				++m_World.m_GameTick;
				Dispatch(false);
			}
			else
			{
				pCharacter->OnDirectInput(&Input);
				++m_World.m_GameTick;
				pCharacter->OnPredictedInput(&Input);
			}
			m_World.Tick();
			++State.m_Tick;
			State.m_FireCounter = Input.m_Fire;
			if(!Capture(m_World, m_Context.LocalID, State))
				return false;
			if(State.m_AttackTick != BeforeAttackTick)
			{
				CCharacter *pAfter = m_World.GetCharacterById(m_Context.LocalID);
				const int Fired = pAfter ? pAfter->Core()->m_ActiveWeapon : State.m_ActiveWeapon;
				if(Fired >= 0 && Fired < NUM_WEAPONS)
				{
					State.m_UsedMask |= 1u << Fired;
					++State.m_aShots[Fired];
				}
			}
			return CPhase(*m_World.Collision(), m_Context).Apply(State);
		}

		std::shared_ptr<CGameWorld> Snapshot()
		{
			auto pWorld = std::make_shared<CGameWorld>();
			return pWorld->CopyWorldForSimulation(m_World) ? pWorld : nullptr;
		}
	};

	// Eight-neighbour distance map and local interpolation from the supplied
	// prototype. This guide is independent of the legacy tab/RT flow fields.
	class CGuide
	{
		int m_Width;
		int m_Height;
		bool m_HasGoal = false;
		std::vector<float> m_vDistance;
		std::vector<uint8_t> m_vOpen;
		std::vector<uint8_t> m_vFreeze;
		std::vector<int> m_vAhead;
		const bool m_TargetValid;
		const vec2 m_TargetPoint;
		const float m_GoalRadius;
		static constexpr float CELL = 32.0f;

		bool TargetCell(int x, int y) const
		{
			const vec2 Nearest(std::clamp(m_TargetPoint.x, x * CELL, (x + 1) * CELL),
				std::clamp(m_TargetPoint.y, y * CELL, (y + 1) * CELL));
			return distance(Nearest, m_TargetPoint) <= m_GoalRadius;
		}

	public:
		CGuide(const CCollision &Collision, const CBotNet::PfAStarRunContext &Context, bool TraverseFreeze = false) :
			m_Width(Collision.GetWidth()), m_Height(Collision.GetHeight()), m_TargetValid(Context.TargetValid), m_TargetPoint(Context.TargetPoint), m_GoalRadius(Context.GoalRadius)
		{
			m_vDistance.assign((size_t)m_Width * m_Height, 1e20f);
			m_vOpen.assign(m_vDistance.size(), 0);
			if(!Context.LivePrefix && Context.Effort == 5 && !TraverseFreeze)
				m_vFreeze.assign(m_vDistance.size(), 0);
			if(!Context.LivePrefix && Context.Effort >= 4)
				m_vAhead.assign(m_vDistance.size(), -1);
			using TItem = std::pair<float, int>;
			std::priority_queue<TItem, std::vector<TItem>, std::greater<TItem>> Queue;
			for(int y = 0; y < m_Height; ++y)
				for(int x = 0; x < m_Width; ++x)
				{
					const int Index = y * m_Width + x;
					const int Game = Collision.GetTileIndex(Index), Front = Collision.GetFrontTileIndex(Index);
					if(!m_vFreeze.empty())
					{
						const auto Freeze = [](int Tile) { return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE; };
						m_vFreeze[Index] = Freeze(Game) || Freeze(Front);
					}
					const auto Block = [TraverseFreeze](int Tile) {
						return Tile == TILE_SOLID || Tile == TILE_NOHOOK || Tile == TILE_DEATH ||
						       (!TraverseFreeze && (Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE));
					};
					m_vOpen[Index] = !Block(Game) && !Block(Front) &&
							 (!Context.pForbiddenGrid || !Context.pForbiddenGrid[Index]);
					const bool Goal = m_TargetValid             ? TargetCell(x, y) :
							  Context.pCustomFinishGrid ? Context.pCustomFinishGrid[Index] != 0 :
										      Game == TILE_FINISH || Front == TILE_FINISH;
					if(m_vOpen[Index] && Goal)
					{
						m_HasGoal = true;
						const float Distance = m_TargetValid ?
									       std::max(distance(vec2(x * CELL + CELL / 2, y * CELL + CELL / 2), m_TargetPoint) - m_GoalRadius, 0.0f) :
									       0.0f;
						m_vDistance[Index] = Distance;
						Queue.emplace(Distance, Index);
					}
				}
			while(!Queue.empty() && !Cancelled(Context))
			{
				const auto [Distance, Index] = Queue.top();
				Queue.pop();
				if(Distance != m_vDistance[Index])
					continue;
				const int x = Index % m_Width, y = Index / m_Width;
				for(int dy = -1; dy <= 1; ++dy)
					for(int dx = -1; dx <= 1; ++dx)
					{
						if((dx == 0 && dy == 0) || x + dx < 0 || x + dx >= m_Width || y + dy < 0 || y + dy >= m_Height)
							continue;
						const int NextIndex = Index + dy * m_Width + dx;
						if(!m_vOpen[NextIndex] || (dx && dy && (!m_vOpen[Index + dx] || !m_vOpen[Index + dy * m_Width])))
							continue;
						const float Next = Distance + CELL * ((dx && dy) ? 1.41421356237f : 1.0f);
						if(Next < m_vDistance[NextIndex])
						{
							m_vDistance[NextIndex] = Next;
							if(!m_vAhead.empty())
								m_vAhead[NextIndex] = Index;
							Queue.emplace(Next, NextIndex);
						}
					}
			}
			// Follow four edges of the shortest path. A one-cell heading swings
			// towards each tile center, rewarding unnecessary braking in straights.
			if(!m_vAhead.empty())
			{
				const auto Next = m_vAhead;
				for(int &Index : m_vAhead)
					for(int i = 1; i < 4 && Index >= 0 && Next[Index] >= 0; ++i)
						Index = Next[Index];
			}
		}

		bool HasGoal() const { return m_HasGoal; }
		uint64_t MemoryUsage() const
		{
			return sizeof(*this) + (uint64_t)m_vDistance.capacity() * sizeof(float) + m_vOpen.capacity() + m_vFreeze.capacity() + m_vAhead.capacity() * sizeof(int);
		}

		// Sweep a square along the entire tick. The separating axes are X, Y
		// and the segment normal. Tile boundaries reflect GetPureMapIndex rounding.
		bool NearFreeze(vec2 A, vec2 B, float Margin) const
		{
			if(m_vFreeze.empty())
				return false;
			const vec2 D = B - A;
			const float Radius = CELL / 2 + Margin;
			const float Limit = Radius * (std::abs(D.x) + std::abs(D.y));
			const int Left = std::max(0, (int)((std::min(A.x, B.x) + 0.5f - Margin) / CELL));
			const int Right = std::min(m_Width - 1, (int)((std::max(A.x, B.x) + 0.5f + Margin) / CELL));
			const int Top = std::max(0, (int)((std::min(A.y, B.y) + 0.5f - Margin) / CELL));
			const int Bottom = std::min(m_Height - 1, (int)((std::max(A.y, B.y) + 0.5f + Margin) / CELL));
			for(int y = Top; y <= Bottom; ++y)
				for(int x = Left; x <= Right; ++x)
					if(m_vFreeze[y * m_Width + x])
					{
						const vec2 Offset = vec2(x * CELL + 15.5f, y * CELL + 15.5f) - A;
						if(std::abs(Offset.x * D.y - Offset.y * D.x) <= Limit)
							return true;
					}
			return false;
		}

		float Distance(vec2 Pos) const
		{
			const int x = std::clamp((int)(Pos.x / CELL), 0, m_Width - 1);
			const int y = std::clamp((int)(Pos.y / CELL), 0, m_Height - 1);
			if(m_TargetValid && m_vOpen[y * m_Width + x] && TargetCell(x, y))
				return std::max(distance(Pos, m_TargetPoint) - m_GoalRadius, 0.0f);
			const float Center = m_vDistance[y * m_Width + x];
			float Result = 1e20f;
			for(int dy = -1; dy <= 1; ++dy)
				for(int dx = -1; dx <= 1; ++dx)
				{
					const int xx = x + dx, yy = y + dy;
					if(xx < 0 || yy < 0 || xx >= m_Width || yy >= m_Height)
						continue;
					const float Distance = m_vDistance[yy * m_Width + xx];
					if(Distance > Center + CELL * 2 || Distance >= 1e19f)
						continue;
					const vec2 CenterPos(xx * CELL + CELL / 2, yy * CELL + CELL / 2);
					Result = std::min(Result, Distance + distance(CenterPos, Pos));
				}
			return Result;
		}

		vec2 Flow(vec2 Pos) const
		{
			const int x = std::clamp((int)(Pos.x / CELL), 0, m_Width - 1);
			const int y = std::clamp((int)(Pos.y / CELL), 0, m_Height - 1);
			if(m_TargetValid && m_vOpen[y * m_Width + x] && TargetCell(x, y))
			{
				const vec2 Delta = m_TargetPoint - Pos;
				return length(Delta) > 0.01f ? normalize(Delta) : vec2(0, 0);
			}
			if(!m_vAhead.empty())
			{
				const int Ahead = m_vAhead[y * m_Width + x];
				if(Ahead >= 0)
					return normalize(vec2((Ahead % m_Width + 0.5f) * CELL, (Ahead / m_Width + 0.5f) * CELL) - Pos);
			}
			float Best = m_vDistance[y * m_Width + x];
			vec2 Target(x * CELL + CELL / 2, y * CELL + CELL / 2);
			for(int dy = -1; dy <= 1; ++dy)
				for(int dx = -1; dx <= 1; ++dx)
				{
					const int xx = x + dx, yy = y + dy;
					if(xx < 0 || yy < 0 || xx >= m_Width || yy >= m_Height ||
						(dx && dy && (!m_vOpen[y * m_Width + xx] || !m_vOpen[yy * m_Width + x])))
						continue;
					if(m_vDistance[yy * m_Width + xx] < Best)
					{
						Best = m_vDistance[yy * m_Width + xx];
						Target = vec2(xx * CELL + CELL / 2, yy * CELL + CELL / 2);
					}
				}
			const vec2 Delta = Target - Pos;
			return length(Delta) > 0.01f ? normalize(Delta) : vec2(0, 0);
		}
	};

	struct SKey
	{
		std::array<int, 25> m_a{};
		bool operator==(const SKey &Other) const { return m_a == Other.m_a; }
	};

	struct SKeyHash
	{
		size_t operator()(const SKey &Key) const
		{
			uint64_t Hash = 0xCBF29CE484222325ull;
			for(int Value : Key.m_a)
			{
				Hash ^= (uint32_t)Value;
				Hash *= 0x100000001B3ull;
			}
			return (size_t)Hash;
		}
	};

	static SKey Key(const SMotion &State)
	{
		const auto &Net = State.m_Net;
		const auto Quantize = [](int Value, int Step) { return (int)std::floor((double)Value / Step + 0.5); };
		SKey Key;
		Key.m_a = {Quantize(Net.m_X, 6), Quantize(Net.m_Y, 6), Quantize(Net.m_VelX, 3 * 256), Quantize(Net.m_VelY, 3 * 256),
			Net.m_Jumped, State.m_JumpedTotal, Net.m_HookState,
			Net.m_HookState > HOOK_IDLE ? Quantize(Net.m_HookX - Net.m_X, 8) : 0,
			Net.m_HookState > HOOK_IDLE ? Quantize(Net.m_HookY - Net.m_Y, 8) : 0,
			Net.m_HookState == HOOK_FLYING ? Quantize(Net.m_HookDx, 32) : 0,
			Net.m_HookState == HOOK_FLYING ? Quantize(Net.m_HookDy, 32) : 0,
			Net.m_HookState == HOOK_FLYING ? Net.m_HookTick / 4 : 0, State.m_Start >= 0,
			State.m_ActiveWeapon, State.m_QueuedWeapon,
			(int)State.m_GotMask | ((int)(State.m_UsedMask & 0xffu) << 8),
			State.m_ReloadTimer, State.m_Jetpack ? 1 : 0,
			State.m_aAmmo[WEAPON_HAMMER], State.m_aAmmo[WEAPON_GUN], State.m_aAmmo[WEAPON_SHOTGUN],
			State.m_aAmmo[WEAPON_GRENADE], State.m_aAmmo[WEAPON_LASER]};
		// NINJA is unused but burst ammo must not merge states.
		Key.m_a[23] = State.m_aAmmo[WEAPON_NINJA];
		Key.m_a[24] = State.m_FireCounter & 1;
		return Key;
	}

	struct SRecord
	{
		int m_Parent = -1;
		SAction m_Action;
		uint8_t m_Hold = 0;
		std::array<SSample, 5> m_aSamples;
	};

	struct SFront
	{
		SMotion m_State;
		SKey m_Key;
		float m_Rank = 0;
		float m_Cost = 0;
		int m_Record = 0;
		std::shared_ptr<CGameWorld> m_pWorld;
	};

	struct SFrontCompare
	{
		bool operator()(const SFront &A, const SFront &B) const
		{
			if(A.m_Rank != B.m_Rank)
				return A.m_Rank < B.m_Rank;
			return A.m_Record < B.m_Record;
		}
	};

	static std::vector<SAction> Actions(const SMotion &State, const CCollision &Collision, bool WeaponActions = true)
	{
		std::vector<SAction> Out;
		std::vector<std::pair<int, int>> Aims;
		const auto &Net = State.m_Net;
		if(Net.m_HookState == HOOK_GRABBED || Net.m_HookState == HOOK_FLYING)
			Aims.emplace_back(0, -1000);
		else
		{
			const vec2 Pos = Position(State);
			// Cluster hook aim angles by the wall tile they hit: a 36-ray sweep
			// produced several near-identical actions per tile (each one fully
			// simulated and snapshotted, ~200 actions per expansion). Keeping
			// one aim per unique hit tile from a 16-ray sweep cuts the hook
			// branching ~3x while still covering every wall around the tee.
			std::vector<std::pair<int, int>> SeenTiles;
			for(int i = 0; i < 16; ++i)
			{
				const float Angle = i * 2.0f * pi / 16;
				const int x = round_to_int(std::cos(Angle) * 1000);
				const int y = round_to_int(std::sin(Angle) * 1000);
				const vec2 Direction = normalize(vec2(x, y));
				vec2 Hit;
				const int Tile = Collision.IntersectLineTeleHook(Pos + Direction * 42.0f, Pos + Direction * 380.0f, &Hit, nullptr);
				if(Tile == 0 || Tile == TILE_NOHOOK || Tile == TILE_TELEINHOOK)
					continue;
				const std::pair<int, int> HitTile((int)std::floor(Hit.x / 32.0f), (int)std::floor(Hit.y / 32.0f));
				if(std::find(SeenTiles.begin(), SeenTiles.end(), HitTile) != SeenTiles.end())
					continue;
				SeenTiles.push_back(HitTile);
				Aims.emplace_back(x, y);
			}
		}
		const bool JumpPossible = !(Net.m_Jumped & 1) &&
					  (!(Net.m_Jumped & 2) || Collision.IsOnGround(Position(State), CCharacterCore::PhysicalSize()));
		const auto HasAmmo = [&](int Weapon) {
			return Weapon >= 0 && Weapon < NUM_WEAPONS &&
			       (State.m_GotMask & (1u << Weapon)) != 0 && State.m_aAmmo[Weapon] != 0;
		};
		for(int Direction : {-1, 0, 1})
			for(int Jump = 0; Jump <= (JumpPossible ? 1 : 0); ++Jump)
			{
				SAction Base;
				Base.m_Direction = (int8_t)Direction;
				Base.m_Jump = (uint8_t)Jump;
				Out.push_back(Base);
				if(Net.m_HookState == HOOK_IDLE || Net.m_HookState == HOOK_GRABBED || Net.m_HookState == HOOK_FLYING)
					for(auto [x, y] : Aims)
					{
						SAction Hook = Base;
						Hook.m_Hook = 1;
						Hook.m_X = (int16_t)x;
						Hook.m_Y = (int16_t)y;
						Out.push_back(Hook);
					}
			}

		if(!WeaponActions)
			return Out;
		// Weapon actions: fire the active weapon in 8 directions (grenade
		// jumps, shotgun self-boost, laser shots, jetpack gun) and allow
		// swapping to any carried weapon. Walking over pickups happens
		// automatically in the native simulation, so the search naturally
		// detours through a gun pickup when using it saves ticks.
		// 8 aim directions (not 24): every firing action is simulated and
		// snapshotted, and 24x6 combos multiplied the expansion cost enough
		// to hit the search time limit before a finish was found.
		const int Active = State.m_ActiveWeapon;
		const bool UsefulFire = HasAmmo(Active) && State.m_ReloadTimer <= 0 &&
			(Active == WEAPON_GRENADE || Active == WEAPON_SHOTGUN || Active == WEAPON_LASER ||
				(Active == WEAPON_GUN && State.m_Jetpack));
		if(UsefulFire)
		{
			for(int i = 0; i < 8; ++i)
			{
				const float Angle = i * 2.0f * pi / 8.0f;
				const int x = round_to_int(std::cos(Angle) * 1000);
				const int y = round_to_int(std::sin(Angle) * 1000);
				for(int Direction : {-1, 0, 1})
					for(int Jump = 0; Jump <= (JumpPossible ? 1 : 0); ++Jump)
					{
						SAction Fire;
						Fire.m_Direction = (int8_t)Direction;
						Fire.m_Jump = (uint8_t)Jump;
						Fire.m_Fire = 1;
						Fire.m_X = (int16_t)x;
						Fire.m_Y = (int16_t)y;
						Out.push_back(Fire);
					}
			}
		}
		for(int Weapon = 1; Weapon < NUM_WEAPONS; ++Weapon)
		{
			if(Weapon == Active || Weapon == WEAPON_NINJA || !HasAmmo(Weapon))
				continue;
			// Gun has infinite ammo, so HasAmmo() is always true. It is only
			// useful while flying a jetpack; switching to it otherwise only
			// wasted TAS ticks and hid the real weapon route.
			if(Weapon == WEAPON_GUN && !State.m_Jetpack)
				continue;
			for(int Direction : {-1, 0, 1})
				for(int Jump = 0; Jump <= (JumpPossible ? 1 : 0); ++Jump)
				{
					SAction Switch;
					Switch.m_Direction = (int8_t)Direction;
					Switch.m_Jump = (uint8_t)Jump;
					Switch.m_WantedWeapon = (uint8_t)(Weapon + 1);
					Out.push_back(Switch);
				}
		}
		return Out;
	}

	// Estimate the sign of next tick's ground-hook impulse using the
	// directional damping in CCharacterCore. Physics still decides the result.
	static bool HookBrakes(const SMotion &State)
	{
		const auto &N = State.m_Net;
		if(N.m_HookState != HOOK_GRABBED || N.m_HookedPlayer >= 0)
			return false;
		vec2 Pull = vec2(N.m_HookX, N.m_HookY) - Position(State);
		if(length_squared(Pull) <= 46.0f * 46.0f)
			return false;
		Pull.x *= Pull.x * N.m_Direction > 0.0f ? 0.95f : 0.75f;
		if(Pull.y > 0.0f)
			Pull.y *= 0.3f;
		return dot(Velocity(State), normalize(Pull)) < -2.0f;
	}

	// Test a short stretch twice with identical steering and hook state.
	// Only submit a shot to the search if the simulated impulse advances
	// the tee along the route. The ordinary movement choices stay available.
	static void AddBoost(std::vector<SAction> &Out, const SFront &Parent, const CGuide &Guide,
		CNativeSimulation &Probe, const CNetObj_PlayerInput &Counters, const CBotNet::PfAStarRunContext &Context)
	{
		const SMotion &State = Parent.m_State;
		if(State.m_ReloadTimer > 0 || (State.m_FireCounter & 1))
			return;
		const vec2 Pos = Position(State);
		const vec2 Flow = Guide.Flow(Pos);
		if(length_squared(Flow) < 0.01f)
			return;
		SAction Move;
		Move.m_Direction = Flow.x > 0.2f ? 1 : Flow.x < -0.2f ? -1 : 0;
		Move.m_Hook = State.m_Net.m_HookState == HOOK_GRABBED || State.m_Net.m_HookState == HOOK_FLYING;
		if(HookBrakes(State))
			Move.m_Hook = 0;
		for(int Weapon : {WEAPON_GRENADE, WEAPON_SHOTGUN, WEAPON_GUN})
		{
			if(Weapon == WEAPON_GUN && !State.m_Jetpack)
				continue;
			if(!(State.m_GotMask & (1u << Weapon)) || State.m_aAmmo[Weapon] == 0)
				continue;
			if(State.m_ActiveWeapon != Weapon)
			{
				SAction Switch = Move;
				Switch.m_WantedWeapon = Weapon + 1;
				Out.push_back(Switch);
				continue;
			}
			const bool Grenade = Weapon == WEAPON_GRENADE;
			const bool Jet = Weapon == WEAPON_GUN;
			const int Horizon = Jet ? 3 : Grenade ? 6 : 11;
			auto Run = [&](const SAction &Action, SMotion &End) {
				if(!Probe.Restore(*Parent.m_pWorld))
					return false;
				End = State;
				auto Input = Action.Input(Counters);
				Input.m_Fire = (State.m_FireCounter + Action.m_Fire) & 63;
				for(int T = 0; T < Horizon && End.m_Finish < 0; ++T)
				{
					if(T == 1 && Action.m_Fire)
						Input.m_Fire = (Input.m_Fire + 1) & 63;
					if(Cancelled(Context) || !Probe.Step(End, Input))
						return false;
				}
				return true;
			};
			SMotion Coast;
			bool Tested = false;
			// A grenade occupies the weapon for 25 ticks. Require a meaningful
			// lead over coasting, including the velocity left after the blast.
			float BestGain = Grenade && State.m_RunningStart ? 19.0f : 2.0f;
			SAction Best;
			const float Center = atan2f(Flow.y, Flow.x) + (Grenade || Jet ? pi : 0.0f);
			// A sideways grenade can explode behind a moving tee even when
			// there is no wall directly behind it. Test both sides of the corridor.
			constexpr float aOffsets[] = {0.0f, -0.55f, 0.55f, -1.1f, 1.1f, -1.57f, 1.57f, -1.94f, 1.94f, -1.32f, 1.32f, -2.25f, 2.25f, -2.48f, 2.48f, -2.68f, 2.68f, -2.88f, 2.88f, pi};
			// At speed the tee can overtake a forward grenade near a wall.
			const int Count = Grenade && Context.Effort >= 4 ?
				(Context.Effort == 5 && length(Velocity(State)) > 14.0f ? (int)std::size(aOffsets) : 13) : 5;
			for(int i = 0; i < Count; ++i)
			{
				const float Offset = aOffsets[i];
				const vec2 Dir(cosf(Center + Offset), sinf(Center + Offset));
				if(!Jet && !Parent.m_pWorld->Collision()->IntersectLine(Pos, Pos + Dir * (Grenade ? 165.0f : 400.0f), nullptr, nullptr))
					continue;
				if(!Tested && (!Run(Move, Coast) || Coast.m_Finish >= 0))
					break;
				Tested = true;
				SAction Fire = Move;
				Fire.m_Fire = 1;
				Fire.m_X = round_to_int(Dir.x * 1000);
				Fire.m_Y = round_to_int(Dir.y * 1000);
				SMotion Boost;
				if(!Run(Fire, Boost) || Boost.m_aShots[Weapon] <= State.m_aShots[Weapon])
					continue;
				float Gain = Guide.Distance(Position(Coast)) - Guide.Distance(Position(Boost));
				Gain += 2.0f * dot(Velocity(Boost) - Velocity(Coast), Flow);
				if(Boost.m_Finish >= 0 || (Gain > BestGain && dot(Position(Boost) - Position(Coast), Flow) > 0.0f))
				{
					BestGain = Gain;
					Best = Fire;
					Best.m_ProbeGain = std::clamp(Gain, 0.0f, 60.0f);
					if(Boost.m_Finish >= 0)
						break;
				}
			}
			if(Best.m_Fire)
			{
				Out.push_back(Best);
				if(Context.Effort >= 4 && Grenade && State.m_Net.m_HookState == HOOK_IDLE &&
					dot(vec2(Best.m_X, Best.m_Y), Flow) > -100.0f)
				{
					// A new hook and a shot must share the same aim on this tick.
					Best.m_Hook = 1;
					Out.push_back(Best);
				}
			}
		}
	}

	// A falling tee can trade vertical velocity for horizontal speed by
	// pulling on the lip of a tunnel. Compare equal-duration trajectories
	// before the ordinary frontier can discard the sideways approach.
	static void AddCornerHooks(std::vector<SAction> &Out, const SFront &Parent, const CGuide &Guide,
		CNativeSimulation &Probe, const CNetObj_PlayerInput &Counters, const CBotNet::PfAStarRunContext &Context)
	{
		const SMotion &Root = Parent.m_State;
		const vec2 Pos = Position(Root), V = Velocity(Root);
		if(V.y < 7.0f || std::abs(V.x) > 15.0f || Root.m_Net.m_HookState != HOOK_IDLE)
			return;
		const CCollision &Collision = *Parent.m_pWorld->Collision();
		const int X = (int)(Pos.x / 32), Y = (int)(Pos.y / 32);
		for(int Side : {-1, 1})
		{
			SAction Move;
			Move.m_Direction = Side;
			Move.m_FireCounter = (Root.m_FireCounter + (Root.m_FireCounter & 1)) & 63;
			std::array<SMotion, 12> Coast;
			int Count = 0;
			float BestLead = 0;
			SAction Best;
			int Tested = 0;
			for(int dx = 1; dx <= 11 && Tested < 4; ++dx)
			{
				const int Col = X + Side * dx;
				if(Col <= 0 || Col >= Collision.GetWidth() - 1)
					break;
				for(int Row = std::max(0, Y - 4); Row <= std::min(Y + 9, Collision.GetHeight() - 2) && Tested < 4; ++Row)
				{
					const int Id = Row * Collision.GetWidth() + Col;
					if(Collision.GetTileIndex(Id) != TILE_SOLID || Collision.GetTileIndex(Id + Collision.GetWidth()) == TILE_SOLID)
						continue;
					const vec2 Delta = vec2(Col * 32 + 16 - Side * 12, Row * 32 + 28) - Pos;
					if(length(Delta) > 380 || Delta.x * Side < 46)
						continue;
					const vec2 Aim = normalize(Delta);
					vec2 Hit;
					if(Collision.IntersectLineTeleHook(Pos + Aim * 42, Pos + Aim * 380, &Hit, nullptr) != TILE_SOLID ||
						Collision.GetPureMapIndex(Hit) != Id)
						continue;
					if(Tested++ == 0)
					{
						if(!Probe.Restore(*Parent.m_pWorld))
							return;
						SMotion S = Root;
						for(; Count < (int)Coast.size(); ++Count)
						{
							if(!Probe.Step(S, Move.Input(Counters)) || S.m_Finish >= 0)
								break;
							Coast[Count] = S;
						}
					}
					if(Cancelled(Context) || !Probe.Restore(*Parent.m_pWorld))
						return;
					SAction Hook = Move;
					Hook.m_Hook = 1;
					Hook.m_X = round_to_int(Aim.x * 1000);
					Hook.m_Y = round_to_int(Aim.y * 1000);
					SMotion S = Root;
					for(int T = 0; T < Count; ++T)
					{
						const vec2 Prev = Position(S);
						if(!Probe.Step(S, Hook.Input(Counters)) || Guide.NearFreeze(Prev, Position(S), 7.0f) || S.m_Finish >= 0)
							break;
						if(S.m_Net.m_HookState != HOOK_GRABBED)
							continue;
						const float Gain = Side * (Velocity(S).x - Velocity(Coast[T]).x);
						if(Gain < 2 || Guide.Flow(Position(S)).x * Side < 0.25f)
							continue;
						const float Lead = Guide.Distance(Position(Coast[T])) - Guide.Distance(Position(S)) + 5 * Gain;
						if(Lead > BestLead)
						{
							BestLead = Lead;
							Best = Hook;
							Best.m_HookLead = std::min(Lead, 90.0f);
						}
					}
				}
			}
			if(BestLead > 0)
				Out.insert(Out.begin(), Best);
		}
	}

	struct SChild
	{
		SMotion m_State;
		std::array<SSample, 5> m_aSamples;
		std::shared_ptr<CGameWorld> m_pWorld;
		int m_Hold = 0;
		bool m_Valid = false;
	};

	// Persistent helpers evaluate one parent's numbered actions. Each helper
	// restores the complete parent world into its own scratch world. The only
	// frontier/history writer is the coordinator, after the batch barrier.
	class CNativePool
	{
		const CGuide &m_Guide;
		const CBotNet::PfAStarRunContext &m_Context;
		const CNetObj_PlayerInput m_Counters;
		std::vector<std::unique_ptr<CNativeSimulation>> m_vWorkers;
		std::vector<std::thread> m_vThreads;
		std::vector<SChild> m_vResults;
		std::mutex m_Mutex;
		std::condition_variable m_Start;
		std::condition_variable m_Done;
		uint64_t m_Generation = 0;
		bool m_Stop = false;
		int m_Remaining = 0;
		const SFront *m_pParent = nullptr;
		const std::vector<SAction> *m_pActions = nullptr;
		// Coordinator state, read-only for the duration of a batch: children
		// that cannot enter the bounded frontier are discarded before the
		// expensive full-world snapshot.
		const std::unordered_map<SKey, float, SKeyHash> *m_pBest = nullptr;
		const std::function<float(const SMotion &)> *m_pRank = nullptr;
		bool m_FrontierFull = false;
		const bool m_SpeedPass;
		float m_WorstRank = 0.0f;

		void Evaluate(int Worker)
		{
			CNativeSimulation &Simulation = *m_vWorkers[Worker];
			for(size_t Index = Worker; Index < m_pActions->size(); Index += m_vWorkers.size())
			{
				SChild &Child = m_vResults[Index];
				if(Cancelled(m_Context) || !Simulation.Restore(*m_pParent->m_pWorld))
					continue;
				Child.m_State = m_pParent->m_State;
				const CNetObj_PlayerInput Input = (*m_pActions)[Index].Input(m_Counters);
				Child.m_Valid = true;
				for(int Tick = 0; Tick < 5; ++Tick)
				{
					const SMotion Before = Child.m_State;
					if(Cancelled(m_Context) || !Simulation.Step(Child.m_State, Input))
					{
						Child.m_Valid = false;
						break;
					}
					if(m_SpeedPass && m_Context.Effort >= 4)
					{
						if(m_Context.Effort == 5)
						{
							const vec2 A = Position(Before), B = Position(Child.m_State);
							Child.m_State.m_HookLead = !Input.m_Hook || HookBrakes(Child.m_State) ? 0.0f :
								Tick == 0 && (*m_pActions)[Index].m_HookLead > 0 ? (*m_pActions)[Index].m_HookLead :
								std::max(0.0f, Before.m_HookLead - 9.0f);
							if(m_Guide.NearFreeze(A, B, 7.0f))
							{
								Child.m_Valid = false;
								break;
							}
							const float Loss = length(Velocity(Before)) - length(Velocity(Child.m_State));
							// Apply the speed floor only to the accelerated branch. The
							// ordinary branch can still brake in a tight passage.
							if(Before.m_RunningStart && (Loss > 10.0f || length(Velocity(Child.m_State)) < 9.0f || distance(A, B) < 9.0f))
							{
								Child.m_Valid = false;
								break;
							}
							Child.m_State.m_Risk = Before.m_Risk * 0.8f + std::max(0.0f, Loss - 4.0f) +
								(m_Guide.NearFreeze(A, B, 15.0f) ? 2.0f : 0.0f);
						}
						// A string of low-speed ticks is more costly than a brief turn.
						Child.m_State.m_SlowTicks = Before.m_SlowTicks * 0.85f +
							std::max(0.0f, 1.0f - distance(Position(Before), Position(Child.m_State)) / 12.0f);
						// Keep a delayed explosion competitive until the simulated
						// impulse arrives, then rely on actual position and speed.
						Child.m_State.m_PendingGain = Tick == 0 && Input.m_Fire & 1 ?
							(*m_pActions)[Index].m_ProbeGain : std::max(0.0f, Before.m_PendingGain - 10.0f);
					}
					Child.m_aSamples[Child.m_Hold++] = {Child.m_State.m_Net, Child.m_State.m_JumpedTotal};
					if(Child.m_State.m_Finish >= 0)
						break;
					const auto &A = Before.m_Net;
					const auto &B = Child.m_State.m_Net;
					const bool Attach = A.m_HookState == HOOK_FLYING && B.m_HookState == HOOK_GRABBED;
					const bool Side = A.m_HookState == HOOK_GRABBED && B.m_HookState == HOOK_GRABBED &&
							  ((A.m_HookX - A.m_X) < 0) != ((B.m_HookX - B.m_X) < 0);
					const bool Released = (A.m_HookState != HOOK_IDLE && B.m_HookState == HOOK_IDLE) ||
							      ((A.m_Jumped & 1) && !(B.m_Jumped & 1));
					const bool JumpFired = !(A.m_Jumped & 1) && (B.m_Jumped & 1);
					const SMotion &S0 = Before;
					const SMotion &S1 = Child.m_State;
					const bool Armed = S0.m_ActiveWeapon != S1.m_ActiveWeapon ||
							   S0.m_AttackTick != S1.m_AttackTick ||
							   S0.m_GotMask != S1.m_GotMask ||
							   S0.m_QueuedWeapon != S1.m_QueuedWeapon;
					// Offer release immediately before drag starts taking speed away.
					// Holding remains legal for corners and freeze avoidance.
					if((m_SpeedPass && ((S0.m_ReloadTimer > 0 && S1.m_ReloadTimer == 0) ||
						(!HookBrakes(Before) && HookBrakes(Child.m_State)))) || Attach || Side || Released || JumpFired || ((A.m_Jumped & 2) && !(B.m_Jumped & 2)) || Armed)
						break;
				}
				if(Child.m_Valid)
				{
					if(Child.m_State.m_Finish < 0 && m_pBest && m_pRank)
					{
						const SKey ChildKey = Key(Child.m_State);
						const float ChildCost = (float)Child.m_State.m_Tick;
						auto Existing = m_pBest->find(ChildKey);
						if(Existing != m_pBest->end() && Existing->second <= ChildCost)
						{
							Child.m_Valid = false;
							continue;
						}
						if(m_FrontierFull && (*m_pRank)(Child.m_State) >= m_WorstRank)
						{
							Child.m_Valid = false;
							continue;
						}
					}
					Child.m_pWorld = Simulation.Snapshot();
					Child.m_Valid = Child.m_pWorld != nullptr;
				}
				else
					Child.m_Valid = false;
			}
		}

		void Work(int Worker)
		{
			uint64_t Generation = 0;
			std::unique_lock<std::mutex> Lock(m_Mutex);
			for(;;)
			{
				m_Start.wait(Lock, [&] { return m_Stop || m_Generation != Generation; });
				if(m_Stop)
					return;
				Generation = m_Generation;
				Lock.unlock();
				Evaluate(Worker);
				Lock.lock();
				if(--m_Remaining == 0)
					m_Done.notify_one();
			}
		}

	public:
		CNativePool(const CBotNet::PfAStarRunContext &Context, const CNetObj_PlayerInput &Counters, int RootInputCount, bool SpeedPass, const CGuide &Guide) :
			m_Guide(Guide), m_Context(Context), m_Counters(Counters), m_SpeedPass(SpeedPass)
		{
			const int Count = pf_clamp(Context.Threads, 1, 32);
			m_vWorkers.reserve(Count);
			m_vThreads.reserve(Count - 1);
			for(int Worker = 0; Worker < Count; ++Worker)
				m_vWorkers.push_back(std::make_unique<CNativeSimulation>(Context, RootInputCount));
			for(int Worker = 1; Worker < Count; ++Worker)
				m_vThreads.emplace_back(&CNativePool::Work, this, Worker);
		}

		~CNativePool()
		{
			{
				std::lock_guard<std::mutex> Lock(m_Mutex);
				m_Stop = true;
			}
			m_Start.notify_all();
			for(auto &Thread : m_vThreads)
				Thread.join();
		}

		bool Run(const SFront &Parent, const std::vector<SAction> &Actions,
			const std::unordered_map<SKey, float, SKeyHash> &Best,
			const std::function<float(const SMotion &)> &Rank,
			bool FrontierFull, float WorstRank)
		{
			m_vResults.clear();
			m_vResults.resize(Actions.size());
			if(m_vThreads.empty())
			{
				m_pParent = &Parent;
				m_pActions = &Actions;
				m_pBest = &Best;
				m_pRank = &Rank;
				m_FrontierFull = FrontierFull;
				m_WorstRank = WorstRank;
				Evaluate(0);
				m_pBest = nullptr;
				m_pRank = nullptr;
				return !Cancelled(m_Context);
			}
			{
				std::lock_guard<std::mutex> Lock(m_Mutex);
				m_pParent = &Parent;
				m_pActions = &Actions;
				m_pBest = &Best;
				m_pRank = &Rank;
				m_FrontierFull = FrontierFull;
				m_WorstRank = WorstRank;
				m_Remaining = (int)m_vThreads.size();
				++m_Generation;
			}
			m_Start.notify_all();
			Evaluate(0);
			std::unique_lock<std::mutex> Lock(m_Mutex);
			m_Done.wait(Lock, [&] { return m_Remaining == 0; });
			return !Cancelled(m_Context);
		}

		SChild &Result(size_t Index) { return m_vResults[Index]; }

		// Coordinator only, after Run's barrier: workers are waiting and every
		// scratch/result world is stable. No extra synchronization in physics.
		template<typename F>
		uint64_t MemoryUsage(F &&WorldBytes) const
		{
			uint64_t Bytes = sizeof(*this) + m_vWorkers.capacity() * sizeof(m_vWorkers[0]) +
					 m_vThreads.capacity() * sizeof(std::thread) + m_vResults.capacity() * sizeof(SChild);
			for(const auto &pWorker : m_vWorkers)
				Bytes += sizeof(CNativeSimulation) - sizeof(CGameWorld) + WorldBytes(pWorker->World());
			for(const SChild &Child : m_vResults)
				if(Child.m_pWorld)
					Bytes += WorldBytes(*Child.m_pWorld);
			return Bytes;
		}
	};

	static bool BuildChain(const std::deque<SRecord> &History, int Endpoint, std::vector<int> &Chain)
	{
		Chain.clear();
		for(int Index = Endpoint; Index > 0;)
		{
			if(Index >= (int)History.size() || History[Index].m_Parent < 0 || History[Index].m_Parent >= Index)
				return false;
			Chain.push_back(Index);
			Index = History[Index].m_Parent;
		}
		std::reverse(Chain.begin(), Chain.end());
		return true;
	}

	static bool MatchesPrefix(const std::deque<SRecord> &History, int Endpoint, const CNetObj_PlayerInput &Counters,
		const std::vector<CNetObj_PlayerInput> &Prefix, std::vector<int> &Chain)
	{
		if(Prefix.empty())
			return true;
		if(!BuildChain(History, Endpoint, Chain))
			return false;
		size_t Tick = 0;
		for(int Index : Chain)
		{
			const SRecord &Record = History[Index];
			if(Record.m_Hold == 0 || Record.m_Hold > 5)
				return false;
			const CNetObj_PlayerInput Input = Record.m_Action.Input(Counters);
			for(int I = 0; I < Record.m_Hold && Tick < Prefix.size(); ++I, ++Tick)
				if(!PfNativeSameInput(Input, Prefix[Tick]))
					return false;
			if(Tick == Prefix.size())
				return true;
		}
		return false;
	}

	static bool SamePrng(const CGameWorld &A, const CGameWorld &B)
	{
		if(!A.m_Core.m_pPrng || !B.m_Core.m_pPrng)
			return A.m_Core.m_pPrng == B.m_Core.m_pPrng;
		const auto X = A.m_Core.m_pPrng->SaveState();
		const auto Y = B.m_Core.m_pPrng->SaveState();
		return X.m_State == Y.m_State && X.m_Increment == Y.m_Increment && X.m_Seeded == Y.m_Seeded;
	}

	// Ordinary Stop retains its incumbent through the acceptance replay. RT
	// cancellation invalidates the root, so its replay must stop immediately.
	static bool Verify(const CBotNet::PfAStarRunContext &Context, const CGameWorld &RootWorld,
		const SMotion &Root, const CNetObj_PlayerInput &Counters, int RootInputCount, const std::deque<SRecord> &History,
		int Endpoint, const SMotion &End, const CGameWorld &EndWorld, PfChunkResult &Out)
	{
		std::vector<int> Chain;
		if((Context.LivePrefix && Cancelled(Context)) || !BuildChain(History, Endpoint, Chain))
			return false;
		CNativeSimulation Replay(Context, RootInputCount);
		if((Context.LivePrefix && Cancelled(Context)) || !Replay.Restore(RootWorld))
			return false;
		SMotion Actual;
		if(!Capture(Replay.World(), Context.LocalID, Actual) ||
			!CPhase(*Replay.World().Collision(), Context).Apply(Actual) ||
			!SameSample({Root.m_Net, Root.m_JumpedTotal}, {Actual.m_Net, Actual.m_JumpedTotal}) ||
			Actual.m_Prev != Root.m_Prev || Actual.m_Start != Root.m_Start || Actual.m_Finish != Root.m_Finish)
			return false;
		PfChunkResult Verified;
		Verified.traj.push_back(Position(Actual));
		for(int Index : Chain)
		{
			const SRecord &Record = History[Index];
			if(Record.m_Hold == 0 || Record.m_Hold > 5)
				return false;
			const CNetObj_PlayerInput Input = Record.m_Action.Input(Counters);
			for(int Tick = 0; Tick < Record.m_Hold; ++Tick)
			{
				const int PreviousHookState = Actual.m_Net.m_HookState;
				if((Context.LivePrefix && Cancelled(Context)) || !Replay.Step(Actual, Input) ||
					!SameSample(Record.m_aSamples[Tick], {Actual.m_Net, Actual.m_JumpedTotal}) ||
					Replay.World().GameTick() != (int64_t)Context.SimStartTick + Actual.m_Tick)
					return false;
				CCharacter *pCharacter = Replay.World().GetCharacterById(Context.LocalID);
				if(!pCharacter)
					return false;
				Verified.inputs.push_back(Input);
				Verified.traj.push_back(pCharacter->m_Pos);
				if(Context.LivePrefix)
				{
					const CCharacterCore &Core = *pCharacter->Core();
					Verified.states.push_back({Core.m_Pos, Core.m_Vel, Core.m_HookPos, Core.m_HookDir,
						Core.m_HookState, Core.m_HookTick, Core.m_Jumped, Core.m_JumpedTotal});
					Verified.freezes.push_back(pCharacter->m_FreezeTime);
				}
				if(PreviousHookState != HOOK_GRABBED && Actual.m_Net.m_HookState == HOOK_GRABBED)
				{
					Verified.hookSegs.push_back({pCharacter->m_Pos, pCharacter->Core()->m_HookPos});
					if(Context.LivePrefix)
						Verified.hookTicks.push_back((int)Verified.inputs.size() - 1);
				}
			}
		}
		if(!std::equal(std::begin(End.m_aShots), std::end(End.m_aShots), std::begin(Actual.m_aShots)) ||
			!SameSample({End.m_Net, End.m_JumpedTotal}, {Actual.m_Net, Actual.m_JumpedTotal}) ||
			Actual.m_Tick != End.m_Tick || Actual.m_Prev != End.m_Prev ||
			Actual.m_Start != End.m_Start || Actual.m_Finish != End.m_Finish ||
			Replay.World().GameTick() != EndWorld.GameTick() || !SamePrng(Replay.World(), EndWorld))
			return false;
		CCharacter *pCharacter = Replay.World().GetCharacterById(Context.LocalID);
		const CCharacterCore &Core = *pCharacter->Core();
		Verified.reachedFinish = Actual.m_Finish >= 0;
		Verified.ticksSimulated = Actual.m_Tick;
		Verified.endFreezeTime = pCharacter->m_FreezeTime;
		Verified.endPos = Core.m_Pos;
		Verified.endVel = Core.m_Vel;
		Verified.endHookState = Core.m_HookState;
		Verified.endHookPos = Core.m_HookPos;
		Verified.endHookDir = Core.m_HookDir;
		Verified.endHookTick = Core.m_HookTick;
		Verified.endJumped = Core.m_Jumped;
		Verified.endJumpedTotal = Core.m_JumpedTotal;
		if(Context.LivePrefix && Cancelled(Context))
			return false;
		Out = std::move(Verified);
		return true;
	}
} // namespace PfOrdinary

bool CBotNet::PfRunOrdinarySearch(PfAStarRunContext &Context, PfChunkResult &Refined)
{
	using namespace PfOrdinary;
	Refined = PfChunkResult{};
	Context.GoalIdx = -1;
	if(Context.ExactGoal || !Context.pBaseWorld || Context.LocalID < 0 || Context.LocalID >= MAX_CLIENTS ||
		!Context.pDataMutex || !Context.pSearch || !Context.pExpandCount || !Context.pBestH || !Context.pRootH)
		return false;
	uint64_t RtEpoch = 0;
	bool RtFailed = false;
	if(Context.LivePrefix && Context.pOwner)
	{
		std::lock_guard<std::mutex> Lock(Context.pOwner->m_RtPfDataMutex);
		if(Cancelled(Context) || Context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
			Context.pOwner->m_RtPfFreshRootRequested.load(std::memory_order_relaxed) ||
			Context.SimStartTick != Context.pOwner->m_RtPfAnchorTick)
			return false;
		RtEpoch = Context.pOwner->m_RtPfEpoch;
	}
	if(Context.LivePrefix && Context.pRtExternalInputs)
	{
		const SRtPfExternalInput *pPrevious = nullptr;
		std::array<bool, MAX_CLIENTS> aHeld{};
		for(const SRtPfExternalInput &Entry : *Context.pRtExternalInputs)
		{
			const bool Ordered = !pPrevious || Entry.Tick > pPrevious->Tick ||
					     (Entry.Tick == pPrevious->Tick && Entry.ClientId > pPrevious->ClientId);
			if(Entry.ClientId < 0 || Entry.ClientId >= MAX_CLIENTS || Entry.ClientId == Context.LocalID || Entry.Tick < -1 ||
				!Ordered || (Entry.Tick >= 0 && aHeld[Entry.ClientId]))
				return false;
			if(Entry.Tick == -1)
				aHeld[Entry.ClientId] = true;
			pPrevious = &Entry;
		}
	}
	auto Publish = [&](const std::vector<vec2> &Path, const std::vector<PfHookSeg> &Segments) {
		if(Context.LivePrefix && Cancelled(Context))
			return;
		std::lock_guard<std::mutex> Lock(*Context.pDataMutex);
		if(Context.LivePrefix && Cancelled(Context))
			return;
		if(Context.LegacyPreview)
		{
			m_PfVPath = Path;
			m_PfVHookSegs = Segments;
		}
		if(Context.pPreviewPath)
		{
			if(Context.pPreviewMutex && Context.pPreviewMutex != Context.pDataMutex)
			{
				std::lock_guard<std::mutex> PreviewLock(*Context.pPreviewMutex);
				*Context.pPreviewPath = Path;
			}
			else
				*Context.pPreviewPath = Path;
		}
	};
	// A single frontier retains both unarmed movement and simulated boosts.
	const bool SpeedPass = !Context.LivePrefix;
	const double TimeLimitSec = Context.LivePrefix ? 90.0 : 120.0 + 12.0 * pf_clamp(Context.Effort, 0, 5);
	const uint64_t ExpansionCap = 900000;
	auto &Out = Refined;
	{
		std::lock_guard<std::mutex> Lock(*Context.pDataMutex);
		PfNodeStoreReset(*Context.pSearch);
		*Context.pExpandCount = 0;
		Context.pBestH->store(1e20f, std::memory_order_relaxed);
		*Context.pRootH = 1e20f;
	}
	Publish({}, {});
	if(Cancelled(Context))
	{
		PfSearchLog(Storage(), "ordinary pass weapon=%d cancelled before start", 1);
		return false;
	}
	const auto Began = TClock::now();
	auto pRootWorld = std::make_shared<CGameWorld>();
	if(!pRootWorld->CopyWorldForSimulation(*Context.pBaseWorld))
		return false;
	CCharacter *pRootCharacter = pRootWorld->GetCharacterById(Context.LocalID);
	const CCollision *pCollision = pRootWorld->Collision();
	if(!pRootCharacter || !pCollision || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0 ||
		pCollision->GetWidth() > std::numeric_limits<int>::max() / pCollision->GetHeight() ||
		pRootWorld->GameTick() != Context.SimStartTick)
		return false;
	if((Context.pForbiddenGrid || (!Context.TargetValid && Context.pCustomFinishGrid)) &&
		(Context.MapWidth != pCollision->GetWidth() || Context.MapHeight != pCollision->GetHeight()))
		return false;
	const CCharacterCore &Core = *pRootCharacter->Core();
	const auto Finite = [](vec2 Value) {
		return std::isfinite(Value.x) && std::isfinite(Value.y) && std::abs(Value.x) < 1e7f && std::abs(Value.y) < 1e7f;
	};
	if(Context.TargetValid && (!Finite(Context.TargetPoint) || !std::isfinite(Context.GoalRadius) ||
					  Context.GoalRadius < 0.0f || Context.GoalRadius >= 1e7f))
		return false;
	if(!Finite(Core.m_Pos) || !Finite(Core.m_Vel) || !Finite(Core.m_HookPos) || !Finite(Core.m_HookDir) ||
		!Finite(pRootCharacter->m_PrevPos) || distance(pRootCharacter->m_PrevPos, Core.m_Pos) > 1000000.0f ||
		std::abs(Core.m_Vel.x) > 100000 || std::abs(Core.m_Vel.y) > 100000 ||
		std::abs(Core.m_HookDir.x) > 100000 || std::abs(Core.m_HookDir.y) > 100000 ||
		Core.m_ActiveWeapon < 0 || Core.m_ActiveWeapon >= NUM_WEAPONS ||
		Core.m_Jumps != 2 || Core.m_EndlessJump || Core.m_EndlessHook || Core.m_Super || Core.m_Invincible ||
		(Context.LivePrefix && Core.m_Jetpack) || Core.HookedPlayer() >= 0 || Core.m_ActiveWeapon == WEAPON_NINJA || Core.m_aWeapons[WEAPON_NINJA].m_Got ||
		pRootCharacter->m_FreezeTime != Context.RootFreeze || Core.m_Pos != Context.RootCore.Pos || Core.m_Vel != Context.RootCore.Vel ||
		Core.m_HookPos != Context.RootCore.HookPos || Core.m_HookDir != Context.RootCore.HookDir ||
		Core.m_HookTick != Context.RootCore.HookTick || Core.m_HookState != Context.RootCore.HookState ||
		Core.m_Jumped != Context.RootCore.Jumped || Core.m_JumpedTotal != Context.RootJumpedTotal)
		return false;
	CCharacterFullState RootCharacter;
	pRootCharacter->SaveFullState(&RootCharacter);
	if(RootCharacter.m_QueuedWeapon != -1)
		return false;
	CNetObj_PlayerInput Counters{};
	const auto &Latest = RootCharacter.m_LatestInput;
	// Releasing fire and holding weapon cycles must retain all six protocol bits.
	constexpr int CounterMask = 0x3f;
	Counters.m_Fire = ((Latest.m_Fire & CounterMask) + (Latest.m_Fire & 1)) & CounterMask;
	Counters.m_NextWeapon = Latest.m_NextWeapon & CounterMask;
	Counters.m_PrevWeapon = Latest.m_PrevWeapon & CounterMask;
	Counters.m_PlayerFlags = PLAYERFLAG_PLAYING;
	SMotion Root;
	Root.m_FireCounter = Counters.m_Fire;
	if(!Capture(*pRootWorld, Context.LocalID, Root) || !CPhase(*pCollision, Context).Apply(Root))
		return false;
	Context.RootCore.JumpedTotal = Root.m_JumpedTotal;
	CGuide Guide(*pCollision, Context);
	if(!Guide.HasGoal() && Root.m_Finish < 0)
		return false;
	std::vector<SPickupTarget> PickupTargets;
	for(CEntity *pEnt = pRootWorld->FindFirst(CGameWorld::ENTTYPE_PICKUP); pEnt; pEnt = pEnt->TypeNext())
	{
		const CPickup *pPickup = static_cast<const CPickup *>(pEnt);
		if(pPickup->Type() != POWERUP_WEAPON || pPickup->m_Layer == LAYER_SWITCH)
			continue;
		const int Weapon = pPickup->Subtype();
		if(Weapon == WEAPON_SHOTGUN || Weapon == WEAPON_GRENADE || Weapon == WEAPON_LASER)
		{
			// A pickup in the approach corridor can be close to the finish.
			if(Guide.Distance(pPickup->m_Pos) >= 1e19f)
				continue;
			if(!Context.LivePrefix && Weapon == WEAPON_LASER)
				continue; // Laser unfreezes; this search rejects frozen states.
			PickupTargets.push_back({pPickup->m_Pos, Weapon});
		}
	}
	const auto Cost = [](const SMotion &State) { return (float)State.m_Tick; };
	const auto Rank = [&](const SMotion &State) {
		const vec2 Pos = Position(State);
		const float Distance = Guide.Distance(Pos);
		const float Along = dot(Velocity(State), Guide.Flow(Pos));
		if(SpeedPass && Context.Effort >= 4)
		{
			// Preserve momentum through bends while prioritizing progress toward
			// the exit. Distance and elapsed ticks still penalize detours.
			const float Forward = std::clamp(Along, -12.0f, 42.0f);
			const float BrakeCost = Forward > 4.0f && HookBrakes(State) ? 2.0f : 0.0f;
			float Forecast = 0.0f;
			bool Launch = false;
			if(Context.Effort == 5)
			{
				// Compare predicted progress to straight-line motion. Bound the
				// estimate near walls: steering during the flight remains possible.
				const vec2 V = Velocity(State);
				const vec2 Future = Pos + V * 9.0f + vec2(0, 22.5f);
				const float Advance = std::clamp(Distance - Guide.Distance(Future), -80.0f, 320.0f);
				// Favor the predicted landing point through the first three seconds.
				Launch = State.m_Start < 0 ? State.m_Tick < 80 : State.m_Tick - State.m_Start < 150;
				Forecast = (Launch ? 0.08f : 0.042f) * (9.0f * Forward - Advance);
				Forecast += State.m_Risk - 0.16f * State.m_HookLead;
				if(Guide.NearFreeze(Pos, Pos + V * 4.0f + vec2(0, 5), 12.0f))
					Forecast += 8.0f;
				// Give the launch a bounded window to build speed at the wall.
				if(State.m_Start < 0 && State.m_Tick < 80)
					Forecast -= (1.0f - State.m_Tick / 80.0f) * (Forward - 18.0f);
			}
			return Cost(State) + Forecast + Distance * 0.105f - Forward * (Launch ? 0.9f : 0.95f) - (Launch ? 0.7f : 0.72f) * length(Velocity(State)) +
				BrakeCost + 2.0f * State.m_SlowTicks - 0.10f * State.m_PendingGain - 0.055f * PickupPotential(State, PickupTargets);
		}
		const float Projected = std::clamp(Along, -24.0f, SpeedPass ? 29.0f : 24.0f);
		const float Base = Cost(State) + (Distance - (SpeedPass ? 12.0f : 16.0f) * Projected) * 0.1f;
		if(Context.LivePrefix)
			return Base - 0.25f * WeaponBonus(State) - 0.5f * PickupPotential(State, PickupTargets);
		// Only bias the approach to a nearby pickup. A shot earns no points.
		const float BrakeCost = SpeedPass && Projected > 4.0f && HookBrakes(State) ? 2.0f : 0.0f;
		return Base + BrakeCost - 0.055f * PickupPotential(State, PickupTargets);
	};
	std::deque<SRecord> History(1);
	std::unordered_map<SKey, float, SKeyHash> Best;
	Best.reserve(1000000);
	std::multiset<SFront, SFrontCompare> Frontier;
	Frontier.insert({Root, Key(Root), Rank(Root), Cost(Root), 0, pRootWorld});
	Best[Key(Root)] = Cost(Root);
	int Endpoint = 0;
	SMotion End = Root;
	auto pEndWorld = pRootWorld;
	bool Found = Root.m_Finish >= 0;
	// Keep elapsed cost for the frontier. At maximum effort compare complete
	// races from the first crossing, which cannot reset on a second pass.
	int BestRace = Found ? Root.m_Tick - (Context.LivePrefix ? WeaponBonus(Root) : 0) : std::numeric_limits<int>::max();
	float BestDistance = Guide.Distance(Position(Root));
	uint64_t Expanded = 0, ExpansionLimit = ExpansionCap;
	bool TimedOut = false;
	const int Effort = pf_clamp(Context.Effort, 0, 5);
	const int Performance = pf_clamp(Context.Performance, 1, SpeedPass && std::thread::hardware_concurrency() <= 2 ? 75 : 100);
	*Context.pRootH = BestDistance;
	Context.pBestH->store(BestDistance, std::memory_order_relaxed);
	auto Preview = [&]() {
		if(Context.LivePrefix)
		{
			PfChunkResult Verified;
			if(!Verify(Context, *pRootWorld, Root, Counters, RootCharacter.m_NumInputs, History, Endpoint, End, *pEndWorld, Verified))
				return;
			if(Context.pOwner)
				Context.pOwner->RtPfPublishVerifiedPrefix(Context, Verified);
			Publish(Verified.traj, Verified.hookSegs);
			return;
		}
		std::vector<int> Chain;
		if(!BuildChain(History, Endpoint, Chain))
			return;
		std::vector<vec2> Path{Position(Root)};
		std::vector<PfHookSeg> Segments;
		int PreviousHookState = Root.m_Net.m_HookState;
		for(int Index : Chain)
		{
			const SRecord &Record = History[Index];
			for(int Tick = 0; Tick < Record.m_Hold; ++Tick)
			{
				const auto &Net = Record.m_aSamples[Tick].m_Net;
				const vec2 Pos(Net.m_X, Net.m_Y);
				Path.push_back(Pos);
				if(PreviousHookState != HOOK_GRABBED && Net.m_HookState == HOOK_GRABBED)
					Segments.push_back({Pos, vec2(Net.m_HookX, Net.m_HookY)});
				PreviousHookState = Net.m_HookState;
			}
		}
		Publish(Path, Segments);
	};
	std::vector<CNetObj_PlayerInput> RequiredPrefix;
	std::vector<int> PrefixChain;
	using TLayer = std::vector<SFront>;
	std::deque<TLayer> Layers;
	const float InfoRootDistance = Guide.Distance(Position(Root));
	auto InfoNext = TClock::now();
	auto PublishInfo = [&](const CNativePool *pPool = nullptr, const CGameWorld *pParent = nullptr, uint64_t ActionBytes = 0) {
		if(Context.InfoRunId == 0)
			return;
		SPfUiStats Stats;
		Stats.RunId = Context.InfoRunId;
		Stats.Running = true;
		Stats.Nodes = History.size();
		Stats.Expansions = Expanded;
		RouteInfo(Stats, End, Endpoint >= 0, Found, InfoRootDistance, Guide.Distance(Position(End)));
		uint64_t Bytes = PfInfoRetainedBytes(Context.LivePrefix) + sizeof(History) + History.size() * sizeof(SRecord) +
				 Guide.MemoryUsage() + sizeof(Best) + Best.bucket_count() * 2 * sizeof(void *) +
				 Best.size() * (sizeof(decltype(Best)::value_type) + 2 * sizeof(void *)) +
				 sizeof(Frontier) + Frontier.size() * (sizeof(SFront) + 4 * sizeof(void *)) +
				 RequiredPrefix.capacity() * sizeof(CNetObj_PlayerInput) + PrefixChain.capacity() * sizeof(int) + ActionBytes;
		// Charge shared collision/tuning once in the captured model, then only
		// each world's owned storage. Deduplicate endpoint/root/frontier/results.
		std::set<const CGameWorld *> Worlds{Context.pBaseWorld};
		auto WorldBytes = [&](const CGameWorld &World) -> uint64_t {
			if(!Worlds.insert(&World).second)
				return 0;
			// Native container nodes and shared_ptr bookkeeping are portable
			// estimates; vector capacities and entity object sizes are measured.
			return World.SimulationMemoryUsageComparedTo(*Context.pBaseWorld) + 2 * sizeof(void *);
		};
		Bytes += WorldBytes(*pRootWorld) + WorldBytes(*pEndWorld);
		for(const SFront &Front : Frontier)
			Bytes += WorldBytes(*Front.m_pWorld);
		for(const auto &Layer : Layers)
		{
			Bytes += Layer.capacity() * sizeof(SFront);
			for(const auto &Node : Layer)
				Bytes += WorldBytes(*Node.m_pWorld);
		}
		if(pParent)
			Bytes += WorldBytes(*pParent);
		if(pPool)
			Bytes += pPool->MemoryUsage(WorldBytes);
		Stats.MemoryBytes = Bytes;
		Stats.RawMemoryBytes = Bytes; // This native kernel owns no compressed blocks.
		PfInfoPublish(Context.LivePrefix, Stats);
		InfoNext = TClock::now() + std::chrono::milliseconds(250);
	};
	bool PrefixInitialized = false;
	auto RtAbort = [&]() {
		RtFailed = true;
		if(Context.pOwner)
		{
			std::lock_guard<std::mutex> Lock(Context.pOwner->m_RtPfDataMutex);
			if(!Cancelled(Context) && !Context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) &&
				RtEpoch == Context.pOwner->m_RtPfEpoch && Context.SimStartTick == Context.pOwner->m_RtPfAnchorTick)
				Context.pOwner->m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
		}
		return false;
	};
	auto Compatible = [&](int Record, const SMotion &State) {
		return State.m_Tick >= 0 && (size_t)State.m_Tick >= RequiredPrefix.size() &&
		       MatchesPrefix(History, Record, Counters, RequiredPrefix, PrefixChain);
	};
	auto SyncRequiredPrefix = [&]() {
		if(!Context.LivePrefix || !Context.pOwner)
			return true;
		std::vector<CNetObj_PlayerInput> Required;
		bool Valid = true;
		{
			CBotNet &Owner = *Context.pOwner;
			std::lock_guard<std::mutex> Lock(Owner.m_RtPfDataMutex);
			if(Cancelled(Context) || Owner.m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
				Owner.m_RtPfFreshRootRequested.load(std::memory_order_relaxed) || RtEpoch != Owner.m_RtPfEpoch ||
				Context.SimStartTick != Owner.m_RtPfAnchorTick)
			{
				RtFailed = true;
				return false;
			}
			const int Played = Owner.m_RtPfPlayIdx;
			Valid = Owner.m_RtPfInputs.size() <= (size_t)std::numeric_limits<int>::max() &&
				Played >= 0 && (size_t)Played <= Owner.m_RtPfInputs.size();
			if(Valid)
			{
				const int Protected = Owner.m_RtPfReady ?
							      (int)std::min<int64_t>((int64_t)Owner.m_RtPfInputs.size(), (int64_t)Played + std::max(0, Context.RtCommitTicks)) :
							      Played;
				Required.assign(Owner.m_RtPfInputs.begin(), Owner.m_RtPfInputs.begin() + Protected);
			}
		}
		if(!Valid)
			return RtAbort();
		if(PrefixInitialized && Required.size() == RequiredPrefix.size() &&
			std::equal(Required.begin(), Required.end(), RequiredPrefix.begin(), PfNativeSameInput))
			return true;
		for(const CNetObj_PlayerInput &Input : Required)
		{
			SAction Action;
			Action.m_X = (int16_t)Input.m_TargetX;
			Action.m_Y = (int16_t)Input.m_TargetY;
			Action.m_Direction = (int8_t)Input.m_Direction;
			Action.m_Jump = (uint8_t)Input.m_Jump;
			Action.m_Hook = (uint8_t)Input.m_Hook;
			if(!PfNativeSameInput(Action.Input(Counters), Input))
				return RtAbort();
		}
		RequiredPrefix = std::move(Required);
		PrefixInitialized = true;
		for(auto It = Frontier.begin(); It != Frontier.end();)
		{
			if(!Compatible(It->m_Record, It->m_State))
				It = Frontier.erase(It);
			else
				++It;
		}
		const bool KeepEndpoint = Compatible(Endpoint, End);
		if(!KeepEndpoint)
		{
			if(Found)
				ExpansionLimit = ExpansionCap;
			Found = false;
			BestRace = std::numeric_limits<int>::max();
			Endpoint = -1;
			pEndWorld = pRootWorld;
		}
		if(Frontier.empty() && !Found)
		{
			CNativeSimulation Follow(Context, RootCharacter.m_NumInputs);
			if(Cancelled(Context) || !Follow.Restore(*pRootWorld))
				return RtAbort();
			SMotion State = Root;
			int Record = 0;
			for(const CNetObj_PlayerInput &Input : RequiredPrefix)
			{
				if(Cancelled(Context) || !Follow.Step(State, Input) || History.size() >= (size_t)std::numeric_limits<int>::max())
					return RtAbort();
				SAction Action;
				Action.m_X = (int16_t)Input.m_TargetX;
				Action.m_Y = (int16_t)Input.m_TargetY;
				Action.m_Direction = (int8_t)Input.m_Direction;
				Action.m_Jump = (uint8_t)Input.m_Jump;
				Action.m_Hook = (uint8_t)Input.m_Hook;
				std::array<SSample, 5> Samples{};
				Samples[0] = {State.m_Net, State.m_JumpedTotal};
				History.push_back({Record, Action, 1, Samples});
				Record = (int)History.size() - 1;
			}
			auto pWorld = Follow.Snapshot();
			if(!pWorld)
				return RtAbort();
			Frontier.insert({State, Key(State), Rank(State), Cost(State), Record, pWorld});
			Endpoint = Record;
			End = State;
			pEndWorld = std::move(pWorld);
			Found = State.m_Finish >= 0;
			BestRace = Found ? State.m_Tick - (Context.LivePrefix ? WeaponBonus(State) : 0) : std::numeric_limits<int>::max();
		}
		Best.clear();
		for(const SFront &Front : Frontier)
		{
			auto [It, Inserted] = Best.emplace(Front.m_Key, Front.m_Cost);
			if(!Inserted && Front.m_Cost < It->second)
				It->second = Front.m_Cost;
		}
		BestDistance = Endpoint >= 0 ? Guide.Distance(Position(End)) : 1e20f;
		for(const SFront &Front : Frontier)
		{
			const float Distance = Guide.Distance(Position(Front.m_State));
			if(!Found && (Endpoint < 0 || Distance < BestDistance))
			{
				Endpoint = Front.m_Record;
				End = Front.m_State;
				pEndWorld = Front.m_pWorld;
			}
			BestDistance = std::min(BestDistance, Distance);
		}
		Context.pBestH->store(BestDistance, std::memory_order_relaxed);
		Preview();
		return true;
	};
	if(!SyncRequiredPrefix())
		return false;
	if(!PrefixInitialized)
		Preview();
	PublishInfo();
	// Join helpers before verifying or exposing the final package. Checkpoints
	// outside the bounded frontier are retained only for the current endpoint.
	if(!Found)
	{
		CNativePool Pool(Context, Counters, RootCharacter.m_NumInputs, SpeedPass, Guide);
		CNativeSimulation Probe(Context, RootCharacter.m_NumInputs);
		// Try a running launch before a nearby start gate. Keep the ordinary
		// root available if the gate or the landing cannot be reached safely.
		if(SpeedPass && Effort == 5 && Root.m_Start < 0 && Root.m_ActiveWeapon == WEAPON_GRENADE &&
			Root.m_ReloadTimer == 0 && length(Core.m_Vel) < 1.0f && !Context.TargetValid && !Context.pCustomFinishGrid)
		{
			int Gate = 0;
			for(int X = 96; X <= 1120 && !Gate; X += 32)
			{
				const int I = pCollision->GetPureMapIndex(Core.m_Pos + vec2(X, 0));
				if(pCollision->GetTileIndex(I) == TILE_START || pCollision->GetFrontTileIndex(I) == TILE_START)
					Gate = X;
			}
			float BestExit = 0.0f;
			std::vector<SRecord> Steps, Launch;
			SMotion Exit;
			std::shared_ptr<CGameWorld> pExit;
			// Sweep hook timing, reload delay, backshot slope and floor anchor.
			constexpr int HookTimings = 10, FireTimings = 6, Slopes = 5, Anchors = 4;
			for(int Trial = 0; Gate && Trial < HookTimings * FireTimings * Slopes * Anchors && !Cancelled(Context); ++Trial)
			{
				if(!Probe.Restore(*pRootWorld))
					break;
				SMotion S = Root;
				Steps.clear();
				const int Hook = 2 + Trial % HookTimings;
				const int Fire = 25 + Trial / HookTimings % FireTimings;
				const int Angle = 150 + Trial / (HookTimings * FireTimings) % Slopes * 110;
				const int Aim = 55 + Trial / (HookTimings * FireTimings * Slopes) * 24;
				bool Grabbed = false;
				for(int T = 0; T < 95 && S.m_Finish < 0; ++T)
				{
					SAction A;
					A.m_Direction = 1;
					A.m_Hook = T >= Hook && T < Hook + 10;
					A.m_Fire = T == 0 || T == Fire;
					A.m_X = T == Fire ? -1000 : 1000;
					A.m_Y = T == 0 ? 0 : T == Fire ? Angle : Aim;
					A.m_FireCounter = (S.m_FireCounter + ((S.m_FireCounter & 1) != A.m_Fire)) & 63;
					const vec2 Prev = Position(S);
					if(!Probe.Step(S, A.Input(Counters)) || Guide.NearFreeze(Prev, Position(S), 10.0f))
						break;
					Grabbed |= S.m_Net.m_HookState == HOOK_GRABBED;
					if(T == Hook + 10 && !Grabbed)
						break;
					Steps.push_back({0, A, 1, {}});
					Steps.back().m_aSamples[0] = {S.m_Net, S.m_JumpedTotal};
					if(S.m_Start < 0)
						continue;
					const float Speed = Velocity(S).x;
					if(Speed > 24 && Speed > BestExit && S.m_Finish < 0 && S.m_aShots[WEAPON_GRENADE] >= 2)
					{
						BestExit = Speed;
						Exit = S;
						Launch = Steps;
						pExit = Probe.Snapshot();
					}
					break;
				}
			}
			if(pExit)
			{
				Exit.m_RunningStart = true;
				int Record = 0;
				for(auto &Step : Launch)
				{
					Step.m_Parent = Record;
					History.push_back(Step);
					Record = (int)History.size() - 1;
				}
				Frontier.insert({Exit, Key(Exit), Rank(Exit), Cost(Exit), Record, pExit});
				Best[Key(Exit)] = Cost(Exit);
			}
		}
		// After a running start compare arrivals at equal game ticks. Keep
		// distinct lines through a bend, including slower entries with ammo ready.
		if(!Frontier.empty() && Frontier.begin()->m_State.m_RunningStart && !Found)
		{
			struct SCandidate
			{
				float m_Rank;
				SMotion m_State;
				const SFront *m_pParent;
				SAction m_Action;
			};
			constexpr int Width = 36, Stride = 4;
			int Retries = 0, Stale = 0;
			float Weight = 6.0f, Closest = 1e9f;
			Layers.push_back({*Frontier.begin()});
			std::vector<SCandidate> Candidates;
			auto Roll = [&](const SFront &Parent, SAction Action, SMotion &S, int *pRecord) {
				S = Parent.m_State;
				if(!Probe.Restore(*Parent.m_pWorld))
					return false;
				for(int T = 0; T < Stride; ++T)
				{
					const float Speed = length(Velocity(S));
					const vec2 P = Position(S);
					if(T == 1 && Action.m_Fire)
					{
						Action.m_Fire = 0;
						Action.m_FireCounter = (Action.m_FireCounter + 1) & 63;
					}
					if(!Probe.Step(S, Action.Input(Counters)) || length(Velocity(S)) < 9.0f || distance(P, Position(S)) < 9.0f ||
						Speed - length(Velocity(S)) > 10.0f || Guide.NearFreeze(P, Position(S), 8.0f))
						return false;
					if(pRecord)
					{
						History.push_back({*pRecord, Action, 1, {}});
						History.back().m_aSamples[0] = {S.m_Net, S.m_JumpedTotal};
						*pRecord = (int)History.size() - 1;
					}
					if(S.m_Finish >= 0)
						break;
				}
				return true;
			};
			while(!Found && !Cancelled(Context) && Expanded < ExpansionLimit)
			{
				const auto Begin = TClock::now();
				if(std::chrono::duration<double>(Begin - Began).count() >= TimeLimitSec)
				{
					TimedOut = true;
					break;
				}
				const float Remaining = Guide.Distance(Position(Layers.back().front().m_State));
				if(Remaining < Closest - 20)
				{
					Stale = 0;
					Closest = Remaining;
				}
				else
					++Stale;
				Candidates.clear();
				for(const auto &Parent : Layers.back())
				{
					if(Cancelled(Context))
						break;
					++Expanded;
					const auto &S = Parent.m_State;
					auto Choices = Actions(S, *pCollision, false);
					const int Dir = Guide.Flow(Position(S)).x > 0 ? 1 : -1;
					if(!S.m_ReloadTimer && S.m_ActiveWeapon == WEAPON_GRENADE && S.m_aAmmo[WEAPON_GRENADE] != 0)
						for(int I = 0; I < 32; ++I)
						{
							const float Angle = I * pi / 16;
							SAction Shot;
							Shot.m_Direction = Dir;
							Shot.m_Fire = 1;
							Shot.m_X = round_to_int(cosf(Angle) * 1000);
							Shot.m_Y = round_to_int(sinf(Angle) * 1000);
							Shot.m_Hook = S.m_Net.m_HookState == HOOK_GRABBED && !HookBrakes(S);
							Choices.push_back(Shot);
						}
					for(auto A : Choices)
					{
						if(A.m_Hook && A.m_Direction != Dir && S.m_Net.m_HookState == HOOK_IDLE)
							continue;
						A.m_FireCounter = (S.m_FireCounter + A.m_Fire) & 63;
						SMotion Child;
						if(!Roll(Parent, A, Child, nullptr))
							continue;
						const vec2 P = Position(Child), V = Velocity(Child);
						const float D = Guide.Distance(P), Speed = length(V);
						const float Ahead = std::clamp(D - Guide.Distance(P + V * 6.0f + vec2(0, 10)), -60.0f, 200.0f);
						float Score = D - Weight * (0.42f * dot(V, Guide.Flow(P)) + 0.58f * Speed) - 0.38f * Ahead +
							std::max(0.0f, 13 - Speed) * 5 + Child.m_ReloadTimer * 0.85f;
						if(Guide.NearFreeze(P, P + V * 3.0f, 7))
							Score += 38;
						if(Child.m_Finish >= 0)
							Score = -10000 + Child.m_Tick;
						Candidates.push_back({Score, Child, &Parent, A});
					}
				}
				*Context.pExpandCount = (int)Expanded;
				std::sort(Candidates.begin(), Candidates.end(), [](const auto &A, const auto &B) { return A.m_Rank < B.m_Rank; });
				TLayer Next;
				for(const auto &C : Candidates)
				{
					if(std::any_of(Next.begin(), Next.end(), [&](const SFront &N) {
						return distance(Position(N.m_State), Position(C.m_State)) < 19 && distance(Velocity(N.m_State), Velocity(C.m_State)) < 3.8f &&
							std::abs(N.m_State.m_ReloadTimer - C.m_State.m_ReloadTimer) < 14;
					}))
						continue;
					int Record = C.m_pParent->m_Record;
					SMotion S;
					if(!Roll(*C.m_pParent, C.m_Action, S, &Record))
						continue;
					auto World = Probe.Snapshot();
					if(!World)
						continue;
					Next.push_back({S, Key(S), C.m_Rank, Cost(S), Record, World});
					const float D = Guide.Distance(Position(S));
					if(S.m_Finish >= 0 || D < BestDistance)
					{
						Found = S.m_Finish >= 0;
						BestDistance = D;
						Context.pBestH->store(D, std::memory_order_relaxed);
						Endpoint = Record;
						End = S;
						pEndWorld = World;
					}
					if(Found || Next.size() >= Width)
						break;
				}
				if(Next.empty() || Stale > 16)
				{
					// Reconsider a local turn, retaining the simulated approach.
					if(++Retries > 35)
						break;
					Layers.resize(std::max(1, (int)Layers.size() - 7 - Retries % 9));
					Stale = 0;
					Closest = 1e9f;
					Weight = 2.5f + (Retries * 7 % 15) * 0.5f;
				}
				else
					Layers.push_back(std::move(Next));
				if(Layers.size() > 26)
					Layers.pop_front();
				if(TClock::now() >= InfoNext)
				{
					Preview();
					PublishInfo(&Pool, nullptr, Candidates.capacity() * sizeof(SCandidate));
					InfoNext = TClock::now() + std::chrono::milliseconds(250);
				}
				if(Performance < 100)
				{
					const auto Now = TClock::now();
					const auto Until = Now + (Now - Begin) * (100 - Performance) / Performance;
					while(!Cancelled(Context) && TClock::now() < Until)
						std::this_thread::sleep_until(std::min(Until, TClock::now() + std::chrono::milliseconds(2)));
				}
			}
			if(!Found && End.m_RunningStart)
			{
				// Continue from the furthest verified checkpoint with ordinary steering.
				End.m_RunningStart = false;
				Frontier.insert({End, Key(End), Rank(End), Cost(End), Endpoint, pEndWorld});
				Best[Key(End)] = Cost(End);
			}
			Layers.clear();
		}
		bool Complete = Found;
		while(!Complete && !TimedOut && (!Frontier.empty() || (Context.LivePrefix && Context.pOwner)) && Expanded < ExpansionLimit && !Cancelled(Context))
		{
			if(!SyncRequiredPrefix() || Frontier.empty())
				break;
			if((Expanded & 127) == 0 && std::chrono::duration<double>(TClock::now() - Began).count() >= TimeLimitSec)
			{
				TimedOut = true;
				break;
			}
			const auto WorkBegan = Performance < 100 ? TClock::now() : TClock::time_point{};
			auto It = Frontier.begin();
			SFront Parent = *It;
			Frontier.erase(It);
			if(Context.LivePrefix && Context.pOwner && !Compatible(Parent.m_Record, Parent.m_State))
				continue;
			const auto BestIt = Best.find(Parent.m_Key);
			if(BestIt != Best.end() && BestIt->second < Parent.m_Cost - 0.001f)
				continue;
			++Expanded;
			*Context.pExpandCount = (int)Expanded;
			auto CandidateActions = Actions(Parent.m_State, *Parent.m_pWorld->Collision(), Context.LivePrefix);
			if(SpeedPass && Effort == 5)
				AddCornerHooks(CandidateActions, Parent, Guide, Probe, Counters, Context);
			if(!Context.LivePrefix)
				AddBoost(CandidateActions, Parent, Guide, Probe, Counters, Context);
			// Save the protocol counter in history so search, verification and TAS
			// see the same press/release edges, including 63 -> 0 wraparound.
			if(!Context.LivePrefix)
			{
				const int Previous = Parent.m_State.m_FireCounter;
				for(auto &Action : CandidateActions)
					Action.m_FireCounter = (Previous + ((Previous & 1) != Action.m_Fire)) & 0x3f;
			}
			const bool FrontierFull = Frontier.size() >= 512;
			const float WorstRank = FrontierFull ? Frontier.rbegin()->m_Rank : 0.0f;
			const bool BatchComplete = Pool.Run(Parent, CandidateActions, Best, Rank, FrontierFull, WorstRank);
			for(size_t Index = 0; Index < CandidateActions.size(); ++Index)
			{
				SChild &Child = Pool.Result(Index);
				if(!Child.m_Valid)
					continue;
				const float Distance = Guide.Distance(Position(Child.m_State));
				if(Child.m_State.m_Finish >= 0)
				{
					const bool TimedFinish = SpeedPass && Effort == 5 && Child.m_State.m_Start >= 0 &&
						Child.m_State.m_RaceFinish == Child.m_State.m_Finish;
					const int RaceTicks = TimedFinish ? Child.m_State.m_RaceFinish - Child.m_State.m_Start : Child.m_State.m_Tick;
					const int Objective = RaceTicks - (Context.LivePrefix ? WeaponBonus(Child.m_State) : 0);
					if(!Found)
						ExpansionLimit = std::min(ExpansionLimit, Expanded + (Context.LivePrefix ? Expanded * Effort / 2 : uint64_t(64) * Effort));
					if(!Found || Objective < BestRace)
					{
						History.push_back({Parent.m_Record, CandidateActions[Index], (uint8_t)Child.m_Hold, Child.m_aSamples});
						Endpoint = (int)History.size() - 1;
						End = Child.m_State;
						pEndWorld = std::move(Child.m_pWorld);
						BestRace = Objective;
					}
					Found = true;
					if(Effort <= 0)
					{
						Complete = true;
						break;
					}
					continue;
				}
				if(Distance >= 1e19f)
					continue;
				const SKey ChildKey = Key(Child.m_State);
				const float ChildCost = Cost(Child.m_State);
				auto Existing = Best.find(ChildKey);
				if(Existing != Best.end() && Existing->second <= ChildCost)
					continue;
				const float ChildRank = Rank(Child.m_State);
				if(Frontier.size() >= 512 && ChildRank >= Frontier.rbegin()->m_Rank)
					continue;
				if(Existing == Best.end())
					Best.emplace(ChildKey, ChildCost);
				else
					Existing->second = ChildCost;
				History.push_back({Parent.m_Record, CandidateActions[Index], (uint8_t)Child.m_Hold, Child.m_aSamples});
				const int Record = (int)History.size() - 1;
				const auto Inserted = Frontier.insert({Child.m_State, ChildKey, ChildRank, ChildCost, Record, std::move(Child.m_pWorld)});
				if(Distance < BestDistance)
				{
					BestDistance = Distance;
					Context.pBestH->store(Distance, std::memory_order_relaxed);
					if(!Found)
					{
						Endpoint = Record;
						End = Child.m_State;
						pEndWorld = Inserted->m_pWorld;
					}
				}
				if(Frontier.size() > 512)
				{
					const auto Worst = std::prev(Frontier.end());
					const auto Entry = Best.find(Worst->m_Key);
					if(Entry != Best.end() && Entry->second == Worst->m_Cost)
						Best.erase(Entry);
					Frontier.erase(Worst);
				}
			}
			if(!SyncRequiredPrefix())
				break;
			if(Context.LivePrefix && !Found)
				Complete = false;
			if(Expanded <= 8 || (Expanded & 255) == 0 || Complete)
				Preview();
			if(Context.InfoRunId && (Complete || TClock::now() >= InfoNext))
				PublishInfo(&Pool, Parent.m_pWorld.get(), CandidateActions.capacity() * sizeof(SAction));
			if(Complete || !BatchComplete)
				break;
			if(Performance < 100)
			{
				const auto WorkEnded = TClock::now();
				const double WorkSeconds = std::chrono::duration<double>(WorkEnded - WorkBegan).count();
				const auto RestUntil = WorkEnded + std::chrono::duration_cast<TClock::duration>(std::chrono::duration<double>(WorkSeconds * (100 - Performance) / Performance));
				while(!Cancelled(Context) && TClock::now() < RestUntil &&
					std::chrono::duration<double>(TClock::now() - Began).count() < TimeLimitSec)
					std::this_thread::sleep_until(std::min(RestUntil, TClock::now() + std::chrono::milliseconds(2)));
			}
		}
	}
	for(;;)
	{
		if(!SyncRequiredPrefix() || RtFailed)
		{
			Out = PfChunkResult{};
			return false;
		}
		const int VerifiedEndpoint = Endpoint;
		if(!Verify(Context, *pRootWorld, Root, Counters, RootCharacter.m_NumInputs, History, Endpoint, End, *pEndWorld, Out))
		{
			if(Context.LivePrefix && Cancelled(Context))
			{
				Out = PfChunkResult{};
				return false;
			}
			Publish({}, {});
			dbg_msg("pathfinder", "ordinary route rejected: full native replay differs from the search route");
			PfSearchLog(Storage(), "ordinary route rejected: full replay differs (weapon=%d)", 1);
			return false;
		}
		if(!Context.LivePrefix || !Context.pOwner)
			break;
		if(!SyncRequiredPrefix() || RtFailed)
		{
			Out = PfChunkResult{};
			return false;
		}
		if(Endpoint == VerifiedEndpoint && Compatible(Endpoint, End))
			break;
		Out = PfChunkResult{};
		if(std::chrono::duration<double>(TClock::now() - Began).count() >= TimeLimitSec)
		{
			TimedOut = true;
			return RtAbort();
		}
	}
	if(Context.LivePrefix && Cancelled(Context))
	{
		Out = PfChunkResult{};
		return false;
	}
	Context.GoalIdx = Out.reachedFinish ? 0 : -1;
	Publish(Out.traj, Out.hookSegs);
	if(Context.LivePrefix && Cancelled(Context))
	{
		Context.GoalIdx = -1;
		Out = PfChunkResult{};
		return false;
	}
	PublishInfo();
	const int OutBonus = Context.LivePrefix ? WeaponBonus(End) : 0;
	const double Elapsed = std::chrono::duration<double>(TClock::now() - Began).count();
	dbg_msg("pathfinder", "ordinary search: %d threads, %llu expansions, %zu inputs, finish=%d, race=%.2f, generation=%.3f",
		pf_clamp(Context.Threads, 1, 32), (unsigned long long)Expanded, Out.inputs.size(), Out.reachedFinish,
		End.m_Start >= 0 && End.m_Finish >= 0 ? (End.m_Finish - End.m_Start) / 50.0 : -1.0,
		Elapsed);
	const char *pReason = "stopped";
	if(Out.reachedFinish)
		pReason = "finish";
	else if(Cancelled(Context))
		pReason = "cancelled";
	else if(TimedOut)
		pReason = "timeout";
	else if(Frontier.empty())
		pReason = "frontier-exhausted";
	else if(Expanded >= ExpansionLimit)
		pReason = "expansion-limit";
	PfSearchLog(Storage(), "ordinary pass weapon=%d finish=%d ticks=%zu expansions=%llu elapsed=%.1f timedout=%d bonus=%d reason=%s firedShotgun=%d firedGrenade=%d firedLaser=%d firedGun=%d perf=%d raceSec=%.2f",
		1, Out.reachedFinish ? 1 : 0, Out.inputs.size(), (unsigned long long)Expanded, Elapsed, TimedOut ? 1 : 0, OutBonus, pReason,
		End.m_aShots[WEAPON_SHOTGUN], End.m_aShots[WEAPON_GRENADE], End.m_aShots[WEAPON_LASER], End.m_aShots[WEAPON_GUN], Performance,
		End.m_Start >= 0 && End.m_RaceFinish >= End.m_Start ? (End.m_RaceFinish - End.m_Start) / 50.0 : -1.0);
	return Out.reachedFinish;

}

namespace PfHelpers
{
	using TClock = std::chrono::steady_clock;

	static bool SameInput(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return A.m_Direction == B.m_Direction && A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY &&
		       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
		       A.m_PlayerFlags == B.m_PlayerFlags && A.m_WantedWeapon == B.m_WantedWeapon &&
		       A.m_NextWeapon == B.m_NextWeapon && A.m_PrevWeapon == B.m_PrevWeapon;
	}

	static bool SameCharacter(const CHelpersCharacterState &A, const CHelpersCharacterState &B)
	{
		if(A.m_Present != B.m_Present)
			return false;
		if(!A.m_Present)
			return true;
		const auto &X = A.m_Character;
		const auto &Y = B.m_Character;
		return A.m_Pos == B.m_Pos && A.m_Vel == B.m_Vel && A.m_HookPos == B.m_HookPos && A.m_HookDir == B.m_HookDir &&
		       A.m_HookState == B.m_HookState && A.m_HookTick == B.m_HookTick && A.m_HookedPlayer == B.m_HookedPlayer &&
		       A.m_Jumped == B.m_Jumped && A.m_JumpedTotal == B.m_JumpedTotal && A.m_Weapon == B.m_Weapon && A.m_CoreContext == B.m_CoreContext &&
		       SameInput(X.m_LatestPrevInput, Y.m_LatestPrevInput) && SameInput(X.m_LatestInput, Y.m_LatestInput) &&
		       SameInput(X.m_PrevInput, Y.m_PrevInput) && SameInput(X.m_Input, Y.m_Input) && SameInput(X.m_SavedInput, Y.m_SavedInput) &&
		       X.m_NumObjectsHit == Y.m_NumObjectsHit && X.m_NumObjectsHit >= 0 && X.m_NumObjectsHit <= MAX_CLIENTS &&
		       std::equal(std::begin(X.m_aHitObjects), std::begin(X.m_aHitObjects) + X.m_NumObjectsHit, std::begin(Y.m_aHitObjects)) &&
		       X.m_LastWeapon == Y.m_LastWeapon && X.m_QueuedWeapon == Y.m_QueuedWeapon &&
		       X.m_ReloadTimer == Y.m_ReloadTimer && X.m_AttackTick == Y.m_AttackTick &&
		       X.m_MoveRestrictions == Y.m_MoveRestrictions && X.m_NumInputs == Y.m_NumInputs &&
		       X.m_TuneZone == Y.m_TuneZone && X.m_TuneZoneOverride == Y.m_TuneZoneOverride &&
		       X.m_StrongWeakId == Y.m_StrongWeakId && X.m_LastWeaponSwitchTick == Y.m_LastWeaponSwitchTick &&
		       X.m_LastTuneZoneTick == Y.m_LastTuneZoneTick && X.m_GameTeam == Y.m_GameTeam && X.m_LastSnapWeapon == Y.m_LastSnapWeapon &&
		       X.m_TeleCheckpoint == Y.m_TeleCheckpoint && X.m_FreezeTime == Y.m_FreezeTime &&
		       X.m_Interfering == Y.m_Interfering && X.m_NinjaJetpack == Y.m_NinjaJetpack &&
		       X.m_FrozenLastTick == Y.m_FrozenLastTick && X.m_LastRefillJumps == Y.m_LastRefillJumps &&
		       X.m_CanMoveInFreeze == Y.m_CanMoveInFreeze && X.m_KeepHooked == Y.m_KeepHooked &&
		       X.m_PrevPos == Y.m_PrevPos && X.m_PrevPrevPos == Y.m_PrevPrevPos;
	}

	static uint64_t CoreContext(const CCharacterCore &Core)
	{
		uint64_t Hash = 0xcbf29ce484222325ull;
		auto Mix = [&](uint32_t Value) {
			Hash ^= Value;
			Hash *= 0x100000001b3ull;
		};
		auto MixFloat = [&](float Value) {
			uint32_t Bits;
			mem_copy(&Bits, &Value, sizeof(Bits));
			Mix(Bits);
		};
		for(int Value : {Core.m_Jumps, Core.m_Id, Core.m_FreezeStart, Core.m_FreezeEnd})
			Mix(Value);
		for(bool Value : {Core.m_NewHook, Core.m_LeftWall, Core.m_Solo, Core.m_Jetpack, Core.m_CollisionDisabled,
			    Core.m_EndlessHook, Core.m_EndlessJump, Core.m_HammerHitDisabled, Core.m_GrenadeHitDisabled, Core.m_LaserHitDisabled,
			    Core.m_ShotgunHitDisabled, Core.m_HookHitDisabled, Core.m_Super, Core.m_Invincible, Core.m_HasTelegunGun,
			    Core.m_HasTelegunGrenade, Core.m_HasTelegunLaser, Core.m_IsInFreeze, Core.m_DeepFrozen, Core.m_LiveFrozen})
			Mix(Value);
		MixFloat(Core.m_HookTeleBase.x);
		MixFloat(Core.m_HookTeleBase.y);
		for(const auto &Weapon : Core.m_aWeapons)
		{
			Mix(Weapon.m_Ammo);
			Mix(Weapon.m_Got);
		}
		MixFloat(Core.m_Ninja.m_ActivationDir.x);
		MixFloat(Core.m_Ninja.m_ActivationDir.y);
		Mix(Core.m_Ninja.m_ActivationTick);
		Mix(Core.m_Ninja.m_CurrentMoveTime);
		Mix(Core.m_Ninja.m_OldVelAmount);
		for(int Id : Core.m_AttachedPlayers)
			Mix(Id);
		Mix((uint32_t)Core.m_AttachedPlayers.size());
		for(int i = 0; i < CTuningParams::Num(); ++i)
			Mix(Core.m_Tuning.NetworkArray()[i]);
		return Hash;
	}

	static bool FreezeTile(int Tile)
	{
		return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
	}

	static bool Hazard(const CCollision &Collision, vec2 Pos)
	{
		constexpr float Delta = CCharacterCore::PhysicalSize() / 3.0f;
		for(float x : {-Delta, 0.0f, Delta})
			for(float y : {-Delta, 0.0f, Delta})
			{
				const int Index = Collision.GetPureMapIndex(Pos + vec2(x, y));
				for(int Tile : {Collision.GetTileIndex(Index), Collision.GetFrontTileIndex(Index)})
					if(FreezeTile(Tile) || Tile == TILE_DEATH)
						return true;
			}
		return false;
	}

	static bool Frozen(const CCharacter &Character)
	{
		return Character.m_FreezeTime || Character.Core()->m_DeepFrozen || Character.Core()->m_LiveFrozen;
	}

	static bool Survives(CGameWorld &World, int ActorId)
	{
		CCharacter *pActor = World.GetCharacterById(ActorId);
		if(!pActor || !World.Collision() || Frozen(*pActor))
			return false;
		const auto &Core = *pActor->Core();
		const vec2 Pos = Core.m_Pos;
		if(!std::isfinite(Pos.x) || !std::isfinite(Pos.y) || !std::isfinite(Core.m_Vel.x) || !std::isfinite(Core.m_Vel.y) ||
			std::abs(Pos.x) > 1e7f || std::abs(Pos.y) > 1e7f ||
			std::abs(Core.m_Vel.x) > 100000 || std::abs(Core.m_Vel.y) > 100000)
			return false;
		constexpr float Delta = CCharacterCore::PhysicalSize() / 3.0f;
		for(float x : {-Delta, 0.0f, Delta})
			for(float y : {-Delta, 0.0f, Delta})
			{
				const int Index = World.Collision()->GetPureMapIndex(Pos + vec2(x, y));
				if(World.Collision()->GetTileIndex(Index) == TILE_DEATH || World.Collision()->GetFrontTileIndex(Index) == TILE_DEATH)
					return false;
			}
		// A safe endpoint after thawing does not make crossing freeze safe.
		// Inspect every simulated step, including the last deferred movement.
		return !AledPrediction::GuardHazard(World, ActorId);
	}

	static bool SafeEndpoint(CGameWorld &World, int ActorId)
	{
		const CCharacter *pActor = World.GetCharacterById(ActorId);
		return pActor && !Frozen(*pActor) && !Hazard(*World.Collision(), pActor->Core()->m_Pos);
	}

	static bool PlayerHookAllowed(const CHelpersRequest &Request, int HookedId)
	{
		if(HookedId < 0)
			return true;
		return HookedId == Request.m_TargetId &&
		       (Request.m_Task == EHelpersTask::RESCUE || Request.m_Task == EHelpersTask::ATTACK);
	}

	static bool HookReaches(CGameWorld &World, int ActorId, const CNetObj_PlayerInput &Input, int ExpectedPlayer)
	{
		const CCharacterCore &Actor = *World.GetCharacterById(ActorId)->Core();
		if(Actor.m_HookState == HOOK_GRABBED)
			return Actor.HookedPlayer() == ExpectedPlayer;
		if(Actor.m_HookState == HOOK_FLYING)
			return true; // The native step checks who the flying hook actually hits.
		const vec2 Aim(Input.m_TargetX, Input.m_TargetY);
		if(length(Aim) < 0.001f)
			return false;
		const vec2 Direction = normalize(Aim);
		const vec2 Start = Actor.m_Pos + Direction * CCharacterCore::PhysicalSize() * 1.5f;
		vec2 End = Actor.m_Pos + Direction * (float)Actor.m_Tuning.m_HookLength;
		const int Tile = World.Collision()->IntersectLineTeleHook(Start, End, &End, nullptr);
		int FirstPlayer = -1;
		float FirstDistance = std::numeric_limits<float>::max();
		if(!Actor.m_HookHitDisabled && Actor.m_Tuning.m_PlayerHooking)
			for(int Id = 0; Id < MAX_CLIENTS; ++Id)
			{
				const CCharacter *pOther = World.GetCharacterById(Id);
				if(!pOther || Id == ActorId)
					continue;
				const CCharacterCore &Other = *pOther->Core();
				if(!(Actor.m_Super || Other.m_Super) &&
					(Actor.m_Solo || Other.m_Solo || !World.m_Teams.CanCollide(Id, ActorId)))
					continue;
				vec2 Closest;
				if(closest_point_on_line(Start, End, Other.m_Pos, Closest) &&
					distance(Other.m_Pos, Closest) < CCharacterCore::PhysicalSize() + 2.0f &&
					distance(Start, Other.m_Pos) < FirstDistance)
				{
					FirstDistance = distance(Start, Other.m_Pos);
					FirstPlayer = Id;
				}
			}
		return FirstPlayer == ExpectedPlayer &&
		       (ExpectedPlayer >= 0 || (Tile != 0 && Tile != TILE_NOHOOK && Tile != TILE_TELEINHOOK));
	}

	static CNetObj_PlayerInput Released(const CNetObj_PlayerInput &Previous)
	{
		CNetObj_PlayerInput Input{};
		Input.m_Fire = ((Previous.m_Fire & 0x3f) + (Previous.m_Fire & 1)) & 0x3f;
		Input.m_NextWeapon = Previous.m_NextWeapon & 0x3f;
		Input.m_PrevWeapon = Previous.m_PrevWeapon & 0x3f;
		Input.m_TargetY = -1000;
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		return Input;
	}

	static bool Tick(CGameWorld &World, const CHelpersRequest &Request, const CNetObj_PlayerInput &Input)
	{
		CCharacter *pActor = World.GetCharacterById(Request.m_ActorId);
		if(!pActor || World.GameTick() >= std::numeric_limits<int>::max() - 1)
			return false;
		const auto &Core = *pActor->Core();
		if((Input.m_Hook && Core.m_HookTick == std::numeric_limits<int>::max()) ||
			(Input.m_Jump && Core.m_JumpedTotal == std::numeric_limits<int>::max()))
			return false;
		// Prediction applies held local inputs in client-id order, then the
		// remote preinputs known for this exact tick. Unknown remote input
		// remains in the native character; do not synthesize DirectInput calls.
		const int InputTick = World.GameTick() + 1;
		std::array<const CNetObj_PlayerInput *, MAX_CLIENTS> apHeld{}, apRemote{};
		for(const auto &Entry : Request.m_vExternalInputs)
			if(Entry.m_Tick == -1)
				apHeld[Entry.m_ClientId] = &Entry.m_Input;
			else if(Entry.m_Tick == InputTick)
				apRemote[Entry.m_ClientId] = &Entry.m_Input;
		apHeld[Request.m_ActorId] = &Input;
		auto Dispatch = [&](bool Direct) {
			auto Apply = [&](int Id, const CNetObj_PlayerInput &Value) {
				if(CCharacter *pCharacter = World.GetCharacterById(Id))
				{
					if(Direct)
						pCharacter->OnDirectInput(&Value);
					else
						pCharacter->OnPredictedInput(&Value);
				}
			};
			for(int Id = 0; Id < MAX_CLIENTS; ++Id)
				if(apHeld[Id])
					Apply(Id, *apHeld[Id]);
			for(int Id = 0; Id < MAX_CLIENTS; ++Id)
				if(apRemote[Id])
					Apply(Id, *apRemote[Id]);
		};
		Dispatch(true);
		++World.m_GameTick;
		Dispatch(false);
		World.Tick();
		return Survives(World, Request.m_ActorId);
	}

	static CHelpersSample Sample(const CGameWorld &World, const CHelpersRequest &Request)
	{
		return {CHelpersCharacterState::Capture(World, Request.m_ActorId),
			CHelpersCharacterState::Capture(World, Request.m_TargetId)};
	}

	struct CRecord
	{
		int m_Parent = -1;
		int m_Tick = 0;
		int m_Stable = 0;
		std::vector<CNetObj_PlayerInput> m_vInputs;
		CHelpersSample m_End;
	};

	static bool Chain(const std::vector<CRecord> &History, int Endpoint, std::vector<int> &vChain)
	{
		vChain.clear();
		for(int Index = Endpoint; Index > 0; Index = History[Index].m_Parent)
		{
			if(Index >= (int)History.size() || History[Index].m_Parent < 0 || History[Index].m_Parent >= Index)
				return false;
			vChain.push_back(Index);
		}
		std::reverse(vChain.begin(), vChain.end());
		return Endpoint >= 0;
	}

	static bool Compatible(const std::vector<CRecord> &History, int Endpoint, const std::vector<CNetObj_PlayerInput> &Prefix)
	{
		if(Endpoint < 0 || History[Endpoint].m_Tick < (int)Prefix.size())
			return false;
		std::vector<int> vChain;
		if(!Chain(History, Endpoint, vChain))
			return false;
		size_t Offset = 0;
		for(int Index : vChain)
			for(const auto &Input : History[Index].m_vInputs)
			{
				if(Offset == Prefix.size())
					break;
				if(!SameInput(Input, Prefix[Offset++]))
					return false;
			}
		return Offset == Prefix.size();
	}

	struct CFront
	{
		float m_Rank = 0.0f;
		int m_Record = 0;
		std::shared_ptr<CGameWorld> m_pWorld;
	};

	struct CCompare
	{
		bool operator()(const CFront &A, const CFront &B) const
		{
			return A.m_Rank != B.m_Rank ? A.m_Rank < B.m_Rank : A.m_Record < B.m_Record;
		}
	};

	static std::shared_ptr<PfOrdinary::CGuide> TargetGuide(CGameWorld &World, const CHelpersRequest &Request, const std::atomic<bool> &Cancel)
	{
		// Only ATTACK needs the target-to-freeze field. It depends exclusively on
		// the map freeze layout, so one guide is reused for every dummy. RESCUE
		// and ESCORT use the direct target point instead of rebuilding a full-map
		// guide for every request.
		if(Request.m_Task != EHelpersTask::ATTACK)
			return nullptr;
		const CCharacter *pTarget = World.GetCharacterById(Request.m_TargetId);
		if(!pTarget)
			return nullptr;
		CCollision &Collision = *World.Collision();
		struct SCache
		{
			const CCollision *m_pCollision = nullptr;
			const CTile *m_pGame = nullptr;
			const CTile *m_pFront = nullptr;
			int m_Width = 0;
			int m_Height = 0;
			unsigned m_MapCrc = 0;
			std::shared_ptr<PfOrdinary::CGuide> m_pGuide;
		};
		static thread_local SCache s_Cache;
		if(Request.m_MapCrc && s_Cache.m_MapCrc == Request.m_MapCrc && s_Cache.m_pGuide && s_Cache.m_pCollision == &Collision && s_Cache.m_pGame == Collision.GameLayer() &&
			s_Cache.m_pFront == Collision.FrontLayer() && s_Cache.m_Width == Collision.GetWidth() &&
			s_Cache.m_Height == Collision.GetHeight())
			return s_Cache.m_pGuide;
		std::vector<uint8_t> Goals((size_t)Collision.GetWidth() * Collision.GetHeight(), 0);
		for(int y = 0; y < Collision.GetHeight() && !Cancel.load(std::memory_order_relaxed); ++y)
			for(int x = 0; x < Collision.GetWidth(); ++x)
			{
				const int Index = y * Collision.GetWidth() + x;
				Goals[Index] = FreezeTile(Collision.GetTileIndex(Index)) || FreezeTile(Collision.GetFrontTileIndex(Index));
			}
		if(Cancel.load(std::memory_order_relaxed))
			return nullptr;
		CBotNet::PfAStarRunContext Context;
		Context.pCustomFinishGrid = Goals.data();
		Context.pCancel = const_cast<std::atomic<bool> *>(&Cancel);
		// The target's field measures movement to an exit/freeze, independently
		// of the actor's approach. Native ticks decide whether either is possible.
		auto pGuide = std::make_shared<PfOrdinary::CGuide>(Collision, Context, true);
		s_Cache = {&Collision, Collision.GameLayer(), Collision.FrontLayer(), Collision.GetWidth(), Collision.GetHeight(), Request.m_MapCrc, pGuide};
		return pGuide;
	}

	static vec2 TargetFlow(const PfOrdinary::CGuide *pGuide, const CCollision &Collision, EHelpersTask Task, vec2 Pos)
	{
		if(Task == EHelpersTask::RESCUE && !Hazard(Collision, Pos))
			return vec2(0, 0);
		return pGuide && pGuide->HasGoal() && pGuide->Distance(Pos) > 0.01f && pGuide->Distance(Pos) < 1e19f ?
			       pGuide->Flow(Pos) :
			       vec2(0, 0);
	}

	static vec2 GoalPoint(CGameWorld &World, const CHelpersRequest &Request, const PfOrdinary::CGuide *pTargetGuide)
	{
		const CCharacter *pActor = World.GetCharacterById(Request.m_ActorId);
		const vec2 Actor = pActor->Core()->m_Pos;
		const CCharacter *pTarget = World.GetCharacterById(Request.m_TargetId);
		if(!pTarget)
			return Actor;
		const vec2 Target = pTarget->Core()->m_Pos;
		const vec2 Flow = TargetFlow(pTargetGuide, *World.Collision(), Request.m_Task, Target);
		if(length(Flow) < 0.01f)
			return Target;
		CCollision &Collision = *World.Collision();
		vec2 Best = Target;
		float BestScore = 1e20f;
		const bool CanHammer = pActor->Core()->m_aWeapons[WEAPON_HAMMER].m_Got && !pActor->HammerHitDisabled() && Request.m_FireDistance > 0;
		const bool CanHook = !pActor->Core()->m_HookHitDisabled && pActor->Core()->m_Tuning.m_PlayerHooking && Request.m_HookDistance > 0;
		const auto Consider = [&](vec2 Pos) {
			if(Hazard(Collision, Pos) || Collision.TestBox(Pos, vec2(28, 28)) ||
				Collision.IntersectLine(Pos, Target, nullptr, nullptr))
				return;
			const vec2 Delta = Pos - Target;
			const float Distance = length(Delta);
			const float Alignment = Distance > 0.01f ? dot(Delta / Distance, Flow) : 0;
			const bool Push = CanHammer && Distance <= Request.m_FireDistance && Alignment < -0.25f;
			const bool Pull = CanHook && Distance >= 46 && Distance <= Request.m_HookDistance && Alignment > 0.25f;
			if(Push || Pull)
			{
				const float Score = distance(Pos, Actor) + (1.0f - std::abs(Alignment)) * 96.0f;
				if(Score < BestScore)
				{
					BestScore = Score;
					Best = Pos;
				}
			}
		};
		// Staying on a useful bank is a valid pulling position. There is no
		// reward for approaching the frozen tee once a good tether is possible.
		Consider(Actor);
		Consider(Target - Flow * std::min(42.0f, Request.m_FireDistance));
		const int Radius = std::clamp((int)std::ceil(std::min(Request.m_HookDistance, 512.0f) / 32.0f), 1, 16);
		const int tx = (int)(Target.x / 32), ty = (int)(Target.y / 32);
		for(int y = std::max(0, ty - Radius); y <= std::min(Collision.GetHeight() - 1, ty + Radius); ++y)
			for(int x = std::max(0, tx - Radius); x <= std::min(Collision.GetWidth() - 1, tx + Radius); ++x)
				Consider(vec2(x * 32.0f + 16, y * 32.0f + 16));
		return Best;
	}

	struct CAction
	{
		CNetObj_PlayerInput m_Input;
		int m_HookTarget = -1;
		bool m_Overthrow = false;
	};

	static bool EscortStanding(CGameWorld &World, const CHelpersRequest &Request)
	{
		if(Request.m_Task != EHelpersTask::ESCORT)
			return false;
		const CCharacter *pActor = World.GetCharacterById(Request.m_ActorId);
		const CCharacter *pTarget = World.GetCharacterById(Request.m_TargetId);
		return pActor && pTarget && distance(pActor->Core()->m_Pos, pTarget->Core()->m_Pos) <= Request.m_StandDistance;
	}

	static bool Goal(CGameWorld &World, const CHelpersRequest &Request)
	{
		CCharacter *pActor = World.GetCharacterById(Request.m_ActorId);
		CCharacter *pTarget = World.GetCharacterById(Request.m_TargetId);
		if(!pActor || !SafeEndpoint(World, Request.m_ActorId))
			return false;
		if(Request.m_Task == EHelpersTask::IDLE)
			return World.Collision()->IsOnGround(pActor->Core()->m_Pos, 28) && length(pActor->Core()->m_Vel) < 1.0f;
		if(!pTarget)
			return Request.m_Task == EHelpersTask::ATTACK;
		const bool Frozen = pTarget->m_FreezeTime || pTarget->Core()->m_DeepFrozen || pTarget->Core()->m_LiveFrozen;
		if(Request.m_Task == EHelpersTask::RESCUE)
			return !Frozen && !Hazard(*World.Collision(), pTarget->Core()->m_Pos);
		if(Request.m_Task == EHelpersTask::ATTACK)
			return Frozen;
		return EscortStanding(World, Request);
	}

	static std::vector<CAction> Actions(CGameWorld &World, const CHelpersRequest &Request, vec2 Approach, const PfOrdinary::CGuide *pTargetGuide)
	{
		const CHelpersCharacterState Actor = CHelpersCharacterState::Capture(World, Request.m_ActorId);
		PfOrdinary::SMotion Motion;
		World.GetCharacterById(Request.m_ActorId)->Core()->Write(&Motion.m_Net);
		Motion.m_JumpedTotal = Actor.m_JumpedTotal;
		std::vector<CAction> vInputs;
		const auto Counters = Released(Actor.m_Character.m_LatestInput);
		vInputs.push_back({Counters});
		if(EscortStanding(World, Request))
			return vInputs;
		const auto Add = [&](const CNetObj_PlayerInput &Input, int HookTarget = -1) {
			if(Input.m_Hook && (!PlayerHookAllowed(Request, HookTarget) || !HookReaches(World, Request.m_ActorId, Input, HookTarget)))
				return;
			if(std::none_of(vInputs.begin(), vInputs.end(), [&](const auto &Entry) {
				   return !Entry.m_Overthrow && SameInput(Entry.m_Input, Input) && Entry.m_HookTarget == HookTarget;
			   }))
				vInputs.push_back({Input, HookTarget});
		};
		const auto Movement = PfOrdinary::Actions(Motion, *World.Collision());
		const bool Standing = Request.m_Task == EHelpersTask::IDLE;
		int Preferred = 0;
		if(!Standing && std::abs(Approach.x - Actor.m_Pos.x) > 1)
			Preferred = Approach.x > Actor.m_Pos.x ? 1 : -1;
		else if(std::abs(Actor.m_Vel.x) > 1)
			Preferred = Actor.m_Vel.x > 0 ? -1 : 1;
		const std::array<int, 3> Directions = Preferred == 0 ? std::array<int, 3>{0, -1, 1} : std::array<int, 3>{Preferred, 0, -Preferred};
		// Try plain movement before the much larger set of wall-hook angles.
		for(int Direction : Directions)
			for(const auto &Action : Movement)
				if(!Action.m_Hook && !Action.m_Jump && Action.m_Direction == Direction)
					Add(Action.Input(Counters));
		CCharacter *pTarget = World.GetCharacterById(Request.m_TargetId);
		if(pTarget && (Request.m_Task == EHelpersTask::RESCUE || (Request.m_Task == EHelpersTask::ATTACK && !Frozen(*pTarget))))
		{
			const vec2 Delta = pTarget->Core()->m_Pos - Actor.m_Pos;
			const float Distance = length(Delta);
			auto &Self = *World.GetCharacterById(Request.m_ActorId);
			auto Swing = Counters;
			const bool Hammer = Distance <= Request.m_FireDistance && !Actor.m_Character.m_ReloadTimer &&
				!Self.HammerHitDisabled() && Self.GetWeaponGot(WEAPON_HAMMER) && !Self.GetWeaponGot(WEAPON_NINJA) &&
				AledPrediction::ClearSwing(World, Self, *pTarget, Swing, {});
			auto HookAim = Counters;
			const bool PlayerHook = Distance <= Request.m_HookDistance && AledPrediction::AimPlayerHook(World, Self, *pTarget, HookAim);
			// An incoming airborne tee can pass over us under its existing
			// momentum. Seed a hold -> release -> outward hammer rollout rather
			// than requiring many five-tick branches to discover the timing.
			// The complete native rollout below must prove the crossing, our
			// landing and every intermediate input; this is only a proposal.
			if(Request.m_Task == EHelpersTask::ATTACK && PlayerHook && Self.IsGrounded() &&
				Delta.y < -28.f && Delta.y > -192.f && std::abs(Delta.x) > 10.f && std::abs(Delta.x) < 192.f &&
				Delta.x * (pTarget->Core()->m_Vel.x - Actor.m_Vel.x) < -64.f)
			{
				auto Input = HookAim;
				Input.m_Hook = 1;
				vInputs.insert(vInputs.begin() + 1, {Input, Request.m_TargetId, true});
			}
			const vec2 Flow = TargetFlow(pTargetGuide, *World.Collision(), Request.m_Task, pTarget->Core()->m_Pos);
			const bool PreferHammer = Hammer && (length(Flow) < 0.01f || dot(Delta, Flow) > 0);
			const bool JumpPossible = !(Motion.m_Net.m_Jumped & 1) &&
						  (!(Motion.m_Net.m_Jumped & 2) || World.Collision()->IsOnGround(Actor.m_Pos, CCharacterCore::PhysicalSize()));
			for(int Direction : Directions)
				for(int Jump = 0; Jump <= (JumpPossible ? 1 : 0); ++Jump)
					for(int Fire : {PreferHammer ? 1 : 0, PreferHammer ? 0 : 1})
						for(int Hook : {1, 0})
						{
							if((Fire && !Hammer) || (Hook && !PlayerHook))
								continue;
							auto Input = Counters;
							Input.m_Direction = Direction;
							Input.m_Jump = Jump;
							Input.m_Hook = Hook;
							Input.m_TargetX = round_to_int(Delta.x * 1000.0f / std::max(Distance, 1.0f));
							Input.m_TargetY = round_to_int(Delta.y * 1000.0f / std::max(Distance, 1.0f));
							if(!Input.m_TargetX && !Input.m_TargetY)
								Input.m_TargetY = -1000;
							if(Fire)
							{
								Input.m_TargetX = Swing.m_TargetX;
								Input.m_TargetY = Swing.m_TargetY;
								Input.m_Fire = (Input.m_Fire + 1) & 0x3f;
								Input.m_WantedWeapon = WEAPON_HAMMER + 1;
							}
							else if(Hook)
							{
								Input.m_TargetX = HookAim.m_TargetX;
								Input.m_TargetY = HookAim.m_TargetY;
							}
							Add(Input, Hook ? Request.m_TargetId : -1);
						}
		}
		for(bool Hook : {false, true})
			for(int Direction : Directions)
				for(const auto &Action : Movement)
					if((Action.m_Hook != 0) == Hook && Action.m_Direction == Direction)
						Add(Action.Input(Counters));
		return vInputs;
	}
} // namespace PfHelpers

CHelpersCharacterState CHelpersCharacterState::Capture(const CGameWorld &World, int ClientId)
{
	CHelpersCharacterState State;
	// The native lookup has no const overload; it only reads the lookup table.
	const CCharacter *pCharacter = const_cast<CGameWorld &>(World).GetCharacterById(ClientId);
	if(!pCharacter)
		return State;
	const CCharacterCore &Core = *pCharacter->Core();
	State.m_Present = true;
	State.m_Pos = Core.m_Pos;
	State.m_Vel = Core.m_Vel;
	State.m_HookPos = Core.m_HookPos;
	State.m_HookDir = Core.m_HookDir;
	State.m_HookState = Core.m_HookState;
	State.m_HookTick = Core.m_HookTick;
	State.m_HookedPlayer = Core.HookedPlayer();
	State.m_Jumped = Core.m_Jumped;
	State.m_JumpedTotal = Core.m_JumpedTotal;
	State.m_Weapon = Core.m_ActiveWeapon;
	State.m_CoreContext = PfHelpers::CoreContext(Core);
	pCharacter->SaveFullState(&State.m_Character);
	return State;
}

bool CHelpersCharacterState::Matches(const CGameWorld &World, int ClientId) const
{
	return PfHelpers::SameCharacter(*this, Capture(World, ClientId));
}

bool PfRunHelpersSearch(const CHelpersRequest &Request, const std::atomic<bool> &Cancel, CHelpersResult &Result)
{
	using namespace PfHelpers;
	Result = {};
	if(Cancel.load(std::memory_order_relaxed) || !Request.m_pWorld ||
		Request.m_ActorId < 0 || Request.m_ActorId >= MAX_CLIENTS ||
		Request.m_TargetId == Request.m_ActorId ||
		(Request.m_Task != EHelpersTask::IDLE && (Request.m_TargetId < 0 || Request.m_TargetId >= MAX_CLIENTS)) ||
		Request.m_MaxTicks <= 0 || Request.m_MaxTicks > 1024 || Request.m_MaxExpansions <= 0 ||
		Request.m_BudgetMs <= 0 || !std::isfinite(Request.m_FireDistance) || !std::isfinite(Request.m_HookDistance) ||
		!std::isfinite(Request.m_StandDistance) || Request.m_FireDistance < 0 || Request.m_HookDistance < 0 || Request.m_StandDistance < 0)
		return false;
	std::array<bool, MAX_CLIENTS> aHeld{};
	std::unordered_map<uint64_t, bool> External;
	for(const auto &Entry : Request.m_vExternalInputs)
	{
		if(Entry.m_ClientId < 0 || Entry.m_ClientId >= MAX_CLIENTS || Entry.m_ClientId == Request.m_ActorId || Entry.m_Tick < -1)
			return false;
		const uint64_t Key = (uint64_t)(uint32_t)Entry.m_Tick * MAX_CLIENTS + Entry.m_ClientId;
		if(!External.emplace(Key, true).second)
			return false;
		if(Entry.m_Tick == -1)
			aHeld[Entry.m_ClientId] = true;
	}
	for(const auto &Entry : Request.m_vExternalInputs)
		if(Entry.m_Tick != -1 && (aHeld[Entry.m_ClientId] || Entry.m_Tick <= Request.m_pWorld->GameTick()))
			return false;
	auto pRoot = std::make_shared<CGameWorld>();
	if(!pRoot->CopyWorldForSimulation(*Request.m_pWorld) || !Survives(*pRoot, Request.m_ActorId) ||
		(Request.m_Task != EHelpersTask::IDLE && !pRoot->GetCharacterById(Request.m_TargetId)))
		return false;
	const int RootTick = pRoot->GameTick();
	const auto Began = TClock::now();
	const auto pTargetGuide = TargetGuide(*pRoot, Request, Cancel);
	CBotNet::PfAStarRunContext GuideContext;
	GuideContext.TargetValid = true;
	GuideContext.TargetPoint = GoalPoint(*pRoot, Request, pTargetGuide.get());
	GuideContext.GoalRadius = Request.m_Task == EHelpersTask::ESCORT ? Request.m_StandDistance : 16.0f;
	GuideContext.pCancel = const_cast<std::atomic<bool> *>(&Cancel);
	if(Cancel.load(std::memory_order_relaxed))
		return false;
	const CCharacter *pInitialActor = pRoot->GetCharacterById(Request.m_ActorId);
	const bool CanHammer = !pInitialActor->HammerHitDisabled() && pInitialActor->Core()->m_aWeapons[WEAPON_HAMMER].m_Got && Request.m_FireDistance > 0;
	const bool CanHook = !pInitialActor->Core()->m_HookHitDisabled && pInitialActor->Core()->m_Tuning.m_PlayerHooking && Request.m_HookDistance > 0;
	const auto Score = [&](const CHelpersSample &State, int Stable) {
		const auto &Actor = State.m_Actor;
		const auto &Target = State.m_Target;
		const float Approach = distance(Actor.m_Pos, GuideContext.TargetPoint);
		float Value = Approach;
		if(Request.m_Task == EHelpersTask::ESCORT && Target.m_Present)
		{
			const float Outside = std::max(0.0f, distance(Actor.m_Pos, Target.m_Pos) - Request.m_StandDistance);
			const float Braking = std::clamp(1.0f - Outside / 96.0f, 0.0f, 1.0f);
			Value = Outside > 0 ? std::max(Outside, Approach) : 0;
			Value += 16.0f * Braking * length(Actor.m_Vel);
			const vec2 ToTarget = Target.m_Pos - Actor.m_Pos;
			const vec2 Flow = length(ToTarget) > 0.01f ? normalize(ToTarget) : vec2(0, 0);
			Value -= 12.0f * (1.0f - Braking) * std::clamp(dot(Actor.m_Vel, Flow), -24.0f, 24.0f);
		}
		else if((Request.m_Task == EHelpersTask::RESCUE || Request.m_Task == EHelpersTask::ATTACK) && Target.m_Present)
		{
			const vec2 Flow = TargetFlow(pTargetGuide.get(), *pRoot->Collision(), Request.m_Task, Target.m_Pos);
			const vec2 Delta = Actor.m_Pos - Target.m_Pos;
			const float Distance = length(Delta);
			Value = 0.25f * Approach;
			if(length(Flow) > 0.01f && (CanHammer || CanHook))
			{
				const float Alignment = Distance > 0.01f ? dot(Delta / Distance, Flow) : 0;
				const float HammerPosition = CanHammer ? distance(Actor.m_Pos, Target.m_Pos - Flow * std::min(42.0f, Request.m_FireDistance)) : 1e6f;
				const float HookPosition = CanHook ? (1.0f - Alignment) * 96.0f + std::max(0.0f, Distance - Request.m_HookDistance) + std::max(0.0f, 46.0f - Distance) : 1e6f;
				Value += std::min(HammerPosition, HookPosition);
				if(pTargetGuide)
					Value += 4.0f * std::min(pTargetGuide->Distance(Target.m_Pos), 1e6f);
				Value -= 12.0f * std::clamp(dot(Target.m_Vel, Flow), -24.0f, 24.0f);
			}
			else
				Value += std::max(0.0f, Distance - Request.m_FireDistance);
			if(Request.m_Task == EHelpersTask::RESCUE && Target.m_Character.m_FreezeTime)
				Value += 96;
		}
		else if(Request.m_Task == EHelpersTask::IDLE)
			Value = 16.0f * length(Actor.m_Vel);
		Value += 4.0f * Actor.m_Character.m_Input.m_Jump + 2.0f * Actor.m_Character.m_Input.m_Hook;
		Value -= Stable * 256.0f;
		return Value;
	};
	std::vector<CRecord> History(1);
	History[0].m_End = Sample(*pRoot, Request);
	History.reserve(4096);
	std::multiset<CFront, CCompare> Frontier;
	Frontier.insert({Score(History[0].m_End, 0) / 15.0f, 0, pRoot});
	int Endpoint = -1;
	float BestScore = 1e20f;
	std::shared_ptr<CGameWorld> pEndWorld;
	bool Found = false;
	int Expanded = 0;
	std::vector<CNetObj_PlayerInput> Required;
	std::vector<int> vChain;
	CGameWorld Scratch;
	const auto Cancelled = [&]() { return Cancel.load(std::memory_order_relaxed); };
	const auto FetchPrefix = [&](std::vector<CNetObj_PlayerInput> &Prefix) {
		Prefix.clear();
		return !Cancelled() && (!Request.m_GetRequiredPrefix || Request.m_GetRequiredPrefix(Prefix)) &&
		       Prefix.size() <= (size_t)Request.m_MaxTicks;
	};
	const auto AddPrefix = [&]() {
		if(!Scratch.RestoreWorldForSimulation(*pRoot))
			return false;
		int Parent = 0;
		int Stable = 0;
		for(const auto &Input : Required)
		{
			if(Cancelled() || !Tick(Scratch, Request, Input))
				return false;
			Stable = Goal(Scratch, Request) ? Stable + 1 : 0;
			CRecord Record;
			Record.m_Parent = Parent;
			Record.m_Tick = History[Parent].m_Tick + 1;
			Record.m_Stable = Stable;
			Record.m_vInputs.push_back(Input);
			Record.m_End = Sample(Scratch, Request);
			History.push_back(std::move(Record));
			Parent = (int)History.size() - 1;
		}
		auto pWorld = std::make_shared<CGameWorld>();
		if(!pWorld->CopyWorldForSimulation(Scratch))
			return false;
		const float Value = Score(History[Parent].m_End, Stable);
		Frontier.insert({History[Parent].m_Tick + Value / 15.0f, Parent, pWorld});
		const bool Publishable = !Required.empty() && SafeEndpoint(Scratch, Request.m_ActorId);
		Endpoint = Publishable ? Parent : -1;
		BestScore = Publishable ? Value : 1e20f;
		pEndWorld = Publishable ? std::move(pWorld) : nullptr;
		Found = Publishable && Stable >= 3;
		return true;
	};
	const auto SyncPrefix = [&]() {
		std::vector<CNetObj_PlayerInput> Prefix;
		if(!FetchPrefix(Prefix) || Prefix.size() < Required.size() ||
			!std::equal(Required.begin(), Required.end(), Prefix.begin(), SameInput))
			return false;
		if(Prefix.size() == Required.size())
			return true;
		Required = std::move(Prefix);
		for(auto It = Frontier.begin(); It != Frontier.end();)
			if(!Compatible(History, It->m_Record, Required))
				It = Frontier.erase(It);
			else
				++It;
		if(Endpoint >= 0 && !Compatible(History, Endpoint, Required))
		{
			Endpoint = -1;
			BestScore = 1e20f;
			Found = false;
			pEndWorld.reset();
		}
		if(Endpoint < 0)
			for(const auto &Entry : Frontier)
			{
				const CRecord &Record = History[Entry.m_Record];
				if(Record.m_Tick <= 0 || !SafeEndpoint(*Entry.m_pWorld, Request.m_ActorId))
					continue;
				const bool Reached = Record.m_Stable >= 3;
				const float Value = Score(Record.m_End, Record.m_Stable);
				if((!Found && Value < BestScore) || (Reached && (!Found || Record.m_Tick < History[Endpoint].m_Tick)))
				{
					Endpoint = Entry.m_Record;
					BestScore = Value;
					pEndWorld = Entry.m_pWorld;
					Found = Reached;
				}
			}
		return !Frontier.empty() || AddPrefix();
	};
	if(!SyncPrefix())
		return false;
	while(!Frontier.empty() && Expanded < Request.m_MaxExpansions && !Cancelled())
	{
		if(!SyncPrefix())
			return false;
		// Always evaluate a braking successor, then respect the deadline between
		// candidates. Each edge advances at most five native ticks.
		if(Expanded && std::chrono::duration<double, std::milli>(TClock::now() - Began).count() >= Request.m_BudgetMs)
			break;
		CFront Parent = *Frontier.begin();
		Frontier.erase(Frontier.begin());
		const CRecord ParentRecord = History[Parent.m_Record];
		if(ParentRecord.m_Tick >= Request.m_MaxTicks)
			continue;
		++Expanded;
		int TriedCandidates = 0;
		for(const auto &Candidate : Actions(*Parent.m_pWorld, Request, GuideContext.TargetPoint, pTargetGuide.get()))
		{
			if(Cancelled() || History.size() >= 65536 ||
				(TriedCandidates >= (Expanded == 1 ? 12 : 1) &&
					std::chrono::duration<double, std::milli>(TClock::now() - Began).count() >= Request.m_BudgetMs))
				break;
			++TriedCandidates;
			if(!Scratch.RestoreWorldForSimulation(*Parent.m_pWorld))
				continue;
			CRecord Child;
			Child.m_Parent = Parent.m_Record;
			Child.m_Tick = ParentRecord.m_Tick;
			Child.m_Stable = ParentRecord.m_Stable;
			bool Valid = true;
			bool Crossed = false, ReleasedAcross = false, Struck = false;
			const auto &Initial = ParentRecord.m_End;
			const int IncomingSide = Initial.m_Target.m_Pos.x < Initial.m_Actor.m_Pos.x ? -1 : 1;
			const int EdgeTicks = Candidate.m_Overthrow ? 48 : 5;
			for(int i = 0; i < EdgeTicks && Child.m_Tick < Request.m_MaxTicks; ++i)
			{
				if(Candidate.m_Overthrow && std::chrono::duration<double, std::milli>(TClock::now() - Began).count() >= Request.m_BudgetMs)
				{
					Valid = false;
					break;
				}
				const auto Before = CHelpersCharacterState::Capture(Scratch, Request.m_ActorId);
				const auto HammerReady = [&]() {
					const CCharacter *pActor = Scratch.GetCharacterById(Request.m_ActorId);
					const CCharacter *pTarget = Scratch.GetCharacterById(Request.m_TargetId);
					return pActor && pTarget && !pActor->GetReloadTimer() && !pActor->Core()->m_HammerHitDisabled &&
					       pActor->Core()->m_aWeapons[WEAPON_HAMMER].m_Got &&
					       distance(pActor->Core()->m_Pos, pTarget->Core()->m_Pos) <= Request.m_FireDistance;
				};
				const bool CouldHammer = HammerReady();
				const bool WasAtGoal = Goal(Scratch, Request);
				const bool Standing = EscortStanding(Scratch, Request);
				CNetObj_PlayerInput Input = Standing ? Released(Before.m_Character.m_LatestInput) : Candidate.m_Input;
				if(Candidate.m_Overthrow)
				{
					auto *pActor = Scratch.GetCharacterById(Request.m_ActorId);
					auto *pTarget = Scratch.GetCharacterById(Request.m_TargetId);
					if(!pActor || !pTarget)
					{
						Valid = false;
						break;
					}
					const vec2 Delta = pTarget->m_Pos - pActor->m_Pos;
					Crossed |= Delta.x * IncomingSide < -10.f && Delta.y < -28.f;
					Input = Released(pActor->GetLatestInput());
					const float Error = Initial.m_Actor.m_Pos.x - pActor->m_Pos.x - pActor->Core()->m_Vel.x * 4.f;
					Input.m_Direction = std::abs(Error) < 8.f ? 0 : Error < 0.f ? -1 : 1;
					Input.m_Hook = !Crossed && !Frozen(*pTarget);
					Input.m_TargetX = round_to_int(Delta.x);
					Input.m_TargetY = round_to_int(Delta.y);
					if(!Input.m_TargetX && !Input.m_TargetY)
						Input.m_TargetY = -1;
					ReleasedAcross |= Crossed && !Input.m_Hook;
					if(Crossed && !Struck && !Frozen(*pTarget) && CouldHammer &&
						pActor->GetActiveWeapon() == WEAPON_HAMMER && !pActor->GetWeaponGot(WEAPON_NINJA) &&
						AledPrediction::ClearSwing(Scratch, *pActor, *pTarget, Input, {}))
					{
						Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
						Struck = true;
					}
				}
				else if(i > 0 && !Standing)
				{
					Input.m_Fire = ((Candidate.m_Input.m_Fire & 0x3f) + (Candidate.m_Input.m_Fire & 1)) & 0x3f;
					Input.m_WantedWeapon = 0;
				}
				if(Cancelled() || !Tick(Scratch, Request, Input))
				{
					Valid = false;
					break;
				}
				Child.m_vInputs.push_back(Input);
				++Child.m_Tick;
				const bool AtGoal = Goal(Scratch, Request);
				Child.m_Stable = AtGoal ? Child.m_Stable + 1 : 0;
				const auto After = CHelpersCharacterState::Capture(Scratch, Request.m_ActorId);
				if(Input.m_Hook && After.m_HookState == HOOK_GRABBED &&
					(After.m_HookedPlayer != Candidate.m_HookTarget || !PlayerHookAllowed(Request, After.m_HookedPlayer)))
				{
					Valid = false;
					break;
				}
				const bool Event = Before.m_HookState != After.m_HookState || Before.m_HookedPlayer != After.m_HookedPlayer ||
						   Before.m_Jumped != After.m_Jumped || Before.m_Character.m_AttackTick != After.m_Character.m_AttackTick ||
						   CouldHammer != HammerReady() || WasAtGoal != AtGoal;
				const bool Landed = !Candidate.m_Overthrow || Scratch.GetCharacterById(Request.m_ActorId)->IsGrounded();
				if(((Child.m_Stable >= 3 && Landed) || (!Candidate.m_Overthrow && Event)) && SafeEndpoint(Scratch, Request.m_ActorId))
					break;
			}
			auto *pLanded = Scratch.GetCharacterById(Request.m_ActorId);
			if(Candidate.m_Overthrow && (!Crossed || !ReleasedAcross || !pLanded || !pLanded->IsGrounded()))
				Valid = false;
			if(!Valid || Child.m_vInputs.empty())
				continue;
			Child.m_End = Sample(Scratch, Request);
			const float Value = Score(Child.m_End, Child.m_Stable);
			const float Rank = Child.m_Tick + 1.5f * Value / 15.0f;
			if(Frontier.size() >= 512 && Rank >= Frontier.rbegin()->m_Rank && Value >= BestScore)
				continue;
			auto pWorld = std::make_shared<CGameWorld>();
			if(!pWorld->CopyWorldForSimulation(Scratch))
				continue;
			History.push_back(std::move(Child));
			const int Index = (int)History.size() - 1;
			const bool Reached = History[Index].m_Stable >= 3;
			if(SafeEndpoint(Scratch, Request.m_ActorId) &&
				((!Found && Value < BestScore) || (Reached && (!Found || History[Index].m_Tick < History[Endpoint].m_Tick))))
			{
				Endpoint = Index;
				BestScore = Value;
				pEndWorld = pWorld;
				Found = Reached;
			}
			Frontier.insert({Rank, Index, std::move(pWorld)});
			if(Frontier.size() > 512)
				Frontier.erase(std::prev(Frontier.end()));
		}
		if(Found)
			break;
	}
	if(Cancelled() || !SyncPrefix() || Endpoint <= 0 || !pEndWorld || !Chain(History, Endpoint, vChain))
		return false;
	CHelpersResult Verified;
	Verified.m_RootTick = RootTick;
	Verified.m_Expansions = Expanded;
	Verified.m_ReachedGoal = Found;
	CGameWorld Replay;
	if(!Replay.CopyWorldForSimulation(*pRoot))
		return false;
	Verified.m_vSamples.push_back(Sample(Replay, Request));
	Verified.m_vPath.push_back(Verified.m_vSamples.back().m_Actor.m_Pos);
	for(int Index : vChain)
	{
		const CRecord &Record = History[Index];
		for(const auto &Input : Record.m_vInputs)
		{
			if(Cancelled() || !Tick(Replay, Request, Input))
				return false;
			Verified.m_vInputs.push_back(Input);
			Verified.m_vSamples.push_back(Sample(Replay, Request));
			Verified.m_vPath.push_back(Verified.m_vSamples.back().m_Actor.m_Pos);
		}
		const auto &Actual = Verified.m_vSamples.back();
		if(!SameCharacter(Actual.m_Actor, Record.m_End.m_Actor) || !SameCharacter(Actual.m_Target, Record.m_End.m_Target))
			return false;
	}
	std::vector<CNetObj_PlayerInput> FinalPrefix;
	if(!FetchPrefix(FinalPrefix) || FinalPrefix.size() > Verified.m_vInputs.size() ||
		!std::equal(FinalPrefix.begin(), FinalPrefix.end(), Verified.m_vInputs.begin(), SameInput) ||
		Replay.GameTick() != pEndWorld->GameTick() || !PfOrdinary::SamePrng(Replay, *pEndWorld) || !SafeEndpoint(Replay, Request.m_ActorId))
		return false;
	Result = std::move(Verified);
	return true;
}

bool CBotNet::PfRunSearch(PfAStarRunContext &Context, PfChunkResult &Refined)
{
	if(PfSearchCancelled(Context) || !PfAStarInit(Context))
	{
		dbg_msg("pathfinder", "A* init failed (no world snapshot, character or finish tiles)");
		return false;
	}

	if(Context.GoalIdx >= 0)
		return true;

	if(Context.Algorithm == 2)
	{
		PfRheaWorker(Context);
		return Context.GoalIdx >= 0 && !PfSearchCancelled(Context);
	}
	if(Context.Algorithm == 3)
	{
		PfBmctsWorker(Context);
		return Context.GoalIdx >= 0 && !PfSearchCancelled(Context);
	}

	// v6.15: event-chunked A*/Beam with an automatic halving ladder. A coarse
	// chunk that cannot reach a finish is retried at half the chunk size down
	// to 1 (= the exact per-tick search), so chunking can never make a
	// findable path unfindable — it only fails slower.
	PfAStarSearchState &Search = *Context.pSearch;
	bool FirstRun = true;
	while(!PfSearchCancelled(Context))
	{
		if(!FirstRun)
		{
			if(!PfAStarInit(Context))
			{
				dbg_msg("pathfinder", "A* init failed (no world snapshot, character or finish tiles)");
				break;
			}
		}
		FirstRun = false;
		// Near-finish stall watch: track the best H across steps. If it sits
		// inside the terminal zone and has not moved for PF_A_STALL_SECONDS,
		// park the open set and restart from the lowest-H node as a greedy
		// walk (own visited map, no rollbacks). One attempt per search run;
		// the ladder re-init resets the latch.
		float StallBestH = 1e18f;
		auto NowMs = []() {
			return std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count();
		};
		int64_t StallLastMs = NowMs();
		int result = 0;
		while(!PfSearchCancelled(Context))
		{
			if(!Search.m_Greedy && !Search.m_GreedyTried)
			{
				const float BestH = Context.pBestH->load(std::memory_order_relaxed);
				if(BestH < StallBestH - 0.01f)
				{
					StallBestH = BestH;
					StallLastMs = NowMs();
				}
				else if(BestH <= PF_A_STALL_H_TICKS &&
					NowMs() - StallLastMs >= (int64_t)(PF_A_STALL_SECONDS * 1000.0f))
				{
					// Pick the open node closest to a finish (same scan the
					// live preview uses).
					int BestIdx = -1;
					float BestEntH = 1e18f;
					KxPfOpenEnt BestEnt{};
					for(const KxPfOpenEnt &ent : Search.m_Open)
					{
						if(ent.Idx >= 0 && ent.Idx < PfNodeTotal(Search) && ent.H < BestEntH)
						{
							BestEntH = ent.H;
							BestEnt = ent;
							BestIdx = ent.Idx;
						}
					}
					if(BestIdx >= 0)
					{
						AStarNode Branch = PfNodeGet(Search, BestIdx);
						Search.m_OpenBackup = std::move(Search.m_Open);
						Search.m_Open.clear();
						Search.m_GreedyG.Clear();
						Search.m_GreedyG.Reserve(1 << 14);
						Search.m_GreedyG.Set(PfAStarKey(Branch.Core, Branch.FreezeTime, Branch.Grounded), Branch.G);
						PfAStarHeapPush(Search.m_Open, {BestIdx, BestEnt.H, BestEnt.H});
						Search.m_Greedy = true;
						Search.m_GreedyTried = true;
						dbg_msg("pathfinder", "near-finish stall: greedy walk from node %d (h=%.1f, open parked %zu)",
							BestIdx, BestEnt.H, Search.m_OpenBackup.size());
					}
				}
			}
			result = PfAStarStep(Context);

			// The greedy walk exhausted its branch (open empty): restore the
			// parked open set and resume the normal search. No re-init — the
			// stall fallback must not roll the search back to the root.
			if(result < 0 && Search.m_Greedy && Search.m_Open.empty())
			{
				Search.m_Open = std::move(Search.m_OpenBackup);
				Search.m_OpenBackup.clear();
				Search.m_Greedy = false;
				dbg_msg("pathfinder", "greedy walk failed (no finish reachable from the best branch) — resuming search");
				result = 0;
			}

			// v6.15: compress old nodes once the active tail fills up.
			if(Search.m_Nodes.size() >= PF_NODE_SEG_SIZE)
				PfCompactNodeSegment(Search, *Context.pDataMutex);

			// Live preview: often early (so the first chunk shows up fast),
			// then throttled — the full path copy under the mutex is not free.
			if(*Context.pExpandCount <= 8 || *Context.pExpandCount % 64 == 0)
			{
				if(Context.pPreviewPath)
					PfAStarUpdatePreviewFor(Context);
				else if(Context.LegacyPreview)
					PfAStarUpdatePreview();
			}

			if(result != 0)
				break;
		}
		if(PfSearchCancelled(Context))
			return false;
		if(result == 1)
		{
			dbg_msg("pathfinder", "A* goal reached: %d expansions, %d nodes (chunk %d)",
				*Context.pExpandCount, PfNodeTotal(Search), Context.ChunkSize);
			if(Context.ChunkSize > 1 && Context.PolishPasses > 0)
				PfRefineFoundPath(Context, Refined);
			return !PfSearchCancelled(Context);
		}
		if(Context.ChunkSize > 1)
		{
			dbg_msg("pathfinder", "chunk %d found no path — retrying with chunk %d",
				Context.ChunkSize, Context.ChunkSize / 2);
			Context.ChunkSize /= 2;
			continue;
		}
		break;
	}

	return false;
}

void CBotNet::PfThreadWorker(PfAStarRunContext Context)
{
#if defined(__linux__)
	// On Linux PRIO_PROCESS with id 0 affects this worker only. New helpers inherit it.
	if(getpriority(PRIO_PROCESS, 0) < 10)
		setpriority(PRIO_PROCESS, 0, 10);
#endif
	PfChunkResult Refined;
	const bool Ordinary = !Context.ExactGoal;
	const bool Found = Ordinary ? PfRunOrdinarySearch(Context, Refined) : PfRunSearch(Context, Refined);
	m_PfAGoalIdx = Context.GoalIdx;
	m_PfSimStartTick = Context.SimStartTick;
	m_PfAChunkCur = Context.ChunkSize;
	// Partial searches must never be exposed as a usable route: the old
	// formula accepted any reconstructed prefix even when Found was false,
	// which let Paste copy a route that simply stopped mid-map.
	m_PfARefined = Ordinary ? Found && !Refined.traj.empty() && Refined.traj.size() == Refined.inputs.size() + 1 :
				  Found && !Refined.inputs.empty();
	if(m_PfARefined)
	{
		m_PfARefinedInputs = std::move(Refined.inputs);
		m_PfARefinedPath = std::move(Refined.traj);
		m_PfARefinedSegs = std::move(Refined.hookSegs);
		m_PfARefinedEnd = Context.RootCore;
		PfSeqApplyEnd(m_PfARefinedEnd, Refined);
		m_PfARefinedEndFreeze = Refined.endFreezeTime;
	}
	else
	{
		m_PfARefinedInputs.clear();
		m_PfARefinedPath.clear();
		m_PfARefinedSegs.clear();
	}
	if(Ordinary)
		PfInfoFinish(false, Context.InfoRunId, PfInfoRetainedBytes(false), m_PfARefined);
	m_PfThreadResult.store(Found ? 1 : -1);
	m_PfThreadRunning.store(false);
}

bool CBotNet::PfEvalSequence(const PfAState &cur, int curFreeze, int tickOffset,
	const std::vector<CNetObj_PlayerInput> &inSeq, PfChunkResult &out, bool FastSim)
{
	int LocalID = m_PfLocalID;
	CCharacter *pBot = PfSimWorldBot(m_PfSimWorld, m_PfBaseWorld, LocalID);
	if(!pBot)
		return false;
	pBot = PfSpawnSimBot(m_PfSimWorld, LocalID, cur.Pos, cur.Vel,
		cur.HookState, cur.HookPos, cur.HookDir, cur.HookTick, curFreeze, cur.Jumped);
	if(!pBot)
		return false;
	CCharacterCore c = pBot->GetCore();
	c.m_JumpedTotal = cur.JumpedTotal;
	pBot->SetCore(c);
	CCharacterCore savedCore = pBot->GetCore();
	vec2 savedPos = pBot->m_Pos;
	int savedFreeze = pBot->m_FreezeTime;
	PfSimulateChunk(m_PfSimWorld, LocalID, pBot, inSeq, m_PfSimStartTick + tickOffset, out,
		m_pForbiddenGrid, PfCustomFinishSimGrid(), FastSim, m_PfUseExactGoal, m_PfExactGoal);
	if((pBot = m_PfSimWorld->GetCharacterById(LocalID)))
	{
		pBot->SetCore(savedCore);
		pBot->m_Pos = savedPos;
		pBot->m_FreezeTime = savedFreeze;
	}
	return true;
}


bool CBotNet::PfEvalSequence(PfAStarRunContext &Context, const PfAState &cur, int curFreeze, int tickOffset,
	const std::vector<CNetObj_PlayerInput> &inSeq, PfChunkResult &out, bool FastSim)
{
	int LocalID = Context.LocalID;
	CCharacter *pBot = PfSimWorldBot(Context.pSimWorld, Context.pBaseWorld, LocalID);
	if(!pBot)
		return false;
	pBot = PfSpawnSimBot(Context.pSimWorld, LocalID, cur.Pos, cur.Vel,
		cur.HookState, cur.HookPos, cur.HookDir, cur.HookTick, curFreeze, cur.Jumped);
	if(!pBot)
		return false;
	CCharacterCore c = pBot->GetCore();
	c.m_JumpedTotal = cur.JumpedTotal;
	pBot->SetCore(c);
	CCharacterCore savedCore = pBot->GetCore();
	vec2 savedPos = pBot->m_Pos;
	int savedFreeze = pBot->m_FreezeTime;
	PfSimulateChunk(Context.pSimWorld, LocalID, pBot, inSeq, Context.SimStartTick + tickOffset, out,
		Context.pForbiddenGrid, Context.pCustomFinishGrid, FastSim, Context.ExactGoal, Context.ExactGoalPos,
		Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
	if((pBot = Context.pSimWorld->GetCharacterById(LocalID)))
	{
		pBot->SetCore(savedCore);
		pBot->m_Pos = savedPos;
		pBot->m_FreezeTime = savedFreeze;
	}
	return true;
}

float CBotNet::PfSeqScore(const std::vector<vec2> &vFinishes, const PfChunkResult &res, bool freezeSupport)
{
	if(res.died && !res.reachedFinish)
		return -1e18f;
	if(res.forbiddenTicks > 0)
		return -1e18f;
	if(!freezeSupport && res.freezeTicks > 0)
		return -1e18f;
	if(res.reachedFinish)
		return 1e9f - (float)res.traj.size();
	return -PfAStarHeuristic(res.endPos, PfGoalPos(vFinishes,res.endPos));
}

float CBotNet::PfSeqScore(const PfAStarRunContext &Context, const PfChunkResult &res)
{
	if(res.died && !res.reachedFinish) return -1e18f;
	if(res.forbiddenTicks > 0) return -1e18f;
	if(!Context.FreezeSupport && res.freezeTicks > 0) return -1e18f;
	if(res.reachedFinish) return 1e9f - (float)res.traj.size();
	return -PfAStarContextHeuristic(Context, res.endPos);
}

void CBotNet::PfSeqApplyEnd(PfAState &st, const PfChunkResult &res)
{
	st.Pos = res.endPos;
	st.Vel = res.endVel;
	st.HookState = res.endHookState;
	st.HookPos = res.endHookPos;
	st.HookDir = res.endHookDir;
	st.HookTick = res.endHookTick;
	st.Jumped = res.endJumped;
	st.JumpedTotal = res.endJumpedTotal;
}

void CBotNet::PfSeqAppend(std::vector<vec2> &fullTraj, std::vector<PfHookSeg> &fullSegs,
	std::vector<CNetObj_PlayerInput> &fullInputs, const PfChunkResult &res, const std::vector<CNetObj_PlayerInput> &inSeq)
{
	int used = (int)res.traj.size() - 1;
	for(int t = 0; t < used && t < (int)inSeq.size(); t++)
		fullInputs.push_back(inSeq[t]);
	for(size_t k = 1; k < res.traj.size(); k++)
		fullTraj.push_back(res.traj[k]);
	for(const PfHookSeg &s : res.hookSegs)
		fullSegs.push_back(s);
}

void CBotNet::PfSeqFinalize(PfAState cur, int curFreeze, int tickOffset, std::vector<vec2> &fullTraj,
	std::vector<PfHookSeg> &fullSegs, std::vector<CNetObj_PlayerInput> &fullInputs)
{
	std::lock_guard<std::mutex> lock(m_PfDataMutex);
	AStarNode node;
	node.Core = cur;
	node.FreezeTime = curFreeze;
	node.Grounded = false;
	node.G = (float)tickOffset;
	node.H = 0.0f;
	node.F = node.G;
	node.ParentIdx = 0;
	node.PrimIdx = 0;
	node.PrimTicks = 0;
	node.TickOffset = tickOffset;
	node.FreezeChainTicks = 0;
	node.ForbiddenChainTicks = 0;
	node.Traj = std::move(fullTraj);
	node.Inputs = std::move(fullInputs);
	node.HookSegs = std::move(fullSegs);
	m_PfAGoalIdx = PfNodeAppend(std::move(node));
}

void CBotNet::PfSeqFinalize(PfAStarRunContext &Context, PfAState cur, int curFreeze, int tickOffset,
	std::vector<vec2> &fullTraj, std::vector<PfHookSeg> &fullSegs,
	std::vector<CNetObj_PlayerInput> &fullInputs)
{
	AStarNode node;
	node.Core = cur;
	node.FreezeTime = curFreeze;
	node.Grounded = false;
	node.G = (float)tickOffset;
	node.H = 0.0f;
	node.F = node.G;
	node.ParentIdx = 0;
	node.PrimIdx = 0;
	node.PrimTicks = 0;
	node.TickOffset = tickOffset;
	node.Traj = std::move(fullTraj);
	node.Inputs = std::move(fullInputs);
	node.HookSegs = std::move(fullSegs);
	std::lock_guard<std::mutex> Lock(*Context.pDataMutex);
	Context.GoalIdx = PfNodeAppend(*Context.pSearch, std::move(node));
}

void CBotNet::PfRheaWorker(PfAStarRunContext &Context)
{
	int LocalID = Context.LocalID;
	static const int s_aPopulation[] = {12, 12, 24, 48, 96, 128};
	static const int s_aGenerations[] = {5, 5, 10, 10, 10, 15};
	const int Effort = pf_clamp(Context.Effort, 0, 6);
	int Pop = Effort == 6 ? Context.RheaPopulation : s_aPopulation[Effort];
	int Gens = Effort == 6 ? Context.RheaGenerations : s_aGenerations[Effort];
	float W = PfAStarContextWeight(Context) / 100.0f;
	if(W < 1.0f)
		W = 1.0f;
	if(W > 20.0f)
		W = 20.0f;
	CCollision *pColl = Context.pSimWorld->Collision();
	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}
	bool freezeSupport = Context.FreezeSupport != 0;
	int64_t simBudget = pf_clamp(Context.NodeBudget, 1000, 100000000);

	uint64_t rngState = 0x9E3779B97F4A7C15ull ^ (uint64_t)(uint32_t)Context.SimStartTick;
	auto rnd = [&]() -> uint64_t {
		rngState ^= rngState << 13;
		rngState ^= rngState >> 7;
		rngState ^= rngState << 17;
		return rngState;
	};
	auto rndInt = [&](int n) -> int { return (int)(rnd() % (uint64_t)(n > 0 ? n : 1)); };

	std::vector<int> pop;
	pop.push_back(0);

	int64_t sims = 0;
	int gens = 0;
	bool done = false;
	const bool FastSim = Context.FastSim != 0;
	std::vector<CNetObj_PlayerInput> one(1);
	PfChunkResult res;
	while(!done && !PfSearchCancelled(Context) &&
		PfNodeTotal(*Context.pSearch) < simBudget)
	{
		for(int g = 0; g < Gens && !done && !PfSearchCancelled(Context); g++)
		{
			if(pop.empty())
				break;
			int parentIdx = pop[0];
			if(pop.size() > 1)
			{
				int a = pop[rndInt((int)pop.size())];
				int b = pop[rndInt((int)pop.size())];
				parentIdx = (PfNodeGet(*Context.pSearch, a).F <= PfNodeGet(*Context.pSearch, b).F) ? a : b;
			}
			AStarNode parent = PfNodeGet(*Context.pSearch, parentIdx);
			for(size_t pi = 0; pi < pop.size(); pi++)
			{
				if(pop[pi] == parentIdx)
				{
					pop.erase(pop.begin() + pi);
					break;
				}
			}
			gens++;
			if(parent.FreezeTime > 0)
			{
				int ft = parent.FreezeTime;
				std::vector<CNetObj_PlayerInput> ff(ft);
				for(int t = 0; t < ft; t++)
				{
					mem_zero(&ff[t], sizeof(ff[t]));
					ff[t].m_TargetY = -1;
				}
				PfChunkResult resFF;
				sims++;
				if(!PfEvalSequence(Context, parent.Core, parent.FreezeTime, parent.TickOffset, ff, resFF, false)
					|| (resFF.died && !resFF.reachedFinish) || resFF.forbiddenTicks > 0)
					continue;
				ft = resFF.ticksSimulated;
				if(ft <= 0)
					continue;
				ff.resize(ft);
				AStarNode child;
				child.Core = parent.Core;
				PfSeqApplyEnd(child.Core, resFF);
				child.FreezeTime = resFF.endFreezeTime;
				child.Grounded = pColl->IsOnGround(child.Core.Pos, CCharacterCore::PhysicalSize());
				child.G = parent.G + (float)ft;
				child.H = PfAStarContextHeuristic(Context, child.Core.Pos);
				child.F = child.G + W * child.H;
				child.ParentIdx = parentIdx;
				child.PrimIdx = 0;
				child.PrimTicks = ft;
				child.TickOffset = parent.TickOffset + ft;
				child.FreezeChainTicks = parent.FreezeChainTicks + ft;
				child.ForbiddenChainTicks = parent.ForbiddenChainTicks + resFF.forbiddenTicks;
				child.Traj = std::move(resFF.traj);
				child.Inputs = std::move(ff);
				child.HookSegs = std::move(resFF.hookSegs);
				const bool ChildFinish = resFF.reachedFinish || PfAStarContextAtGoal(Context, resFF.endPos);
				const int ChildFreezeChain = child.FreezeChainTicks;
				const int ChildForbiddenChain = child.ForbiddenChainTicks;
				int childIdx;
				{
					std::lock_guard<std::mutex> lock(*Context.pDataMutex);
					childIdx = PfNodeAppend(*Context.pSearch, std::move(child));
				}
				if(ChildFinish && (freezeSupport || ChildFreezeChain == 0) && ChildForbiddenChain == 0)
				{
					Context.GoalIdx = childIdx;
					done = true;
					break;
				}
				pop.push_back(childIdx);
				continue;
			}
			CNetObj_PlayerInput aC[128];
			int aCodes[128];
			const PfHookTargets *pTargets = (parent.Core.HookState == HOOK_IDLE)
				? PfAStarHookTargetsFor(*Context.pSearch, parent.Core, pColl, hookLength)
				: nullptr;
			int nC = PfBuildTickCandidates(parent.Core, pColl, hookLength, pTargets, aC, aCodes);
			for(int ci = 0; ci < nC && !done; ci++)
			{
				one[0] = aC[ci];
				sims++;
				if(!PfEvalSequence(Context, parent.Core, parent.FreezeTime, parent.TickOffset, one, res, FastSim))
					continue;
				if(res.died && !res.reachedFinish)
					continue;
				if(res.forbiddenTicks > 0)
					continue;
				if(!freezeSupport && res.freezeTicks > 0)
					continue;
				PfAState endCore = parent.Core;
				PfSeqApplyEnd(endCore, res);
				bool endGrounded = pColl->IsOnGround(endCore.Pos, CCharacterCore::PhysicalSize());
				float newG = parent.G + 1.0f;
				uint64_t key = PfAStarKey(endCore, res.endFreezeTime, endGrounded);
				const float *pOldG = Context.pSearch->m_BestG.Find(key);
				if(pOldG && *pOldG <= newG)
					continue;
				Context.pSearch->m_BestG.Set(key, newG);
				AStarNode child;
				child.Core = endCore;
				child.FreezeTime = res.endFreezeTime;
				child.Grounded = endGrounded;
				child.G = newG;
				child.H = PfAStarContextHeuristic(Context, endCore.Pos);
				child.F = child.G + W * child.H;
				child.ParentIdx = parentIdx;
				child.PrimIdx = aCodes[ci];
				child.AimX = aC[ci].m_TargetX;
				child.AimY = aC[ci].m_TargetY;
				child.PrimTicks = 1;
				child.TickOffset = parent.TickOffset + 1;
				child.FreezeChainTicks = parent.FreezeChainTicks + res.freezeTicks;
				child.ForbiddenChainTicks = parent.ForbiddenChainTicks + res.forbiddenTicks;
				if(child.H < Context.pBestH->load(std::memory_order_relaxed))
					Context.pBestH->store(child.H, std::memory_order_relaxed);
				const bool ChildFinish = res.reachedFinish || PfAStarContextAtGoal(Context, res.endPos);
				const int ChildFreezeChain = child.FreezeChainTicks;
				const int ChildForbiddenChain = child.ForbiddenChainTicks;
				int childIdx;
				{
					std::lock_guard<std::mutex> lock(*Context.pDataMutex);
					childIdx = PfNodeAppend(*Context.pSearch, std::move(child));
				}
				if(ChildFinish && (freezeSupport || ChildFreezeChain == 0) && ChildForbiddenChain == 0)
				{
					Context.GoalIdx = childIdx;
					done = true;
					break;
				}
				pop.push_back(childIdx);
			}
		}
		*Context.pExpandCount = gens;
		if(Context.pSearch->m_Nodes.size() >= PF_NODE_SEG_SIZE)
			PfCompactNodeSegment(*Context.pSearch, *Context.pDataMutex);
		if(!done)
		{
			std::sort(pop.begin(), pop.end(), [&](int a, int b) { return PfNodeGet(*Context.pSearch, a).F < PfNodeGet(*Context.pSearch, b).F; });
			if((int)pop.size() > Pop)
				pop.resize(Pop);
			if(pop.empty())
				break;
		}
		if(!done && !pop.empty() && (gens % 64 == 0 || (Context.LivePrefix && gens <= 8)))
		{
			if(Context.pPreviewPath)
			{
				if(Context.LivePrefix && Context.pOwner)
				{
					std::vector<CNetObj_PlayerInput> vInputs;
					PfBuildNodeInputs(*Context.pSearch, pop[0], vInputs);
					Context.pOwner->RtPfPublishLivePrefix(Context, std::move(vInputs));
				}
				std::vector<vec2> vPath;
				std::vector<PfHookSeg> vSegs;
				PfBuildNodePath(*Context.pSearch, pop[0], vPath, vSegs);
				if(!vPath.empty())
				{
					if(Context.pPreviewMutex)
					{
						std::lock_guard<std::mutex> Lock(*Context.pPreviewMutex);
						*Context.pPreviewPath = std::move(vPath);
					}
					else
						*Context.pPreviewPath = std::move(vPath);
				}
			}
			else if(Context.LegacyPreview)
				PfAStarResimulatePath(pop[0]);
		}
		if(!done && gens % 4096 == 0 && gens > 0)
			dbg_msg("pathfinder", "RHEA progress: %d generations, %lld sims, %d nodes", gens, (long long)sims, PfNodeTotal(*Context.pSearch));
	}
	if(done)
	{
		const AStarNode Goal = PfNodeGet(*Context.pSearch, Context.GoalIdx);
		dbg_msg("pathfinder", "RHEA done: %d ticks (%lld sims, %d nodes)", Goal.TickOffset, (long long)sims, PfNodeTotal(*Context.pSearch));
		return;
	}
	dbg_msg("pathfinder", "RHEA stopped: %lld sims, %d nodes", (long long)sims, PfNodeTotal(*Context.pSearch));
}

void CBotNet::PfBmctsWorker(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pBaseWorld || !Context.pSimWorld || !Context.pGoalTiles ||
		!Context.pDataMutex || !Context.pCancel || !Context.pExpandCount)
	{
		if(Context.LegacyPreview)
		{
			m_PfThreadResult.store(-1);
			m_PfThreadRunning.store(false);
		}
		return;
	}
	if(Context.GoalIdx == 0)
	{
		if(!Context.LegacyPreview)
		{
			std::vector<vec2> Traj{Context.RootCore.Pos, Context.RootCore.Pos};
			std::vector<PfHookSeg> Segs;
			std::vector<CNetObj_PlayerInput> Inputs(1);
			mem_zero(&Inputs[0], sizeof(Inputs[0]));
			Inputs[0].m_TargetY = -1;
			PfSeqFinalize(Context, Context.RootCore, Context.RootFreeze, 1, Traj, Segs, Inputs);
		}
		else
		{
			m_PfThreadResult.store(1);
			m_PfThreadRunning.store(false);
		}
		return;
	}
	const std::vector<vec2> &vFinishes = *Context.pGoalTiles;
	int LocalID = Context.LocalID;
	int Iters = Context.MctsIters;
	int HookAngles = Context.HookAngles;
	CCollision *pColl = Context.pSimWorld->Collision();
	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}
	bool freezeSupport = Context.FreezeSupport != 0;
	int64_t simBudget = pf_clamp(Context.NodeBudget, 1000, 100000000);

	uint64_t rngState = 0xC0FFEE123456789ull ^ (uint64_t)(uint32_t)Context.SimStartTick;
	auto rnd = [&]() -> uint64_t {
		rngState ^= rngState << 13;
		rngState ^= rngState >> 7;
		rngState ^= rngState << 17;
		return rngState;
	};
	auto rndInt = [&](int n) -> int { return (int)(rnd() % (uint64_t)(n > 0 ? n : 1)); };

	struct BNode
	{
		int parent;
		int depth;
		std::vector<CNetObj_PlayerInput> in;
		PfAState st;
		int freeze;
		int nCand;
		int chainFreeze;
		int chainForbidden;
		double sum;
		int visits;
		std::vector<int> children;
	};
	std::vector<BNode> nodes;
	BNode rootNode;
	rootNode.parent = -1;
	rootNode.depth = 0;
	{
		const AStarNode Root = PfNodeGet(*Context.pSearch, 0);
		rootNode.st = Root.Core;
		rootNode.freeze = Root.FreezeTime;
	}
	rootNode.nCand = -1;
	rootNode.chainFreeze = 0;
	rootNode.chainForbidden = 0;
	rootNode.sum = 0.0;
	rootNode.visits = 0;
	nodes.push_back(rootNode);

	int64_t sims = 0;
	int iters = 0;
	bool done = false;
	std::vector<CNetObj_PlayerInput> winPath;
	int bestLeaf = -1;
	double bestLeafScore = -1e300;
	auto buildPreview = [&](int leafIdx) {
		if(!Context.LegacyPreview && !Context.pPreviewPath) return;
		std::vector<int> chain;
		for(int b = leafIdx; b >= 0; b = nodes[b].parent)
			chain.push_back(b);
		std::reverse(chain.begin(), chain.end());
		if(Context.LivePrefix && Context.pOwner)
		{
			std::vector<CNetObj_PlayerInput> vInputs;
			for(size_t i = 1; i < chain.size(); ++i)
			{
				const auto &Inputs = nodes[chain[i]].in;
				vInputs.insert(vInputs.end(), Inputs.begin(), Inputs.end());
			}
			Context.pOwner->RtPfPublishLivePrefix(Context, std::move(vInputs));
		}
		std::vector<vec2> path;
		std::vector<PfHookSeg> segs;
		path.push_back(nodes[0].st.Pos);
		for(size_t i = 1; i < chain.size(); i++)
		{
			const BNode &c = nodes[chain[i]];
			const BNode &p = nodes[chain[i - 1]];
			path.push_back(c.st.Pos);
			if(c.st.HookState == HOOK_GRABBED && p.st.HookState != HOOK_GRABBED)
				segs.push_back({c.st.Pos, c.st.HookPos});
		}
		if(Context.pPreviewPath)
		{
			if(Context.pPreviewMutex)
			{
				std::lock_guard<std::mutex> lock(*Context.pPreviewMutex);
				*Context.pPreviewPath = std::move(path);
			}
			else
				*Context.pPreviewPath = std::move(path);
			return;
		}
		std::lock_guard<std::mutex> lock(*Context.pDataMutex);
		m_PfVPath = std::move(path);
		m_PfVHookSegs = std::move(segs);
	};

	while(!done &&
		!(Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) &&
		!(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)) &&
		(int)nodes.size() < simBudget)
	{
		for(int it = 0; it < Iters && !done &&
			!(Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) &&
			!(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)); it++)
		{
			if((Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
				(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)) ||
				(int)nodes.size() >= simBudget)
				break;
			int node = 0;
			while(true)
			{
				int curFreeze = nodes[node].freeze;
				int curDepth = nodes[node].depth;
				PfAState curSt = nodes[node].st;
				if(curFreeze > 0)
				{
					if(!nodes[node].children.empty())
					{
						node = nodes[node].children[0];
						continue;
					}
					const int EdgeTicks = curFreeze;
					std::vector<CNetObj_PlayerInput> edge(EdgeTicks);
					for(int t = 0; t < EdgeTicks; t++)
					{
						mem_zero(&edge[t], sizeof(edge[t]));
						edge[t].m_TargetY = -1;
					}
					PfChunkResult r1;
					sims++;
					if(!PfEvalSequence(Context, curSt, curFreeze, curDepth, edge, r1, false))
						break;
					BNode ch;
					ch.parent = node;
					ch.depth = curDepth + (int)edge.size();
					ch.in = std::move(edge);
					ch.st = curSt;
					PfSeqApplyEnd(ch.st, r1);
					ch.freeze = r1.endFreezeTime;
					ch.nCand = -1;
					ch.chainFreeze = nodes[node].chainFreeze + curFreeze;
					ch.chainForbidden = nodes[node].chainForbidden + r1.forbiddenTicks;
					ch.sum = 0.0;
					ch.visits = 0;
					nodes.push_back(std::move(ch));
					int childIdx = (int)nodes.size() - 1;
					nodes[node].children.push_back(childIdx);
					if((r1.reachedFinish || PfAStarContextAtGoal(Context, r1.endPos)) &&
						(freezeSupport || nodes[childIdx].chainFreeze == 0) && nodes[childIdx].chainForbidden == 0)
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += 1e6;
							nodes[b].visits++;
						}
						winPath.clear();
						for(int b = childIdx; b > 0; b = nodes[b].parent)
							winPath.insert(winPath.begin(), nodes[b].in.begin(), nodes[b].in.end());
						done = true;
					}
					else if((r1.died && !r1.reachedFinish) || r1.forbiddenTicks > 0 || nodes[childIdx].chainForbidden > 0 || (!freezeSupport && nodes[childIdx].chainFreeze > 0))
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += -1e5;
							nodes[b].visits++;
						}
					}
					else
					{
						double sc = (double)PfSeqScore(Context, r1);
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += sc;
							nodes[b].visits++;
						}
						if(sc > bestLeafScore)
						{
							bestLeafScore = sc;
							bestLeaf = childIdx;
						}
					}
					break;
				}
				int nCand = nodes[node].nCand;
				if(nCand < 0)
				{
					CNetObj_PlayerInput aTmp[128];
					const PfHookTargets *pTargets = (curSt.HookState == HOOK_IDLE)
						? PfAStarHookTargetsFor(*Context.pSearch, curSt, pColl, hookLength)
						: nullptr;
					nCand = PfBuildTickCandidates(curSt, pColl, hookLength, pTargets, aTmp, nullptr);
					nodes[node].nCand = nCand;
				}
				if(nCand == 0)
				{
					for(int b = node; b >= 0; b = nodes[b].parent)
					{
						nodes[b].sum += -1e5;
						nodes[b].visits++;
					}
					break;
				}
				if((int)nodes[node].children.size() < nCand)
				{
					CNetObj_PlayerInput aC[128];
					const PfHookTargets *pTargets = (curSt.HookState == HOOK_IDLE)
						? PfAStarHookTargetsFor(*Context.pSearch, curSt, pColl, hookLength)
						: nullptr;
					PfBuildTickCandidates(curSt, pColl, hookLength, pTargets, aC, nullptr);
					int tried = (int)nodes[node].children.size();
					int pick = tried + rndInt(nCand - tried);
					std::swap(aC[tried], aC[pick]);
					std::vector<CNetObj_PlayerInput> edge(1, aC[tried]);
					PfChunkResult r1;
					sims++;
					if(!PfEvalSequence(Context, curSt, curFreeze, curDepth, edge, r1, Context.FastSim != 0))
						break;
					BNode ch;
					ch.parent = node;
					ch.depth = curDepth + 1;
					ch.in = std::move(edge);
					ch.st = curSt;
					PfSeqApplyEnd(ch.st, r1);
					ch.freeze = r1.endFreezeTime;
					ch.nCand = -1;
					ch.chainFreeze = nodes[node].chainFreeze + r1.freezeTicks;
					ch.chainForbidden = nodes[node].chainForbidden + r1.forbiddenTicks;
					ch.sum = 0.0;
					ch.visits = 0;
					nodes.push_back(std::move(ch));
					int childIdx = (int)nodes.size() - 1;
					nodes[node].children.push_back(childIdx);
					if((r1.reachedFinish || PfAStarContextAtGoal(Context, r1.endPos)) &&
						(freezeSupport || nodes[childIdx].chainFreeze == 0) && nodes[childIdx].chainForbidden == 0)
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += 1e6;
							nodes[b].visits++;
						}
						winPath.clear();
						for(int b = childIdx; b > 0; b = nodes[b].parent)
							winPath.insert(winPath.begin(), nodes[b].in.begin(), nodes[b].in.end());
						done = true;
					}
					else if((r1.died && !r1.reachedFinish) || r1.forbiddenTicks > 0 || nodes[childIdx].chainForbidden > 0 || (!freezeSupport && nodes[childIdx].chainFreeze > 0))
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += -1e5;
							nodes[b].visits++;
						}
					}
					else
					{
						double sc = (double)PfSeqScore(Context, r1);
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += sc;
							nodes[b].visits++;
						}
						if(sc > bestLeafScore)
						{
							bestLeafScore = sc;
							bestLeaf = childIdx;
						}
					}
					break;
				}
				float logN = logf((float)nodes[node].visits + 1.0f);
				double bestU = -1e300;
				int bestChild = -1;
				for(int cIdx : nodes[node].children)
				{
					const BNode &c = nodes[cIdx];
					double exploit = (c.visits > 0) ? c.sum / (double)c.visits : 1e18;
					double explore = 1.4 * sqrtf(logN / (float)(c.visits > 0 ? c.visits : 1));
					double u = exploit + explore;
					if(u > bestU)
					{
						bestU = u;
						bestChild = cIdx;
					}
				}
				if(bestChild < 0)
					break;
				node = bestChild;
			}
			iters++;
		}
		*Context.pExpandCount = iters;
		if(!done && bestLeaf >= 0)
			buildPreview(bestLeaf);
	}
	if(!winPath.empty())
	{
		const AStarNode Root = PfNodeGet(*Context.pSearch, 0);
		PfChunkResult res;
		if(PfEvalSequence(Context, Root.Core, Root.FreezeTime, 0, winPath, res, false) &&
			(res.reachedFinish || PfAStarContextAtGoal(Context, res.endPos)))
		{
			std::vector<vec2> fullTraj;
			fullTraj.push_back(Root.Core.Pos);
			std::vector<PfHookSeg> fullSegs;
			std::vector<CNetObj_PlayerInput> fullInputs;
			PfSeqAppend(fullTraj, fullSegs, fullInputs, res, winPath);
			int totalTicks = (int)res.traj.size() - 1;
			PfAState endSt = Root.Core;
			PfSeqApplyEnd(endSt, res);
			PfSeqFinalize(Context, endSt, res.endFreezeTime, totalTicks, fullTraj, fullSegs, fullInputs);
			dbg_msg("pathfinder", "BMCTS done: %d ticks (%lld sims)", totalTicks, (long long)sims);
			if(Context.LegacyPreview) m_PfThreadResult.store(1);
			if(Context.LegacyPreview) m_PfThreadRunning.store(false);
			return;
		}
	}
	if(bestLeaf >= 0)
		buildPreview(bestLeaf);
	dbg_msg("pathfinder", "BMCTS stopped: %lld sims, %d tree nodes", (long long)sims, (int)nodes.size());
	if(Context.LegacyPreview) m_PfThreadResult.store(-1);
	if(Context.LegacyPreview) m_PfThreadRunning.store(false);
}

void CBotNet::PfThreadStart()
{
	PfThreadStop();
	m_PfThreadResult.store(0);
	m_PfThreadCancel.store(false);
	m_PfThreadRunning.store(true);
	PfAStarRunContext Context = PfMakeAStarRunContext();
	if(!Context.ExactGoal)
		Context.InfoRunId = m_PfInfoRunId ? m_PfInfoRunId : PfInfoBegin(false);
	m_PfRunFreezeSupport = Context.FreezeSupport != 0;
	m_PfThread = std::thread(&CBotNet::PfThreadWorker, this, Context);
}

void CBotNet::PfThreadStop()
{
	if(!m_PfThread.joinable())
		return;
	m_PfThreadCancel.store(true);
	m_PfThread.join();
	m_PfThreadRunning.store(false);
	m_PfThreadCancel.store(false);
}
