#include "helpers.h"
#include "block_zone.h"
#include "route_memory.h"

#include <engine/client.h>
#include <engine/map.h>
#include <engine/shared/config.h>

#include <game/client/components/kinetix/aled_prediction.h>
#include <game/client/components/kinetix/kinetix.h>
#include <game/client/gameclient.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <base/time.h>
#include <utility>

namespace
{
	constexpr int HELPERS_COUNTER_MASK = 0x3f;

	bool HelpersSameInput(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return A.m_Direction == B.m_Direction && A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY &&
		       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
		       A.m_PlayerFlags == B.m_PlayerFlags && A.m_WantedWeapon == B.m_WantedWeapon &&
		       A.m_NextWeapon == B.m_NextWeapon && A.m_PrevWeapon == B.m_PrevWeapon;
	}

	bool HelpersSameCounters(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return (A.m_Fire & HELPERS_COUNTER_MASK) == (B.m_Fire & HELPERS_COUNTER_MASK) &&
		       (A.m_NextWeapon & HELPERS_COUNTER_MASK) == (B.m_NextWeapon & HELPERS_COUNTER_MASK) &&
		       (A.m_PrevWeapon & HELPERS_COUNTER_MASK) == (B.m_PrevWeapon & HELPERS_COUNTER_MASK);
	}

	CNetObj_PlayerInput HelpersReleaseInput(const CNetObj_PlayerInput &Previous)
	{
		CNetObj_PlayerInput Input{};
		// A counter reset can synthesize presses. Only advance an odd fire
		// counter to its release; keep both weapon counters at their last value.
		Input.m_Fire = ((Previous.m_Fire & HELPERS_COUNTER_MASK) + (Previous.m_Fire & 1)) & HELPERS_COUNTER_MASK;
		Input.m_NextWeapon = Previous.m_NextWeapon & HELPERS_COUNTER_MASK;
		Input.m_PrevWeapon = Previous.m_PrevWeapon & HELPERS_COUNTER_MASK;
		Input.m_TargetX = Previous.m_TargetX;
		Input.m_TargetY = Previous.m_TargetY;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetY = -1;
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		return Input;
	}

	bool HelpersTasOwnsInput(const CGameClient &Game)
	{
		return Game.m_Tas.IsJoined() || Game.m_Tas.IsRealPlaying() || Game.m_Tas.IsPreparing();
	}

	bool HelpersOnline(CGameClient &Game)
	{
		return Game.Client() && Game.Client()->State() == IClient::STATE_ONLINE;
	}

	bool HelpersConnected(CGameClient &Game, int Dummy)
	{
		return Game.Client() && Dummy >= 0 && Dummy < MAX_DUMMIES && (Dummy == 0 || Game.Client()->DummyConnected(Dummy)) &&
		       Game.m_aLocalIds[Dummy] >= 0 && Game.m_aLocalIds[Dummy] < MAX_CLIENTS;
	}

	bool ClientConnectedDummy(CGameClient &Game, int Dummy)
	{
		return Game.Client()->DummyConnected(Dummy);
	}

	bool HelpersOtherOwner(CBotNet &Bot, CGameClient &Game, int Dummy, bool AllowGuard = false)
	{
		// UpdateTripleFly already yields to Helpers. A saved Triple Fly toggle
		// must not make both controllers wait for each other forever.
		const bool TripleFlyOwnsInput = g_Config.m_KxTripleFly && !g_Config.m_KxHelpers;
		if((Dummy == g_Config.m_ClDummy && !HelpersZone::ActivePlayer) || HelpersTasOwnsInput(Game) || Game.m_FastPractice.Enabled() ||
			g_Config.m_ClDummyControl || g_Config.m_ClDummyHammer || g_Config.m_KxFlyRide || TripleFlyOwnsInput ||
			(!AllowGuard && AledPrediction::GuardSlot(Game, Dummy)))
			return true;
		const CBotNetDummy &State = Bot.m_aDummies[Dummy];
		if(State.m_MacroPlaying || State.m_MacroRecording || State.m_PathfinderGoActive)
			return true;
		if(g_Config.m_ClDummyCopyMoves && (!g_Config.m_KxSmartCopyMoves || Bot.m_aSmartCopyAllow[Dummy]))
			return true;
		const int CopyId = g_Config.m_KxCopyTargetId;
		if(g_Config.m_KxCopyMoves && CopyId >= 0 && CopyId < MAX_CLIENTS &&
			Game.m_aClients[CopyId].m_Active && Game.m_Snap.m_aCharacters[CopyId].m_Active)
			return true;
		// ProcessDummy records whether Aled actually supplied this slot's input.
		return !HelpersZone::TeamRescue && g_Config.m_KxAledEnabled && g_Config.m_KxAledUseDummies != 0 && State.m_AledOwnsInput;
	}

	bool HelpersEligible(CBotNet &Bot, CGameClient &Game, int Dummy, bool AllowGuard = false)
	{
		if(!g_Config.m_KxHelpers || !HelpersConnected(Game, Dummy) || !Bot.IsHelpersDummy(Dummy) ||
			HelpersOtherOwner(Bot, Game, Dummy, AllowGuard))
			return false;
		const int ActorId = Game.m_aLocalIds[Dummy];
		return Game.m_aClients[ActorId].m_Active && !Game.m_aClients[ActorId].m_Paused && Game.m_PredictedWorld.GetCharacterById(ActorId);
	}

	struct CHelpersSettings
	{
		int m_Zone = HelpersZone::TARGET;
		int m_ZoneRadius = HelpersZone::DEFAULT_RADIUS;
		int m_NumHelpers = 0;
		std::array<int, MAX_CLIENTS> m_aRank{};
		int m_Main = -1;
		int m_RescueRadius = 0;
		int m_TargetDistance = 0;
		int m_MainDistance = 0;
		int m_FireDistance = 0;
		int m_HookDistance = 0;
		int m_StandDistance = 0;
		int m_MainStandDistance = 0;
		bool m_Rescue = false;
		bool m_RescueAll = false;
		bool m_TargetAll = false;
		bool m_Guard = false;
		bool m_TeamRescue = false;
		bool m_CrossFreeze = false;
		bool m_Aggressive = false;
		bool m_ActivePlayer = false;
		bool m_UseWeapons = false;
		std::array<bool, MAX_CLIENTS> m_aTargets{};
		std::array<bool, MAX_CLIENTS> m_aEnemies{};
		std::array<bool, MAX_CLIENTS> m_aBots{};
		std::array<bool, MAX_CLIENTS> m_aRescue{};
		std::array<bool, MAX_CLIENTS> m_aAllies{};

		bool operator==(const CHelpersSettings &) const = default;
	};

