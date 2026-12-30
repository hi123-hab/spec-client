// Standalone physics regression test. Link against a built game-client with
// --wrap=main. All tile edits are in the test process's private map copy.
#include <engine/client/client.h>
#include <engine/shared/config.h>
#include <engine/shared/datafile.h>
#include <engine/shared/map.h>
#include <engine/storage.h>
#include <game/client/components/kinetix/aled_prediction.h>
#include <game/client/components/kinetix/attack/block_zone.h>
#include <game/client/components/kinetix/attack/helpers.h>
#include <game/client/components/kinetix/attack/route_memory.h>
#include <game/client/components/kinetix/avoid_freeze.h>
#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/entities/laser.h>
#include <game/collision.h>
#include <game/layers.h>
#include <game/mapbugs.h>
#include <game/mapitems.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>

namespace
{
constexpr int Wall = 28 * 32;
constexpr int Floor = 24 * 32;
static CTuningParams s_aTunes[256];
static CMapBugs s_Bugs{};

// A small local-server fixture, generated only under the runner's temp dir.
enum class EArena { WALL, DROP, LAYERED, LASER, HOOK, PLATFORM, CLIMB, PULL, FALL, CURTAIN, CEILING, EDGE, WEAPONS };
bool WriteArena(IStorage *pStorage, const char *pPath, EArena Arena)
{
	const bool Drop = Arena == EArena::DROP;
	const bool Layered = Arena == EArena::LAYERED;
	CDataFileWriter Writer;
	if(!Writer.Open(pStorage, pPath, IStorage::TYPE_ABSOLUTE))
		return false;
	CMapItemVersion Version{1};
	Writer.AddItem(MAPITEMTYPE_VERSION, 0, sizeof(Version), &Version);
	CMapItemGroup_v1 Group{};
	Group.m_Version = 1;
	Group.m_ParallaxX = Group.m_ParallaxY = 100;
	Group.m_NumLayers = Layered ? 3 : 1;
	Writer.AddItem(MAPITEMTYPE_GROUP, 0, sizeof(Group), &Group);
	CTile aaTiles[32][50]{};
	for(auto &Tile : aaTiles[Floor / 32])
		Tile.m_Index = Drop ? TILE_FREEZE : TILE_SOLID;
	for(auto &Tile : aaTiles[Floor / 32 + 1])
		Tile.m_Index = TILE_SOLID;
	if(!Drop && !Layered)
		for(int y = 0; y < Floor / 32; ++y)
			aaTiles[y][Wall / 32].m_Index = TILE_FREEZE;
	aaTiles[Drop ? 11 : 23][10].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
	if(Arena == EArena::EDGE)
		aaTiles[23][27].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
	if(Arena == EArena::WEAPONS)
	{
		aaTiles[23][27].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
		aaTiles[23][26].m_Index = ENTITY_OFFSET + ENTITY_WEAPON_SHOTGUN;
	}
	if(Arena == EArena::FALL)
	{
		// Only the second spawn has a nine-tile drop. The wall prevents
		// recovery or a hammer from the main tee reaching the lower bank.
		aaTiles[23][10].m_Index = TILE_AIR;
		aaTiles[14][10].m_Index = aaTiles[14][23].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
		for(int X = 0; X < 18; ++X)
			aaTiles[15][X].m_Index = TILE_SOLID;
		for(int Y = 0; Y < 24; ++Y)
			aaTiles[Y][18].m_Index = TILE_NOHOOK;
	}
	if(Arena == EArena::PULL)
	{
		// Two tees on the left bank and the helper alone on the right.
		aaTiles[23][14].m_Index = aaTiles[23][22].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
		for(int Y = 0; Y < Floor / 32; ++Y)
			aaTiles[Y][18].m_Index = TILE_FREEZE;
	}
	if(Arena == EArena::CURTAIN)
	{
		for(int Y = 0; Y < Floor / 32; ++Y)
			aaTiles[Y][18].m_Index = aaTiles[Y][19].m_Index = TILE_FREEZE;
	}
	if(Arena == EArena::CEILING)
	{
		for(int X = 0; X < Wall / 32; ++X)
			aaTiles[Floor / 32 - 3][X].m_Index = TILE_FREEZE;
	}
	if(Arena == EArena::PLATFORM)
	{
		aaTiles[23][10].m_Index = TILE_AIR;
		aaTiles[21][10].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
		for(int X = 3; X <= 14; ++X)
			aaTiles[22][X].m_Index = TILE_SOLID;
		aaTiles[23][9].m_Index = TILE_SOLID;
	}
	if(Arena == EArena::CLIMB)
	{
		// The first spawn is on top; the furthest (second) is at the foot
		// of a nine-tile cliff. The third tee spawns on the upper ledge.
		for(int Y = 15; Y < 24; ++Y)
			for(int X = 0; X < 18; ++X)
				aaTiles[Y][X].m_Index = TILE_SOLID;
		aaTiles[14][10].m_Index = aaTiles[14][15].m_Index = aaTiles[23][22].m_Index = ENTITY_OFFSET + ENTITY_SPAWN;
	}
	if(Arena == EArena::HOOK)
		for(int Y = 15; Y < 23; ++Y)
			for(int X = 18; X < 26; ++X)
				aaTiles[Y][X].m_Index = TILE_SOLID;
	if(Arena == EArena::LASER)
	{
		aaTiles[23][13].m_Index = ENTITY_OFFSET + ENTITY_WEAPON_LASER;
		for(int Y = 0; Y < 30; ++Y)
		{
			for(int X = 25; X < 34; ++X)
				aaTiles[Y][X].m_Index = X == 28 ? TILE_FREEZE : TILE_AIR;
			aaTiles[Y][34].m_Index = TILE_SOLID;
		}
		for(auto &Tile : aaTiles[30])
			Tile.m_Index = TILE_SOLID;
	}
	CMapItemLayerTilemap_v2 Layer{};
	Layer.m_Layer.m_Type = LAYERTYPE_TILES;
	Layer.m_Version = 2;
	Layer.m_Width = 50;
	Layer.m_Height = 32;
	Layer.m_Flags = TILESLAYERFLAG_GAME;
	Layer.m_Color = {255, 255, 255, 255};
	Layer.m_ColorEnv = Layer.m_Image = -1;
	Layer.m_Data = Writer.AddData(sizeof(aaTiles), aaTiles);
	Writer.AddItem(MAPITEMTYPE_LAYER, 0, sizeof(Layer), &Layer);
	if(Layered)
	{
		CTile aaFront[32][50]{};
		CSwitchTile aaSwitch[32][50]{};
		for(int Y = 0; Y < Floor / 32; ++Y)
		{
			aaFront[Y][Wall / 32].m_Index = TILE_FREEZE;
			aaSwitch[Y][Wall / 32 + 10] = {1, TILE_FREEZE, 0, 3};
		}
		CMapItemLayerTilemap Extra{};
		static_cast<CMapItemLayerTilemap_v2 &>(Extra) = Layer;
		Extra.m_Version = 3;
		StrToInts(Extra.m_aName, std::size(Extra.m_aName), "Front");
		Extra.m_Flags = TILESLAYERFLAG_FRONT;
		Extra.m_Front = Writer.AddData(sizeof(aaFront), aaFront);
		Writer.AddItem(MAPITEMTYPE_LAYER, 1, sizeof(Extra), &Extra);
		Extra.m_Flags = TILESLAYERFLAG_SWITCH;
		StrToInts(Extra.m_aName, std::size(Extra.m_aName), "Switch");
		Extra.m_Switch = Writer.AddData(sizeof(aaSwitch), aaSwitch);
		Writer.AddItem(MAPITEMTYPE_LAYER, 2, sizeof(Extra), &Extra);
	}
	Writer.Finish();
	return true;
}

bool CheckRays(const CCollision &Collision)
{
	// On a map without teleport tiles, requesting the tele number forces
	// the original pixel-by-pixel weapon tracer with identical semantics.
	if(Collision.TeleLayer())
		return false;
	std::mt19937 Rng(31841);
	const auto Random = [&]() { return (int)(Rng() % 24001) / 8.0f - 500.0f; };
	int Hits = 0;
	for(int i = 0; i < 18000; ++i)
	{
		vec2 From(Random(), Random()), To(Random(), Random());
		const float Boundary = (int)(Rng() % 46) * 32.0f - 0.5f;
		switch(i % 9)
		{
		case 0: From.x = To.x = Boundary; break;
		case 1: From.y = To.y = Boundary; break;
		case 2: From.y = Boundary + 0.001f; To.y = Boundary - 0.001f; break;
		case 3: From.x = Boundary - 0.001f; To.x = Boundary + 0.001f; break;
		case 4: To = From; break;
		case 5: To = From + vec2(31.0f, 0); break;
		case 6: To = From + vec2(-800.0f, -800.0f); break;
		case 7: From.x = -4096; To.x = 4096; break;
		}
		for(bool Hook : {false, true})
		{
			int Tele = 0;
			vec2 A, B, BeforeA, BeforeB;
			const int Expected = Hook ? Collision.IntersectLineTeleHook(From, To, &A, &BeforeA) : Collision.IntersectLineTeleWeapon(From, To, &A, &BeforeA, &Tele);
			const int Result = Hook ? Collision.IntersectLineTeleHookFast(From, To, &B, &BeforeB) : Collision.IntersectLineTeleWeapon(From, To, &B, &BeforeB);
			if(Expected != Result || A != B || BeforeA != BeforeB || Tele)
			{
				std::printf("ray %d hook=%d from=%g,%g to=%g,%g hit=%d/%d pos=%g,%g/%g,%g before=%g,%g/%g,%g\n", i, Hook, From.x, From.y, To.x, To.y, Expected, Result, A.x, A.y, B.x, B.y, BeforeA.x, BeforeA.y, BeforeB.x, BeforeB.y);
				return false;
			}
			Hits += Result != 0;
		}
	}
	std::printf("36000 weapon/hook rays: %d hits; identical tile, endpoint and pre-hit coordinates\n", Hits);
	return Hits > 0 && Hits < 36000;
}

bool InputSlots()
{
	auto pGame = std::make_unique<CGameClient>();
	auto &Controls = pGame->m_Controls;
	Controls.OnInterfacesInit(pGame.get());
	Controls.OnReset();
	g_Config.m_BcInputDebounce = 0;
	g_Config.m_BcInputs = BC_INPUTS_FAST;
	g_Config.m_ClDummy = 0;
	for(int Slot = 0; Slot < NUM_DUMMIES; ++Slot)
	{
		g_Config.m_ClDummy = Slot;
		for(int Hook : {1, 0})
		{
			Controls.m_aInputData[Slot].m_Hook = Hook;
			if(!Controls.CheckNewInput() || Controls.CheckNewInput() ||
				!pGame->m_CloudInput.CheckNewInput(Controls) || pGame->m_CloudInput.CheckNewInput(Controls) ||
				!pGame->m_SnowInput.CheckNewInput(Controls) || pGame->m_SnowInput.CheckNewInput(Controls) ||
				!pGame->m_NextInput.CheckNewInput(Controls) || pGame->m_NextInput.CheckNewInput(Controls) ||
				!pGame->m_MeowInput.CheckNewInput(Controls) || pGame->m_MeowInput.CheckNewInput(Controls))
				return false;
		}
		g_Config.m_ClDummy = 0;
		Controls.m_aInputData[Slot].m_NextWeapon = 2;
		if(!Controls.CheckNewInput() || !pGame->m_CloudInput.CheckNewInput(Controls))
			return false;
	}
	std::printf("fast/cloud/snow/next/meow press + release: %d slots passed\n", NUM_DUMMIES);
	return true;
}

void Setup(CGameWorld &World, CCollision &Collision)
{
	World.Init(&Collision, s_aTunes, &s_Bugs);
	World.m_GameTick = 10000;
	auto &Config = World.m_WorldConfig;
	Config = {};
	Config.m_IsDDRace = Config.m_PredictDDRace = Config.m_PredictTiles = true;
	Config.m_InfiniteAmmo = Config.m_PredictWeapons = true;
	Config.m_PredictFreeze = 1;
}

CCharacter *Spawn(CGameWorld &World, int Id, int X, int Y, int Vx, int Vy, bool CanJump)
{
	CNetObj_Character Net{};
	Net.m_X = X;
	Net.m_Y = Y;
	Net.m_VelX = 256 * Vx;
	Net.m_VelY = 256 * Vy;
	Net.m_HookedPlayer = -1;
	Net.m_Weapon = WEAPON_HAMMER;
	auto *pChar = new CCharacter(&World, Id, &Net);
	World.InsertEntity(pChar);
	pChar->m_IsLocal = Id == 0;
	auto Core = pChar->GetCore();
	Core.m_Jumped = CanJump ? 0 : 2;
	Core.m_Jumps = 2;
	Core.m_JumpedTotal = CanJump ? 0 : 1;
	pChar->SetCore(Core);
	return pChar;
}

CNetObj_PlayerInput Movement()
{
	CNetObj_PlayerInput Input{};
	Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
	Input.m_Direction = 1;
	Input.m_TargetX = 100;
	Input.m_Fire = 2;
	Input.m_WantedWeapon = 1;
	return Input;
}

bool HookAim(CLayers &Layers, bool BenchmarkOnly = false)
{
	auto pEngine = std::make_unique<CClient>();
	auto pGame = std::make_unique<CGameClient>();
	pGame->m_pClient = pEngine.get();
	pGame->Collision()->Init(&Layers);
	CGameWorld &World = pGame->m_PredictedWorld;
	Setup(World, *pGame->Collision());
	g_Config.m_ClDummy = 0;
	g_Config.m_KxAimBot = 1;
	g_Config.m_KxTriggerBot = 0;
	auto &Bot = pGame->m_AimBot;
	Bot.OnInterfacesInit(pGame.get());
	Bot.OnReset();
	Bot.SyncSavedSettings();
	for(int Mode : {0, 1})
	{
		auto &Settings = Bot.AimBotHookSettings(Mode);
		Settings = {};
		Settings.m_Enabled = true;
		Settings.m_UseAngle = true;
		Settings.m_Fov = Mode ? 24 : 48;
		Settings.m_Radius = 362;
	}
	auto &Controls = pGame->m_Controls;
	Controls.OnInterfacesInit(pGame.get());
	auto &Input = Controls.m_aInputData[0];
	pGame->m_Snap.m_LocalClientId = 0;
	pGame->m_aLocalIds[0] = 0;
	pGame->m_Snap.m_SpecInfo.m_Active = false;
	Spawn(World, 0, 500, 450, 0, 0, true);
	for(int X = 24; X < 34; ++X)
		for(int Y = 15; Y < 23; ++Y)
			pGame->Collision()->SetCollisionAt(X * 32, Y * 32, TILE_SOLID);
	Controls.m_aMousePos[0] = vec2(100, 0);
	int Spawned = 1;
	for(int Players : {1, 5, 32, 64})
	{
		for(; Spawned < Players; ++Spawned)
		{
			const int X = Spawned % 2 ? 1400 + Spawned * 13 : 370 - Spawned * 4;
			const int Y = 200 + Spawned * 7;
			Spawn(World, Spawned, X, Y, 0, 0, true);
			auto &Snap = pGame->m_Snap.m_aCharacters[Spawned];
			Snap.m_Active = pGame->m_aClients[Spawned].m_Active = true;
			Snap.m_Cur.m_X = Snap.m_Prev.m_X = X;
			Snap.m_Cur.m_Y = Snap.m_Prev.m_Y = Y;
		}
		std::vector<double> vSamples;
		for(int i = 0; i < 208; ++i)
		{
			Input = Movement();
			Input.m_Fire = Input.m_Direction = 0;
			Input.m_Hook = 1;
			++World.m_GameTick;
			const auto Start = std::chrono::steady_clock::now();
			Bot.AimHookLaunch();
			const auto Duration = std::chrono::steady_clock::now() - Start;
			if(i >= 8)
				vSamples.push_back(std::chrono::duration<double, std::milli>(Duration).count());
			if(Input.m_TargetY <= 0 || !Input.m_Hook || Input.m_Fire || Controls.m_aMousePos[0] != vec2(100, 0))
			{
				std::printf("hook aim missed block: %d,%d\n", Input.m_TargetX, Input.m_TargetY);
				return false;
			}
		}
		std::sort(vSamples.begin(), vSamples.end());
		CGameWorld Copy;
		Copy.CopyWorldIsolated(&World);
		auto *pChar = Copy.GetCharacterById(0);
		for(int Tick = 0; Tick < 5; ++Tick)
		{
			pChar->OnDirectInput(&Input);
			++Copy.m_GameTick;
			pChar->OnPredictedInput(&Input);
			Copy.Tick();
		}
		std::printf("aim hook block players=%d pos=%.1f,%.1f median=%.4f p95=%.4f max=%.4f ms\n", Players, pChar->Core()->m_HookPos.x, pChar->Core()->m_HookPos.y, vSamples[99], vSamples[189], vSamples.back());
		if(pChar->Core()->m_HookState != HOOK_GRABBED || pChar->Core()->HookedPlayer() != -1 || pChar->Core()->m_HookPos.x < 767)
			return false;
	}
	if(BenchmarkOnly)
		return true;
	// A hook already aimed at a valid surface must keep its exact angle.
	Controls.m_aMousePos[0] = vec2(100, 18);
	Input.m_TargetX = 100;
	Input.m_TargetY = 18;
	Bot.AimHookLaunch();
	if(Input.m_TargetX != 100 || Input.m_TargetY != 18)
		return false;
	Controls.m_aMousePos[0] = vec2(100, 0);
	Input.m_TargetY = 0;
	auto *pLocal = World.GetCharacterById(0);
	s_aTunes[1].m_HookLength = 265;
	s_aTunes[1].m_HookFireSpeed = 65;
	pLocal->SetTuneZone(1);
	Bot.AimHookLaunch();
	if(Input.m_TargetY != 0 || Bot.GetWeaponRadius(6) != 265)
		return false;
	pLocal->SetTuneZone(0);
	// An unreachable player directly under the mouse must not attract the
	// launch or mark the current aim as already successful.
	auto *pOther = World.GetCharacterById(1);
	auto OtherCore = pOther->GetCore();
	OtherCore.m_Pos = pOther->m_Pos = vec2(690, 450);
	pOther->SetCore(OtherCore);
	auto &Snap = pGame->m_Snap.m_aCharacters[1];
	Snap.m_Cur.m_X = Snap.m_Prev.m_X = 690;
	Snap.m_Cur.m_Y = Snap.m_Prev.m_Y = 450;
	World.Teams()->Team(1, 1);
	Bot.AimHookLaunch();
	if(Input.m_TargetX < 260 || Input.m_TargetY <= 0)
		return false;
	World.Teams()->Team(1, 0);
	pOther->SetSolo(true);
	Input.m_TargetX = 100;
	Input.m_TargetY = 0;
	Bot.AimHookLaunch();
	if(Input.m_TargetX < 260 || Input.m_TargetY <= 0)
		return false;
	std::puts("hook: shortened tune zone, different team and solo passed");
	// The player channel requests a hold on the same tick the tile channel
	// releases its one-tick press. Both write to a single protocol bit.
	pOther->SetSolo(false);
	g_Config.m_KxTriggerBot = 1;
	auto &Tee = Bot.TriggerBotHookSettings(0);
	auto &Tile = Bot.TriggerBotHookSettings(1);
	Tee = Tile = {};
	Tee.m_Enabled = Tile.m_Enabled = true;
	Tee.m_TriggerMode = 1;
	Tile.m_TriggerMode = 0;
	Input.m_Hook = 0;
	Bot.m_TriggerBotHookStates[1].m_WasActive = true;
	Bot.m_TriggerBotHookStates[1].m_ReleaseTick = pEngine->m_aCurGameTick[0] = 100;
	Bot.UpdateTriggerBot();
	if(!Input.m_Hook || !Bot.m_OwnsHook || Bot.m_TriggerBotHookStates[1].m_ReleaseTick >= 0)
	{
		std::puts("trigger: tile release cancelled tee hold");
		return false;
	}
	Tee.m_Enabled = Tile.m_Enabled = false;
	Bot.UpdateTriggerBot();
	if(Input.m_Hook || Bot.m_OwnsHook)
		return false;
	std::puts("trigger: simultaneous tee hold / tile release and both disabled passed");
	pOther->SetSolo(true);
	g_Config.m_KxTriggerBot = 0;
	Controls.m_SilentAimActive = false;
	for(int X = 24; X < 34; ++X)
		for(int Y = 15; Y < 23; ++Y)
			pGame->Collision()->SetCollisionAt(X * 32, Y * 32, TILE_AIR);
	Controls.m_aMousePos[0] = vec2(100, 0);
	Input.m_TargetY = 0;
	pGame->Collision()->SetCollisionAt(24 * 32, 15 * 32, TILE_NOHOOK);
	Bot.AimHookLaunch();
	pGame->Collision()->SetCollisionAt(24 * 32, 15 * 32, TILE_AIR);
	if(Input.m_TargetY != 0)
		return false;
	g_Config.m_KxAimBot = 0;
	Input.m_Hook = 0;
	Input.m_Fire = 62;
	for(bool Manual : {false, true})
	{
		Bot.FireWeapon();
		Bot.DoHook();
		if(!(Input.m_Fire & 1) || !Input.m_Hook)
			return false;
		Controls.m_aManualFire[0] = Controls.m_aManualHook[0] = Manual;
		Bot.OnUpdate();
		if((Input.m_Fire & 1) != Manual || Input.m_Hook != Manual || Bot.m_OwnsHook || Bot.m_OwnsFire)
			return false;
	}
	Input.m_Hook = Input.m_Fire = 0;
	Controls.m_aManualFire[0] = Controls.m_aManualHook[0] = false;
	g_Config.m_KxTriggerBot = 1;
	Bot.DoHook();
	Bot.FireWeapon();
	pGame->m_Menus.m_MenuActive = true;
	Bot.OnUpdate();
	if(Input.m_Hook || (Input.m_Fire & 1))
		return false;
	pGame->m_Menus.m_MenuActive = false;
	Bot.FireWeapon();
	Bot.m_TriggerWeapon = WEAPON_GUN;
	Bot.UpdateTriggerBot();
	if(Input.m_Fire & 1)
		return false;
	Bot.DoHook();
	Bot.FireWeapon();
	pGame->m_Snap.m_LocalClientId = -1;
	Bot.UpdateTriggerBot();
	g_Config.m_KxTriggerBot = 0;
	if(Input.m_Hook || (Input.m_Fire & 1))
		return false;
	std::puts("hook on target / nohook, manual + trigger release, menu, weapon switch and lost character passed");
	return true;
}

bool FireAim(CLayers &Layers)
{
	auto pEngine = std::make_unique<CClient>();
	auto pGame = std::make_unique<CGameClient>();
	pGame->m_pClient = pEngine.get();
	pGame->Collision()->Init(&Layers);
	auto &World = pGame->m_PredictedWorld;
	Setup(World, *pGame->Collision());
	g_Config.m_ClDummy = 0;
	g_Config.m_KxAimBot = 1;
	g_Config.m_KxTriggerBot = 0;
	g_Config.m_ClMouseMaxDistance = 400;
	auto &Bot = pGame->m_AimBot;
	Bot.OnInterfacesInit(pGame.get());
	Bot.OnReset();
	Bot.SyncSavedSettings();
	for(int Mode : {0, 1})
		Bot.AimBotHookSettings(Mode).m_Enabled = false;
	auto &Gun = Bot.m_AimBotWeapons[WEAPON_GUN];
	Gun = {};
	Gun.m_Enabled = Gun.m_Silent = true;
	Gun.m_Radius = 300;
	Gun.m_Fov = 90;
	auto &Controls = pGame->m_Controls;
	Controls.OnInterfacesInit(pGame.get());
	Controls.m_aMousePos[0] = vec2(100, -20);
	pGame->m_Snap.m_LocalClientId = pGame->m_aLocalIds[0] = 0;
	pGame->m_Snap.m_SpecInfo.m_Active = false;
	auto *pLocal = Spawn(World, 0, 500, Floor - 15, 0, 0, true);
	pLocal->GiveWeapon(WEAPON_GUN);
	pLocal->SetActiveWeapon(WEAPON_GUN);
	auto &Input = Controls.m_aInputData[0];
	Input = Movement();
	Input.m_Direction = Input.m_WantedWeapon = Input.m_Fire = 0;
	pLocal->SetInput(&Input);
	pLocal->OnDirectInput(&Input);
	pLocal->OnDirectInput(&Input);
	Input.m_Fire = 1;
	int Spawned = 1;
	for(int Players : {1, 5, 32, 64})
	{
		for(; Spawned < Players; ++Spawned)
		{
			const int X = Spawned == 1 ? 690 : 50 + 40 * (Spawned % 10);
			const int Y = Spawned == 1 ? Floor - 15 : 140 + 45 * (Spawned / 10);
			Spawn(World, Spawned, X, Y, 0, 0, true);
			auto &Snap = pGame->m_Snap.m_aCharacters[Spawned];
			Snap.m_Active = pGame->m_aClients[Spawned].m_Active = true;
			Snap.m_Cur.m_X = Snap.m_Prev.m_X = X;
			Snap.m_Cur.m_Y = Snap.m_Prev.m_Y = Y;
		}
		for(int Reload : {0, 1})
		{
			pLocal->SetReloadTimer(Reload);
			std::vector<double> vSamples;
			for(int i = 0; i < 108; ++i)
			{
				++World.m_GameTick;
				Controls.m_SilentAimActive = false;
				const auto Start = std::chrono::steady_clock::now();
				Bot.UpdateAimBot();
				const auto Duration = std::chrono::steady_clock::now() - Start;
				if(i >= 8)
					vSamples.push_back(std::chrono::duration<double, std::milli>(Duration).count());
				if(Controls.m_SilentAimActive != (Players > 1 && !Reload) || Input.m_Fire != 1 ||
					(Controls.m_SilentAimActive && distance(Controls.m_SilentAimOffset, vec2(190, 0)) > 2.0f))
				{
					std::printf("gun aim failed players=%d reload=%d silent=%d aim=%g,%g\n", Players, Reload, (int)Controls.m_SilentAimActive, Controls.m_SilentAimOffset.x, Controls.m_SilentAimOffset.y);
					return false;
				}
			}
			std::sort(vSamples.begin(), vSamples.end());
			std::printf("aim gun players=%d reload=%d median=%.5f p95=%.5f max=%.5f ms\n", Players, Reload, vSamples[49], vSamples[94], vSamples.back());
			CGameWorld Copy;
			Copy.CopyWorldIsolated(&World);
			auto *pShooter = Copy.GetCharacterById(0);
			pShooter->OnDirectInput(&Input);
			if((pShooter->GetAttackTick() == Copy.GameTick()) != !Reload || pLocal->GetReloadTimer() != Reload)
				return false;
		}
	}
	return true;
}

bool GuardPrecision(CLayers &Layers)
{
	using namespace AledPrediction;
	auto pGame = std::make_unique<CGameClient>();
	auto &Game = *pGame;
	Game.Collision()->Init(&Layers);
	auto &World = Game.m_PredictedWorld;
	Setup(World, *Game.Collision());
	std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
	Game.m_aLocalIds[0] = 0;
	Game.m_aLocalIds[1] = 1;
	Game.m_Snap.m_SpecInfo.m_Active = false;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxAledEnabled = 1;
	g_Config.m_KxMain = -1;
	g_Config.m_KxFireDist = 50;
	g_Config.m_KxTargetDist = 300;
	g_Config.m_KxAledTriggerTicks = 2;
	const int Top = 20 * 32, Upper = Top - 15, Lower = Top + 32 + 14;
	const auto Add = [&](int Id, int X, int Y) {
		auto *pTee = Spawn(World, Id, X, Y, 0, 0, true);
		pTee->GiveWeapon(WEAPON_HAMMER);
		pTee->SetActiveWeapon(WEAPON_HAMMER);
		pTee->m_IsLocal = Id < 2;
		Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
		Game.m_aClients[Id].m_Friend = false;
		Game.m_aClients[Id].m_FreezeEnd = 0;
		return pTee;
	};
	const auto Place = [](CCharacter *pTee, int X, int Y) {
		auto Core = pTee->GetCore();
		Core.m_Pos = pTee->m_Pos = pTee->m_PrevPos = vec2(X, Y);
		Core.m_Vel = vec2(0, 0);
		pTee->SetCore(Core);
	};
	auto *pMain = Add(0, 940, Upper);
	auto *pActor = Add(1, 528, Upper);
	auto *pOther = Add(2, 528, Lower);
	for(int X = 2; X <= 40; ++X)
		Game.Collision()->SetCollisionAt(X * 32, Top, TILE_SOLID);
	CNetObj_PlayerInput Input{};
	Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
	Input.m_TargetY = 100;
	pActor->OnDirectInput(&Input);
	pActor->OnDirectInput(&Input);
	const auto Step = [&]() { return GuardInput(Game, 1, ++World.m_GameTick, Input); };
	const auto Check = [&](bool Result, const char *pCase) {
		char aText[320];
		GuardStatus(Game, aText, sizeof(aText));
		std::printf("guard %s: %s %s pos=%.0f,%.0f dir=%d aim=%d,%d fire=%d\n", pCase,
			Result ? "pass" : "FAIL", aText, pActor->m_Pos.x, pActor->m_Pos.y, Input.m_Direction, Input.m_TargetX, Input.m_TargetY, Input.m_Fire);
		return Result;
	};
	const auto Swing = [&](int Target) {
		CGameWorld Test;
		Test.CopyWorldIsolated(&World);
		Test.GetCharacterById(1)->OnDirectInput(&Input);
		const CCharacter *pTarget = Test.GetCharacterById(Target);
		return (Input.m_Fire & 1) && pTarget->Core()->m_Vel.y < 0 && !pTarget->m_FreezeTime;
	};
	GuardMode = NEARBY;
	ResetSlot(1);
	bool Ok = Check(Step() && Swing(2) && Input.m_TargetY > 0 && !Input.m_Hook, "61px enemy below solid");
	World.m_GameTick += 5;
	Game.m_aClients[2].m_FreezeEnd = World.GameTick() + 60;
	Game.m_Snap.m_aCharacters[2].m_HasExtendedData = true;
	Game.m_Snap.m_aCharacters[2].m_ExtendedData.m_Flags = CHARACTERFLAG_IN_FREEZE;
	Ok &= Check(Step() && !(Input.m_Fire & 1) && !Input.m_Hook, "confirmed frozen opponent released");
	Game.m_Snap.m_aCharacters[2].m_ExtendedData.m_Flags = 0;
	Ok &= Check(Step() && !(Input.m_Fire & 1), "no unfreeze after leaving tile before timer ends");
	Game.m_aClients[2].m_FreezeEnd = 0;
	g_Config.m_KxMain = 2;
	g_Config.m_KxAutoMain = 0;
	World.m_GameTick += 5;
	Ok &= Check(Step() && !(Input.m_Fire & 1), "manual main protected");
	char aStatus[320];
	GuardStatus(Game, aStatus, sizeof(aStatus));
	Ok &= str_find(aStatus, "skipped=2: protected by kx_main") != nullptr;
	// Saved Helpers ID from another connection. No Helpers update runs here.
	g_Config.m_KxAutoMain = 1;
	Ok &= Check(Step() && Swing(2), "auto main uses active slot");
	g_Config.m_KxAutoMain = 0;
	g_Config.m_KxMain = -1;
	World.m_GameTick += 5;
	Place(pMain, 528, Lower);
	Place(pOther, 1200, Upper);
	pMain->Freeze(3);
	World.m_GameTick += 5;
	Ok &= Check(Step() && Swing(0) && pMain->m_FreezeTime > 0, "61px rescue below solid");
	pMain->Unfreeze();
	World.m_GameTick += 5;
	Ok &= Check(Step() && !(Input.m_Fire & 1), "no unrequested friendly hit");
	GuardHit = true;
	Ok &= Check(Step() && Swing(0), "requested hammer below solid");
	GuardHit = false;
	Place(pMain, 725, Upper);
	Place(pOther, 576, Upper - 14);
	auto *pThird = Add(3, 576, Upper + 14);
	World.m_GameTick += 5;
	Ok &= Check(Step() && Swing(2) && Swing(3), "two nearby opponents");
	Place(pThird, 576, Upper - 14);
	Game.m_aClients[3].m_Friend = true;
	World.m_GameTick += 5;
	Ok &= Check(Step() && !(Input.m_Fire & 1), "friend inside swing");
	auto *pFourth = Add(4, 478, Upper);
	Ok &= Check(Step() && Swing(4) && !Swing(3) && Input.m_TargetX < 0, "alternate safe opponent");
	Place(pFourth, 1340, Upper);
	Place(pThird, 1290, Upper);
	Place(pOther, 528, Upper);
	Place(pActor, 460, Upper);
	pActor->SetWeaponGot(WEAPON_HAMMER, false);
	Place(pOther, 505, Upper);
	World.m_GameTick += 5;
	Ok &= Check(Step() && Swing(2), "selected hammer without inventory flag");
	pActor->SetActiveWeapon(WEAPON_GUN);
	Game.m_Snap.m_aCharacters[1].m_HasExtendedData = false;
	World.m_GameTick += 5;
	Ok &= Check(Step() && Input.m_WantedWeapon == WEAPON_HAMMER + 1 && !(Input.m_Fire & 1), "request hammer on legacy server");
	Game.m_Snap.m_aCharacters[1].m_HasExtendedData = true;
	Ok &= Check(Step() && !Input.m_WantedWeapon && !(Input.m_Fire & 1), "no hammer in known inventory");
	pActor->GiveWeapon(WEAPON_HAMMER);
	pActor->SetActiveWeapon(WEAPON_HAMMER);
	g_Config.m_KxAledTriggerTicks = 30;
	Place(pMain, 710, Upper);
	Game.Collision()->SetCollisionAt(736, Upper, TILE_SOLID);
	Game.Collision()->SetCollisionAt(768, Upper, TILE_FREEZE);
	auto MainCore = pMain->GetCore();
	MainCore.m_Vel.x = 10.f;
	MainCore.m_Input.m_Direction = 1;
	pMain->SetCore(MainCore);
	World.m_GameTick += 5;
	Ok &= Check(Step() && Swing(2), "solid stops false rescue forecast");
	Game.Collision()->SetCollisionAt(736, Upper, TILE_AIR);
	Ok &= Check(!GuardFreeze(World, 0, 2) && GuardFreeze(World, 0, 12), "real freeze forecast");
	Game.Collision()->SetCollisionAt(768, Upper, TILE_AIR);
	MainCore.m_Input.m_Direction = 0;
	pMain->SetCore(MainCore);
	g_Config.m_KxAledTriggerTicks = 2;
	GuardMode = RESCUE;
	Place(pOther, 1200, Upper);
	for(int Side : {-1, 1})
	for(bool Dangerous : {false, true})
	{
		const int Gap = 16 + Side * 3;
		Game.Collision()->SetCollisionAt(Gap * 32, Top, Dangerous ? TILE_FREEZE : TILE_AIR);
		Place(pActor, 528, Upper);
		Place(pMain, 528, Floor - 15);
		ResetSlot(1);
		bool Safe = true;
		for(int T = 0; T < 74; ++T)
		{
			Safe &= Step();
			pActor->OnDirectInput(&Input);
			pActor->OnPredictedInput(&Input);
			World.Tick();
			Safe &= !pActor->m_FreezeTime && (!Dangerous || pActor->m_Pos.y == Upper);
		}
		Ok &= Check(Safe && (Dangerous || pActor->m_Pos.y == Floor - 15), Dangerous ? "avoid frozen chute" : "descend via opening");
		Game.Collision()->SetCollisionAt(Gap * 32, Top, TILE_SOLID);
	}
	for(int X = 2; X <= 40; ++X)
		Game.Collision()->SetCollisionAt(X * 32, Top, TILE_AIR);
	GuardMode = OFF;
	ResetSlot(1);
	g_Config.m_KxAledEnabled = 0;
	return Ok;
}

// Drive actual predicted ticks until a hammer has imparted an impulse. A
// direction, an aimed ray or a fire counter by itself is not a successful run.
bool GuardRoutes(CLayers &Layers, bool Helpers = false)
{
	using namespace AledPrediction;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxAledEnabled = !Helpers;
	g_Config.m_KxHelpers = Helpers;
	g_Config.m_KxTargetAll = Helpers;
	g_Config.m_KxHookDist = 400;
	g_Config.m_KxStandDist = 64;
	g_Config.m_KxMainDist = 100000;
	g_Config.m_KxTargetDist = 500;
	g_Config.m_KxFireDist = 63;
	g_Config.m_KxMainStandDist = 80;
	g_Config.m_KxAledTriggerTicks = 30;
	g_Config.m_KxMain = Helpers ? 0 : -1;
	GuardMode = Helpers ? OFF : NEARBY;
	bool Ok = true;
	enum { FLAT, MOVING, HURDLE, TOWER, SHELF, SEALED, CLIFF, PIT, PUSH, FLANK, LONG_SHELF, WIDE_PIT };
	const char *apCases[] = {"pull", "jumping opponent", "nohook hurdle", "tower", "shelf", "sealed", "high cliff", "freeze pit", "push", "change sides", "long shelf", "wide pit"};
	for(int Case = FLAT; Case <= (Helpers ? WIDE_PIT : SEALED); ++Case)
	for(int Sign : {-1, 1})
	{
		auto pEngine = Helpers ? std::make_unique<CClient>() : nullptr;
		auto pGame = std::make_unique<CGameClient>();
		auto &Game = *pGame;
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		Game.m_aLocalIds[0] = 0;
		Game.m_aLocalIds[1] = 1;
		Game.m_Snap.m_SpecInfo.m_Active = false;
		constexpr int Start = 22 * 32 + 16, Ground = Floor - 15;
		const auto Tile = [&](int X, int Height, int Type) {
			Game.Collision()->SetCollisionAt(Start + Sign * X * 32, Floor - Height * 32, Type);
		};
		if(Case == HURDLE || Case == TOWER)
			for(int H = 1; H <= (Case == HURDLE ? 3 : 9); ++H)
				Tile(4, H, Case == HURDLE ? TILE_NOHOOK : TILE_SOLID);
		if(Case == SHELF || Case == LONG_SHELF)
			for(int X = Case == SHELF ? -2 : -9; X <= 14; ++X)
				Tile(X, 7, TILE_SOLID);
		if(Case == SEALED)
			for(int H = 1; H <= 24; ++H)
				Tile(4, H, TILE_FREEZE);
		if(Case == CLIFF)
			for(int X = 4; X <= 10; ++X)
				for(int H = 1; H <= 13; ++H)
					Tile(X, H, TILE_SOLID);
		if(Case == PIT || Case == WIDE_PIT)
			for(int X = 3; X <= (Case == PIT ? 6 : 13); ++X)
			{
				Tile(X, 0, TILE_AIR);
				Tile(X, -1, TILE_FREEZE);
			}
		if(Case == PUSH || Case == FLANK)
			for(int H = 1; H <= 8; ++H)
				Tile(Case == PUSH ? 4 : -2, H, TILE_FREEZE);
		const auto Add = [&](int Id, int X, int Height) {
			auto *pTee = Spawn(World, Id, Start + X * Sign, Ground - Height, 0, 0, true);
			pTee->GiveWeapon(WEAPON_HAMMER);
			pTee->SetActiveWeapon(WEAPON_HAMMER);
			pTee->m_IsLocal = Id < 2;
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			Game.m_aClients[Id].m_Friend = false;
			Game.m_aClients[Id].m_FreezeEnd = 0;
			return pTee;
		};
		auto *pMain = Add(0, -208, 0);
		auto *pActor = Add(1, 0, 0);
		const bool Shelf = Case == SHELF || Case == LONG_SHELF;
		const bool Throw = Case == PUSH || Case == FLANK;
		auto *pEnemy = Add(2, Shelf ? 64 : Throw ? 55 : Case == WIDE_PIT ? 485 : 240, Shelf ? 224 : Case == CLIFF ? 416 : 0);
		if(Helpers)
		{
			Game.m_pClient = pEngine.get();
			Game.m_BotNet.OnInterfacesInit(&Game);
			pEngine->m_State = IClient::STATE_ONLINE;
			pEngine->m_aDummyConnected[1] = true;
			for(auto &Sample : pEngine->m_aInputs[1])
				Sample.m_Tick = -1;
			Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
			// No worker output: force the real input path between plans, including
			// the case where the automatic target is behind a wall.
			if(Case == PIT || Case == CLIFF || Case == WIDE_PIT)
			{
				s_aTunes[0].m_PlayerHooking = 0;
				auto Body = pActor->GetCore();
				Body.m_Tuning.m_PlayerHooking = 0;
				pActor->SetCore(Body);
			}
		}
		if(Case == MOVING)
		{
			auto Jumping = pEnemy->GetCore();
			Jumping.m_Vel.y = -13.f;
			pEnemy->SetCore(Jumping);
		}
		ResetSlot(1);
		CNetObj_PlayerInput Input{};
		Input.m_TargetY = -1;
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		pActor->OnDirectInput(&Input);
		pActor->OnDirectInput(&Input);
		bool Hit = false, Anchor = false, Pulled = false, Safe = true, EnemyFrozen = false, Landed = false;
		int FrozenTicks = 0;
		float Rise = 0.f, Away = 0.f;
		int T = 0;
		for(; T < 155 && Safe; ++T)
		{
			if(Helpers)
			{
				pEngine->m_aPredTick[1] = ++World.m_GameTick;
				Safe &= Game.m_BotNet.ApplyHelpersInput(1, &Input);
				CNetObj_PlayerInput Repeat{};
				Safe &= Game.m_BotNet.ApplyHelpersInput(1, &Repeat) && mem_comp(&Input, &Repeat, sizeof(Input)) == 0;
			}
			else
				Safe &= GuardInput(Game, 1, ++World.m_GameTick, Input);
			if(Case == MOVING && T == 0)
				Safe &= Input.m_Hook && Input.m_TargetY < 0;
			if(EnemyFrozen)
				Safe &= !(Input.m_Fire & 1);
			const float Vy = pEnemy->Core()->m_Vel.y;
			pActor->OnDirectInput(&Input);
			Hit |= (Input.m_Fire & 1) && pActor->GetReloadTimer() > 0 && pEnemy->Core()->m_Vel.y < Vy - 1.f;
			pActor->OnPredictedInput(&Input);
			World.Tick();
			const auto &Body = *pActor->Core();
			Anchor |= Body.m_HookState == HOOK_GRABBED && Body.HookedPlayer() < 0;
			Pulled |= Body.HookedPlayer() == 2;
			if(EnemyFrozen)
				Safe &= pEnemy->m_FreezeTime > 0 && Body.HookedPlayer() != 2;
			EnemyFrozen |= pEnemy->m_FreezeTime > 0;
			FrozenTicks += EnemyFrozen;
			Safe &= !pActor->m_FreezeTime && Body.HookedPlayer() != 0 && pMain->m_Pos.y == Ground;
			Rise = std::max(Rise, Ground - Body.m_Pos.y);
			Away = std::max(Away, Sign * (Start - Body.m_Pos.x));
			if(Case == PIT || Case == CLIFF || Case == WIDE_PIT)
				Landed |= pActor->IsGrounded() && Sign * (Body.m_Pos.x - Start) > (Case == WIDE_PIT ? 432.f : 208.f) && Body.m_Pos.y == Ground - (Case == CLIFF ? 416 : 0);
			if(Throw ? FrozenTicks >= 25 : Hit && ((Case != PIT && Case != CLIFF && Case != WIDE_PIT) || Landed))
			{
				++T;
				break;
			}
		}
		const bool Pass = Safe && (Case == SEALED ? Pulled && EnemyFrozen && !Hit : Hit) && ((Case != FLAT && Case != MOVING) || Pulled) &&
			(!Throw || FrozenTicks >= 25) &&
			(Case != CLIFF || (Anchor && Landed)) && ((Case != PIT && Case != WIDE_PIT) || Landed) && (!Throw || EnemyFrozen) &&
			(Case != LONG_SHELF || Away >= 300.f) &&
			(Case != HURDLE || !Anchor) && (Case != TOWER || (Anchor && Rise >= 288.f)) && (Case != SHELF || Away >= 94.f);
		std::printf("%s route %s %+d: %s ticks=%d hit=%d tile=%d player=%d safe=%d enemy_frozen=%d rise=%.0f detour=%.0f pos=%.0f,%.0f\n",
			Helpers ? "helpers" : "guard", apCases[Case], Sign, Pass ? "pass" : "FAIL", T, Hit, Anchor, Pulled, Safe, EnemyFrozen, Rise, Away, pActor->m_Pos.x, pActor->m_Pos.y);
		Ok &= Pass;
		if(Helpers)
		{
			pEngine->m_State = IClient::STATE_OFFLINE;
			pEngine->m_aDummyConnected[1] = false;
			s_aTunes[0].m_PlayerHooking = 1;
		}
		if(Case == PIT || Case == WIDE_PIT)
			for(int X = 3; X <= (Case == PIT ? 6 : 13); ++X)
			{
				Tile(X, 0, TILE_SOLID);
				Tile(X, -1, TILE_AIR);
			}
		for(int X = -9; X <= 14; ++X)
			for(int H = 1; H <= 24; ++H)
				Tile(X, H, TILE_AIR);
	}
	GuardMode = OFF;
	ResetSlot(1);
	g_Config.m_KxAledEnabled = 0;
	g_Config.m_KxHelpers = g_Config.m_KxTargetAll = 0;
	g_Config.m_KxMain = -1;
	return Ok;
}

bool HelpersSafety(CLayers &Layers)
{
	bool Ok = true;
	auto pEngine = std::make_unique<CClient>();
	auto pGame = std::make_unique<CGameClient>();
	auto &Game = *pGame;
	Game.m_pClient = pEngine.get();
	Game.m_BotNet.OnInterfacesInit(&Game);
	Game.Collision()->Init(&Layers);
	auto &World = Game.m_PredictedWorld;
	Setup(World, *Game.Collision());
	std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
	Game.m_aLocalIds[0] = 0;
	Game.m_aLocalIds[1] = 1;
	Game.m_aLocalIds[2] = 3;
	pEngine->m_State = IClient::STATE_ONLINE;
	pEngine->m_aDummyConnected[1] = true;
	for(auto &Sample : pEngine->m_aInputs[1])
		Sample.m_Tick = -1;
	Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
	g_Config.m_ClDummy = 0;
	g_Config.m_KxHelpers = g_Config.m_KxTargetAll = 1;
	g_Config.m_KxMain = -1;
	g_Config.m_KxRescue = 0;
	const auto Add = [&](int Id, int X, int Vx) {
		auto *pTee = Spawn(World, Id, X, Floor - 15, Vx, 0, true);
		pTee->GiveWeapon(WEAPON_HAMMER);
		pTee->SetActiveWeapon(WEAPON_HAMMER);
		Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
		Game.m_aClients[Id].m_Friend = false;
		return pTee;
	};
	CNetObj_PlayerInput Input{};
	const auto Step = [&]() {
		pEngine->m_aPredTick[1] = ++World.m_GameTick;
		return Game.m_BotNet.ApplyHelpersInput(1, &Input);
	};
	const auto Check = [&](bool Pass, const char *pName) {
		std::printf("helpers %s: %s\n", pName, Pass ? "pass" : "FAIL");
		Ok &= Pass;
	};
	for(int Y = 0; Y < Floor; Y += 32)
		Game.Collision()->SetCollisionAt(Wall, Y, TILE_FREEZE);
	auto *pActor = Add(1, Wall - 8, 10);
	auto &Slot = Game.m_BotNet.m_aDummies[1];
	Slot.m_SpawnSideDir = 1;
	Slot.m_SpawnSideEndTick = 50;
	Check(!Game.m_BotNet.ApplySpawnOverride(1, &Input) && Slot.m_SpawnSideEndTick == 0, "unsafe spawn cancelled");
	bool Safe = true;
	// Allow an emergency jump to land before testing hammer range.
	for(int T = 0; T < 80; ++T)
	{
		Safe &= Step();
		pActor->OnDirectInput(&Input);
		pActor->OnPredictedInput(&Input);
		World.Tick();
		Safe &= pActor->m_Pos.x < Wall && !pActor->m_FreezeTime;
	}
	Check(Safe && pActor->IsGrounded(), "idle braking");
	for(int Y = 0; Y < Floor; Y += 32)
		Game.Collision()->SetCollisionAt(Wall, Y, TILE_AIR);
	Slot.m_SpawnSideDir = -1;
	Slot.m_SpawnSideEndTick = 50;
	Check(Game.m_BotNet.ApplySpawnOverride(1, &Input) && Input.m_Direction == -1, "safe spawn retained");
	Slot.m_SpawnSideEndTick = 0;
	const int X = (int)pActor->m_Pos.x;
	Add(3, X - 45, 0);
	auto *pEnemy = Add(2, X + 57, 0);
	const bool ChoseEnemy = Step() && Input.m_TargetX > 0 && (Input.m_Fire & 1);
	if(!ChoseEnemy)
		std::printf("actor %.0f,%.0f weapon %d reload %d aim %d,%d dir %d hook %d fire %d\n", pActor->m_Pos.x, pActor->m_Pos.y,
			pActor->GetActiveWeapon(), pActor->GetReloadTimer(), Input.m_TargetX, Input.m_TargetY, Input.m_Direction, Input.m_Hook, Input.m_Fire);
	Check(ChoseEnemy, "ignore closer local tee");
	Check(Step() && !(Input.m_Fire & 1), "release hammer");
	Game.m_aClients[2].m_Friend = true;
	Check(Step() && !Input.m_Hook && !(Input.m_Fire & 1), "ignore friend");
	Game.m_aClients[2].m_Friend = false;
	Game.m_BotNet.m_TargetList[2] = true;
	Check(Step() && !Input.m_Hook && !(Input.m_Fire & 1), "respect exclusions");
	Game.m_BotNet.m_TargetList[2] = false;
	Game.m_aClients[2].m_FreezeEnd = World.GameTick() + 70;
	auto &EnemySnap = Game.m_Snap.m_aCharacters[2];
	EnemySnap.m_HasExtendedData = true;
	EnemySnap.m_ExtendedData.m_Flags = CHARACTERFLAG_IN_FREEZE;
	Check(Step() && !Input.m_Hook && !(Input.m_Fire & 1), "server freeze precedes prediction");
	Game.m_aClients[2].m_FreezeEnd = World.GameTick() - 1;
	Check(Step() && !Input.m_Hook && !(Input.m_Fire & 1), "tile remains protected past predicted thaw");
	Game.m_aClients[2].m_FreezeEnd = 0;
	g_Config.m_KxRescue = g_Config.m_KxRescueAll = 1;
	pEnemy->m_FreezeTime = 60;
	Check(Step() && !Input.m_Hook && !(Input.m_Fire & 1), "all rescue excludes automatic opponents");
	Game.m_aClients[2].m_Friend = true;
	Check(Step() && (Input.m_Fire & 1), "all rescue still helps friends");
	Game.m_aClients[2].m_Friend = false;
	g_Config.m_KxRescue = g_Config.m_KxRescueAll = 0;
	Game.m_BotNet.m_TargetList[2] = true;
	g_Config.m_KxTargetAll = 0;
	pEnemy->m_FreezeTime = 60;
	Check(Step() && !Input.m_Hook && !(Input.m_Fire & 1), "leave frozen opponent alone");
	EnemySnap.m_ExtendedData.m_Flags = 0;
	Check(Step() && !(Input.m_Fire & 1) && !Input.m_Hook, "no hammer on clean ground during countdown");
	pEnemy->m_FreezeTime = 0;
	auto Falling = pEnemy->GetCore();
	Falling.m_Vel.x = -13.f;
	Falling.m_Input.m_Direction = -1;
	pEnemy->SetCore(Falling);
	Game.Collision()->SetCollisionAt(X + 22, Floor - 15, TILE_FREEZE);
	Check(Step() && !(Input.m_Fire & 1) && !Input.m_Hook, "do not reverse a freeze-bound opponent");
	Game.Collision()->SetCollisionAt(X + 22, Floor - 15, TILE_AIR);
	Falling.m_Vel.x = 0.f;
	Falling.m_Input.m_Direction = 0;
	pEnemy->SetCore(Falling);
	Game.m_BotNet.m_TargetList[4] = true;
	Add(4, X + 54, 0);
	EnemySnap.m_ExtendedData.m_Flags = CHARACTERFLAG_IN_FREEZE;
	Check(Step() && !(Input.m_Fire & 1), "no collateral hit on frozen player");
	EnemySnap.m_ExtendedData.m_Flags = 0;
	EnemySnap.m_ExtendedData.m_FreezeEnd = World.GameTick() + 20;
	Check(Step() && !(Input.m_Fire & 1), "no collateral unfreeze during countdown");
	EnemySnap.m_ExtendedData.m_FreezeEnd = 0;
	Check(Step() && (Input.m_Fire & 1), "swing into two valid targets");
	Check(Step() && !(Input.m_Fire & 1), "release in crowd");
	Add(0, X + 54, 0);
	Check(Step() && !(Input.m_Fire & 1), "withhold swing over main");
	Game.m_BotNet.m_HelpersDummyList[1] = false;
	Check(Step() && !Input.m_Hook && !Input.m_Jump && !Input.m_Direction && !(Input.m_Fire & 1) && !Step(), "release on deselection");
	g_Config.m_KxHelpers = 0;
	pEngine->m_aDummyConnected[1] = false;
	pEngine->m_State = IClient::STATE_OFFLINE;
	return Ok;
}

// Feed a confirmed position to the actual per-frame timeout path, capturing
// the outgoing message locally. No sockets or console kill fan-out involved.
class CHelperClient : public CClient
{
public:
	CNetObj_Character m_Confirmed{};
	CNetObj_Character m_Bystander{};
	bool m_BystanderVisible = false;
	CNetObj_DDNetCharacter m_Enemy{};
	CNetObj_DDNetCharacter m_Self{};
	bool m_SelfExtended = false;
	int m_EnemyId = -1;
	bool m_Alive = false;
	int m_Kills = 0;
	int m_WrongConnection = 0;
	const void *SnapFindItemConn(int Conn, int Snap, int Type, int Id) const override
	{
		if(m_BystanderVisible && Conn == 1 && Id == 3 && Snap == SNAP_CURRENT && Type == NETOBJTYPE_CHARACTER)
			return &m_Bystander;
		if(Conn == 1 && Id == m_EnemyId && Snap == SNAP_CURRENT && Type == NETOBJTYPE_DDNETCHARACTER)
			return &m_Enemy;
		if(m_SelfExtended && Conn == 1 && Id == 1 && Snap == SNAP_CURRENT && Type == NETOBJTYPE_DDNETCHARACTER)
			return &m_Self;
		return m_Alive && Conn == 1 && Id == 1 && Snap == SNAP_CURRENT && Type == NETOBJTYPE_CHARACTER ? &m_Confirmed : nullptr;
	}
	int SendMsg(int Conn, CMsgPacker *pMsg, int Flags) override
	{
		if(pMsg->m_MsgId == NETMSGTYPE_CL_KILL)
		{
			++m_Kills;
			m_WrongConnection += Conn != 1 || !(Flags & MSGFLAG_VITAL);
		}
		return 0;
	}
};

bool HelpersLearning(IStorage &Storage, const char *pPath)
{
	using namespace HelpersZone;
	auto pEngine = std::make_unique<CHelperClient>();
	auto pGame = std::make_unique<CGameClient>();
	auto &Game = *pGame;
	Game.m_pClient = pEngine.get();
	Game.m_pStorage = &Storage;
	Game.m_BotNet.OnInterfacesInit(&Game);
	Game.m_pMap = std::make_unique<CMap>();
	if(!Game.Map()->Load(&Storage, pPath, IStorage::TYPE_ABSOLUTE))
		return false;
	Game.Layers()->Init(Game.Map(), false, false);
	Game.Collision()->Init(Game.Layers());
	auto &World = Game.m_PredictedWorld;
	Setup(World, *Game.Collision());
	for(int X = 0; X < 50; ++X)
		for(int Y = 0; Y < 30; ++Y)
			Game.Collision()->SetCollisionAt(X * 32, Y * 32, Y == Floor / 32 || (X == 26 && Y >= 15 && Y < 24) ? TILE_SOLID : TILE_AIR);
	const vec2 From(22 * 32 + 16, Floor - 15), To = From + vec2(240, 0);
	Spawn(World, 1, From.x, From.y, 0, 0, true);
	Spawn(World, 2, To.x, To.y, 0, 0, true);
	std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
	Game.m_aLocalIds[1] = 1;
	Game.m_aClients[1].m_Active = true;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxHelpers = 1;
	pEngine->m_State = IClient::STATE_ONLINE;
	pEngine->m_aDummyConnected[1] = pEngine->m_Alive = true;
	const auto Confirm = [&](int Age, vec2 Position) {
		pEngine->m_aCurGameTick[0] = pEngine->m_aCurGameTick[1] = World.GameTick() + Age;
		pEngine->m_Confirmed.m_X = round_to_int(Position.x);
		pEngine->m_Confirmed.m_Y = round_to_int(Position.y);
		Routes.Update(Game, true);
	};
	const auto Decide = [&]() {
		CNetObj_PlayerInput Input{};
		Input.m_TargetX = 240;
		AledPrediction::GuardMovement(World, 1, 2, 36.f, Input, false);
		return Input;
	};
	Confirm(0, From);
	const auto First = Decide();
	const auto Trial = Routes.m_aTrials[1];
	Confirm(3, From);
	bool Ok = Trial.m_Tick == World.GameTick() && Routes.Size() == 0;
	Confirm(12, From);
	Ok &= Routes.Scores(Trial.m_Key)[Trial.m_Move] < 0;
	World.m_GameTick += 13;
	const auto Alternative = Decide();
	const auto Second = Routes.m_aTrials[1];
	Ok &= Trial.m_Move != Second.m_Move && (First.m_Hook != Alternative.m_Hook || First.m_Jump != Alternative.m_Jump);
	Confirm(13, From + normalize(Trial.m_Goal - From) * 85.f);
	const auto Learned = Routes.Scores(Trial.m_Key);
	Ok &= Learned[Second.m_Move] > 0;
	Routes.Record(3, 40, Trial.m_Key, From, To, Second.m_Move);
	Routes.Observe(3, 43, From + vec2(18, 0), true);
	const auto Shared = Routes.Scores(Trial.m_Key);
	Ok &= Shared[Second.m_Move] < 0;
	Routes.Observe(3, 60, To, false);
	Ok &= Routes.Scores(Trial.m_Key) == Shared;
	LearnRoutes = false;
	Confirm(14, From);
	Ok &= !Routes.Size() && Decide().m_Hook == First.m_Hook;
	Routes.Load(Storage, Game.Map()->Crc() ^ 1u);
	Ok &= !Routes.Size();
	LearnRoutes = true;
	Confirm(15, From);
	Ok &= Routes.Size() == 1 && Routes.Scores(Trial.m_Key) == Shared;
	// A new owner, death or missing snapshot must not score the previous input.
	Routes.Record(1, World.GameTick(), Trial.m_Key, From, To, CRouteMemory::WALK);
	g_Config.m_KxHelpers = 0;
	g_Config.m_KxAledEnabled = 1;
	AledPrediction::GuardMode = AledPrediction::NEARBY;
	Confirm(16, To);
	Ok &= Routes.Active(World, 1) && Routes.m_aTrials[1].m_Tick < 0 && Routes.Scores(Trial.m_Key) == Shared;
	Routes.Record(1, World.GameTick(), Trial.m_Key, From, To, CRouteMemory::WALK);
	Routes.Cancel(1);
	Confirm(17, To);
	Ok &= Routes.Scores(Trial.m_Key) == Shared;
	Routes.Record(1, World.GameTick(), Trial.m_Key, From, To, CRouteMemory::WALK);
	pEngine->m_Alive = false;
	Confirm(18, To);
	pEngine->m_Alive = true;
	Confirm(19, To);
	Ok &= Routes.m_aTrials[1].m_Tick < 0 && Routes.Scores(Trial.m_Key) == Shared;
	// A high score for a hook cannot bypass the collision test on nohook.
	Routes.m_Scores[Trial.m_Key][CRouteMemory::HOOK] = 6;
	for(int H = 1; H <= 9; ++H)
		Game.Collision()->SetCollisionAt(26 * 32, Floor - H * 32, TILE_NOHOOK);
	Ok &= !Decide().m_Hook;
	Routes.Close(Storage);
	// Combat experience is separate, persists locally and learns a win only
	// from the connection's confirmed opponent state, not private prediction.
	CRouteMemory Experience(true);
	pEngine->m_aCurGameTick[0] = pEngine->m_aCurGameTick[1] = World.m_GameTick = 50;
	pEngine->m_Confirmed.m_X = round_to_int(From.x);
	pEngine->m_Confirmed.m_Y = round_to_int(From.y);
	pEngine->m_BystanderVisible = true;
	pEngine->m_Bystander.m_X = round_to_int(To.x);
	pEngine->m_Bystander.m_Y = round_to_int(To.y);
	pEngine->m_EnemyId = 3;
	Experience.Update(Game, true);
	constexpr unsigned CombatKey = 314159u;
	Experience.Record(1, 50, CombatKey, From, To, CRouteMemory::HOOK, 3);
	Game.m_aClients[3].m_FreezeEnd = 1000; // Not proof: the connection's snapshot is clear.
	pEngine->m_aCurGameTick[0] = pEngine->m_aCurGameTick[1] = 51;
	Experience.Update(Game, true);
	bool CombatOk = Experience.Size() == 0 && Experience.m_aTrials[1].m_Tick == 50;
	pEngine->m_Enemy.m_FreezeEnd = 1000;
	pEngine->m_aCurGameTick[0] = pEngine->m_aCurGameTick[1] = 52;
	Experience.Update(Game, true);
	CombatOk &= Experience.Scores(CombatKey)[CRouteMemory::HOOK] == 4;
	Experience.Close(Storage);
	Experience.Load(Storage, Game.Map()->Crc());
	CombatOk &= Experience.Size() == 1 && Experience.Scores(CombatKey)[CRouteMemory::HOOK] == 4 && Experience.m_Combat &&
		str_endswith(Experience.m_aPath, ".combat");
	const auto UpdateCombat = [&](int Tick) {
		pEngine->m_aCurGameTick[0] = pEngine->m_aCurGameTick[1] = Tick;
		Experience.Update(Game, true);
	};
	UpdateCombat(53);
	Experience.Record(1, 53, CombatKey, From, To, CRouteMemory::HOOK, 3);
	UpdateCombat(54); // Already-frozen opponent must not earn another win.
	CombatOk &= Experience.Scores(CombatKey)[CRouteMemory::HOOK] == 4 && Experience.m_aTrials[1].m_Tick < 0;
	pEngine->m_Enemy.m_FreezeEnd = 0;
	Experience.Record(1, 54, CombatKey, From, To, CRouteMemory::HOOK, 3);
	UpdateCombat(55);
	Game.m_aClients[3].m_Friend = true;
	pEngine->m_Enemy.m_FreezeEnd = 1000;
	UpdateCombat(56);
	CombatOk &= Experience.Scores(CombatKey)[CRouteMemory::HOOK] == 4 && Experience.m_aTrials[1].m_Tick < 0;
	Game.m_aClients[3].m_Friend = false;
	pEngine->m_Enemy.m_FreezeEnd = 0;
	Experience.Record(1, 56, CombatKey, From, To, CRouteMemory::HOOK, 3);
	UpdateCombat(57);
	pEngine->m_BystanderVisible = false;
	UpdateCombat(58);
	CombatOk &= Experience.Scores(CombatKey)[CRouteMemory::HOOK] == 4 && Experience.m_aTrials[1].m_Tick < 0;
	pEngine->m_BystanderVisible = true;
	Experience.Record(1, 58, CombatKey, From, To, CRouteMemory::HOOK, 3);
	UpdateCombat(59);
	pEngine->m_SelfExtended = true;
	pEngine->m_Self.m_FreezeEnd = 1000;
	UpdateCombat(60);
	CombatOk &= Experience.Scores(CombatKey)[CRouteMemory::HOOK] == -1;
	LearnRoutes = false;
	UpdateCombat(61);
	CombatOk &= !Experience.Active(World, 1) && Experience.Size() == 0;
	LearnRoutes = true;
	Experience.Close(Storage);
	std::printf("helpers combat experience: %s (confirmed transitions, failures, ally/missing-target cancellation, persistence and disable)\n", CombatOk ? "pass" : "FAIL");
	Ok &= CombatOk;
	g_Config.m_KxAledEnabled = 0;
	AledPrediction::GuardMode = AledPrediction::OFF;
	pEngine->m_State = IClient::STATE_OFFLINE;
	pEngine->m_aDummyConnected[1] = false;
	std::printf("helpers route learning: %s first=%d next=%d success=%d freeze=%d\n", Ok ? "pass" : "FAIL", Trial.m_Move, Second.m_Move, Learned[Second.m_Move], Shared[Second.m_Move]);
	return Ok;
}

bool HelpersMovement(CLayers &Layers)
{
	bool Ok = true;
	g_Config.m_KxHelpers = g_Config.m_KxTargetAll = 1;
	g_Config.m_KxRescue = 0;
	g_Config.m_KxAutoMain = 1;
	for(int Sign : {-1, 1})
	for(int Case = 0; Case < 40; ++Case)
	{
		auto pEngine = std::make_unique<CHelperClient>();
		auto pGame = std::make_unique<CGameClient>();
		auto &Game = *pGame;
		Game.m_pClient = pEngine.get();
		Game.m_BotNet.OnInterfacesInit(&Game);
		Game.Collision()->Init(&Layers);
		auto &World = Game.m_PredictedWorld;
		Setup(World, *Game.Collision());
		std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
		pEngine->m_State = IClient::STATE_ONLINE;
		Game.m_Snap.m_SpecInfo.m_Active = false;
		Game.m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
		const auto Check = [&](bool Pass, const char *pCase) {
			std::printf("helpers %s %+d: %s\n", pCase, Sign, Pass ? "pass" : "FAIL");
			Ok &= Pass;
		};
		constexpr int Start = 22 * 32 + 16, Ground = Floor - 15;
		const auto Add = [&](int Id, int X, int Height, bool Local, int Vx = 0) {
			auto *pTee = Spawn(World, Id, Start + X * Sign, Ground - Height, Vx * Sign, 0, Case != 1);
			pTee->GiveWeapon(WEAPON_HAMMER);
			pTee->SetActiveWeapon(WEAPON_HAMMER);
			pTee->m_IsLocal = Local;
			Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
			Game.m_aClients[Id].m_Friend = false;
			if(Local)
			{
				Game.m_aLocalIds[Id] = Id;
				pEngine->m_aDummyConnected[Id] = true;
				for(auto &Sample : pEngine->m_aInputs[Id])
					Sample.m_Tick = -1;
			}
			return pTee;
		};
		auto *pActor = Add(1, 0, Case == 0 ? 110 : Case == 1 ? 193 : 0, true, Case == 1 ? 9 : 0);
		CNetObj_PlayerInput Input{};
		Input.m_TargetY = -1;
		bool Safe = true;
		const auto Step = [&]() {
			pEngine->m_aPredTick[1] = ++World.m_GameTick;
			Safe &= Game.m_BotNet.ApplyHelpersInput(1, &Input);
			pActor->OnDirectInput(&Input);
			pActor->OnPredictedInput(&Input);
			World.Tick();
			Safe &= !pActor->m_FreezeTime && !AledPrediction::GuardHazard(World, 1);
		};
		if(Case == 0)
		{
			Add(2, 205, 110, false);
			Add(3, 94, 133, true); // centre line blocked; lower edge is visible
			Step();
			Step();
			Check(Safe && pActor->Core()->HookedPlayer() == 2, "hook past a teammate");
		}
		if(Case == 1)
		{
			for(int X = 3; X <= 17; ++X)
				Game.Collision()->SetCollisionAt(Start + Sign * X * 32, Floor - 32, TILE_FREEZE);
			Add(2, 420, 0, false);
			for(int T = 0; T < 35 && Safe && !pActor->IsGrounded(); ++T)
				Step();
			Check(Safe && pActor->IsGrounded() && (pActor->m_Pos.x - Start) * Sign < 80, "fall with no air jump");
			for(int X = 3; X <= 17; ++X)
				Game.Collision()->SetCollisionAt(Start + Sign * X * 32, Floor - 32, TILE_AIR);
		}
		if(Case == 2)
		{
			for(int Y = 1; Y <= 3; ++Y)
				Game.Collision()->SetCollisionAt(Start + Sign * 128, Floor - Y * 32, TILE_NOHOOK);
			auto &Slot = Game.m_BotNet.m_aDummies[1];
			Slot.m_PathfinderGoActive = true;
			Slot.m_PathfinderGoPos = vec2(Start + 256 * Sign, Ground);
			for(int T = 0; T < 120 && Slot.m_PathfinderGoActive && Safe; ++T)
			{
				++World.m_GameTick;
				Safe &= Game.m_BotNet.ProcessPathfinderGo(&Game, &Input, 1, Slot, 1);
				pActor->OnDirectInput(&Input);
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Safe &= !pActor->m_FreezeTime && !AledPrediction::GuardHazard(World, 1);
			}
			Check(Safe && !Slot.m_PathfinderGoActive && distance(pActor->m_Pos, Slot.m_PathfinderGoPos) <= 20.f, "go to tile over hurdle");
			for(int Y = 1; Y <= 3; ++Y)
				Game.Collision()->SetCollisionAt(Start + Sign * 128, Floor - Y * 32, TILE_AIR);
		}
		if(Case == 3 || (Case >= 7 && Case <= 9) || Case == 24 || Case == 25)
		{
			// Two equally reachable opponents and a group on the same bank.
			// Use real input generation with no server or replay clock.
			const bool Edge = Case == 8 || Case == 9 || Case == 25;
			const int Count = Case == 3 || Case == 8 ? 24 : Case >= 24 ? MAX_CLIENTS - 3 : 60;
			const int Cols = Count > 60 ? 12 : 6;
			for(int D = 2; D <= Count; ++D)
				Add(D, -36 * ((D - 1) % Cols), 36 * ((D - 1) / Cols), true);
			Add(Count + 1, 128, 0, false);
			Add(Count + 2, 176, 220, false);
			const auto Strip = [&](int Tile) {
				for(int Y = 1; Y <= 12; ++Y)
					Game.Collision()->SetCollisionAt(Start + Sign * 3 * 32, Floor - Y * 32, Tile);
			};
			if(Edge)
				Strip(TILE_FREEZE);
			const auto StartTime = std::chrono::steady_clock::now();
			int Flat = 0, High = 0;
			const int OldRange = g_Config.m_KxTargetDist;
			g_Config.m_KxTargetDist = 2000;
			const int Samples = Edge ? 6 : 24;
			for(int T = 0; T < Samples; ++T)
			{
				++World.m_GameTick;
				for(int D = 1; D <= Count; ++D)
				{
					pEngine->m_aPredTick[D] = World.GameTick();
					Safe &= Game.m_BotNet.ApplyHelpersInput(D, &Input);
					Flat += Input.m_TargetY >= 0;
					High += Input.m_TargetY < 0;
				}
			}
			const float Ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - StartTime).count() / Samples;
			std::printf("helpers %sgroup %d: %.3f ms/tick, flat=%d high=%d\n", Edge ? "edge " : "", Count, Ms, Flat, High);
			Check(Safe && Flat && High, Edge ? "distribute targets across freeze" : "distribute targets");
			// Advance all actors together so the next tick sees real hook and
			// collision impulses. Inputs must not mutate another slot's core.
			std::array<CNetObj_PlayerInput, MAX_DUMMIES> aInputs{};
			int Hooks = 0, Hits = 0, Frozen = 0;
			std::array<bool, MAX_DUMMIES> aFroze{};
			bool EnemyFrozen = false;
			double InputMs = 0;
			for(int T = 0; T < 32; ++T)
			{
				const auto Begin = std::chrono::steady_clock::now();
				++World.m_GameTick;
				for(int D = 1; D <= Count; ++D)
				{
					pEngine->m_aPredTick[D] = World.GameTick();
					Safe &= Game.m_BotNet.ApplyHelpersInput(D, &aInputs[D]);
				}
				InputMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Begin).count();
				for(int D = 1; D <= Count; ++D)
				{
					auto *pTee = World.GetCharacterById(D);
					pTee->OnDirectInput(&aInputs[D]);
					pTee->OnPredictedInput(&aInputs[D]);
					Hits += (aInputs[D].m_Fire & 1) && pTee->GetReloadTimer() > 0;
				}
				World.Tick();
				EnemyFrozen |= World.GetCharacterById(Count + 1)->m_FreezeTime || World.GetCharacterById(Count + 2)->m_FreezeTime;
				for(int D = 1; D <= Count; ++D)
				{
					auto *pTee = World.GetCharacterById(D);
					Hooks += pTee->Core()->HookedPlayer() > Count;
					if(!aFroze[D] && (pTee->m_FreezeTime || AledPrediction::GuardHazard(World, D)))
					{
						aFroze[D] = true;
						++Frozen;
					}
				}
			}
			std::printf("helpers moving %sgroup %d: %.3f ms/tick, hooks=%d hits=%d frozen=%d enemy_frozen=%d\n", Edge ? "edge " : "", Count, InputMs / 32, Hooks, Hits, Frozen, EnemyFrozen);
			Check(Safe && !Frozen && Hooks && (Edge ? EnemyFrozen : Hits > 0), Edge ? "pull across freeze without losing helpers" : "moving group reaches opponents");
			if(Edge)
				Strip(TILE_AIR);
			g_Config.m_KxTargetDist = OldRange;
		}
		if(Case == 4)
		{
			Add(2, 116, 0, false);
			auto *pBystander = Add(3, 72, 0, false);
			pBystander->m_FreezeTime = 60;
			Game.m_Snap.m_aCharacters[3].m_HasExtendedData = true;
			Game.m_Snap.m_aCharacters[3].m_ExtendedData.m_Flags = CHARACTERFLAG_IN_FREEZE;
			Step();
			Check(Safe && pActor->Core()->HookedPlayer() != 3 && !Input.m_Hook, "no hook through frozen bystander");
			// Player info can be present without a character in the main
			// snapshot. The casting connection still sees that character.
			Game.m_Snap.m_aCharacters[3].m_Active = false;
			World.RemoveCharacter(pBystander);
			pEngine->m_Alive = true;
			pEngine->m_Confirmed.m_X = Start;
			pEngine->m_Confirmed.m_Y = Ground;
			pEngine->m_Bystander.m_X = Start + 72 * Sign;
			pEngine->m_Bystander.m_Y = Ground;
			pEngine->m_BystanderVisible = true;
			Input.m_TargetX = Sign * 256;
			Input.m_TargetY = 0;
			Input.m_Hook = 1;
			AledPrediction::ProtectFrozen(Game, *pActor, 1, -1, Input);
			Safe &= !Input.m_Hook;
			pEngine->m_BystanderVisible = false;
			Input.m_Hook = 1;
			AledPrediction::ProtectFrozen(Game, *pActor, 1, -1, Input);
			Check(Safe && Input.m_Hook, "check bystander in dummy hook path");
		}
		if(Case == 5)
		{
			using namespace HelpersZone;
			Game.Collision()->SetCollisionAt(Start, Ground, ENTITY_OFFSET + ENTITY_SPAWN);
			Add(2, -72, 0, false);
			Mode = Sign < 0 ? LEFT_WB : RIGHT_WB;
			CZone Lobby;
			const auto Door = [&](int Tile) {
				for(int Y = 1; Y <= 24; ++Y)
					Game.Collision()->SetCollisionAt(Start + Sign * 2 * 32, Floor - Y * 32, Tile);
			};
			Door(TILE_SOLID);
			const bool Closed = !Lobby.Resolve(Game, 1);
			Door(TILE_AIR);
			World.m_GameTick += World.GameTickSpeed();
			const vec2 Before = pActor->m_Pos;
			pActor->m_Pos.x += Sign * 4 * 32;
			const auto After = Lobby.Resolve(Game, 1);
			pActor->m_Pos = Before;
			Check(Closed && After && (After->x - Start) * Sign > 4 * 32, "retry zone after leaving lobby");
			auto &Slot = Game.m_BotNet.m_aDummies[1];
			Slot.m_SpawnSideDir = -Sign;
			Slot.m_SpawnSideEndTick = 50;
			Check(!Game.m_BotNet.ApplySpawnOverride(1, &Input), "zone overrides random spawn");
			for(int T = 0; T < 70; ++T)
			{
				Step();
				Safe &= !Input.m_Hook && !(Input.m_Fire & 1);
			}
			std::printf("helpers held %s: x=%.0f expected=%d safe=%d\n", NAMES[Mode], pActor->m_Pos.x, Start + Sign * 13 * 32, Safe);
			Check(Safe && std::abs(pActor->m_Pos.x - Start - Sign * 13 * 32) < 30.f, "hold wayblock and ignore outside opponent");
			Mode = SPAWN;
			Game.m_BotNet.m_TargetList[2] = true;
			for(int T = 0; T < 70; ++T)
				Step();
			Check(Safe && std::abs(pActor->m_Pos.x - Start) < 30.f, "return to spawn");
			Mode = TARGET;
			Game.m_BotNet.m_TargetList[2] = false;
			Step();
			const bool Facing = Input.m_TargetX * Sign < 0;
			bool Engaged = (Input.m_Hook || (Input.m_Fire & 1)) && Facing;
			// Tactical movement may close the last few pixels without casting
			// immediately. Require engagement within eight real game ticks,
			// rather than mistaking one deliberate walking input for no target.
			for(int Retry = 0; Retry < 7 && !Engaged; ++Retry)
			{
				Step();
				Engaged = (Input.m_Hook || (Input.m_Fire & 1)) && Input.m_TargetX * Sign < 0;
			}
			Check(Safe && Facing && Engaged, "return to target");
			Game.Collision()->SetCollisionAt(Start, Ground, TILE_AIR);
		}
		if(Case == 6)
		{
			using namespace HelpersZone;
			Mode = SPAWN;
			// The original dm1 map has a spawn below this arena's solid floor.
			CZone Zone;
			const auto Point = Zone.Resolve(Game, 1);
			Check(Point && std::abs(Point->y - Ground) < 2.f, "ignore inaccessible spawn below floor");
			CNetObj_Character Snap{};
			const auto Kill = [&](int D, int Y) {
				Snap.m_Y = Y;
				++pEngine->m_aCurGameTick[D];
				return Game.m_BotNet.m_pHelpersController->ShouldKillOnFall(Game.m_BotNet, Game, D, &Snap);
			};
			int Kills = 0;
			for(int T = 0; T < 90; ++T)
				Kills += Kill(1, Ground + 256); // already below the objective
			for(int T = 0; T < 120; ++T)
				Kills += Kill(1, T < 30 ? Ground : T < 66 ? Ground + 255 : Ground);
			Check(Kills == 0, "ignore low spawn and brief fall");
			for(int T = 0; T < 140; ++T)
			{
				Kills += Kill(1, Ground + 256);
				Safe &= !Kill(0, Ground + 256);
			}
			Check(Safe && Kills == 1, "kill only fallen helper once");
			Game.m_BotNet.m_pHelpersController->ShouldKillOnFall(Game.m_BotNet, Game, 1, nullptr);
			Kill(1, Ground);
			g_Config.m_ClDummy = 1;
			for(int T = 0; T < 80; ++T)
				Kills += Kill(1, Ground + 256);
			Check(Kills == 1, "never kill controlled slot");
			g_Config.m_ClDummy = 0;
			CNetObj_PlayerInfo Info{};
			Game.m_Snap.m_pLocalInfo = &Info;
			g_Config.m_KxBotKillOnFreeze = 0;
			pEngine->m_Alive = true;
			for(int T = 0; T < 200; ++T)
			{
				pEngine->m_Confirmed.m_Y = T < 12 ? Ground : Ground + 256;
				++pEngine->m_aCurGameTick[1];
				Game.m_BotNet.UpdateFreezeKill();
			}
			Check(pEngine->m_Kills == 1 && !pEngine->m_WrongConnection && g_Config.m_ClDummy == 0, "single kill packet on dummy slot");
			pEngine->m_Alive = false;
			Game.m_BotNet.UpdateFreezeKill();
			KillOnFall = false;
			pEngine->m_Alive = true;
			for(int T = 0; T < 100; ++T)
			{
				pEngine->m_Confirmed.m_Y = T < 12 ? Ground : Ground + 256;
				++pEngine->m_aCurGameTick[1];
				Game.m_BotNet.UpdateFreezeKill();
			}
			Check(pEngine->m_Kills == 1, "kill on fall can be disabled");
			KillOnFall = true;
			for(int T = 0; T < 90; ++T)
			{
				pEngine->m_Confirmed.m_Y = T < 12 ? Ground : Ground + 256;
				++pEngine->m_aCurGameTick[1];
				Game.m_BotNet.UpdateFreezeKill();
			}
			Check(pEngine->m_Kills == 2 && !pEngine->m_WrongConnection, "fall detection rearmed after respawn");
			Game.m_BotNet.m_pHelpersController->ResetLife(Game.m_BotNet, 1);
			for(int T = 0; T < 90; ++T)
			{
				pEngine->m_Confirmed.m_Y = T < 12 ? Ground : Ground + 256;
				++pEngine->m_aCurGameTick[1];
				Game.m_BotNet.UpdateFreezeKill();
			}
			Check(pEngine->m_Kills == 3 && !pEngine->m_WrongConnection, "instant respawn rearmed");
			auto &Slot = Game.m_BotNet.m_aDummies[1];
			Slot.m_MacroRecording = true;
			bool Yield = !Game.m_BotNet.ApplyHelpersInput(1, &Input);
			Slot.m_MacroRecording = false;
			Slot.m_PathfinderGoActive = true;
			Yield &= !Game.m_BotNet.ApplyHelpersInput(1, &Input);
			Slot.m_PathfinderGoActive = false;
			g_Config.m_ClDummyCopyMoves = 1;
			Yield &= !Game.m_BotNet.ApplyHelpersInput(1, &Input);
			g_Config.m_ClDummyCopyMoves = 0;
			g_Config.m_ClDummyControl = 1;
			Yield &= !Game.m_BotNet.ApplyHelpersInput(1, &Input);
			g_Config.m_ClDummyControl = 0;
			Check(Yield, "zone yields to manual control, macro, copy and go");
			CFallTracker Tracker;
			bool Sent = false;
			for(int T = 0; T < 180; ++T)
				Sent |= Tracker.Update(1, T < 45 ? 3 : 4, T < 80 ? Ground : Ground - 256, T > 0 && T < 80 ? Ground + 256 : Ground, T, 50);
			Check(!Sent, "target change and target jump reset fall timer");
			Mode = TARGET;
			Add(2, 160, 0, false);
			Game.m_Snap.m_aCharacters[2].m_Cur.m_Y = Ground;
			Step();
			Kill(1, Ground);
			int PursuitKills = 0;
			for(int T = 0; T < 75; ++T)
				PursuitKills += Kill(1, Ground + 192);
			Check(PursuitKills == 1, "fall while chasing a target");
			pEngine->m_aDummyConnected[1] = false;
			for(int T = 0; T < 75; ++T)
				PursuitKills += Kill(1, T ? Ground + 192 : Ground);
			Check(PursuitKills == 1, "no kill after disconnect");
			// With Bodyguard active the normal Helpers planner retires this
			// slot on every update. A drop can also end the chase itself.
			pEngine->m_aDummyConnected[1] = true;
			Game.m_BotNet.m_pHelpersController->ResetLife(Game.m_BotNet, 1);
			Add(0, -60, 0, true);
			const int Radius = g_Config.m_KxTargetDist;
			g_Config.m_KxTargetDist = 245;
			g_Config.m_KxAledEnabled = 1;
			AledPrediction::GuardMode = AledPrediction::NEARBY;
			AledPrediction::ResetSlot(1);
			bool Chased = false, Lost = false;
			for(int T = 0; T < 85; ++T)
			{
				pEngine->m_Confirmed.m_Y = T < 12 ? Ground : Ground + 256;
				auto Body = pActor->GetCore();
				Body.m_Pos.y = pActor->m_Pos.y = pEngine->m_Confirmed.m_Y;
				pActor->SetCore(Body);
				++pEngine->m_aCurGameTick[1];
				Game.m_BotNet.UpdateHelpersController();
				Safe &= AledPrediction::GuardInput(Game, 1, ++World.m_GameTick, Input);
				const int Chasing = AledPrediction::GuardTarget(Game, 1);
				Chased |= T < 12 && Chasing == 2;
				Lost |= T >= 12 && Chasing == -1;
				Game.m_BotNet.UpdateFreezeKill();
			}
			Check(Safe && Chased && Lost && pEngine->m_Kills == 4 && !pEngine->m_WrongConnection, "fall outside Bodyguard chase radius");
			AledPrediction::ResetSlot(1);
			AledPrediction::GuardMode = AledPrediction::OFF;
			g_Config.m_KxAledEnabled = 0;
			g_Config.m_KxTargetDist = Radius;
			Game.m_Snap.m_pLocalInfo = nullptr;
			Mode = TARGET;
		}
		if(Case == 29 || Case == 30)
		{
			using namespace AledPrediction;
			const bool Guard = Case == 30;
			if(Guard)
			{
				Add(0, -130, 0, true);
				g_Config.m_KxAledEnabled = 1;
				GuardMode = NEARBY;
				ResetSlot(1);
			}
			auto *pEnemy = Add(2, 45, 0, false);
			auto &Snap = Game.m_Snap.m_aCharacters[2];
			Snap.m_HasExtendedData = true;
			Snap.m_Cur.m_X = (int)pEnemy->m_Pos.x;
			Snap.m_Cur.m_Y = Ground;
			pEngine->m_EnemyId = 2;
			pEngine->m_Alive = true;
			pEngine->m_Confirmed.m_X = Start;
			pEngine->m_Confirmed.m_Y = Ground;
			pEngine->m_Bystander.m_X = Start + 45 * Sign;
			pEngine->m_Bystander.m_Y = Ground;
			pActor->OnDirectInput(&Input);
			pActor->OnDirectInput(&Input);
			// Prediction, active connection and the dummy can disagree for a
			// few ticks. Only the first tick with all three clear may swing.
			for(int T = 0; T <= 6; ++T)
			{
				pEnemy->m_FreezeTime = T < 2 ? 2 - T : 0;
				pEnemy->m_FrozenLastTick = T >= 2;
				Snap.m_ExtendedData.m_Flags = T == 0 ? CHARACTERFLAG_IN_FREEZE : 0;
				Game.m_aClients[2].m_FreezeEnd = T == 2 ? World.GameTick() - 1 : 0;
				Snap.m_ExtendedData.m_FreezeEnd = T == 3 ? World.GameTick() + 1 : 0;
				pEngine->m_Enemy.m_FreezeEnd = T == 4 ? World.GameTick() + 1 : 0;
				// A bystander visible only to this slot must veto the swing too.
				pEngine->m_BystanderVisible = T == 5;
				pEngine->m_aPredTick[1] = ++World.m_GameTick;
				Safe &= Guard ? GuardInput(Game, 1, World.GameTick(), Input) : Game.m_BotNet.ApplyHelpersInput(1, &Input);
				const int Before = pEnemy->m_FreezeTime;
				pActor->OnDirectInput(&Input);
				Safe &= !Input.m_Hook && (Input.m_Fire & 1) == (T == 6) && pEnemy->m_FreezeTime == Before;
			}
			Check(Safe && pEnemy->Core()->m_Vel.y < 0.f, Guard ? "Bodyguard first confirmed thaw tick" : "first confirmed thaw tick");
			ResetSlot(1);
			GuardMode = OFF;
			g_Config.m_KxAledEnabled = 0;
		}
		if(Case >= 31 && Case <= 39)
		{
			using namespace HelpersZone;
			const bool Relay = Case == 38, Runner = Case == 39;
			const bool DryLip = Case == 34 || Relay, Pit = Case == 35, Filters = Case == 36, Group = Case == 37;
			Mode = Case <= 33 ? Case - 30 : SPAWN;
			Radius = Case <= 33 ? 6 : DEFAULT_RADIUS;
			const int SpawnX = Start - (Mode - SPAWN) * 13 * 32;
			Game.Collision()->SetCollisionAt(SpawnX, Ground, ENTITY_OFFSET + ENTITY_SPAWN);
			g_Config.m_KxTargetAll = 0;
			g_Config.m_KxRescue = g_Config.m_KxRescueAll = 1;
			// Resolve the post before adding the hazards. The first three
			// cases use an intruder whose centre is outside by 12 pixels.
			Step();
			const auto Terrain = [&](bool Clear) {
				for(int D : {-1, 1})
				{
					if(D < 0 && !Group)
						continue;
					for(int H = 1; H < 12; ++H)
						Game.Collision()->SetCollisionAt(Start + Sign * D * 7 * 32, Floor - H * 32, Clear || Pit ? TILE_AIR : TILE_FREEZE);
				}
				if(DryLip || Pit)
					for(int X = 5; X <= 12; ++X)
					{
						const int Col = Start + (Pit ? 1 : -1) * Sign * X * 32;
						Game.Collision()->SetCollisionAt(Col, Floor, Clear ? TILE_SOLID : TILE_AIR);
						for(int H : {1, 2})
							Game.Collision()->SetCollisionAt(Col, Floor + H * 32, !Clear && Pit ? TILE_FREEZE : TILE_AIR);
					}
			};
			Terrain(false);
			auto *pEnemy = Add(2, DryLip ? -155 : Pit ? 155 : Filters ? 53 : 204, 0, false);
			if(Case == 33)
				Game.m_BotNet.m_TargetList[2] = true;
			if(Filters)
			{
				const auto Idle = [&] { Step(); return !Input.m_Hook && !(Input.m_Fire & 1) && !Input.m_Direction; };
				GuardZone = false;
				Safe &= Idle();
				GuardZone = true;
				Game.m_aClients[2].m_Friend = true;
				Safe &= Idle();
				Game.m_aClients[2].m_Friend = false;
				Game.m_BotNet.m_BotsList[2] = true;
				Safe &= Idle();
				Game.m_BotNet.m_BotsList[2] = false;
				g_Config.m_KxTargetAll = 1;
				Game.m_BotNet.m_TargetList[2] = true;
				Safe &= Idle();
				Game.m_BotNet.m_TargetList[2] = false;
				pEnemy->m_FreezeTime = 50;
				for(int T = 0; T < 30; ++T)
				{
					Step();
					Safe &= !Input.m_Hook && !(Input.m_Fire & 1) && pEnemy->m_FreezeTime > 0;
				}
				Check(Safe, "guard respects exclusions and frozen countdown");
			}
			else if(Group || Relay)
			{
				auto *pOther = Group ? Add(3, -204, 0, false) : nullptr;
				Add(4, Relay ? -40 : -64, 0, true);
				Add(5, Relay ? 40 : 64, 0, true);
				std::array<CNetObj_PlayerInput, 6> aInputs{};
				int Held = 0, Empty = 0, FrozenAt = -1;
				for(int T = 0; T < (Relay ? 420 : 90) && (FrozenAt < 0 || T < FrozenAt + 75); ++T)
				{
					++World.m_GameTick;
					for(int D : {1, 4, 5})
					{
						pEngine->m_aPredTick[D] = World.m_GameTick;
						Safe &= Game.m_BotNet.ApplyHelpersInput(D, &aInputs[D]);
						if(FrozenAt >= 0)
							Safe &= !(aInputs[D].m_Fire & 1) && !aInputs[D].m_Hook;
					}
					for(int D : {1, 4, 5})
					{
						auto *pSelf = World.GetCharacterById(D);
						pSelf->OnDirectInput(&aInputs[D]);
						pSelf->OnPredictedInput(&aInputs[D]);
					}
					World.Tick();
					bool Covered = false;
					for(int D : {1, 4, 5})
					{
						const auto *pSelf = World.GetCharacterById(D);
						Safe &= !pSelf->m_FreezeTime && pSelf->m_Pos.y <= Ground + 2;
						Covered |= distance(pSelf->m_Pos, vec2(Start, Ground)) <= 96.f;
					}
					Empty += !Covered;
					if(Relay && FrozenAt < 0 && pEnemy->m_FreezeTime)
						FrozenAt = T;
					Held += std::abs(pActor->m_Pos.x - Start) < 30.f;
				}
				if(Relay)
				{
					std::printf("helpers perimeter relay freeze=%d safe=%d empty=%d\n", FrozenAt, Safe, Empty);
					Check(Safe && FrozenAt >= 0 && Empty <= 10, "guard clear the lane for a teammate");
				}
				else
					Check(Safe && Held == 90 && pEnemy->m_FreezeTime && pOther->m_FreezeTime, "guard both edges and keep centre");
			}
			else
			{
				int FrozenAt = -1, Hits = 0, Hooks = 0;
				for(int T = 0; T < 360 && (FrozenAt < 0 || T < FrozenAt + 70); ++T)
				{
					if(Runner)
					{
						CNetObj_PlayerInput Run{};
						Run.m_TargetX = Run.m_Direction = -Sign;
						pEnemy->OnDirectInput(&Run);
						pEnemy->OnPredictedInput(&Run);
					}
					const bool Protected = pEnemy->m_FreezeTime || AledPrediction::GuardFreeze(World, 2, 0);
					Step();
					Hits += Input.m_Fire & 1;
					Hooks += Input.m_Hook;
					Safe &= !Protected || (!(Input.m_Fire & 1) && !Input.m_Hook);
					Safe &= pActor->m_Pos.y <= Ground + 2 && std::abs(pActor->m_Pos.x - Start) < Radius * 32 + 14;
					if(FrozenAt < 0 && pEnemy->m_FreezeTime)
						FrozenAt = T;
				}
				std::printf("helpers perimeter %d hit=%d hook=%d freeze=%d safe=%d return=%.0f\n", Case, Hits, Hooks, FrozenAt, Safe, pActor->m_Pos.x - Start);
				Check(Safe && FrozenAt >= 0 && Hits && (!DryLip || Hooks) && std::abs(pActor->m_Pos.x - Start) < 24.f,
					Runner ? "guard intercept runner" : DryLip ? "guard drag from dry lip" : Pit ? "guard push over pit" : Case == 31 ? "guard Left WB rim" : Case == 32 ? "guard Spawn rim" : "guard Right WB rim");
			}
			Terrain(true);
			Game.Collision()->SetCollisionAt(SpawnX, Ground, TILE_AIR);
			Mode = TARGET;
			Radius = DEFAULT_RADIUS;
			g_Config.m_KxRescue = g_Config.m_KxRescueAll = 0;
			g_Config.m_KxTargetAll = 1;
		}
		if(Case == 26 || Case == 27)
		{
			using namespace HelpersZone;
			Mode = Sign < 0 ? LEFT_WB : RIGHT_WB;
			Game.Collision()->SetCollisionAt(Start, Ground, ENTITY_OFFSET + ENTITY_SPAWN);
			const auto Strip = [&](int Tile) {
				for(int H = 1; H <= 24; ++H)
					for(int X : {8, 9})
						Game.Collision()->SetCollisionAt(Start + Sign * X * 32, Floor - H * 32, Tile);
			};
			Strip(Case == 26 ? TILE_FREEZE : TILE_LFREEZE);
			constexpr int Count = 6;
			for(int D = 2; D <= Count; ++D)
				Add(D, -(D - 1) * 75, 0, true);
			std::array<CNetObj_PlayerInput, Count + 1> aInputs{};
			std::array<bool, Count + 1> aCrossed{};
			int Stranded = 0;
			for(int T = 0; T < 380; ++T)
			{
				++World.m_GameTick;
				for(int D = 1; D <= Count; ++D)
				{
					pEngine->m_aPredTick[D] = World.GameTick();
					Safe &= Game.m_BotNet.ApplyHelpersInput(D, &aInputs[D]);
					if(aInputs[D].m_Fire & 1)
					{
						// TeamRescue can now Aled a teammate at the curtain exit.
						// Permit only a native-verified rescue, never a stray swing.
						bool Rescue = false;
						for(int Other = 1; Other <= Count; ++Other)
							if(Other != D && World.GetCharacterById(Other)->m_FreezeTime > 1)
								Rescue |= AledPrediction::RescueSwing(Game, *World.GetCharacterById(D), *World.GetCharacterById(Other), aInputs[D]);
						Safe &= Rescue;
					}
				}
				for(int D = 1; D <= Count; ++D)
				{
					auto *pTee = World.GetCharacterById(D);
					pTee->OnDirectInput(&aInputs[D]);
					pTee->OnPredictedInput(&aInputs[D]);
				}
				World.Tick();
				for(int D = 1; D <= Count; ++D)
				{
					auto *pTee = World.GetCharacterById(D);
					Safe &= !pTee->Core()->m_LiveFrozen && !pTee->Core()->m_DeepFrozen;
					aCrossed[D] |= (pTee->m_Pos.x - Start) * Sign > 304 && pTee->IsGrounded() && !pTee->m_FreezeTime;
					if(T == 379)
						Stranded += pTee->m_FreezeTime > 0 || AledPrediction::GuardHazard(World, D);
				}
			}
			const auto Reached = std::count(aCrossed.begin(), aCrossed.end(), true);
			std::printf("helpers group curtain %d crossed=%d stranded=%d positions=", Case, (int)Reached, Stranded);
			for(int D = 1; D <= Count; ++D)
				std::printf(" %.0f", (World.GetCharacterById(D)->m_Pos.x - Start) * Sign);
			std::puts("");
			Check(Safe && !Stranded && Reached == (Case == 26 ? Count : 0), Case == 26 ? "group travels to wayblock" : "group avoids live freeze");
			Strip(TILE_AIR);
			Game.Collision()->SetCollisionAt(Start, Ground, TILE_AIR);
			Mode = TARGET;
		}
		if(Case == 28)
		{
			const vec2 Point = pActor->m_Pos + vec2(Sign * 64, 0);
			const auto Same = [&] { return AledPrediction::OnSameBank(World, 1, pActor->m_Pos, Point); };
			Safe &= Same();
			for(int Tile : {TILE_FREEZE, TILE_SOLID, TILE_DEATH, TILE_DFREEZE, TILE_LFREEZE})
			{
				Game.Collision()->SetCollisionAt(Start + Sign * 32, Ground, Tile);
				Safe &= !Same();
			}
			Game.Collision()->SetCollisionAt(Start + Sign * 32, Ground, TILE_AIR);
			Check(Safe && Same(), "nearby waypoint across a hazard is a different bank");
			// The lower platform is separated from a high ledge by two
			// horizontal rows. Recompute the route after each simulated tick.
			const auto Rows = [&](int Tile, int Depth) {
				for(int X = -10; X <= 10; ++X)
					for(int Y = 6; Y < 6 + Depth; ++Y)
						Game.Collision()->SetCollisionAt(Start + X * 32, Ground - Y * 32, Tile);
			};
			auto Core = pActor->GetCore();
			Core.m_Pos.y -= 15 * 32;
			pActor->m_PrevPos = pActor->m_Pos = Core.m_Pos;
			pActor->SetCore(Core);
			for(int Tile : {TILE_DEATH, TILE_DFREEZE, TILE_LFREEZE, TILE_FREEZE})
			{
				Rows(Tile, 4);
				Safe &= !AledPrediction::ZoneCrossing(World, *pActor, Point, Input);
			}
			Rows(TILE_AIR, 4);
			Rows(TILE_FREEZE, 2);
			bool Entered = false;
			for(int T = 0; T < 210; ++T)
			{
				Input = {};
				Input.m_TargetY = 1;
				if(!T || (!Entered && pActor->m_Pos.y < Ground - 9 * 32))
					Safe &= AledPrediction::ZoneCrossing(World, *pActor, Point, Input);
				++World.m_GameTick;
				pActor->OnDirectInput(&Input);
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Entered |= pActor->m_FreezeTime > 0;
			}
			Check(Safe && Entered && pActor->IsGrounded() && distance(pActor->m_Pos, Point) < 30.f && !pActor->m_FreezeTime,
				"land below ordinary freeze only");
			Rows(TILE_AIR, 2);
		}
		if(Case >= 10 && Case <= 12)
		{
			using namespace HelpersZone;
			Mode = Sign < 0 ? LEFT_WB : RIGHT_WB;
			Game.Collision()->SetCollisionAt(Start, Ground, ENTITY_OFFSET + ENTITY_SPAWN);
			const auto Curtain = [&](int Tile) {
				for(int X : {8, 9})
					for(int H = 1; H <= (Case == 12 ? 1 : 24); ++H)
						Game.Collision()->SetCollisionAt(Start + X * 32 * Sign, Floor - H * 32, Tile);
			};
			Curtain(TILE_FREEZE);
			CZone Zone;
			const auto Point = Zone.Resolve(Game, 1);
			int Frozen = 0;
			for(int T = 0; T < 295; ++T)
			{
				if(T == 1 && Case == 11)
					Curtain(TILE_DFREEZE); // cached destination, no longer safe to cross
				pEngine->m_aPredTick[1] = ++World.m_GameTick;
				Safe &= Game.m_BotNet.ApplyHelpersInput(1, &Input) && !(Input.m_Fire & 1);
				pActor->OnDirectInput(&Input);
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Frozen += pActor->m_FreezeTime > 0;
				Safe &= !pActor->Core()->m_DeepFrozen && !pActor->Core()->m_LiveFrozen;
			}
			const int Travel = (int)(pActor->m_Pos.x - Start) * Sign;
			std::printf("helpers %s curtain=%d travel=%d goal=%.0f frozen_ticks=%d\n", NAMES[Mode], Case, Travel, Point ? (Point->x - Start) * Sign : -1.f, Frozen);
			const bool Reached = Point && distance(*Point, pActor->m_Pos) < 30.f && pActor->IsGrounded() && !pActor->m_FreezeTime;
			Check(Safe && Point && (Point->x - Start) * Sign > 304 && (Case == 11 ? Travel < 240 : Reached) && (Case == 10 ? Frozen > 0 : Frozen == 0),
				Case == 10 ? "cross freeze and reach wayblock" : Case == 11 ? "avoid deep freeze on zone route" : "jump low strip without freezing");
			Curtain(TILE_AIR);
			Game.Collision()->SetCollisionAt(Start, Ground, TILE_AIR);
			Mode = TARGET;
		}
		if(Case >= 13 && Case <= 16)
		{
			using namespace AledPrediction;
			const bool Ceiling = Case == 13 || Case == 14;
			const bool Guard = Case == 14;
			const auto Strip = [&](int Type) {
				if(Ceiling)
					for(int X = -9; X < 17; ++X)
						Game.Collision()->SetCollisionAt(Start + Sign * X * 32, Floor - 3 * 32, Type);
				if(Case == 16)
					for(int H = 1; H < 10; ++H)
						Game.Collision()->SetCollisionAt(Start + Sign * 9 * 32, Floor - H * 32, Type);
			};
			Strip(TILE_FREEZE);
			if(Guard)
			{
				Add(0, -130, 0, true);
				g_Config.m_KxAledEnabled = 1;
				GuardMode = NEARBY;
				ResetSlot(1);
			}
			auto *pEnemy = Add(2, 52, 0, false);
			auto &Snap = Game.m_Snap.m_aCharacters[2];
			Snap.m_HasExtendedData = true;
			pActor->OnDirectInput(&Input);
			pActor->OnDirectInput(&Input);
			int Hits = 0, Rehits = 0, Entries = 0, OnTile = 0, DryFrozen = 0;
			bool InStrip = false;
			for(int T = 0; Safe && T < 260; ++T)
			{
				const bool Contact = GuardFreeze(World, 2, 0);
				Entries += Contact && !InStrip;
				InStrip = Contact;
				OnTile += Contact;
				Snap.m_Cur.m_X = round_to_int(pEnemy->m_Pos.x);
				Snap.m_Cur.m_Y = round_to_int(pEnemy->m_Pos.y);
				Snap.m_ExtendedData.m_Flags = Contact ? CHARACTERFLAG_IN_FREEZE : 0;
				const int Timer = pEnemy->m_FreezeTime;
				DryFrozen += Timer > 0 && !Contact;
				Game.m_aClients[2].m_FreezeEnd = Snap.m_ExtendedData.m_FreezeEnd = Timer ? World.GameTick() + Timer : 0;
				pEngine->m_aPredTick[1] = ++World.m_GameTick;
				Safe &= Guard ? GuardInput(Game, 1, World.GameTick(), Input) : Game.m_BotNet.ApplyHelpersInput(1, &Input);
				Safe &= !Contact || (!(Input.m_Fire & 1) && !Input.m_Hook);
				Safe &= !Timer || !(Input.m_Fire & 1);
				const float Vy = pEnemy->Core()->m_Vel.y;
				pActor->OnDirectInput(&Input);
				const bool Hit = (Input.m_Fire & 1) && pEnemy->Core()->m_Vel.y < Vy - 1.f;
				Hits += Hit;
				Safe &= pEnemy->m_FreezeTime == Timer;
				Rehits += Hit && !Timer && !Contact && DryFrozen >= 50;
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Safe &= !pActor->m_FreezeTime && (!Contact || pActor->Core()->HookedPlayer() != 2);
				if((Ceiling && Rehits && Entries >= 2) || (Case == 16 && Entries))
					break;
			}
			std::printf("helpers block case=%d hits=%d rehit=%d entries=%d on_tile=%d safe=%d actor=%.0f,%.0f enemy=%.0f,%.0f\n", Case, Hits, Rehits, Entries, OnTile, Safe, pActor->m_Pos.x, pActor->m_Pos.y, pEnemy->m_Pos.x, pEnemy->m_Pos.y);
			Check(Safe && (Ceiling ? Rehits && Entries >= 2 : Case == 15 ? Hits >= 2 : Hits == 1 && Entries),
				Guard ? "Bodyguard repeat ceiling throw after thaw" : Ceiling ? "repeat ceiling throw after thaw" : Case == 15 ? "repeat hammer against unfrozen opponent" : "advance to distant freeze before hammer");
			Strip(TILE_AIR);
			ResetSlot(1);
			GuardMode = OFF;
			g_Config.m_KxAledEnabled = 0;
		}
		if(Case >= 17 && Case <= 19)
		{
			using namespace HelpersZone;
			Mode = Case - 16;
			Game.Collision()->SetCollisionAt(Start - (Mode - SPAWN) * 13 * 32, Ground, ENTITY_OFFSET + ENTITY_SPAWN);
			Add(2, 320, 0, false);
			const int OldRange = g_Config.m_KxTargetDist;
			g_Config.m_KxTargetDist = 200;
			Step();
			const bool Engaged = Input.m_Hook && Input.m_TargetX * Sign > 0;
			Radius = 7;
			Step();
			Check(Safe && Engaged && !Input.m_Hook && !(Input.m_Fire & 1), NAMES[Mode]);
			g_Config.m_KxTargetDist = OldRange;
			Game.Collision()->SetCollisionAt(Start - (Mode - SPAWN) * 13 * 32, Ground, TILE_AIR);
			Radius = DEFAULT_RADIUS;
			Mode = TARGET;
		}
		if(Case >= 20 && Case <= 23)
		{
			using namespace AledPrediction;
			const bool Far = Case == 20;
			const bool Guard = Case == 22;
			const bool Sealed = Case == 23;
			const int Base = Start - (Far ? Sign * 384 : 0);
			auto Body = pActor->GetCore();
			Body.m_Pos = pActor->m_Pos = pActor->m_PrevPos = vec2(Base, Ground);
			pActor->SetCore(Body);
			const int OldRange = g_Config.m_KxTargetDist;
			g_Config.m_KxTargetDist = 2000;
			const auto WallTiles = [&](int Tile) {
				for(int H = 1; H <= (Sealed ? 24 : 8); ++H)
					Game.Collision()->SetCollisionAt(Base + Sign * 32, Floor - H * 32, Tile);
				if(!Sealed)
					for(int X = -5; X < 1; ++X)
						Game.Collision()->SetCollisionAt(Base + Sign * X * 32, Floor - 4 * 32, Tile);
			};
			WallTiles(TILE_SOLID);
			Add(2, Far ? 608 : 260, 0, false);
			if(Guard)
			{
				Add(0, -310, 0, true);
				GuardMode = NEARBY;
				g_Config.m_KxAledEnabled = 1;
				ResetSlot(1);
			}
			int Retreat = 0, Rise = 0, Pushing = 0;
			bool Landed = false, Hit = false;
			for(int T = 0; T < 240 && !Hit; ++T)
			{
				pEngine->m_aPredTick[1] = ++World.m_GameTick;
				Safe &= Guard ? GuardInput(Game, 1, World.GameTick(), Input) : Game.m_BotNet.ApplyHelpersInput(1, &Input);
				pActor->OnDirectInput(&Input);
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Safe &= !pActor->m_FreezeTime;
				const int Progress = (int)(pActor->m_Pos.x - Base) * Sign;
				Pushing += T > 60 && Input.m_Direction == Sign && Progress < 5;
				Retreat = std::max(Retreat, -Progress);
				Rise = std::max(Rise, Ground - (int)pActor->m_Pos.y);
				Landed |= Progress > 70 && pActor->IsGrounded();
				Hit |= (Input.m_Fire & 1) && pActor->GetReloadTimer() > 0;
			}
			std::printf("helpers wall case=%d retreat=%d rise=%d push=%d hit=%d landed=%d x=%.0f\n", Case, Retreat, Rise, Pushing, Hit, Landed, pActor->m_Pos.x);
			Check(Safe && (Sealed ? Pushing == 0 && !Hit : Retreat > 160 && Rise >= 256 && Hit), Far ? "distant target behind overhang" :
				Guard ? "Bodyguard backs out of dead end" : Sealed ? "stop at sealed wall" : "target backs out of dead end");
			WallTiles(TILE_AIR);
			g_Config.m_KxTargetDist = OldRange;
			ResetSlot(1);
			GuardMode = OFF;
			g_Config.m_KxAledEnabled = 0;
		}
		pEngine->m_State = IClient::STATE_OFFLINE;
		std::fill_n(pEngine->m_aDummyConnected, MAX_DUMMIES, false);
	}
	g_Config.m_KxHelpers = g_Config.m_KxTargetAll = g_Config.m_KxAutoMain = 0;
	return Ok;
}

