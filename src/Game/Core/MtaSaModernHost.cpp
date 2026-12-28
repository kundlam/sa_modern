#define MTA_SAMODERN_HOST_BUILD
#include "MtaSaModernApi.h"
#include "MtaSaModernHost.h"

#include "Timer.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <thread>

namespace {

std::atomic<uint32_t> g_runtimeState{MTA_SAMODERN_STATE_STOPPED};
std::thread::id g_mainThread;
MtaSaModernCallbacks g_callbacks{};
void *g_callbacksUser = nullptr;
MtaSaModernFrameInfo g_frameInfo{};
bool g_engineReadyCallbackSent = false;
bool g_engineShutdownCallbackSent = false;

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

    const size_t bytes =
        std::min<size_t>(callbacks->struct_size, sizeof(MtaSaModernCallbacks));
    std::memcpy(&next, callbacks, bytes);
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
    MTA_SAMODERN_CAP_LIFECYCLE | MTA_SAMODERN_CAP_FRAME_CALLBACKS,
    nullptr,
    &GetRuntimeState,
    &SetCallbacks,
    &GetFrameInfo,
    &SetWorldPaused,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

} // namespace

void MtaSaModernHostInitialize() {
  g_mainThread = std::this_thread::get_id();
  g_callbacks = {};
  g_callbacksUser = nullptr;
  g_frameInfo = {};
  g_frameInfo.struct_size = static_cast<uint32_t>(sizeof(g_frameInfo));
  g_engineReadyCallbackSent = false;
  g_engineShutdownCallbackSent = false;
  g_runtimeState.store(MTA_SAMODERN_STATE_STARTING,
                       std::memory_order_release);
}

void MtaSaModernHostOnFrameBegin() {
  if (!IsMainThread())
    return;

  uint32_t state = g_runtimeState.load(std::memory_order_acquire);
  if (state == MTA_SAMODERN_STATE_STOPPING ||
      state == MTA_SAMODERN_STATE_STOPPED ||
      state == MTA_SAMODERN_STATE_FAILED)
    return;

  g_frameInfo.struct_size = sizeof(g_frameInfo);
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

  g_runtimeState.store(MTA_SAMODERN_STATE_STOPPING,
                       std::memory_order_release);
  if (!g_engineShutdownCallbackSent &&
      (state == MTA_SAMODERN_STATE_READY ||
       state == MTA_SAMODERN_STATE_RUNNING)) {
    g_engineShutdownCallbackSent = true;
    if (g_callbacks.on_engine_shutdown)
      g_callbacks.on_engine_shutdown(g_callbacksUser);
  }
}

void MtaSaModernHostShutdown() {
  if (!IsMainThread())
    return;

  MtaSaModernHostOnEngineShutdown();
  g_runtimeState.store(MTA_SAMODERN_STATE_STOPPED,
                       std::memory_order_release);
  g_callbacks = {};
  g_callbacksUser = nullptr;
  g_mainThread = {};
}

extern "C" MTA_SAMODERN_EXPORT const MtaSaModernApi *MTA_SAMODERN_CALL
MTA_SaModern_GetApi(uint32_t requestedAbiVersion,
                    uint32_t callerStructSize) {
  if (requestedAbiVersion != MTA_SAMODERN_ABI_VERSION ||
      callerStructSize < sizeof(MtaSaModernApi))
    return nullptr;

  return &g_api;
}