	CHelpersSettings HelpersSettings(CBotNet &Bot, CGameClient &Game)
	{
		CHelpersSettings Settings;
		Settings.m_aRank.fill(-1);
		Settings.m_Zone = HelpersZone::Mode;
		Settings.m_ZoneRadius = HelpersZone::Radius;
		Settings.m_Main = g_Config.m_KxAutoMain ? Game.m_aLocalIds[g_Config.m_ClDummy] : g_Config.m_KxMain;
		Settings.m_RescueRadius = g_Config.m_KxRescueRadius;
		Settings.m_TargetDistance = g_Config.m_KxTargetDist;
		Settings.m_MainDistance = g_Config.m_KxMainDist;
		Settings.m_FireDistance = g_Config.m_KxFireDist;
		Settings.m_HookDistance = g_Config.m_KxHookDist;
		Settings.m_StandDistance = g_Config.m_KxStandDist;
		Settings.m_MainStandDistance = g_Config.m_KxMainStandDist;
		Settings.m_Guard = Settings.m_Zone != HelpersZone::TARGET && HelpersZone::GuardZone;
		Settings.m_Rescue = g_Config.m_KxRescue != 0;
		Settings.m_TeamRescue = HelpersZone::TeamRescue;
		Settings.m_CrossFreeze = HelpersZone::ChaseFreeze;
		Settings.m_Aggressive = HelpersZone::Aggressive;
		Settings.m_ActivePlayer = HelpersZone::ActivePlayer;
		Settings.m_UseWeapons = HelpersZone::UseWeapons;
		Settings.m_RescueAll = g_Config.m_KxRescueAll != 0;
		Settings.m_TargetAll = Settings.m_Guard || g_Config.m_KxTargetAll != 0;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			// Positive Target IDs must not turn into exclusions on entering a post.
			Settings.m_aTargets[Id] = (!Settings.m_Guard || g_Config.m_KxTargetAll) && Bot.m_TargetList[Id];
			Settings.m_aBots[Id] = Bot.m_BotsList[Id];
			Settings.m_aRescue[Id] = Bot.m_RescueList[Id];
			// An explicit foe/whitelist assignment supersedes an old friend,
			// bot or rescue designation, without rewriting the user's lists.
			Settings.m_aEnemies[Id] = Id != Settings.m_Main && (Game.m_aClients[Id].m_Foe ||
				(!g_Config.m_KxTargetAll && Bot.m_TargetList[Id]));
			Settings.m_aAllies[Id] = !Settings.m_aEnemies[Id] && (Game.m_aClients[Id].m_Friend || Bot.m_BotsList[Id] || Id == Settings.m_Main ||
				(!Settings.m_RescueAll && Bot.m_RescueList[Id]));
			if(Settings.m_TargetAll && !Settings.m_aEnemies[Id] && (Game.m_aClients[Id].m_Friend || (!Settings.m_RescueAll && Settings.m_aRescue[Id])))
				Settings.m_aTargets[Id] = true;
		}
		// Target All uses the target list as exclusions. Keep the user's list
		// untouched and never select another local connection automatically.
		for(int D = 0; D < MAX_DUMMIES; ++D)
		{
			const int Id = Game.m_aLocalIds[D];
			if(!in_range(Id, MAX_CLIENTS - 1))
				continue;
			if(Settings.m_TargetAll)
				Settings.m_aTargets[Id] = true;
			Settings.m_aEnemies[Id] = false;
			Settings.m_aAllies[Id] = true;
			if(HelpersEligible(Bot, Game, D))
				Settings.m_aRank[Id] = Settings.m_NumHelpers++;
		}
		return Settings;
	}

	bool HelpersCanInteract(CCharacter &Actor, CCharacter &Target)
	{
		const CCharacterCore &A = *Actor.Core();
		const CCharacterCore &T = *Target.Core();
		if(!(A.m_Super || T.m_Super) && (A.m_Solo || T.m_Solo || !Actor.CanCollide(Target.GetCid())))
			return false;
		const bool CanHook = !A.m_HookHitDisabled && A.m_Tuning.m_PlayerHooking != 0;
		const bool CanHammer = !Actor.HammerHitDisabled() && Actor.GetWeaponGot(WEAPON_HAMMER);
		const bool DDRace = Actor.GameWorld()->m_WorldConfig.m_IsDDRace;
		const bool CanShoot = HelpersZone::UseWeapons && ((!Actor.ShotgunHitDisabled() && Actor.GetWeaponGot(WEAPON_SHOTGUN) && Actor.GetWeaponAmmo(WEAPON_SHOTGUN)) ||
			(!Actor.GrenadeHitDisabled() && Actor.GetWeaponGot(WEAPON_GRENADE) && Actor.GetWeaponAmmo(WEAPON_GRENADE)) ||
			(!Actor.LaserHitDisabled() && Actor.GetWeaponGot(WEAPON_LASER) && Actor.GetWeaponAmmo(WEAPON_LASER) && (!DDRace || Target.m_FreezeTime > 1)) ||
			(!DDRace && !A.m_Jetpack && Actor.GetWeaponGot(WEAPON_GUN) && Actor.GetWeaponAmmo(WEAPON_GUN)));
		return CanHook || CanHammer || CanShoot;
	}

	struct CHelpersTarget
	{
		int m_Id = -1;
		EHelpersTask m_Task = EHelpersTask::IDLE;
		AledPrediction::CTargets m_aOpponents{};
		std::optional<vec2> m_Point{};
		bool m_Holding = false;
		bool m_DeepTravel = false;
		std::optional<HelpersZone::CPlatform> m_Post{};
		std::optional<float> m_YieldTo{};
	};

	// Assign the closest available defender independently for each entry.
	// Other slots keep their posts, including when a whole group sees one tee.
	bool HelpersCovered(CGameClient &Game, const CHelpersSettings &Settings, const HelpersZone::CPlatform &Post,
		CCharacter &Actor, CCharacter &Enemy)
	{
		if(Settings.m_NumHelpers < 2 || Actor.Core()->HookedPlayer() == Enemy.GetCid())
			return false;
		auto &World = Game.m_PredictedWorld;
		const float Dist2 = length_squared(Actor.m_Pos - Enemy.m_Pos);
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			if(Id == Actor.GetCid() || Settings.m_aRank[Id] < 0)
				continue;
			auto *pAlly = World.GetCharacterById(Id);
			if(!pAlly || pAlly->m_Pos.x < Post.m_Left - 24.f || pAlly->m_Pos.x > Post.m_Right + 24.f ||
				std::abs(Post.m_Centre.y - pAlly->m_Pos.y) > 48.f)
				continue;
			const int Hooked = pAlly->Core()->HookedPlayer();
			if(Hooked >= 0 && Hooked != Enemy.GetCid())
				continue;
			const float Other = length_squared(pAlly->m_Pos - Enemy.m_Pos);
			if((Other > Dist2 || (Other == Dist2 && Id > Actor.GetCid())) && Hooked != Enemy.GetCid())
				continue;
			if(!AledPrediction::GuardFrozen(Game, *pAlly) && HelpersCanInteract(*pAlly, Enemy) &&
				!World.Collision()->IntersectLine(pAlly->m_Pos, Enemy.m_Pos, nullptr, nullptr))
				return true;
		}
		return false;
	}

	CHelpersTarget HelpersSelectTarget(CGameClient &Game, int ActorId, const CHelpersSettings &Settings, HelpersZone::CZone &Zone, std::optional<vec2> &HeldPoint, int Preferred = -1)
	{
		CGameWorld &World = Game.m_PredictedWorld;
		CCharacter *pActor = World.GetCharacterById(ActorId);
		if(!pActor || !World.Collision() || AledPrediction::GuardFrozen(Game, *pActor))
			return {};
		const vec2 Pos = pActor->Core()->m_Pos;
		CHelpersTarget Hold;
		bool Travelling = false;
		const float Radius = Settings.m_ZoneRadius * 32.f;
		if(Settings.m_Zone == HelpersZone::TARGET)
			HeldPoint.reset();
		else
		{
			Hold.m_Point = Zone.Resolve(Game, ActorId);
			// A large patrol circle can overlap spawn. Reach the selected bank
			// before taking a fight there, including after a respawn or a move.
			if(!Hold.m_Point || HeldPoint != Hold.m_Point || distance(Pos, *Hold.m_Point) > Radius + 32.f)
				HeldPoint.reset();
			if(!HeldPoint && Hold.m_Point && distance(Pos, *Hold.m_Point) <= 3 * 32.f &&
				AledPrediction::OnSameBank(World, ActorId, Pos, *Hold.m_Point))
				HeldPoint = Hold.m_Point;
			if(Settings.m_Guard && Hold.m_Point && (HeldPoint || (pActor->IsGrounded() && std::abs(Pos.y - Hold.m_Point->y) < 3.f)))
			{
				Hold.m_Post = Zone.Platform(World, ActorId, *Hold.m_Point, Settings.m_ZoneRadius);
				const auto &Post = *Hold.m_Post;
				// A full platform may leave no space directly on the mark.
				if(!HeldPoint && Pos.x >= Post.m_Left && Pos.x <= Post.m_Right && AledPrediction::OnSameBank(World, ActorId, Pos, *Hold.m_Point))
					HeldPoint = Hold.m_Point;
				if(!HeldPoint || Pos.y > Hold.m_Point->y + 32.f || Pos.x < Post.m_Left - 48.f || Pos.x > Post.m_Right + 48.f)
				{
					HeldPoint.reset();
					Hold.m_Post.reset();
				}
			}
			if(!HeldPoint)
			{
				if(const auto Spawn = Zone.SpawnApproach(Pos); Hold.m_Point && Spawn)
					Hold.m_Point = Spawn;
				else if(Hold.m_Point)
				{
					Hold.m_Point = Zone.Guide(World, ActorId, *Hold.m_Point);
					Hold.m_DeepTravel = Zone.DeepRoute();
				}
				Travelling = true;
			}
			Hold.m_Holding = !Travelling;
		}
		int RescueId = -1;
		CHelpersTarget Attack;
		float RescueDistance = std::numeric_limits<float>::max();
		float BestScore = std::numeric_limits<float>::max();
		std::array<int, MAX_CLIENTS> aCandidates;
		std::array<float, MAX_CLIENTS> aScores;
		int Count = 0;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pTarget = World.GetCharacterById(Id);
			if(Id == ActorId || !Game.m_aClients[Id].m_Active || Game.m_aClients[Id].m_Paused || !pTarget || !HelpersCanInteract(*pActor, *pTarget))
				continue;
			const bool Frozen = AledPrediction::GuardFrozen(Game, *pTarget) || AledPrediction::GuardFreeze(World, Id, 0);
			const float Distance = distance(Pos, pTarget->Core()->m_Pos);
			const bool Trusted = Settings.m_aAllies[Id];
			const bool ExplicitEnemy = !Trusted && Settings.m_aEnemies[Id];
			const bool AutoEnemy = !Trusted && Settings.m_TargetAll && !Settings.m_aTargets[Id] && !Settings.m_aBots[Id] && Id != Settings.m_Main;
			// Local teammates stay allies even with All Target. Guard zone
			// may rescue them during travel instead of abandoning them in ice.
			const bool Rescue = (Settings.m_TeamRescue && Trusted) || (Settings.m_Rescue && !ExplicitEnemy && !AutoEnemy &&
				(Trusted || (!Settings.m_Guard && (Settings.m_RescueAll ? !Settings.m_aRescue[Id] : Settings.m_aRescue[Id]))));
			// Do not reel a travelling teammate back through the curtain.
			// Let its proven flight finish; assist from its bank or once stalled.
			const bool AheadOnRoute = Rescue && Frozen && Hold.m_Point && distance(*Hold.m_Point, pTarget->m_Pos) + 16.f < distance(*Hold.m_Point, Pos);
			const bool FinishingCrossing = AheadOnRoute && ((dot(*Hold.m_Point - pTarget->m_Pos, pTarget->Core()->m_Vel) > 0.f &&
				length_squared(pTarget->Core()->m_Vel) > 4.f) || (!AledPrediction::GuardFreeze(World, Id, 0) &&
				!AledPrediction::OnSameBank(World, ActorId, Pos, pTarget->m_Pos)));
			const bool AcrossStrip = Rescue && Frozen && Hold.m_Point && !AledPrediction::OnSameBank(World, ActorId, Pos, pTarget->m_Pos);
			if(Rescue && Frozen && !FinishingCrossing && !(Travelling && AcrossStrip))
			{
				const float Range = Settings.m_RescueRadius > 0 ? Settings.m_RescueRadius : 800.f;
				const bool NearPost = !Hold.m_Post || distance(pTarget->m_Pos, Hold.m_Post->m_Centre) <= Radius + 128.f;
				if(NearPost && Distance <= Range && Distance < RescueDistance)
				{
					RescueId = Id;
					RescueDistance = Distance;
				}
			}
			if(Travelling || (!ExplicitEnemy && !AutoEnemy))
				continue;
			if(Hold.m_Point)
			{
				// The outer half of a tee can be over the lip while its feet
				// still touch the platform. Count contact with the circle.
				const float Range = Radius + (Hold.m_Post ? CCharacterCore::PhysicalSize() * .5f : 0.f);
				if(length_squared(pTarget->m_Pos - *Hold.m_Point) > Range * Range ||
					pTarget->m_Pos.y > Hold.m_Point->y + (Hold.m_Post ? 36.f : 96.f))
					continue;
			}
			const bool Automatic = AutoEnemy && (Hold.m_Point || Settings.m_TargetDistance <= 0 || Distance < Settings.m_TargetDistance);
			if((!ExplicitEnemy && !Automatic) || AledPrediction::BlockProtected(Game, *pTarget))
				continue;
			Attack.m_aOpponents[Id] = !Frozen;
			if(Hold.m_Post && Settings.m_NumHelpers > 1 && !Frozen && Hold.m_Post->m_LeftFreeze != Hold.m_Post->m_RightFreeze)
			{
				// When the only freeze is across the platform, standing behind
				// the pulling tee pins it against the rest of the defenders.
				// Move the reserve past the opponent as it approaches.
				const int Side = Hold.m_Post->m_RightFreeze ? 1 : -1;
				const float Ahead = (Pos.x - pTarget->m_Pos.x) * Side;
				if(Ahead > 0 && Ahead < 144.f && std::abs(pTarget->m_Pos.y - Hold.m_Point->y) < 32.f &&
					(!Hold.m_YieldTo || Ahead < (Pos.x - *Hold.m_YieldTo) * Side))
					Hold.m_YieldTo = pTarget->m_Pos.x;
			}
			if(Hold.m_Post && ((Frozen && Distance > 63.f) || HelpersCovered(Game, Settings, *Hold.m_Post, *pActor, *pTarget)))
				continue;
			// Prefer a swing now, then a live tether. An obstacle is a detour,
			// not a reason to lose the only target on an upper platform.
			const bool InReach = Distance <= Settings.m_FireDistance && !pActor->GetReloadTimer() && !pActor->HammerHitDisabled();
			float Score = Distance + (Frozen ? 320.f : InReach ? -256.f : 0.f) - (pActor->Core()->HookedPlayer() == Id ? 96.f : 0.f);
			if(!Frozen && Id == Preferred)
				Score -= 48.f;
			if(Score >= BestScore && Settings.m_NumHelpers <= 1)
				continue;
			if(!InReach && World.Collision()->IntersectLine(Pos, pTarget->Core()->m_Pos, nullptr, nullptr))
				Score += 160.f;
			aCandidates[Count] = Id;
			aScores[Count++] = Score;
			if(Score < BestScore)
			{
				Attack.m_Id = Id;
				Attack.m_Task = EHelpersTask::ATTACK;
				BestScore = Score;
			}
		}
		if(RescueId >= 0)
			return {RescueId, EHelpersTask::RESCUE};
		// Stable order in the local slot list spreads the group without a
		// shared, order-dependent claim table. Keep a hit or a live tether.
		if(Count > 1 && Settings.m_NumHelpers > 1 && BestScore >= 0.f && pActor->Core()->HookedPlayer() < 0)
		{
			const int Pick = Settings.m_aRank[ActorId] % Count;
			if(aScores[Pick] <= BestScore + 176.f)
				Attack.m_Id = aCandidates[Pick];
		}
		if(Attack.m_Id >= 0)
		{
			Attack.m_Post = Hold.m_Post;
			return Attack;
		}
		if(Hold.m_Point)
			return Hold;
		const int Main = Settings.m_Main;
		if(Main >= 0 && Main < MAX_CLIENTS && Main != ActorId && Game.m_aClients[Main].m_Active)
			if(CCharacter *pMain = World.GetCharacterById(Main))
				if(distance(Pos, pMain->Core()->m_Pos) <= Settings.m_MainDistance)
					return {Main, EHelpersTask::ESCORT};
		return {};
	}

	bool HelpersEscortStanding(CGameClient &Game, int ActorId, const CHelpersTarget &Target, const CHelpersSettings &Settings)
	{
		if(Target.m_Task != EHelpersTask::ESCORT)
			return false;
		const CCharacter *pActor = Game.m_PredictedWorld.GetCharacterById(ActorId);
		const CCharacter *pMain = Game.m_PredictedWorld.GetCharacterById(Target.m_Id);
		return pActor && pMain && distance(pActor->Core()->m_Pos, pMain->Core()->m_Pos) <= Settings.m_MainStandDistance;
	}

	// Keep the left-to-right order on landing. Sorting by connection number
	// instead can make tees fight through each other and stack at the lip.
	vec2 HelpersHoldPosition(const CGameWorld &World, int Actor, vec2 Centre, const CHelpersSettings &Settings, const HelpersZone::CPlatform *pPost)
	{
		constexpr float Gap = 42.f;
		const auto *pMap = World.Collision();
		const auto *pSelf = World.GetCharacterById(Actor);
		const int Limit = std::min(6, (Settings.m_ZoneRadius * 32 - 16) / (int)Gap);
		const auto Capacity = [&](int Side) {
			vec2 Prev = Centre;
			int Count = 0;
			while(Count < Limit)
			{
				const vec2 Next = Prev + vec2(Side * Gap, 0);
				if(Next.x < 16 || Next.x >= pMap->GetWidth() * 32 - 16 || !pMap->CheckPoint(Next + vec2(0, 18)) ||
					!pMap->CheckPoint(Next + vec2(-Side * Gap * .5f, 18)) || pMap->TestBox(Next, CCharacterCore::PhysicalSizeVec2()) ||
					!AledPrediction::OnSameBank(World, Actor, Prev, Next))
					break;
				Prev = Next;
				++Count;
			}
			return Count;
		};
		const int Left = pPost ? std::min(Limit, (int)((Centre.x - pPost->m_Left) / Gap)) : Capacity(-1);
		const int Right = pPost ? std::min(Limit, (int)((pPost->m_Right - Centre.x) / Gap)) : Capacity(1);
		int Rank = 0, Count = 1;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			if(Id == Actor || Settings.m_aRank[Id] < 0)
				continue;
			const auto *pAlly = World.GetCharacterById(Id);
			if(!pAlly || std::abs(pAlly->m_Pos.y - Centre.y) > 96.f ||
				std::abs(pAlly->m_Pos.x - Centre.x) > Gap * (Limit + 1))
				continue;
			Rank += pAlly->m_Pos.x < pSelf->m_Pos.x || (pAlly->m_Pos.x == pSelf->m_Pos.x && Id < Actor);
			++Count;
		}
		const int Span = std::min((pPost ? 2 : 1) * (Count - 1), Left + Right);
		const int Start = std::clamp(-Span / 2, -Left, Right - Span);
		const int Offset = Start + (Count > 1 ? round_to_int((float)Rank * Span / (Count - 1)) : 0);
		return Centre + vec2(Offset * Gap, 0);
	}

	CNetObj_PlayerInput HelpersDirectInput(CGameClient &Game, int Dummy, const CHelpersTarget &Target, const CHelpersSettings &Settings,
		const CNetObj_PlayerInput &Previous, AledPrediction::CZoneRuns &Runs)
	{
		using namespace AledPrediction;
		const int ActorId = Game.m_aLocalIds[Dummy];
		CNetObj_PlayerInput Input = HelpersReleaseInput(Previous);
		Runs.m_MaxFreezeDepth = Target.m_DeepTravel ? 12 : 3;
		auto &World = Game.m_PredictedWorld;
		auto *pActor = World.GetCharacterById(ActorId);
		auto *pTarget = World.GetCharacterById(Target.m_Id);
		if(!pActor || !World.Collision() || GuardFrozen(Game, *pActor))
			return Input;
		const auto *pPost = Target.m_Post ? &*Target.m_Post : nullptr;
		if(Target.m_Point)
		{
			const bool Spread = Target.m_Holding && Settings.m_NumHelpers > 1 && distance(pActor->m_Pos, *Target.m_Point) < 10.f * 32.f;
			vec2 Point = Spread ? HelpersHoldPosition(World, ActorId, *Target.m_Point, Settings, pPost) :
				HelpersZone::Waypoint(Game.m_BotNet, Game.m_BotNet.m_aDummies[Dummy], pActor->m_Pos, *Target.m_Point);
			const bool Yield = pPost && Target.m_YieldTo;
			if(Yield)
				Point.x = std::clamp(*Target.m_YieldTo + (pPost->m_RightFreeze ? -64.f : 64.f), pPost->m_Left, pPost->m_Right);
			const float Stand = Point == *Target.m_Point ? 10.f : 5.f;
			Input.m_TargetX = round_to_int(Point.x - pActor->m_Pos.x);
			Input.m_TargetY = round_to_int(Point.y - pActor->m_Pos.y);
			if(!Input.m_TargetX && !Input.m_TargetY)
				Input.m_TargetY = -1;
			if(pPost || !ZoneCrossing(World, *pActor, *Target.m_Point, Input, &Runs))
				GuardMovement(World, ActorId, -1, Stand, Input, false, &Point, Yield ? EBlockAction::CHANGE_SIDE : EBlockAction::CHASE, pPost);
			return Input;
		}
		if(!pTarget || pTarget == pActor || HelpersEscortStanding(Game, ActorId, Target, Settings))
		{
			// A released direction alone cannot stop a slide or an incoming hook.
			GuardMovement(World, ActorId, -1, 0.f, Input, false);
			return Input;
		}
		const vec2 Delta = pTarget->m_Pos - pActor->m_Pos;
		const float Dist = length(Delta);
		Input.m_TargetX = round_to_int(Delta.x);
		Input.m_TargetY = round_to_int(Delta.y);
		if(!Input.m_TargetX && !Input.m_TargetY)
			Input.m_TargetY = -1;
		if(Target.m_Task == EHelpersTask::ESCORT)
		{
			GuardMovement(World, ActorId, Target.m_Id, Settings.m_MainStandDistance, Input, false);
			return Input;
		}

		const bool Rescue = Target.m_Task == EHelpersTask::RESCUE;
		const float Reach = std::clamp((float)Settings.m_FireDistance, 0.f, 63.f);
		const bool Ready = Dist <= Reach && !pActor->GetReloadTimer() && !pActor->HammerHitDisabled() &&
			pActor->GetActiveWeapon() == WEAPON_HAMMER && (Rescue || Target.m_aOpponents[Target.m_Id]);
		// Keep a few clear approaches to each opponent. Tees further back
		// hold staggered distances instead of casting through the front row
		// or pushing it over the edge. Recompute from the same world for all
		// slots: no dependency on connection order or previous frame rate.
		if(!pPost && !Rescue && !Ready && Settings.m_NumHelpers >= 6 && Dist < 24.f * 32.f && pActor->Core()->HookedPlayer() < 0 &&
			!World.Collision()->IntersectLine(pActor->m_Pos, pTarget->m_Pos, nullptr, nullptr))
		{
			int Ahead = 0;
			for(int Id = 0; Id < MAX_CLIENTS && Ahead < 3; ++Id)
			{
				if(Id == ActorId || Settings.m_aRank[Id] < 0)
					continue;
				auto *pAlly = World.GetCharacterById(Id);
				if(!pAlly || (pAlly->Core()->HookedPlayer() >= 0 && pAlly->Core()->HookedPlayer() != Target.m_Id))
					continue;
				const vec2 Other = pTarget->m_Pos - pAlly->m_Pos;
				const float D2 = length_squared(Other);
				if(D2 > 380.f * 380.f || D2 > length_squared(Delta) || (D2 == length_squared(Delta) && Id > ActorId) || dot(Delta, Other) < 0 ||
					GuardFrozen(Game, *pAlly) || !HelpersCanInteract(*pAlly, *pTarget) ||
					World.Collision()->IntersectLine(pAlly->m_Pos, pTarget->m_Pos, nullptr, nullptr))
					continue;
				++Ahead;
			}
			if(Ahead >= 3)
			{
				const float Spacing = 104.f + 32.f * (Settings.m_aRank[ActorId] % 6);
				GuardMovement(World, ActorId, Target.m_Id, Spacing, Input, false, nullptr, EBlockAction::COVER);
				return Input;
			}
		}
		const bool Hammer = !pActor->HammerHitDisabled() && !pActor->GetWeaponGot(WEAPON_NINJA) &&
			(pActor->GetActiveWeapon() == WEAPON_HAMMER || pActor->GetWeaponGot(WEAPON_HAMMER) ||
				!Game.m_Snap.m_aCharacters[ActorId].m_HasExtendedData);
		if(Hammer)
			Input.m_WantedWeapon = WEAPON_HAMMER + 1;
		const bool OnStrip = Rescue && GuardFreeze(World, Target.m_Id, 0);
		const bool CanHook = Dist <= Settings.m_HookDistance && !pActor->Core()->m_HookHitDisabled && pActor->Core()->m_Tuning.m_PlayerHooking;
		const auto Action = Rescue ? EBlockAction::CHASE : BlockAction(Game, *pActor, *pTarget, Hammer, CanHook, pPost);
		// Shoot from the safe bank before committing to a freeze crossing.
		// Close-range hammer and the exit Aled retain priority.
		if(Settings.m_UseWeapons && Action != EBlockAction::RELEASE && Action != EBlockAction::WAIT_THAW && Dist > 80.f && !pActor->GetReloadTimer() &&
			(Rescue ? pActor->GetWeaponGot(WEAPON_LASER) : pActor->GetWeaponGot(WEAPON_SHOTGUN) || pActor->GetWeaponGot(WEAPON_GRENADE) ||
				(!World.m_WorldConfig.m_IsDDRace && (pActor->GetWeaponGot(WEAPON_GUN) || pActor->GetWeaponGot(WEAPON_LASER)))))
		{
			CNetObj_PlayerInput Ranged = Input;
			GuardMovement(World, ActorId, Target.m_Id, std::min(300.f, Dist), Ranged, false, nullptr, EBlockAction::COVER, pPost);
			if(RangedInput(Game, *pActor, *pTarget, Ranged, Rescue, Target.m_aOpponents))
				return Ranged;
		}
		if(!pPost && !Rescue && Settings.m_CrossFreeze && Dist > 96.f && Action != EBlockAction::PULL &&
			Action != EBlockAction::DRAG && Action != EBlockAction::WAIT_THAW && Action != EBlockAction::RELEASE &&
			ZoneCrossing(World, *pActor, pTarget->m_Pos, Input, &Runs))
			return Input;
		if(Action == EBlockAction::RELEASE)
		{
			if(pPost)
				GuardMovement(World, ActorId, -1, 10.f, Input, false, &pPost->m_Centre, EBlockAction::CHASE, pPost);
			else
				GuardMovement(World, ActorId, -1, 0.f, Input, false);
			return Input;
		}
		const bool PullClear = Action == EBlockAction::PULL || Action == EBlockAction::DRAG || (Rescue && (OnStrip || (CanHook && GuardNeedsRoom(World, ActorId, Target.m_Id))));
		const bool ChangeSide = Action == EBlockAction::CHANGE_SIDE;
		if(CanHook && (PullClear || (Action == EBlockAction::CHASE && Dist > Reach)))
			Input.m_Hook = AimPlayerHook(World, *pActor, *pTarget, Input);
		float Stand = std::clamp(std::sqrt(std::max(0.f, Reach * Reach - Delta.y * Delta.y)) - 6.f, 3.f, 36.f);
		Stand = std::min(Stand, (float)Settings.m_StandDistance);
		if(Action == EBlockAction::WAIT_THAW)
		{
			Stand = std::clamp(Reach - (Settings.m_Aggressive ? 12.f : 7.f), 25.f, 45.f);
			auto Precast = Input;
			Precast.m_Hook = 1;
			if(CanHook && AimPlayerHook(World, *pActor, *pTarget, Precast) && CanHookThaw(Game, *pActor, *pTarget, Dummy, Precast))
				Input = Precast;
		}
		if(PullClear && Input.m_Hook)
			Stand = std::min(215.f, (float)pActor->Core()->m_Tuning.m_HookLength * .8f);
		// While the reserve jumps over a dragged tee, keep the puller close
		// to the mark until a teammate can cover the middle again.
		const vec2 *pHold = nullptr;
		if(pPost && Action == EBlockAction::DRAG && Settings.m_NumHelpers > 1 &&
			(pActor->m_Pos.x - pPost->m_Centre.x) * (Delta.x < 0 ? 1 : -1) > 56.f)
		{
			bool Crossing = false, Covered = false;
			for(int Id = 0; Id < MAX_CLIENTS && !Covered; ++Id)
			{
				if(Id == ActorId || Settings.m_aRank[Id] < 0)
					continue;
				const auto *pAlly = World.GetCharacterById(Id);
				if(!pAlly)
					continue;
				const vec2 Offset = pAlly->m_Pos - pPost->m_Centre;
				Covered |= length_squared(Offset) <= 88.f * 88.f;
				Crossing |= std::abs(Offset.x) < 160.f && Offset.y < -32.f && Offset.y > -224.f;
			}
			if(Crossing && !Covered)
				pHold = &pPost->m_Centre;
		}
		GuardMovement(World, ActorId, Target.m_Id, Stand, Input, PullClear && !pHold, pHold, Action, pPost);

		if(!Hammer || !Ready || ChangeSide || Action == EBlockAction::WAIT_THAW || (!Rescue && (PullClear || Action == EBlockAction::PRESS)) || (Previous.m_Fire & 1) ||
			(Rescue && (pTarget->m_FreezeTime <= 1 || pTarget->Core()->m_DeepFrozen || pTarget->Core()->m_LiveFrozen)))
			return Input;
		// Keep an upward terrain cast intact. Check the actual hammer circle,
		// including nearby bystanders, before committing a new press edge.
		CNetObj_PlayerInput Swing = Input;
		Swing.m_Hook = 0;
		if(ClearSwing(World, *pActor, *pTarget, Swing, Target.m_aOpponents))
		{
			Swing.m_Fire = (Swing.m_Fire + 1) & HELPERS_COUNTER_MASK;
			if(Rescue ? RescueSwing(Game, *pActor, *pTarget, Swing) : !Input.m_Hook)
				Input = Swing;
		}
		return Input;
	}

	std::vector<CHelpersExternalInput> HelpersExternalInputs(CGameClient &Game, int ActorId, int RootTick, int MaxTicks)
	{
		std::array<int, MAX_CLIENTS> aSlots;
		aSlots.fill(-1);
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
			if(HelpersConnected(Game, Dummy))
				aSlots[Game.m_aLocalIds[Dummy]] = Dummy;
		std::vector<CHelpersExternalInput> vInputs;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pCharacter = Game.m_PredictedWorld.GetCharacterById(Id);
			if(Id == ActorId || !pCharacter)
				continue;
			if(aSlots[Id] >= 0)
			{
				// Other helper dummies change their inputs every tick. Treating
				// them as external dependencies invalidated every pending plan on
				// the next tick when many dummies were connected. The simulation
				// safely holds their latest input; only the active player's own
				// stream is a real external dependency.
				if(aSlots[Id] != g_Config.m_ClDummy)
					continue;
				// The completed root already consumed this absolute tick. Held
				// local inputs come from its connection's real input history.
				CNetObj_PlayerInput Input = pCharacter->GetLatestInput();
				if(const int *pInput = Game.Client()->GetInput(Game.m_PredictedWorld.GameTick(), aSlots[Id]))
					Input = *reinterpret_cast<const CNetObj_PlayerInput *>(pInput);
				vInputs.push_back({Id, Input, -1});
			}
			else if(g_Config.m_ClAntiPingPreInput)
			{
				// OnPredict only dispatches a remote input at its actual intended
				// tick. Otherwise the native character keeps its stored input; in
				// particular its direct-input history must not advance artificially.
				for(int64_t Tick = (int64_t)RootTick + 1;
					Tick <= (int64_t)RootTick + MaxTicks && Tick <= std::numeric_limits<int>::max(); ++Tick)
				{
					if(Tick < 0)
						continue;
					const auto &PreInput = Game.m_aClients[Id].m_aPreInputs[Tick % 200];
					if(PreInput.m_IntendedTick != Tick)
						continue;
					CNetObj_PlayerInput Input{};
					Input.m_Direction = PreInput.m_Direction;
					Input.m_TargetX = PreInput.m_TargetX;
					Input.m_TargetY = PreInput.m_TargetY;
					Input.m_Jump = PreInput.m_Jump;
					Input.m_Fire = PreInput.m_Fire;
					Input.m_Hook = PreInput.m_Hook;
					Input.m_WantedWeapon = PreInput.m_WantedWeapon;
					Input.m_NextWeapon = PreInput.m_NextWeapon;
					Input.m_PrevWeapon = PreInput.m_PrevWeapon;
					vInputs.push_back({Id, Input, (int)Tick});
				}
			}
		}
		return vInputs;
	}

	bool HelpersSameExternal(const std::vector<CHelpersExternalInput> &A, const std::vector<CHelpersExternalInput> &B, int CompletedTick)
	{
		size_t Left = 0;
		size_t Right = 0;
		for(;;)
		{
			while(Left < A.size() && A[Left].m_Tick >= 0 && A[Left].m_Tick <= CompletedTick)
				++Left;
			while(Right < B.size() && B[Right].m_Tick >= 0 && B[Right].m_Tick <= CompletedTick)
				++Right;
			if(Left == A.size() || Right == B.size())
				return Left == A.size() && Right == B.size();
			if(A[Left].m_ClientId != B[Right].m_ClientId || A[Left].m_Tick != B[Right].m_Tick ||
				!HelpersSameInput(A[Left].m_Input, B[Right].m_Input))
				return false;
			++Left;
			++Right;
		}
	}

	struct CHelpersContext
	{
		const CCollision *m_pCollision = nullptr;
		CGameWorld::SPredictionConfig m_PredictionConfig;
		std::vector<int> m_vValues;

		bool operator==(const CHelpersContext &) const = default;
	};

	CHelpersContext HelpersContext(CGameClient &Game)
	{
		CGameWorld &World = Game.m_PredictedWorld;
		const auto &Config = World.m_WorldConfig;
		CHelpersContext Context;
		Context.m_pCollision = World.Collision();
		Context.m_PredictionConfig = World.PredictionConfig();
		Context.m_vValues = {g_Config.m_ClDummy, World.m_LocalClientId, Game.PredictDummy(), g_Config.m_ClAntiPingPreInput,
			Config.m_IsDDRace, Config.m_IsVanilla, Config.m_IsFNG, Config.m_InfiniteAmmo,
			Config.m_PredictTiles, Config.m_PredictFreeze, Config.m_PredictWeapons, Config.m_PredictDDRace,
			Config.m_IsSolo, Config.m_UseTuneZones, Config.m_BugDDRaceInput, Config.m_NoWeakHookAndBounce,
			Config.m_PredictTeleports, Config.m_OldLaser, Config.m_KxAfNoDeathContact,
			World.m_Teams.m_NumDDRaceTeams, g_Config.m_SvOldTeleportHook, g_Config.m_SvOldTeleportWeapons};
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
			Context.m_vValues.push_back(HelpersConnected(Game, Dummy) ? Game.m_aLocalIds[Dummy] : -1);
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pCharacter = World.GetCharacterById(Id);
			Context.m_vValues.insert(Context.m_vValues.end(), {pCharacter != nullptr, World.m_Teams.Team(Id), World.m_Teams.GetSolo(Id)});
			if(pCharacter)
			{
				const CCharacterCore &Core = *pCharacter->Core();
				Context.m_vValues.insert(Context.m_vValues.end(), {pCharacter->m_IsLocal, pCharacter->m_GameTeam,
											  Core.m_Solo, Core.m_Super, Core.m_Invincible, Core.m_CollisionDisabled, Core.m_HookHitDisabled,
											  Core.m_HammerHitDisabled, Core.m_Jumps, Core.m_EndlessHook, Core.m_EndlessJump});
			}
		}
		for(int Zone = 0; Zone < TuneZone::NUM; ++Zone)
		{
			const int *pTuning = World.TuningList()[Zone].NetworkArray();
			Context.m_vValues.insert(Context.m_vValues.end(), pTuning, pTuning + CTuningParams::Num());
		}
		return Context;
	}

	bool HelpersMatchesSample(const CHelpersSample &Sample, const CGameWorld &World, int ActorId, int TargetId)
	{
		return Sample.m_Actor.Matches(World, ActorId) && (TargetId < 0 || Sample.m_Target.Matches(World, TargetId));
	}
} // namespace

