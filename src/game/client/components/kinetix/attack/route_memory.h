#ifndef GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_ROUTE_MEMORY_H
#define GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_ROUTE_MEMORY_H

#include <base/vmath.h>
#include <engine/shared/protocol.h>

#include <array>
#include <cstddef>
#include <map>

class CGameClient;
class CGameWorld;
class IStorage;

namespace HelpersZone
{
// Main-thread only. A score can change the order of physics probes, never
// authorize an input. The only persistent data is tile/context and scores.
class CRouteMemory
{
public:
	explicit CRouteMemory(bool Combat = false) : m_Combat(Combat) {}
	enum EMove { WALK, JUMP, HOOK, NUM_MOVES };
	// The separate combat file uses the same compact three-score format.
	static constexpr EMove APPROACH = WALK, BRAKE = JUMP;
	using TScores = std::array<int, NUM_MOVES>;
	static constexpr size_t LIMIT = 2048;
	static unsigned Key(int Index, vec2 Delta, bool Grounded, float Vy)
	{
		const auto Axis = [](float D) { return D < -20.f ? 0 : D > 20.f ? 2 : 1; };
		const int Motion = Grounded ? 0 : Vy < -1.f ? 1 : 2;
		return (unsigned)Index * 32u + Axis(Delta.x) + 3 * Axis(Delta.y) + 9 * Motion;
	}
	TScores Scores(unsigned Key) const
	{
		const auto It = m_Scores.find(Key);
		return It == m_Scores.end() ? TScores{} : It->second;
	}
	bool Active(const CGameWorld &World, int Actor) const { return m_pWorld == &World && Actor >= 0 && Actor < MAX_CLIENTS && m_aSlots[Actor] >= 0; }
	void Cancel(int Actor)
	{
		if(Actor >= 0 && Actor < MAX_CLIENTS)
			m_aTrials[Actor] = {};
	}
	void Record(int Actor, int Tick, unsigned Key, vec2 From, vec2 Goal, EMove Move);
	void Record(int Actor, int Tick, unsigned Key, vec2 From, vec2 Goal, EMove Move, int Target);
	void Observe(int Actor, int Tick, vec2 Pos, bool Frozen);
	void Update(CGameClient &Game, bool Enabled);
	void Load(IStorage &Storage, unsigned Crc);
	void Close(IStorage &Storage);
	size_t Size() const { return m_Scores.size(); }

private:
	struct CTrial
	{
		int m_Tick = -1;
		unsigned m_Key = 0;
		vec2 m_From{}, m_Goal{};
		EMove m_Move = WALK;
		int m_Target = -1;
		bool m_TargetFrozen = false;
		bool m_TargetObserved = false;
	};
	std::map<unsigned, TScores> m_Scores;
	std::array<CTrial, MAX_CLIENTS> m_aTrials{};
	std::array<int, MAX_CLIENTS> m_aSlots{};
	std::array<bool, MAX_CLIENTS> m_aGuard{};
	const CGameWorld *m_pWorld = nullptr;
	char m_aPath[96]{};
	bool m_Dirty = false;
	bool m_Combat = false;
	int m_LastTick = -1;
	int m_LastSave = -1;
	void Save(IStorage &Storage);
};

extern CRouteMemory Routes;
// Separate per-map experience: approach, brake, pull/throw. Never shares or
// rewrites navigation's existing .routes files.
extern CRouteMemory Combat;
extern bool LearnRoutes;
}

#endif
