#define MTA_SAMODERN_HOST_BUILD
#include "MtaSaModernApi.h"
#include "MtaSaModernHost.h"
#include "controllerconfig.h"

#include "../Animation/CutsceneMgr.h"
#include "../FrontEnd/Frontend.h"

#include "Timer.h"
#include "Pad.h"
#include "World.h"
#include "../ModelInfo/ModelInfo.h"
#include "../Renderer/Streaming.h"
#include "../RwStuff/TxdStore.h"
#include "../Peds/PlayerPed.h"

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <thread>
#include <limits>
#include <array>

static_assert(sizeof(MtaSaModernControllerState) == sizeof(CControllerState),
              "MTA controller state ABI must match the host pad state size");

static_assert(PED_FIREWEAPON == 0 && PED_CYCLE_WEAPON_RIGHT == 2 &&
                  VEHICLE_HANDBRAKE == 31,
              "Host controller action ordinals changed.");
static_assert(VEHICLE_LOOKLEFT == 34 && VEHICLE_TURRETLEFT == 38 &&
                  VEHICLE_TURRETUP == 40 && VEHICLE_TURRETDOWN == 41,
              "Host vehicle/turret action ordinals changed.");
static_assert(PED_LOCK_TARGET == 45 && CONVERSATION_YES == 47 &&
                  GROUP_CONTROL_BWD == 50,
              "Host target/conversation/group action ordinals changed.");
static_assert(KEYBOARD == 0 && OPTIONAL_EXTRA_KEY == 1 && MOUSE == 2 &&
                  JOY_STICK == 3,
              "Host controller device ordinals changed.");

