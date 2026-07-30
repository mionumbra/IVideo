param(
    [string]$Dll = "$PSScriptRoot\..\project\extensions\IVideo\IVideo.dll",
    [string]$Video = "$PSScriptRoot\smoke.mp4"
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

$offsetVideo = [IO.Path]::Combine(
    [IO.Path]::GetTempPath(),
    "ivideo-smoke-offset-$([Guid]::NewGuid().ToString('N')).mp4")

try {
& ffmpeg -hide_banner -loglevel error -y -itsoffset 2 -i $Video -c copy -copyts $offsetVideo
if ($LASTEXITCODE -ne 0) {
    throw "Failed to generate non-zero-start smoke video"
}

$escapedDll = $Dll.Replace("\", "\\")
$source = @"
using System;
using System.Runtime.InteropServices;

public static class IVideoSmokeNative {
    const string Dll = "$escapedDll";

    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_init", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Init();
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_shutdown", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Shutdown();
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_open", CallingConvention=CallingConvention.Cdecl, CharSet=CharSet.Ansi)]
    public static extern double Open(string path);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_open_ex", CallingConvention=CallingConvention.Cdecl, CharSet=CharSet.Ansi)]
    public static extern double OpenEx(string path, double mode, double width, double height);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_close", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Close(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_state", CallingConvention=CallingConvention.Cdecl)]
    public static extern double State(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_width", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Width(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_height", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Height(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_source_width", CallingConvention=CallingConvention.Cdecl)]
    public static extern double SourceWidth(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_source_height", CallingConvention=CallingConvention.Cdecl)]
    public static extern double SourceHeight(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_frame_bytes", CallingConvention=CallingConvention.Cdecl)]
    public static extern double FrameBytes(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_frame_serial", CallingConvention=CallingConvention.Cdecl)]
    public static extern double FrameSerial(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_get_frame_timestamp", CallingConvention=CallingConvention.Cdecl)]
    public static extern double FrameTimestamp(double handle);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_set_external_clock", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Clock(double handle, double seconds, double paused);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_set_output_limit", CallingConvention=CallingConvention.Cdecl)]
    public static extern double SetOutputLimit(double handle, double mode, double width, double height);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_seek", CallingConvention=CallingConvention.Cdecl)]
    public static extern double Seek(double handle, double seconds);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__IVideo_queue_buffer", CallingConvention=CallingConvention.Cdecl)]
    public static extern double QueueBuffer(IntPtr data, double length);
    [DllImport(Dll, EntryPoint="__EXT_NATIVE__ivideo_copy_frame", CallingConvention=CallingConvention.Cdecl)]
    public static extern double CopyFrame(IntPtr args, double length);
}
"@

Add-Type -TypeDefinition $source
[IVideoSmokeNative]::Init() | Out-Null
$first = [IVideoSmokeNative]::Open($Video)
$second = [IVideoSmokeNative]::OpenEx($Video, 1, 160, 120)
$offset = [IVideoSmokeNative]::Open($offsetVideo)

try {
    if ($first -le 0 -or $second -le 0 -or $offset -le 0 `
        -or $first -eq $second -or $first -eq $offset -or $second -eq $offset) {
        throw "Invalid handles: $first, $second, $offset"
    }

    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    do {
        Start-Sleep -Milliseconds 20
        $firstState = [IVideoSmokeNative]::State($first)
        $secondState = [IVideoSmokeNative]::State($second)
        $offsetState = [IVideoSmokeNative]::State($offset)
    } while (($firstState -eq 1 -or $secondState -eq 1 -or $offsetState -eq 1) `
        -and [DateTime]::UtcNow -lt $deadline)

    [IVideoSmokeNative]::Clock($first, 0.5, 0) | Out-Null
    [IVideoSmokeNative]::Clock($second, 1.0, 0) | Out-Null
    [IVideoSmokeNative]::Clock($offset, 0.0, 1) | Out-Null
    Start-Sleep -Milliseconds 250
    [IVideoSmokeNative]::Clock($first, 0.5, 1) | Out-Null

    $offsetFirstDeadline = [DateTime]::UtcNow.AddSeconds(5)
    do {
        Start-Sleep -Milliseconds 20
        [IVideoSmokeNative]::Clock($offset, 0.0, 1) | Out-Null
        $offsetFirstTimestamp = [IVideoSmokeNative]::FrameTimestamp($offset)
    } while ($offsetFirstTimestamp -lt 0 -and [DateTime]::UtcNow -lt $offsetFirstDeadline)
    if ($offsetFirstTimestamp -lt 0 -or $offsetFirstTimestamp -gt 0.10) {
        throw "Non-zero stream start was not normalized: $offsetFirstTimestamp"
    }

    $width = [int][IVideoSmokeNative]::Width($first)
    $height = [int][IVideoSmokeNative]::Height($first)
    $bytes = [int][IVideoSmokeNative]::FrameBytes($first)
    $serial = [int][IVideoSmokeNative]::FrameSerial($first)
    $timestamp = [IVideoSmokeNative]::FrameTimestamp($first)
    if ($width -ne 320 -or $height -ne 180 -or $bytes -ne 230400 -or $serial -le 0 -or $timestamp -lt 0) {
        throw "Unexpected frame metadata: ${width}x${height}, $bytes bytes, serial $serial"
    }

    $limitedWidth = [int][IVideoSmokeNative]::Width($second)
    $limitedHeight = [int][IVideoSmokeNative]::Height($second)
    $limitedBytes = [int][IVideoSmokeNative]::FrameBytes($second)
    $sourceWidth = [int][IVideoSmokeNative]::SourceWidth($second)
    $sourceHeight = [int][IVideoSmokeNative]::SourceHeight($second)
    if ($limitedWidth -ne 160 -or $limitedHeight -ne 90 -or $limitedBytes -ne 57600 `
        -or $sourceWidth -ne 320 -or $sourceHeight -ne 180) {
        throw "Unexpected limited metadata: ${limitedWidth}x${limitedHeight}, $limitedBytes bytes, source ${sourceWidth}x${sourceHeight}"
    }

    $destination = [Runtime.InteropServices.Marshal]::AllocHGlobal($bytes)
    $arguments = [Runtime.InteropServices.Marshal]::AllocHGlobal(4)
    try {
        [Runtime.InteropServices.Marshal]::WriteInt32($arguments, [int]$first)
        [IVideoSmokeNative]::QueueBuffer($destination, $bytes) | Out-Null
        if ([IVideoSmokeNative]::CopyFrame($arguments, 4) -ne 1) {
            throw "Frame copy failed"
        }

        $sample = [byte[]]::new(4096)
        [Runtime.InteropServices.Marshal]::Copy($destination, $sample, 0, $sample.Length)
        $sum = ($sample | Measure-Object -Sum).Sum
        if ($sum -le 0) {
            throw "Copied frame is empty"
        }

        for ($alpha = 3; $alpha -lt $sample.Length; $alpha += 4) {
            if ($sample[$alpha] -ne 255) {
                throw "Decoded RGBA frame contains a non-opaque alpha byte at offset $alpha"
            }
        }

        [IVideoSmokeNative]::Seek($first, 1.25) | Out-Null
        [IVideoSmokeNative]::Clock($first, 1.25, 1) | Out-Null
        $seekDeadline = [DateTime]::UtcNow.AddSeconds(5)
        do {
            Start-Sleep -Milliseconds 20
            [IVideoSmokeNative]::Clock($first, 1.25, 1) | Out-Null
            $seekTimestamp = [IVideoSmokeNative]::FrameTimestamp($first)
        } while ($seekTimestamp -lt 1.20 -and [DateTime]::UtcNow -lt $seekDeadline)
        if ($seekTimestamp -lt 1.20) {
            throw "Seek did not present the requested time: $seekTimestamp"
        }

        if ([IVideoSmokeNative]::Seek($offset, 1.25) -ne 1) {
            throw "Seek on non-zero-start video was rejected"
        }
        [IVideoSmokeNative]::Clock($offset, 1.25, 1) | Out-Null
        $offsetSeekDeadline = [DateTime]::UtcNow.AddSeconds(5)
        do {
            Start-Sleep -Milliseconds 20
            [IVideoSmokeNative]::Clock($offset, 1.25, 1) | Out-Null
            $offsetSeekTimestamp = [IVideoSmokeNative]::FrameTimestamp($offset)
        } while ($offsetSeekTimestamp -lt 1.20 -and [DateTime]::UtcNow -lt $offsetSeekDeadline)
        if ($offsetSeekTimestamp -lt 1.20 -or $offsetSeekTimestamp -gt 1.30) {
            throw "Seek on non-zero-start video used the wrong timeline: $offsetSeekTimestamp"
        }

        if ([IVideoSmokeNative]::SetOutputLimit($second, 0, 0, 0) -ne 1) {
            throw "Runtime output reconfiguration was rejected"
        }
        $reconfigureDeadline = [DateTime]::UtcNow.AddSeconds(5)
        do {
            Start-Sleep -Milliseconds 20
            [IVideoSmokeNative]::Clock($second, 1.0, 1) | Out-Null
            $reconfiguredWidth = [int][IVideoSmokeNative]::Width($second)
            $reconfiguredHeight = [int][IVideoSmokeNative]::Height($second)
            $reconfiguredBytes = [int][IVideoSmokeNative]::FrameBytes($second)
        } while (($reconfiguredWidth -ne 320 -or $reconfiguredHeight -ne 180) -and [DateTime]::UtcNow -lt $reconfigureDeadline)
        if ($reconfiguredWidth -ne 320 -or $reconfiguredHeight -ne 180 -or $reconfiguredBytes -ne 230400) {
            throw "Runtime output reconfiguration failed: ${reconfiguredWidth}x${reconfiguredHeight}, $reconfiguredBytes bytes"
        }

        "IVideo smoke passed: handles=$first,$second,$offset source=${sourceWidth}x${sourceHeight} limited=${limitedWidth}x${limitedHeight} limitedBytes=$limitedBytes reconfigured=${reconfiguredWidth}x${reconfiguredHeight} serial=$serial timestamp=$timestamp seekTimestamp=$seekTimestamp offsetFirstTimestamp=$offsetFirstTimestamp offsetSeekTimestamp=$offsetSeekTimestamp sampleSum=$sum"
    } finally {
        [Runtime.InteropServices.Marshal]::FreeHGlobal($arguments)
        [Runtime.InteropServices.Marshal]::FreeHGlobal($destination)
    }
} finally {
    if ($first -gt 0) { [IVideoSmokeNative]::Close($first) | Out-Null }
    if ($second -gt 0) { [IVideoSmokeNative]::Close($second) | Out-Null }
    if ($offset -gt 0) { [IVideoSmokeNative]::Close($offset) | Out-Null }
    [IVideoSmokeNative]::Shutdown() | Out-Null
}
} finally {
    if (Test-Path -LiteralPath $offsetVideo) {
        Remove-Item -LiteralPath $offsetVideo -Force
    }
}
