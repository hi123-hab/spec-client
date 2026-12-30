#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <game/client/prediction/entities/laser.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>

#include <base/vmath.h>
#include <base/math.h>
#include <base/time.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

static void KxLaserTick(CGameWorld &World, int ClientId, const CNetObj_PlayerInput &Input)
{
    if(CCharacter *pLocal = World.GetCharacterById(ClientId))
    {
        pLocal->OnDirectInput(&Input);
        ++World.m_GameTick;
        pLocal->OnPredictedInput(&Input);
        World.Tick();
    }
}

namespace
{
bool Frozen(const CCharacter *pChar)
{
	return !pChar || pChar->m_FreezeTime > 0 || pChar->Core()->m_DeepFrozen || pChar->Core()->m_LiveFrozen;
}

void CopyForLaser(CGameWorld &World, const CGameWorld &Source, int Id)
{
	World.CopyWorldIsolated(&Source);
	World.m_WorldConfig.m_PredictEvents = false;
	World.m_PredictedEvents.clear();
	World.m_WorldConfig.m_PredictFreeze = 1;
	World.m_WorldConfig.m_PredictWeapons = true;
	World.m_WorldConfig.m_PredictDDRace = true;
	if(auto *pLocal = World.GetCharacterById(Id))
		pLocal->m_CanMoveInFreeze = false;
}

// Confirm with the actual direct input, weapon queue, blockers and other shots.
// Only the new laser can earn a rescue. A previous beam or a teammate's hammer
// must not make an unrelated candidate look successful.
bool VerifyShot(const CGameWorld &Source, int Id, CNetObj_PlayerInput Shot, int Ticks, std::vector<vec2> *pPath)
{
	CGameWorld World;
	CopyForLaser(World, Source, Id);
	auto *pLocal = World.GetCharacterById(Id);
	if(!pLocal)
		return false;
	if(pPath)
	{
		pPath->clear();
		pPath->push_back(pLocal->m_Pos);
	}
	const auto *pOld = World.FindFirst(CGameWorld::ENTTYPE_LASER);
	pLocal->OnDirectInput(&Shot);
	auto *pLaser = static_cast<CLaser *>(World.FindFirst(CGameWorld::ENTTYPE_LASER));
	if(!pLaser || pLaser == pOld || pLaser->GetOwner() != Id || pLocal->GetActiveWeapon() != WEAPON_LASER)
		return false;
	for(int Step = 0; Step <= Ticks; ++Step)
	{
		if(pPath && pPath->back() != pLaser->GetPos())
			pPath->push_back(pLaser->GetPos());
		if(pLaser->DidSelfUnfreeze())
		{
			for(int i = 0; i < 2; ++i)
			{
				if(Frozen(World.GetCharacterById(Id)))
					return false;
				KxLaserTick(World, Id, Shot);
			}
			return !Frozen(World.GetCharacterById(Id));
		}
		// Tick destroys expired beams. Never keep a pointer into the next
		// tick once the beam has spent its energy.
		if(pLaser->GetEnergy() < 0 || Step == Ticks)
			return false;
		if(Step == 0)
		{
			++World.m_GameTick;
			pLocal->OnPredictedInput(&Shot);
			World.Tick();
			Shot.m_Fire = (Shot.m_Fire + 1) & INPUT_STATE_MASK;
		}
		else
			KxLaserTick(World, Id, Shot);
		if(!World.GetCharacterById(Id))
			return false;
	}
	return false;
}

struct SBeamFrame
{
	std::array<vec2, MAX_CLIENTS> m_aPositions;
	int m_FreezeTime;
};

// Until the first hit a rifle beam cannot affect anyone's motion. Forecast
// that motion once, sampling *before* character movement on each bounce tick.
// Then advance only CLaser for each angle, using the engine's collision code.
bool SearchShot(CGameWorld &Source, int Id, CNetObj_PlayerInput &Input, vec2 Mouse, float Radius, std::vector<vec2> *pPath)
{
	CCharacter *pShooter = Source.GetCharacterById(Id);
	if(Frozen(pShooter) || pShooter->GetReloadTimer() || !pShooter->GetWeaponGot(WEAPON_LASER) || !pShooter->GetWeaponAmmo(WEAPON_LASER))
		return false;
	const vec2 Origin = pShooter->m_Pos;
	const float Reach = Source.GetTuning(pShooter->GetOverriddenTuneZone())->m_LaserReach;
	const int Zone = Source.m_WorldConfig.m_UseTuneZones ? Source.Collision()->IsTune(Source.Collision()->GetMapIndex(Origin)) : 0;
	const auto *pTune = Source.GetTuning(Zone);
	const int Interval = std::max(1, 1 + (int)(Source.GameTickSpeed() * pTune->m_LaserBounceDelay / 1000.0f));
	const int DirectTicks = std::clamp(g_Config.m_KxLaserUnfreezeCurDirTicks, 1, 100);
	const int ScanTicks = std::clamp(g_Config.m_KxLaserUnfreezeTicks, 1, 50);
	const int Bounces = std::min((int)pTune->m_LaserBounceNum, std::max(DirectTicks, ScanTicks) / Interval);
	if(Reach <= 0 || Bounces < 1)
		return false;
	CGameWorld Forecast;
	CopyForLaser(Forecast, Source, Id);
	auto *pLocal = Forecast.GetCharacterById(Id);
	if(!pLocal)
		return false;
	std::vector<SBeamFrame> vFrames;
	auto Sample = [&] {
		auto &Frame = vFrames.emplace_back();
		Frame.m_FreezeTime = pLocal->m_FreezeTime;
		for(CEntity *p = Forecast.FindFirst(CGameWorld::ENTTYPE_CHARACTER); p; p = p->TypeNext())
			Frame.m_aPositions[static_cast<CCharacter *>(p)->GetCid()] = p->m_Pos;
	};
	const int Horizon = Bounces * Interval;
	bool Threat = false;
	for(int Tick = 1; Tick <= Horizon; ++Tick)
	{
		if(Tick % Interval == 0)
			Sample();
		if(Tick == Horizon)
			break;
		KxLaserTick(Forecast, Id, Input);
		pLocal = Forecast.GetCharacterById(Id);
		if(!pLocal || pLocal->Core()->m_DeepFrozen || pLocal->Core()->m_LiveFrozen)
			return false;
		Threat |= pLocal->m_FreezeTime > 0;
		if(!Threat && Tick >= g_Config.m_KxLaserUnfreezeTriggerTicks)
			return false;
	}
	if(!Threat)
		return false;

	struct SCandidate
	{
		vec2 m_Aim;
		int m_Bounces;
		float m_Miss;
	};
	const int Points = std::clamp(g_Config.m_KxLaserUnfreezeAngles, 1, 144);
	const float Span = std::clamp(g_Config.m_KxLaserUnfreezeFov, 5, 360) * pi / 180.0f;
	const float Center = angle(Mouse);
	std::array<SCandidate, 149> aShots;
	int Count = 0;
	int Validations = 0;
	auto Confirm = [&](vec2 Aim, int Ticks) {
		CNetObj_PlayerInput Shot = Input;
		Shot.m_TargetX = (int)Aim.x;
		Shot.m_TargetY = (int)Aim.y;
		Shot.m_WantedWeapon = WEAPON_LASER + 1;
		Shot.m_Fire = (Shot.m_Fire + 1) & INPUT_STATE_MASK;
		++Validations;
		if(!VerifyShot(Source, Id, Shot, Ticks, pPath))
			return false;
		Input = Shot;
		return true;
	};
	auto Probe = [&](vec2 Aim, int Ticks, bool Direct) {
		if(Aim == vec2(0, 0) || Interval > Ticks)
			return false;
		Forecast.m_GameTick = Source.GameTick();
		for(CEntity *p = Forecast.FindFirst(CGameWorld::ENTTYPE_CHARACTER); p; p = p->TypeNext())
			if(const auto *pInitial = Source.GetCharacterById(static_cast<CCharacter *>(p)->GetCid()))
				p->m_Pos = pInitial->m_Pos;
		CLaser Beam(&Forecast, Origin, normalize(Aim), Reach, Id, WEAPON_LASER);
		for(int Bounce = 1; Bounce <= Bounces && Bounce * Interval <= Ticks && Beam.GetEnergy() >= 0; ++Bounce)
		{
			const auto &Frame = vFrames[Bounce - 1];
			for(CEntity *p = Forecast.FindFirst(CGameWorld::ENTTYPE_CHARACTER); p; p = p->TypeNext())
				p->m_Pos = Frame.m_aPositions[static_cast<CCharacter *>(p)->GetCid()];
			pLocal->m_FreezeTime = Frame.m_FreezeTime;
			Forecast.m_GameTick += Interval;
			Beam.Tick();
			if(!Beam.DidSelfUnfreeze())
				continue;
			if(Direct)
				return Confirm(Aim, Ticks);
			aShots[Count++] = {Aim, Bounce, distance(Beam.GetPos(), pLocal->m_Pos)};
			break;
		}
		return false;
	};
	if(Probe(vec2(Input.m_TargetX, Input.m_TargetY), DirectTicks, true))
		return true;
	// A fresh hook uses exactly the same target as the shot.
	if(Input.m_Hook && pShooter->Core()->m_HookState == HOOK_IDLE)
		return false;
	const auto TryAngle = [&](vec2 Dir) {
		const vec2 Aim(round_to_int(Dir.x * Radius), round_to_int(Dir.y * Radius));
		Probe(Aim, ScanTicks, false);
	};
	// Mirror the predicted tee across the four nearest axis-aligned surfaces.
	// This finds narrow one-bounce returns between the regular angular samples.
	for(vec2 Axis : {vec2(1, 0), vec2(-1, 0), vec2(0, 1), vec2(0, -1)})
	{
		vec2 Wall;
		if(!Source.Collision()->IntersectLineTeleWeapon(Origin, Origin + Axis * Reach, nullptr, &Wall))
			continue;
		const vec2 Target = vFrames.front().m_aPositions[Id];
		const vec2 Dir = normalize(Target + Axis * (2 * dot(Wall - Target, Axis)) - Origin);
		if(dot(Dir, direction(Center)) >= std::cos(Span / 2))
			TryAngle(Dir);
	}
	for(int i = 0; i < Points; ++i)
		TryAngle(direction(Center + ((i + 0.5f) / Points - 0.5f) * Span));
	std::sort(aShots.begin(), aShots.begin() + Count, [](const SCandidate &A, const SCandidate &B) {
		if(A.m_Bounces != B.m_Bounces)
			return g_Config.m_KxLaserUnfreezeMostBounces ? A.m_Bounces > B.m_Bounces : A.m_Bounces < B.m_Bounces;
		return A.m_Miss < B.m_Miss;
	});
	for(int i = 0; i < Count && Validations < 4; ++i)
		if((!i || aShots[i].m_Aim != aShots[i - 1].m_Aim) && Confirm(aShots[i].m_Aim, ScanTicks))
			return true;
	return false;
}

bool PlanLaser(CGameWorld &Source, int Id, CNetObj_PlayerInput &Input, vec2 Mouse, float Radius, std::vector<vec2> *pPath)
{
	if(!(Input.m_PlayerFlags & PLAYERFLAG_PLAYING) || (Input.m_Fire & 1) || !Source.m_WorldConfig.m_IsDDRace || Source.m_WorldConfig.m_OldLaser)
		return false;
	CCharacter *pLocal = Source.GetCharacterById(Id);
	if(Frozen(pLocal) || !pLocal->GetWeaponGot(WEAPON_LASER) || !pLocal->GetWeaponAmmo(WEAPON_LASER) || pLocal->GetReloadTimer())
		return false;
	// A click can start and end between snapshots: even counters can still
	// contain a manual press. Keep the original weapon and aim for that shot.
	const int PreviousFire = pLocal->GetLatestInput().m_Fire;
	if((PreviousFire & 1) || CountInput(PreviousFire, Input.m_Fire).m_Presses)
		return false;
	Radius = Radius > 1 ? Radius : 400;
	if(pLocal->GetActiveWeapon() != WEAPON_LASER)
	{
		if(!g_Config.m_KxLaserUnfreezeAuto)
			return false;
		// Direct weapon selection reads the previous predicted input. Prepare
		// the switch a tick early only if a real shot will work afterwards.
		if(pLocal->GetCurrentInput().m_WantedWeapon != WEAPON_LASER + 1)
		{
			CGameWorld Prepared;
			CopyForLaser(Prepared, Source, Id);
			auto Next = Input;
			Next.m_WantedWeapon = WEAPON_LASER + 1;
			KxLaserTick(Prepared, Id, Next);
			if(SearchShot(Prepared, Id, Next, Mouse, Radius, nullptr))
				Input.m_WantedWeapon = WEAPON_LASER + 1;
			return false;
		}
	}
	return SearchShot(Source, Id, Input, Mouse, Radius, pPath);
}
}

