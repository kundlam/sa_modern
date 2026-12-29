# Optional MTA x64 game-module bootstrap

The standalone executable can optionally load the first x64 MTA game-module DLL in-process. This is an integration probe for the versioned `MTA_SaModern_GetApi` host boundary; it is not yet a playable MTA client.

## Build the module

Build the `dev/x64-client-port` branch of `kundlam/mtasa-blue` with the Windows x64 platform. The Premake workspace includes the `Game SA Modern` shared-library target and writes `game_sa_modern.dll` to the normal MTA `Bin/mta` output directory.

The DLL must be built as x64 and must match the host ABI version. Do not copy the retail x86 `game_sa.dll`; this is a separate module.

## Load it from sa_modern

Set the environment variable `MTA_SAMODERN_MODULE` to the full path of `game_sa_modern.dll` before starting sa_modern. For example, in a Windows command prompt:

```bat
set MTA_SAMODERN_MODULE=C:\path\to\Bin\mta\game_sa_modern.dll
sa_modern.exe
```

If the variable is unset, the standalone game starts normally and the optional MTA module remains disabled. If the DLL cannot be loaded or cannot attach to the host API, the failure is written to the port log and standalone gameplay continues.

The module is started after the host API is initialized and before the first game frame. It registers lifecycle/frame callbacks. On normal exit and early startup exits, the module is stopped before host shutdown and unloaded only after its callback registration has been detached.

## Automated x64 verification

The `Build sa_modern x64 MTA host bridge` workflow builds and links the Windows x64 host executable, verifies that `MTA_SaModern_GetApi` is present in the linked symbol table, and uploads the executable/PDB/symbol list. It then checks out the matching `kundlam/mtasa-blue:dev/x64-client-port` branch, builds the real `game_sa_modern.dll` target through the ABI CMake project, and runs its C ABI, module export, and module-client tests. This keeps both sides of the bridge under one Windows x64 integration run.

## What this proves

- The executable can load the x64 MTA game-module DLL in its own process.
- The module can resolve and validate the versioned host API export.
- The module can register and detach lifecycle/frame callbacks.
- The integration does not require the retail x86 game adapter or its fixed-address hooks.

## What it does not prove

- The MTA Core is not embedded or started by this module.
- The module does not implement the 137-method MTA `CGame` interface.
- No local-player `CPlayerPed/CClientPed` adapter, remote entities, network synchronization, resources, or playable multiplayer session exists yet.
- Rendering is not redirected through the MTA renderer; the existing sa_modern Vulkan path remains unchanged.