struct CHelpersController::CImpl
{
	struct CRoot
	{
		uint64_t m_Epoch = 0;
		int m_Dummy = -1;
		int m_Tick = -1;
		CHelpersSettings m_Settings;
		std::shared_ptr<const CHelpersContext> m_pContext;
		CHelpersRequest m_Request;
		CNetObj_PlayerInput m_RootInput{};
		std::atomic<bool> m_Cancel{false};
		// Only these mailbox/journal fields cross threads, under m_Mutex.
		std::vector<CNetObj_PlayerInput> m_vSentInputs;
		bool m_Queued = true;
		bool m_Done = false;
		bool m_HasOutput = false;
		bool m_Succeeded = false;
		CHelpersResult m_Output;
	};

	struct CSlot
	{
		std::shared_ptr<CRoot> m_pRoot;
		CHelpersResult m_Plan;
		bool m_HasPlan = false;
		bool m_RenderOwned = false;
		bool m_OwnedInput = false;
		bool m_ReleasePending = false;
		int m_ActorId = -1;
		int m_LastSentTick = -1;
		int m_LastSentActorId = -1;
		CNetObj_PlayerInput m_LastSentInput{};
		std::vector<std::pair<int, CNetObj_PlayerInput>> m_vSentHistory;
		int m_ObservedTick = -1;
		CHelpersSample m_Observed;
		int m_ProgressTick = -1;
		int m_ProgressTarget = -1;
		vec2 m_ProgressPos{};
		int m_ChaseId = -1;
		std::optional<vec2> m_HeldPoint;
		HelpersZone::CFallTracker m_Fall;
	};

