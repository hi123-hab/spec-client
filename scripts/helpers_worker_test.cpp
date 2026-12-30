// White-box worker regression. The runner omits attack.cpp.o from the link.
#define __wrap_main RunExistingPhysics
#include "avoid_freeze_test.cpp"
#undef __wrap_main
#include "../src/game/client/components/kinetix/attack/attack.cpp"

extern "C" int __wrap_main(int argc, char **argv)
{
	if(argc != 2)
		return 2;
	auto Storage = CreateLocalStorage();
	CMap Map;
	if(!Map.Load(Storage.get(), argv[1], IStorage::TYPE_ABSOLUTE))
		return 2;
	CLayers Layers;
	Layers.Init(&Map, false, false);
	bool Ok = true;
	for(int Side : {-1, 1})
	{
		auto Engine = std::make_unique<CHelperClient>();
		auto Owner = std::make_unique<CGameClient>();
		auto &Game = *Owner;
		Game.m_pClient = Engine.get();
		Game.m_BotNet.OnInterfacesInit(&Game);
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		World.m_GameTick = 100;
		for(int X = 0; X < 50; ++X)
			for(int Y = 0; Y < 30; ++Y)
				Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y >= Floor / 32 ? TILE_SOLID : TILE_AIR);
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		CNetObj_PlayerInfo Info{};
		Game.m_Snap.m_pLocalInfo = &Info;
		const auto Add = [&](int Id, int Offset, bool Local) {
			auto *Tee = Spawn(World, Id, 720 + Offset * Side, Floor - 15, 0, 0, true);
			Tee->GiveWeapon(WEAPON_HAMMER);
			Tee->SetActiveWeapon(WEAPON_HAMMER);
			Tee->m_IsLocal = Local;
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			if(Local)
			{
				Game.m_aLocalIds[Id] = Id;
				Engine->m_aDummyConnected[Id] = Id != 0;
				for(auto &Input : Engine->m_aInputs[Id])
					Input.m_Tick = -1;
			}
			return Tee;
		};
		Add(0, -256, true);
		auto *Actor = Add(1, 0, true);
		auto *Target = Add(2, 240, false);
		Engine->m_State = IClient::STATE_ONLINE;
		g_Config.m_ClDummy = 0;
		g_Config.m_KxHelpers = g_Config.m_KxAutoMain = g_Config.m_KxTargetAll = 1;
		g_Config.m_KxAledEnabled = g_Config.m_KxTripleFly = g_Config.m_KxFlyRide = g_Config.m_KxCopyMoves = 0;
		g_Config.m_ClDummyControl = g_Config.m_ClDummyCopyMoves = g_Config.m_ClDummyHammer = 0;
		g_Config.m_KxTargetDist = 1000;
		g_Config.m_KxFireDist = 63;
		g_Config.m_KxHookDist = 400;
		g_Config.m_KxStandDist = 64;
		g_Config.m_KxRescue = g_Config.m_KxRescueAll = 0;
		HelpersZone::Mode = HelpersZone::TARGET;
		HelpersZone::Aggressive = true;
		HelpersZone::ActivePlayer = false;
		AledPrediction::GuardMode = AledPrediction::OFF;
		Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
		auto &Controller = *Game.m_BotNet.m_pHelpersController;
		auto &Impl = *Controller.m_pImpl;
		int Queued = 0, Applied = 0, Completed = 0;
		uint64_t LastCompletedEpoch = 0;
		int PreviousQueued = -100;
		bool Safe = true, Cadence = true, Press = false, FriendSafe = true;
		for(int T = 0; T < 60; ++T)
		{
			Engine->m_aPredTick[1] = World.GameTick() + 1;
			if(T == 1)
			{
				// Invalidate yesterday's sample inside Update, not before it.
				// Replacing this stale root must still respect the shared cadence.
				auto Core = Target->GetCore();
				Core.m_Pos.x += Side * 24;
				Target->m_Pos = Target->m_PrevPos = Core.m_Pos;
				Target->SetCore(Core);
			}
			if(T == 55)
				Game.m_aClients[2].m_Friend = true;
			// Keep diagnostic log intervals out of these cumulative assertions.
			Impl.m_DbgLastLog = time_get();
			const int WasQueued = Impl.m_DbgQueued;
			Controller.OnPrediction(Game.m_BotNet, Game);
			if(Impl.m_DbgQueued != WasQueued)
			{
				++Queued;
				Cadence &= World.GameTick() - PreviousQueued >= 2;
				PreviousQueued = World.GameTick();
			}
			{
				std::unique_lock<std::mutex> Lock(Impl.m_Mutex);
				auto Root = Impl.m_aSlots[1].m_pRoot;
				if(Root && !Root->m_Done)
					Safe &= Impl.m_Condition.wait_for(Lock, std::chrono::seconds(3), [&] { return Root->m_Done; });
				if(Root && Root->m_Done && Root->m_Succeeded && Root->m_Epoch != LastCompletedEpoch)
				{
					LastCompletedEpoch = Root->m_Epoch;
					++Completed;
				}
			}
			const int WasApplied = Impl.m_DbgApplied;
			CNetObj_PlayerInput Input{}, Repeat{};
			Safe &= Controller.ApplyInput(Game.m_BotNet, Game, 1, Input);
			Applied += Impl.m_DbgApplied != WasApplied;
			Safe &= Controller.ApplyInput(Game.m_BotNet, Game, 1, Repeat) && HelpersSameInput(Input, Repeat);
			Press |= Input.m_Fire & 1;
			if(std::getenv("SPEC_WORKER_TRACE") && (T % 5 == 0 || (Input.m_Fire & 1)))
				std::printf("worker trace side=%+d t=%d actor=(%.0f,%.0f) target=(%.0f,%.0f) input=%d,%d,%d,%d reload=%d applied=%d\n",
					Side, T, Actor->m_Pos.x, Actor->m_Pos.y, Target->m_Pos.x, Target->m_Pos.y,
					Input.m_Direction, Input.m_Jump, Input.m_Hook, Input.m_Fire, Actor->GetReloadTimer(), Applied);
			if(T >= 55)
				FriendSafe &= !(Input.m_Fire & 1) && !Input.m_Hook;
			Actor->OnDirectInput(&Input);
			Actor->OnPredictedInput(&Input);
			++World.m_GameTick;
			World.Tick();
			Safe &= !Actor->m_FreezeTime && !Actor->Core()->m_DeepFrozen && !Actor->Core()->m_LiveFrozen;
		}
		const float Travel = (Actor->m_Pos.x - 720) * Side;
		const bool Pass = Safe && Cadence && FriendSafe && Queued > 0 && Completed > 0 && Applied > 0 && Travel > 64 && Press;
		std::printf("helpers worker %+d: %s queued=%d completed=%d applied=%d cadence=%d travel=%.0f press=%d safe=%d friend=%d\n", Side,
			Pass ? "pass" : "FAIL", Queued, Completed, Applied, Cadence, Travel, Press, Safe, FriendSafe);
		Ok &= Pass;
		Controller.Stop();
		Engine->m_State = IClient::STATE_OFFLINE;
	}
	return Ok ? 0 : 1;
}
