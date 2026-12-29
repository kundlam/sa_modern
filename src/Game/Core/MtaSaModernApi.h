/*
 * MTA ↔ sa_modern host ABI
 *
 * Versioned C ABI shared by the x64 MTA client and sa_modern host. ABI v1
 * advertises lifecycle/frame callbacks, local-player snapshots/mutation,
 * non-blocking DFF streaming, leased model/TXD references, and lease-backed
 * local-player ped-model assignment. Remote entity creation/mutation and
 * remote-input entries remain unavailable.
 *
 * C ABI only: fixed-width scalars, caller-owned structs and opaque handles.
 * Never pass sa_modern C++ objects, RenderWare types, std:: types, or engine
 * pointers across this boundary.
 */
#pragma once

#include <stdint.h>

#if defined(_WIN32)
#  define MTA_SAMODERN_CALL __cdecl
#  if defined(MTA_SAMODERN_HOST_BUILD)
#    define MTA_SAMODERN_EXPORT __declspec(dllexport)
#  else
#    define MTA_SAMODERN_EXPORT
#  endif
#else
#  define MTA_SAMODERN_CALL
#  define MTA_SAMODERN_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MTA_SAMODERN_ABI_VERSION 2u
#define MTA_SAMODERN_GET_API_SYMBOL "MTA_SaModern_GetApi"

typedef int32_t MtaSaModernResult;

enum MtaSaModernResultCode {
    MTA_SAMODERN_OK = 0,
    MTA_SAMODERN_UNSUPPORTED = 1,
    MTA_SAMODERN_NOT_READY = 2,
    MTA_SAMODERN_INVALID_ARGUMENT = 3,
    MTA_SAMODERN_INVALID_HANDLE = 4,
    MTA_SAMODERN_WRONG_THREAD = 5,
    MTA_SAMODERN_OUT_OF_MEMORY = 6,
    MTA_SAMODERN_FAILED = 7,
    MTA_SAMODERN_IN_USE = 8
};

typedef uint64_t MtaSaModernEntityHandle;
typedef uint64_t MtaSaModernModelReferenceHandle;

#define MTA_SAMODERN_INVALID_ENTITY ((MtaSaModernEntityHandle)0)
#define MTA_SAMODERN_INVALID_MODEL_REFERENCE ((MtaSaModernModelReferenceHandle)0)

enum MtaSaModernCapability {
    MTA_SAMODERN_CAP_LIFECYCLE       = (uint64_t)1 << 0,
    MTA_SAMODERN_CAP_FRAME_CALLBACKS = (uint64_t)1 << 1,
    MTA_SAMODERN_CAP_LOCAL_PLAYER    = (uint64_t)1 << 2,
    MTA_SAMODERN_CAP_REMOTE_ENTITIES = (uint64_t)1 << 3,
    MTA_SAMODERN_CAP_STREAMING       = (uint64_t)1 << 4,
    MTA_SAMODERN_CAP_REMOTE_INPUT    = (uint64_t)1 << 5,
    MTA_SAMODERN_CAP_LOCAL_PLAYER_MUTATION = (uint64_t)1 << 6,
    MTA_SAMODERN_CAP_MODEL_REFERENCES = (uint64_t)1 << 7,
    MTA_SAMODERN_CAP_LOCAL_PLAYER_MODEL_ASSIGNMENT = (uint64_t)1 << 8,
        MTA_SAMODERN_CAP_LOCAL_PAD_INPUT = (uint64_t)1 << 9,
        MTA_SAMODERN_CAP_PAD_UPDATE_CALLBACK = (uint64_t)1 << 10,
    MTA_SAMODERN_CAP_CONTROLLER_CONFIG = (uint64_t)1 << 11,
    MTA_SAMODERN_CAP_GAME_STATE = (uint64_t)1 << 12
};

enum MtaSaModernModelRequestFlag {
    MTA_SAMODERN_MODEL_REQUEST_PRIORITY = (uint32_t)1 << 0
};

enum MtaSaModernEntityKind {
    MTA_SAMODERN_ENTITY_PED = 1,
    MTA_SAMODERN_ENTITY_VEHICLE = 2,
    MTA_SAMODERN_ENTITY_OBJECT = 3
};