	std::mutex m_Mutex;
	std::condition_variable m_Condition;
	std::thread m_Worker;
	bool m_Stopping = true;
	int m_NextSlot = 0;
	int m_QueueStart = 0;
	int m_LastQueuedTick = -1;
	int m_LastCombatQueuedTick = -1;
	HelpersZone::CZone m_Zone;
	AledPrediction::CZoneRuns m_ZoneRuns;
	int m_DbgEligible = 0, m_DbgQueued = 0, m_DbgApplied = 0, m_DbgRelease = 0, m_DbgFallback = 0, m_DbgSearches = 0, m_DbgSearchOk = 0;
	int64_t m_DbgSearchUs = 0, m_DbgLastLog = 0;
	int m_DbgNoConn = 0, m_DbgNotList = 0, m_DbgOther = 0, m_DbgInactive = 0, m_DbgNoChar = 0, m_DbgDisabled = 0;
	uint64_t m_NextEpoch = 0;
	std::array<CSlot, MAX_DUMMIES> m_aSlots;
	std::shared_ptr<const CHelpersContext> m_pContext;

	void Invalidate(CSlot &Slot)
	{
		if(Slot.m_pRoot)
			Slot.m_pRoot->m_Cancel.store(true, std::memory_order_relaxed);
		Slot.m_pRoot.reset();
		Slot.m_Plan = {};
		Slot.m_HasPlan = false;
		Slot.m_ObservedTick = -1;
		// LastSent survives a root change: one absolute tick has one input.
	}