void CBotNet::UpdateLaserUnfreeze()
{
	CGameClient *pGame = GameClient();
	if(!g_Config.m_KxLaserUnfreeze || !pGame || Client()->State() != IClient::STATE_ONLINE || !pGame->m_Snap.m_pLocalInfo || pGame->m_Snap.m_SpecInfo.m_Active)
		return;
	const int Slot = g_Config.m_ClDummy;
	const int Id = pGame->m_aLocalIds[Slot];
	auto &Controls = pGame->m_Controls;
	auto &Input = Controls.m_aInputData[Slot];
	if(!in_range(Id, MAX_CLIENTS - 1) || !pGame->m_Snap.m_aCharacters[Id].m_Active || (Input.m_Fire & 1))
		return;
	const int Before = Client()->PredGameTick(Slot) - 1;
	auto &Predicted = pGame->m_PredictedWorld;
	auto &Snapshot = pGame->m_GameWorld;
	auto &Base = Predicted.GameTick() <= Before && Predicted.GameTick() >= Snapshot.GameTick() && Predicted.GetCharacterById(Id) ? Predicted : Snapshot;
	CCharacter *pLocal = Base.GetCharacterById(Id);
	if(!pLocal || !pLocal->GetWeaponGot(WEAPON_LASER) || Base.GameTick() > Before || Before - Base.GameTick() > Client()->GameTickSpeed())
		return;
	CGameWorld Aligned;
	if(Base.GameTick() < Before)
	{
		CopyForLaser(Aligned, Base, Id);
		auto Last = pLocal->GetLatestInput();
		for(int Tick = Base.GameTick() + 1; Tick <= Before; ++Tick)
		{
			if(const int *pSent = Client()->GetInput(Tick, Slot))
				mem_copy(&Last, pSent, sizeof(Last));
			KxLaserTick(Aligned, Id, Last);
		}
	}
	std::vector<vec2> Path;
	if(!PlanLaser(Base.GameTick() == Before ? Base : Aligned, Id, Input, Controls.m_aMousePos[Slot], Controls.GetMaxMouseDistance(),
		g_Config.m_KxLaserUnfreezeShowAttempt ? &Path : nullptr))
		return;
	const vec2 Aim(Input.m_TargetX, Input.m_TargetY);
	Controls.m_SilentAimActive = g_Config.m_KxLaserUnfreezeSilent != 0;
	if(Controls.m_SilentAimActive)
		Controls.m_SilentAimOffset = Aim;
	else
		SetMousePos(pGame, Slot, Aim);
	if(!Path.empty())
	{
		m_LaserUnfreezePath = std::move(Path);
		m_LaserUnfreezePathTime = time_get();
	}
}