bool GuardCases(CLayers &Layers)
{
	using namespace AledPrediction;
	auto pGame = std::make_unique<CGameClient>();
	auto &Game = *pGame;
	Game.Collision()->Init(&Layers);
	auto &World = Game.m_PredictedWorld;
	Setup(World, *Game.Collision());
	std::fill_n(Game.m_aLocalIds, MAX_DUMMIES, -1);
	Game.m_aLocalIds[0] = 0;
	Game.m_aLocalIds[1] = 1;
	Game.m_Snap.m_SpecInfo.m_Active = false;
	g_Config.m_ClDummy = 0;
	g_Config.m_KxAledEnabled = 1;
	g_Config.m_KxMain = -1;
	g_Config.m_KxFireDist = 50;
	g_Config.m_KxTargetDist = 300;
	g_Config.m_KxMainStandDist = 72;
	g_Config.m_KxAledTriggerTicks = 4;
	const auto Add = [&](int Id, int X, int Y) {
		auto *pTee = Spawn(World, Id, X, Y, 0, 0, true);
		pTee->GiveWeapon(WEAPON_HAMMER);
		pTee->SetActiveWeapon(WEAPON_HAMMER);
		pTee->m_IsLocal = Id < 2;
		Game.m_aClients[Id].m_Active = Game.m_Snap.m_aCharacters[Id].m_Active = true;
		Game.m_aClients[Id].m_Friend = false;
		Game.m_aClients[Id].m_FreezeEnd = 0;
		return pTee;
	};
	const int Ground = Floor - 15;
	auto *pMain = Add(0, 680, Ground);
	auto *pActor = Add(1, 500, Ground);
	auto *pEnemy = Add(2, 454, Ground);
	const auto Place = [](CCharacter *p, int X, int Y, int Vx = 0, int Vy = 0) {
		auto Core = p->GetCore();
		Core.m_Pos = p->m_Pos = p->m_PrevPos = vec2(X, Y);
		Core.m_Vel = vec2(Vx, Vy);
		p->SetCore(Core);
	};
	CNetObj_PlayerInput Input = Movement();
	Input.m_Direction = 0;
	Input.m_NextWeapon = 4;
	Input.m_PrevWeapon = 6;
	Input.m_Fire = 62;
	pActor->SetInput(&Input);
	pActor->OnDirectInput(&Input);
	pActor->OnDirectInput(&Input);
	const auto Step = [&]() { return GuardInput(Game, 1, ++World.m_GameTick, Input); };
	const auto Require = [&](bool Ok, const char *pName) {
		if(!Ok)
			std::printf("guard failed: %s tick=%d dir=%d aim=%d,%d jump=%d hook=%d weapon=%d fire=%d\n", pName,
				World.GameTick(), Input.m_Direction, Input.m_TargetX, Input.m_TargetY, Input.m_Jump, Input.m_Hook, Input.m_WantedWeapon, Input.m_Fire);
		return Ok;
	};
	GuardMode = RESCUE;
	ResetSlot(1);
	g_Config.m_ClDummy = 1;
	if(!Require(GuardSlot(Game, 0) && !GuardSlot(Game, 1), "swap partners"))
		return false;
	g_Config.m_ClDummy = 2;
	if(!Require(!GuardSlot(Game, 0) && !GuardSlot(Game, 1), "do not take over pair from slot 2"))
		return false;
	g_Config.m_ClDummy = 0;
	if(!Require(!GuardInput(Game, 0, 50, Input) && !GuardInput(Game, 2, 50, Input) && Step() && Input.m_Direction == 1 && Input.m_Fire == 62, "escort"))
		return false;
	GuardMode = LIST;
	Game.m_BotNet.SyncStrToIDs(",abc,2,9x,9999999999999,-1,", Game.m_BotNet.m_TargetList);
	if(!Require(!Game.m_BotNet.m_TargetList[0] && !Game.m_BotNet.m_TargetList[9] && Step() && Input.m_TargetX < 0 && Input.m_Fire == 63, "ID filter / press"))
		return false;
	const auto First = Input;
	Input = {};
	if(!Require(GuardInput(Game, 1, World.GameTick(), Input) && !mem_comp(&First, &Input, sizeof(Input)), "repeat tick"))
		return false;
	{
		CGameWorld Copy;
		Copy.CopyWorldIsolated(&World);
		Copy.GetCharacterById(1)->OnDirectInput(&Input);
		if(!Require(Copy.GetCharacterById(2)->Core()->m_Vel.y < 0 && Copy.GetCharacterById(0)->Core()->m_Vel.y == 0, "hammer physics"))
			return false;
	}
	pActor->SetReloadTimer(3);
	if(!Require(Step() && Input.m_Fire == 0 && Input.m_NextWeapon == 4 && Input.m_PrevWeapon == 6, "wrap release"))
		return false;
	World.m_GameTick += 4;
	if(!Require(Step() && Input.m_Fire == 0, "reload"))
		return false;
	pActor->SetReloadTimer(0);
	GuardMode = NEARBY;
	if(!Require(Step() && Input.m_TargetX > 0 && !(Input.m_Fire & 1), "excluded ID"))
		return false;
	Game.m_BotNet.m_TargetList[2] = false;
	Game.m_aClients[2].m_Friend = true;
	if(!Require(Step() && Input.m_TargetX > 0 && !(Input.m_Fire & 1), "friend"))
		return false;
	Game.m_aClients[2].m_Friend = false;
	Place(pMain, 460, Ground);
	if(!Require(Step() && !(Input.m_Fire & 1), "collateral"))
		return false;
	Place(pMain, 544, Ground);
	pMain->Freeze(3);
	if(!Require(Step() && (Input.m_Fire & 1) && Input.m_TargetX > 0 && pMain->m_FreezeTime == 150, "rescue priority / isolation"))
		return false;
	{
		CGameWorld Copy;
		Copy.CopyWorldIsolated(&World);
		Copy.GetCharacterById(1)->OnDirectInput(&Input);
		if(!Require(Copy.GetCharacterById(0)->m_FreezeTime == 0 && Copy.GetCharacterById(2)->Core()->m_Vel.y == 0, "real unfreeze"))
			return false;
	}
	Place(pMain, 660, Ground);
	if(!Require(Step() && Input.m_Hook && !(Input.m_Fire & 1), "pull"))
		return false;
	Game.Collision()->SetCollisionAt(576, Ground, TILE_SOLID);
	if(!Require(Step() && !Input.m_Hook, "blocked hook"))
		return false;
	Game.Collision()->SetCollisionAt(576, Ground, TILE_AIR);
	g_Config.m_ClDummyControl = 1;
	Input.m_Jump = 1;
	if(!Require(!Step() && Input.m_Jump && !Input.m_Direction, "manual priority"))
		return false;
	g_Config.m_ClDummyControl = 0;
	if(!Step())
		return false;
	GuardMode = OFF;
	if(!Require(!Step() && !Input.m_Direction && !Input.m_Hook && !Input.m_Jump && !(Input.m_Fire & 1) && !Input.m_WantedWeapon, "disable"))
		return false;
	GuardMode = RESCUE;
	pMain->Unfreeze();
	Place(pEnemy, 150, Ground);
	Place(pMain, Wall + 192, Ground);
	Place(pActor, Wall - 220, Ground);
	for(int Y = 0; Y < Floor / 32; ++Y)
		Game.Collision()->SetCollisionAt(Wall, Y * 32, TILE_FREEZE);
	float Furthest = 0;
	for(int i = 0; i < 85; ++i)
	{
		if(!Step())
			return false;
		pActor->OnDirectInput(&Input);
		pActor->OnPredictedInput(&Input);
		World.Tick();
		Furthest = std::max(Furthest, pActor->m_Pos.x);
		if(!Require(!pActor->m_FreezeTime && Furthest < Wall, "freeze wall"))
			return false;
	}
	if(!Require(Furthest > Wall - 140, "actual approach"))
		return false;
	for(int Y = 0; Y < Floor / 32 - 1; ++Y)
		Game.Collision()->SetCollisionAt(Wall, Y * 32, TILE_AIR);
	Place(pMain, Wall + 440, Ground);
	bool Crossed = false;
	for(int i = 0; i < 95; ++i)
	{
		if(!Step())
			return false;
		pActor->OnDirectInput(&Input);
		pActor->OnPredictedInput(&Input);
		World.Tick();
		if(!Require(!pActor->m_FreezeTime, "crossing strip"))
			return false;
		Crossed |= pActor->m_Pos.x > Wall + 44 && pActor->IsGrounded();
	}
	if(!Require(Crossed, "landing beyond freeze"))
		return false;
	Game.Collision()->SetCollisionAt(Wall, Ground, TILE_AIR);
	// The bottom of this pit is invisible to the normal 12-tick forecast.
	// A narrow gap has a landing; running into the wide gap is irreversible.
	for(int Width : {24, 5})
	{
		const int Left = 12 * 32, Right = Left + Width * 32;
		for(int X = Left; X < Right; X += 32)
		{
			Game.Collision()->SetCollisionAt(X, Floor, TILE_AIR);
			Game.Collision()->SetCollisionAt(X, Floor + 128, TILE_FREEZE);
			Game.Collision()->SetCollisionAt(X, Floor + 160, TILE_SOLID);
		}
		for(int Side : {1, -1})
		{
			const int Near = Side == 1 ? Left : Right;
			const int Far = Side == 1 ? Right : Left;
			Place(pActor, Near - Side * 208, Ground);
			Place(pMain, Far + Side * 300, Ground);
			Place(pEnemy, 1550, Ground);
			bool Approached = false, Landed = false;
			for(int i = 0; i < 140; ++i)
			{
				if(!Step())
					return false;
				pActor->OnDirectInput(&Input);
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Approached |= (pActor->m_Pos.x - Near) * Side > -138.f;
				Landed |= (pActor->m_Pos.x - Far) * Side > 24.f && pActor->IsGrounded();
				if(!Require(!pActor->m_FreezeTime && pActor->m_Pos.y <= Ground + 5, "deep pit"))
					return false;
			}
			if(!Require(Approached && Landed == (Width == 5), "gap traversal / stop"))
				return false;
		}
		for(int X = Left; X < Right; X += 32)
		{
			Game.Collision()->SetCollisionAt(X, Floor, TILE_SOLID);
			Game.Collision()->SetCollisionAt(X, Floor + 128, TILE_AIR);
			Game.Collision()->SetCollisionAt(X, Floor + 160, TILE_AIR);
		}
	}
	std::puts("guard: both directions, jumped 5-tile gaps and stopped before 24-tile pits");
	Place(pEnemy, 150, Ground);
	for(int Y = 0; Y < Floor / 32; ++Y)
		Game.Collision()->SetCollisionAt(Wall, Y * 32, TILE_FREEZE);
	Place(pActor, 500, Ground - 85, 0, 10);
	Place(pMain, 590, Ground);
	for(int X = 10; X < 23; ++X)
		Game.Collision()->SetCollisionAt(X * 32, Floor - 32, TILE_FREEZE);
	if(!Require(Step() && Input.m_Jump, "jump above freeze floor"))
		return false;
	pActor->OnDirectInput(&Input);
	pActor->OnPredictedInput(&Input);
	World.Tick();
	if(!Require(!pActor->m_FreezeTime && pActor->Core()->m_Vel.y < 0, "jump physics"))
		return false;
	for(int X = 10; X < 23; ++X)
		Game.Collision()->SetCollisionAt(X * 32, Floor - 32, TILE_AIR);
	std::printf("guard: ID filters, friends, hammer, rescue, hook, release, manual, jump and wall passed; max_x=%.0f\n", Furthest);
	Place(pMain, Wall + 120, Ground);
	Place(pActor, Wall - 68, Ground, 6);
	for(int Players : {3, 64})
	{
		for(int Id = 3; Id < Players; ++Id)
			Add(Id, Wall - 55 + (Id % 8) * 16, Ground - 50 - (Id / 8) * 16);
		for(int Action : {0, 1, 2})
		{
			GuardMode = Action == 1 ? NEARBY : RESCUE;
			if(Action == 2)
			{
				Place(pActor, 500, Ground);
				Place(pMain, 544, Ground);
				for(int Id = 3; Id < Players; ++Id)
					Place(World.GetCharacterById(Id), 430 + (Id % 8) * 20, Ground - 58 - (Id / 8) * 15);
				pMain->Freeze(3);
			}
			std::vector<double> vTimes;
			for(int i = 0; i < 108; ++i)
			{
				World.m_GameTick += 20;
				const auto Start = std::chrono::steady_clock::now();
				const bool Applied = Step();
				const auto Duration = std::chrono::steady_clock::now() - Start;
				if(!Require(Applied && (Action != 2 || (Input.m_Fire & 1)), "profile action"))
					return false;
				if(i >= 8)
					vTimes.push_back(std::chrono::duration<double, std::milli>(Duration).count());
			}
			std::sort(vTimes.begin(), vTimes.end());
			std::printf("guard %s players=%d median=%.4f p95=%.4f max=%.4f ms\n", Action == 0 ? "wall" : Action == 1 ? "nearby" : "rescue", Players, vTimes[49], vTimes[94], vTimes.back());
			pMain->Unfreeze();
			Place(pMain, Wall + 120, Ground);
			Place(pActor, Wall - 68, Ground, 6);
		}
	}
	for(int Y = 0; Y < Floor / 32; ++Y)
		Game.Collision()->SetCollisionAt(Wall, Y * 32, TILE_AIR);
	GuardMode = OFF;
	ResetSlot(1);
	g_Config.m_KxAledEnabled = 0;
	return true;
}

