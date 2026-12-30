// Spec Client integration regressions. Reuse the real engine/world fixture.
#define __wrap_main RunAvoidRegression
#include "avoid_freeze_test.cpp"
#undef __wrap_main

#include <game/localization.h>

namespace
{
bool SpecLocalization(IStorage &Storage)
{
	bool Ok = g_Localization.Load("data/languages/russian.txt", &Storage, nullptr);
	Ok &= !str_comp(Localize("Helpers", "spec client"), "Помощники");
	Ok &= !str_comp(Localize("Auto kill in freeze", "spec client"), "Автокилл во фризе");
	Ok &= !str_comp(Localize("spec client Logo", "spec client"), "Значок spec client");
	Ok &= !str_comp(Localize("Name: %s", "spec client"), "Имя: %s");
	Ok &= g_Localization.Load("data/tclient/languages/russian.txt", &Storage, nullptr, false);
	Ok &= g_Localization.Load("data/BestClient/languages/russian.txt", &Storage, nullptr, false);
	Ok &= !str_comp(BcLocalize("spec client Settings"), "Настройки spec client");
	Ok &= !str_comp(Localize("Helpers", "spec client"), "Помощники");
	Ok &= g_Localization.Load("", &Storage, nullptr);
	Ok &= !str_comp(Localize("Helpers", "spec client"), "Helpers");
	Ok &= g_Localization.Load("data/languages/russian.txt", &Storage, nullptr);
	Ok &= !str_comp(Localize("Helpers", "spec client"), "Помощники");
	g_Localization.Load("", &Storage, nullptr);
	std::printf("spec branding localization, layers and reload: %s\n", Ok ? "pass" : "FAIL");
	return Ok;
}

bool SpecHelpers(CLayers &Layers)
{
	using namespace HelpersZone;
	using namespace AledPrediction;
	bool Ok = true;
	for(int Sign : {-1, 1})
	for(int Case = 0; Case < 9; ++Case)
	{
		auto pEngine = std::make_unique<CHelperClient>();
		auto pGame = std::make_unique<CGameClient>();
		auto &Game = *pGame;
		Game.m_pClient = pEngine.get();
		Game.m_BotNet.OnInterfacesInit(&Game);
		Game.m_Controls.OnInterfacesInit(&Game);
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		pEngine->m_State = IClient::STATE_ONLINE;
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		g_Config.m_ClDummy = 0;
		g_Config.m_KxHelpers = g_Config.m_KxTargetAll = 1;
		g_Config.m_KxTargetDist = 2000;
		g_Config.m_KxRescue = g_Config.m_KxRescueAll = 0;
		g_Config.m_KxMain = -1;
		g_Config.m_KxAutoMain = 1;
		g_Config.m_KxFireDist = 63;
		g_Config.m_KxHookDist = 400;
		g_Config.m_KxStandDist = 64;
		g_Config.m_ClDummyCopyMoves = g_Config.m_ClDummyControl = g_Config.m_ClDummyHammer = 0;
		g_Config.m_KxAledEnabled = 0;
		GuardMode = OFF;
		GuardZone = TeamRescue = Aggressive = true;
		ActivePlayer = false;
		ChaseFreeze = Case != 4;
		Mode = Case >= 5 ? SPAWN : TARGET;
		Radius = DEFAULT_RADIUS;
		Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
		constexpr int Start = 22 * 32 + 16, Ground = Floor - 15;
		for(int X = 0; X < 50; ++X)
			for(int Y = 0; Y < 30; ++Y)
				Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
		const auto Add = [&](int Id, int X, bool Local, int Vx = 0) {
			auto *p = Spawn(World, Id, Start + X * Sign, Ground, Vx * Sign, 0, true);
			p->GiveWeapon(WEAPON_HAMMER);
			p->SetActiveWeapon(WEAPON_HAMMER);
			p->m_IsLocal = Local;
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			Game.m_aClients[Id].m_Friend = false;
			if(Local)
			{
				Game.m_aLocalIds[Id] = Id;
				pEngine->m_aDummyConnected[Id] = Id != 0;
				for(auto &Input : pEngine->m_aInputs[Id]) Input.m_Tick = -1;
			}
			return p;
		};
		const bool Active = Case == 0;
		auto *pActor = Add(Active ? 0 : 1, 0, true);
		if(Case >= 1 && Case <= 4)
		{
			auto Core = pActor->GetCore();
			Core.m_HookHitDisabled = true;
			pActor->SetCore(Core);
		}
		auto *pTarget = Add(2, Case >= 5 ? (Case == 8 ? 192 : Case == 7 ? 74 : 53) : 416, Case == 5 || Case == 7, Case == 7 ? -9 : 0);
		if(Case == 6) Game.m_aClients[2].m_Friend = true;
		if(Case >= 5 && Case <= 7) pTarget->m_FreezeTime = 150;
		if(Case >= 1 && Case <= 4)
			for(int H = 1; H <= 24; ++H)
				for(int X : {8, 9})
					Game.Collision()->SetCollisionAt(Start + Sign * X * 32, Floor - H * 32,
						Case == 2 ? TILE_DFREEZE : Case == 3 ? TILE_LFREEZE : TILE_FREEZE);
		if(Case >= 5)
		{
			RestorePoint(0, SPAWN, vec2(Start, Ground));
			if(Case == 7)
				for(int H = 1; H <= 24; ++H)
					Game.Collision()->SetCollisionAt(Start + Sign * 64, Floor - H * 32, TILE_FREEZE);
			if(Case == 8)
				for(int H : {1, 2})
					Game.Collision()->SetCollisionAt(Start + Sign * 96, Floor - H * 32, TILE_SOLID);
		}
		CNetObj_PlayerInput Input{};
		bool Safe = true, Press = false, Hook = false, Entered = false, Hit = false;
		float Farthest = 0.f;
		if(Active)
		{
			Safe &= !Game.m_BotNet.ApplyHelpersInput(0, &Input);
			ActivePlayer = true;
		}
		for(int T = 0; T < 360; ++T)
		{
			pEngine->m_aPredTick[Active ? 0 : 1] = ++World.m_GameTick;
			if(Active)
			{
				Safe &= Game.OnSnapInput(reinterpret_cast<int *>(&Input), 0, true) == sizeof(Input);
				const int OldSubtick = g_Config.m_ClSubTickAiming;
				g_Config.m_ClSubTickAiming = 1;
				Game.m_Controls.m_aMousePos[0] = vec2(-321.f, 987.f);
				Game.m_Controls.m_aInputData[0].m_TargetX = -321;
				Game.m_Controls.m_aInputData[0].m_TargetY = 987;
				const auto Same = [&](const CNetObj_PlayerInput &Other) { return !mem_comp(&Input, &Other, sizeof(Input)); };
				Safe &= Game.m_Controls.HelpersOwnsActiveInput(0) && Same(Game.m_Controls.FastInputSnapshot(0));
				Game.m_CloudInput.CheckNewInput(Game.m_Controls);
				Game.m_SnowInput.CheckNewInput(Game.m_Controls);
				Game.m_NextInput.CheckNewInput(Game.m_Controls);
				Game.m_MeowInput.CheckNewInput(Game.m_Controls);
				Safe &= Same(Game.m_CloudInput.Input(0)) && Same(Game.m_SnowInput.Input(0)) && Same(Game.m_NextInput.Input(0)) && Same(Game.m_MeowInput.Input(0));
				g_Config.m_ClSubTickAiming = OldSubtick;
			}
			else
				Safe &= Game.m_BotNet.ApplyHelpersInput(1, &Input);
			Press |= (Input.m_Fire & 1) != 0;
			Hook |= Input.m_Hook != 0;
			pActor->OnDirectInput(&Input);
			pActor->OnPredictedInput(&Input);
			World.Tick();
			Hit |= (Input.m_Fire & 1) && pActor->GetReloadTimer() > 0 && pTarget->Core()->m_Vel.y < -1.f;
			Farthest = std::max(Farthest, (pActor->m_Pos.x - Start) * Sign);
			Entered |= pActor->m_FreezeTime > 0;
			Safe &= !pActor->Core()->m_DeepFrozen && !pActor->Core()->m_LiveFrozen && pActor->m_Pos.y <= Ground + 8.f;
			if(Case >= 5 && Case <= 7 && !pTarget->m_FreezeTime && !GuardFreeze(World, 2, 0)) break;
		}
		const float Travel = (pActor->m_Pos.x - Start) * Sign;
		// Fight long enough to exercise repeated active/fast-input routing. The
		// target can rebound from a map boundary and turn the fight around; its
		// final x coordinate is not evidence that the initial approach failed.
		const bool Pass = Safe && (Case == 0 ? Press && Hit && Farthest > 320.f : Case == 1 ? Entered && Travel > 320.f :
			Case <= 4 ? !Entered && Travel < 256.f : Case <= 7 ? Press && !pTarget->m_FreezeTime && (Case != 7 || Hook) : Press && Farthest > 128.f);
		std::printf("spec %s %+d: %s travel=%.0f press=%d hook=%d frozen=%d target=%d\n",
			Case == 0 ? "active main player" : Case == 1 ? "chase through freeze" : Case == 2 ? "reject deep freeze" : Case == 3 ? "reject live freeze" :
			Case == 4 ? "disable freeze chase" : Case == 5 ? "guard rescues local teammate" : Case == 6 ? "guard rescues friend" : Case == 7 ? "aled at freeze exit" : "guard detours wall",
			Sign, Pass ? "pass" : "FAIL", Travel, Press, Hook, Entered, pTarget->m_FreezeTime);
		Ok &= Pass;
		ActivePlayer = false;
		Mode = TARGET;
		Game.m_BotNet.m_pHelpersController->Stop();
		pEngine->m_State = IClient::STATE_OFFLINE;
	}
	return Ok;
}

bool SpecWeapons(CLayers &Layers)
{
	using namespace AledPrediction;
	bool Ok = true;
	for(int Sign : {-1, 1})
	for(int Case = 0; Case < 17; ++Case)
	{
		auto pEngine = std::make_unique<CHelperClient>();
		auto pGame = std::make_unique<CGameClient>();
		auto &Game = *pGame;
		Game.m_pClient = pEngine.get();
		Game.m_BotNet.OnInterfacesInit(&Game);
		Game.m_Controls.OnInterfacesInit(&Game);
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		for(int X = 0; X < 50; ++X)
			for(int Y = 0; Y < 30; ++Y)
				Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
		const bool Rescue = Case == 2;
		const bool Integrated = Case == 12 || Case == 13;
		const int Weapon = Case == 1 || Case == 4 || Case == 6 ? WEAPON_GRENADE : Case == 2 || Case == 3 || Case == 15 ? WEAPON_LASER : Case == 14 ? WEAPON_GUN : WEAPON_SHOTGUN;
		const int Start = 22 * 32 + 16, Ground = Floor - 15;
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		const auto Add = [&](int Id, int Offset, bool Local) {
			auto *p = Spawn(World, Id, Start + Offset * Sign, Ground, 0, 0, true);
			p->m_IsLocal = Local;
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			if(Local)
			{
				Game.m_aLocalIds[Id] = Id;
				pEngine->m_aDummyConnected[Id] = Id != 0;
			}
			return p;
		};
		auto *pActor = Add(Case == 13 ? 0 : 1, 0, true);
		auto *pTarget = Add(2, 256, Rescue);
		pActor->GiveWeapon(WEAPON_HAMMER);
		pActor->GiveWeapon(Weapon);
		pActor->SetActiveWeapon(WEAPON_HAMMER);
		auto Core = pActor->GetCore();
		Core.m_HookHitDisabled = true;
		pActor->SetCore(Core);
		if(Case == 2 || Case == 3 || Case == 4) pTarget->m_FreezeTime = 150;
		if(Case == 5 || Case == 6)
		{
			Add(3, Case == 5 ? 128 : 278, false);
			Game.m_aClients[3].m_Friend = true;
		}
		if(Case == 7)
			for(int Y = 0; Y < Floor / 32; ++Y)
				Game.Collision()->SetCollisionAt(Start + Sign * 128, Y * 32, TILE_NOHOOK);
		if(Case == 8) pActor->SetWeaponAmmo(Weapon, 0);
		if(Case == 11) pTarget->SetSolo(true);
		if(Case == 16)
		{
			auto Moving = pTarget->GetCore();
			Moving.m_Vel.x = Sign * 10.f;
			Moving.m_Input.m_Direction = Sign;
			pTarget->SetCore(Moving);
			CNetObj_PlayerInput Run{};
			Run.m_Direction = Run.m_TargetX = Sign;
			pTarget->SetInput(&Run);
			pTarget->OnPredictedInput(&Run);
			for(int Y = 0; Y < Floor / 32; ++Y)
				Game.Collision()->SetCollisionAt(Start + Sign * 288, Y * 32, TILE_FREEZE);
		}
		if(Case == 14 || Case == 15)
		{
			World.m_WorldConfig.m_IsDDRace = false;
			World.m_WorldConfig.m_IsVanilla = true;
			auto VanillaCore = pActor->GetCore();
			VanillaCore.m_Jetpack = false;
			pActor->SetCore(VanillaCore);
		}
		HelpersZone::UseWeapons = Case != 9;
		HelpersZone::Mode = HelpersZone::TARGET;
		HelpersZone::ActivePlayer = Case == 13;
		g_Config.m_ClDummy = 0;
		g_Config.m_KxHelpers = g_Config.m_KxTargetAll = g_Config.m_KxAutoMain = 1;
		g_Config.m_KxTargetDist = 800;
		g_Config.m_KxRescue = g_Config.m_KxRescueAll = 0;
		g_Config.m_KxFireDist = 63;
		g_Config.m_KxHookDist = 400;
		g_Config.m_KxAledEnabled = Case == 12;
		GuardMode = Case == 12 ? NEARBY : OFF;
		if(Case == 12) Add(0, -256, true);
		ResetSlot(1);
		Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
		pEngine->m_State = IClient::STATE_ONLINE;
		CTargets Eligible{};
		Eligible[2] = !Rescue;
		CNetObj_PlayerInput Input{};
		Input.m_TargetX = Sign;
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		if(Case == 10) Input.m_Fire = 62;
		pActor->SetInput(&Input);
		bool Press = false, Safe = true;
		for(int T = 0; T < 24; ++T)
		{
			Input.m_Fire = (Input.m_Fire + (Input.m_Fire & 1)) & INPUT_STATE_MASK;
			Input.m_WantedWeapon = 0;
			const auto Before = CHelpersCharacterState::Capture(World, pActor->GetCid());
			const auto TargetBefore = CHelpersCharacterState::Capture(World, 2);
			if(Integrated)
			{
				pEngine->m_aPredTick[pActor->GetCid()] = World.GameTick();
				Safe &= Case == 12 ? GuardInput(Game, 1, World.GameTick(), Input) : Game.m_BotNet.ApplyHelpersInput(0, &Input);
			}
			else
				RangedInput(Game, *pActor, *pTarget, Input, Rescue, Eligible);
			Safe &= Before.Matches(World, pActor->GetCid()) && TargetBefore.Matches(World, 2);
			Press |= (Input.m_Fire & 1) && Input.m_WantedWeapon == Weapon + 1;
			pActor->OnDirectInput(&Input);
			++World.m_GameTick;
			pActor->OnPredictedInput(&Input);
			World.Tick();
			Safe &= !pActor->m_FreezeTime && !GuardHazard(World, pActor->GetCid());
		}
		const bool ShouldFire = Case <= 2 || Case == 10 || (Case >= 12 && Case <= 15);
		const float Shift = (pTarget->m_Pos.x - Start) * Sign - 256.f;
		const bool Pass = Safe && Press == ShouldFire && (!Press || (Weapon == WEAPON_SHOTGUN ? Shift < -4.f : Weapon == WEAPON_GRENADE ? Shift > 12.f : !Rescue || !pTarget->m_FreezeTime));
		static const char *s_apNames[] = {"shotgun switch and pull", "grenade aim and push", "laser teammate rescue", "no laser thaw of enemy", "no grenade at frozen enemy",
			"no shotgun through ally", "no grenade collateral", "no shot through wall", "no empty weapon", "disable ranged weapons", "ranged counter wrap", "no shot across solo",
			"Bodyguard uses shotgun", "active player uses shotgun", "vanilla gun lead", "vanilla laser hit", "do not undo a freeze throw"};
		std::printf("spec %s %+d: %s fire=%d shift=%.0f target=%d\n", s_apNames[Case], Sign, Pass ? "pass" : "FAIL", Press, Shift, pTarget->m_FreezeTime);
		Ok &= Pass;
		Game.m_BotNet.m_pHelpersController->Stop();
		pEngine->m_State = IClient::STATE_OFFLINE;
	}
	HelpersZone::ActivePlayer = false;
	HelpersZone::UseWeapons = true;
	GuardMode = OFF;
	g_Config.m_KxAledEnabled = 0;
	return Ok;
}

bool SpecRelations(CLayers &Layers)
{
	using namespace HelpersZone;
	using namespace AledPrediction;
	static const char *const aNames[] = {"war without all target", "war overrides old ally", "never rescue frozen war",
		"keep ordinary friend safe", "explicit target overrides old ally", "keep local foe safe",
		"helpers with idle triple fly", "active helpers with idle triple fly", "guard war overrides old ally",
		"guard war without target ids", "guard never thaws war", "guard with idle triple fly"};
	bool Ok = true;
	for(int Sign : {-1, 1})
	for(int Case = 0; Case < (int)std::size(aNames); ++Case)
	{
		auto pEngine = std::make_unique<CHelperClient>();
		auto pGame = std::make_unique<CGameClient>();
		auto &Game = *pGame;
		Game.m_pClient = pEngine.get();
		Game.m_BotNet.OnInterfacesInit(&Game);
		Game.m_Controls.OnInterfacesInit(&Game);
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		for(int X = 0; X < 50; ++X)
			for(int Y = 0; Y < 30; ++Y)
				Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		const auto Add = [&](int Id, int Offset, bool Local) {
			auto *pTee = Spawn(World, Id, 720 + Offset * Sign, Floor - 15, 0, 0, true);
			pTee->GiveWeapon(WEAPON_HAMMER);
			pTee->SetActiveWeapon(WEAPON_HAMMER);
			pTee->m_IsLocal = Local;
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			if(Local)
			{
				Game.m_aLocalIds[Id] = Id;
				pEngine->m_aDummyConnected[Id] = Id != 0;
				for(auto &Input : pEngine->m_aInputs[Id]) Input.m_Tick = -1;
			}
			return pTee;
		};
		auto *pMain = Add(0, Case == 5 ? 53 : -256, true);
		auto *pActor = Add(1, 0, true);
		auto *pTarget = Case == 5 ? pMain : Add(2, 53, false);
		const int Target = pTarget->GetCid();
		const bool Guard = Case >= 8;
		const bool Frozen = Case == 2 || Case == 10;
		const bool Conflict = Case == 6 || Case == 7 || Case == 11;
		g_Config.m_ClDummy = Case == 7 ? 1 : 0;
		g_Config.m_KxHelpers = g_Config.m_KxAutoMain = 1;
		g_Config.m_KxTargetAll = Case == 0 || Case == 4 || Case == 9 ? 0 : 1;
		g_Config.m_KxRescue = g_Config.m_KxRescueAll = 1;
		g_Config.m_KxTargetDist = 1000;
		g_Config.m_KxMainStandDist = 80;
		g_Config.m_KxStandDist = 64;
		g_Config.m_KxFireDist = 63;
		g_Config.m_KxHookDist = 400;
		g_Config.m_KxTripleFly = Conflict;
		g_Config.m_KxFlyRide = g_Config.m_KxCopyMoves = 0;
		g_Config.m_ClDummyCopyMoves = g_Config.m_ClDummyHammer = g_Config.m_ClDummyControl = 0;
		g_Config.m_KxAledEnabled = Guard;
		g_Config.m_KxAledUseDummies = 0;
		GuardMode = !Guard ? OFF : Case == 9 ? LIST : NEARBY;
		ResetSlot(1);
		Mode = TARGET;
		ActivePlayer = Case == 7;
		TeamRescue = true;
		UseWeapons = false;
		Game.m_aClients[Target].m_Foe = Case != 3 && Case != 4 && Case != 6 && Case != 7;
		Game.m_aClients[Target].m_Friend = Case == 1 || Case == 2 || Case == 3 || Case == 4 || Case == 8;
		Game.m_BotNet.m_BotsList[Target] = Case == 1 || Case == 2 || Case == 4 || Case == 8;
		Game.m_BotNet.m_RescueList[Target] = Case == 1 || Case == 2 || Case == 4 || Case == 8;
		Game.m_BotNet.m_TargetList[Target] = Case == 1 || Case == 2 || Case == 4 || Case == 8;
		if(Frozen) pTarget->m_FreezeTime = 150;
		pEngine->m_State = IClient::STATE_ONLINE;
		Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
		CNetObj_PlayerInput Input{};
		bool Press = false, Owned = true;
		for(int T = 0; T < (Frozen ? 50 : 80); ++T)
		{
			pEngine->m_aPredTick[1] = ++World.m_GameTick;
			const bool Applied = Guard ? GuardInput(Game, 1, pEngine->m_aPredTick[1], Input) : Game.m_BotNet.ApplyHelpersInput(1, &Input);
			Owned &= Applied;
			if(Case == 7 && Applied)
			{
				Owned &= Game.OnSnapInput(reinterpret_cast<int *>(&Input), 1, true) == sizeof(Input);
				Owned &= Game.m_Controls.HelpersOwnsActiveInput(1);
			}
			Press |= (Input.m_Fire & 1) != 0;
			pActor->OnDirectInput(&Input);
			pActor->OnPredictedInput(&Input);
			World.Tick();
		}
		const bool WantPress = Case != 2 && Case != 3 && Case != 5 && Case != 10;
		const bool Pass = Owned && Press == WantPress && (!Frozen || pTarget->m_FreezeTime > 0);
		std::printf("spec %s %+d: %s press=%d owned=%d frozen=%d\n", aNames[Case], Sign, Pass ? "pass" : "FAIL", Press, Owned, pTarget->m_FreezeTime);
		Ok &= Pass;
		Game.m_BotNet.m_pHelpersController->Stop();
		pEngine->m_State = IClient::STATE_OFFLINE;
	}
	g_Config.m_KxTripleFly = g_Config.m_KxAledEnabled = 0;
	g_Config.m_ClDummy = 0;
	GuardMode = OFF;
	ActivePlayer = false;
	UseWeapons = true;
	ResetSlot(1);
	return Ok;
}

bool SpecTactics(CLayers &Layers)
{
	using namespace AledPrediction;
	bool Ok = true;
	for(int Side : {-1, 1})
	for(int Case = 0; Case < 6; ++Case)
	{
		auto Engine = std::make_unique<CHelperClient>();
		auto Owner = std::make_unique<CGameClient>();
		auto &Game = *Owner;
		Game.m_pClient = Engine.get();
		Game.m_BotNet.OnInterfacesInit(&Game);
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		for(int X = 0; X < 50; ++X)
			for(int Y = 0; Y < 30; ++Y)
				Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		const int Start = Side > 0 ? 200 : 1400;
		const auto Add = [&](int Id, int Offset, bool Local) {
			auto *Tee = Spawn(World, Id, Start + Side * Offset, Floor - 15, 0, 0, true);
			Tee->m_IsLocal = Local;
			Tee->GiveWeapon(WEAPON_HAMMER);
			Tee->SetActiveWeapon(WEAPON_HAMMER);
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			Game.m_Snap.m_aCharacters[Id].m_Cur.m_X = round_to_int(Tee->m_Pos.x);
			Game.m_Snap.m_aCharacters[Id].m_Cur.m_Y = round_to_int(Tee->m_Pos.y);
			if(Local)
				Game.m_aLocalIds[Id] = Id;
			return Tee;
		};
		Add(0, -128, true);
		auto *Actor = Add(1, 0, true);
		auto *Target = Add(2, Case == 0 ? 1200 : Case == 4 ? 70 : 330, false);
		Engine->m_State = IClient::STATE_ONLINE;
		Engine->m_aDummyConnected[1] = true;
		g_Config.m_ClDummy = 0;
		g_Config.m_KxAledEnabled = 1;
		g_Config.m_KxHelpers = g_Config.m_KxTripleFly = g_Config.m_KxCopyMoves = g_Config.m_KxFlyRide = 0;
		g_Config.m_ClDummyCopyMoves = g_Config.m_ClDummyControl = g_Config.m_ClDummyHammer = 0;
		g_Config.m_KxAutoMain = 1;
		g_Config.m_KxTargetDist = 2000;
		g_Config.m_KxFireDist = 63;
		g_Config.m_KxMainStandDist = 80;
		HelpersZone::Aggressive = true;
		HelpersZone::Mode = HelpersZone::TARGET;
		GuardMode = NEARBY;
		ResetSlot(1);
		Target->m_FreezeTime = Case == 0 ? 0 : Case == 2 ? 5 : 1;
		if(Case == 3)
			Game.Collision()->SetCollisionAt(Target->m_Pos.x, Target->m_Pos.y, TILE_FREEZE);
		if(Case == 5)
			Game.m_aClients[2].m_FreezeEnd = -1;
		CNetObj_PlayerInput Input{};
		const bool Owned = GuardInput(Game, 1, 100, Input);
		const bool Pass = Owned && !(Input.m_Fire & 1) &&
			(Case == 0 ? Input.m_Direction == Side && GuardTarget(Game, 1) == 2 : Case == 1 ? Input.m_Hook != 0 : !Input.m_Hook);
		std::printf("spec %s %+d: %s dir=%d hook=%d\n", Case == 0 ? "Bodyguard honors 2000px target radius" :
			Case == 1 ? "precast hook arrives after thaw" : Case == 2 ? "no hook before thaw" : Case == 3 ? "no precast into freeze tile" :
			Case == 4 ? "no early close hook" : "no precast on indefinite freeze", Side, Pass ? "pass" : "FAIL", Input.m_Direction, Input.m_Hook);
		Ok &= Pass;
		Engine->m_State = IClient::STATE_OFFLINE;
	}
	g_Config.m_KxAledEnabled = 0;
	GuardMode = OFF;
	ResetSlot(1);
	return Ok;
}

bool SpecOverthrow(CLayers &Layers)
{
	bool Ok = true;
	for(int Side : {-1, 1})
	for(int PrefixTicks : {0, 2})
	{
		CCollision Collision;
		Collision.Init(&Layers);
		for(int X = 0; X < 50; ++X)
			for(int Y = 0; Y < 30; ++Y)
				Collision.SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
		for(int Y = 0; Y < Floor / 32; ++Y)
			Collision.SetCollisionAt(720 - Side * 64, Y * 32, TILE_FREEZE);
		auto World = std::make_shared<CGameWorld>();
		Setup(*World, Collision);
		auto *Actor = Spawn(*World, 1, 720, Floor - 15, 0, 0, true);
		auto *Target = Spawn(*World, 2, 720 + Side * 120, 650, -18 * Side, -4, true);
		Actor->m_IsLocal = true;
		Actor->GiveWeapon(WEAPON_HAMMER);
		Actor->SetActiveWeapon(WEAPON_HAMMER);
		auto Core = Actor->GetCore();
		Core.m_HookState = HOOK_GRABBED;
		Core.m_HookTick = 1;
		Core.SetHookedPlayer(2);
		Core.m_HookPos = Target->m_Pos;
		Actor->SetCore(Core);
		CNetObj_PlayerInput Held{};
		Held.m_Hook = 1;
		Held.m_TargetX = Side * 512;
		Held.m_Fire = 62;
		Held.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Actor->SetInput(&Held);
		const auto Before = CHelpersCharacterState::Capture(*World, 1);
		CHelpersRequest Request;
		Request.m_pWorld = World;
		Request.m_ActorId = 1;
		Request.m_TargetId = 2;
		Request.m_Task = EHelpersTask::ATTACK;
		Request.m_MaxTicks = 48;
		Request.m_MaxExpansions = 64;
		// Functional proof, not a timing benchmark. Live requests retain the
		// shared 2-6ms budget, tested separately by the worker cadence fixture.
		Request.m_BudgetMs = 300;
		Request.m_FireDistance = 63;
		const std::vector<CNetObj_PlayerInput> Prefix(PrefixTicks, Held);
		Request.m_GetRequiredPrefix = [&](auto &Out) { Out = Prefix; return true; };
		std::atomic<bool> Cancel{false};
		CHelpersResult Result;
		const bool Found = PfRunHelpersSearch(Request, Cancel, Result);
		bool Crossed = false, Released = false, Safe = true, Frozen = false, PrefixOk = true;
		for(size_t I = 0; I < Result.m_vInputs.size(); ++I)
		{
			const auto &Sample = Result.m_vSamples[I + 1];
			Crossed |= (Sample.m_Target.m_Pos.x - Sample.m_Actor.m_Pos.x) * Side < -10.f &&
				Sample.m_Target.m_Pos.y < Sample.m_Actor.m_Pos.y - 28.f;
			Released |= Crossed && !Result.m_vInputs[I].m_Hook;
			Frozen |= Sample.m_Target.m_Character.m_FreezeTime > 0;
			Safe &= !Sample.m_Actor.m_Character.m_FreezeTime;
			if(I < Prefix.size())
				PrefixOk &= !mem_comp(&Result.m_vInputs[I], &Prefix[I], sizeof(Held));
		}
		const bool Pass = Found && Result.m_ReachedGoal && Crossed && Released && Safe && Frozen && PrefixOk &&
			Result.m_vInputs.size() >= Prefix.size() && Before.Matches(*World, 1);
		std::printf("spec native overthrow %+d prefix=%d: %s cross=%d release=%d frozen=%d safe=%d ticks=%zu\n",
			Side, PrefixTicks, Pass ? "pass" : "FAIL", Crossed, Released, Frozen, Safe, Result.m_vInputs.size());
		Ok &= Pass;
	}
	return Ok;
}

bool SpecFreezeKill(CLayers &Layers)
{
	auto pEngine = std::make_unique<CHelperClient>();
	auto pGame = std::make_unique<CGameClient>();
	auto &Game = *pGame;
	Game.m_pClient = pEngine.get();
	Game.m_BotNet.OnInterfacesInit(&Game);
	Game.Collision()->Init(&Layers);
	Setup(Game.m_PredictedWorld, *Game.Collision());
	Spawn(Game.m_PredictedWorld, 1, 720, Floor - 15, 0, 0, true);
	Game.m_aLocalIds[1] = 1;
	Game.m_aClients[1].m_Active = true;
	Game.m_aClients[1].m_FreezeEnd = 100000;
	CNetObj_PlayerInfo Info{};
	Game.m_Snap.m_pLocalInfo = &Info;
	Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
	pEngine->m_State = IClient::STATE_ONLINE;
	pEngine->m_aDummyConnected[1] = pEngine->m_Alive = true;
	pEngine->m_Confirmed.m_Y = Floor - 15;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxHelpers = 1;
	g_Config.m_KxBotKillOnFreezeSec = 1;
	g_Config.m_KxBotKillOnFreeze = 0;
	HelpersZone::KillOnFall = false;
	const auto Step = [&](int Count) {
		for(int T = 0; T < Count; ++T)
		{
			++pEngine->m_aCurGameTick[1];
			Game.m_BotNet.UpdateFreezeKill();
		}
	};
	Step(100);
	bool Ok = !pEngine->m_Kills;
	g_Config.m_KxBotKillOnFreeze = 1;
	Step(25);
	g_Config.m_KxBotKillOnFreeze = 0;
	Step(100);
	Ok &= !pEngine->m_Kills && !Game.m_BotNet.m_aDummies[1].m_FreezeStartTick;
	g_Config.m_KxBotKillOnFreeze = 1;
	Step(49);
	Ok &= !pEngine->m_Kills;
	Step(3);
	Ok &= pEngine->m_Kills == 1;
	Step(100);
	Ok &= pEngine->m_Kills == 1 && !pEngine->m_WrongConnection;
	Game.m_BotNet.m_pHelpersController->ResetLife(Game.m_BotNet, 1);
	g_Config.m_ClDummy = 1;
	HelpersZone::ActivePlayer = true;
	Step(100);
	Ok &= pEngine->m_Kills == 1;
	std::printf("spec freeze kill toggle, reset and active protection: %s kills=%d\n", Ok ? "pass" : "FAIL", pEngine->m_Kills);
	HelpersZone::ActivePlayer = false;
	HelpersZone::KillOnFall = true;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxBotKillOnFreeze = 1;
	g_Config.m_KxBotKillOnFreezeSec = 5;
	Game.m_BotNet.m_pHelpersController->Stop();
	pEngine->m_State = IClient::STATE_OFFLINE;
	return Ok;
}
}