	void ClearVisual(CBotNet &Bot, int Dummy)
	{
		CSlot &Slot = m_aSlots[Dummy];
		if(Slot.m_RenderOwned && !Bot.m_aDummies[Dummy].m_PathfinderGoActive)
			Bot.m_aDummies[Dummy].m_HelpersPlan.Reset();
		Slot.m_RenderOwned = false;
	}

	void RecordSent(CSlot &Slot, int ActorId, int Tick, const CNetObj_PlayerInput &Input)
	{
		if(!Slot.m_vSentHistory.empty() && Slot.m_vSentHistory.back().first == Tick && Slot.m_LastSentActorId == ActorId)
			Slot.m_vSentHistory.back().second = Input;
		else
		{
			if(Slot.m_LastSentActorId != ActorId || (!Slot.m_vSentHistory.empty() &&
									(int64_t)Slot.m_vSentHistory.back().first + 1 != Tick))
				Slot.m_vSentHistory.clear();
			if(Slot.m_vSentHistory.size() == 32)
				Slot.m_vSentHistory.erase(Slot.m_vSentHistory.begin());
			Slot.m_vSentHistory.emplace_back(Tick, Input);
		}
		Slot.m_LastSentTick = Tick;
		Slot.m_LastSentActorId = ActorId;
		Slot.m_LastSentInput = Input;
	}

	bool SeedRequiredPrefix(const CSlot &Slot, CRoot &Root)
	{
		if(Slot.m_LastSentActorId != Root.m_Request.m_ActorId)
			return true;
		for(const auto &[Tick, Input] : Slot.m_vSentHistory)
		{
			if(Tick <= Root.m_Tick)
				continue;
			if((int64_t)Tick != (int64_t)Root.m_Tick + (int64_t)Root.m_vSentInputs.size() + 1)
				return false;
			Root.m_vSentInputs.push_back(Input);
		}
		return Slot.m_LastSentTick <= Root.m_Tick ||
		       (int64_t)Slot.m_LastSentTick == (int64_t)Root.m_Tick + (int64_t)Root.m_vSentInputs.size();
	}

	void PublishVisual(CBotNet &Bot, int Dummy, int Tick)
	{
		CSlot &Slot = m_aSlots[Dummy];
		if(!Slot.m_HasPlan)
		{
			ClearVisual(Bot, Dummy);
			return;
		}
		CHelpersPlan &Cache = Bot.m_aDummies[Dummy].m_HelpersPlan;
		Cache.vPath = Slot.m_Plan.m_vPath;
		Cache.NumTicks = (int)Slot.m_Plan.m_vInputs.size();
		Cache.CurrentTick = (int)std::clamp<int64_t>((int64_t)Tick - Slot.m_Plan.m_RootTick, 0, Cache.NumTicks);
		Cache.ComputeTick = Slot.m_Plan.m_RootTick;
		Slot.m_RenderOwned = true;
	}

	void Worker()
	{
		std::unique_lock<std::mutex> Lock(m_Mutex);
		while(!m_Stopping)
		{
			std::shared_ptr<CRoot> pRoot;
			for(int Offset = 0; Offset < MAX_DUMMIES; ++Offset)
			{
				const int Dummy = (m_NextSlot + Offset) % MAX_DUMMIES;
				const auto &pCandidate = m_aSlots[Dummy].m_pRoot;
				if(pCandidate && pCandidate->m_Queued && !pCandidate->m_Cancel.load(std::memory_order_relaxed))
				{
					pRoot = pCandidate;
					pRoot->m_Queued = false;
					m_NextSlot = (Dummy + 1) % MAX_DUMMIES;
					break;
				}
			}
			if(!pRoot)
			{
				m_Condition.wait(Lock);
				continue;
			}
			Lock.unlock();
			CHelpersResult Result;
			const int64_t DbgStart = time_get();
			const bool Succeeded = PfRunHelpersSearch(pRoot->m_Request, pRoot->m_Cancel, Result);
			Lock.lock();
			m_DbgSearches++;
			m_DbgSearchOk += Succeeded ? 1 : 0;
			m_DbgSearchUs += time_get() - DbgStart;
			if(!m_Stopping && !pRoot->m_Cancel.load(std::memory_order_relaxed) &&
				m_aSlots[pRoot->m_Dummy].m_pRoot == pRoot)
			{
				pRoot->m_Done = true;
				pRoot->m_Succeeded = Succeeded;
				pRoot->m_Output = std::move(Result);
				pRoot->m_HasOutput = true;
				m_Condition.notify_all();
			}
		}
	}

	void Stop()
	{
		{
			std::lock_guard<std::mutex> Lock(m_Mutex);
			if(m_Stopping && !m_Worker.joinable())
				return;
			m_Stopping = true;
			for(CSlot &Slot : m_aSlots)
				if(Slot.m_pRoot)
					Slot.m_pRoot->m_Cancel.store(true, std::memory_order_relaxed);
		}
		m_Condition.notify_all();
		if(m_Worker.joinable())
			m_Worker.join();
		// No request, prefix callback or private world is alive on the worker.
		std::lock_guard<std::mutex> Lock(m_Mutex);
		for(CSlot &Slot : m_aSlots)
		{
			Invalidate(Slot);
			Slot.m_ReleasePending = Slot.m_ReleasePending || Slot.m_OwnedInput;
			Slot.m_OwnedInput = false;
		}
		m_pContext.reset();
		m_LastCombatQueuedTick = -1;
	}

	void Start()
	{
		if(m_Worker.joinable())
			return;
		m_Stopping = false;
		m_Worker = std::thread(&CImpl::Worker, this);
	}

	bool Consume(CSlot &Slot)
	{
		const auto &pRoot = Slot.m_pRoot;
		if(!pRoot || !pRoot->m_HasOutput)
			return true;
		pRoot->m_HasOutput = false;
		const CHelpersResult &Result = pRoot->m_Output;
		bool Valid = pRoot->m_Succeeded && !pRoot->m_Cancel.load(std::memory_order_relaxed) &&
			     Result.m_RootTick == pRoot->m_Tick && !Result.m_vInputs.empty() &&
			     Result.m_vSamples.size() == Result.m_vInputs.size() + 1 &&
			     Result.m_vPath.size() == Result.m_vSamples.size() &&
			     Result.m_vInputs.size() <= (size_t)pRoot->m_Request.m_MaxTicks &&
			     Result.m_vInputs.size() >= pRoot->m_vSentInputs.size();
		if(Valid)
			for(size_t I = 0; I < pRoot->m_vSentInputs.size(); ++I)
				if(!HelpersSameInput(pRoot->m_vSentInputs[I], Result.m_vInputs[I]))
				{
					Valid = false;
					break;
				}
		if(!Valid)
		{
			Invalidate(Slot);
			return false;
		}
		Slot.m_Plan = std::move(pRoot->m_Output);
		Slot.m_HasPlan = true;
		return true;
	}

