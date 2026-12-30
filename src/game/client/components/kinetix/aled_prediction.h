#ifndef GAME_CLIENT_COMPONENTS_KINETIX_ALED_PREDICTION_H
#define GAME_CLIENT_COMPONENTS_KINETIX_ALED_PREDICTION_H

#include <base/vmath.h>
#include <engine/shared/protocol.h>
#include <game/gamecore.h>

#include <array>
#include <optional>

class CCharacter;
class CGameClient;
class CGameWorld;
struct CNetObj_PlayerInput;
namespace HelpersZone { struct CPlatform; }

namespace AledPrediction
{
	void Invalidate();
	void ResetSlot(int Slot);
	// One inactive connection protects the currently controlled tee.
	enum { OFF, RESCUE, LIST, NEARBY };
	extern int GuardMode;
	extern bool GuardHit;
	void GuardStatus(CGameClient &Game, char *pText, int Size);
	bool GuardSlot(const CGameClient &Game, int Slot);
	int GuardTarget(const CGameClient &Game, int Slot);
	bool GuardInput(CGameClient &Game, int Slot, int Tick, CNetObj_PlayerInput &Input);
	bool GuardFreeze(CGameWorld &World, int Id, int Lead);
	bool GuardHazard(const CGameWorld &World, int Id);
	bool GuardNeedsRoom(CGameWorld &World, int Actor, int Main);
	bool GuardFrozen(const CGameClient &Game, CCharacter &Tee);
	bool BlockProtected(const CGameClient &Game, CCharacter &Tee);
	bool CanHookThaw(CGameClient &Game, CCharacter &Actor, CCharacter &Target, int Slot, const CNetObj_PlayerInput &Input);
	void ProtectFrozen(CGameClient &Game, CCharacter &Actor, int Slot, int RescueId, CNetObj_PlayerInput &Input);
	void ProtectFrozen(CGameClient &Game, CCharacter &Actor, int Slot, int RescueId, CNetObj_PlayerInput &Input, int ThawTarget);
	bool OnSameBank(const CGameWorld &World, int Actor, vec2 From, vec2 To);
	bool ActiveFreeze(const CGameWorld &World, int Team, vec2 Pos);
	// Bounded pre-freeze prefixes of fully simulated jumps, shared within one
	// controller on a static map. No pointers into a prediction world.
	struct CZoneRuns
	{
		struct CStep
		{
			vec2 m_Pos, m_Vel;
			int m_Jumped, m_JumpedTotal, m_Direction, m_Jump;
		};
		struct CRun
		{
			int m_Tick = 0, m_Count = 0;
			int m_MaxFreezeDepth = 0;
			int m_Team, m_Jumps;
			vec2 m_Goal;
			CTuningParams m_Tuning;
			std::array<CStep, 96> m_aSteps;
		};
		std::array<CRun, MAX_CLIENTS> m_aRuns{};
		int m_MaxFreezeDepth = 3;
		bool m_AllowStaging = true;
		int m_ShaftTick = -1, m_ShaftTeam = -1, m_ShaftDepth = -1;
		int m_ShaftMaxFreeze = -1;
		vec2 m_ShaftPoint{};
		std::optional<vec2> m_Shaft;
	};
	bool ZoneCrossing(CGameWorld &World, CCharacter &Actor, vec2 Point, CNetObj_PlayerInput &Input, CZoneRuns *pRuns = nullptr);
	enum class EBlockAction
	{
		CHASE,
		PUSH,
		PULL,
		PRESS,
		DRAG,
		WAIT_THAW,
		CHANGE_SIDE,
		RELEASE,
		COVER,
	};
	EBlockAction BlockAction(CGameClient &Game, CCharacter &Actor, CCharacter &Target, bool Hammer, bool Hook,
		const HelpersZone::CPlatform *pPost = nullptr);
	using CTargets = std::array<bool, MAX_CLIENTS>;
	bool ClearSwing(CGameWorld &World, CCharacter &Actor, CCharacter &Target, CNetObj_PlayerInput &Input, const CTargets &aEligible);
	bool RescueSwing(CGameClient &Game, CCharacter &Actor, CCharacter &Target, const CNetObj_PlayerInput &Input);
	// Native weapon switch, projectile/beam, impact and collateral verification.
	bool RangedInput(CGameClient &Game, CCharacter &Actor, CCharacter &Target, CNetObj_PlayerInput &Input, bool Rescue, const CTargets &aEligible);
	bool AimPlayerHook(CGameWorld &World, CCharacter &Actor, CCharacter &Target, CNetObj_PlayerInput &Input);
	// Without a tee or waypoint, test the requested direction (including idle braking).
	void GuardMovement(CGameWorld &World, int Actor, int Target, float StandDistance, CNetObj_PlayerInput &Input, bool Pull,
		const vec2 *pWaypoint = nullptr, EBlockAction Action = EBlockAction::CHASE, const HelpersZone::CPlatform *pPost = nullptr);
}

#endif