extern "C" int __wrap_main(int argc, char **argv)
{
	if(argc != 3 || (str_comp(argv[1], "--spec") && str_comp(argv[1], "--spec-map"))) return RunAvoidRegression(argc, argv);
	auto pStorage = CreateLocalStorage();
	CMap Map;
	if(!Map.Load(pStorage.get(), argv[2], IStorage::TYPE_ABSOLUTE)) return 2;
	CLayers Layers;
	Layers.Init(&Map, false, false);
	if(!str_comp(argv[1], "--spec-map"))
	{
		CCollision Collision;
		Collision.Init(&Layers);
		std::printf("map CRC=%u size=%dx%d\n", Map.Crc(), Collision.GetWidth(), Collision.GetHeight());
		for(int Y = 0; Y < Collision.GetHeight(); ++Y)
			for(int X = 0; X < Collision.GetWidth(); ++X)
			{
				const int I = Y * Collision.GetWidth() + X;
				if(Collision.GetTileIndex(I) == ENTITY_OFFSET + ENTITY_SPAWN || Collision.GetFrontTileIndex(I) == ENTITY_OFFSET + ENTITY_SPAWN)
					std::printf("spawn %d %d\n", X, Y);
			}
		if(std::getenv("DUMP_X"))
			for(int Y = std::atoi(std::getenv("DUMP_Y")); Y < std::atoi(std::getenv("DUMP_Y")) + 65; ++Y)
			{
				std::printf("%03d ", Y);
				for(int X = std::atoi(std::getenv("DUMP_X")); X < std::atoi(std::getenv("DUMP_X")) + 81; ++X)
				{
					const int Tile = Collision.GetTileIndex(Y * Collision.GetWidth() + X);
					const int I = Y * Collision.GetWidth() + X;
					std::putchar(Tile == TILE_SOLID ? '#' : Tile == TILE_NOHOOK ? 'X' : Tile == TILE_DEATH ? 'D' :
						Collision.IsTeleport(I) || Collision.IsEvilTeleport(I) || Collision.IsCheckTeleport(I) || Collision.IsCheckEvilTeleport(I) ? 'T' :
						Tile == TILE_FREEZE ? 'F' : Tile == TILE_UNFREEZE ? 'U' : Tile == ENTITY_OFFSET + ENTITY_SPAWN ? 'S' : '.');
				}
				std::puts("");
			}
		return 0;
	}
	g_Config.m_SvFreezeDelay = 3;
	bool Ok = SpecLocalization(*pStorage);
	Ok &= SpecHelpers(Layers);
	Ok &= SpecWeapons(Layers);
	Ok &= SpecRelations(Layers);
	Ok &= SpecTactics(Layers);
	Ok &= SpecOverthrow(Layers);
	Ok &= SpecFreezeKill(Layers);
	return Ok ? 0 : 1;
}
