# GameMaker Android build/install/run/logcat harness for the IVideo repo.
#
#   pwsh -File tools/gm_android.ps1 -Action devices
#   pwsh -File tools/gm_android.ps1 -Action build
#   pwsh -File tools/gm_android.ps1 -Action run            # build + install + launch + wait + logcat
#   pwsh -File tools/gm_android.ps1 -Action install -SkipBuild
#   pwsh -File tools/gm_android.ps1 -Action logcat
#   pwsh -File tools/gm_android.ps1 -Action all -WaitSeconds 180
#
# Actions:
#   package  (canonical, alias: build) gm-cli package <project.yyp> --target=android
#            --runtime=vm. Produces an APK under out\android\ (or -ApkPath), prints size,
#            lib/ listing per ABI, and 16 KB page-size (PT_LOAD p_align) evidence.
#   install  adb -s <serial> install -r <apk> (one uninstall+retry on signature mismatch).
#   run      install (unless -SkipBuild), clear logcat, launch, poll for IVIDEO_TEST_PASS /
#            IVIDEO_TEST_FAIL / crash markers, dump full logcat, force-stop the package.
#   logcat   dump logcat (main/crash/system) into out\android\<timestamp>-logcat\.
#   devices  adb devices -l + Android version/ABI/page-size evidence for the target serial.
#   all      package + install + run.
#
# Parameters: -Action, -Abis, -Serial, -Project, -SkipBuild, -LogPath, -WaitSeconds,
#             -ApkPath, -Package, -NoUninstall, -SdkPath, -NdkPath, -JdkPath, -Keystore.
#
# Defaults: project = <repo>\project\IVideo.yyp, serial = emulator-5554,
#           package = com.teammio.ivideo, logs root = <repo>\out\android.
#
# ---------------------------------------------------------------------------
# WHY THIS SCRIPT USES `gm-cli package` INSTEAD OF `gm-cli compile` (verified 2026-10-25)
# ---------------------------------------------------------------------------
# `gm-cli compile <yyp> --target=android --runtime=vm` fails in GM LTS 2026 runtime
# 2026.0.0.23 with:
#     About to execute: -s "" shell getprop ro.product.cpu.abilist
#     System.InvalidOperationException: Cannot start process because a file name has not been provided.
#        at Igor.AndroidUtils.GetConnectedDeviceArchitecture()
#        at Igor.AndroidUtils.GetTargetArchitectures()
#        at Igor.AndroidBuilder.Compile()
# The adb executable path Igor uses is the static field Igor.AndroidUtils.adb_path. It is
# filled by Igor.AndroidUtils.SetAndroidPaths() -> SetAndroidSDKPath(), which derives
# <sdk_location>\platform-tools\adb.exe. Decompiled Igor.dll (managed metadata, read-only)
# shows that Igor.AndroidBuilder.Compile() calls AndroidUtils.SetCommonOptions() but NEVER
# calls SetAndroidPaths(); only Igor.AndroidBuilder.Package() calls SetAndroidPaths() before
# running the compile step. Therefore the Igor "Compile" action always runs with adb_path=""
# and crashes before Gradle, no matter what sdk_location/local_settings/env/PATH contain.
# The Igor "Package" action performs the same Android compile + APK packaging and does set up
# the paths first, so this harness invokes gm-cli's package command for Android.
#
# Settings/keystore notes:
#  * gm-cli only forwards machine platform settings into <project>\.gmcache\gms2-local-settings\
#    when they arrive through --toolchain-options (sdkPath/ndkPath/jdkPath/keystore*).
#  * The IDE's real user local_settings.json is read only to discover the SDK/NDK/JDK paths and
#    the Android signing keystore; it is never modified. The IDE stores the keystore passwords
#    GM-encoded (base64(utf8(plain XOR hex(licence email)))); gm-cli wants plaintext and re-encodes
#    them itself, so the harness decodes them in memory (never printed or written) and passes the
#    real keystore via --toolchain-options. If that is not possible it falls back to a throwaway
#    keystore under project\.gmcache\android\test.keystore (alias ivideotest, password "android").
#    NOTE: APKs signed by those two keys cannot replace each other with `adb install -r`; uninstall
#    the package once when switching keys.
#  * The Gradle wrapper downloads the Gradle distribution with Java's HTTP stack, which does
#    NOT honor HTTP(S)_PROXY. JAVA_TOOL_OPTIONS / GRADLE_OPTS carry -Dhttp(s).proxyHost so the
#    wrapper download and the Gradle daemon's dependency downloads go through the local proxy
#    (http://127.0.0.1:7897).
#  * ABI completeness: GameMaker packages one native lib set per enabled ABI (project options
#    enable arm64-v8a + armeabi-v7a + x86_64). Every enabled ABI needs its own
#    project\extensions\<ext>\AndroidSource\libs\<abi>\lib<Ext>.so; a missing ABI still produces
#    a valid APK (that slice just lacks the extension .so) but an arm64 device would fail in
#    System.loadLibrary("<Ext>") with UnsatisfiedLinkError at runtime.
# ---------------------------------------------------------------------------

param(
    [ValidateSet("build", "package", "install", "run", "logcat", "devices", "all")]
    [string]$Action = "package",

    # ABIs expected in the APK (verification only; the project options decide what Igor builds).
    [string[]]$Abis = @("arm64-v8a", "armeabi-v7a", "x86_64"),

    [string]$Serial = "emulator-5554",
    [string]$Project = "",
    [switch]$SkipBuild,
    [string]$LogPath = "",
    [int]$WaitSeconds = 120,
    [string]$ApkPath = "",
    [string]$Package = "com.teammio.ivideo",
    [switch]$NoUninstall,
    [string]$SdkPath = "",
    [string]$NdkPath = "",
    [string]$JdkPath = "",
    [string]$Keystore = ""
)

$ErrorActionPreference = "Stop"
$script:RepoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$script:PollerScript = $null

# ---------------------------------------------------------------------------
# Logging helpers
# ---------------------------------------------------------------------------
function Write-Log {
    param([string]$Message, [ValidateSet("INFO", "WARN", "ERROR", "PASS", "FAIL")] [string]$Level = "INFO")
    $Message = Protect-Secret $Message
    $line = "[{0}] {1}" -f $Level, $Message
    Write-Host $line
    if ($null -ne $script:ActiveLogFile) {
        Add-Content -LiteralPath $script:ActiveLogFile -Value $line -Encoding utf8
    }
}

function Protect-Secret {
    # Mask signing passwords that could otherwise leak through echoed command lines/logs.
    param([string]$Text)
    if ([string]::IsNullOrEmpty($Text)) { return $Text }
    $result = $Text
    foreach ($secret in @($script:SigningKeystorePassword, $script:SigningKeystoreAliasPassword)) {
        if (![string]::IsNullOrEmpty($secret)) { $result = $result.Replace($secret, '***REDACTED***') }
    }
    return $result
}