bool Run(CCollision &Collision, int Tile, bool Tele, int Mode, bool Enabled)
{
	for(int Y = 1; Y < Floor / 32; ++Y)
	{
		Collision.SetCollisionAt(Wall, Y * 32, Tele ? 0 : Tile);
		Collision.SetTeleTileAt(Wall, Y * 32, Tele ? Tile : 0, Tele ? 1 : 0);
	}
	g_Config.m_KxAfMode = Mode;
	g_Config.m_KxAvoidFreeze = Enabled;
	CAvoidFreeze Avoid;
	CGameWorld World;
	Setup(World, Collision);
	auto *pLocal = Spawn(World, 0, Wall - 84, Floor - 15, 10, 0, true);
	bool Hit = false;
	for(int i = 0; i < 32; ++i)
	{
		auto Input = Movement();
		const vec2 Pos = pLocal->m_Pos;
		Avoid.ApplyPlayground(World, 0, Input, vec2(100, 0));
		if(Input.m_Fire != 2 || Input.m_WantedWeapon != 1 || Input.m_PlayerFlags != PLAYERFLAG_PLAYING ||
			World.GameTick() != 10000 + i || pLocal->m_Pos != Pos || World.GetCharacterById(0) != pLocal)
			return false;
		pLocal->OnDirectInput(&Input);
		++World.m_GameTick;
		pLocal->OnPredictedInput(&Input);
		World.Tick();
		const int Margin = Tile == TILE_DEATH ? 9 : 0;
		if(pLocal->m_Pos.x + Margin >= Wall)
		{
			Hit = true;
			break;
		}
	}
	std::printf("tile=%d mode=%d enabled=%d contact=%d\n", Tile, Mode, Enabled, Hit);
	return Hit != Enabled;
}

