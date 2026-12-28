#pragma once

class CPlayerPed;

// The MTA host bridge is process-owned by sa_modern. These entry points are
// called from WinMain and the game's main thread only.
void MtaSaModernHostInitialize();
void MtaSaModernHostOnFrameBegin();
void MtaSaModernHostOnEngineShutdown();
void MtaSaModernHostInvalidateLocalPlayer();
void MtaSaModernHostOnPlayerPedDestroyed(const CPlayerPed *player);
void MtaSaModernHostInvalidateLocalPlayer();
void MtaSaModernHostShutdown();
