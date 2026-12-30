#ifndef GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_BLOCK_ZONE_H
#define GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_BLOCK_ZONE_H

#include <base/vmath.h>

#include <map>
#include <optional>
#include <vector>

class CGameClient;
class CGameWorld;
class CBotNet;
struct CBotNetDummy;
class IConsole;
class IConfigManager;

namespace HelpersZone
{
	enum { TARGET, LEFT_WB, SPAWN, RIGHT_WB, COUNT };
	inline constexpr const char *const NAMES[] = {"Target", "Left WB", "Spawn", "Right WB"};
	extern int Mode;
	inline constexpr int MIN_RADIUS = 4, MAX_RADIUS = 30, DEFAULT_RADIUS = 14;
	extern int Radius;
	extern bool GuardZone;
	extern bool ActivePlayer;
	extern bool ChaseFreeze;
	extern bool TeamRescue;
	extern bool Aggressive;
	extern bool UseWeapons;
	extern bool KillOnFall;
	void Register(IConsole *pConsole, IConfigManager *pConfig, CGameClient *pGame);
	void RestorePoint(unsigned Crc, int Zone, vec2 Pos);
	void Mark(CGameClient &Game, bool Clear);
	vec2 Waypoint(CBotNet &Bot, CBotNetDummy &State, vec2 From, vec2 Point);

	// A transient jump, a lower spawn or a change of objective cannot arm a
	// kill. Sample only confirmed positions from this dummy's own snapshots.
	class CFallTracker
	{
		static constexpr int DROP = 6 * 32;
		int m_Actor = -1;
		int m_Goal = -1;
		int m_Last = -1;
		int m_Since = -1;
		float m_Level = 0;
		bool m_Sent = false;

	public:
		int FallingTarget(float Y) const { return m_Goal >= 0 && Y >= m_Level + DROP ? m_Goal : -1; }
		bool Update(int Actor, int Goal, float GoalY, float Y, int Tick, int Speed);
	};

	struct CPlatform
	{
		vec2 m_Centre{};
		float m_Left = 0.f, m_Right = 0.f;
		bool m_LeftFreeze = false, m_RightFreeze = false;
	};

	class CZone
	{
		int m_Revision = -1;
		int m_Mode = TARGET;
		int m_RetryTick = -1;
		vec2 m_FailedAt{};
		std::optional<vec2> m_Origin;
		std::optional<vec2> m_Point;
		std::optional<vec2> m_Spawn;
		std::optional<vec2> m_Approach;
		CPlatform m_Platform;
		int m_PlatformTick = -1, m_PlatformTeam = -1, m_PlatformRadius = 0;
		std::optional<vec2> m_GuidePoint;
		std::vector<int> m_vGuide;
		std::map<int, vec2> m_GuideStages;
		bool m_DeepRoute = false;

	public:
		std::optional<vec2> Resolve(CGameClient &Game, int Actor);
		std::optional<vec2> SpawnApproach(vec2 From) const;
		vec2 Guide(CGameWorld &World, int Actor, vec2 Point);
		bool DeepRoute() const { return m_DeepRoute; }
		void ResetActor(int Actor) { m_GuideStages.erase(Actor); }
		const CPlatform &Platform(const CGameWorld &World, int Actor, vec2 Centre, int Tiles);
	};
}

#endif