void CBotNet::ApplyPlaygroundLaserUnfreeze(CGameWorld &Source, int LocalId, CNetObj_PlayerInput &Input, vec2 Mouse)
{
	if(g_Config.m_KxLaserUnfreeze)
		PlanLaser(Source, LocalId, Input, Mouse, GameClient()->m_Controls.GetMaxMouseDistance(), nullptr);
}

// ── Render laser unfreeze path (Show attempt) ───────────────────
// Draws the successful laser path with 5-second linear fade.
// Uses trajectory line size + laser rifle inner color from settings.
void CBotNet::RenderLaserUnfreezePath()
{
    if(!g_Config.m_KxLaserUnfreezeShowAttempt)
        return;
    if(m_LaserUnfreezePath.empty())
        return;

    // 5-second fade
    constexpr float FADE_DURATION = 5.0f;
    float elapsed = (float)(time_get() - m_LaserUnfreezePathTime) / (float)time_freq();
    if(elapsed >= FADE_DURATION)
    {
        m_LaserUnfreezePath.clear();
        return;
    }

    float fadeAlpha = 1.0f - (elapsed / FADE_DURATION);

    CGameClient *pGame = GameClient();
    if(!pGame)
        return;

    // Color: laser rifle inner color (same as in-game laser)
    ColorRGBA BaseColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClLaserRifleInnerColor, true));
    // Alpha: trajectory alpha setting * fade
    float ConfigAlpha = KxLineAlpha(KX_LINE_LASER_UNFREEZE) * fadeAlpha; // v1.56.108: per-component
    // Line size: trajectory line size setting
    int LineSize = KxLineSize(KX_LINE_LASER_UNFREEZE);

    // v1.56.210: per-segment gradient color (only when Rainbow + Gradient are both ON).
    // Falls back to the laser rifle inner color otherwise (so the laser beam still
    // matches in-game laser rendering when gradient is off).
    bool LaserGradientActive =
        g_Config.m_KxLineLaserUnfreezeRainbow != 0 && g_Config.m_KxLineLaserUnfreezeGradient != 0;
    auto segCol = [&](int segIdx) -> ColorRGBA {
        if(LaserGradientActive)
        {
            ColorRGBA c = ColorRGBA(KxLineColorAt(KX_LINE_LASER_UNFREEZE, segIdx), true);
            c.a = ConfigAlpha;
            return c;
        }
        return ColorRGBA(BaseColor.r, BaseColor.g, BaseColor.b, ConfigAlpha);
    };

    pGame->Graphics()->TextureClear();
    pGame->Graphics()->BlendNormal();

    if(LineSize > 0)
    {
        // Thick line rendering using quads (same as RenderTrajectory)
        std::vector<IGraphics::CFreeformItem> vQuads;
        vQuads.reserve(m_LaserUnfreezePath.size() - 1);
        float HalfWidth = 0.5f + (float)(LineSize - 1) * 0.25f;

        for(size_t i = 1; i < m_LaserUnfreezePath.size(); i++)
        {
            vec2 p0 = m_LaserUnfreezePath[i - 1];
            vec2 p1 = m_LaserUnfreezePath[i];
            vec2 Dir = normalize(p1 - p0);
            vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;

            vQuads.emplace_back(
                p0.x - Perp.x, p0.y - Perp.y,
                p0.x + Perp.x, p0.y + Perp.y,
                p1.x - Perp.x, p1.y - Perp.y,
                p1.x + Perp.x, p1.y + Perp.y);
        }

        pGame->Graphics()->QuadsBegin();
        for(size_t i = 0; i < vQuads.size(); i++)
        {
            ColorRGBA c = segCol((int)i);
            pGame->Graphics()->SetColor(c.r, c.g, c.b, c.a);
            pGame->Graphics()->QuadsDrawFreeform(&vQuads[i], 1);
        }
        pGame->Graphics()->QuadsEnd();
    }
    else
    {
        // Thin line rendering (LineSize == 0)
        pGame->Graphics()->LinesBegin();

        for(size_t i = 1; i < m_LaserUnfreezePath.size(); i++)
        {
            ColorRGBA c = segCol((int)(i - 1));
            pGame->Graphics()->SetColor(c.r, c.g, c.b, c.a);
            IGraphics::CLineItem Line(
                m_LaserUnfreezePath[i - 1].x, m_LaserUnfreezePath[i - 1].y,
                m_LaserUnfreezePath[i].x, m_LaserUnfreezePath[i].y);
            pGame->Graphics()->LinesDraw(&Line, 1);
        }

        pGame->Graphics()->LinesEnd();
    }
}