bool LateBrake(CCollision &Collision)
{
	for(int Y = 1; Y < Floor / 32; ++Y)
		Collision.SetCollisionAt(Wall, Y * 32, TILE_FREEZE);
	for(int Side : {-1, 1})
	for(int Lost : {0, 1, 2})
	for(int Offset = 0; Offset < 10; ++Offset)
	{
		CGameWorld World;
		Setup(World, Collision);
		const int Edge = Side > 0 ? Wall : Wall + 31;
		auto *pTee = Spawn(World, 0, Edge - Side * (122 + Offset), Floor - 15, Side * 10, 0, true);
		CAvoidFreeze Avoid;
		int Delayed = 0;
		bool Applied = false;
		for(int T = 0; T < 48; ++T)
		{
			auto Raw = Movement();
			Raw.m_Direction = Side;
			auto Actual = Raw;
			Avoid.ApplyPlayground(World, 0, Actual, vec2(Side * 100, 0));
			// The server repeats the old packet while a correction is late.
			if(Actual.m_Direction != Side && Delayed < Lost)
			{
				Actual = Raw;
				++Delayed;
			}
			Applied |= Actual.m_Direction != Side;
			pTee->OnDirectInput(&Actual);
			++World.m_GameTick;
			pTee->OnPredictedInput(&Actual);
			World.Tick();
			if(pTee->m_FreezeTime || (pTee->m_Pos.x - Edge) * Side >= 0)
			{
				std::printf("late brake failed: side=%d lost=%d offset=%d x=%.0f\n", Side, Lost, Offset, pTee->m_Pos.x);
				return false;
			}
		}
		if(!Applied || Delayed != Lost || std::abs(pTee->m_Pos.x - Edge) > 60)
			return false;
	}
	std::puts("60 wall approaches with 0-2 late direction packets passed");
	return true;
}