enum MtaSaModernEntityFlag {
    MTA_SAMODERN_ENTITY_FLAG_IN_VEHICLE = (uint32_t)1 << 0,
    MTA_SAMODERN_ENTITY_FLAG_AIMING_GUN = (uint32_t)1 << 1,
    MTA_SAMODERN_ENTITY_FLAG_DEAD = (uint32_t)1 << 2,
    MTA_SAMODERN_ENTITY_FLAG_DETONATOR_EQUIPPED = (uint32_t)1 << 3,
    MTA_SAMODERN_ENTITY_FLAG_ENTERING_VEHICLE = (uint32_t)1 << 4
};

enum MtaSaModernRuntimeState {
    MTA_SAMODERN_STATE_STARTING = 0,
    MTA_SAMODERN_STATE_READY = 1,
    MTA_SAMODERN_STATE_RUNNING = 2,
    MTA_SAMODERN_STATE_STOPPING = 3,
    MTA_SAMODERN_STATE_STOPPED = 4,
    MTA_SAMODERN_STATE_FAILED = 5
};

typedef struct MtaSaModernVec3 {
    float x;
    float y;
    float z;
} MtaSaModernVec3;

typedef struct MtaSaModernTransform {
    MtaSaModernVec3 position;
    /* Euler angles in radians: X=pitch, Y=roll, Z=heading. */
    MtaSaModernVec3 rotation;
} MtaSaModernTransform;

typedef struct MtaSaModernFrameInfo {
    uint32_t struct_size;
    uint32_t reserved;
    uint64_t frame_number;
    double delta_seconds;
    double elapsed_seconds;
} MtaSaModernFrameInfo;

typedef struct MtaSaModernEntityCreateInfo {
    uint32_t struct_size;
    uint32_t kind;
    uint32_t model_id;
    uint32_t flags;
    MtaSaModernTransform transform;
} MtaSaModernEntityCreateInfo;

typedef struct MtaSaModernControllerState {
    int16_t left_stick_x, left_stick_y, right_stick_x, right_stick_y;
    int16_t left_shoulder1, left_shoulder2, right_shoulder1, right_shoulder2;
    int16_t dpad_up, dpad_down, dpad_left, dpad_right;
    int16_t start, select, button_square, button_triangle;
    int16_t button_cross, button_circle, shock_button_l, shock_button_r;
    int16_t chat_indicated, ped_walk, vehicle_mouse_look, radio_track_skip;
} MtaSaModernControllerState;

typedef struct MtaSaModernEntityState {
    uint32_t struct_size;
    uint32_t kind;
    uint32_t model_id;
    uint32_t flags;
    MtaSaModernTransform transform;
    MtaSaModernVec3 velocity;
    float health;
    float armour;
} MtaSaModernEntityState;

typedef struct MtaSaModernRemoteInput {
    uint32_t struct_size;
    uint32_t buttons;
    float move_x;
    float move_y;
    float look_x;
    float look_y;
    uint32_t weapon_id;
    uint32_t reserved;
} MtaSaModernRemoteInput;

typedef void (MTA_SAMODERN_CALL *MtaSaModernEngineReadyCallback)(void* user);
typedef void (MTA_SAMODERN_CALL *MtaSaModernFrameCallback)(
    void* user, const MtaSaModernFrameInfo* frame);
typedef void (MTA_SAMODERN_CALL *MtaSaModernEngineShutdownCallback)(void* user);

typedef struct MtaSaModernCallbacks {
    uint32_t struct_size;
    uint32_t reserved;
    MtaSaModernEngineReadyCallback on_engine_ready;
    MtaSaModernFrameCallback on_frame_begin;
    MtaSaModernFrameCallback on_before_render;
    MtaSaModernEngineShutdownCallback on_engine_shutdown;
    MtaSaModernFrameCallback on_pad_updated;
} MtaSaModernCallbacks;

enum MtaSaModernGameStateFlag {
    MTA_SAMODERN_GAME_STATE_FRONTEND = 1u << 0,
    MTA_SAMODERN_GAME_STATE_MENU_OPEN = 1u << 1,
    MTA_SAMODERN_GAME_STATE_LOCAL_PLAYER = 1u << 2,
    MTA_SAMODERN_GAME_STATE_GAMEPLAY_ACTIVE = 1u << 3,
    MTA_SAMODERN_GAME_STATE_CUTSCENE = 1u << 4,
    MTA_SAMODERN_GAME_STATE_PAUSED = 1u << 5
};