namespace {

std::atomic<uint32_t> g_runtimeState{MTA_SAMODERN_STATE_STOPPED};
std::thread::id g_mainThread;
MtaSaModernCallbacks g_callbacks{};
void *g_callbacksUser = nullptr;
MtaSaModernFrameInfo g_frameInfo{};
bool g_engineReadyCallbackSent = false;
bool g_engineShutdownCallbackSent = false;
CPlayerPed *g_cachedLocalPlayer = nullptr;
uint32_t g_localPlayerGeneration = 0;
constexpr size_t MAX_MODEL_REFERENCE_LEASES = 4096;

struct ModelReferenceLease {
  MtaSaModernModelReferenceHandle handle = MTA_SAMODERN_INVALID_MODEL_REFERENCE;
  uint32_t modelId = 0;
  bool holdsBasePlayerModelReference = false;
  bool active = false;
};

std::array<ModelReferenceLease, MAX_MODEL_REFERENCE_LEASES>
    g_modelReferences{};
MtaSaModernModelReferenceHandle g_nextModelReferenceHandle = 1;
MtaSaModernModelReferenceHandle g_localPlayerModelReference =
    MTA_SAMODERN_INVALID_MODEL_REFERENCE;

constexpr uint32_t LOCAL_PLAYER_HANDLE_ID = 1;

bool IsMainThread();

void AdvanceLocalPlayerGeneration() {
  ++g_localPlayerGeneration;
  if (g_localPlayerGeneration == 0)
    ++g_localPlayerGeneration;
}

CPlayerPed *RefreshLocalPlayer() {
  CPlayerPed *current = FindPlayerPed();
  if (current != g_cachedLocalPlayer) {
    g_cachedLocalPlayer = current;
    g_localPlayerModelReference = MTA_SAMODERN_INVALID_MODEL_REFERENCE;
    AdvanceLocalPlayerGeneration();
  }
  return current;
}

MtaSaModernEntityHandle MakeLocalPlayerHandle() {
  return (static_cast<uint64_t>(g_localPlayerGeneration) << 32) |
         LOCAL_PLAYER_HANDLE_ID;
}

bool IsLocalPlayerHandle(MtaSaModernEntityHandle handle) {
  return static_cast<uint32_t>(handle & 0xffffffffu) ==
             LOCAL_PLAYER_HANDLE_ID &&
         static_cast<uint32_t>(handle >> 32) == g_localPlayerGeneration;
}

MtaSaModernResult ResolveLocalPlayerHandle(
    MtaSaModernEntityHandle handle, CPlayerPed **playerOut) {
  if (!playerOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  CPlayerPed *player = RefreshLocalPlayer();
  if (!player)
    return MTA_SAMODERN_NOT_READY;
  if (!IsLocalPlayerHandle(handle))
    return MTA_SAMODERN_INVALID_HANDLE;

  *playerOut = player;
  return MTA_SAMODERN_OK;
}

constexpr size_t CALLBACKS_V1_MIN_SIZE =
    offsetof(MtaSaModernCallbacks, on_engine_ready);
constexpr size_t FRAME_INFO_V1_SIZE =
    offsetof(MtaSaModernFrameInfo, elapsed_seconds) + sizeof(double);

bool IsMainThread() {
  return g_mainThread != std::thread::id{} &&
         std::this_thread::get_id() == g_mainThread;
}

MtaSaModernResult GetRuntimeState(void *, uint32_t *stateOut) {
  if (!stateOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  *stateOut = g_runtimeState.load(std::memory_order_acquire);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetCallbacks(void *, const MtaSaModernCallbacks *callbacks,
                               void *user) {
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state == MTA_SAMODERN_STATE_STOPPING ||
      state == MTA_SAMODERN_STATE_STOPPED ||
      state == MTA_SAMODERN_STATE_FAILED)
    return MTA_SAMODERN_NOT_READY;

  MtaSaModernCallbacks next{};
  if (callbacks) {
    if (callbacks->struct_size < CALLBACKS_V1_MIN_SIZE)
      return MTA_SAMODERN_INVALID_ARGUMENT;

#define MTA_SAMODERN_READ_CALLBACK(field)                                      \
    if (callbacks->struct_size >=                                            \
        offsetof(MtaSaModernCallbacks, field) + sizeof(callbacks->field))    \
      next.field = callbacks->field

    MTA_SAMODERN_READ_CALLBACK(on_engine_ready);
    MTA_SAMODERN_READ_CALLBACK(on_frame_begin);
    MTA_SAMODERN_READ_CALLBACK(on_before_render);
    MTA_SAMODERN_READ_CALLBACK(on_engine_shutdown);
    MTA_SAMODERN_READ_CALLBACK(on_pad_updated);

#undef MTA_SAMODERN_READ_CALLBACK
  }

  next.struct_size = static_cast<uint32_t>(sizeof(MtaSaModernCallbacks));
  g_callbacks = next;
  g_callbacksUser = callbacks ? user : nullptr;

  // If a consumer attaches after the first game frame, deliver readiness once
  // on the game thread rather than silently missing the lifecycle transition.
  const uint32_t updatedState =
      g_runtimeState.load(std::memory_order_acquire);
  if ((updatedState == MTA_SAMODERN_STATE_READY ||
       updatedState == MTA_SAMODERN_STATE_RUNNING) &&
      !g_engineReadyCallbackSent && g_callbacks.on_engine_ready) {
    g_engineReadyCallbackSent = true;
    g_callbacks.on_engine_ready(g_callbacksUser);
  }

  return MTA_SAMODERN_OK;
}

MtaSaModernResult GetLocalPlayer(void *,
                                      MtaSaModernEntityHandle *entityOut) {
  if (!entityOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  CPlayerPed *player = RefreshLocalPlayer();
  if (!player) {
    *entityOut = MTA_SAMODERN_INVALID_ENTITY;
    return MTA_SAMODERN_NOT_READY;
  }

  *entityOut = MakeLocalPlayerHandle();
  return MTA_SAMODERN_OK;
}

MtaSaModernResult GetEntityState(void *,
                                 MtaSaModernEntityHandle entity,
                                 MtaSaModernEntityState *stateOut) {
  if (!stateOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  const uint32_t callerSize = stateOut->struct_size;
  constexpr size_t ENTITY_STATE_V1_SIZE =
      offsetof(MtaSaModernEntityState, armour) + sizeof(float);
  if (callerSize < ENTITY_STATE_V1_SIZE)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  CPlayerPed *player = RefreshLocalPlayer();
  if (!player)
    return MTA_SAMODERN_NOT_READY;
  if (!IsLocalPlayerHandle(entity))
    return MTA_SAMODERN_INVALID_HANDLE;

  const CVector position = FindPlayerCoors();
  const CVector &velocity = FindPlayerSpeed();

  MtaSaModernEntityState snapshot{};
  snapshot.struct_size = static_cast<uint32_t>(sizeof(snapshot));
  snapshot.kind = MTA_SAMODERN_ENTITY_PED;
  snapshot.model_id = player->GetModelIndex();
  if (player->m_nPedFlags.bInVehicle)
    snapshot.flags |= MTA_SAMODERN_ENTITY_FLAG_IN_VEHICLE;
  if (player->m_nPedFlags.bIsAimingGun)
    snapshot.flags |= MTA_SAMODERN_ENTITY_FLAG_AIMING_GUN;
  if (player->GetPedState() == PED_DEAD || player->GetHealth() <= 0.0f)
    snapshot.flags |= MTA_SAMODERN_ENTITY_FLAG_DEAD;
  if (player->m_nCurrentWeapon == 12)
    snapshot.flags |= MTA_SAMODERN_ENTITY_FLAG_DETONATOR_EQUIPPED;
  const int32_t pedState = player->GetPedState();
  if (pedState == PED_ENTER_CAR || pedState == PED_CARJACK ||
      pedState == PED_STEAL_CAR)
    snapshot.flags |= MTA_SAMODERN_ENTITY_FLAG_ENTERING_VEHICLE;
  snapshot.transform.position.x = position.x;
  snapshot.transform.position.y = position.y;
  snapshot.transform.position.z = position.z;
  snapshot.transform.rotation.x = 0.0f;
  snapshot.transform.rotation.y = 0.0f;
  snapshot.transform.rotation.z = FindPlayerHeading(CWorld::PlayerInFocus);
  snapshot.velocity.x = velocity.x;
  snapshot.velocity.y = velocity.y;
  snapshot.velocity.z = velocity.z;
  snapshot.health = player->GetHealth();
  snapshot.armour = player->GetArmour();

  const size_t bytes = std::min<size_t>(callerSize, sizeof(snapshot));
  std::memcpy(stateOut, &snapshot, bytes);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetEntityTransform(
    void *, MtaSaModernEntityHandle entity,
    const MtaSaModernTransform *transform) {
  if (!transform)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!std::isfinite(transform->position.x) ||
      !std::isfinite(transform->position.y) ||
      !std::isfinite(transform->position.z) ||
      !std::isfinite(transform->rotation.x) ||
      !std::isfinite(transform->rotation.y) ||
      !std::isfinite(transform->rotation.z))
    return MTA_SAMODERN_INVALID_ARGUMENT;

  // sa_modern's native player ped is upright; this first ABI operation maps
  // the MTA heading and position, not arbitrary pitch/roll skeletal poses.
  if (std::fabs(transform->rotation.x) > 0.0001f ||
      std::fabs(transform->rotation.y) > 0.0001f)
    return MTA_SAMODERN_UNSUPPORTED;

  CPlayerPed *player = nullptr;
  const MtaSaModernResult resolveResult =
      ResolveLocalPlayerHandle(entity, &player);
  if (resolveResult != MTA_SAMODERN_OK)
    return resolveResult;

  player->Teleport(
      CVector(transform->position.x, transform->position.y,
              transform->position.z),
      true);
  player->SetCurrentHeading(transform->rotation.z);
  player->SetDesiredHeading(transform->rotation.z);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetEntityVelocity(
    void *, MtaSaModernEntityHandle entity,
    const MtaSaModernVec3 *velocity) {
  if (!velocity)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!std::isfinite(velocity->x) || !std::isfinite(velocity->y) ||
      !std::isfinite(velocity->z))
    return MTA_SAMODERN_INVALID_ARGUMENT;

  CPlayerPed *player = nullptr;
  const MtaSaModernResult resolveResult =
      ResolveLocalPlayerHandle(entity, &player);
  if (resolveResult != MTA_SAMODERN_OK)
    return resolveResult;

  player->SetMoveSpeed(CVector(velocity->x, velocity->y, velocity->z));
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetEntityHealth(
    void *, MtaSaModernEntityHandle entity, float health, float armour) {
  if (!std::isfinite(health) || !std::isfinite(armour))
    return MTA_SAMODERN_INVALID_ARGUMENT;

  CPlayerPed *player = nullptr;
  const MtaSaModernResult resolveResult =
      ResolveLocalPlayerHandle(entity, &player);
  if (resolveResult != MTA_SAMODERN_OK)
    return resolveResult;

  player->SetHealth(health);
  player->SetArmour(armour);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetEntityVisible(
    void *, MtaSaModernEntityHandle entity, int32_t visible) {
  if (visible != 0 && visible != 1)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  CPlayerPed *player = nullptr;
  const MtaSaModernResult resolveResult =
      ResolveLocalPlayerHandle(entity, &player);
  if (resolveResult != MTA_SAMODERN_OK)
    return resolveResult;

  player->SetIsVisible(visible != 0);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetEntityUsesCollision(
    void *, MtaSaModernEntityHandle entity, int32_t enabled) {
  if (enabled != 0 && enabled != 1)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  CPlayerPed *player = nullptr;
  const MtaSaModernResult resolveResult =
      ResolveLocalPlayerHandle(entity, &player);
  if (resolveResult != MTA_SAMODERN_OK)
    return resolveResult;

  player->SetUsesCollision(enabled != 0);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult RequestModel(
    void *, uint32_t modelId, uint32_t flags) {
  constexpr uint32_t allowedFlags =
      MTA_SAMODERN_MODEL_REQUEST_PRIORITY;
  if (flags & ~allowedFlags)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (modelId >= NUM_MODEL_INFOS)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;
  if (!CStreaming::IsInitialised())
    return MTA_SAMODERN_NOT_READY;

  if (!CModelInfo::GetModelInfo(static_cast<int32>(modelId)))
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!CStreaming::IsObjectInCdImage(static_cast<int32>(modelId)))
    return MTA_SAMODERN_UNSUPPORTED;

  const int32 engineFlags =
      (flags & MTA_SAMODERN_MODEL_REQUEST_PRIORITY)
          ? STRFLAG_PRIORITY_LOAD
          : 0;

  // Retail MTA requests the base player model before another standard skin.
  // Some SA ped model/animation paths rely on model 7 being resident.
  if (modelId <= 288 && modelId != 7 &&
      !CStreaming::HasModelLoaded(7)) {
    CBaseModelInfo *basePlayerModel = CModelInfo::GetModelInfo(7);
    if (!basePlayerModel ||
        !CStreaming::IsObjectInCdImage(7))
      return MTA_SAMODERN_UNSUPPORTED;
    CStreaming::RequestModel(7, engineFlags);
  }

  CStreaming::RequestModel(static_cast<int32>(modelId), engineFlags);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult IsModelLoaded(
    void *, uint32_t modelId, int32_t *loadedOut) {
  if (!loadedOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  *loadedOut = 0;
  if (modelId >= NUM_MODEL_INFOS)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;
  if (!CStreaming::IsInitialised())
    return MTA_SAMODERN_NOT_READY;
  if (!CModelInfo::GetModelInfo(static_cast<int32>(modelId)))
    return MTA_SAMODERN_INVALID_ARGUMENT;

  *loadedOut =
      CStreaming::HasModelLoaded(static_cast<int32>(modelId)) ? 1 : 0;
  return MTA_SAMODERN_OK;
}

ModelReferenceLease *FindModelReferenceLease(
    MtaSaModernModelReferenceHandle handle) {
  for (ModelReferenceLease &lease : g_modelReferences) {
    if (lease.active && lease.handle == handle)
      return &lease;
  }
  return nullptr;
}

size_t FindFreeModelReferenceSlot() {
  for (size_t i = 0; i < g_modelReferences.size(); ++i) {
    if (!g_modelReferences[i].active)
      return i;
  }
  return g_modelReferences.size();
}

MtaSaModernModelReferenceHandle AllocateModelReferenceHandle() {
  for (size_t attempts = 0; attempts <= g_modelReferences.size(); ++attempts) {
    const MtaSaModernModelReferenceHandle candidate =
        g_nextModelReferenceHandle++;
    if (g_nextModelReferenceHandle == MTA_SAMODERN_INVALID_MODEL_REFERENCE)
      g_nextModelReferenceHandle = 1;

    bool used = false;
    for (const ModelReferenceLease &lease : g_modelReferences) {
      if (lease.active && lease.handle == candidate) {
        used = true;
        break;
      }
    }

    if (candidate != MTA_SAMODERN_INVALID_MODEL_REFERENCE && !used)
      return candidate;
  }
  return MTA_SAMODERN_INVALID_MODEL_REFERENCE;
}

MtaSaModernResult AcquireModelReference(
    void *, uint32_t modelId, uint32_t flags,
    MtaSaModernModelReferenceHandle *referenceOut) {
  if (!referenceOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  *referenceOut = MTA_SAMODERN_INVALID_MODEL_REFERENCE;

  if (flags & ~MTA_SAMODERN_MODEL_REQUEST_PRIORITY)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (modelId >= NUM_MODEL_INFOS)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;
  if (!CStreaming::IsInitialised())
    return MTA_SAMODERN_NOT_READY;

  CBaseModelInfo *modelInfo =
      CModelInfo::GetModelInfo(static_cast<int32>(modelId));
  if (!modelInfo)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!CStreaming::IsObjectInCdImage(static_cast<int32>(modelId)))
    return MTA_SAMODERN_UNSUPPORTED;

  const int32 txdIndex = modelInfo->GetTexDictionary();
  if (txdIndex < 0 || txdIndex >= TXDSTORE_SIZE ||
      !CTxdStore::IsValidSlot(txdIndex))
    return MTA_SAMODERN_UNSUPPORTED;

  const bool needsBasePlayerModelReference =
      modelId <= 288 && modelId != 7;
  CBaseModelInfo *basePlayerModel = nullptr;
  int32 basePlayerTxdIndex = -1;
  if (needsBasePlayerModelReference) {
    basePlayerModel = CModelInfo::GetModelInfo(7);
    if (!basePlayerModel ||
        !CStreaming::IsObjectInCdImage(7))
      return MTA_SAMODERN_UNSUPPORTED;

    basePlayerTxdIndex = basePlayerModel->GetTexDictionary();
    if (basePlayerTxdIndex < 0 || basePlayerTxdIndex >= TXDSTORE_SIZE ||
        !CTxdStore::IsValidSlot(basePlayerTxdIndex))
      return MTA_SAMODERN_UNSUPPORTED;
  }

  const int32 maxReferenceCount =
      std::numeric_limits<int16>::max();
  if (modelInfo->GetNumRefs() >= maxReferenceCount ||
      CTxdStore::GetNumRefs(txdIndex) >= maxReferenceCount ||
      (needsBasePlayerModelReference &&
       (basePlayerModel->GetNumRefs() >= maxReferenceCount ||
        CTxdStore::GetNumRefs(basePlayerTxdIndex) >= maxReferenceCount ||
        (basePlayerTxdIndex == txdIndex &&
         CTxdStore::GetNumRefs(txdIndex) >= maxReferenceCount - 1))))
    return MTA_SAMODERN_OUT_OF_MEMORY;

  const size_t leaseSlot = FindFreeModelReferenceSlot();
  if (leaseSlot == g_modelReferences.size())
    return MTA_SAMODERN_OUT_OF_MEMORY;

  const MtaSaModernModelReferenceHandle reference =
      AllocateModelReferenceHandle();
  if (reference == MTA_SAMODERN_INVALID_MODEL_REFERENCE)
    return MTA_SAMODERN_OUT_OF_MEMORY;

  const MtaSaModernResult requestResult = RequestModel(nullptr, modelId, flags);
  if (requestResult != MTA_SAMODERN_OK)
    return requestResult;

  // Keep the requested model and its TXD resident while the lease is alive.
  modelInfo->AddRef();

  // The retail MTA loader also requests the base player skin (model 7) before
  // a standard skin. Hold its model/TXD references for the same lease so the
  // dependency cannot be streamed out while the assigned skin is active.
  if (needsBasePlayerModelReference)
    basePlayerModel->AddRef();

  g_modelReferences[leaseSlot].handle = reference;
  g_modelReferences[leaseSlot].modelId = modelId;
  g_modelReferences[leaseSlot].holdsBasePlayerModelReference =
      needsBasePlayerModelReference;
  g_modelReferences[leaseSlot].active = true;
  *referenceOut = reference;
  return MTA_SAMODERN_OK;
}

MtaSaModernResult ReleaseModelReference(
    void *, MtaSaModernModelReferenceHandle reference) {
  if (reference == MTA_SAMODERN_INVALID_MODEL_REFERENCE)
    return MTA_SAMODERN_INVALID_HANDLE;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING &&
      state != MTA_SAMODERN_STATE_STOPPING)
    return MTA_SAMODERN_NOT_READY;
  if (!CStreaming::IsInitialised())
    return MTA_SAMODERN_NOT_READY;

  if (reference == g_localPlayerModelReference)
    return MTA_SAMODERN_IN_USE;

  ModelReferenceLease *lease = FindModelReferenceLease(reference);
  if (!lease)
    return MTA_SAMODERN_INVALID_HANDLE;

  CBaseModelInfo *modelInfo =
      CModelInfo::GetModelInfo(static_cast<int32>(lease->modelId));
  if (!modelInfo)
    return MTA_SAMODERN_FAILED;

  CBaseModelInfo *basePlayerModel = nullptr;
  if (lease->holdsBasePlayerModelReference) {
    basePlayerModel = CModelInfo::GetModelInfo(7);
    if (!basePlayerModel)
      return MTA_SAMODERN_FAILED;
  }

  modelInfo->RemoveRef();
  if (basePlayerModel)
    basePlayerModel->RemoveRef();

  *lease = {};
  return MTA_SAMODERN_OK;
}

void FlushModelReferences() {
  if (!IsMainThread())
    return;

  // Game shutdown normally reaches this while streaming/model stores still
  // exist. If the renderer has already torn streaming down, those stores are
  // being destroyed as part of the same shutdown and must not be touched.
  if (CStreaming::IsInitialised()) {
    for (ModelReferenceLease &lease : g_modelReferences) {
      if (!lease.active)
        continue;

      CBaseModelInfo *modelInfo =
          CModelInfo::GetModelInfo(static_cast<int32>(lease.modelId));
      if (modelInfo)
        modelInfo->RemoveRef();

      if (lease.holdsBasePlayerModelReference) {
        CBaseModelInfo *basePlayerModel = CModelInfo::GetModelInfo(7);
        if (basePlayerModel)
          basePlayerModel->RemoveRef();
      }
      lease = {};
    }
  } else {
    g_modelReferences = {};
  }
}

MtaSaModernResult SetLocalPlayerModel(
    void *, MtaSaModernEntityHandle playerHandle, uint32_t modelId,
    MtaSaModernModelReferenceHandle modelReference) {
  if (modelReference == MTA_SAMODERN_INVALID_MODEL_REFERENCE)
    return MTA_SAMODERN_INVALID_HANDLE;
  if (modelId >= NUM_MODEL_INFOS)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  CPlayerPed *player = nullptr;
  const MtaSaModernResult resolveResult =
      ResolveLocalPlayerHandle(playerHandle, &player);
  if (resolveResult != MTA_SAMODERN_OK)
    return resolveResult;

  ModelReferenceLease *lease = FindModelReferenceLease(modelReference);
  if (!lease)
    return MTA_SAMODERN_INVALID_HANDLE;
  if (lease->modelId != modelId)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!CStreaming::IsInitialised() ||
      !CStreaming::HasModelLoaded(static_cast<int32>(modelId)))
    return MTA_SAMODERN_NOT_READY;

  // Standard player skins share animation/model behavior with the base
  // player model. The lease requests and pins model 7, but assignment must
  // wait until its clump has actually finished streaming as well.
  if (modelId <= 288 && modelId != 7) {
    CBaseModelInfo *basePlayerModel = CModelInfo::GetModelInfo(7);
    if (!basePlayerModel ||
        !CStreaming::HasModelLoaded(7) ||
        !basePlayerModel->GetRwObject())
      return MTA_SAMODERN_NOT_READY;
  }

  CBaseModelInfo *modelInfo =
      CModelInfo::GetModelInfo(static_cast<int32>(modelId));
  if (!modelInfo)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (modelInfo->GetModelType() != MI_TYPE_PED ||
      modelInfo->GetRwModelType() != rpCLUMP)
    return MTA_SAMODERN_UNSUPPORTED;
  if (!modelInfo->GetRwObject())
    return MTA_SAMODERN_NOT_READY;

  // The host has not yet implemented vehicle seat/occupant relinking. Do not
  // replace a ped clump while the player is inside a vehicle.
  if (player->m_nPedFlags.bInVehicle)
    return MTA_SAMODERN_UNSUPPORTED;

  // If the current player already uses this loaded model, bind the caller's
  // lease without tearing down and rebuilding the same clump.
  if (player->GetModelIndex() == modelId && player->GetRwObject()) {
    g_localPlayerModelReference = modelReference;
    return MTA_SAMODERN_OK;
  }

  // CEntity::SetModelIndex creates a new RW object but does not delete the
  // current one. DeleteRwObject must run first so the old clump, entity link
  // and native model ref are balanced before CPed initializes the new model.
  const uint32_t previousModelId = player->GetModelIndex();
  const MtaSaModernModelReferenceHandle previousModelReference =
      g_localPlayerModelReference;

  player->DeleteRwObject();
  player->SetModelIndex(modelId);

  if (player->GetModelIndex() != modelId || !player->GetRwObject()) {
    // Roll back to the old model while its lease is still active.
    if (previousModelId < NUM_MODEL_INFOS &&
        CStreaming::HasModelLoaded(static_cast<int32>(previousModelId))) {
      player->SetModelIndex(previousModelId);
    }
    if (player->GetModelIndex() == previousModelId && player->GetRwObject()) {
      g_localPlayerModelReference = previousModelReference;
    } else {
      g_localPlayerModelReference = MTA_SAMODERN_INVALID_MODEL_REFERENCE;
    }
    return MTA_SAMODERN_FAILED;
  }

  g_localPlayerModelReference = modelReference;
  return MTA_SAMODERN_OK;
}

MtaSaModernResult GetFrameInfo(void *, MtaSaModernFrameInfo *frameOut) {
  if (!frameOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  const uint32_t callerSize = frameOut->struct_size;
  if (callerSize < FRAME_INFO_V1_SIZE)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  const size_t bytes = std::min<size_t>(callerSize, sizeof(g_frameInfo));
  std::memcpy(frameOut, &g_frameInfo, bytes);
  return MTA_SAMODERN_OK;
}

MtaSaModernResult GetLocalPadState(
    void *, MtaSaModernControllerState *stateOut) {
  if (!stateOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  CPad *pad = CPad::GetPad(0);
  if (!pad)
    return MTA_SAMODERN_NOT_READY;

  const CControllerState &source = pad->NewState;
  *stateOut = {
      source.LeftStickX, source.LeftStickY, source.RightStickX,
      source.RightStickY, source.LeftShoulder1, source.LeftShoulder2,
      source.RightShoulder1, source.RightShoulder2, source.DPadUp,
      source.DPadDown, source.DPadLeft, source.DPadRight, source.Start,
      source.Select, source.ButtonSquare, source.ButtonTriangle,
      source.ButtonCross, source.ButtonCircle, source.ShockButtonL,
      source.ShockButtonR, source.m_bChatIndicated, source.m_bPedWalk,
      source.m_bVehicleMouseLook, source.m_bRadioTrackSkip};
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetLocalPadState(
    void *, const MtaSaModernControllerState *state) {
  if (!state)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t runtimeState =
      g_runtimeState.load(std::memory_order_acquire);
  if (runtimeState != MTA_SAMODERN_STATE_READY &&
      runtimeState != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  CPad *pad = CPad::GetPad(0);
  if (!pad)
    return MTA_SAMODERN_NOT_READY;

  CControllerState &target = pad->NewState;
  target.LeftStickX = state->left_stick_x;
  target.LeftStickY = state->left_stick_y;
  target.RightStickX = state->right_stick_x;
  target.RightStickY = state->right_stick_y;
  target.LeftShoulder1 = state->left_shoulder1;
  target.LeftShoulder2 = state->left_shoulder2;
  target.RightShoulder1 = state->right_shoulder1;
  target.RightShoulder2 = state->right_shoulder2;
  target.DPadUp = state->dpad_up;
  target.DPadDown = state->dpad_down;
  target.DPadLeft = state->dpad_left;
  target.DPadRight = state->dpad_right;
  target.Start = state->start;
  target.Select = state->select;
  target.ButtonSquare = state->button_square;
  target.ButtonTriangle = state->button_triangle;
  target.ButtonCross = state->button_cross;
  target.ButtonCircle = state->button_circle;
  target.ShockButtonL = state->shock_button_l;
  target.ShockButtonR = state->shock_button_r;
  target.m_bChatIndicated = state->chat_indicated;
  target.m_bPedWalk = state->ped_walk;
  target.m_bVehicleMouseLook = state->vehicle_mouse_look;
  target.m_bRadioTrackSkip = state->radio_track_skip;
  if (target.CheckForInput())
    pad->SetInputOccured();
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetLocalPadPreviousState(
    void *, const MtaSaModernControllerState *state) {
  if (!state)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t runtimeState =
      g_runtimeState.load(std::memory_order_acquire);
  if (runtimeState != MTA_SAMODERN_STATE_READY &&
      runtimeState != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  CPad *pad = CPad::GetPad(0);
  if (!pad)
    return MTA_SAMODERN_NOT_READY;

  CControllerState &target = pad->OldState;
  target.LeftStickX = state->left_stick_x;
  target.LeftStickY = state->left_stick_y;
  target.RightStickX = state->right_stick_x;
  target.RightStickY = state->right_stick_y;
  target.LeftShoulder1 = state->left_shoulder1;
  target.LeftShoulder2 = state->left_shoulder2;
  target.RightShoulder1 = state->right_shoulder1;
  target.RightShoulder2 = state->right_shoulder2;
  target.DPadUp = state->dpad_up;
  target.DPadDown = state->dpad_down;
  target.DPadLeft = state->dpad_left;
  target.DPadRight = state->dpad_right;
  target.Start = state->start;
  target.Select = state->select;
  target.ButtonSquare = state->button_square;
  target.ButtonTriangle = state->button_triangle;
  target.ButtonCross = state->button_cross;
  target.ButtonCircle = state->button_circle;
  target.ShockButtonL = state->shock_button_l;
  target.ShockButtonR = state->shock_button_r;
  target.m_bChatIndicated = state->chat_indicated;
  target.m_bPedWalk = state->ped_walk;
  target.m_bVehicleMouseLook = state->vehicle_mouse_look;
  target.m_bRadioTrackSkip = state->radio_track_skip;
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetLocalPadHornState(void *, int32_t active) {
  if (active != 0 && active != 1)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t runtimeState =
      g_runtimeState.load(std::memory_order_acquire);
  if (runtimeState != MTA_SAMODERN_STATE_READY &&
      runtimeState != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  CPad *pad = CPad::GetPad(0);
  if (!pad)
    return MTA_SAMODERN_NOT_READY;

  // sa_modern advances horn history in fixed 40 ms slots. The pad update
  // already created this frame's slot; only promote it when MTA injects horn.
  if (active)
    pad->HornHistory[pad->HornHistoryIndex] = true;
  return MTA_SAMODERN_OK;
}

MtaSaModernResult GetControllerKey(
    void *, uint32_t action, uint32_t controllerType, int32_t *keyOut) {
  if (!keyOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  *keyOut = 0;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  if (action >= NUM_OF_CONTROLLER_ACTIONS ||
      controllerType >= MAX_WAYS_OF_CONTROL)
    return MTA_SAMODERN_INVALID_ARGUMENT;

  *keyOut = ControlsManager.GetControllerKeyAssociatedWithAction(
      static_cast<e_ControllerAction>(action),
      static_cast<eControllerType>(controllerType));
  return MTA_SAMODERN_OK;
}

MtaSaModernResult GetGameState(void *, uint32_t *flagsOut) {
  if (!flagsOut)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  *flagsOut = 0;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t runtimeState = g_runtimeState.load(std::memory_order_acquire);
  if (runtimeState != MTA_SAMODERN_STATE_READY &&
      runtimeState != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  uint32_t flags = 0;
  const bool frontend = FrontEndMenuManager.m_MainMenu != 0;
  const bool menuOpen = FrontEndMenuManager.m_bMenuActive != 0;
  const bool cutscene = CCutsceneMgr::IsCutsceneProcessing();
  const bool paused = CTimer::m_UserPause || CTimer::m_CodePause;
  CPlayerPed *player = RefreshLocalPlayer();

  if (frontend)
    flags |= MTA_SAMODERN_GAME_STATE_FRONTEND;
  if (frontend || menuOpen)
    flags |= MTA_SAMODERN_GAME_STATE_MENU_OPEN;
  if (player)
    flags |= MTA_SAMODERN_GAME_STATE_LOCAL_PLAYER;
  if (cutscene)
    flags |= MTA_SAMODERN_GAME_STATE_CUTSCENE;
  if (paused)
    flags |= MTA_SAMODERN_GAME_STATE_PAUSED;

  if (player && !frontend && !menuOpen && !cutscene && !paused)
    flags |= MTA_SAMODERN_GAME_STATE_GAMEPLAY_ACTIVE;

  *flagsOut = flags;
  return MTA_SAMODERN_OK;
}

MtaSaModernResult SetWorldPaused(void *, int32_t paused) {
  if (paused != 0 && paused != 1)
    return MTA_SAMODERN_INVALID_ARGUMENT;
  if (!IsMainThread())
    return MTA_SAMODERN_WRONG_THREAD;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return MTA_SAMODERN_NOT_READY;

  // CTimer owns the game's user-pause flag. Keep this operation on the game
  // thread, just like the native pause/menu code.
  CTimer::m_UserPause = paused != 0;
  return MTA_SAMODERN_OK;
}

const MtaSaModernApi g_api = {
    static_cast<uint32_t>(sizeof(MtaSaModernApi)),
    MTA_SAMODERN_ABI_VERSION,
    MTA_SAMODERN_CAP_LIFECYCLE | MTA_SAMODERN_CAP_FRAME_CALLBACKS |
        MTA_SAMODERN_CAP_LOCAL_PLAYER |
        MTA_SAMODERN_CAP_LOCAL_PLAYER_MUTATION |
        MTA_SAMODERN_CAP_STREAMING | MTA_SAMODERN_CAP_MODEL_REFERENCES |
        MTA_SAMODERN_CAP_LOCAL_PLAYER_MODEL_ASSIGNMENT |
        MTA_SAMODERN_CAP_LOCAL_PAD_INPUT |
        MTA_SAMODERN_CAP_PAD_UPDATE_CALLBACK |
        MTA_SAMODERN_CAP_CONTROLLER_CONFIG |
        MTA_SAMODERN_CAP_GAME_STATE,
    nullptr,
    &GetRuntimeState,
    &SetCallbacks,
    &GetFrameInfo,
    &SetWorldPaused,
    &GetLocalPlayer,
    nullptr,
    nullptr,
    &GetEntityState,
    &SetEntityTransform,
    &SetEntityVelocity,
    &SetEntityHealth,
    &SetEntityVisible,
    &RequestModel,
    &IsModelLoaded,
    nullptr,
    &SetEntityUsesCollision,
    &AcquireModelReference,
    &ReleaseModelReference,
    &SetLocalPlayerModel,
    &GetLocalPadState,
    &SetLocalPadState,
    &SetLocalPadPreviousState,
    &SetLocalPadHornState,
    &GetControllerKey,
    &GetGameState,
};

} // namespace

void MtaSaModernHostInitialize() {
  g_mainThread = std::this_thread::get_id();
  g_callbacks = {};
  g_callbacksUser = nullptr;
  g_frameInfo = {};
  g_frameInfo.struct_size = static_cast<uint32_t>(sizeof(g_frameInfo));
  g_cachedLocalPlayer = nullptr;
  g_localPlayerGeneration = 0;
  g_modelReferences = {};
  g_nextModelReferenceHandle = 1;
  g_localPlayerModelReference = MTA_SAMODERN_INVALID_MODEL_REFERENCE;
  g_engineReadyCallbackSent = false;
  g_engineShutdownCallbackSent = false;
  g_runtimeState.store(MTA_SAMODERN_STATE_STARTING,
                       std::memory_order_release);
}

void MtaSaModernHostOnPadUpdated() {
  if (!IsMainThread())
    return;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state != MTA_SAMODERN_STATE_READY &&
      state != MTA_SAMODERN_STATE_RUNNING)
    return;

  const MtaSaModernFrameCallback callback = g_callbacks.on_pad_updated;
  if (callback)
    callback(g_callbacksUser, &g_frameInfo);
}

void MtaSaModernHostOnFrameBegin() {
  if (!IsMainThread())
    return;

  uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state == MTA_SAMODERN_STATE_STOPPING ||
      state == MTA_SAMODERN_STATE_STOPPED ||
      state == MTA_SAMODERN_STATE_FAILED)
    return;

  g_frameInfo.struct_size = static_cast<uint32_t>(sizeof(g_frameInfo));
  g_frameInfo.frame_number = CTimer::m_FrameCounter;
  g_frameInfo.delta_seconds =
      (CTimer::m_UserPause || CTimer::m_CodePause)
          ? 0.0
          : CTimer::GetTimeStepInSeconds();
  g_frameInfo.elapsed_seconds =
      static_cast<double>(CTimer::m_snTimeInMilliseconds) / 1000.0;

  if (state == MTA_SAMODERN_STATE_STARTING) {
    g_runtimeState.store(MTA_SAMODERN_STATE_READY,
                         std::memory_order_release);
    if (!g_engineReadyCallbackSent && g_callbacks.on_engine_ready) {
      g_engineReadyCallbackSent = true;
      g_callbacks.on_engine_ready(g_callbacksUser);
    }

    // A callback may synchronously initiate shutdown. Do not resurrect the
    // runtime state after it returns.
    state = g_runtimeState.load(std::memory_order_acquire);
    if (state == MTA_SAMODERN_STATE_READY) {
      g_runtimeState.store(MTA_SAMODERN_STATE_RUNNING,
                           std::memory_order_release);
      state = MTA_SAMODERN_STATE_RUNNING;
    }
  }

  if (state == MTA_SAMODERN_STATE_READY ||
      state == MTA_SAMODERN_STATE_RUNNING) {
    const MtaSaModernFrameCallback callback = g_callbacks.on_frame_begin;
    if (callback)
      callback(g_callbacksUser, &g_frameInfo);
  }
}

void MtaSaModernHostOnEngineShutdown() {
  if (!IsMainThread())
    return;

  const uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state == MTA_SAMODERN_STATE_STOPPING ||
      state == MTA_SAMODERN_STATE_STOPPED)
    return;

  MtaSaModernHostInvalidateLocalPlayer();
  g_runtimeState.store(MTA_SAMODERN_STATE_STOPPING,
                       std::memory_order_release);
  if (!g_engineShutdownCallbackSent &&
      (state == MTA_SAMODERN_STATE_READY ||
       state == MTA_SAMODERN_STATE_RUNNING)) {
    g_engineShutdownCallbackSent = true;
    if (g_callbacks.on_engine_shutdown)
      g_callbacks.on_engine_shutdown(g_callbacksUser);
  }

  FlushModelReferences();
}

void MtaSaModernHostInvalidateLocalPlayer() {
  if (!IsMainThread())
    return;

  g_cachedLocalPlayer = nullptr;
  g_localPlayerModelReference = MTA_SAMODERN_INVALID_MODEL_REFERENCE;
  AdvanceLocalPlayerGeneration();
}

void MtaSaModernHostOnPlayerPedDestroyed(const CPlayerPed *player) {
  if (!IsMainThread() || player != g_cachedLocalPlayer)
    return;

  g_cachedLocalPlayer = nullptr;
  g_localPlayerModelReference = MTA_SAMODERN_INVALID_MODEL_REFERENCE;
  AdvanceLocalPlayerGeneration();
}

void MtaSaModernHostShutdown() {
  if (!IsMainThread())
    return;

  MtaSaModernHostOnEngineShutdown();
  FlushModelReferences();
  g_runtimeState.store(MTA_SAMODERN_STATE_STOPPED,
                       std::memory_order_release);
  g_callbacks = {};
  g_callbacksUser = nullptr;
  g_mainThread = {};
}

extern "C" MTA_SAMODERN_EXPORT const MtaSaModernApi *MTA_SAMODERN_CALL
MTA_SaModern_GetApi(uint32_t requestedAbiVersion,
                    uint32_t callerStructSize) {
  const uint32_t minimumCallerSize = static_cast<uint32_t>(
      offsetof(MtaSaModernApi, set_world_paused) +
      sizeof(((MtaSaModernApi *)nullptr)->set_world_paused));
  if (requestedAbiVersion != MTA_SAMODERN_ABI_VERSION ||
      callerStructSize < minimumCallerSize)
    return nullptr;

  return &g_api;
}