void Advance(CGameWorld &World, CCharacter *pTee, const CNetObj_PlayerInput &Input)
{
	pTee->OnDirectInput(&Input);
	++World.m_GameTick;
	pTee->OnPredictedInput(&Input);
	World.Tick();
}

bool PrecisionEdge(CCollision &Collision, bool Pit)
{
	const auto Build = [&](int Side) {
		for(int Y = 1; Y < Floor / 32; ++Y)
			Collision.SetCollisionAt(Wall, Y * 32, Side ? TILE_AIR : TILE_FREEZE);
		for(int X = 1; X < 50; ++X)
			Collision.SetCollisionAt(X * 32, Floor, Side && (X * 32 - Wall) * Side >= 0 ? TILE_FREEZE : TILE_SOLID);
	};
	int Failures = 0, Worst = 0, Cases = 0;
	for(int Side : {-1, 1})
	{
		Build(Pit ? Side : 0);
		const int Edge = (Side == 1 ? Wall : Wall + 31) + (Pit ? Side * 14 : 0);
		for(int Lost : {0, 1, 2})
		for(int Offset = 0; Offset < 10; ++Offset)
		{
			++Cases;
			CGameWorld World;
			Setup(World, Collision);
			auto *pTee = Spawn(World, 0, Edge - Side * (147 + Offset), Floor - 15, 10 * Side, 0, true);
			CAvoidFreeze Avoid;
			g_Config.m_KxAfNsif = Offset & 1;
			g_Config.m_KxAfMode = (Offset >> 1) & 1;
			int Delay = Lost;
			bool Ok = true;
			float Stop = 0;
			for(int T = 0; T < 66; ++T)
			{
				auto Input = Movement();
				Input.m_Direction = Side;
				Input.m_Fire = 0;
				Input.m_TargetX = Side * 125;
				Avoid.ApplyPlayground(World, 0, Input, vec2(Side * 125, 0));
				if(Input.m_Direction != Side && Delay)
				{
					Input.m_Direction = Side;
					--Delay;
				}
				Advance(World, pTee, Input);
				if(T == 46)
					Stop = pTee->m_Pos.x;
				if(pTee->m_FreezeTime || pTee->m_Pos.y != Floor - 15 || Input.m_Hook || Input.m_Jump ||
					(Side * (Edge - pTee->m_Pos.x) <= 0) || (T > 46 && (pTee->m_Pos.x != Stop || Input.m_Direction)))
				{
					Ok = false;
					break;
				}
			}
			const int Margin = Side * (Edge - (int)pTee->m_Pos.x);
			Worst = std::max(Worst, Margin);
			if(!Ok || Delay || Margin > 4)
			{
				if(++Failures <= 2)
					std::printf("precision pit=%d side=%d lost=%d offset=%d pos=%.0f,%.0f margin=%d\n", Pit, Side, Lost, Offset, pTee->m_Pos.x, pTee->m_Pos.y, Margin);
			}
		}
	}
	Build(0);
	std::printf("precision %s %d/%d, largest gap=%d px\n", Pit ? "ledge" : "wall", Cases - Failures, Cases, Worst);
	return Failures == 0;
}