function New-LogFile {
    param([string]$Root, [string]$Name)
    New-Item -ItemType Directory -Path $Root -Force | Out-Null
    $path = Join-Path $Root $Name
    Set-Content -LiteralPath $path -Value "" -Encoding utf8
    $script:ActiveLogFile = $path
    return $path
}

# ---------------------------------------------------------------------------
# Environment: proxy, licence, JVM proxy flags, ADB, tool paths
# ---------------------------------------------------------------------------
function Initialize-Environment {
    # gm-cli (node/npm/gmpm) honors these.
    foreach ($pair in @(@("HTTP_PROXY", "http://127.0.0.1:7897"),
                        @("HTTPS_PROXY", "http://127.0.0.1:7897"),
                        @("NO_PROXY", "localhost,127.0.0.1"))) {
        $current = [Environment]::GetEnvironmentVariable($pair[0])
        if ([string]::IsNullOrWhiteSpace($current)) {
            [Environment]::SetEnvironmentVariable($pair[0], $pair[1])
        }
    }

    # The Gradle wrapper / daemon are JVMs: HTTP(S)_PROXY env vars are ignored by Java.
    # Do not add a '|' character to nonProxyHosts here - gradlew.bat expands this value
    # inside cmd.exe, where '|' would be parsed as a pipe.
    $jvmProxy = "-Dhttp.proxyHost=127.0.0.1 -Dhttp.proxyPort=7897 " +
                "-Dhttps.proxyHost=127.0.0.1 -Dhttps.proxyPort=7897 " +
                "-Dhttp.nonProxyHosts=localhost"
    if ([string]::IsNullOrWhiteSpace([Environment]::GetEnvironmentVariable("JAVA_TOOL_OPTIONS"))) {
        [Environment]::SetEnvironmentVariable("JAVA_TOOL_OPTIONS", $jvmProxy)
    }
    if ([string]::IsNullOrWhiteSpace([Environment]::GetEnvironmentVariable("GRADLE_OPTS"))) {
        [Environment]::SetEnvironmentVariable("GRADLE_OPTS", $jvmProxy)
    }

    # Licence plist.
    $licence = [Environment]::GetEnvironmentVariable("GAMEMAKER_CLI_LICENSE")
    if ([string]::IsNullOrWhiteSpace($licence)) {
        $candidates = @()
        foreach ($base in @((Join-Path $env:APPDATA "GameMakerStudio2-LTS2026"),
                            (Join-Path $env:APPDATA "GameMakerStudio2"))) {
            if (Test-Path -LiteralPath $base) {
                $candidates += @(Get-ChildItem -Path $base -Filter "licence.plist" -Recurse -Depth 2 -ErrorAction SilentlyContinue)
            }
        }
        if ($candidates.Count -gt 0) {
            $licence = $candidates[0].FullName
            [Environment]::SetEnvironmentVariable("GAMEMAKER_CLI_LICENSE", $licence)
        }
    }
    if ([string]::IsNullOrWhiteSpace($licence)) {
        throw "No GameMaker licence.plist found; set GAMEMAKER_CLI_LICENSE or pass -License (not exposed - set env)."
    }
    Write-Log "licence: $licence"
}

function Get-GameMakerLocalSettings {
    # The IDE's user settings file is only read (never written) to discover tool paths.
    $candidates = @()
    foreach ($base in @((Join-Path $env:APPDATA "GameMakerStudio2-LTS2026"),
                        (Join-Path $env:APPDATA "GameMakerStudio2"))) {
        if (Test-Path -LiteralPath $base) {
            $candidates += @(Get-ChildItem -Path $base -Filter "local_settings.json" -Recurse -Depth 2 -ErrorAction SilentlyContinue |
                             Where-Object { $_.DirectoryName -notmatch "unknownUser" })
        }
    }
    $settings = $null
    foreach ($candidate in ($candidates | Sort-Object LastWriteTime -Descending)) {
        try {
            $json = Get-Content -LiteralPath $candidate.FullName -Raw | ConvertFrom-Json
            if ($null -ne $json.'machine.Platform Settings.Android.Paths.sdk_location') {
                $settings = $json
                Write-Log "read Android tool paths from $($candidate.FullName)"
                break
            }
        } catch { }
    }
    return $settings
}

function Resolve-ToolchainPaths {
    param($Settings)
    $sdk = $SdkPath
    $ndk = $NdkPath
    $jdk = $JdkPath
    if ($null -ne $Settings) {
        if ([string]::IsNullOrWhiteSpace($sdk)) { $sdk = $Settings.'machine.Platform Settings.Android.Paths.sdk_location' }
        if ([string]::IsNullOrWhiteSpace($ndk)) { $ndk = $Settings.'machine.Platform Settings.Android.Paths.ndk_location' }
        if ([string]::IsNullOrWhiteSpace($jdk)) { $jdk = $Settings.'machine.Platform Settings.Android.Paths.jdk_location' }
    }
    if ([string]::IsNullOrWhiteSpace($sdk)) { $sdk = "D:\android\sdk" }
    if ([string]::IsNullOrWhiteSpace($ndk)) {
        $ndkRoot = Join-Path $sdk "ndk"
        if (Test-Path -LiteralPath $ndkRoot) {
            $ndk = (Get-ChildItem -LiteralPath $ndkRoot -Directory | Sort-Object Name -Descending | Select-Object -First 1).FullName
        }
    }
    if ([string]::IsNullOrWhiteSpace($jdk)) { $jdk = "D:\Program Files\Android\Android Studio\jbr" }
    foreach ($path in @(@("SDK", $sdk), @("NDK", $ndk), @("JDK", $jdk))) {
        if (!(Test-Path -LiteralPath $path[1])) { throw "$($path[0]) path not found: $($path[1])" }
    }
    return [PSCustomObject]@{ Sdk = $sdk; Ndk = $ndk; Jdk = $jdk }
}

function Get-AdbPath {
    $candidates = @()
    if ($null -ne $script:ToolchainPaths) {
        $candidates += (Join-Path $script:ToolchainPaths.Sdk "platform-tools\adb.exe")
    }
    $candidates += "D:\Android\Sdk\platform-tools\adb.exe"
    foreach ($candidate in $candidates) {
        if (![string]::IsNullOrWhiteSpace($candidate) -and (Test-Path -LiteralPath $candidate)) { return $candidate }
    }
    $cmd = Get-Command adb -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return $cmd.Source }
    throw "adb.exe not found (looked in <sdk>\platform-tools and D:\Android\Sdk\platform-tools)"
}

