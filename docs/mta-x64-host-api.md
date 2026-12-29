# MTA x64 host API v1

The sa_modern executable exports a versioned C ABI for an MTA x64 module running in the same process. The contract is defined in `src/Game/Core/MtaSaModernApi.h` and implemented by `src/Game/Core/MtaSaModernHost.cpp`.

The ABI is intentionally narrower than a game adapter. It does not expose C++ engine objects, RenderWare pointers, STL types or retail executable addresses.

## Implemented capabilities

- **Lifecycle:** runtime state, callback registration, engine-ready/shutdown notification, frame-begin callback and main-thread world pause.
- **Frame callbacks:** frame number, game delta and elapsed game time.
- **Local player (read-only):** a generation-checked opaque 64-bit handle and a snapshot containing world position, heading, velocity, health, armour, and stable flags for in-vehicle, aiming-gun, and dead state. Position and velocity follow the current vehicle when the player is driving or riding.
- **Local pad input:** read/write the 24-field native controller snapshot, set the previous-state snapshot, and synchronize horn history.
- **Pad update callback:** a game-thread callback immediately after `CPad::UpdatePads()` and before gameplay consumes the new input.
- **Local player mutation:** position/heading, velocity, health/armour, visibility and collision setters. The handle is resolved again on the game thread for every write.
- **Model streaming:** non-blocking DFF model request and loaded-state query, with an optional priority flag.
- **Model references:** acquire/release leases with unique opaque 64-bit tokens. Each successful acquire adds one native model reference and one TXD reference. For standard skin IDs 0–288 except 7, the lease also retains base player model 7 and its TXD. Release accepts only a live token issued by this host; a lease currently bound to the local player returns `IN_USE`.
- **Local-player model assignment:** assign a loaded `MI_TYPE_PED` clump to the native local player using a matching active model-reference lease. The host deletes the old RW clump, calls the native `CPed::SetModelIndex` path, verifies that the new clump exists and attempts to restore the previous model on failure. Skin changes while the player is in a vehicle return `UNSUPPORTED` until occupant/seat relinking is implemented.
- **Local-player model assignment:** assign a loaded `MI_TYPE_PED` clump to the native local player using a matching active model-reference lease. The host deletes the old RW clump, calls the native `CPed::SetModelIndex` path, verifies that the new clump exists and attempts to restore the previous model on failure. Skin changes while the player is in a vehicle return `UNSUPPORTED` until occupant/seat relinking is implemented.

Remote entity creation/mutation and remote-input slots remain null and their capability bits are not set. Model assignment applies only to the engine-owned local player; it does not create an MTA-managed ped, remote entities or player networking. Task/weapon/animation state and vehicle occupancy are not part of this ABI yet.

## Runtime lifecycle and threading

1. `WinMain` captures the game thread and sets the runtime to `STARTING` after the duplicate-instance check and before game initialization.
2. The first `CGame::Process` call is the ready boundary. It follows `InitialiseGame()`, so the world exists before `on_engine_ready` is delivered. The runtime becomes `READY`, then `RUNNING`.
3. Every `CGame::Process` call updates the frame snapshot and invokes `on_frame_begin` on the game thread, before `CPad::UpdatePads()`.
4. After `CPad::UpdatePads()` completes, the host invokes `on_pad_updated` on the game thread. This is the safe input-injection window before gameplay consumes the pad state.
5. `CGame::Shutdown` sends `on_engine_shutdown` before world teardown. After the callback returns, the host releases any model-reference leases that the consumer did not explicitly release.
5. The WinMain early-exit cleanup and normal process exit both set the host state to `STOPPED`.

Operations that touch engine state are game-thread only. `get_runtime_state` is an atomic state read and may be called from another thread. Callbacks run synchronously on the game thread; the host does not hold a lock while invoking them. A consumer that attaches after the first frame still receives `on_engine_ready` once when it registers the callback.

## Local-player handles and mutation

The local player's handle contains a generation and a stable local-player identifier. It is invalidated when the player object changes, from the player-ped destructor, on game restart and before engine shutdown. The host returns `NOT_READY` when no local player exists and rejects stale handles. No engine pointer crosses the ABI.

The snapshot uses `FindPlayerCoors`, `FindPlayerSpeed` and the current player-focus heading, so a player in a vehicle receives the vehicle's world position and speed.