bool NarrowPassages(CCollision &Collision)
{
	const int Center = 16 * 32 + 16;
	int Cases = 0, Failed = 0;
	g_Config.m_KxAfNsif = 0;
	for(int Y = 1; Y < Floor / 32; ++Y)
		Collision.SetCollisionAt(Wall, Y * 32, TILE_AIR);
	for(int Vertical : {0, 1})
	{
		const auto Strip = [&](int Tile) {
			for(int K = 1; K < (Vertical ? 49 : Floor / 32); ++K)
			{
				const int X = Vertical ? K * 32 : Wall;
				const int Y = Vertical ? Center : K * 32;
				if(K != (Vertical ? Wall / 32 : Center / 32))
					Collision.SetCollisionAt(X, Y, Tile);
			}
		};
		Strip(TILE_FREEZE);
		for(int Side : {-1, 1})
		for(int Offset : {-1, 0, 1})
		for(int Speed : {12, 18})
		{
			++Cases;
			CGameWorld World;
			Setup(World, Collision);
			CAvoidFreeze Avoid;
			g_Config.m_KxAfMode = Speed == 12;
			const int X = Wall + 16 - (Vertical ? 26 * Side : Speed * 8 * Side);
			const int Y = Center - (Vertical ? Speed * 8 : 16) + Offset * 9;
			auto *pTee = Spawn(World, 0, X, Y, Vertical ? Side * 7 : Speed * Side, Vertical ? Speed - 2 : 1, true);
			bool Passed = false, Hit = false;
			for(int T = 0; T < 19; ++T)
			{
				auto Input = Movement();
				Input.m_Direction = Side;
				Input.m_TargetX = Side * 118;
				Input.m_Fire = 0;
				Avoid.ApplyPlayground(World, 0, Input, vec2(Side * 118, 0));
				Advance(World, pTee, Input);
				Hit |= pTee->m_FreezeTime != 0 || Collision.GetTileIndex(Collision.GetPureMapIndex(pTee->m_Pos)) == TILE_FREEZE;
				if(Hit)
					break;
				if(Vertical ? pTee->m_Pos.y > Center + 44 : (pTee->m_Pos.x - (Wall + 16)) * Side > 44)
				{
					Passed = true;
					break;
				}
			}
			if(!Passed && ++Failed <= 6)
				std::printf("gap vertical=%d side=%d speed=%d offset=%d pos=%.0f,%.0f hit=%d\n", Vertical, Side, Speed, Offset, pTee->m_Pos.x, pTee->m_Pos.y, Hit);
		}
		Strip(TILE_AIR);
	}
	for(int Y = 1; Y < Floor / 32; ++Y)
		Collision.SetCollisionAt(Wall, Y * 32, TILE_FREEZE);
	std::printf("one-tile freeze openings %d/%d\n", Cases - Failed, Cases);
	return !Failed;
}

