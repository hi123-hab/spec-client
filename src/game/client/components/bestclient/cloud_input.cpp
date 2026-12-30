/* Copyright © 2026 BestProject Team */
#include "cloud_input.h"
#include "inputs.h"

#include <engine/shared/config.h>

#include <game/client/components/controls.h>
#include <game/client/gameclient.h>

#include <cmath>

bool CCloudInput::IsActive() const
{
	return g_Config.m_BcInputs == BC_INPUTS_CLOUD && Amount() > 0.0f;
}

float CCloudInput::Amount() const
{
	return g_Config.m_BcCloudInputAmount / 100.0f;
}

int CCloudInput::SelfTickOffset() const
{
	return (int)std::ceil(Amount());
}

int CCloudInput::OthersTickOffset() const
{
	return g_Config.m_BcCloudInputOthers && Amount() > 0.0f ? 1 : 0;
}

CNetObj_PlayerInput &CCloudInput::Input(int Dummy)
{
	return m_aInput[Dummy];
}

const CNetObj_PlayerInput &CCloudInput::Input(int Dummy) const
{
	return m_aInput[Dummy];
}

bool CCloudInput::CheckNewInput(const CControls &Controls)
{
	bool NewInput = false;
	for(int Dummy = 0; Dummy < NUM_DUMMIES; Dummy++)
	{
		CNetObj_PlayerInput NextInput = Controls.FastInputSnapshot(Dummy);
		NewInput |= BcInputs::HasInputChange(m_aInput[Dummy], NextInput);
		if(Controls.HelpersOwnsActiveInput(Dummy))
		{
			m_aInput[Dummy] = NextInput;
			continue;
		}

		if(Dummy == g_Config.m_ClDummy && g_Config.m_ClSubTickAiming)
		{
			NextInput.m_TargetX = (int)Controls.m_aMousePos[Dummy].x;
			NextInput.m_TargetY = (int)Controls.m_aMousePos[Dummy].y;
		}

		m_aInput[Dummy] = NextInput;
	}

	return NewInput;
}

void CCloudInput::ApplyOffset(const CGameClient &GameClient, int ClientId, int &Tick, float &Intra) const
{
	if(!IsActive())
		return;
	const bool Local = GameClient.IsFastInputLocalClient(ClientId);
	if(!Local && (!g_Config.m_BcCloudInputOthers || !GameClient.m_ReceivedPreInput))
		return;

	const float Offset = Local ? Amount() : (float)OthersTickOffset();
	if(Offset <= 0.0f)
		return;

	const float ShiftedIntra = Intra + Offset;
	const int WholeTicks = (int)std::floor(ShiftedIntra);
	Tick += WholeTicks;
	Intra = ShiftedIntra - WholeTicks;
}

bool CCloudInput::TryGetPredPos(const CGameClient &GameClient, int ClientId, int Tick, float Intra, vec2 &OutPos) const
{
	if(!IsActive() || Tick <= 0 || !in_range(ClientId, MAX_CLIENTS - 1))
		return false;

	const int TickOffset = GameClient.IsFastInputLocalClient(ClientId) ? SelfTickOffset() : OthersTickOffset();
	const int MaxTick = GameClient.Client()->PredGameTick(g_Config.m_ClDummy) + TickOffset;
	if(Tick > MaxTick ||
		GameClient.m_aClients[ClientId].m_aPredTick[(Tick - 1) % 200] != Tick - 1 ||
		GameClient.m_aClients[ClientId].m_aPredTick[Tick % 200] != Tick)
		return false;

	OutPos = mix(GameClient.m_aClients[ClientId].m_aPredPos[(Tick - 1) % 200], GameClient.m_aClients[ClientId].m_aPredPos[Tick % 200], Intra);
	return true;
}
