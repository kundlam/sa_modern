# MTA x64 host API

The MTA bridge is exposed from the sa_modern executable through the versioned C ABI in
`MtaSaModernApi.h`. The current implementation is deliberately limited to capabilities that have
real host functions. It is not an MTA game adapter and it does not make the game multiplayer yet.

## ABI v1 implementation

The executable exports `MTA_SaModern_GetApi(requested_abi_version, caller_struct_size)`. It returns
a stable, process-lifetime API table for ABI v1, or null when the requested version or caller size
is incompatible. The MTA module resolves it from the current process executable with
`GetProcAddress(GetModuleHandle(nullptr), "MTA_SaModern_GetApi")`.

Only these capabilities are advertised:

- **Lifecycle:** runtime state, callback registration, and world pause.
- **Frame callbacks:** frame number, game delta and elapsed game time, and the frame-begin callback.
- **Local player (read-only):** obtain an opaque generation-checked handle and read a player snapshot containing world position, heading, velocity, health and armour. Position and velocity follow the current vehicle when the player is driving or riding.
- **Local player mutation:** set world position and heading, velocity, health/armour, visibility and collision state. The handle is validated on the game thread before every write. Ped pitch/roll are not supported by this first transform setter and return UNSUPPORTED.
- **Model streaming:** submit a non-blocking request for a valid DFF model id and query whether it is loaded. Only the priority flag is exposed; the call does not pin a model reference or assign a model to a ped.
- **Model streaming:** submit a non-blocking request for a valid DFF model id and query whether it is loaded. Only the priority flag is exposed; the call does not pin a model reference or assign a model to a ped.
- **Local player mutation:** set world position and heading, velocity, health/armour, visibility and collision state. The handle is validated on the game thread before every write. Ped pitch/roll are not supported by this first transform setter and return UNSUPPORTED.

Remote entity creation/mutation and remote-input slots are intentionally null and their capability
bits are not set. The streaming capability only queues model requests and queries readiness; it does
not assign a model or establish a model reference. Local-player mutation applies only to the
engine-owned single-player ped; it does not create an MTA-managed multiplayer ped.

## Lifecycle and threading

1. `WinMain` captures the game thread and sets the runtime state to `STARTING` after the
   duplicate-instance check and before game initialization.
2. The first `CGame::Process` call is the ready boundary. It follows `InitialiseGame()`, so the
   world is available before `on_engine_ready` is delivered. The runtime becomes `READY`, then
   `RUNNING`.
3. Every `CGame::Process` call updates the frame snapshot and invokes `on_frame_begin` on the
   game thread, before `CPad::UpdatePads()`.
4. `CGame::Shutdown` sends `on_engine_shutdown` before engine-owned world objects are destroyed.
   The WinMain early-return cleanup and normal exit both set the host state to `STOPPED`.

All operations that touch the game (`set_callbacks`, `get_frame_info`, `set_world_paused`, `get_local_player`, `get_entity_state`) are
restricted to the captured game thread. `get_runtime_state` is an atomic state read and may be
called from another thread. Callbacks run synchronously on the game thread; the host does not hold a
lock while invoking them. A consumer that attaches after the first frame still receives
`on_engine_ready` once when it registers the callback.

## Time and pause

The local player's handle contains a generation and a stable local-player identifier; it is invalidated when the player object changes, from the player-ped destructor, on game restart and before engine shutdown. The host returns a `NOT_READY` result when no local player exists, and stale handles are rejected. The snapshot uses the engine's `FindPlayerCoors`, `FindPlayerSpeed` and current player focus heading, so a player in a vehicle receives the vehicle's world position and speed. It exposes no engine pointer.

The frame number comes from `CTimer::m_FrameCounter`. `delta_seconds` uses the game time step and
is zero while the user or code pause is active. `elapsed_seconds` is the game's clipped millisecond
clock converted to seconds. `set_world_paused` changes `CTimer::m_UserPause` on the game thread;
this is the same user-pause flag used by the game timer.

## Local-player mutation semantics

The transform setter validates every coordinate, maps position through the ped's Teleport method, and maps the Z rotation component to current/desired heading. The native ped remains upright: non-zero pitch/roll are explicitly rejected rather than ignored. Velocity maps to CPhysical::SetMoveSpeed; health and armour map to CPed::SetHealth/SetArmour; visibility maps to CEntity::SetIsVisible; collision maps to CEntity::SetUsesCollision. Every operation returns NOT_READY, WRONG_THREAD, INVALID_HANDLE, INVALID_ARGUMENT or UNSUPPORTED rather than pretending it succeeded.

## Local-player mutation semantics

The transform setter validates every coordinate, maps position through the ped's Teleport method, and maps the Z rotation component to current/desired heading. The native ped remains upright: non-zero pitch/roll are explicitly rejected rather than ignored. Velocity maps to CPhysical::SetMoveSpeed; health and armour map to CPed::SetHealth/SetArmour; visibility maps to CEntity::SetIsVisible; collision maps to CEntity::SetUsesCollision. Every operation returns NOT_READY, WRONG_THREAD, INVALID_HANDLE, INVALID_ARGUMENT or UNSUPPORTED rather than pretending it succeeded.

## Model streaming

Model requests are non-blocking and run on the game thread. The host checks that the game is READY/RUNNING, streaming has initialized, the id is within the DFF model-info range, a model-info object exists and the model has a CD-image entry before forwarding the request. Only the portable priority flag is exposed; it maps to sa_modern's STRFLAG_PRIORITY_LOAD. No DONTDELETE or MISSION_REQUIRED flags are set, because the current bridge has no model-reference acquire/release pair. The call only schedules an asset request; the consumer must poll is_model_loaded and must not assign the model until it has loaded and a proper reference/ownership mechanism exists.

## Model streaming

Model requests are non-blocking and run on the game thread. The host checks that the game is READY/RUNNING, streaming has initialized, the id is within the DFF model-info range, a model-info object exists and the model has a CD-image entry before forwarding the request. Only the portable priority flag is exposed; it maps to sa_modern's STRFLAG_PRIORITY_LOAD. No DONTDELETE or MISSION_REQUIRED flags are set because this bridge does not yet expose a balanced model-reference acquire/release pair. The call only schedules an asset request; the consumer polls is_model_loaded and must not assign the model until it has loaded and a proper reference/ownership mechanism exists.

## Build integration and limits

The source is in `src/Game/Core/MtaSaModernHost.cpp`. The Linux/macOS CMake build includes new
`src/` C++ files automatically. The Windows build lists the source and headers in
`ide/vs2025/gtasa.vcxproj` and its filters, so `tools/windows.py --arch x64` compiles the export
into the 64-bit executable.

This host-side milestone does not yet embed MTA Core, implement the 137-method MTA `CGame`
interface, spawn the MTA local player, create remote entities, or connect networking and resource
synchronization. The `on_before_render` callback is not invoked until a safe renderer seam is
selected for D3D9, OpenGL and Vulkan. A successful host build is necessary but does not mean there
is a playable MTA client.