bool BlockFight(CCollision &Collision)
{
	int Cases = 0, Failures = 0;
	g_Config.m_SvHit = 1;
	g_Config.m_KxAfTrackPoint = 1;
	g_Config.m_KxAfPlayerPrediction = 0;
	for(int Side : {-1, 1})
	for(int Mode : {0, 1})
	for(int Hook : {0, 1})
	{
		++Cases;
		g_Config.m_KxAfMode = Mode;
		CGameWorld World;
		Setup(World, Collision);
		CAvoidFreeze Avoid;
		const int Edge = Side > 0 ? Wall : Wall + 31;
		auto *pLocal = Spawn(World, 0, Edge - Side * 66, Floor - 15, Side * 10, 0, true);
		auto *pOther = Spawn(World, 1, Edge - Side * 13, Floor - 15, 0, 0, true);
		pOther->SetReloadTimer(50);
		auto Raw = Movement();
		Raw.m_Direction = Side;
		Raw.m_TargetX = Side * 190;
		Raw.m_TargetY = 6;
		Raw.m_Fire = 0;
		pLocal->OnDirectInput(&Raw);
		pLocal->OnDirectInput(&Raw);
		bool Kept = true, Frozen = false, Hit = false;
		for(int T = 0; T < 36; ++T)
		{
			Raw.m_Fire = T == 0 ? 1 : 2;
			Raw.m_Hook = Hook && T < 5;
			auto Input = Raw;
			Avoid.ApplyPlayground(World, 0, Input, vec2(0, 100));
			Kept &= Input.m_Fire == Raw.m_Fire && Input.m_WantedWeapon == Raw.m_WantedWeapon &&
				Input.m_Hook == Raw.m_Hook && !Input.m_Jump &&
				(!(Raw.m_Hook || (Raw.m_Fire & 1)) || (Input.m_TargetX == Raw.m_TargetX && Input.m_TargetY == Raw.m_TargetY));
			Advance(World, pLocal, Input);
			Hit |= pOther->m_FreezeTime > 0;
			Frozen |= pLocal->m_FreezeTime || (pLocal->m_Pos.x - Edge) * Side >= 0;
		}
		if(!Kept || !Hit || Frozen)
		{
			++Failures;
			std::printf("fight mode=%d side=%d hook=%d kept=%d enemy frozen=%d self frozen=%d\n", Mode, Side, Hook, Kept, Hit, Frozen);
		}
	}
	g_Config.m_KxAfTrackPoint = 0;
	std::printf("block hammer and hook: %d/%d\n", Cases - Failures, Cases);
	return !Failures;
}

bool RepeatedSamples(CCollision &Collision)
{
	for(int y = 1; y < Floor / 32; ++y)
		Collision.SetCollisionAt(Wall, y * 32, TILE_FREEZE);
	CGameWorld World;
	Setup(World, Collision);
	auto *pLocal = Spawn(World, 0, Wall - 13, Floor - 15, 7, 0, true);
	CAvoidFreeze Avoid;
	g_Config.m_KxAfNsif = 1;
	g_Config.m_KxAfMode = 0;
	auto A = Movement();
	Avoid.ApplyPlayground(World, 0, A, vec2(100, 0));
	auto B = Movement();
	Avoid.ApplyPlayground(World, 0, B, vec2(100, 0));
	if(A.m_Direction == 1 || mem_comp(&A, &B, sizeof(A)) != 0)
		return false;
	auto Safe = Movement();
	Safe.m_Direction = -1;
	Safe.m_Fire = 6;
	Safe.m_NextWeapon = 4;
	Safe.m_WantedWeapon = 2;
	auto Out = Safe;
	Avoid.ApplyPlayground(World, 0, Out, vec2(100, 0));
	if(mem_comp(&Safe, &Out, sizeof(Out)) != 0)
		return false;
	World.m_GameTick += 4;
	pLocal->m_FreezeTime = 100;
	Out = Movement();
	Avoid.ApplyPlayground(World, 0, Out, vec2(100, 0));
	if(Out.m_Direction != 1 || Out.m_Jump || Out.m_Hook)
		return false;
	pLocal->m_FreezeTime = 0;
	Out.m_PlayerFlags = PLAYERFLAG_CHATTING;
	Avoid.ApplyPlayground(World, 0, Out, vec2(100, 0));
	if(Out.m_Direction != 1 || Out.m_Jump || Out.m_Hook)
		return false;
	std::puts("same tick / changed controls / skipped ticks / frozen / chat passed");
	return true;
}

bool LayeredHazards(IStorage *pStorage, const char *pPath)
{
	CMap Map;
	if(!WriteArena(pStorage, pPath, EArena::LAYERED) || !Map.Load(pStorage, pPath, IStorage::TYPE_ABSOLUTE))
	{
		std::puts("layers: map load failed");
		return false;
	}
	CLayers Layers;
	Layers.Init(&Map, false, false);
	CCollision Collision;
	Collision.Init(&Layers);
	if(!Collision.FrontLayer() || !Collision.SwitchLayer())
	{
		std::puts("layers: missing front or switch");
		return false;
	}
	const vec2 Center(10 * 32 + 16, 10 * 32 + 16);
	const int Index = Collision.GetPureMapIndex(Center);
	const auto Active = [](unsigned char, void *) { return true; };
	for(int Layer : {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH})
		for(int Side : {-1, 1})
			for(int Rotation : {ROTATION_0, ROTATION_90, ROTATION_180, ROTATION_270})
			{
				const int At = Index + Side * Collision.GetWidth();
				auto Test = [&](auto &Tile) {
					const auto Saved = Tile;
					Tile.m_Index = TILE_STOPS;
					Tile.m_Flags = Rotation;
					const int Mask = Collision.GetMoveRestrictions(Active, nullptr, Center);
					const bool Neighbor = Collision.TileExistsNext(Index);
					Tile = Saved;
					return Neighbor && Mask == ((Rotation == ROTATION_0 || Rotation == ROTATION_180) ? (Side < 0 ? CANTMOVE_UP : CANTMOVE_DOWN) : 0);
				};
				if(!(Layer == LAYER_GAME ? Test(Collision.m_pTiles[At]) : Layer == LAYER_FRONT ? Test(Collision.m_pFront[At]) : Collision.m_pDoor && Test(Collision.m_pDoor[At])))
				{
					std::printf("stopper failed layer=%d side=%d rotation=%d\n", Layer, Side, Rotation);
					return false;
				}
			}
	std::puts("24 rotated stopper neighbors: game/front/door passed");
	g_Config.m_KxAvoidFreeze = 1;
	g_Config.m_KxAfNsif = 0;
	for(int Mode : {0, 1})
	{
		g_Config.m_KxAfMode = Mode;
		for(int Case : {0, 1, 2})
		{
			const int Edge = Wall + (Case ? 320 : 0);
			CAvoidFreeze Avoid;
			CGameWorld World;
			Setup(World, Collision);
			World.m_Core.InitSwitchers(1);
			auto *pLocal = Spawn(World, 0, Edge - 84, Floor - 15, 10, 0, true);
			World.Switchers()[1].m_aStatus[pLocal->Team()] = Case != 2;
			for(int i = 0; i < 21; ++i)
			{
				auto Input = Movement();
				Avoid.ApplyPlayground(World, 0, Input, vec2(100, 0));
				pLocal->OnDirectInput(&Input);
				++World.m_GameTick;
				pLocal->OnPredictedInput(&Input);
				World.Tick();
				if(pLocal->m_FreezeTime || (Case != 2 && pLocal->m_Pos.x >= Edge))
				{
					std::printf("layers: mode=%d case=%d tick=%d x=%.0f freeze=%d\n", Mode, Case, i, pLocal->m_Pos.x, pLocal->m_FreezeTime);
					return false;
				}
			}
			if(Case == 2 && pLocal->m_Pos.x <= Edge + 32)
			{
				std::printf("layers: disabled switch blocked x=%.0f\n", pLocal->m_Pos.x);
				return false;
			}
		}
	}
	std::puts("front / active and inactive switch layers passed");
	return true;
}

bool EdgeContacts(CCollision &Collision, int Mode)
{
	g_Config.m_KxAfNsif = 0;
	g_Config.m_KxAfMode = Mode;
	g_Config.m_KxAfPlayerPrediction = 0;
	g_Config.m_SvHit = 1;
	for(int Side : {-1, 1})
	{
		const int Edge = Side > 0 ? Wall : Wall + 31;
		for(int Case = 0; Case < 6; ++Case)
		{
			CGameWorld World;
			Setup(World, Collision);
			CAvoidFreeze Avoid;
			const int X = Edge - Side * (Case == 0 ? 1 : 13);
			auto *pLocal = Spawn(World, 0, X, Floor - 15, 0, 0, true);
			auto Input = Movement();
			Input.m_Direction = Input.m_Fire = 0;
			auto Other = Input;
			CCharacter *pOther = nullptr;
			if(Case)
			{
				const bool Pull = Case == 3;
				pOther = Spawn(World, 1, X + Side * (Pull ? 130 : -48), Floor - 15, Case == 1 ? Side * 8 : 0, 0, true);
				Other.m_TargetX = (Pull ? -Side : Side) * 100;
				Other.m_Direction = Case == 1 ? Side : 0;
				Other.m_Hook = Pull;
				pOther->OnDirectInput(&Other);
				pOther->OnDirectInput(&Other);
				pOther->OnPredictedInput(&Other);
				if(Pull)
				{
					auto Core = pOther->GetCore();
					Core.m_HookState = HOOK_GRABBED;
					Core.SetHookedPlayer(0);
					pOther->SetCore(Core);
				}
				if(Case == 4)
					World.Teams()->Team(1, 1);
			}
			for(int Tick = 0; Tick < (Case == 0 ? 100 : Case == 5 ? 24 : 8); ++Tick)
			{
				if(Case == 5 && Tick == 2)
				{
					const float Before = pLocal->Core()->m_Vel.x;
					Other.m_Fire = 1;
					pOther->OnDirectInput(&Other);
					if((pLocal->Core()->m_Vel.x - Before) * Side < 5.0f)
					{
						std::puts("edge: expected actual hammer impulse");
						return false;
					}
				}
				auto Decision = Input;
				Avoid.ApplyPlayground(World, 0, Decision, vec2(100, 0));
				if(!Tick && Decision.m_Direction != (Case > 0 && Case != 4 ? -Side : 0))
				{
					std::printf("edge case=%d side=%d initial dir=%d\n", Case, Side, Decision.m_Direction);
					return false;
				}
				pLocal->OnDirectInput(&Decision);
				++World.m_GameTick;
				pLocal->OnPredictedInput(&Decision);
				World.Tick();
				if((pLocal->m_Pos.x - Edge) * Side >= 0 || pLocal->m_FreezeTime || (!Case && pLocal->m_Pos.x != X))
				{
					std::printf("edge case=%d side=%d tick=%d x=%.0f\n", Case, Side, Tick, pLocal->m_Pos.x);
					return false;
				}
			}
		}
	}
	std::printf("both edges mode=%d: idle 100 ticks, closing player, hammer threat + actual hit, hook and separate team passed\n", Mode);
	return true;
}

