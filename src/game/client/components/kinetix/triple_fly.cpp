#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>

#include <base/vmath.h>
#include <base/math.h>
#include <algorithm>
#include <stdlib.h>

static void TripleFlyReleaseHook(CGameClient *pGame, int Dummy)
{
        if(!pGame || Dummy < 0 || Dummy >= MAX_DUMMIES)
                return;
        CNetObj_PlayerInput *pDummy = &pGame->m_aDummyInput[Dummy];
        if(pDummy->m_Hook)
        {
                pDummy->m_Hook = 0;
                pGame->m_Controls.m_aInputData[Dummy] = *pDummy;
        }
}

constexpr int MAX_PREDICT_TICKS = 20;

// Live play and the TAS playground use the same hook prediction.
static bool TripleFlyHookPathClearIn(CGameWorld *pWorld, vec2 From, vec2 To, int SelfCid, int TargetCid)
{
        vec2 NewPos = vec2(0, 0);
        CCharacter *pHit = pWorld->IntersectCharacter(From, To, CCharacterCore::PhysicalSize() * 0.5f, NewPos,
                pWorld->GetCharacterById(SelfCid));
        if(!pHit)
                return true;
        return pHit->GetCid() == TargetCid;
}

static vec2 TripleFlyPredictHookPosIn(CGameWorld *pSrc, int TargetCid, vec2 MyPos)
{
        const CTuningParams *pT = pSrc->GlobalTuning();
        const CCharacter *pTargetNow = pSrc->GetCharacterById(TargetCid);
        if(!pTargetNow)
                return MyPos;
        if(!pT || pT->m_HookFireSpeed <= 1.0f)
                return pTargetNow->Core()->m_Pos;

        vec2 Previous = pTargetNow->Core()->m_Pos;
        if(distance(Previous, MyPos) < 1.0f)
                return Previous;
        float PrevFlight = distance(Previous, MyPos) / pT->m_HookFireSpeed;
        CGameWorld World;
        World.CopyWorldIsolated(pSrc);
        World.m_WorldConfig.m_PredictEvents = false;
        // Only the two samples surrounding interception are needed. Keep
        // simulating all players so hooks and collisions still pull the target.
        for(int t = 1; t <= MAX_PREDICT_TICKS; t++)
        {
                for(int c = 0; c < MAX_CLIENTS; c++)
                {
                        CCharacter *pChar = World.GetCharacterById(c);
                        if(!pChar)
                                continue;
                        CNetObj_PlayerInput inp = pChar->Core()->m_Input;
                        pChar->OnDirectInput(&inp);
                }
                ++World.m_GameTick;
                for(int c = 0; c < MAX_CLIENTS; c++)
                {
                        CCharacter *pChar = World.GetCharacterById(c);
                        if(!pChar)
                                continue;
                        CNetObj_PlayerInput inp = pChar->Core()->m_Input;
                        pChar->OnPredictedInput(&inp);
                }
                World.Tick();
                const CCharacter *pTarget = World.GetCharacterById(TargetCid);
                if(!pTarget)
                        return pTargetNow->Core()->m_Pos;
                const vec2 Current = pTarget->Core()->m_Pos;
                const float Dist = distance(Current, MyPos);
                if(Dist < 1.0f)
                        return Current;
                const float Flight = Dist / pT->m_HookFireSpeed;
                if(Flight <= (float)t)
                {
                        const float Denominator = 1.0f - (Flight - PrevFlight);
                        const float U = Denominator > 0.001f ? (PrevFlight - (t - 1)) / Denominator : 0.5f;
                        return mix(Previous, Current, std::clamp(U, 0.0f, 1.0f));
                }
                Previous = Current;
                PrevFlight = Flight;
        }
        return Previous;
}