function Get-GmCliInvocation {
    # Returns @{ File = <exe>; Prefix = @(<args before command>) }.
    $cmd = Get-Command gm-cli -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return @{ File = $cmd.Source; Prefix = @() } }
    $fallback = "D:\node.js\node_global\gm-cli.ps1"
    if (Test-Path -LiteralPath $fallback) { return @{ File = $fallback; Prefix = @() } }
    $dist = "D:\node.js\node_global\node_modules\@gamemaker\gm-cli\dist\cli.js"
    if (Test-Path -LiteralPath $dist) {
        $node = (Get-Command node -ErrorAction SilentlyContinue)
        $nodeExe = if ($null -ne $node) { $node.Source } else { "D:\node.js\node.exe" }
        if (!(Test-Path -LiteralPath $nodeExe)) { throw "gm-cli and node not found" }
        return @{ File = $nodeExe; Prefix = @($dist) }
    }
    throw "gm-cli not found (PATH, D:\node.js\node_global\gm-cli.ps1, or gm-cli dist)"
}

# ---------------------------------------------------------------------------
# Igor cache + ProjectTool prefab-skip shim (same techniques as tools/gm_build.ps1)
# ---------------------------------------------------------------------------
function Initialize-IgorCache {
    param([string]$ProjectDir)
    $runtimeRoot = "C:\ProgramData\GameMakerStudio2-LTS2026\Cache\runtimes"
    $igor = Get-ChildItem -Path $runtimeRoot -Filter "Igor.exe" -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "windows\\x64" } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $igor) {
        Write-Log "Igor.exe not found in installed runtimes; leaving gm-cli cache as-is" "WARN"
        return
    }
    $targets = @(
        (Join-Path $env:LOCALAPPDATA "GameMakerCLI\cache\igor\windows\x64"),
        (Join-Path $ProjectDir ".gmcache\igor\windows\x64")
    )
    foreach ($target in $targets) {
        $exe = Join-Path $target "Igor.exe"
        if (Test-Path -LiteralPath $exe) { continue }
        New-Item -ItemType Directory -Path $target -Force | Out-Null
        Copy-Item -Path (Join-Path $igor.Directory.FullName "*") -Destination $target -Force
        Write-Log "seeded Igor cache: $target"
    }
}

function Get-CscPath {
    $candidates = @(
        "D:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\Roslyn\csc.exe",
        "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\Roslyn\csc.exe",
        "C:\Program Files (x86)\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\Roslyn\csc.exe",
        "D:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\Roslyn\csc.exe"
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) { return $candidate }
    }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $installation = (& $vswhere -latest -products * -property installationPath 2>$null)
        if (![string]::IsNullOrWhiteSpace($installation)) {
            $candidate = Join-Path $installation.Trim() "MSBuild\Current\Bin\Roslyn\csc.exe"
            if (Test-Path -LiteralPath $candidate) { return $candidate }
        }
    }
    return ""
}

function Initialize-ProjectToolShim {
    param([string]$ProjectDir)
    $toolDir = Join-Path $ProjectDir ".gmcache\project-tool\node_modules\@gm-tools\project-tool-win-x64"
    if (!(Test-Path -LiteralPath $toolDir)) { return "tool-absent" }
    $shimPath = Join-Path $toolDir "ProjectTool.exe"
    $realPath = Join-Path $toolDir "ProjectTool.real.exe"
    if (Test-Path -LiteralPath $shimPath) {
        $size = (Get-Item -LiteralPath $shimPath).Length
        if ($size -gt 1MB) {
            if (!(Test-Path -LiteralPath $realPath)) { Move-Item -LiteralPath $shimPath -Destination $realPath -Force }
            else { Remove-Item -LiteralPath $shimPath -Force }
        } elseif ($size -lt 300KB) {
            return "already-shim"
        }
    }
    if (!(Test-Path -LiteralPath $realPath)) { return "real-binary-absent" }
    $csc = Get-CscPath
    if ([string]::IsNullOrWhiteSpace($csc)) {
        throw "Roslyn csc.exe not found; cannot build the ProjectTool prefab-skip shim."
    }
    $source = @'
using System;

// Stand-in for ProjectTool.exe used by gm-cli on machines where the real tool fails in
// IProjectFormatExtensions.LoadEx (System.IO.Path.GetTempFileName). This repo has no prefabs,
// so PREFABS RESTORE can be skipped safely. Mirrors tools/gm_build.ps1 behaviour.
internal static class ProjectToolShim
{
    private static int Main(string[] args)
    {
        string command = args.Length == 0 ? "" : string.Join(" ", args);
        if (command.StartsWith("PREFABS")) { Console.WriteLine("ProjectTool shim: prefab restore skipped (no prefabs in this project)"); return 0; }
        Console.WriteLine("ProjectTool shim: no-op for command: " + command);
        return 0;
    }
}
'@
    $tempSource = Join-Path ([IO.Path]::GetTempPath()) ("ivideo-projecttool-shim-" + [Guid]::NewGuid().ToString("N") + ".cs")
    try {
        Set-Content -LiteralPath $tempSource -Value $source -Encoding utf8
        & $csc /nologo /target:exe /platform:anycpu /out:$shimPath $tempSource | Out-Null
        if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $shimPath)) {
            throw "failed to compile ProjectTool prefab-skip shim with $csc"
        }
    } finally {
        if (Test-Path -LiteralPath $tempSource) { Remove-Item -LiteralPath $tempSource -Force }
    }
    return "shim-installed"
}

# ---------------------------------------------------------------------------
# Signing: prefer the real IDE keystore, fall back to a throwaway test keystore
# ---------------------------------------------------------------------------
# gm-cli forwards keystore settings into the scoped local_settings.json only through
# --toolchain-options, and it expects the PLAINTEXT passwords (it re-encodes them with the
# licence e-mail exactly like the IDE does). The IDE's local_settings.json stores the
# GM-encoded form (base64(utf8(plain XOR hex(email)))), so the harness decodes those values
# in memory (never printed, never written anywhere) and hands them to gm-cli.
function Get-LicenceEmail {
    $licence = [Environment]::GetEnvironmentVariable("GAMEMAKER_CLI_LICENSE")
    if ([string]::IsNullOrWhiteSpace($licence) -or !(Test-Path -LiteralPath $licence)) { return "" }
    $raw = Get-Content -LiteralPath $licence -Raw
    # The e-mail lives under Licensee > Email; gm-cli matches it case-insensitively.
    $match = [regex]::Match($raw, '(?i)<key>email</key>\s*<string>([^<]+)</string>')
    if ($match.Success) { return $match.Groups[1].Value }
    return ""
}

function ConvertFrom-GmEncodedSecret {
    # Reverse of gm-cli's Ge(plaintext, email): XOR char codes with the uppercase hex of the
    # licence e-mail, then base64. Keep the result in memory only.
    param([string]$Encoded, [string]$Email)
    if ([string]::IsNullOrWhiteSpace($Encoded) -or [string]::IsNullOrWhiteSpace($Email)) { return $null }
    try {
        $xored = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($Encoded))
        $hex = (([Text.Encoding]::UTF8.GetBytes($Email) | ForEach-Object { $_.ToString('X2') }) -join '')
        $sb = New-Object System.Text.StringBuilder
        for ($i = 0; $i -lt $xored.Length; $i++) {
            [void]$sb.Append([char]([int]$xored[$i] -bxor [int]$hex[$i % $hex.Length]))
        }
        return $sb.ToString()
    } catch {
        return $null
    }
}