	void Retire(CBotNet &Bot, CGameClient &Game, int Dummy)
	{
		CSlot &Slot = m_aSlots[Dummy];
		Slot.m_ChaseId = -1;
		Slot.m_HeldPoint.reset();
		// Bodyguard owns input in Target mode, but a selected helper still
		// has a confirmed height and can fall during a Bodyguard chase.
		if(!AledPrediction::GuardSlot(Game, Dummy) || !HelpersEligible(Bot, Game, Dummy, true))
			Slot.m_Fall = {};
		Slot.m_ProgressTick = -1;
		Invalidate(Slot);
		ClearVisual(Bot, Dummy);
		Slot.m_ReleasePending = Slot.m_ReleasePending || Slot.m_OwnedInput;
		Slot.m_OwnedInput = false;
		if(!HelpersConnected(Game, Dummy) || HelpersOtherOwner(Bot, Game, Dummy))
		{
			// The next owner supplies its own counters and input. Do not inject
			// a Helpers release into TAS, a macro, or the active player's tick.
			Slot.m_ReleasePending = false;
			Slot.m_LastSentTick = -1;
			Slot.m_vSentHistory.clear();
		}
	}

	bool CombatSearch(const CGameWorld &World, const CSlot &Slot, const CHelpersTarget &Target)
	{
		const auto *pActor = World.GetCharacterById(Slot.m_ActorId);
		const auto *pTarget = World.GetCharacterById(Target.m_Id);
		// Plan ordinary, same-bank fights regularly, not only after getting
		// stuck. Proven freeze crossings, posts and climbs keep their existing
		// dedicated controllers instead of being replaced by a short rollout.
		return HelpersZone::Aggressive && Target.m_Task == EHelpersTask::ATTACK && !Target.m_Post && pActor && pTarget &&
			!pActor->m_FreezeTime && !pTarget->m_FreezeTime && distance(pActor->m_Pos, pTarget->m_Pos) <= 512.f &&
			!World.Collision()->IntersectLine(pActor->m_Pos, pTarget->m_Pos, nullptr, nullptr) &&
			AledPrediction::OnSameBank(World, Slot.m_ActorId, pActor->m_Pos, pTarget->m_Pos);
	}

	// The input thread retains the short verified fallback. Regular combat
	// rollouts run on the same isolated worker as longer routes, never here.
	bool NeedsSearch(CSlot &Slot, CGameWorld &World, const CHelpersTarget &Target)
	{
		const auto *pActor = World.GetCharacterById(Slot.m_ActorId);
		const auto *pTarget = World.GetCharacterById(Target.m_Id);
		const bool Combat = CombatSearch(World, Slot, Target);
		if(!pActor || !pTarget || Target.m_Post || (!Combat && pActor->Core()->HookedPlayer() == Target.m_Id))
		{
			Slot.m_ProgressTick = -1;
			return false;
		}
		const int Tick = World.GameTick();
		if(Slot.m_ProgressTick < 0 || Tick < Slot.m_ProgressTick || Slot.m_ProgressTarget != Target.m_Id ||
			length_squared(pActor->m_Pos - Slot.m_ProgressPos) >= 24.f * 24.f)
		{
			Slot.m_ProgressTick = Tick;
			Slot.m_ProgressTarget = Target.m_Id;
			Slot.m_ProgressPos = pActor->m_Pos;
		}
		const float Dist = distance(pActor->m_Pos, pTarget->m_Pos);
		return Combat || Dist > 24.f * 32.f || (Dist > 64.f && Tick - Slot.m_ProgressTick >= std::max(12, World.GameTickSpeed() / 3));
	}

	void Queue(CGameClient &Game, int Dummy, const CHelpersSettings &Settings, const CHelpersTarget &Target)
	{
		CSlot &Slot = m_aSlots[Dummy];
		auto pWorld = std::make_shared<CGameWorld>();
		if(!pWorld->CopyWorldForSimulation(Game.m_PredictedWorld))
			return;
		auto pRoot = std::make_shared<CRoot>();
		pRoot->m_Epoch = ++m_NextEpoch;
		pRoot->m_Dummy = Dummy;
		pRoot->m_Tick = pWorld->GameTick();
		pRoot->m_Settings = Settings;
		pRoot->m_pContext = m_pContext;
		CHelpersRequest &Request = pRoot->m_Request;
		Request.m_pWorld = std::move(pWorld);
		Request.m_ActorId = Game.m_aLocalIds[Dummy];
		Request.m_TargetId = Target.m_Id;
		Request.m_Task = Target.m_Task;
		Request.m_Effort = 1;
		const bool Combat = CombatSearch(Game.m_PredictedWorld, Slot, Target);
		Request.m_BudgetMs = Combat ? (Settings.m_NumHelpers >= 6 ? 2 : 6) : (Settings.m_NumHelpers >= 6 ? 3 : 12);
		Request.m_MaxExpansions = Combat ? 320 : 1024;
		Request.m_MaxTicks = Combat ? 48 : 120;
		Request.m_MapCrc = Game.Map() && Game.Map()->IsLoaded() ? Game.Map()->Crc() : 0;
		Request.m_FireDistance = (float)Settings.m_FireDistance;
		Request.m_HookDistance = (float)Settings.m_HookDistance;
		Request.m_StandDistance = (float)(Target.m_Task == EHelpersTask::ESCORT ? Settings.m_MainStandDistance : Settings.m_StandDistance);
		Request.m_vExternalInputs = HelpersExternalInputs(Game, Request.m_ActorId, pRoot->m_Tick, Request.m_MaxTicks);
		CCharacter *pActor = Request.m_pWorld->GetCharacterById(Request.m_ActorId);
		if(!pActor)
			return;
		pRoot->m_RootInput = pActor->GetLatestInput();
		if(const int *pInput = Game.Client()->GetInput(pRoot->m_Tick, Dummy))
		{
			const auto &Input = *reinterpret_cast<const CNetObj_PlayerInput *>(pInput);
			// With dummy prediction disabled or different connection clocks,
			// the common world may not have consumed this connection's input.
			// Keep the native root intact and wait for an aligned prediction.
			if(!HelpersSameCounters(Input, pRoot->m_RootInput))
				return;
			pRoot->m_RootInput = Input;
		}
		// An input callback can precede OnPrediction for the same frame. Its
		// already emitted future tick belongs to this new root's prefix too.
		if(!SeedRequiredPrefix(Slot, *pRoot))
			return;
		const uint64_t Epoch = pRoot->m_Epoch;
		const std::weak_ptr<CRoot> WeakRoot = pRoot;
		Request.m_GetRequiredPrefix = [this, WeakRoot, Epoch](std::vector<CNetObj_PlayerInput> &vInputs) {
			std::lock_guard<std::mutex> Lock(m_Mutex);
			const auto pLocked = WeakRoot.lock();
			if(m_Stopping || !pLocked || pLocked->m_Epoch != Epoch ||
				pLocked->m_Cancel.load(std::memory_order_relaxed) || m_aSlots[pLocked->m_Dummy].m_pRoot != pLocked)
				return false;
			vInputs = pLocked->m_vSentInputs;
			return true;
		};
		Slot.m_pRoot = std::move(pRoot);
		Slot.m_ActorId = Request.m_ActorId;
		Slot.m_ObservedTick = Game.m_PredictedWorld.GameTick();
		Slot.m_Observed = {CHelpersCharacterState::Capture(Game.m_PredictedWorld, Request.m_ActorId),
			CHelpersCharacterState::Capture(Game.m_PredictedWorld, Request.m_TargetId)};
		Start();
		m_Condition.notify_one();
	}