void CBotNet::UpdateTripleFly()
{
        CGameClient *pGame = GameClient();
        if(!pGame)
                return;

        const bool enabled = g_Config.m_KxTripleFly != 0;
        if(!enabled)
        {
                if(m_TripleFlyWasActive)
                {
                        TripleFlyReleaseHook(pGame, m_TripleFlyDummy);
                        m_TripleFlyWasActive = false;
                        m_TripleFlyDummy = -1;
                        m_TripleFlyHooking = false;
                }
                return;
        }

        const bool copyMovesLeavesHookAim = g_Config.m_ClDummyCopyMoves != 0 &&
                                            g_Config.m_KxDummyCopyMovesFilter != 0;
        const bool hammerLeavesHook = g_Config.m_ClDummyHammer == 0 ||
                                      g_Config.m_KxDummyHammerAuto != 0;
        if(!hammerLeavesHook || g_Config.m_KxFlyRide != 0 ||
           g_Config.m_KxCopyMoves != 0 || g_Config.m_KxHelpers != 0 ||
           (!copyMovesLeavesHookAim && g_Config.m_ClDummyCopyMoves != 0) ||
           g_Config.m_ClDummyControl != 0)
        {
                if(m_TripleFlyHooking)
                {
                        TripleFlyReleaseHook(pGame, m_TripleFlyDummy);
                        m_TripleFlyHooking = false;
                }
                return;
        }

        if(!pGame->m_Snap.m_pLocalInfo)
                return;

        const int activeD = g_Config.m_ClDummy;
        int actingD = -1;
        if(g_Config.m_KxTripleFlyDummyMode == 0)
        {
                const int activeCid = pGame->m_aLocalIds[activeD];
                if(activeCid < 0 || activeCid >= 128 || !pGame->m_aClients[activeCid].m_Active)
                {
                        if(m_TripleFlyHooking)
                        {
                                TripleFlyReleaseHook(pGame, m_TripleFlyDummy);
                                m_TripleFlyHooking = false;
                        }
                        return;
                }
                const vec2 activePos = pGame->m_aClients[activeCid].m_Predicted.m_Pos;
                float bestSq = 1e18f;
                for(int D = 0; D < MAX_DUMMIES; D++)
                {
                        if(D == activeD)
                                continue;
                        if(D != 0 && !Client()->DummyConnected(D))
                                continue;
                        const int cid = pGame->m_aLocalIds[D];
                        if(cid < 0 || cid >= 128 || !pGame->m_aClients[cid].m_Active)
                                continue;
                        const float dsq = length_squared(pGame->m_aClients[cid].m_Predicted.m_Pos - activePos);
                        if(dsq < bestSq)
                        {
                                bestSq = dsq;
                                actingD = D;
                        }
                }
        }
        else
        {
                const int wantD = g_Config.m_KxTripleFlyDummyId;
                if(wantD >= 0 && wantD < MAX_DUMMIES && wantD != activeD &&
                   (wantD == 0 || Client()->DummyConnected(wantD)))
                        actingD = wantD;
        }

        if(actingD < 0 || m_aDummies[actingD].m_MacroPlaying || m_aDummies[actingD].m_PathfinderGoActive)
        {
                if(m_TripleFlyHooking)
                {
                        TripleFlyReleaseHook(pGame, m_TripleFlyDummy);
                        m_TripleFlyHooking = false;
                }
                return;
        }

        if(m_TripleFlyHooking && m_TripleFlyDummy != actingD)
        {
                TripleFlyReleaseHook(pGame, m_TripleFlyDummy);
                m_TripleFlyHooking = false;
        }

        const int actingCid = pGame->m_aLocalIds[actingD];
        if(actingCid < 0 || actingCid >= 128 || !pGame->m_aClients[actingCid].m_Active)
        {
                if(m_TripleFlyHooking)
                {
                        TripleFlyReleaseHook(pGame, actingD);
                        m_TripleFlyHooking = false;
                }
                return;
        }
        const vec2 actingPos = pGame->m_aClients[actingCid].m_Predicted.m_Pos;

        // Auto Fly coexistence — exactly the same one-tick hit check Auto Fly
        // uses in OnSnapInput (1:1, shared helper). While that shot is really
        // going to land, release the hook so the hammer press is not competing
        // with triple fly's aim; otherwise keep holding it.
        if(g_Config.m_KxDummyHammerAuto != 0 && pGame->DummyHammerCanHit(actingD, activeD))
        {
                if(m_TripleFlyHooking)
                {
                        TripleFlyReleaseHook(pGame, actingD);
                        m_TripleFlyHooking = false;
                }
                return;
        }

        int targetCid = -1;
        const int targetMode = g_Config.m_KxTripleFlyTargetMode;
        if(targetMode == 0 || targetMode == 1)
        {
                vec2 refPos = actingPos;
                if(targetMode == 1)
                {
                        const int activeCid = pGame->m_aLocalIds[activeD];
                        if(activeCid < 0 || activeCid >= 128 || !pGame->m_aClients[activeCid].m_Active)
                        {
                                if(m_TripleFlyHooking)
                                {
                                        TripleFlyReleaseHook(pGame, actingD);
                                        m_TripleFlyHooking = false;
                                }
                                return;
                        }
                        refPos = pGame->m_aClients[activeCid].m_Predicted.m_Pos + pGame->m_Controls.m_aMousePos[activeD];
                }
                float bestSq = 1e18f;
                for(int cid = 0; cid < 128; cid++)
                {
                        if(!pGame->m_aClients[cid].m_Active)
                                continue;
                        if(cid == actingCid || cid == pGame->m_aLocalIds[activeD])
                                continue;
                        const float dsq = length_squared(pGame->m_aClients[cid].m_Predicted.m_Pos - refPos);
                        if(dsq < bestSq)
                        {
                                bestSq = dsq;
                                targetCid = cid;
                        }
                }
        }
        else
        {
                const char *pIds = g_Config.m_KxTripleFlyTargetIds;
                while(*pIds)
                {
                        while(*pIds && (*pIds == ' ' || *pIds == ',' || *pIds == ';'))
                                pIds++;
                        if(!*pIds)
                                break;
                        if(*pIds < '0' || *pIds > '9')
                        {
                                while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
                                        pIds++;
                                continue;
                        }
                        const int id = atoi(pIds);
                        while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
                                pIds++;
                        if(id >= 0 && id < 128 && pGame->m_aClients[id].m_Active)
                        {
                                targetCid = id;
                                break;
                        }
                }
        }

        if(targetCid < 0)
        {
                if(m_TripleFlyHooking)
                {
                        TripleFlyReleaseHook(pGame, actingD);
                        m_TripleFlyHooking = false;
                }
                return;
        }

        const vec2 targetPos = pGame->m_aClients[targetCid].m_Predicted.m_Pos;
        const float dist = length(targetPos - actingPos);

        if(!m_MapGridLoaded)
                LoadMapGrid();

        if(dist > (float)g_Config.m_KxTripleFlyTriggerRadius ||
           (m_MapGridLoaded &&
            !HasLineOfSightTiles((int)(actingPos.y / 32.0f), (int)(actingPos.x / 32.0f),
                                 (int)(targetPos.y / 32.0f), (int)(targetPos.x / 32.0f))) ||
           !TripleFlyHookPathClearIn(&pGame->m_PredictedWorld, actingPos, targetPos, actingCid, targetCid))
        {
                if(m_TripleFlyHooking)
                {
                        TripleFlyReleaseHook(pGame, actingD);
                        m_TripleFlyHooking = false;
                }
                return;
        }

        CNetObj_PlayerInput *pDummy = &pGame->m_aDummyInput[actingD];
        if(dist > (float)g_Config.m_KxTripleFlyRadius)
        {
                const vec2 aim = TripleFlyPredictHookPosIn(&pGame->m_PredictedWorld, targetCid, actingPos) - actingPos;
                pDummy->m_TargetX = (int)aim.x;
                pDummy->m_TargetY = (int)aim.y;
                pDummy->m_Hook = 1;
                m_TripleFlyHooking = true;
        }
        else
        {
                pDummy->m_Hook = 0;
                m_TripleFlyHooking = false;
        }
        pGame->m_Controls.m_aInputData[actingD] = *pDummy;
        m_TripleFlyWasActive = true;
        m_TripleFlyDummy = actingD;
}

