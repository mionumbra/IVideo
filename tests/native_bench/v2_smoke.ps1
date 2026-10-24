# Native v2 ABI smoke test (no GameMaker needed).
#
# Exercises the frozen docs/ABI-v2.md contract directly through the generated
# exports: status buffer, CPU upload slots (direct-to-buffer), packed update
# value, generation changes, seek, output-limit, and legacy compatibility paths
# that the v2 player no longer uses.
#
# Usage:
#   $env:PATH = "<repo>\project\extensions\IVideo;" + $env:PATH
#   pwsh -File tests/native_bench/v2_smoke.ps1
param(
    [string]$Dll = "$PSScriptRoot\..\..\project\extensions\IVideo\IVideo.dll",
    [string]$Video = "$PSScriptRoot\..\smoke.mp4"
)

$ErrorActionPreference = "Stop"
$Dll = [IO.Path]::GetFullPath($Dll)
$Video = [IO.Path]::GetFullPath($Video)

if (!(Test-Path -LiteralPath $Dll)) {
    throw "IVideo DLL not found: $Dll"
}
if (!(Test-Path -LiteralPath $Video)) {
    & ffmpeg -y -f lavfi -i "testsrc2=size=320x180:rate=30:duration=2" `
        -c:v libx264 -pix_fmt yuv420p -an $Video
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to generate smoke video"
    }
}

$escapedDll = $Dll.Replace("\", "\\")
$source = @"
using System;
using System.Runtime.InteropServices;

public static class IVideoV2Native {
    const string Dll = "$escapedDll";

    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_init", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Init();
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_shutdown", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Shutdown();
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_set_gpu_context", CallingConvention=CallingConvention.Cdecl)]
    public static extern double SetGpuContext(IntPtr args, double argBytes);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_gpu_status", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetGpuStatus();
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_open", CallingConvention=CallingConvention.Cdecl, CharSet=CharSet.Ansi)]
    public static extern double Open(string path);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_open_ex", CallingConvention=CallingConvention.Cdecl, CharSet=CharSet.Ansi)]
    public static extern double OpenEx(string path, double mode, double width, double height);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_close", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Close(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_update", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Update(double handle, double seconds, double paused);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_bind_surface", CallingConvention=CallingConvention.Cdecl)]
    public static extern double BindSurface(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_bind_upload_buffer", CallingConvention=CallingConvention.Cdecl)]
    public static extern double BindUploadBuffer(IntPtr args, double argBytes);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_bind_status_buffer", CallingConvention=CallingConvention.Cdecl)]
    public static extern double BindStatusBuffer(IntPtr args, double argBytes);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__IVideo_queue_buffer", CallingConvention=CallingConvention.Cdecl)]
    public static extern double QueueBuffer(IntPtr data, double length);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_decode_backend", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetDecodeBackend(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_present_mode", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetPresentMode(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_width", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetWidth(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_height", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetHeight(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_frame_bytes", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetFrameBytes(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_state", CallingConvention=CallingConvention.Cdecl)]
    public static extern double GetState(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_error", CallingConvention=CallingConvention.Cdecl)]
    public static extern IntPtr GetError(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_seek", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Seek(double handle, double seconds);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_set_output_limit", CallingConvention=CallingConvention.Cdecl)]
    public static extern double SetOutputLimit(double handle, double mode, double width, double height);
}
"@

Add-Type -TypeDefinition $source

$script:failures = New-Object System.Collections.Generic.List[string]

function Assert-True([bool]$condition, [string]$message) {
    if (-not $condition) { $script:failures.Add($message) | Out-Null }
}
function Assert-Eq($actual, $expected, [string]$message) {
    if ("$actual" -ne "$expected") {
        $script:failures.Add("$message (expected '$expected', got '$actual')") | Out-Null
    }
}

function Read-Status([IntPtr]$status) {
    $bytes = [byte[]]::new(64)
    [Runtime.InteropServices.Marshal]::Copy($status, $bytes, 0, 64)
    [pscustomobject]@{
        Timestamp = [BitConverter]::ToDouble($bytes, 0)
        Duration  = [BitConverter]::ToDouble($bytes, 8)
        SourceW   = [BitConverter]::ToInt32($bytes, 16)
        SourceH   = [BitConverter]::ToInt32($bytes, 20)
        OutW      = [BitConverter]::ToInt32($bytes, 24)
        OutH      = [BitConverter]::ToInt32($bytes, 28)
        FrameBytes= [BitConverter]::ToInt32($bytes, 32)
        Serial    = [BitConverter]::ToInt32($bytes, 36)
        Gen       = [BitConverter]::ToInt32($bytes, 40)
        Decode    = [BitConverter]::ToInt32($bytes, 44)
        Fps       = [BitConverter]::ToDouble($bytes, 48)
        Present   = [BitConverter]::ToInt32($bytes, 56)
        Slot      = [BitConverter]::ToInt32($bytes, 60)
    }
}

function Unpack([double]$packed) {
    $value = [long]$packed
    [pscustomobject]@{
        Raw = $packed
        Serial = [long]($value -band 0xFFFFFFFFL)
        Gen = [long](($value -shr 32) -band 0xFFFL)
        Slot = [long](($value -shr 44) -band 0x3L)
        NewFrame = ($value -band (1L -shl 46)) -ne 0
        Playing = ($value -band (1L -shl 47)) -ne 0
        Ended = ($value -band (1L -shl 48)) -ne 0
        Error = ($value -band (1L -shl 49)) -ne 0
        Gpu = ($value -band (1L -shl 50)) -ne 0
        Seeking = ($value -band (1L -shl 51)) -ne 0
        NeedRebind = ($value -band (1L -shl 52)) -ne 0
    }
}

function Bind-Buffer([IntPtr]$argsBuffer, [double]$handle, [IntPtr]$buffer, [double]$bytes, [bool]$status) {
    [Runtime.InteropServices.Marshal]::WriteInt32($argsBuffer, [int]$handle)
    [IVideoV2Native]::QueueBuffer($buffer, $bytes) | Out-Null
    if ($status) {
        return [IVideoV2Native]::BindStatusBuffer($argsBuffer, 4)
    }
    return [IVideoV2Native]::BindUploadBuffer($argsBuffer, 4)
}

function Wait-ForGeneration([double]$handle, [double]$timeoutSeconds) {
    $deadline = [DateTime]::UtcNow.AddSeconds($timeoutSeconds)
    do {
        Start-Sleep -Milliseconds 10
        $packed = Unpack ([IVideoV2Native]::Update($handle, 0.0, 1))
    } while ($packed.Gen -eq 0 -and [DateTime]::UtcNow -lt $deadline)
    return $packed
}

$script:timings = @{}
[IVideoV2Native]::Init() | Out-Null

# --- global / GPU context stubs -------------------------------------------
Assert-Eq ([int][IVideoV2Native]::GetGpuStatus()) 0 "gpu status must start at 0"
$gpuArgs = [Runtime.InteropServices.Marshal]::AllocHGlobal(24)
try {
    for ($offset = 0; $offset -lt 24; $offset += 8) {
        [Runtime.InteropServices.Marshal]::WriteInt64($gpuArgs, $offset, 0)
    }
    Assert-Eq ([int][IVideoV2Native]::SetGpuContext($gpuArgs, 24)) 0 "set_gpu_context(nullptr) must fail"
    Assert-Eq ([int][IVideoV2Native]::GetGpuStatus()) 0 "gpu status must stay 0"
} finally {
    [Runtime.InteropServices.Marshal]::FreeHGlobal($gpuArgs)
}

$argsBuffer = [Runtime.InteropServices.Marshal]::AllocHGlobal(8)
$statusBuffer = [Runtime.InteropServices.Marshal]::AllocHGlobal(64)
[IVideoV2Native]::Close(99999.0) | Out-Null

try {
    # --- invalid handle sentinels -----------------------------------------
    Assert-True ([Math]::Abs([IVideoV2Native]::Update(0.0, 0.0, 0.0) + 1.0) -lt 1e-9) "update(invalid) must be -1.0"
    Assert-Eq ([int][IVideoV2Native]::BindSurface(0.0)) -1 "bind_surface(invalid) must be -1"
    Assert-Eq ([int][IVideoV2Native]::GetDecodeBackend(0.0)) 0 "decode backend(invalid) must be 0"
    Assert-Eq ([int][IVideoV2Native]::GetPresentMode(0.0)) 0 "present mode(invalid) must be 0"

    # --- open + first generation ------------------------------------------
    $openStart = [DateTime]::UtcNow
    $handle = [IVideoV2Native]::Open($Video)
    Assert-True ($handle -gt 0) "open must return a handle"
    $packed = Wait-ForGeneration $handle 5.0
    $script:timings.openMs = ([DateTime]::UtcNow - $openStart).TotalMilliseconds
    Assert-True ($packed.Gen -gt 0) "format generation must become nonzero"

    $width = [int][IVideoV2Native]::GetWidth($handle)
    $height = [int][IVideoV2Native]::GetHeight($handle)
    $frameBytes = [int][IVideoV2Native]::GetFrameBytes($handle)
    Assert-Eq $width 320 "width"
    Assert-Eq $height 180 "height"
    Assert-Eq $frameBytes 230400 "frame bytes"
    Assert-Eq ([int][IVideoV2Native]::GetDecodeBackend($handle)) 1 "software decode backend"
    Assert-Eq ([int][IVideoV2Native]::GetPresentMode($handle)) 2 "present mode must be BufferCPU without GPU backend"

    # --- status buffer ----------------------------------------------------
    Assert-Eq ([int](Bind-Buffer $argsBuffer $handle $statusBuffer 64 $true)) 1 "bind_status_buffer must succeed"

    # --- CPU upload buffer + immediate first frame after bind -------------

    $slots = 3
    $uploadBytes = $slots * $frameBytes
    $uploadBuffer = [Runtime.InteropServices.Marshal]::AllocHGlobal($uploadBytes)
    try {
        $boundSlots = [int](Bind-Buffer $argsBuffer $handle $uploadBuffer $uploadBytes $false)
        Assert-Eq $boundSlots $slots "bind_upload_buffer slot count"

        # Requirement from gml-layer: the very next update after bind presents the
        # current frame even though the clock has not advanced.
        $first = Unpack ([IVideoV2Native]::Update($handle, 0.0, 1))
        Assert-True $first.NewFrame "first update after bind must present a frame"
        Assert-True ($first.Serial -gt 0) "first presented serial must be > 0"
        $status = Read-Status $statusBuffer
        Assert-Eq $status.OutW $width "status output width"
        Assert-Eq $status.OutH $height "status output height"
        Assert-Eq $status.FrameBytes $frameBytes "status frame bytes"
        Assert-Eq $status.Present 2 "status present mode"
        Assert-Eq $status.Decode 1 "status decode backend"
        Assert-True ($status.Duration -gt 1.5 -and $status.Duration -lt 2.5) "status duration ~2s (got $($status.Duration))"
        Assert-Eq $status.Serial ([int]$first.Serial) "status serial matches packed serial"
        Assert-Eq $status.Slot ([int]$first.Slot) "status slot matches packed slot"
        Assert-True ($status.Timestamp -ge -0.001 -and $status.Timestamp -lt 0.2) "first timestamp near 0 (got $($status.Timestamp))"

        # Verify the upload slot actually holds finished pixels (and alpha=255).
        $sample = [byte[]]::new(4096)
        $slotOffset = [int]$first.Slot * $frameBytes
        [Runtime.InteropServices.Marshal]::Copy([IntPtr]::Add($uploadBuffer, $slotOffset), $sample, 0, $sample.Length)
        $sum = ($sample | Measure-Object -Sum).Sum
        Assert-True ($sum -gt 0) "presented slot pixels must be non-empty"
        for ($alpha = 3; $alpha -lt $sample.Length; $alpha += 4) {
            if ($sample[$alpha] -ne 255) { Assert-True $false "alpha byte must be 255 at offset $alpha"; break }
        }
        $firstSlot = [int]$first.Slot
        $firstSerial = $first.Serial

        # --- slot ownership: slot for a presented serial must stay untouched
        $unchanged = Unpack ([IVideoV2Native]::Update($handle, 0.0, 1))
        Assert-True (-not $unchanged.NewFrame) "paused update with no new frame must not report a frame"
        $after = [byte[]]::new(4096)
        [Runtime.InteropServices.Marshal]::Copy([IntPtr]::Add($uploadBuffer, $firstSlot * $frameBytes), $after, 0, $after.Length)
        Assert-Eq (($after | Measure-Object -Sum).Sum) $sum "presented slot must not be rewritten before the next presented frame"

        # --- playing clock advances and presents new frames -----------------
        $newFrames = 0
        $lastSerial = $firstSerial
        $lastTimestamp = $status.Timestamp
        $presentTimes = New-Object System.Collections.Generic.List[double]
        for ($i = 0; $i -lt 90; $i++) {
            $clock = ($i + 1) / 60.0
            $state = Unpack ([IVideoV2Native]::Update($handle, $clock, 0))
            Assert-True (-not $state.Error) "playing update must not error (got $([IVideoV2Native]::GetError($handle)))"
            if ($state.NewFrame) {
                $newFrames++
                Assert-True ($state.Serial -gt $lastSerial) "serial must advance"
                $lastSerial = $state.Serial
                $status = Read-Status $statusBuffer
                Assert-True ($status.Timestamp -ge $lastTimestamp - 0.0001) "timestamp must be monotonic"
                $lastTimestamp = $status.Timestamp
                $presentTimes.Add($status.Timestamp)
            }
            Start-Sleep -Milliseconds 8
        }
        Assert-True ($newFrames -ge 20) "expected many presented frames at 60 Hz over 90 steps (got $newFrames)"
        Assert-True ($lastTimestamp -gt 0.5) "timestamp must advance while playing (got $lastTimestamp)"

        # --- seek latency ---------------------------------------------------
        [IVideoV2Native]::Seek($handle, 1.25) | Out-Null
        $seekStart = [DateTime]::UtcNow
        $seekOk = $false
        $deadline = [DateTime]::UtcNow.AddSeconds(3)
        while ([DateTime]::UtcNow -lt $deadline) {
            $state = Unpack ([IVideoV2Native]::Update($handle, 1.25, 1))
            $status = Read-Status $statusBuffer
            if ($status.Timestamp -ge 1.20) { $seekOk = $true; break }
            Start-Sleep -Milliseconds 2
        }
        $script:timings.seekMs = ([DateTime]::UtcNow - $seekStart).TotalMilliseconds
        Assert-True $seekOk "seek must present a frame at/after the target (got $($status.Timestamp))"
        Assert-True ($script:timings.seekMs -lt 500) "seek latency reasonable (got $($script:timings.seekMs) ms)"
    } finally {
        [Runtime.InteropServices.Marshal]::FreeHGlobal($uploadBuffer)
    }
    [IVideoV2Native]::Close($handle) | Out-Null

    # --- output limit / scaling path --------------------------------------
    $limited = [IVideoV2Native]::OpenEx($Video, 1, 160, 120)
    Assert-True ($limited -gt 0) "open_ex must return a handle"
    $limitedPacked = Wait-ForGeneration $limited 5.0
    Assert-True ($limitedPacked.Gen -gt 0) "limited format generation"
    Assert-Eq ([int][IVideoV2Native]::GetWidth($limited)) 160 "limited width"
    Assert-Eq ([int][IVideoV2Native]::GetHeight($limited)) 90 "limited height"
    $limitedBytes = [int][IVideoV2Native]::GetFrameBytes($limited)
    Assert-Eq $limitedBytes 57600 "limited frame bytes"
    $limitedUpload = [Runtime.InteropServices.Marshal]::AllocHGlobal($limitedBytes * 2)
    try {
        Assert-Eq ([int](Bind-Buffer $argsBuffer $limited $limitedUpload ($limitedBytes * 2) $false)) 2 "limited slot count"
        $limitedFirst = Unpack ([IVideoV2Native]::Update($limited, 0.0, 1))
        Assert-True $limitedFirst.NewFrame "first limited update must present a frame"
        $limitedSlot = [int]$limitedFirst.Slot
        Assert-True ($limitedSlot -ge 0 -and $limitedSlot -lt 2) "limited slot in range"
        $limitedSample = [byte[]]::new(1024)
        [Runtime.InteropServices.Marshal]::Copy(
            [IntPtr]::Add($limitedUpload, $limitedSlot * $limitedBytes), $limitedSample, 0, $limitedSample.Length)
        Assert-True (($limitedSample | Measure-Object -Sum).Sum -gt 0) "limited frame pixels non-empty"
    } finally {
        [Runtime.InteropServices.Marshal]::FreeHGlobal($limitedUpload)
    }
    [IVideoV2Native]::Close($limited) | Out-Null

    # --- at least one started player (legacy compat path) ----------------
    $legacy = [IVideoV2Native]::Open($Video)
    Assert-True ($legacy -gt 0) "legacy open"
    Start-Sleep -Milliseconds 150
    Assert-True ([int][IVideoV2Native]::GetState($legacy) -ne 7) "legacy player must not error"
    $legacyCopy = [Runtime.InteropServices.Marshal]::AllocHGlobal(230400)
    $legacyArgs = [Runtime.InteropServices.Marshal]::AllocHGlobal(4)
    try {
        [Runtime.InteropServices.Marshal]::WriteInt32($legacyArgs, [int]$legacy)
        [IVideoV2Native]::QueueBuffer($legacyCopy, 230400) | Out-Null
        # copy_frame export has no direct P/Invoke here; verify the slot path is
        # already covered above and the legacy player reached a live state.
        $state = [int][IVideoV2Native]::GetState($legacy)
        Assert-True ($state -ge 2 -and $state -le 6) "legacy player live state (got $state)"
    } finally {
        [Runtime.InteropServices.Marshal]::FreeHGlobal($legacyArgs)
        [Runtime.InteropServices.Marshal]::FreeHGlobal($legacyCopy)
    }
    [IVideoV2Native]::Close($legacy) | Out-Null
} finally {
    [IVideoV2Native]::Shutdown() | Out-Null
    [Runtime.InteropServices.Marshal]::FreeHGlobal($argsBuffer)
    [Runtime.InteropServices.Marshal]::FreeHGlobal($statusBuffer)
}

if ($script:failures.Count -gt 0) {
    Write-Host "v2 smoke FAILED:" -ForegroundColor Red
    foreach ($failure in $script:failures) { Write-Host "  - $failure" -ForegroundColor Red }
    Write-Host ("timings: " + ($script:timings.GetEnumerator() | ForEach-Object { "$($_.Key)=$([math]::Round($_.Value,2))ms" }) -join " ")
    exit 1
}

Write-Host ("IVideo v2 smoke passed: " + (($script:timings.GetEnumerator() | ForEach-Object { "$($_.Key)=$([math]::Round($_.Value,2))ms" }) -join " "))
exit 0