	void Update(CBotNet &Bot, CGameClient &Game, bool PredictionCompleted)
	{
		if(!HelpersOnline(Game) || HelpersTasOwnsInput(Game) || !g_Config.m_KxHelpers)
		{
			Stop();
			std::lock_guard<std::mutex> Lock(m_Mutex);
			for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
				Retire(Bot, Game, Dummy);
			return;
		}
		if(!Game.m_Snap.m_pLocalInfo || !Game.m_PredictedWorld.Collision() || !Game.m_PredictedWorld.TuningList())
			return;
		const CHelpersSettings Settings = HelpersSettings(Bot, Game);
		bool ContextChecked = false;
		std::lock_guard<std::mutex> Lock(m_Mutex);
		const int Tick = Game.m_PredictedWorld.GameTick();
		// The worker is serial. Copy at most one new world per prediction tick,
		// rotating priority so large groups never queue a frame of stale roots.
		const int Start = m_QueueStart;
		for(int Offset = 0; Offset < MAX_DUMMIES; ++Offset)
		{
			const int Dummy = (Start + Offset) % MAX_DUMMIES;
			CSlot &Slot = m_aSlots[Dummy];
			if(!HelpersEligible(Bot, Game, Dummy))
			{
				if(!g_Config.m_KxHelpers) m_DbgDisabled++;
				else if(!HelpersConnected(Game, Dummy)) m_DbgNoConn++;
				else if(!Bot.IsHelpersDummy(Dummy)) m_DbgNotList++;
				else if(HelpersOtherOwner(Bot, Game, Dummy)) m_DbgOther++;
				else { int A = Game.m_aLocalIds[Dummy]; if(A < 0 || A >= MAX_CLIENTS || !Game.m_aClients[A].m_Active) m_DbgInactive++; else m_DbgNoChar++; }
				Retire(Bot, Game, Dummy);
				continue;
			}
			const int ActorId = Game.m_aLocalIds[Dummy];
			if(Slot.m_ActorId != ActorId)
			{
				Invalidate(Slot);
				Slot.m_LastSentTick = -1;
				Slot.m_vSentHistory.clear();
				Slot.m_ProgressTick = -1;
				Slot.m_OwnedInput = false;
				Slot.m_ReleasePending = false;
				Slot.m_ActorId = ActorId;
				Slot.m_HeldPoint.reset();
			}
			// Accept a completed mailbox before testing whether a fresh root
			// is needed. Advancing prediction alone never cancels a pending job.
			Consume(Slot);
			if(Slot.m_pRoot && Slot.m_pRoot->m_Settings != Settings)
				Invalidate(Slot);
			if(!PredictionCompleted)
			{
				PublishVisual(Bot, Dummy, Tick);
				continue;
			}
			m_DbgEligible++;
			const CHelpersTarget Target = HelpersSelectTarget(Game, ActorId, Settings, m_Zone, Slot.m_HeldPoint, Slot.m_ChaseId);
			if(!NeedsSearch(Slot, Game.m_PredictedWorld, Target) || HelpersEscortStanding(Game, ActorId, Target, Settings))
			{
				Invalidate(Slot);
				ClearVisual(Bot, Dummy);
				continue;
			}
			if(!Slot.m_pRoot && m_LastQueuedTick == Tick)
			{
				ClearVisual(Bot, Dummy);
				continue;
			}
			const bool Combat = CombatSearch(Game.m_PredictedWorld, Slot, Target);
			if(!ContextChecked)
			{
				auto Context = HelpersContext(Game);
				if(!m_pContext || *m_pContext != Context)
					m_pContext = std::make_shared<CHelpersContext>(std::move(Context));
				ContextChecked = true;
			}
			if(Slot.m_pRoot)
			{
				const auto &Root = *Slot.m_pRoot;
				const int64_t Depth = (int64_t)Tick - Root.m_Tick;
				bool Invalid = Root.m_pContext != m_pContext || Root.m_Request.m_TargetId != Target.m_Id ||
					       Root.m_Request.m_Task != Target.m_Task || Depth < 0 ||
					       Depth >= std::max(1, Game.m_PredictedWorld.GameTickSpeed() / 5) ||
					       Depth > (int64_t)Root.m_vSentInputs.size() || Tick < Slot.m_ObservedTick ||
					       !HelpersSameExternal(Root.m_Request.m_vExternalInputs,
						       HelpersExternalInputs(Game, ActorId, Root.m_Tick, Root.m_Request.m_MaxTicks), Tick);
				if(!Invalid && Slot.m_ObservedTick == Tick)
					Invalid = !HelpersMatchesSample(Slot.m_Observed, Game.m_PredictedWorld, ActorId, Target.m_Id);
				if(!Invalid && Slot.m_HasPlan)
					Invalid = Depth >= (int64_t)Slot.m_Plan.m_vSamples.size() ||
						  !HelpersMatchesSample(Slot.m_Plan.m_vSamples[(size_t)Depth], Game.m_PredictedWorld, ActorId, Target.m_Id) ||
						  (size_t)Depth >= Slot.m_Plan.m_vInputs.size();
				if(Invalid)
					Invalidate(Slot);
			}
			if(!Slot.m_pRoot)
			{
				// Check after invalidating a stale root too: a changed opponent
				// must not bypass the shared 25 Hz combat-copy budget.
				if(Combat && m_LastCombatQueuedTick >= 0 && Tick >= m_LastCombatQueuedTick && Tick - m_LastCombatQueuedTick < 2)
				{
					ClearVisual(Bot, Dummy);
					continue;
				}
				if(m_LastQueuedTick != Tick)
				{
					m_LastQueuedTick = Tick;
					m_QueueStart = (Dummy + 1) % MAX_DUMMIES;
					m_DbgQueued++;
					Queue(Game, Dummy, Settings, Target);
					if(Combat && Slot.m_pRoot)
						m_LastCombatQueuedTick = Tick;
				}
			}
			else
			{
				Slot.m_ObservedTick = Tick;
				Slot.m_Observed = {CHelpersCharacterState::Capture(Game.m_PredictedWorld, ActorId),
					CHelpersCharacterState::Capture(Game.m_PredictedWorld, Target.m_Id)};
			}
			PublishVisual(Bot, Dummy, Tick);
		}
		if(time_get() - m_DbgLastLog > time_freq())
		{
			m_DbgLastLog = time_get();
			{
				int ConnCount = 0, LocalCount = 0; char aIds[256]; aIds[0] = 0;
				for(int D = 1; D < MAX_DUMMIES; D++)
				{
					if(ClientConnectedDummy(Game, D)) ConnCount++;
					if(Game.m_aLocalIds[D] >= 0) { LocalCount++; char aB[24]; str_format(aB, sizeof(aB), "%d:%d,", D, Game.m_aLocalIds[D]); str_append(aIds, aB, sizeof(aIds)); }
				}
				dbg_msg("helpersdbg", "elig=%d queued=%d applied=%d fallback=%d release=%d searches=%d ok=%d avg_ms=%d | off=%d noconn=%d notlist=%d other=%d inactive=%d nochar=%d | conn=%d locals=%d [%s]", m_DbgEligible, m_DbgQueued, m_DbgApplied, m_DbgFallback, m_DbgRelease, m_DbgSearches, m_DbgSearchOk, m_DbgSearches ? (int)(m_DbgSearchUs / m_DbgSearches / 1000000) : 0, m_DbgDisabled, m_DbgNoConn, m_DbgNotList, m_DbgOther, m_DbgInactive, m_DbgNoChar, ConnCount, LocalCount, aIds);
			}
			m_DbgEligible = m_DbgQueued = m_DbgApplied = m_DbgFallback = m_DbgRelease = m_DbgSearches = m_DbgSearchOk = 0;
			m_DbgDisabled = m_DbgNoConn = m_DbgNotList = m_DbgOther = m_DbgInactive = m_DbgNoChar = 0;
			m_DbgSearchUs = 0;
		}
	}

	CNetObj_PlayerInput PreviousInput(CGameClient &Game, const CSlot &Slot, int Dummy, int Tick, const CNetObj_PlayerInput &Fallback)
	{
		if(Tick > std::numeric_limits<int>::min())
			if(const int *pInput = Game.Client()->GetInput(Tick - 1, Dummy))
				return *reinterpret_cast<const CNetObj_PlayerInput *>(pInput);
		if(Slot.m_LastSentActorId == Game.m_aLocalIds[Dummy] && (int64_t)Slot.m_LastSentTick + 1 == Tick)
			return Slot.m_LastSentInput;
		if(CCharacter *pActor = Game.m_PredictedWorld.GetCharacterById(Game.m_aLocalIds[Dummy]))
			return pActor->GetLatestInput();
		return Fallback;
	}