function Initialize-SigningKeystore {
    param($Toolchain, $Settings)

    # 1) Real IDE keystore from the user local_settings.json (authoritative, read-only).
    if ($null -ne $Settings) {
        $keystoreFile = $Settings.'machine.Platform Settings.Android.Keystore.filename'
        $alias = $Settings.'machine.Platform Settings.Android.Keystore.alias'
        $encodedStore = $Settings.'machine.Platform Settings.Android.Keystore.keystore_password'
        $encodedAlias = $Settings.'machine.Platform Settings.Android.Keystore.keystore_alias_password'
        if (![string]::IsNullOrWhiteSpace($keystoreFile) -and (Test-Path -LiteralPath $keystoreFile) -and
            ![string]::IsNullOrWhiteSpace($alias) -and ![string]::IsNullOrWhiteSpace($encodedStore)) {
            $email = Get-LicenceEmail
            $storePassword = ConvertFrom-GmEncodedSecret -Encoded $encodedStore -Email $email
            $aliasPassword = if (![string]::IsNullOrWhiteSpace($encodedAlias)) { ConvertFrom-GmEncodedSecret -Encoded $encodedAlias -Email $email } else { $storePassword }
            if (![string]::IsNullOrWhiteSpace($storePassword)) {
                # Prove the decoded password opens the keystore before handing it to gm-cli.
                $keytool = Join-Path $Toolchain.Jdk "bin\keytool.exe"
                $verified = $false
                if (Test-Path -LiteralPath $keytool) {
                    & $keytool -list -keystore $keystoreFile -storepass $storePassword -alias $alias 2>&1 | Out-Null
                    $verified = ($LASTEXITCODE -eq 0)
                }
                if ($verified) {
                    $script:SigningKeystorePath = [IO.Path]::GetFullPath($keystoreFile)
                    $script:SigningKeystoreAlias = $alias
                    $script:SigningKeystorePassword = $storePassword
                    $script:SigningKeystoreAliasPassword = if ($null -ne $aliasPassword) { $aliasPassword } else { $storePassword }
                    $script:SigningKeystoreKind = "real-ide"
                    Write-Log "signing: real IDE keystore $($script:SigningKeystorePath) alias=$alias (password decoded + keytool-verified)"
                    return
                }
                Write-Log "decoded IDE keystore password did not open the keystore (keytool failed)" "WARN"
            }
            Write-Log ("signing diagnostics: keystoreFile='{0}' exists={1} aliasSet={2} encodedStoreLen={3} encodedAliasLen={4} emailLen={5} decodedLen={6}" -f `
                $keystoreFile, (Test-Path -LiteralPath $keystoreFile), (![string]::IsNullOrWhiteSpace($alias)),
                ($encodedStore | ForEach-Object { if ($null -eq $_) { 0 } else { $_.Length } }),
                ($encodedAlias | ForEach-Object { if ($null -eq $_) { 0 } else { $_.Length } }),
                $email.Length, ($storePassword | ForEach-Object { if ($null -eq $_) { 0 } else { $_.Length } })) "WARN"
            Write-Log "could not decode IDE keystore password; falling back to throwaway keystore" "WARN"
        }
    }

    # 2) Throwaway test keystore (build infrastructure only, under project\.gmcache).
    $script:SigningKeystorePath = if (![string]::IsNullOrWhiteSpace($Keystore)) {
        [IO.Path]::GetFullPath($Keystore)
    } else {
        Join-Path $script:ProjectDir ".gmcache\android\test.keystore"
    }
    $script:SigningKeystoreAlias = "ivideotest"
    $script:SigningKeystorePassword = "android"
    $script:SigningKeystoreAliasPassword = "android"
    $script:SigningKeystoreKind = "throwaway"
    if (!(Test-Path -LiteralPath $script:SigningKeystorePath)) {
        New-Item -ItemType Directory -Path (Split-Path -Parent $script:SigningKeystorePath) -Force | Out-Null
        $keytool = Join-Path $Toolchain.Jdk "bin\keytool.exe"
        if (!(Test-Path -LiteralPath $keytool)) { throw "keytool.exe not found under JDK: $($Toolchain.Jdk)" }
        Write-Log "generating throwaway test keystore: $($script:SigningKeystorePath)"
        & $keytool -genkeypair -keystore $script:SigningKeystorePath -alias $script:SigningKeystoreAlias `
            -storepass $script:SigningKeystorePassword -keypass $script:SigningKeystorePassword `
            -keyalg RSA -keysize 2048 -validity 10000 `
            -dname "CN=IVideo Test,OU=Test,O=TeamMio,L=Test,ST=Test,C=US" 2>&1 | Out-Null
        if (!(Test-Path -LiteralPath $script:SigningKeystorePath)) { throw "failed to generate test keystore" }
    }
    Write-Log "signing: throwaway keystore $($script:SigningKeystorePath) alias=$($script:SigningKeystoreAlias)" "WARN"
}

function Get-TestKeystore {
    # Kept as a thin alias for older invocations.
    param($Toolchain)
    Initialize-SigningKeystore -Toolchain $Toolchain -Settings $null
}

function Get-ToolchainOptionsJson {
    param($Toolchain)
    $options = [ordered]@{
        android = [ordered]@{
            packageType          = "apk"
            sdkPath              = $Toolchain.Sdk
            ndkPath              = $Toolchain.Ndk
            jdkPath              = $Toolchain.Jdk
            keystoreFile         = $script:SigningKeystorePath
            keystoreAlias        = $script:SigningKeystoreAlias
            keystorePassword     = $script:SigningKeystorePassword
            keystoreAliasPassword = $script:SigningKeystoreAliasPassword
        }
    }
    return ($options | ConvertTo-Json -Depth 5 -Compress)
}

# ---------------------------------------------------------------------------
# gm-cli package (Android APK)
# ---------------------------------------------------------------------------
function Start-GmCliWatchdog {
    # gm-cli sometimes does not exit after Igor prints "Igor complete." (the APK is already
    # written, the node process just hangs). This side-job watches the harness log and kills
    # the hung gm-cli node process tree once the APK exists and logging has been silent.
    param([string]$OutputApk, [string]$LogFile)
    return Start-Job -ArgumentList $OutputApk, $LogFile -ScriptBlock {
        param($apkPath, $logFile)
        $started = Get-Date
        $lastSize = -1
        $lastChange = Get-Date
        while (((Get-Date) - $started).TotalMinutes -lt 30) {
            Start-Sleep -Seconds 3
            if (Test-Path -LiteralPath $logFile) {
                try {
                    $len = (Get-Item -LiteralPath $logFile).Length
                    if ($len -ne $lastSize) { $lastSize = $len; $lastChange = Get-Date }
                } catch { }
            }
            $apkExists = Test-Path -LiteralPath $apkPath
            $logText = ""
            if (Test-Path -LiteralPath $logFile) {
                try { $logText = Get-Content -LiteralPath $logFile -Raw -ErrorAction SilentlyContinue } catch { }
            }
            $completed = ($null -ne $logText -and ($logText -match 'Igor complete\.' -or $logText -match 'Package created:'))
            $silentSeconds = ((Get-Date) - $lastChange).TotalSeconds
            if ($completed -and $apkExists -and $silentSeconds -gt 20) {
                $procs = @(Get-CimInstance Win32_Process -Filter "Name='node.exe'" -ErrorAction SilentlyContinue |
                    Where-Object { $_.CommandLine -and $_.CommandLine.Contains($apkPath) })
                foreach ($proc in $procs) { & taskkill /T /F /PID $proc.ProcessId 2>&1 | Out-Null }
                return "killed-hung-gmcli:$($procs.Count)"
            }
        }
        return "watchdog-timeout"
    }
}

function Invoke-GmAndroidPackage {
    param([string]$OutputApk)
    $invocation = Get-GmCliInvocation
    $args = @()
    $args += $invocation.Prefix
    $args += @("package", $script:ProjectPath, "--target=android", "--runtime=vm", "--verbose")
    $args += @("--toolchain-options", (Get-ToolchainOptionsJson -Toolchain $script:ToolchainPaths))
    $args += @("-o", $OutputApk)
    $logLines = [System.Collections.Generic.List[string]]::new()
    for ($attempt = 1; $attempt -le 2; $attempt++) {
        $redactedArgs = Protect-Secret ($args -join ' ')
        Write-Log "gm-cli $redactedArgs"
        $watchdog = $null
        $global:LASTEXITCODE = 0
        Push-Location $script:ProjectDir
        try {
            $watchdog = Start-GmCliWatchdog -OutputApk $OutputApk -LogFile $script:ActiveLogFile
            & $invocation.File @args 2>&1 | ForEach-Object {
                $line = Protect-Secret "$_"
                $null = $logLines.Add($line)
                Write-Host $line
                if ($null -ne $script:ActiveLogFile) { Add-Content -LiteralPath $script:ActiveLogFile -Value $line -Encoding utf8 }
            }
            $code = $LASTEXITCODE
        } finally {
            Pop-Location
            $watchdogResult = $null
            if ($null -ne $watchdog) {
                try {
                    if ($watchdog.State -eq 'Running') { Stop-Job -Job $watchdog -ErrorAction SilentlyContinue }
                    $watchdogResult = Receive-Job -Job $watchdog -ErrorAction SilentlyContinue
                } catch { }
                Remove-Job -Job $watchdog -Force -ErrorAction SilentlyContinue
            }
        }
        if ($code -ne 0) {
            $logText = ($logLines -join "`n")
            $apkProduced = (Test-Path -LiteralPath $OutputApk)
            if ($apkProduced -and ($logText -match 'Igor complete\.' -or $logText -match 'Package created:')) {
                Write-Log "gm-cli did not exit cleanly after 'Igor complete.' but the APK was produced; treating build as success (watchdog: $watchdogResult)" "WARN"
                return 0
            }
        }
        if ($code -eq 0) { return 0 }
        $tail = ($logLines | Select-Object -Last 120) -join "`n"
        $needsShim = ($tail -match "Failed to restore prefabs") -or ($tail -match "Could not open project") -or ($tail -match "Path.GetTempFileName")
        if (!$needsShim -or ($attempt -ge 2)) { return $code }
        Write-Log "ProjectTool prefab restore failed; installing prefab-skip shim and retrying" "WARN"
        $state = Initialize-ProjectToolShim $script:ProjectDir
        if (@("shim-installed", "already-shim") -notcontains $state) { return $code }
    }
    return 1
}

function Get-NewestApk {
    param([string]$Preferred)
    if (![string]::IsNullOrWhiteSpace($Preferred) -and (Test-Path -LiteralPath $Preferred)) { return (Get-Item -LiteralPath $Preferred).FullName }
    $buildRoot = Join-Path $script:ProjectDir ".gmcache"
    if (!(Test-Path -LiteralPath $buildRoot)) { return $null }
    $best = $null
    $bestTime = [DateTime]::MinValue
    foreach ($apk in @(Get-ChildItem -Path $buildRoot -Recurse -Filter "*.apk" -ErrorAction SilentlyContinue)) {
        if (!($apk.FullName -match "build-gms2-")) { continue }
        if ($apk.LastWriteTime -gt $bestTime) { $bestTime = $apk.LastWriteTime; $best = $apk.FullName }
    }
    return $best
}

function Get-ZipLibEntries {
    param([string]$ZipPath)
    try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction Stop | Out-Null
    } catch { }
    $entries = @()
    $zip = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        foreach ($entry in $zip.Entries) {
            if ($entry.FullName -like "lib/*") {
                $entries += [PSCustomObject]@{ Name = $entry.FullName; Size = $entry.Length }
            }
        }
    } finally {
        $zip.Dispose()
    }
    return $entries
}

