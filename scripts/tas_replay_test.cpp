// Standalone save/load and multi-connection replay regressions.
#define __wrap_main RunExistingPhysics
#include "avoid_freeze_test.cpp"
#undef __wrap_main

// No graphics/chat renderer is needed to observe a rejected replay in this
// fixture. Only CGameClient::Echo is wrapped; TAS and its native physics stay real.
extern "C" void TasTestEcho(CGameClient *, const char *pText) asm("__wrap__ZN11CGameClient4EchoEPKc");
extern "C" void TasTestEcho(CGameClient *, const char *pText)
{
	std::printf("tas diagnostic: %s\n", pText);
}

extern "C" int __wrap_main(int argc, char **argv)
{
	if(argc < 3)
		return 2;
	auto Storage = CreateLocalStorage();
	CMap Map;
	if(!Map.Load(Storage.get(), argv[1], IStorage::TYPE_ABSOLUTE))
		return 2;
	CLayers Layers;
	Layers.Init(&Map, false, false);
	auto Engine = std::make_unique<CHelperClient>();
	auto Owner = std::make_unique<CGameClient>();
	auto &Game = *Owner;
	Game.m_pClient = Engine.get();
	Game.m_pStorage = Storage.get();
	Game.m_Tas.OnInterfacesInit(&Game);
	Game.m_BotNet.OnInterfacesInit(&Game);
	Game.Collision()->Init(&Layers);
	auto &World = Game.m_PredictedWorld;
	Setup(World, *Game.Collision());
	for(int X = 0; X < 50; ++X)
		for(int Y = 0; Y < 30; ++Y)
			Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
	std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
	for(int Slot : {0, 1})
	{
		auto *Tee = Spawn(World, Slot, 688 + Slot * 96, Floor - 15, 0, 0, true);
		Tee->GiveWeapon(WEAPON_HAMMER);
		Tee->SetActiveWeapon(WEAPON_HAMMER);
		Game.m_aLocalIds[Slot] = Slot;
		Game.m_aClients[Slot].m_Active = Game.m_Snap.m_aCharacters[Slot].m_Active = true;
		Game.m_aClients[Slot].m_Predicted = Tee->GetCore();
		for(auto &Input : Engine->m_aInputs[Slot])
			Input.m_Tick = -1;
	}
	Engine->m_State = IClient::STATE_ONLINE;
	Engine->m_aDummyConnected[1] = true;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxTasAutoPathfindDummies = 0;
	g_Config.m_KxTasAutoSyncDummies = 1;
	auto &Tas = Game.m_Tas;
	Tas.m_SavedStart.Core = World.GetCharacterById(0)->GetCore();
	World.GetCharacterById(0)->SaveFullState(&Tas.m_SavedStart.Char);
	STasDummyState Dummy{};
	Dummy.m_Slot = Dummy.m_Id = 1;
	Dummy.m_Core = World.GetCharacterById(1)->GetCore();
	World.GetCharacterById(1)->SaveFullState(&Dummy.m_Character);
	Tas.m_SavedStart.vDummies.push_back(Dummy);
	for(int T = 0; T < 8; ++T)
	{
		CTasTick Tick{};
		Tick.Tick = T + 1;
		Tick.Input.m_Direction = 1;
		Tick.Input.m_TargetX = 125;
		Tick.Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Tick.Input.m_Fire = T == 0 ? 1 : 2;
		Tick.Core = Tas.m_SavedStart.Core;
		STasDummyFrame Frame{};
		Frame.m_Slot = 1;
		Frame.m_Pos = Dummy.m_Core.m_Pos;
		Frame.m_Input = Tick.Input;
		Frame.m_Input.m_Direction = -1;
		Frame.m_Input.m_TargetX = -125;
		Frame.m_Input.m_Fire = T == 0 ? 63 : 0;
		Tick.vDummyInputs.push_back(Frame);
		Tas.m_vSaved.push_back(std::move(Tick));
	}
	const bool Written = Tas.WriteTakeFile(argv[2], "TAS-test", "two streams", "test", "");
	bool Ok = Written && Tas.LoadTakeFile(argv[2]) && Tas.m_vSaved.size() == 8 && Tas.TakeDummyCount() == 2;
	std::printf("tas native save/load with dummy: %s\n", Ok ? "pass" : "FAIL");
	if(!Ok)
		return 1;
	Tas.BeginRealPlayback();
	bool Replayed = Tas.IsRealPlaying();
	for(int T = 0; T < 8 && Replayed; ++T)
	{
		Engine->m_aPredTick[0] = Engine->m_aPredTick[1] = 100 + T;
		for(int Slot : {0, 1})
		{
			CNetObj_PlayerInput Input{}, Repeat{};
			Replayed &= Tas.ApplyTasRealDummyInput(Slot, &Input) && !Tas.m_RealHalted;
			Replayed &= Input.m_Direction == (Slot ? -1 : 1) && (Input.m_Fire & 1) == (T == 0);
			const int Index = Tas.m_aRealDummyIdx[Slot];
			Replayed &= Tas.ApplyTasRealDummyInput(Slot, &Repeat) && !mem_comp(&Input, &Repeat, sizeof(Input));
			Replayed &= Tas.m_aRealDummyIdx[Slot] == Index;
		}
	}
	std::printf("tas loaded dummy first frame, counters, lockstep and same-tick repeat: %s\n", Replayed ? "pass" : "FAIL");
	Ok &= Replayed;
	Tas.m_RealPlaying = false;
	Tas.BeginRealPlayback();
	Engine->m_aPredTick[0] = Engine->m_aPredTick[1] = 300;
	CNetObj_PlayerInput Missed{};
	const bool FirstMain = Tas.ApplyTasRealDummyInput(0, &Missed) && !Tas.m_RealHalted;
	Engine->m_aPredTick[0] = Engine->m_aPredTick[1] = 301;
	Tas.ApplyTasRealDummyInput(0, &Missed);
	const bool GapRejected = FirstMain && Tas.m_RealHalted && !Missed.m_Direction && !Missed.m_Hook && !(Missed.m_Fire & 1);
	std::printf("tas missing dummy after first frame still rejected: %s\n", GapRejected ? "pass" : "FAIL");
	Ok &= GapRejected;
	Tas.m_RealPlaying = false;
	Engine->m_aDummyConnected[1] = false;
	Tas.BeginRealPlayback();
	const bool DisconnectedRejected = !Tas.IsRealPlaying();
	std::printf("tas disconnected required dummy still rejected: %s\n", DisconnectedRejected ? "pass" : "FAIL");
	Ok &= DisconnectedRejected;
	Engine->m_aDummyConnected[1] = true;
	Tas.CancelPreparation();
	Tas.m_RealPreparing = Tas.m_PrepDriving = true;
	Tas.m_PrepStartTick = 100;
	Engine->m_aPredTick[0] = 100;
	STasPrepDummy Target{};
	Target.m_Slot = 1;
	Target.m_Target = vec2(1000, Floor - 15);
	Target.m_Route = true;
	Tas.m_vRealPrepTargets = {Target};
	for(int Frame = 0; Frame < 1000; ++Frame)
		Tas.UpdatePreparation();
	const bool FrameIndependent = Tas.IsPreparing();
	std::printf("tas preparation 1000 render frames on one game tick: %s\n", FrameIndependent ? "pass" : "FAIL");
	Ok &= FrameIndependent;
	Engine->m_aPredTick[0] = 851;
	Tas.UpdatePreparation();
	const bool Timeout = !Tas.IsPreparing();
	std::printf("tas preparation timeout after 751 game ticks: %s\n", Timeout ? "pass" : "FAIL");
	Ok &= Timeout;
	Tas.CancelPreparation();
	Tas.m_RealPreparing = Tas.m_PrepDriving = true;
	Tas.m_PrepStartTick = 900;
	Target.m_Target = World.GetCharacterById(1)->m_Pos;
	Tas.m_vRealPrepTargets = {Target};
	auto Moving = World.GetCharacterById(1)->GetCore();
	Moving.m_Vel = vec2(3, 0);
	World.GetCharacterById(1)->SetCore(Moving);
	Engine->m_aPredTick[0] = 901;
	for(int Frame = 0; Frame < 1000; ++Frame)
		Tas.UpdatePreparation();
	bool Stable = Tas.IsPreparing() && !Tas.IsRealPlaying();
	Moving.m_Vel = vec2(0, 0);
	World.GetCharacterById(1)->SetCore(Moving);
	Engine->m_aPredTick[0] = 902;
	for(int Frame = 0; Frame < 1000; ++Frame)
		Tas.UpdatePreparation();
	Stable &= Tas.IsPreparing() && Tas.m_vRealPrepTargets[0].m_StableTicks == 1;
	for(int Tick = 903; Tick <= 912; ++Tick)
	{
		Engine->m_aPredTick[0] = Tick;
		Tas.UpdatePreparation();
	}
	Stable &= !Tas.IsPreparing() && Tas.IsRealPlaying();
	std::printf("tas preparation waits for braking and 11 distinct stable ticks: %s\n", Stable ? "pass" : "FAIL");
	Ok &= Stable;
	Tas.m_RealPlaying = false;
	// Optional operator-provided takes are read only; never resave them.
	for(int I = 3; I < argc; ++I)
	{
		const bool Loaded = Tas.LoadTakeFile(argv[I]);
		std::printf("tas existing take load: %s ticks=%zu tees=%d\n", Loaded ? "pass" : "FAIL", Tas.m_vSaved.size(), Tas.TakeDummyCount());
		Ok &= Loaded;
	}
	Engine->m_State = IClient::STATE_OFFLINE;
	return Ok ? 0 : 1;
}