	bool ApplyInput(CBotNet &Bot, CGameClient &Game, int Dummy, CNetObj_PlayerInput &Input)
	{
		if(Dummy < 0 || Dummy >= MAX_DUMMIES || !HelpersOnline(Game))
			return false;
		std::lock_guard<std::mutex> Lock(m_Mutex);
		CSlot &Slot = m_aSlots[Dummy];
		if(!HelpersConnected(Game, Dummy) || HelpersOtherOwner(Bot, Game, Dummy))
		{
			Retire(Bot, Game, Dummy);
			return false;
		}
		const int ActorId = Game.m_aLocalIds[Dummy];
		const int Tick = Game.Client()->PredGameTick(Dummy);
		const bool Eligible = HelpersEligible(Bot, Game, Dummy);
		if(!Eligible)
			Retire(Bot, Game, Dummy);
		// An eligibility change cannot rewrite an already sent input. Keep a
		// pending release for the next tick, after honoring other input owners.
		if(Slot.m_LastSentTick == Tick && Slot.m_LastSentActorId == ActorId)
		{
			Input = Slot.m_LastSentInput;
			return true;
		}
		if(!Eligible)
		{
			if(!Slot.m_ReleasePending)
				return false;
			Input = HelpersReleaseInput(PreviousInput(Game, Slot, Dummy, Tick, Input));
			m_DbgRelease++;
			RecordSent(Slot, ActorId, Tick, Input);
			Slot.m_ReleasePending = false;
			return true;
		}
		const CNetObj_PlayerInput Previous = PreviousInput(Game, Slot, Dummy, Tick, Input);
		if((Slot.m_LastSentActorId >= 0 && Slot.m_LastSentActorId != ActorId) ||
			(Slot.m_LastSentTick >= 0 && (int64_t)Tick != (int64_t)Slot.m_LastSentTick + 1))
			Invalidate(Slot);
		if(Slot.m_ActorId != ActorId)
		{
			Slot.m_HeldPoint.reset();
			m_Zone.ResetActor(ActorId);
		}
		Slot.m_ActorId = ActorId;
		const CHelpersSettings Settings = HelpersSettings(Bot, Game);
		const CHelpersTarget Target = HelpersSelectTarget(Game, ActorId, Settings, m_Zone, Slot.m_HeldPoint, Slot.m_ChaseId);
		Slot.m_ChaseId = Target.m_Task == EHelpersTask::ATTACK ? Target.m_Id : -1;
		// MStand Dist is a stop condition, including for a previously planned
		// approach. Never keep following Main's velocity inside this radius.
		if(HelpersEscortStanding(Game, ActorId, Target, Settings))
		{
			Invalidate(Slot);
			ClearVisual(Bot, Dummy);
		}
		else
			Consume(Slot);
		bool UsePlan = false;
		if(Slot.m_pRoot)
		{
			const auto &Root = *Slot.m_pRoot;
			const int64_t Index = (int64_t)Tick - Root.m_Tick - 1;
			bool Invalid = Root.m_Request.m_ActorId != ActorId || Root.m_Settings != Settings ||
				       Root.m_Request.m_TargetId != Target.m_Id || Root.m_Request.m_Task != Target.m_Task ||
				       Root.m_Request.m_pWorld->PredictionConfig() != Game.m_PredictedWorld.PredictionConfig() ||
				       !HelpersSameExternal(Root.m_Request.m_vExternalInputs,
					       HelpersExternalInputs(Game, ActorId, Root.m_Tick, Root.m_Request.m_MaxTicks), Game.m_PredictedWorld.GameTick()) ||
				       (int64_t)Game.m_PredictedWorld.GameTick() != (int64_t)Tick - 1 ||
				       Index < 0 || Index != (int64_t)Root.m_vSentInputs.size() ||
				       Index >= std::max(1, Game.m_PredictedWorld.GameTickSpeed() / 5);
			if(!Invalid)
			{
				const CNetObj_PlayerInput &ExpectedPrevious = Index > 0 ? Root.m_vSentInputs[(size_t)Index - 1] :
											  Root.m_RootInput;
				Invalid = !HelpersSameCounters(Previous, ExpectedPrevious);
			}
			if(!Invalid && Slot.m_HasPlan)
			{
				Invalid = Index >= (int64_t)Slot.m_Plan.m_vInputs.size() ||
					  !HelpersMatchesSample(Slot.m_Plan.m_vSamples[(size_t)Index], Game.m_PredictedWorld,
						  ActorId, Root.m_Request.m_TargetId);
				UsePlan = !Invalid;
			}
			if(Invalid)
				Invalidate(Slot);
			else if(UsePlan)
				Input = Slot.m_Plan.m_vInputs[(size_t)Index];
		}
		// A native multi-tick maneuver may include a hammer press, but it must
		// still pass the current strike/collateral policy. Previously every
		// planned press was discarded, breaking hook/jump/hammer combinations.
		bool Recheck = false;
		if(UsePlan && !Slot.m_Plan.m_ReachedGoal && !(Input.m_Fire & 1) && !(Previous.m_Fire & 1) && Target.m_Task == EHelpersTask::ATTACK)
		{
			auto &World = Game.m_PredictedWorld;
			auto *pActor = World.GetCharacterById(ActorId);
			auto *pTarget = World.GetCharacterById(Target.m_Id);
			if(pActor && pTarget && !pActor->GetReloadTimer() && !pActor->HammerHitDisabled() &&
				pActor->GetActiveWeapon() == WEAPON_HAMMER && !pActor->GetWeaponGot(WEAPON_NINJA) &&
				!AledPrediction::GuardFrozen(Game, *pTarget) && distance(pActor->m_Pos, pTarget->m_Pos) <= std::min(63.f, (float)Settings.m_FireDistance))
			{
				// A partial approach is not a proven future throw. It must not
				// indefinitely suppress an available, live-verified hammer hit.
				// Retire the proposal and let the complete direct controller act;
				// never splice a new swing into an unverified movement prefix.
				// Fully proven maneuvers retain their timing, including a release
				// that deliberately lets the opponent pass over our head.
				const auto Action = AledPrediction::BlockAction(Game, *pActor, *pTarget, true, true);
				auto Checked = Input;
				Recheck = (Action == AledPrediction::EBlockAction::PUSH || Action == AledPrediction::EBlockAction::CHASE) &&
					AledPrediction::ClearSwing(World, *pActor, *pTarget, Checked, Target.m_aOpponents);
			}
		}
		if(UsePlan && (Input.m_Fire & 1))
		{
			auto &World = Game.m_PredictedWorld;
			auto *pActor = World.GetCharacterById(ActorId);
			auto *pTarget = World.GetCharacterById(Target.m_Id);
			Recheck = Target.m_Task != EHelpersTask::ATTACK || !pActor || !pTarget || pActor->GetReloadTimer() ||
				pActor->GetActiveWeapon() != WEAPON_HAMMER || AledPrediction::GuardFrozen(Game, *pTarget);
			if(!Recheck)
			{
				const auto Action = AledPrediction::BlockAction(Game, *pActor, *pTarget, true, true);
				auto Checked = Input;
				Recheck = (Action != AledPrediction::EBlockAction::PUSH && Action != AledPrediction::EBlockAction::CHASE) ||
					!AledPrediction::ClearSwing(World, *pActor, *pTarget, Checked, Target.m_aOpponents);
				if(!Recheck)
					Recheck = (int64_t)Input.m_TargetX * Checked.m_TargetY != (int64_t)Input.m_TargetY * Checked.m_TargetX ||
						(int64_t)Input.m_TargetX * Checked.m_TargetX + (int64_t)Input.m_TargetY * Checked.m_TargetY <= 0;
			}
		}
		if(UsePlan && !Recheck && Input.m_Hook && Target.m_Task == EHelpersTask::ATTACK)
		{
			auto &World = Game.m_PredictedWorld;
			auto *pActor = World.GetCharacterById(ActorId);
			auto *pTarget = World.GetCharacterById(Target.m_Id);
			Recheck = !pActor || !pTarget || AledPrediction::GuardFrozen(Game, *pTarget);
			if(!Recheck)
			{
				const auto Action = AledPrediction::BlockAction(Game, *pActor, *pTarget, pActor->GetWeaponGot(WEAPON_HAMMER), true);
				CNetObj_PlayerInput Checked = Input;
				Recheck = (Action != AledPrediction::EBlockAction::CHASE && Action != AledPrediction::EBlockAction::PULL &&
					Action != AledPrediction::EBlockAction::DRAG && !(Action == AledPrediction::EBlockAction::PUSH && (Input.m_Fire & 1))) ||
					!AledPrediction::AimPlayerHook(World, *pActor, *pTarget, Checked);
				if(!Recheck)
				{
					const int64_t Cross = (int64_t)Input.m_TargetX * Checked.m_TargetY - (int64_t)Input.m_TargetY * Checked.m_TargetX;
					const int64_t Forward = (int64_t)Input.m_TargetX * Checked.m_TargetX + (int64_t)Input.m_TargetY * Checked.m_TargetY;
					Recheck = Cross != 0 || Forward <= 0;
				}
			}
		}
		if(Recheck)
		{
			Invalidate(Slot);
			UsePlan = false;
		}
		if(!UsePlan)
			Input = HelpersDirectInput(Game, Dummy, Target, Settings, Previous, m_ZoneRuns);
		AledPrediction::ProtectFrozen(Game, *Game.m_PredictedWorld.GetCharacterById(ActorId), Dummy,
			Target.m_Task == EHelpersTask::RESCUE ? Target.m_Id : -1, Input, Target.m_Task == EHelpersTask::ATTACK ? Target.m_Id : -1);
		if(Target.m_Task == EHelpersTask::ATTACK && ((Input.m_Fire & 1) || Input.m_Hook) && HelpersZone::Combat.Active(Game.m_PredictedWorld, ActorId))
		{
			auto *pActor = Game.m_PredictedWorld.GetCharacterById(ActorId);
			auto *pTarget = Game.m_PredictedWorld.GetCharacterById(Target.m_Id);
			if(pTarget && !AledPrediction::GuardFrozen(Game, *pTarget))
			{
				const auto Key = HelpersZone::CRouteMemory::Key(Game.Collision()->GetPureMapIndex(pActor->m_Pos), pTarget->m_Pos - pActor->m_Pos,
					pActor->IsGrounded(), pActor->Core()->m_Vel.y);
				HelpersZone::Combat.Record(ActorId, Game.m_PredictedWorld.GameTick(), Key, pActor->m_Pos, pTarget->m_Pos, HelpersZone::CRouteMemory::HOOK, Target.m_Id);
			}
		}
		// The same mutex protects publishing and appending the real input.
		// A provisional result cannot replace any command after it was sent.
		if(UsePlan)
			m_DbgApplied++;
		else
			m_DbgFallback++;
		if(Slot.m_pRoot)
			Slot.m_pRoot->m_vSentInputs.push_back(Input);
		Slot.m_OwnedInput = true;
		Slot.m_ReleasePending = false;
		RecordSent(Slot, ActorId, Tick, Input);
		PublishVisual(Bot, Dummy, Game.m_PredictedWorld.GameTick());
		return true;
	}
};

CHelpersController::CHelpersController() :
	m_pImpl(std::make_unique<CImpl>())
{
}

CHelpersController::~CHelpersController()
{
	Stop();
}

void CHelpersController::Stop()
{
	m_pImpl->Stop();
}

void CHelpersController::Update(CBotNet &Bot, CGameClient &Game)
{
	m_pImpl->Update(Bot, Game, false);
}

void CHelpersController::OnPrediction(CBotNet &Bot, CGameClient &Game)
{
	m_pImpl->Update(Bot, Game, true);
}

void CHelpersController::Status(CBotNet &Bot, CGameClient &Game, int Dummy)
{
	if(!in_range(Dummy, MAX_DUMMIES - 1))
		return;
	const int Actor = Game.m_aLocalIds[Dummy];
	auto *pActor = Game.m_PredictedWorld.GetCharacterById(Actor);
	const auto Point = pActor ? m_pImpl->m_Zone.Resolve(Game, Actor) : std::nullopt;
	char aLine[320];
	str_format(aLine, sizeof(aLine), "Helpers: slot=%d actor=%d zone=%s eligible=%d connected=%d pos=(%.0f,%.0f) goal=(%.0f,%.0f) target=%d frozen=%d%s",
		Dummy, Actor, HelpersZone::NAMES[HelpersZone::Mode], (int)HelpersEligible(Bot, Game, Dummy), (int)HelpersConnected(Game, Dummy),
		pActor ? pActor->m_Pos.x : -1.f, pActor ? pActor->m_Pos.y : -1.f, Point ? Point->x : -1.f, Point ? Point->y : -1.f,
		m_pImpl->m_aSlots[Dummy].m_ChaseId, pActor ? (int)AledPrediction::GuardFrozen(Game, *pActor) : 0,
		Dummy == g_Config.m_ClDummy && !HelpersZone::ActivePlayer ? " (manual: kx_helpers_active 1 to enable)" : "");
	Game.Echo(aLine);
}

void CHelpersController::ResetLife(CBotNet &Bot, int Dummy)
{
	if(Dummy < 0 || Dummy >= MAX_DUMMIES)
		return;
	std::lock_guard<std::mutex> Lock(m_pImpl->m_Mutex);
	auto &Slot = m_pImpl->m_aSlots[Dummy];
	m_pImpl->Invalidate(Slot);
	Slot.m_ChaseId = -1;
	Slot.m_HeldPoint.reset();
	Slot.m_Fall = {};
	Slot.m_ProgressTick = -1;
	if(in_range(Slot.m_ActorId, MAX_CLIENTS - 1))
	{
		m_pImpl->m_ZoneRuns.m_aRuns[Slot.m_ActorId] = {};
		m_pImpl->m_Zone.ResetActor(Slot.m_ActorId);
	}
	auto &State = Bot.m_aDummies[Dummy];
	State.m_FreezeKillSent = false;
	State.m_FreezeStartTick = 0;
	State.m_WasAlive = false;
	State.m_SpawnSideEndTick = 0;
	State.m_SpawnSideDir = 0;
}

bool CHelpersController::ShouldKillOnFall(CBotNet &Bot, CGameClient &Game, int Dummy, const CNetObj_Character *pSnap)
{
	if(Dummy <= 0 || Dummy >= MAX_DUMMIES)
		return false;
	auto &Slot = m_pImpl->m_aSlots[Dummy];
	const int Actor = Game.m_aLocalIds[Dummy];
	if(Dummy == g_Config.m_ClDummy || !HelpersZone::KillOnFall || !pSnap || !HelpersEligible(Bot, Game, Dummy, true) || Game.m_Snap.m_SpecInfo.m_Active)
	{
		Slot.m_Fall = {};
		return false;
	}
	const int Tick = Game.Client()->GameTick(Dummy);
	const int Speed = Game.m_PredictedWorld.GameTickSpeed();
	if(const auto Point = m_pImpl->m_Zone.Resolve(Game, Actor))
		return Slot.m_Fall.Update(Actor, -HelpersZone::Mode, Point->y, pSnap->m_Y, Tick, Speed);
	if(HelpersZone::Mode == HelpersZone::TARGET)
	{
		const bool Guard = AledPrediction::GuardSlot(Game, Dummy);
		int Chase = Guard ? AledPrediction::GuardTarget(Game, Dummy) : Slot.m_ActorId == Actor ? Slot.m_ChaseId : -1;
		// Falling can put the opponent outside the chase radius. Retain its
		// reference height only while the drop is confirmed by this slot.
		if(Chase < 0 && (!Guard || AledPrediction::GuardMode >= AledPrediction::LIST))
			Chase = Slot.m_Fall.FallingTarget(pSnap->m_Y);
		if(Chase >= 0 && Game.m_Snap.m_aCharacters[Chase].m_Active)
			return Slot.m_Fall.Update(Actor, Chase, Game.m_Snap.m_aCharacters[Chase].m_Cur.m_Y, pSnap->m_Y, Tick, Speed);
	}
	Slot.m_Fall = {};
	return false;
}

bool CHelpersController::ApplyInput(CBotNet &Bot, CGameClient &Game, int Dummy, CNetObj_PlayerInput &Input)
{
	return m_pImpl->ApplyInput(Bot, Game, Dummy, Input);
}
