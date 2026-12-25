// Farpoint: the bridge between the WaveRT streams and the host service (../../farpoint_audio_uapi.h).
#pragma once

#include <ntddk.h>

// The control device the host opens (\\.\FarpointAudio, SYSTEM and Administrators only); created with the
// adapter, deleted when it goes. DriverEntry routes the control device's IRPs (FpHookDispatch).
NTSTATUS FpCtlCreate(_In_ PDRIVER_OBJECT driver);
VOID FpCtlDelete();
VOID FpHookDispatch(_In_ PDRIVER_OBJECT driver);

// From the streams (any IRQL up to DISPATCH_LEVEL).
VOID FpRenderFormat(ULONG rate, ULONG channels, ULONG bits, BOOLEAN is_float);
VOID FpCaptureFormat(ULONG rate, ULONG channels, ULONG bits, BOOLEAN is_float);
VOID FpRenderWrite(_In_reads_bytes_(n) const UCHAR* p, ULONG n);   // what Windows played: to the host
VOID FpCaptureRead(_Out_writes_bytes_(n) UCHAR* p, ULONG n);       // the microphone: from the host (or silence)
VOID FpStreamRunning(BOOLEAN capture, BOOLEAN running);