bool LaserRescue(CCollision &Collision, int Offset = 21)
{
	auto pGame = std::make_unique<CGameClient>();
	auto &Bot = pGame->m_BotNet;
	Bot.OnInterfacesInit(pGame.get());
	g_Config.m_KxLaserUnfreeze = 1;
	g_Config.m_KxLaserUnfreezeAngles = 64;
	g_Config.m_KxLaserUnfreezeFov = 360;
	g_Config.m_KxLaserUnfreezeTicks = 20;
	g_Config.m_KxLaserUnfreezeTriggerTicks = 5;
	g_Config.m_KxLaserUnfreezeCurDirTicks = 22;
	g_Config.m_KxLaserUnfreezeMostBounces = 1;
	g_Config.m_KxLaserUnfreezeAuto = 1;
	g_Config.m_ClMouseMaxDistance = 400;
	g_Config.m_SvHit = 1;
	for(int Y = 0; Y < 30; ++Y)
		Collision.SetCollisionAt(34 * 32, Y * 32, TILE_SOLID);
	bool Ok = true;
	for(int Case : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 10})
	{
		g_Config.m_SvHit = Case != 12;
		g_Config.m_KxLaserUnfreezeAngles = Case == 9 ? 144 : 64;
		g_Config.m_KxLaserUnfreezeFov = Case == 8 ? 5 : 360;
		CGameWorld World;
		Setup(World, Collision);
		auto *pLocal = Spawn(World, 0, Wall - Offset, 450, 10, 0, true);
		if(Case != 3)
			pLocal->GiveWeapon(WEAPON_LASER);
		if(Case != 1 && Case != 3)
			pLocal->SetActiveWeapon(WEAPON_LASER);
		auto Input = Movement();
		Input.m_Fire = 62;
		Input.m_WantedWeapon = 0;
		Input.m_TargetX = Case == 8 ? 100 : -100;
		pLocal->SetInput(&Input);
		pLocal->OnDirectInput(&Input);
		pLocal->OnDirectInput(&Input);
		if(Case == 2)
			Input.m_Fire = 63;
		if(Case == 11)
			Input.m_Fire = 0; // press + release since 62, both in one sample
		if(Case == 12)
		{
			auto Core = pLocal->GetCore();
			Core.m_LaserHitDisabled = true;
			pLocal->SetCore(Core);
			Spawn(World, 1, 1010, 450, 0, 0, true);
		}
		if(Case == 4)
			pLocal->SetReloadTimer(5);
		if(Case == 5)
			World.m_WorldConfig.m_OldLaser = true;
		if(Case == 6)
			Input.m_PlayerFlags = PLAYERFLAG_CHATTING;
		if(Case == 7)
		{
			World.m_WorldConfig.m_InfiniteAmmo = false;
			pLocal->SetWeaponAmmo(WEAPON_LASER, 0);
		}
		if(Case == 8)
			Spawn(World, 1, 1010, 450, 0, 0, true);
		if(Case == 9)
			for(int i = 1; i <= 4; ++i)
				Spawn(World, i, 720 - 48 * i, 480, 0, 0, true);
		if(Case == 10)
		{
			// The floor crosses the freeze column at (28, 24). Leaving that
			// column untouched gives the rifle a real one-tile reflector.
			int Reflectors = 0;
			for(int Y = 0; Y < Collision.GetHeight(); ++Y)
				for(int X = 0; X < Collision.GetWidth(); ++X)
				{
					Reflectors += X == Wall / 32 && Collision.CheckPoint(X * 32, Y * 32);
					Collision.SetCollisionAt(X * 32, Y * 32, X == Wall / 32 && Y < Floor / 32 ? TILE_FREEZE : TILE_AIR);
					if(Collision.CheckPoint(X * 32, Y * 32))
						return false;
				}
			std::printf("laser no wall: cleared %d reflectors in the freeze column\n", Reflectors);
		}
		const auto Original = Input;
		std::vector<double> vTimes;
		for(int Repeat = 0; Repeat < (Case == 0 || Case == 9 || Case == 10 ? 104 : 1); ++Repeat)
		{
			Input = Original;
			++World.m_GameTick;
			const auto Start = std::chrono::steady_clock::now();
			Bot.ApplyPlaygroundLaserUnfreeze(World, 0, Input, vec2(Original.m_TargetX, 0));
			if(Repeat >= 4)
				vTimes.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start).count());
		}
		if(!vTimes.empty())
		{
			std::sort(vTimes.begin(), vTimes.end());
			std::printf("laser %s players=%d angles=%d median=%.3f p95=%.3f max=%.3f ms\n", Case == 10 ? "no wall" : "ricochet", Case == 9 ? 5 : 1, g_Config.m_KxLaserUnfreezeAngles, vTimes[49], vTimes[94], vTimes.back());
		}
		if(World.FindFirst(CGameWorld::ENTTYPE_LASER) || pLocal->m_Pos != vec2(Wall - Offset, 450) || pLocal->m_FreezeTime)
			return false;
		if(Case >= 2 && Case != 9 && Case != 12)
		{
			if(mem_comp(&Original, &Input, sizeof(Input)))
			{
				std::printf("laser unexpected intervention case=%d\n", Case);
				Ok = false;
			}
			continue;
		}
		bool Froze = false, Rescued = false;
		int Shots = 0;
		for(int Tick = 0; Tick < 22; ++Tick)
		{
			if(Tick == 1 && Case == 1)
				Bot.ApplyPlaygroundLaserUnfreeze(World, 0, Input, vec2(-100, 0));
			Shots += Input.m_Fire & 1;
			pLocal->OnDirectInput(&Input);
			++World.m_GameTick;
			pLocal->OnPredictedInput(&Input);
			World.Tick();
			Input.m_Fire = (Input.m_Fire + 1) & (INPUT_STATE_MASK & ~1);
			Froze |= pLocal->m_FreezeTime > 0;
			for(auto *p = World.FindFirst(CGameWorld::ENTTYPE_LASER); p; p = p->TypeNext())
				Rescued |= static_cast<CLaser *>(p)->DidSelfUnfreeze();
		}
		std::printf("laser switch=%d shots=%d froze=%d rescued=%d remaining=%d counter=%d\n", Case, Shots, Froze, Rescued, pLocal->m_FreezeTime, Input.m_Fire);
		Ok &= Shots == 1 && Froze && Rescued && !pLocal->m_FreezeTime && Input.m_Fire == 0;
	}
	return Ok;
}

bool FastCrossing(CCollision &Collision)
{
	for(int X = 1; X < 50; ++X)
		Collision.SetCollisionAt(X * 32, Floor, TILE_FREEZE);
	g_Config.m_KxAfCheckTicks = 1;
	g_Config.m_KxAfKickTicks = 1;
	for(int Mode : {0, 1})
	{
		g_Config.m_KxAfMode = Mode;
		CGameWorld World;
		Setup(World, Collision);
		// A single tick passes through an entire row and lands on air.
		// Disable the engine's second-tick tile check to isolate the segment.
		World.m_WorldConfig.m_PredictTiles = false;
		Spawn(World, 0, Wall - 100, Floor - 15, 0, 62, true);
		CAvoidFreeze Avoid;
		auto Input = Movement();
		Avoid.ApplyPlayground(World, 0, Input, vec2(100, 0));
		if(!Input.m_Jump)
			return false;
	}
	std::puts("fast crossing over an entire freeze row passed");
	return true;
}

bool Benchmark(CCollision &Collision, int Neighbors, int Ticks)
{
	for(int X = 1; X < 50; ++X)
		Collision.SetCollisionAt(X * 32, Floor, TILE_FREEZE);
	CGameWorld World;
	Setup(World, Collision);
	auto *pLocal = Spawn(World, 0, Wall - 100, Floor - 108, 3, 12, true);
	for(int i = 1; i <= Neighbors; ++i)
		Spawn(World, i, Wall - 230 + i * 40, Floor - 240, 0, 0, true);
	g_Config.m_KxAfPlayerPrediction = Neighbors != 0;
	g_Config.m_KxAfCheckTicks = Ticks;
	g_Config.m_KxAfMode = 0;
	g_Config.m_KxAvoidFreeze = 1;
	CAvoidFreeze Avoid;
	std::vector<double> vTime;
	int Jumps = 0;
	for(int i = 0; i < 108; ++i)
	{
		++World.m_GameTick;
		pLocal->m_Pos.y = Floor - 94 - i % 15;
		auto Core = pLocal->GetCore();
		Core.m_Pos = pLocal->m_Pos;
		pLocal->SetCore(Core);
		auto Input = Movement();
		const auto Start = std::chrono::steady_clock::now();
		Avoid.ApplyPlayground(World, 0, Input, vec2(100, 0));
		const auto Duration = std::chrono::steady_clock::now() - Start;
		if(i >= 8)
		{
			vTime.push_back(std::chrono::duration<double, std::milli>(Duration).count());
			Jumps += Input.m_Jump != 0;
		}
	}
	std::sort(vTime.begin(), vTime.end());
	std::printf("fall players=%d horizon=%d jumps=%d/100 median=%.3f p95=%.3f max=%.3f ms\n", Neighbors + 1, Ticks, Jumps, vTime[49], vTime[94], vTime.back());
	return Jumps == 100;
}
}

extern "C" int __wrap_main(int argc, char **argv)
{
	auto pStorage = CreateLocalStorage();
	if(argc == 3 && !str_comp(argv[1], "--learning"))
		return HelpersLearning(*pStorage, argv[2]) ? 0 : 1;
	const bool HookOnly = argc == 3 && !str_comp(argv[1], "--hook-profile");
	const bool FireOnly = argc == 3 && !str_comp(argv[1], "--fire-profile");
	const bool GuardOnly = argc == 3 && !str_comp(argv[1], "--guard-profile");
	const bool LaserOnly = argc == 3 && !str_comp(argv[1], "--laser-profile");
	const bool PrecisionOnly = argc == 3 && !str_comp(argv[1], "--precision");
	const bool GuardPrecisionOnly = argc == 3 && !str_comp(argv[1], "--guard-precision");
	const bool HelpersOnly = argc == 3 && !str_comp(argv[1], "--helpers");
	const bool Profile = HookOnly || FireOnly || GuardOnly || LaserOnly || PrecisionOnly || GuardPrecisionOnly || HelpersOnly;
	if(argc == 3 && !str_comp(argv[1], "--hook-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::HOOK) ? 0 : 2;
	if(argc == 4 && !str_comp(argv[1], "--block-maps"))
		return WriteArena(pStorage.get(), argv[2], EArena::CURTAIN) && WriteArena(pStorage.get(), argv[3], EArena::CEILING) ? 0 : 2;
	if(argc == 3 && !str_comp(argv[1], "--guard-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::PLATFORM) ? 0 : 2;
	if(argc == 3 && !str_comp(argv[1], "--climb-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::CLIMB) ? 0 : 2;
	if(argc == 3 && !str_comp(argv[1], "--pull-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::PULL) ? 0 : 2;
	if(argc == 3 && !str_comp(argv[1], "--fall-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::FALL) ? 0 : 2;
	if(argc == 3 && !str_comp(argv[1], "--edge-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::EDGE) ? 0 : 2;
	if(argc == 3 && !str_comp(argv[1], "--weapons-map"))
		return WriteArena(pStorage.get(), argv[2], EArena::WEAPONS) ? 0 : 2;
	const bool Marked = (argc == 8 || argc == 10) && !str_comp(argv[1], "--marked-travel");
	if((argc == 5 && !str_comp(argv[1], "--zone-probe")) || (argc == 6 && !str_comp(argv[1], "--zone-travel")) || Marked)
	{
		using namespace HelpersZone;
		auto pEngine = std::make_unique<CHelperClient>();
		auto pGame = std::make_unique<CGameClient>();
		pGame->m_pClient = pEngine.get();
		pGame->m_BotNet.OnInterfacesInit(pGame.get());
		pGame->m_pMap = std::make_unique<CMap>();
		if(!pGame->Map()->Load(pStorage.get(), argv[2], IStorage::TYPE_ABSOLUTE))
			return 2;
		pGame->Layers()->Init(pGame->Map(), false, false);
		pGame->Collision()->Init(pGame->Layers());
		Setup(pGame->m_PredictedWorld, *pGame->Collision());
		auto &World = pGame->m_PredictedWorld;
		// Saved marks use world coordinates, including the sub-tile offset.
		const auto Coord = [&](int I) { return Marked ? str_toint(argv[I]) : str_toint(argv[I]) * 32 + 16; };
		auto *pActor = Spawn(World, 1, Coord(3), Coord(4), 0, 0, true);
		CZone Zone;
		std::printf("map CRC=%u seed=%s,%s", pGame->Map()->Crc(), argv[3], argv[4]);
		if(argc == 6 || Marked)
		{
			Mode = std::clamp(str_toint(argv[5]), 1, COUNT - 1);
			if(argc == 10)
				RestorePoint(pGame->Map()->Crc(), SPAWN, vec2(Coord(8), Coord(9)));
			if(Marked)
				RestorePoint(pGame->Map()->Crc(), Mode, vec2(Coord(6), Coord(7)));
			const auto Point = Zone.Resolve(*pGame, 1);
			if(!Point || (Marked && *Point != vec2(Coord(6), Coord(7))))
			{
				std::puts(" no platform");
				return 1;
			}
			g_Config.m_SvFreezeDelay = 3;
			g_Config.m_ClDummy = 0;
			g_Config.m_KxHelpers = 1;
			pEngine->m_State = IClient::STATE_ONLINE;
			pEngine->m_aDummyConnected[1] = true;
			std::fill_n(pGame->m_aLocalIds, MAX_DUMMIES, -1);
			pGame->m_aLocalIds[1] = 1;
			pGame->m_aClients[1].m_Active = pGame->m_Snap.m_aCharacters[1].m_Active = true;
			pActor->m_IsLocal = true;
			pGame->m_BotNet.m_pHelpersController = std::make_unique<CHelpersController>();
			CNetObj_PlayerInput Input{};
			int T = 0, Frozen = 0;
			const int Limit = Marked ? (Point->y - pActor->m_Pos.y > 48 * 32 ? 1400 : 650) : 500;
			for(; T < Limit; ++T)
			{
				pEngine->m_aPredTick[1] = ++World.m_GameTick;
				if(!pGame->m_BotNet.ApplyHelpersInput(1, &Input))
					break;
				if(std::getenv("SPEC_ROUTE_TRACE") && T % 20 == 0)
				{
					const vec2 Guided = Zone.Guide(World, 1, *Point);
					CNetObj_PlayerInput Cross{};
					const bool Crossing = AledPrediction::ZoneCrossing(World, *pActor, Guided, Cross);
					std::printf("\nroute t=%d pos=%.2f,%.2f vel=%.2f,%.2f grounded=%d dir=%d jump=%d hook=%d crossing=%d cross_input=%d,%d ", T,
						pActor->m_Pos.x / 32, pActor->m_Pos.y / 32, pActor->Core()->m_Vel.x, pActor->Core()->m_Vel.y, pActor->IsGrounded(),
						Input.m_Direction, Input.m_Jump, Input.m_Hook, Crossing, Cross.m_Direction, Cross.m_Jump);
					std::printf("guide=(%.1f,%.1f) deep=%d ", Guided.x / 32, Guided.y / 32, Zone.DeepRoute());
				}
				pActor->OnDirectInput(&Input);
				pActor->OnPredictedInput(&Input);
				World.Tick();
				Frozen += pActor->m_FreezeTime > 0;
				if(!pActor->m_FreezeTime && pActor->IsGrounded() && distance(pActor->m_Pos, *Point) < 30.f)
					break;
			}
			std::printf(" %s goal=(%.1f,%.1f) final=(%.1f,%.1f) ticks=%d frozen=%d\n", NAMES[Mode], Point->x / 32, Point->y / 32,
				pActor->m_Pos.x / 32, pActor->m_Pos.y / 32, T, Frozen);
			pEngine->m_State = IClient::STATE_OFFLINE;
			pEngine->m_aDummyConnected[1] = false;
			return T < Limit && pActor->IsGrounded() && !pActor->m_FreezeTime && distance(pActor->m_Pos, *Point) < 30.f ? 0 : 1;
		}
		for(int M : {SPAWN, LEFT_WB, RIGHT_WB})
		{
			Mode = M;
			const auto Point = Zone.Resolve(*pGame, 1);
			if(Point)
				std::printf(" %s=(%d,%d)", NAMES[M], (int)Point->x / 32, (int)Point->y / 32);
			else
				std::printf(" %s=unavailable", NAMES[M]);
		}
		std::puts("");
		return 0;
	}
	if(argc == 3 && !Profile)
		return WriteArena(pStorage.get(), argv[1], EArena::WALL) && WriteArena(pStorage.get(), argv[2], EArena::DROP) ? 0 : 2;
	if(argc == 5 && !str_comp(argv[1], "--arenas"))
		return WriteArena(pStorage.get(), argv[2], EArena::WALL) && WriteArena(pStorage.get(), argv[3], EArena::DROP) && WriteArena(pStorage.get(), argv[4], EArena::LASER) ? 0 : 2;
	CMap Map;
	if((argc != 2 && argc != 4 && !Profile) || !Map.Load(pStorage.get(), argv[Profile ? 2 : 1], IStorage::TYPE_ABSOLUTE))
		return 2;
	CLayers Layers;
	Layers.Init(&Map, false, false);
	CCollision Collision;
	Collision.Init(&Layers);
	if(Collision.GetWidth() < 50 || Collision.GetHeight() < 30)
		return 2;
	bool Ok = Profile || CheckRays(Collision);
	for(int X = 0; X < 50; ++X)
		for(int Y = 0; Y < 30; ++Y)
			Collision.SetCollisionAt(X * 32, Y * 32, Y == Floor / 32 ? TILE_SOLID : TILE_AIR);
	g_Config.m_SvFreezeDelay = 3;
	g_Config.m_KxAfCheckTicks = 20;
	g_Config.m_KxAfKickTicks = 11;
	g_Config.m_KxAfAvoidFreeze = 1;
	g_Config.m_KxAfAvoidDeath = 1;
	g_Config.m_KxAfAvoidTeleport = 1;
	g_Config.m_KxAfNsif = 0;
	g_Config.m_KxAfPlayerPrediction = 0;
	if(PrecisionOnly)
	{
		g_Config.m_KxAvoidFreeze = 1;
		Ok &= PrecisionEdge(Collision, false);
		Ok &= PrecisionEdge(Collision, true);
		Ok &= NarrowPassages(Collision);
		Ok &= BlockFight(Collision);
		return Ok ? 0 : 1;
	}
	if(HookOnly)
		return HookAim(Layers, true) ? 0 : 1;
	if(FireOnly)
		return FireAim(Layers) ? 0 : 1;
	if(GuardOnly)
		return GuardCases(Layers) ? 0 : 1;
	if(HelpersOnly)
	{
		Ok &= GuardRoutes(Layers, true);
		Ok &= HelpersSafety(Layers);
		Ok &= HelpersMovement(Layers);
		return Ok ? 0 : 1;
	}
	if(GuardPrecisionOnly)
	{
		Ok &= GuardPrecision(Layers);
		Ok &= GuardRoutes(Layers);
		return Ok ? 0 : 1;
	}
	if(LaserOnly)
	{
		// Close enough to trigger the older 3-tick predictor as well.
		for(int Y = 0; Y < Floor / 32; ++Y)
			Collision.SetCollisionAt(Wall, Y * 32, TILE_FREEZE);
		return LaserRescue(Collision, 19) ? 0 : 1;
	}
	Ok &= GuardPrecision(Layers);
	Ok &= GuardRoutes(Layers);
	Ok &= GuardRoutes(Layers, true);
	Ok &= HelpersSafety(Layers);
	Ok &= HelpersMovement(Layers);
	if(!GuardCases(Layers))
	{
		std::puts("GuardCases FAILED");
		Ok = false;
	}
	Ok &= InputSlots();
	if(!HookAim(Layers))
	{
		std::puts("HookAim FAILED");
		Ok = false;
	}
	if(!FireAim(Layers))
	{
		std::puts("FireAim FAILED");
		Ok = false;
	}
	if(argc == 4)
		Ok &= LayeredHazards(pStorage.get(), argv[3]);
	Ok &= Run(Collision, TILE_FREEZE, false, 0, false);
	for(int Mode : {0, 1})
	{
		for(int Tile : {TILE_FREEZE, TILE_DFREEZE, TILE_LFREEZE, TILE_DEATH})
			Ok &= Run(Collision, Tile, false, Mode, true);
		for(int Tile : {TILE_TELEIN, TILE_TELEINEVIL, TILE_TELECHECKIN, TILE_TELECHECKINEVIL})
			Ok &= Run(Collision, Tile, true, Mode, true);
	}
	for(int Y = 1; Y < Floor / 32; ++Y)
		Collision.SetTeleTileAt(Wall, Y * 32, 0, 0);
	Ok &= LateBrake(Collision);
	Ok &= PrecisionEdge(Collision, false);
	Ok &= PrecisionEdge(Collision, true);
	Ok &= NarrowPassages(Collision);
	Ok &= BlockFight(Collision);
	Ok &= RepeatedSamples(Collision);
	for(int Mode : {0, 1})
		Ok &= EdgeContacts(Collision, Mode);
	Ok &= LaserRescue(Collision);
	for(int Y = 1; Y < Floor / 32; ++Y)
		Collision.SetCollisionAt(Wall, Y * 32, TILE_AIR);
	g_Config.m_KxAfNsif = 0;
	Ok &= FastCrossing(Collision);
	g_Config.m_KxAfKickTicks = 11;
	Ok &= Benchmark(Collision, 0, 20);
	Ok &= Benchmark(Collision, 4, 20);
	Ok &= Benchmark(Collision, 0, 100);
	return Ok ? 0 : 1;
}
