#ifndef GAME_CLIENT_COMPONENTS_KINETIX_AVOID_FREEZE_H
#define GAME_CLIENT_COMPONENTS_KINETIX_AVOID_FREEZE_H

#include <base/vmath.h>

#include <game/client/component.h>
#include <game/client/prediction/gameworld.h>
#include <generated/protocol.h>

#include <optional>
#include <vector>

class CAvoidFreeze : public CComponent
{
public:
	struct SBlatantSettings
	{
		int m_Mode = 0;
		bool m_AvoidFreeze = true;
		bool m_AvoidTeleport = false;
		bool m_AvoidDeath = false;
		bool m_Unfreeze = false;
		int m_UnfreezeTicks = 26;
		bool m_Nsif = true;
		bool m_PlayerPrediction = true;
		int m_AfkProtectionMs = 0;
		int m_CheckTicks = 26;
		int m_KickTicks = 26;
		bool m_Aim = false;
		int m_Angles = 5;
		int m_Fov = 90;
		bool m_Silent = false;
		bool m_AutoAim = false;
		bool m_AimAssist = true;
		bool m_TrackPoint = false;
		bool m_SafeTracking = false;
		bool m_DrawTrackPoint = false;
		bool m_DrawAim = false;
		bool operator==(const SBlatantSettings &) const = default;
	};

	int Sizeof() const override { return sizeof(*this); }
	void OnReset() override;
	void OnRender() override;
	void ApplyOverride();
	void ApplyPlayground(CGameWorld &World, int LocalId, CNetObj_PlayerInput &Input, vec2 MouseAim);
	void ResetPlaygroundPlan();

private:
	class CWorld
	{
	public:
		CWorld() = default;
		CWorld(const CWorld &Other);
		CWorld &operator=(const CWorld &Other) = delete;

		bool Valid() const { return m_pLocal != nullptr; }
		void CopyFrom(const CGameWorld &Source, int LocalId, CGameClient *pGame, bool PredictPlayers, bool Ultra);
		void Tick(const CNetObj_PlayerInput &Input);
		bool Frozen() const;
		bool OnUnfreezeTile() const;
		vec2 Position() const;
		float HookLength() const;
		std::optional<vec2> HookPoint(vec2 Aim) const;
		bool Incapacitated() const;
		int SearchBudget() const;
		int EdgeRetreat(const CNetObj_PlayerInput &Input) const;

		bool m_AvoidFreeze = true;
		bool m_AvoidTeleport = false;
		bool m_AvoidDeath = false;
		bool m_Ultra = false;

	private:
		CGameWorld m_World;
		CCharacter *m_pLocal = nullptr;
		int m_LocalId = -1;
		CGameClient *m_pGame = nullptr;
		int m_NumPlayers = 0;
	};

	struct SPlan
	{
		static constexpr int SAFE = 9999;
		std::vector<CNetObj_PlayerInput> m_vInputs;
		int m_Life = -1;
	};

	CNetObj_PlayerInput Action(const CNetObj_PlayerInput &Input, int Direction, int Hook) const;
	static int ConstantLife(const CWorld &World, const CNetObj_PlayerInput &Input, int CheckTicks);
	static int SequenceLife(const CWorld &World, const std::vector<CNetObj_PlayerInput> &vInputs);
	SPlan Greedy(const CWorld &World, CNetObj_PlayerInput Input, int CheckTicks,
		std::optional<vec2> Anchor = std::nullopt, int Budget = 0);
	std::vector<CNetObj_PlayerInput> AimCandidates(const CWorld &World, const CNetObj_PlayerInput &Input, vec2 MouseAim);
	SPlan SearchCandidates(const CWorld &World, const CNetObj_PlayerInput &Input, vec2 MouseAim);
	void UpdateTracking(CWorld &World, CNetObj_PlayerInput &Input, vec2 MouseAim);
	void BeginTick(int Slot, int LocalId, int Tick, const CNetObj_PlayerInput &Input);
	void ReadSettings();
	std::optional<CNetObj_PlayerInput> Decide(CWorld &World, CNetObj_PlayerInput Input, vec2 MouseAim);

	SBlatantSettings m_Settings;
	std::vector<CNetObj_PlayerInput> m_vLastPlan;
	std::optional<vec2> m_TrackPoint;
	std::optional<vec2> m_AssistPoint;
	std::optional<vec2> m_AutoAimPoint;
	int m_LastEvalTick = -1;
	CNetObj_PlayerInput m_LastEvalInput{};
	double m_LastInputChangeTime = 0.0;
	// The reference clears the stored plan when the local tee or the active
	// slot changes: a respawn or dummy switch must not consume another tee's
	// stored NSIF tail.
	int m_LastClientId = -1;
	int m_LastSlot = -1;
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_AVOID_FREEZE_H