The transform setter validates every coordinate, maps position through the ped's `Teleport` method and maps the Z rotation component to current/desired heading. The native ped remains upright: non-zero pitch/roll are explicitly rejected rather than ignored. Velocity maps to `CPhysical::SetMoveSpeed`; health and armour map to `CPed::SetHealth/SetArmour`; visibility maps to `CEntity::SetIsVisible`; collision maps to `CEntity::SetUsesCollision`.

## Model streaming and reference leases

Model requests are non-blocking and run on the game thread. The host checks that the game is `READY`/`RUNNING`, streaming has initialized, the id is within the DFF model-info range, a model-info object exists and the model has a CD-image entry before forwarding the request. Only the portable priority flag is exposed; it maps to sa_modern's `STRFLAG_PRIORITY_LOAD`. For standard skin IDs 0–288 other than 7, the host requests base player model 7 first when it is not loaded. A skin lease also retains the native model and TXD references for model 7, preventing the base dependency from streaming out while the skin is active. For standard skin IDs 0–288 other than 7, the host also requests base player model 7 first when it is not loaded, matching the dependency used by the retail MTA model loader.

A request by itself does not pin the model. For persistent ownership, `acquire_model_reference`:

1. validates the model info, CD-image entry and TXD slot;
2. checks that both the model and TXD 16-bit reference counters have room and that a fixed lease slot is available;
3. queues the non-blocking model request;
4. allocates one of the 4096 fixed lease slots, creates a unique token and calls `CBaseModelInfo::AddRef()`, which increments both the model and TXD reference counts.

`release_model_reference` accepts only a live token from the host, calls `CBaseModelInfo::RemoveRef()` once for the requested model and, when needed, once for the retained base player model 7. It invalidates that token. Releasing an unknown or already released token returns `INVALID_HANDLE`; releasing the lease currently bound to the local player returns `IN_USE`. When another model is successfully assigned, the old token becomes releasable. All remaining leases are released during engine shutdown after the consumer's shutdown callback. A token never contains or exposes a model pointer.

`set_local_player_model` requires `LOCAL_PLAYER`, `STREAMING`, `MODEL_REFERENCES` and `LOCAL_PLAYER_MODEL_ASSIGNMENT`. It only accepts a matching active lease for a loaded ped model with an RW clump. For standard skin IDs 0–288 except 7, it also waits until base model 7 has a loaded RW clump; the skin lease already holds model 7 and its TXD alive. It deletes the old RW object before calling `CPed::SetModelIndex`, verifies the replacement clump and attempts to restore the previous model if creation fails. It does not expose a raw ped pointer. It refuses to change skins while the player is in a vehicle because seat/occupant relinking is not implemented yet.

## ABI compatibility

The API table is append-only within ABI v1. The MTA-side validator checks `struct_size` before reading optional function slots and checks that every advertised capability has all of its required functions. An older, shorter v1 table can still be used for capabilities whose fields it contains. The shared host and consumer struct definitions must keep the same field order.

## Build integration and remaining work

The host implementation is compiled into the Windows target by `ide/vs2025/gtasa.vcxproj`. The Linux/macOS CMake build discovers new `src/` source files automatically.

This milestone does not yet embed MTA Core, implement the 137-method MTA `CGame` interface, provide a concrete `CPlayerPed/CPed` adapter that consumes `set_local_player_model`, create remote entities, or connect networking/resource synchronization. The native host can change the existing single-player ped's model, but the MTA client does not yet call that operation. The ABI is a host bridge foundation, not a playable MTA client.


## Local-player gameplay flags

The existing `MtaSaModernEntityState::flags` field defines three additive v1 bits:

- `MTA_SAMODERN_ENTITY_FLAG_IN_VEHICLE`: native ped's in-vehicle flag.
- `MTA_SAMODERN_ENTITY_FLAG_AIMING_GUN`: native ped's aiming-gun flag.
- `MTA_SAMODERN_ENTITY_FLAG_DEAD`: native ped is in the dead state or its health is non-positive.
- `MTA_SAMODERN_ENTITY_FLAG_DETONATOR_EQUIPPED`: current weapon slot is the detonator slot (12).
- `MTA_SAMODERN_ENTITY_FLAG_ENTERING_VEHICLE`: ped state is `PED_ENTER_CAR`, `PED_CARJACK`, or `PED_STEAL_CAR`.

These flags are a deliberately small snapshot of gameplay context. They do not expose weapon slot, vehicle-entry task type, secondary task state, or controller configuration. Consumers must not infer those missing values from these bits.
