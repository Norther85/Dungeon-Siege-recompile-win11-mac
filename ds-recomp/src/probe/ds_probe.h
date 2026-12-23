/*
 * ds_probe.h - forced in front of every lifted file when the build has
 * DS_PROBES on (-include on the Mac, /FI with MSVC): the entry of each
 * function DS_PROBE_AT names calls ds_probe (probe.c) first, with the
 * guest's registers still in g_* as the caller left them and g_cur_func
 * still the caller. The VA is a constant in each body, so the test folds
 * away and every other function compiles as without probes.
 *
 *   Mac:      BUILD_DIR=build-mac-probe CMAKE_ARGS=-DDS_PROBES=ON ./build_mac.sh
 *   Windows:  set BUILD_DIR=build-probe & set CMAKE_ARGS=-DDS_PROBES=ON & build.cmd
 */
#ifndef DS_PROBE_H
#define DS_PROBE_H
#define RECOMP_GENERATED_CODE
#include "recomp_types.h"

void ds_probe(uint32_t va, uint32_t caller);

#define DS_PROBE_AT(va) (                                                        \
    (va) == 0x00451666u || /* RPC: ShouldSend(dest, spec), from the RPC function */ \
    (va) == 0x0045161Du || /* RPC: the send itself (spec, args, this, dest) */      \
    (va) == 0x00531726u || /* GoAspect::SetLifeState(ls) */                       \
    (va) == 0x0053161Fu || /* GoAspect::SSetLifeState(ls, bool) */                \
    (va) == 0x00535A56u || /* PersistContext: XferEnum (key "life_state") */      \
    (va) == 0x005359D1u || /* PersistContext: Xfer float (the key after it) */    \
    (va) == 0x0051F1A7u || /* FromString(const char*, eLifeState&) */             \
    (va) == 0x005AEE66u || /* Go::GetLifeState */                                 \
    (va) == 0x005A8DCAu || /* Rules::DamageGoMelee(attacker, weapon, victim) */   \
    (va) == 0x005A97B8u || /* Rules: the damage itself */                         \
    (va) == 0x00467FD0u || /* Skrit::Object::CreateTimer(float) */                \
    (va) == 0x00467FFBu || /* Skrit::Object::CreateFrameTimer(int) */             \
    (va) == 0x004664F7u || /* FuBiEvent::OnTimer(Skrit::Object*, int, float) */   \
    (va) == 0x005F996Bu || /* FuBiEvent::OnTimeExecute */                         \
    (va) == 0x0055C708u || /* MessageDispatch::SSend(WorldMessage&, flags) */     \
    (va) == 0x00473FB7u || /* MessageDispatch::SSendDelayed(WorldMessage&, flags) */ \
    (va) == 0x005D281Fu || /* GoMind::SDoJob(JobReq const&) */                    \
    (va) == 0x005EE138u || /* Job::SetTimer(float) */                             \
    (va) == 0x005ED85Fu || /* FuBiEvent::OnJobInit(Skrit::Object*, Job*) */       \
    (va) == 0x004799B1u || /* the game's per-frame update(delta, real delta, ...) */ \
    (va) == 0x0057470Du || /* WorldTime::Update(step) */                         \
    (va) == 0x00578B89u || /* WorldFx update(delta, real delta) */               \
    (va) == 0x006A21A1u || /* SiegeFx effect update(step, real step) */          \
    (va) == 0x00579B2Du || /* damage in an effect's volume(..., scale, ...) */   \
    (va) == 0x005A9593u || /* Rules::DamageGoParticle */                          \
    (va) == 0x005A869Eu || /* Rules::CalculateDamage */                           \
    (va) == 0x0049C074u || /* GoMind::RequestProcessHitEngaged (from Skrit) */    \
    (va) == 0x005D7BB4u || /* GoMind: process the requested melee hit */          \
    (va) == 0x005D683Au || /* GoMind: is the engaged target in reach */           \
    (va) == 0x005A806Eu || /* Rules::CanHit */                                    \
    (va) == 0x006A038Fu || /* FuBiEvent::OnStartChore(HObject, chore, stance) */ \
    (va) == 0x006A0336u || /* FuBiEvent::OnUpdate(HObject, float) - chore skrit */ \
    (va) == 0x00698E52u || /* AnimEventBitTest(bits, event) */                    \
    (va) == 0x005AE350u || /* FuBiEvent::OnGoUpdate(Skrit::Object*, float) */      \
    (va) == 0x00467DAAu || /* Skrit::Object::Update(delta, new frame) */          \
    (va) == 0x00467FE8u || /* Skrit::Object::CreateTimer(int id, float) */        \
    (va) == 0x004663ECu || /* FuBiEvent::OnEnterState(Skrit::Object*) */          \
    (va) == 0x0046649Eu || /* FuBiEvent::OnTransitionPoll(Skrit::Object*) */      \
    (va) == 0x0058B944u || /* PostWorldMessage(event, Goid, Goid, DWORD, float) */  \
    (va) == 0x0058B971u || /* PostWorldMessage(event, Goid, Goid, float) */         \
    (va) == 0x0058BA29u || /* PostWorldMessage(event, Goid, Scid, DWORD, float) */  \
    (va) == 0x0058BA56u || /* PostWorldMessage(event, Goid, Scid, float) */         \
    (va) == 0x0058BA80u || /* SPostWorldMessage(event, Goid, Scid, DWORD, float) */ \
    (va) == 0x0058BAADu || /* SPostWorldMessage(event, Goid, Scid, float) */        \
    (va) == 0x0055CBD4u || /* MessageDispatch: queue a delayed message */           \
    (va) == 0x0055C104u || /* MessageDispatch: per-frame delivery of the queue */   \
    (va) == 0x0055C89Fu || /* MessageDispatch: send now */                          \
    (va) == 0x005451FFu || /* GoDb: is this goid held (its messages wait) */        \
    (va) == 0x005ED7ADu || /* FuBiEvent::OnWorldMessage(Skrit::Object*, event, msg*) */ \
    (va) == 0x005AE29Eu || /* FuBiEvent::OnGoHandleMessage(Skrit::Object*, event, msg&) */ \
    (va) == 0x0045191Du || /* FuBi call stub: cdecl */                            \
    (va) == 0x00451942u || /* FuBi call stub: stdcall */                          \
    (va) == 0x00451964u || /* FuBi call stub: thiscall */                         \
    (va) == 0x00451989u    /* FuBi call stub: this pushed */                      \
    )

#undef RECOMP_ENTER
#define RECOMP_ENTER(va) \
    ((DS_PROBE_AT(va) ? ds_probe((va), g_cur_func) : (void)0), g_cur_func = (va), RECOMP_FLAGS_IN())

#endif