// v6.18: TAS playground triple fly. The acting dummy is already chosen by the
// sandbox dummy loop (closest to the active tee); this decides only its hook
// for the current tick — same radius, line-of-sight, predicted hook point and
// path-clear checks as UpdateTripleFly, but every world read comes from the
// sandbox and the result lands on the sandbox tick input.
bool CBotNet::ApplyPlaygroundTripleFly(CGameWorld &World, int Dummy, int ActorId, int MainId, CNetObj_PlayerInput &Input)
{
        if(Dummy < 0 || Dummy >= MAX_DUMMIES)
                return false;
        CCharacter *pActor = World.GetCharacterById(ActorId);
        CCharacter *pMain = World.GetCharacterById(MainId);
        if(!pActor || !pMain)
                return false;
        if(!m_MapGridLoaded)
                LoadMapGrid();
        const vec2 actingPos = pActor->Core()->m_Pos;
        const int targetMode = g_Config.m_KxTripleFlyTargetMode;
        int targetCid = -1;
        if(targetMode == 0 || targetMode == 1)
        {
                vec2 refPos = actingPos;
                if(targetMode == 1)
                        refPos = pMain->Core()->m_Pos + GameClient()->m_Controls.m_aMousePos[0];
                float bestSq = 1e18f;
                for(int cid = 0; cid < MAX_CLIENTS; cid++)
                {
                        if(cid == ActorId || cid == MainId)
                                continue;
                        const CCharacter *pC = World.GetCharacterById(cid);
                        if(!pC)
                                continue;
                        const float dsq = length_squared(pC->Core()->m_Pos - refPos);
                        if(dsq < bestSq)
                        {
                                bestSq = dsq;
                                targetCid = cid;
                        }
                }
        }
        else
        {
                const char *pIds = g_Config.m_KxTripleFlyTargetIds;
                while(*pIds)
                {
                        while(*pIds && (*pIds == ' ' || *pIds == ',' || *pIds == ';'))
                                pIds++;
                        if(!*pIds)
                                break;
                        if(*pIds < '0' || *pIds > '9')
                        {
                                while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
                                        pIds++;
                                continue;
                        }
                        const int Id = atoi(pIds);
                        while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
                                pIds++;
                        if(Id >= 0 && Id < MAX_CLIENTS && World.GetCharacterById(Id))
                        {
                                targetCid = Id;
                                break;
                        }
                }
        }
        if(targetCid < 0)
                return false;
        const vec2 targetPos = World.GetCharacterById(targetCid)->Core()->m_Pos;
        const float dist = length(targetPos - actingPos);
        if(dist > (float)g_Config.m_KxTripleFlyTriggerRadius ||
           (m_MapGridLoaded &&
            !HasLineOfSightTiles((int)(actingPos.y / 32.0f), (int)(actingPos.x / 32.0f),
                                 (int)(targetPos.y / 32.0f), (int)(targetPos.x / 32.0f))) ||
           !TripleFlyHookPathClearIn(&World, actingPos, targetPos, ActorId, targetCid))
                return false;
        if(dist > (float)g_Config.m_KxTripleFlyRadius)
        {
                const vec2 Aim = TripleFlyPredictHookPosIn(&World, targetCid, actingPos) - actingPos;
                Input.m_TargetX = (int)Aim.x;
                Input.m_TargetY = (int)Aim.y;
                Input.m_Hook = 1;
                m_PgTripleFlyHooking = true;
        }
        else
        {
                Input.m_Hook = 0;
                m_PgTripleFlyHooking = false;
        }
        m_PgTripleFlyDummy = Dummy;
        return true;
}
