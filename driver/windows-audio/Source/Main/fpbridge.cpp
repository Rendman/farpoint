// Farpoint: the WaveRT streams' audio to and from the host service through one shared region the host
// owns (see ../../farpoint_audio_uapi.h): IOCTL_FP_AUDIO_MAP's buffer, locked by the I/O manager and kept
// mapped while the request stays pending; the host closing or exiting ends it (cancel / cleanup), and the
// streams carry on with nobody there (speakers dropped, microphone silent).
#include <ntddk.h>
#include <wdmsec.h>

#include "fpbridge.h"
#include "../../farpoint_audio_uapi.h"

namespace {

PDEVICE_OBJECT g_ctl = nullptr;
KSPIN_LOCK g_lock;                     // guards g_shm and g_irp
fp_audio_shared* g_shm = nullptr;      // (non-paged: the request's locked pages, mapped in system space)
PIRP g_irp = nullptr;
PDRIVER_DISPATCH g_pc[IRP_MJ_MAXIMUM_FUNCTION + 1] = {};
struct Fmt { ULONG rate, channels, bits; BOOLEAN is_float; };
Fmt g_render = {48000, 2, 16, FALSE}, g_capture = {48000, 2, 32, FALSE};
LONG g_render_running = 0, g_capture_running = 0;

// {7E2A1E4B-3C1D-4F7E-9A60-466172706F01}: the control device's class (IoCreateDeviceSecure wants one).
const GUID kCtlClass = {0x7e2a1e4b, 0x3c1d, 0x4f7e, {0x9a, 0x60, 0x46, 0x61, 0x72, 0x70, 0x6f, 0x01}};

void fill_header(fp_audio_shared* sh) {
    sh->version = FP_AUDIO_VERSION;
    sh->size = FP_AUDIO_MAP_SIZE;
    sh->render.rate = g_render.rate; sh->render.channels = g_render.channels;
    sh->render.bits = g_render.bits; sh->render.is_float = g_render.is_float;
    sh->capture.rate = g_capture.rate; sh->capture.channels = g_capture.channels;
    sh->capture.bits = g_capture.bits; sh->capture.is_float = g_capture.is_float;
    sh->render_running = g_render_running;
    sh->capture_running = g_capture_running;
}

// Takes the pending request out (under g_lock), or null.
PIRP take_irp() {
    PIRP irp = g_irp;
    g_irp = nullptr;
    g_shm = nullptr;
    return irp;
}

#pragma code_seg()
VOID cancel_map(_Inout_ PDEVICE_OBJECT, _Inout_ _IRQL_uses_cancel_ PIRP irp) {
    IoReleaseCancelSpinLock(irp->CancelIrql);
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    if (g_irp == irp) take_irp();
    KeReleaseSpinLock(&g_lock, old);
    irp->IoStatus.Status = STATUS_CANCELLED;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

NTSTATUS complete(PIRP irp, NTSTATUS st, ULONG_PTR info = 0) {
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

NTSTATUS ctl_ioctl(PIRP irp) {
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    if (s->Parameters.DeviceIoControl.IoControlCode != IOCTL_FP_AUDIO_MAP) return complete(irp, STATUS_INVALID_DEVICE_REQUEST);
    if (s->Parameters.DeviceIoControl.OutputBufferLength < FP_AUDIO_MAP_SIZE || !irp->MdlAddress)
        return complete(irp, STATUS_BUFFER_TOO_SMALL);
    auto* sh = static_cast<fp_audio_shared*>(MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute));
    if (!sh) return complete(irp, STATUS_INSUFFICIENT_RESOURCES);
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    if (g_irp) {
        KeReleaseSpinLock(&g_lock, old);
        return complete(irp, STATUS_DEVICE_BUSY);   // (one host at a time)
    }
    RtlZeroMemory(sh, FP_AUDIO_HEADER_BYTES);
    fill_header(sh);
    IoMarkIrpPending(irp);
    IoSetCancelRoutine(irp, cancel_map);
    if (irp->Cancel && IoSetCancelRoutine(irp, nullptr)) {   // cancelled before we could keep it
        KeReleaseSpinLock(&g_lock, old);
        complete(irp, STATUS_CANCELLED);
        return STATUS_PENDING;
    }
    g_irp = irp;
    g_shm = sh;
    KeReleaseSpinLock(&g_lock, old);
    return STATUS_PENDING;
}

// The host closed its handle: the region goes back with the request.
void ctl_cleanup() {
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    PIRP irp = g_irp;
    if (irp && IoSetCancelRoutine(irp, nullptr) == nullptr) irp = nullptr;   // (its cancel routine is running)
    else if (irp) take_irp();
    KeReleaseSpinLock(&g_lock, old);
    if (irp) complete(irp, STATUS_SUCCESS);
}

NTSTATUS dispatch(PDEVICE_OBJECT dev, PIRP irp) {
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    if (!g_ctl || dev != g_ctl) return g_pc[s->MajorFunction](dev, irp);   // the audio device: port class
    switch (s->MajorFunction) {
    case IRP_MJ_CREATE:
    case IRP_MJ_CLOSE:
        return complete(irp, STATUS_SUCCESS);
    case IRP_MJ_CLEANUP:
        ctl_cleanup();
        return complete(irp, STATUS_SUCCESS);
    case IRP_MJ_DEVICE_CONTROL:
        return ctl_ioctl(irp);
    default:
        return complete(irp, STATUS_INVALID_DEVICE_REQUEST);
    }
}

}  // namespace

#pragma code_seg("PAGE")
NTSTATUS FpCtlCreate(_In_ PDRIVER_OBJECT driver) {
    PAGED_CODE();
    if (g_ctl) return STATUS_SUCCESS;
    KeInitializeSpinLock(&g_lock);
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Device\\FarpointAudio");
    UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\Global\\FarpointAudio");
    UNICODE_STRING sddl = RTL_CONSTANT_STRING(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    PDEVICE_OBJECT d = nullptr;
    NTSTATUS st = IoCreateDeviceSecure(driver, 0, &name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &sddl,
                                       &kCtlClass, &d);
    if (!NT_SUCCESS(st)) return st;
    st = IoCreateSymbolicLink(&link, &name);
    if (!NT_SUCCESS(st)) { IoDeleteDevice(d); return st; }
    d->Flags |= DO_DIRECT_IO;
    d->Flags &= ~DO_DEVICE_INITIALIZING;
    g_ctl = d;
    return STATUS_SUCCESS;
}

VOID FpCtlDelete() {
    PAGED_CODE();
    if (!g_ctl) return;
    ctl_cleanup();
    UNICODE_STRING link = RTL_CONSTANT_STRING(L"\\DosDevices\\Global\\FarpointAudio");
    IoDeleteSymbolicLink(&link);
    IoDeleteDevice(g_ctl);
    g_ctl = nullptr;
}

#pragma code_seg("INIT")
VOID FpHookDispatch(_In_ PDRIVER_OBJECT driver) {
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) {
        if (i == IRP_MJ_PNP || i == IRP_MJ_POWER) continue;   // (the control device gets none of these)
        g_pc[i] = driver->MajorFunction[i];
        driver->MajorFunction[i] = dispatch;
    }
}

#pragma code_seg()
VOID FpRenderFormat(ULONG rate, ULONG channels, ULONG bits, BOOLEAN is_float) {
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    g_render = {rate, channels, bits, is_float};
    if (g_shm) fill_header(g_shm);
    KeReleaseSpinLock(&g_lock, old);
}

VOID FpCaptureFormat(ULONG rate, ULONG channels, ULONG bits, BOOLEAN is_float) {
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    g_capture = {rate, channels, bits, is_float};
    if (g_shm) fill_header(g_shm);
    KeReleaseSpinLock(&g_lock, old);
}

VOID FpStreamRunning(BOOLEAN capture, BOOLEAN running) {
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    (capture ? g_capture_running : g_render_running) = running ? 1 : 0;
    if (g_shm) {
        g_shm->render_running = g_render_running;
        g_shm->capture_running = g_capture_running;
    }
    KeReleaseSpinLock(&g_lock, old);
}

VOID FpRenderWrite(_In_reads_bytes_(n) const UCHAR* p, ULONG n) {
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    if (fp_audio_shared* sh = g_shm) {
        UCHAR* ring = FP_AUDIO_RENDER_DATA(sh);
        LONG64 w = sh->render.write;
        while (n) {
            ULONG off = ULONG(w % FP_AUDIO_RING_BYTES);
            ULONG run = min(n, FP_AUDIO_RING_BYTES - off);
            RtlCopyMemory(ring + off, p, run);
            p += run;
            n -= run;
            w += run;
        }
        KeMemoryBarrier();
        sh->render.write = w;   // (the host reads up to here)
    }
    KeReleaseSpinLock(&g_lock, old);
}

VOID FpCaptureRead(_Out_writes_bytes_(n) UCHAR* p, ULONG n) {
    KIRQL old;
    KeAcquireSpinLock(&g_lock, &old);
    fp_audio_shared* sh = g_shm;
    if (!sh) {
        KeReleaseSpinLock(&g_lock, old);
        RtlZeroMemory(p, n);
        return;
    }
    LONG64 w = sh->capture.write, r = sh->capture.read;
    ULONG frame = g_capture.channels * (g_capture.bits / 8);
    LONG64 max_bytes = LONG64(g_capture.rate) * FP_AUDIO_CAPTURE_MAX_MS / 1000 * frame;
    if (w - r > max_bytes + LONG64(n)) r = w - max_bytes;   // too much queued: skip ahead (delay bounded)
    if (r > w || w - r > FP_AUDIO_RING_BYTES) r = w;          // (nonsense from the host: start over)
    if (frame) r -= r % frame;
    const UCHAR* ring = FP_AUDIO_CAPTURE_DATA(sh);
    ULONG got = 0;
    while (got < n && r < w) {
        ULONG off = ULONG(r % FP_AUDIO_RING_BYTES);
        ULONG run = ULONG(min(LONG64(n - got), min(LONG64(FP_AUDIO_RING_BYTES - off), w - r)));
        RtlCopyMemory(p + got, ring + off, run);
        got += run;
        r += run;
    }
    if (got < n) {   // ran dry: silence
        RtlZeroMemory(p + got, n - got);
        sh->capture.dropped += n - got;
    }
    sh->capture.read = r;
    KeReleaseSpinLock(&g_lock, old);
}