function Get-LlvmReadElf {
    $candidates = @()
    if ($null -ne $script:ToolchainPaths) {
        $candidates += (Join-Path $script:ToolchainPaths.Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe")
    }
    $cmd = Get-Command llvm-readelf -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { $candidates += $cmd.Source }
    foreach ($candidate in $candidates) {
        if (![string]::IsNullOrWhiteSpace($candidate) -and (Test-Path -LiteralPath $candidate)) { return $candidate }
    }
    return ""
}

function Show-ApkAlignmentEvidence {
    param([string]$ZipPath, [string[]]$ExpectedAbis)
    # Extracts the packaged native libs and inspects their PT_LOAD alignment (16 KB page support).
    $readElf = Get-LlvmReadElf
    if ([string]::IsNullOrWhiteSpace($readElf)) {
        Write-Log "llvm-readelf not found; skipping LOAD alignment check" "WARN"
        return
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction Stop | Out-Null
    $tempRoot = Join-Path ([IO.Path]::GetTempPath()) ("ivideo-apk-libs-" + [Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $tempRoot -Force | Out-Null
    try {
        $zip = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
        try {
            foreach ($entry in $zip.Entries) {
                if ($entry.FullName -match '^lib/([^/]+)/(.+\.so)$') {
                    $abi = $Matches[1]
                    $name = $Matches[2]
                    $destDir = Join-Path (Join-Path $tempRoot $abi) ""
                    New-Item -ItemType Directory -Path $destDir -Force | Out-Null
                    $dest = Join-Path $destDir $name
                    [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $dest, $true)
                    if ($ExpectedAbis -notcontains $abi) { continue }
                    $loadLines = @(& $readElf -l $dest 2>&1 | Select-String -Pattern '^\s*LOAD')
                    $aligns = @()
                    foreach ($loadLine in $loadLines) {
                        $parts = ($loadLine.Line -split '\s+') | Where-Object { $_ -ne "" }
                        if ($parts.Count -gt 0) { $aligns += $parts[-1] }
                    }
                    $alignSummary = ($aligns | Select-Object -Unique) -join ","
                    $page16k = $true
                    foreach ($align in $aligns) {
                        $value = 0
                        if ($align -match '^0x([0-9a-fA-F]+)$') { $value = [Convert]::ToInt64($Matches[1], 16) }
                        else { $value = [int64]$align }
                        if ($value -lt 0x4000) { $page16k = $false }
                    }
                    Write-Log ("LOAD alignment {0}/{1}: {2} -> {3}" -f $abi, $name, $alignSummary, $(if ($page16k) { "16KB-PAGE-OK" } else { "4KB-ONLY(not 16KB-page ready)" }))
                }
            }
        } finally {
            $zip.Dispose()
        }
    } finally {
        Remove-Item -LiteralPath $tempRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Show-ApkInfo {
    param([string]$Apk, [string[]]$ExpectedAbis)
    $item = Get-Item -LiteralPath $Apk
    Write-Log ("APK: {0}" -f $item.FullName)
    Write-Log ("APK size: {0} bytes ({1:N2} MiB)" -f $item.Length, ($item.Length / 1MB))
    $libs = @(Get-ZipLibEntries -ZipPath $Apk)
    Write-Log ("APK entries under lib/: {0}" -f $libs.Count)
    foreach ($lib in ($libs | Sort-Object Name)) {
        Write-Log ("  {0,-52} {1,12:N0} bytes" -f $lib.Name, $lib.Size)
    }
    foreach ($abi in $ExpectedAbis) {
        $abiLibs = @($libs | Where-Object { $_.Name -like "lib/$abi/*" })
        if ($abiLibs.Count -eq 0) { Write-Log "ABI $abi : NO native libs packaged" "WARN" }
        else {
            $hasExtension = @($abiLibs | Where-Object { $_.Name -like "lib/$abi/libIVideo.so" }).Count -gt 0
            $hasRunner = @($abiLibs | Where-Object { $_.Name -like "lib/$abi/libyoyo.so" }).Count -gt 0
            Write-Log ("ABI {0}: {1} lib(s), libIVideo.so={2}, libyoyo.so={3}" -f $abi, $abiLibs.Count, $hasExtension, $hasRunner)
        }
    }
    Show-ApkAlignmentEvidence -ZipPath $Apk -ExpectedAbis $ExpectedAbis
    $script:LastApk = $Apk
}

# ---------------------------------------------------------------------------
# ADB actions
# ---------------------------------------------------------------------------
function Invoke-Adb {
    param([string]$Adb, [string[]]$Arguments, [switch]$AllowFail)
    $output = & $Adb -s $Serial @Arguments 2>&1
    $code = $LASTEXITCODE
    if ($code -ne 0 -and !$AllowFail) {
        throw "adb $($Arguments -join ' ') failed (exit $code): $($output -join ' ')"
    }
    return [PSCustomObject]@{ Code = $code; Output = ($output | Out-String) }
}

function Get-ApkForAction {
    $apk = Get-NewestApk -Preferred $ApkPath
    if ($null -eq $apk) { return $null }
    return $apk
}

function Invoke-Install {
    param([string]$Apk)
    $adb = Get-AdbPath
    Write-Log "adb: $adb (serial $Serial)"
    Write-Log "install: $Apk"
    $result = Invoke-Adb -Adb $adb -Arguments @("install", "-r", "-t", $Apk) -AllowFail
    Write-Host $result.Output
    $needsUninstall = ($result.Output -match "INSTALL_FAILED_UPDATE_INCOMPATIBLE") -or
                      ($result.Output -match "INSTALL_PARSE_FAILED_INCONSISTENT_CERTIFICATES") -or
                      ($result.Output -match "signatures do not match")
    if ($result.Code -ne 0 -and $needsUninstall -and !$NoUninstall) {
        Write-Log "installed package has a different signature; uninstalling $Package and retrying" "WARN"
        $null = Invoke-Adb -Adb $adb -Arguments @("uninstall", $Package) -AllowFail
        $result = Invoke-Adb -Adb $adb -Arguments @("install", "-r", "-t", $Apk) -AllowFail
        Write-Host $result.Output
    }
    if ($result.Code -ne 0 -or $result.Output -notmatch "Success") {
        Write-Log "install FAILED: $($result.Output.Trim())" "FAIL"
        return $false
    }
    Write-Log "install ok" "PASS"
    # MuMu's PackageManager finishes committing a streamed install a moment after adb
    # reports Success; pm path / am start can still answer "does not exist" right away.
    $installedPath = ""
    for ($i = 0; $i -lt 20; $i++) {
        $installed = Invoke-Adb -Adb $adb -Arguments @("shell", "pm", "path", $Package) -AllowFail
        $installedPath = $installed.Output.Trim()
        if (![string]::IsNullOrWhiteSpace($installedPath)) { break }
        Start-Sleep -Milliseconds 750
    }
    if ([string]::IsNullOrWhiteSpace($installedPath)) {
        Write-Log "package $Package not visible to PackageManager yet after install" "WARN"
    } else {
        Write-Log "installed path: $installedPath"
    }
    return $true
}

function Resolve-LauncherComponent {
    param([string]$Adb)
    # Ask PackageManager for the launcher activity instead of guessing its class name.
    $resolved = Invoke-Adb -Adb $Adb -Arguments @("shell", "cmd", "package", "resolve-activity", "--brief", "-a", "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER", $Package) -AllowFail
    $candidates = @(($resolved.Output -split "`r?`n") | Where-Object { $_ -match "^$([regex]::Escape($Package))/" })
    if ($candidates.Count -gt 0) { return $candidates[0].Trim() }
    return ""
}

function Start-Game {
    param([string]$Adb)
    $null = Invoke-Adb -Adb $adb -Arguments @("logcat", "-b", "all", "-c") -AllowFail
    $null = Invoke-Adb -Adb $adb -Arguments @("shell", "am", "force-stop", $Package) -AllowFail
    Start-Sleep -Milliseconds 500

    $component = Resolve-LauncherComponent -Adb $adb
    if ([string]::IsNullOrWhiteSpace($component)) {
        $component = "$Package/$Package.RunnerActivity"
        Write-Log "could not resolve launcher activity; trying $component" "WARN"
    } else {
        Write-Log "launcher activity: $component"
    }

    $started = $false
    for ($attempt = 1; $attempt -le 4; $attempt++) {
        $result = Invoke-Adb -Adb $adb -Arguments @("shell", "am", "start", "-W", "-a", "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER", "-n", $component) -AllowFail
        Write-Host $result.Output
        if ($result.Output -match "Status: ok" -or $result.Output -match "Displayed") { $started = $true; break }
        if ($attempt -ge 2) {
            Write-Log "am start attempt $attempt did not report ok; falling back to monkey" "WARN"
            $result = Invoke-Adb -Adb $adb -Arguments @("shell", "monkey", "-p", $Package, "-c", "android.intent.category.LAUNCHER", "1") -AllowFail
            Write-Host $result.Output
            if ($result.Output -match "Events injected: 1") { $started = $true; break }
        }
        Start-Sleep -Seconds 2
    }
    return $started
}

function Get-RecentLogcat {
    param([string]$Adb, [int]$Lines = 600)
    $output = & $Adb -s $Serial logcat -d -t $Lines 2>&1
    return ($output | Out-String)
}

function Invoke-RunAndWatch {
    param([string]$Apk)
    $adb = Get-AdbPath
    if (!$SkipBuild -or $null -eq $Apk) { }
    $runDir = Join-Path $script:LogRoot ((Get-Date -Format "yyyyMMdd-HHmmss") + "-run")
    New-Item -ItemType Directory -Path $runDir -Force | Out-Null
    $script:ActiveLogFile = Join-Path $runDir "run.log"
    Set-Content -LiteralPath $script:ActiveLogFile -Value "" -Encoding utf8
    Write-Log "run dir: $runDir"

    $started = Start-Game -Adb $adb
    $script:RunLaunchTime = Get-Date
    if (!$started) { Write-Log "launch failed" "FAIL"; return $false }

    $markers = @{
        Pass         = "IVIDEO_TEST_PASS"
        Fail         = "IVIDEO_TEST_FAIL"
        Info         = "IVIDEO_TEST_INFO"
        Backend      = "IVIDEO_TEST_BACKEND"
        Unsatisfied  = "UnsatisfiedLinkError"
        Dlopen       = "dlopen failed"
        Fatal        = "FATAL EXCEPTION"
        ForceFinish  = "Force finishing"
        Anr          = "ANR in"
        GlesTag      = "IVideoGLES"
    }
    $collected = [System.Collections.Generic.List[string]]::new()
    $seenMarkers = [System.Collections.Generic.HashSet[string]]::new()
    $exitReason = $null
    $lastLogLine = ""
    $deadline = (Get-Date).AddSeconds([Math]::Max(10, $WaitSeconds))
    $pollSeconds = 1.5
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds ([int]($pollSeconds * 1000))
        $chunk = Get-RecentLogcat -Adb $adb -Lines 800
        foreach ($line in ($chunk -split "`r?`n")) {
            if ([string]::IsNullOrWhiteSpace($line)) { continue }
            if ($collected.Count -gt 0 -and $line -eq $lastLogLine) { continue }
            if ($collected.Count -eq 0 -or !$collected.Contains($line)) {
                $collected.Add($line)
                $lastLogLine = $line
                Add-Content -LiteralPath (Join-Path $runDir "poll.log") -Value $line -Encoding utf8
            }
        }
        if ($chunk -match $markers.Pass) { $exitReason = "PASS"; break }
        if ($chunk -match $markers.Fail) { $exitReason = "FAIL"; break }
        if (($chunk -match $markers.Fatal) -or ($chunk -match $markers.Unsatisfied) -or ($chunk -match $markers.Dlopen) -or ($chunk -match $markers.ForceFinish)) {
            # give the stack trace another moment to land
            Start-Sleep -Seconds 2
            $chunk2 = Get-RecentLogcat -Adb $adb -Lines 800
            foreach ($line in ($chunk2 -split "`r?`n")) { if (![string]::IsNullOrWhiteSpace($line) -and !$collected.Contains($line)) { $collected.Add($line); Add-Content -LiteralPath (Join-Path $runDir "poll.log") -Value $line -Encoding utf8 } }
            $exitReason = "CRASH"
            break
        }
        # Only trust a "process disappeared" verdict after a launch grace period and when
        # two consecutive checks agree, so a slow first start is not reported as a crash.
        $launchedAt = $script:RunLaunchTime
        if ($null -ne $launchedAt -and ((Get-Date) - $launchedAt).TotalSeconds -gt 10) {
            $pidOf = & $adb -s $Serial shell pidof $Package 2>&1
            $pidText = ($pidOf | Out-String).Trim()
            if ([string]::IsNullOrWhiteSpace($pidText)) {
                Start-Sleep -Seconds 1
                $pidOf2 = & $adb -s $Serial shell pidof $Package 2>&1
                if ([string]::IsNullOrWhiteSpace(($pidOf2 | Out-String).Trim())) {
                    $exitReason = "EXITED"
                    break
                }
            }
        }
    }

    # Full logcat dump before force-stop (crash buffer needs the process to still be there)
    foreach ($buffer in @(@("main", "logcat-main.txt"), @("crash", "logcat-crash.txt"), @("system", "logcat-system.txt"))) {
        $dump = & $adb -s $Serial logcat -d -b $buffer[0] 2>&1
        $dump | Set-Content -LiteralPath (Join-Path $runDir $buffer[1]) -Encoding utf8
    }
    $allDump = [System.IO.File]::ReadAllText((Join-Path $runDir "logcat-main.txt")) + "`n" +
               [System.IO.File]::ReadAllText((Join-Path $runDir "logcat-crash.txt")) + "`n" +
               [System.IO.File]::ReadAllText((Join-Path $runDir "logcat-system.txt"))
    $null = Invoke-Adb -Adb $adb -Arguments @("shell", "am", "force-stop", $Package) -AllowFail

    # Summary
    $interesting = @($allDump -split "`r?`n" | Where-Object {
        $_ -match "IVIDEO_TEST_" -or $_ -match "IVideoGLES" -or $_ -match "yoyo" -or
        $_ -match "UnsatisfiedLinkError" -or $_ -match "dlopen" -or $_ -match "FATAL EXCEPTION" -or
        $_ -match "RunnerJNILib" -or $_ -match "AndroidRuntime" -or $_ -match "Force finishing" -or
        $_ -match "InitRunner" -or $_ -match "RunnerActivity"
    })
    $summaryPath = Join-Path $runDir "summary.txt"
    $summary = @()
    $summary += "action=run"
    $summary += "apk=$Apk"
    $summary += "package=$Package"
    $summary += "serial=$Serial"
    $summary += "exit_reason=$exitReason"
    $summary += "wait_seconds=$WaitSeconds"
    $summary += "marker_lines:"
    $summary += @($allDump -split "`r?`n" | Where-Object { $_ -match "IVIDEO_TEST_(PASS|FAIL|INFO|BACKEND)" })
    $summary += "IVideoGLES lines:"
    $summary += @($allDump -split "`r?`n" | Where-Object { $_ -match "IVideoGLES" })
    $summary += "error lines:"
    $summary += @($allDump -split "`r?`n" | Where-Object { $_ -match "UnsatisfiedLinkError|dlopen failed|FATAL EXCEPTION|Force finishing|ANR in" })
    $summary += "interesting_line_count=$($interesting.Count)"
    $summary | Set-Content -LiteralPath $summaryPath -Encoding utf8
    $summary | ForEach-Object { Write-Host $_ }

    $pass = ($exitReason -eq "PASS")
    if ($pass) { Write-Log "run PASS (IVIDEO_TEST_PASS observed)" "PASS" }
    else {
        $last = @($allDump -split "`r?`n" | Where-Object { $_ -match "IVIDEO_TEST_FAIL" }) | Select-Object -First 1
        if ($last) { Write-Log "run FAIL: $last" "FAIL" }
        else { Write-Log "run FAIL: no IVIDEO_TEST_PASS (exit_reason=$exitReason); see $summaryPath" "FAIL" }
    }
    Write-Log "logs: $runDir"
    return $pass
}

function Invoke-LogcatDump {
    $adb = Get-AdbPath
    $dir = Join-Path $script:LogRoot ((Get-Date -Format "yyyyMMdd-HHmmss") + "-logcat")
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    foreach ($buffer in @(@("main", "logcat-main.txt"), @("crash", "logcat-crash.txt"), @("system", "logcat-system.txt"))) {
        $dump = & $adb -s $Serial logcat -d -b $buffer[0] 2>&1
        $dump | Set-Content -LiteralPath (Join-Path $dir $buffer[1]) -Encoding utf8
    }
    Write-Log "logcat dumped to $dir" "PASS"
}

function Invoke-Devices {
    $adb = Get-AdbPath
    Write-Log "adb: $adb"
    $devices = & $adb devices -l 2>&1
    $devices | ForEach-Object { Write-Host $_ }
    $target = & $adb -s $Serial get-state 2>&1
    if (($target | Out-String) -notmatch "device") {
        Write-Log "target serial $Serial not available" "FAIL"
        return $false
    }
    $props = [ordered]@{
        "ro.build.version.release"   = (& $adb -s $Serial shell getprop ro.build.version.release 2>&1 | Out-String).Trim()
        "ro.build.version.sdk"       = (& $adb -s $Serial shell getprop ro.build.version.sdk 2>&1 | Out-String).Trim()
        "ro.product.cpu.abilist"     = (& $adb -s $Serial shell getprop ro.product.cpu.abilist 2>&1 | Out-String).Trim()
        "ro.product.cpu.page_size"   = (& $adb -s $Serial shell getprop ro.product.cpu.page_size 2>&1 | Out-String).Trim()
        "getconf PAGE_SIZE"          = (& $adb -s $Serial shell getconf PAGE_SIZE 2>&1 | Out-String).Trim()
        "ro.product.model"           = (& $adb -s $Serial shell getprop ro.product.model 2>&1 | Out-String).Trim()
    }
    foreach ($key in $props.Keys) { Write-Log ("{0} = {1}" -f $key, $props[$key]) }
    Write-Log "device evidence complete" "PASS"
    return $true
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
$script:ActiveLogFile = $null
$script:LastApk = $null

if ([string]::IsNullOrWhiteSpace($Project)) { $Project = Join-Path $script:RepoRoot "project\IVideo.yyp" }
if (![IO.Path]::IsPathRooted($Project)) { $Project = Join-Path $script:RepoRoot $Project }
$script:ProjectPath = [IO.Path]::GetFullPath($Project)
if (!(Test-Path -LiteralPath $script:ProjectPath)) { throw "project not found: $($script:ProjectPath)" }
$script:ProjectDir = Split-Path -Parent $script:ProjectPath
$projectName = [IO.Path]::GetFileNameWithoutExtension($script:ProjectPath)

$logRoot = if ([string]::IsNullOrWhiteSpace($LogPath)) {
    Join-Path $script:RepoRoot "out\android"
} elseif ([IO.Path]::GetExtension($LogPath) -in @(".log", ".txt")) {
    Split-Path -Parent ([IO.Path]::GetFullPath($LogPath))
} else {
    [IO.Path]::GetFullPath($LogPath)
}
$script:LogRoot = $logRoot
New-Item -ItemType Directory -Path $logRoot -Force | Out-Null
$script:ActiveLogFile = if (![string]::IsNullOrWhiteSpace($LogPath) -and ([IO.Path]::GetExtension($LogPath) -in @(".log", ".txt"))) {
    [IO.Path]::GetFullPath($LogPath)
} else {
    Join-Path $logRoot ((Get-Date -Format "yyyyMMdd-HHmmss") + "-" + $Action + ".log")
}
Set-Content -LiteralPath $script:ActiveLogFile -Value "" -Encoding utf8
Write-Log "action=$Action project=$($script:ProjectPath) serial=$Serial"

try {
    Initialize-Environment
    $settings = Get-GameMakerLocalSettings
    $script:ToolchainPaths = Resolve-ToolchainPaths -Settings $settings
    Write-Log "toolchain: sdk=$($script:ToolchainPaths.Sdk) ndk=$($script:ToolchainPaths.Ndk) jdk=$($script:ToolchainPaths.Jdk)"
    Initialize-SigningKeystore -Toolchain $script:ToolchainPaths -Settings $settings
    $null = Initialize-IgorCache -ProjectDir $script:ProjectDir
    $null = Initialize-ProjectToolShim -ProjectDir $script:ProjectDir

    $result = $true
    $apk = $null
    if ($Action -in @("build", "package", "all")) {
        $outApk = if (![string]::IsNullOrWhiteSpace($ApkPath)) { [IO.Path]::GetFullPath($ApkPath) } else { Join-Path $logRoot "IVideo.apk" }
        if (Test-Path -LiteralPath $outApk) { Remove-Item -LiteralPath $outApk -Force }
        $code = Invoke-GmAndroidPackage -OutputApk $outApk
        if ($code -ne 0) {
            Write-Log "gm-cli package failed with exit code $code" "FAIL"
            $result = $false
        } else {
            $apk = Get-NewestApk -Preferred $(if (Test-Path -LiteralPath $outApk) { $outApk } else { "" })
            if ($null -eq $apk) {
                Write-Log "build reported success but no APK was found" "FAIL"
                $result = $false
            } else {
                Show-ApkInfo -Apk $apk -ExpectedAbis $Abis
                Write-Log "build PASS" "PASS"
            }
        }
    }

    if ($Action -in @("install", "run", "all") -and $result) {
        $apk = Get-ApkForAction
        if ($null -eq $apk) {
            Write-Log "no APK found; run -Action build first or pass -ApkPath" "FAIL"
            $result = $false
        } elseif (!(Invoke-Install -Apk $apk)) {
            $result = $false
        }
    }

    if ($Action -in @("run", "all") -and $result) {
        $apk = Get-ApkForAction
        $result = Invoke-RunAndWatch -Apk $apk
    }

    if ($Action -eq "logcat") { Invoke-LogcatDump }
    if ($Action -eq "devices") { $result = Invoke-Devices }

    if ($result) { Write-Log "$Action PASS" "PASS"; exit 0 }
    else { Write-Log "$Action FAIL" "FAIL"; exit 1 }
} catch {
    Write-Log "unhandled error: $($_.Exception.Message)" "ERROR"
    Write-Log "$Action FAIL" "FAIL"
    exit 1
}