typedef struct MtaSaModernApi {
    uint32_t struct_size;
    uint32_t abi_version;
    uint64_t capabilities;
    void* context;

    MtaSaModernResult (MTA_SAMODERN_CALL *get_runtime_state)(
        void* context, uint32_t* state_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_callbacks)(
        void* context, const MtaSaModernCallbacks* callbacks, void* user);
    MtaSaModernResult (MTA_SAMODERN_CALL *get_frame_info)(
        void* context, MtaSaModernFrameInfo* frame_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_world_paused)(
        void* context, int32_t paused);

    MtaSaModernResult (MTA_SAMODERN_CALL *get_local_player)(
        void* context, MtaSaModernEntityHandle* entity_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *create_entity)(
        void* context, const MtaSaModernEntityCreateInfo* create_info,
        MtaSaModernEntityHandle* entity_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *destroy_entity)(
        void* context, MtaSaModernEntityHandle entity);
    MtaSaModernResult (MTA_SAMODERN_CALL *get_entity_state)(
        void* context, MtaSaModernEntityHandle entity,
        MtaSaModernEntityState* state_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_entity_transform)(
        void* context, MtaSaModernEntityHandle entity,
        const MtaSaModernTransform* transform);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_entity_velocity)(
        void* context, MtaSaModernEntityHandle entity,
        const MtaSaModernVec3* velocity);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_entity_health)(
        void* context, MtaSaModernEntityHandle entity, float health,
        float armour);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_entity_visible)(
        void* context, MtaSaModernEntityHandle entity, int32_t visible);

    MtaSaModernResult (MTA_SAMODERN_CALL *request_model)(
        void* context, uint32_t model_id, uint32_t flags);
    MtaSaModernResult (MTA_SAMODERN_CALL *is_model_loaded)(
        void* context, uint32_t model_id, int32_t* loaded_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_remote_input)(
        void* context, MtaSaModernEntityHandle ped,
        const MtaSaModernRemoteInput* input);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_entity_uses_collision)(
        void* context, MtaSaModernEntityHandle entity, int32_t enabled);
    MtaSaModernResult (MTA_SAMODERN_CALL *acquire_model_reference)(
        void* context, uint32_t model_id, uint32_t flags,
        MtaSaModernModelReferenceHandle* reference_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *release_model_reference)(
        void* context, MtaSaModernModelReferenceHandle reference);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_local_player_model)(
        void* context, MtaSaModernEntityHandle player, uint32_t model_id,
        MtaSaModernModelReferenceHandle model_reference);
    MtaSaModernResult (MTA_SAMODERN_CALL *get_local_pad_state)(
        void* context, MtaSaModernControllerState* state_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_local_pad_state)(
        void* context, const MtaSaModernControllerState* state);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_local_pad_previous_state)(
        void* context, const MtaSaModernControllerState* state);
    MtaSaModernResult (MTA_SAMODERN_CALL *set_local_pad_horn_state)(void* context, int32_t active);
    MtaSaModernResult (MTA_SAMODERN_CALL *get_controller_key)(
        void* context, uint32_t action, uint32_t controller_type,
        int32_t* key_out);
    MtaSaModernResult (MTA_SAMODERN_CALL *get_game_state)(
        void* context, uint32_t* flags_out);
} MtaSaModernApi;

/*
 * Export this function from the sa_modern executable. Callers resolve it from
 * the executable module at runtime, check abi_version and struct_size, then
 * use only function pointers present within the returned table.
 */
MTA_SAMODERN_EXPORT const MtaSaModernApi* MTA_SAMODERN_CALL
MTA_SaModern_GetApi(uint32_t requested_abi_version,
                    uint32_t caller_struct_size);

typedef const MtaSaModernApi* (MTA_SAMODERN_CALL *MtaSaModernGetApiFn)(
    uint32_t requested_abi_version, uint32_t caller_struct_size);

#ifdef __cplusplus
} /* extern "C" */
#endif
