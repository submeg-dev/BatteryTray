<#
.SYNOPSIS
    Automated non-intrusive stress, dirty-boot, UI torture, and leak-detection test for BatteryTray.exe.

.DESCRIPTION
    100% local Win32 P/Invoke stress harness (zero external dependencies, zero mouse movement, zero focus theft).
    - Safely backs up %APPDATA%\BatteryTray\config.ini before starting and ALWAYS restores it in `finally`
      (including on Ctrl+C or errors), then relaunches BatteryTray.exe cleanly with the user's real config.
    - Runs dirty-startup checks (missing config.ini, empty config.ini, corrupted config.ini, forced kill/restart).
    - Continuously tortures UI & state: open/close Settings, show/hide Flyout, pin/unpin, sweep opacity 0%-100%,
      cycle tray icon modes, toggle AdvancedTwsBle (0 <-> 1), rotate all 13 languages (incl. CJK, es-an, gaster),
      and optionally open/cancel the modal Rename dialog (-IncludeModalDialogs).
    - In -SecondaryMonitor mode (enabled automatically when >1 monitor is detected), places all test windows
      inside the secondary monitor's WorkingArea with SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER and never calls
      SetCursorPos, SendInput, mouse_event, SendKeys, or SetForegroundWindow.
    - Samples WorkingSetPrivateKB, GDI objects, USER objects, Handles, and WM_NULL responsiveness every 5s
      to tests/stress_report.csv and writes a PASS / WARN / FAIL verdict to tests/stress_summary.txt.

.PARAMETER DurationMinutes
    Duration of the continuous UI & leak torture loop in minutes (default: 30, range: 0.5 to 60).

.PARAMETER SecondaryMonitor
    Place all windows on the secondary monitor without stealing focus (auto-enabled if >1 monitor exists).

.PARAMETER IncludeModalDialogs
    Also open and cancel the modal Rename dialog during cycles (omitted by default in -SecondaryMonitor mode
    so Win32 modal activation cannot interrupt fullscreen video on the primary monitor).

.PARAMETER ExePath
    Optional path to BatteryTray.exe. Defaults to <repo>\BatteryTray.exe.
#>
[CmdletBinding()]
param(
    [ValidateRange(0.5, 60.0)]
    [double]$DurationMinutes = 30,

    [switch]$SecondaryMonitor,

    [switch]$IncludeModalDialogs,

    [string]$ExePath = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# ---------------------------------------------------------------------------
# Win32 P/Invoke Definitions (NO SetCursorPos, SendInput, mouse_event, or SetForegroundWindow)
# ---------------------------------------------------------------------------
$win32Code = @"
using System;
using System.Runtime.InteropServices;

public static class Win32Stress {
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [DllImport("user32.dll")]
    public static extern bool SetProcessDpiAwarenessContext(IntPtr dpiContext);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindowW(string lpClassName, IntPtr lpWindowName);

    [DllImport("user32.dll")]
    public static extern bool IsWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool IsWindowVisible(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll")]
    public static extern bool GetClientRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll")]
    public static extern uint GetDpiForWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool SetWindowPos(
        IntPtr hWnd, IntPtr hWndInsertAfter,
        int X, int Y, int cx, int cy, uint uFlags);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern bool PostMessageW(IntPtr hWnd, uint Msg, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr SendMessageTimeoutW(
        IntPtr hWnd, uint Msg, IntPtr wParam, IntPtr lParam,
        uint fuFlags, uint uTimeout, out UIntPtr lpdwResult);

    [DllImport("user32.dll")]
    public static extern uint GetGuiResources(IntPtr hProcess, uint uiFlags);

    public const uint WM_NULL        = 0x0000;
    public const uint WM_CLOSE       = 0x0010;
    public const uint WM_KEYDOWN     = 0x0100;
    public const uint WM_COMMAND     = 0x0111;
    public const uint WM_LBUTTONDOWN = 0x0201;
    public const uint WM_LBUTTONUP   = 0x0202;
    public const uint WM_MOUSEWHEEL  = 0x020A;

    // BatteryTray non-activating WM_APP messages
    public const uint WM_APP_REQUEST_REFRESH  = 0x800B; // WM_APP + 11
    public const uint WM_APP_TOGGLE_PIN       = 0x800C; // WM_APP + 12
    public const uint WM_APP_WIDGET_MOVED     = 0x800D; // WM_APP + 13
    public const uint WM_APP_OPEN_SETTINGS_NA = 0x8015; // WM_APP + 21
    public const uint WM_APP_FLYOUT_NA        = 0x8016; // WM_APP + 22
    public const uint WM_APP_SET_LANG_NA      = 0x8017; // WM_APP + 23
    public const uint WM_APP_SET_LANG_IDX     = 0x8019; // WM_APP + 25
    public const uint WM_APP_TOGGLE_ADV_TWS   = 0x801A; // WM_APP + 26

    public const uint SWP_NOSIZE     = 0x0001;
    public const uint SWP_NOZORDER   = 0x0004;
    public const uint SWP_NOACTIVATE = 0x0010;

    public const uint SMTO_ABORTIFHUNG = 0x0002;
    public const uint GR_GDIOBJECTS    = 0;
    public const uint GR_USEROBJECTS   = 1;

    public static IntPtr MakeLParam(int lo, int hi) {
        int packed = ((hi & 0xFFFF) << 16) | (lo & 0xFFFF);
        return new IntPtr(packed);
    }

    public static IntPtr MakeWheelWParam(short wheelDelta) {
        int packed = ((int)(ushort)wheelDelta) << 16;
        return new IntPtr(packed);
    }
}
"@

if (-not ("Win32Stress" -as [type])) {
    Add-Type -TypeDefinition $win32Code
}
# Enable Per-Monitor DPI Awareness V2 (-4) so Screen.AllScreens and SetWindowPos use physical pixels
[void][Win32Stress]::SetProcessDpiAwarenessContext([IntPtr]::new(-4))
Add-Type -AssemblyName System.Windows.Forms

# ---------------------------------------------------------------------------
# Paths & Monitor Configuration
# ---------------------------------------------------------------------------
$TestsDir = $PSScriptRoot
$ProjectRoot = Split-Path -Parent $TestsDir
if ([string]::IsNullOrWhiteSpace($ExePath)) {
    $ExePath = Join-Path $ProjectRoot 'BatteryTray.exe'
}
if (-not (Test-Path -LiteralPath $ExePath)) {
    throw "BatteryTray.exe not found at: $ExePath"
}

$ReportCsv  = Join-Path $TestsDir 'stress_report.csv'
$SummaryTxt = Join-Path $TestsDir 'stress_summary.txt'

$ConfigDir  = Join-Path $env:APPDATA 'BatteryTray'
$ConfigPath = Join-Path $ConfigDir 'config.ini'
$BackupPath = Join-Path $env:TEMP "BatteryTray_stress_backup_$PID.ini"

$allScreens = @([System.Windows.Forms.Screen]::AllScreens)
$secScreen  = $allScreens | Where-Object { -not $_.Primary } | Select-Object -First 1
$priScreen  = $allScreens | Where-Object { $_.Primary } | Select-Object -First 1

if ($PSBoundParameters.ContainsKey('SecondaryMonitor')) {
    $useSecondaryMonitor = [bool]$SecondaryMonitor
} else {
    $useSecondaryMonitor = ($null -ne $secScreen)
}

if ($useSecondaryMonitor -and ($null -eq $secScreen)) {
    Write-Warning "No secondary monitor detected; falling back to primary monitor WorkingArea with SWP_NOACTIVATE."
    $targetScreen = $priScreen
    $useSecondaryMonitor = $false
} elseif ($useSecondaryMonitor) {
    $targetScreen = $secScreen
} else {
    $targetScreen = $priScreen
}

$wa = $targetScreen.WorkingArea
$settingsTargetX = $wa.Left + 44
$settingsTargetY = $wa.Top + 44
$flyoutTargetX   = [Math]::Min($wa.Left + 548, $wa.Right - 436)
if ($flyoutTargetX -lt $wa.Left + 20) { $flyoutTargetX = $wa.Left + 20 }
$flyoutTargetY   = $wa.Top + 56

$runModalDialogs = [bool]$IncludeModalDialogs -or (-not $useSecondaryMonitor)

# ---------------------------------------------------------------------------
# Helper Functions
# ---------------------------------------------------------------------------
function Start-BatteryTrayNoActivate {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $ExePath
    $psi.WorkingDirectory = $ProjectRoot
    $psi.UseShellExecute = $false
    return [System.Diagnostics.Process]::Start($psi)
}

function Stop-AllBatteryTrayInstances {
    $hHost = [Win32Stress]::FindWindowW('BatteryTrayNativeHostWnd', [IntPtr]::Zero)
    if ($hHost -ne [IntPtr]::Zero) {
        [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
    }
    $deadline = (Get-Date).AddMilliseconds(1800)
    while ((Get-Date) -lt $deadline) {
        if (-not (Get-Process -Name 'BatteryTray' -ErrorAction SilentlyContinue)) { return }
        Start-Sleep -Milliseconds 60
    }
    $leftovers = @(Get-Process -Name 'BatteryTray' -ErrorAction SilentlyContinue)
    foreach ($lp in $leftovers) {
        try {
            Stop-Process -Id $lp.Id -Force -ErrorAction SilentlyContinue
            [void]$lp.WaitForExit(3000)
        } catch {}
    }
    Start-Sleep -Milliseconds 150
}

function Wait-HostWindow([int]$TimeoutMs = 4000) {
    $swWait = [System.Diagnostics.Stopwatch]::StartNew()
    while ($swWait.ElapsedMilliseconds -lt $TimeoutMs) {
        $h = [Win32Stress]::FindWindowW('BatteryTrayNativeHostWnd', [IntPtr]::Zero)
        if ($h -ne [IntPtr]::Zero) { return $h }
        Start-Sleep -Milliseconds 50
    }
    return [IntPtr]::Zero
}

function Test-WindowResponsive([IntPtr]$Hwnd, [uint32]$TimeoutMs = 2000) {
    if ($Hwnd -eq [IntPtr]::Zero -or -not [Win32Stress]::IsWindow($Hwnd)) { return $false }
    [UIntPtr]$res = [UIntPtr]::Zero
    $ret = [Win32Stress]::SendMessageTimeoutW(
        $Hwnd, [Win32Stress]::WM_NULL, [IntPtr]::Zero, [IntPtr]::Zero,
        [Win32Stress]::SMTO_ABORTIFHUNG, $TimeoutMs, [ref]$res)
    return ($ret -ne [IntPtr]::Zero)
}

function Move-ToTargetMonitorNoActivate([IntPtr]$Hwnd, [int]$PosX, [int]$PosY) {
    if ($Hwnd -eq [IntPtr]::Zero -or -not [Win32Stress]::IsWindow($Hwnd)) { return $false }
    $flags = [Win32Stress]::SWP_NOACTIVATE -bor [Win32Stress]::SWP_NOSIZE -bor [Win32Stress]::SWP_NOZORDER
    [void][Win32Stress]::SetWindowPos($Hwnd, [IntPtr]::Zero, $PosX, $PosY, 0, 0, $flags)
    $rc = New-Object Win32Stress+RECT
    if ([Win32Stress]::GetWindowRect($Hwnd, [ref]$rc)) {
        $cx = [int](($rc.Left + $rc.Right) / 2)
        $cy = [int](($rc.Top + $rc.Bottom) / 2)
        return ($cx -ge $wa.Left -and $cx -le $wa.Right -and $cy -ge $wa.Top -and $cy -le $wa.Bottom)
    }
    return $false
}

function Send-ClientClick([IntPtr]$Hwnd, [double]$DipX, [double]$DipY) {
    if ($Hwnd -eq [IntPtr]::Zero -or -not [Win32Stress]::IsWindow($Hwnd)) { return }
    $dpi = [Win32Stress]::GetDpiForWindow($Hwnd)
    if ($dpi -eq 0) { $dpi = 96 }
    $scale = $dpi / 96.0
    $px = [int][Math]::Round($DipX * $scale)
    $py = [int][Math]::Round($DipY * $scale)
    $lp = [Win32Stress]::MakeLParam($px, $py)
    [void][Win32Stress]::PostMessageW($Hwnd, [Win32Stress]::WM_LBUTTONDOWN, [IntPtr]::new(1), $lp)
    [void][Win32Stress]::PostMessageW($Hwnd, [Win32Stress]::WM_LBUTTONUP,   [IntPtr]::Zero,   $lp)
}

function Get-PrivateWorkingSetKB([int]$ProcessId) {
    try {
        $row = Get-CimInstance -ClassName Win32_PerfRawData_PerfProc_Process -Filter "IDProcess = $ProcessId" -ErrorAction Stop
        if ($null -ne $row -and $null -ne $row.WorkingSetPrivate) {
            return [long][Math]::Round([double]$row.WorkingSetPrivate / 1024.0)
        }
    } catch {}
    try {
        $p = Get-Process -Id $ProcessId -ErrorAction Stop
        return [long][Math]::Round([double]$p.PrivateMemorySize64 / 1024.0)
    } catch {
        return 0L
    }
}

# ---------------------------------------------------------------------------
# Backup Real User Configuration & Startup Registry Key BEFORE Touching Anything
# ---------------------------------------------------------------------------
$hadOriginalConfig   = Test-Path -LiteralPath $ConfigPath
$originalConfigBytes = $null
if ($hadOriginalConfig) {
    $originalConfigBytes = [System.IO.File]::ReadAllBytes($ConfigPath)
    [System.IO.File]::WriteAllBytes($BackupPath, $originalConfigBytes)
}

$RunRegPath       = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$RunRegValueNames = @('BatteryTrayMonitor', 'BatteryTray')
$originalRunState = @{}
foreach ($valName in $RunRegValueNames) {
    try {
        $regObj = Get-ItemProperty -Path $RunRegPath -Name $valName -ErrorAction Stop
        $originalRunState[$valName] = [string]$regObj.$valName
    } catch {
        $originalRunState[$valName] = $null
    }
}
$activeRunEntries = @($RunRegValueNames | Where-Object { $null -ne $originalRunState[$_] })

$dirtyBootResults = [System.Collections.Generic.List[string]]::new()
$dirtyBootAllPass = $true
$samples          = [System.Collections.Generic.List[pscustomobject]]::new()
$crashCount       = 0
$unexpectedRestarts = 0
$hangCount        = 0
$focusStolenCount = 0
$primaryFgChanges = 0
$secPlacementOk   = 0
$secPlacementChecks = 0
$modalCyclesRun   = 0
$totalCycles      = 0
$startWallTime    = Get-Date

Write-Host "============================================================" -ForegroundColor Cyan
Write-Host " BatteryTray Stress & Leak Harness" -ForegroundColor Cyan
Write-Host " Duration         : $DurationMinutes min"
Write-Host " SecondaryMonitor : $useSecondaryMonitor ($($targetScreen.DeviceName) WorkingArea=$($wa.Left),$($wa.Top) $($wa.Width)x$($wa.Height))"
Write-Host " ModalDialogs     : $runModalDialogs"
Write-Host " Config Backup    : $(if ($hadOriginalConfig) { "Saved ($($originalConfigBytes.Length) bytes)" } else { 'None existed (will clean up)' })"
Write-Host " Startup Run Key  : $(if ($activeRunEntries.Count -gt 0) { "Saved ($($activeRunEntries -join ', '))" } else { 'Not set' })"
Write-Host "============================================================" -ForegroundColor Cyan

try {
    Stop-AllBatteryTrayInstances
    if (-not (Test-Path -LiteralPath $ConfigDir)) {
        New-Item -ItemType Directory -Path $ConfigDir -Force | Out-Null
    }

    # -----------------------------------------------------------------------
    # PHASE A: Dirty Startup Tests
    # -----------------------------------------------------------------------
    Write-Host "[Phase A] Running dirty startup & forced-restart resilience checks..." -ForegroundColor Yellow

    # A1: Missing config.ini
    if (Test-Path -LiteralPath $ConfigPath) { Remove-Item -LiteralPath $ConfigPath -Force }
    $p1 = Start-BatteryTrayNoActivate
    $h1 = Wait-HostWindow 4000
    Start-Sleep -Milliseconds 350
    $ok1 = (-not $p1.HasExited) -and ($h1 -ne [IntPtr]::Zero) -and (Test-WindowResponsive $h1 2000)
    $dirtyBootResults.Add("1. Missing config.ini boot       : $(if ($ok1) { 'PASS' } else { 'FAIL' }) (PID=$($p1.Id))")
    if (-not $ok1) { $dirtyBootAllPass = $false }
    Stop-AllBatteryTrayInstances

    # A2: Empty 0-byte config.ini
    [System.IO.File]::WriteAllBytes($ConfigPath, [byte[]]@())
    $p2 = Start-BatteryTrayNoActivate
    $h2 = Wait-HostWindow 4000
    Start-Sleep -Milliseconds 350
    $ok2 = (-not $p2.HasExited) -and ($h2 -ne [IntPtr]::Zero) -and (Test-WindowResponsive $h2 2000)
    $dirtyBootResults.Add("2. Empty (0-byte) config.ini     : $(if ($ok2) { 'PASS' } else { 'FAIL' }) (PID=$($p2.Id))")
    if (-not $ok2) { $dirtyBootAllPass = $false }
    Stop-AllBatteryTrayInstances

    # A3: Corrupted / garbage config.ini
    $corruptIni = "@@CORRUPT_BINARY_GARBAGE@@`r`n[Settings]`r`nIconMode=-9999`r`nFlyoutOpacityPct=999999`r`nPollIntervalSec=0`r`nAdvancedTwsBle=invalid`r`nLanguage=unknown_xyz`r`n[Widget]`r`nPinned=0`r`nPosX=NaN`r`nPosY=NaN`r`n[HiddenDevices]`r`n=1`r`n"
    [System.IO.File]::WriteAllText($ConfigPath, $corruptIni, [System.Text.Encoding]::UTF8)
    $p3 = Start-BatteryTrayNoActivate
    $h3 = Wait-HostWindow 4000
    Start-Sleep -Milliseconds 350
    $ok3 = (-not $p3.HasExited) -and ($h3 -ne [IntPtr]::Zero) -and (Test-WindowResponsive $h3 2000)
    $dirtyBootResults.Add("3. Corrupted config.ini boot     : $(if ($ok3) { 'PASS' } else { 'FAIL' }) (PID=$($p3.Id))")
    if (-not $ok3) { $dirtyBootAllPass = $false }

    # A4: Forced termination + clean recovery boot (seed cached devices if user had them, placed on target monitor)
    if (-not $p3.HasExited) {
        Stop-Process -Id $p3.Id -Force -ErrorAction SilentlyContinue
        [void]$p3.WaitForExit(3000)
    }
    Start-Sleep -Milliseconds 200

    if ($hadOriginalConfig) {
        [System.IO.File]::WriteAllBytes($ConfigPath, $originalConfigBytes)
    } else {
        Remove-Item -LiteralPath $ConfigPath -Force -ErrorAction SilentlyContinue
    }

    $proc = Start-BatteryTrayNoActivate
    $hHost = Wait-HostWindow 5000
    Start-Sleep -Milliseconds 2300 # Let initial 2s startup trim & device scan settle
    $ok4 = (-not $proc.HasExited) -and ($hHost -ne [IntPtr]::Zero) -and (Test-WindowResponsive $hHost 2000)
    $dirtyBootResults.Add("4. Forced kill & clean recovery  : $(if ($ok4) { 'PASS' } else { 'FAIL' }) (PID=$($proc.Id))")
    if (-not $ok4) {
        $dirtyBootAllPass = $false
        throw "BatteryTray failed to start cleanly after forced restart."
    }

    foreach ($line in $dirtyBootResults) { Write-Host "  $line" }

    # Save widget target position on secondary/target monitor via WM_APP_WIDGET_MOVED
    [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_APP_WIDGET_MOVED, [IntPtr]::new($flyoutTargetX), [IntPtr]::new($flyoutTargetY))

    # -----------------------------------------------------------------------
    # PHASE B & C: Continuous UI Torture + 5-Second Leak/Hang Sampling
    # -----------------------------------------------------------------------
    "Timestamp,ElapsedSec,Cycle,WorkingSetPrivateKB,GdiObjects,UserObjects,Handles,UiResponsive,Alive" |
        Set-Content -LiteralPath $ReportCsv -Encoding UTF8

    $targetDurationSec = $DurationMinutes * 60.0
    $mainPid           = $proc.Id
    $initialFgHwnd     = [Win32Stress]::GetForegroundWindow()
    $lastObservedFg    = $initialFgHwnd
    $langCursor        = 0  # Rotates 0..13 (0=auto, 1..13 = all 13 languages incl. zh, ja, ko, eo, es-an, en-pirate, gaster)

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $nextSampleSec = 0.0

    $recordSample = {
        param([int]$CycleNum)
        $alive = $false
        $resp  = $false
        $ramKB = [long]0
        $gdi   = [uint32]0
        $usr   = [uint32]0
        $hnd   = 0

        if ($null -ne $proc -and -not $proc.HasExited) {
            $alive = $true
            $proc.Refresh()
            $hnd   = $proc.HandleCount
            $gdi   = [Win32Stress]::GetGuiResources($proc.Handle, [Win32Stress]::GR_GDIOBJECTS)
            $usr   = [Win32Stress]::GetGuiResources($proc.Handle, [Win32Stress]::GR_USEROBJECTS)
            $ramKB = Get-PrivateWorkingSetKB -ProcessId $proc.Id
            $hHostNow = [Win32Stress]::FindWindowW('BatteryTrayNativeHostWnd', [IntPtr]::Zero)
            $resp  = Test-WindowResponsive -Hwnd $hHostNow -TimeoutMs 2000
            $hSetNow = [Win32Stress]::FindWindowW('BatteryTrayNativeSettingsWnd', [IntPtr]::Zero)
            if ($resp -and $hSetNow -ne [IntPtr]::Zero -and [Win32Stress]::IsWindow($hSetNow)) {
                $resp = Test-WindowResponsive -Hwnd $hSetNow -TimeoutMs 2000
            }
            if (-not $resp) { $script:hangCount++ }
        } else {
            $script:crashCount++
        }

        $el = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
        $elStr = $el.ToString('F1', [System.Globalization.CultureInfo]::InvariantCulture)
        $ts = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
        $obj = [pscustomobject]@{
            Timestamp           = $ts
            ElapsedSec          = $el
            Cycle               = $CycleNum
            WorkingSetPrivateKB = $ramKB
            GdiObjects          = [int]$gdi
            UserObjects         = [int]$usr
            Handles             = [int]$hnd
            UiResponsive        = $resp
            Alive               = $alive
        }
        $samples.Add($obj)
        "$ts,$elStr,$CycleNum,$ramKB,$gdi,$usr,$hnd,$resp,$alive" | Add-Content -LiteralPath $ReportCsv -Encoding UTF8
        Write-Host ("  [t={0,6:F1}s | cyc={1,4}] RAM={2,5} KB | GDI={3,3} | USER={4,3} | Handles={5,4} | Resp={6} | Alive={7}" -f `
            $el, $CycleNum, $ramKB, $gdi, $usr, $hnd, $resp, $alive)
    }

    Write-Host "[Phase B/C] Starting continuous UI & state torture loop ($DurationMinutes min)..." -ForegroundColor Yellow
    & $recordSample 0
    $nextSampleSec = 5.0

    while ($sw.Elapsed.TotalSeconds -lt $targetDurationSec) {
        $totalCycles++

        # Verify process is alive; if it crashed, count failure and recover to collect diagnostics
        if ($proc.HasExited) {
            $crashCount++
            & $recordSample $totalCycles
            $proc = Start-BatteryTrayNoActivate
            $hHost = Wait-HostWindow 4000
            $unexpectedRestarts++
        }

        $hHost = [Win32Stress]::FindWindowW('BatteryTrayNativeHostWnd', [IntPtr]::Zero)
        if ($hHost -eq [IntPtr]::Zero) {
            Start-Sleep -Milliseconds 100
            continue
        }

        # Check foreground focus stability
        $curFg = [Win32Stress]::GetForegroundWindow()
        if ($curFg -ne [IntPtr]::Zero) {
            [uint32]$fgPid = 0
            [void][Win32Stress]::GetWindowThreadProcessId($curFg, [ref]$fgPid)
            if ($fgPid -eq [uint32]$proc.Id -and -not $runModalDialogs) {
                $focusStolenCount++
            }
            if ($curFg -ne $lastObservedFg) {
                $primaryFgChanges++
                $lastObservedFg = $curFg
            }
        }

        # 1. Open SettingsWindow non-intrusively on target monitor & enforce SetWindowPos(SWP_NOACTIVATE)
        [void][Win32Stress]::PostMessageW(
            $hHost, [Win32Stress]::WM_APP_OPEN_SETTINGS_NA,
            [IntPtr]::new($settingsTargetX), [IntPtr]::new($settingsTargetY))
        Start-Sleep -Milliseconds 80

        $hSettings = [Win32Stress]::FindWindowW('BatteryTrayNativeSettingsWnd', [IntPtr]::Zero)
        if ($hSettings -ne [IntPtr]::Zero) {
            $secPlacementChecks++
            if (Move-ToTargetMonitorNoActivate -Hwnd $hSettings -PosX $settingsTargetX -PosY $settingsTargetY) {
                $secPlacementOk++
            }
        }

        # 2. Open Flyout non-intrusively & reposition on target monitor with SetWindowPos(SWP_NOACTIVATE)
        $anchorPacked = [Win32Stress]::MakeLParam($flyoutTargetX + 120, $flyoutTargetY + 180)
        [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_APP_FLYOUT_NA, [IntPtr]::new(1), $anchorPacked)
        Start-Sleep -Milliseconds 70

        $hFlyout = [Win32Stress]::FindWindowW('BatteryTrayDirect2DFlyoutWnd', [IntPtr]::Zero)
        if ($hFlyout -ne [IntPtr]::Zero -and [Win32Stress]::IsWindowVisible($hFlyout)) {
            $secPlacementChecks++
            if (Move-ToTargetMonitorNoActivate -Hwnd $hFlyout -PosX $flyoutTargetX -PosY $flyoutTargetY) {
                $secPlacementOk++
            }
        }

        # 3. Pin / Unpin Flyout cycle (keeps saved coords on target monitor)
        [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_APP_TOGGLE_PIN, [IntPtr]::Zero, [IntPtr]::Zero)
        Start-Sleep -Milliseconds 50
        if ($hFlyout -ne [IntPtr]::Zero) {
            [void](Move-ToTargetMonitorNoActivate -Hwnd $hFlyout -PosX $flyoutTargetX -PosY $flyoutTargetY)
        }
        [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_APP_TOGGLE_PIN, [IntPtr]::Zero, [IntPtr]::Zero)
        Start-Sleep -Milliseconds 40

        if ($hSettings -ne [IntPtr]::Zero -and [Win32Stress]::IsWindow($hSettings)) {
            # Compute Settings client height in DIPs so dynamic cards are hit accurately
            $rcCli = New-Object Win32Stress+RECT
            [void][Win32Stress]::GetClientRect($hSettings, [ref]$rcCli)
            $winRc = New-Object Win32Stress+RECT
            [void][Win32Stress]::GetWindowRect($hSettings, [ref]$winRc)
            $dpi = [Win32Stress]::GetDpiForWindow($hSettings)
            if ($dpi -eq 0) { $dpi = 96 }
            $scale = $dpi / 96.0
            $clientHeightDip = ($rcCli.Bottom - $rcCli.Top) / $scale

            # 4. Cycle all 3 Tray Icon Style cards (SingleMinimal -> DualNumeric -> SingleNumeric)
            Send-ClientClick -Hwnd $hSettings -DipX 88.0  -DipY 124.0
            Start-Sleep -Milliseconds 35
            Send-ClientClick -Hwnd $hSettings -DipX 232.0 -DipY 124.0
            Start-Sleep -Milliseconds 35
            Send-ClientClick -Hwnd $hSettings -DipX 375.0 -DipY 124.0
            Start-Sleep -Milliseconds 35

            # 5. Sweep Opacity 0% <-> 100% via WM_MOUSEWHEEL + VK_LEFT/VK_RIGHT (no SetCapture, no focus steal)
            $wheelScreenX = $winRc.Left + [int][Math]::Round(220.0 * $scale)
            $wheelScreenY = $winRc.Top  + [int][Math]::Round(225.0 * $scale)
            $wheelLp      = [Win32Stress]::MakeLParam($wheelScreenX, $wheelScreenY)
            $wDown        = [Win32Stress]::MakeWheelWParam(-120)
            $wUp          = [Win32Stress]::MakeWheelWParam(120)

            for ($s = 0; $s -lt 26; $s++) {
                [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_MOUSEWHEEL, $wDown, $wheelLp)
            }
            [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_KEYDOWN, [IntPtr]::new(0x25), [IntPtr]::Zero) # VK_LEFT
            Start-Sleep -Milliseconds 60
            if ($hFlyout -ne [IntPtr]::Zero) {
                [void](Move-ToTargetMonitorNoActivate -Hwnd $hFlyout -PosX $flyoutTargetX -PosY $flyoutTargetY)
            }
            for ($s = 0; $s -lt 38; $s++) {
                [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_MOUSEWHEEL, $wUp, $wheelLp)
            }
            [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_KEYDOWN, [IntPtr]::new(0x27), [IntPtr]::Zero) # VK_RIGHT
            Start-Sleep -Milliseconds 60

            # 6. Toggle AdvancedTwsBle (0 <-> 1) twice via race-free WM_APP_TOGGLE_ADV_TWS (never misclicks ZONE_LANGUAGE on resize)
            [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_APP_TOGGLE_ADV_TWS, [IntPtr]::Zero, [IntPtr]::Zero)
            Start-Sleep -Milliseconds 110
            [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_APP_TOGGLE_ADV_TWS, [IntPtr]::Zero, [IntPtr]::Zero)
            Start-Sleep -Milliseconds 80

            # 7. Rotate 4 languages per cycle across all 13 languages + auto (en..zh,ja,ko,eo,es-an,en-pirate,gaster)
            for ($l = 0; $l -lt 4; $l++) {
                $langCursor = ($langCursor + 1) % 14 # 0=auto, 1..13 = 13 languages
                [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_APP_SET_LANG_IDX, [IntPtr]::new($langCursor), [IntPtr]::Zero)
                Start-Sleep -Milliseconds 45
            }

            # 8. Toggle first device row visibility off and back on (if >=1 device row exists)
            [void][Win32Stress]::GetClientRect($hSettings, [ref]$rcCli)
            $clientHeightDip = ($rcCli.Bottom - $rcCli.Top) / $scale
            if (($clientHeightDip - 160.0 - 12.0) -gt 285.0) {
                Send-ClientClick -Hwnd $hSettings -DipX 120.0 -DipY 297.0
                Start-Sleep -Milliseconds 35
                Send-ClientClick -Hwnd $hSettings -DipX 120.0 -DipY 297.0
                Start-Sleep -Milliseconds 35
            }

            # 9. Optional modal Rename dialog open/cancel (only if -IncludeModalDialogs is active)
            if ($runModalDialogs) {
                Send-ClientClick -Hwnd $hSettings -DipX 420.0 -DipY 297.0
                $dlgSw = [System.Diagnostics.Stopwatch]::StartNew()
                while ($dlgSw.ElapsedMilliseconds -lt 700) {
                    $hDlg = [Win32Stress]::FindWindowW('BatteryTrayNativeRenameDlg', [IntPtr]::Zero)
                    if ($hDlg -ne [IntPtr]::Zero) {
                        [void][Win32Stress]::PostMessageW($hDlg, [Win32Stress]::WM_COMMAND, [IntPtr]::new(204), [IntPtr]::Zero)
                        $modalCyclesRun++
                        break
                    }
                    Start-Sleep -Milliseconds 30
                }
                Start-Sleep -Milliseconds 40
            }

            # Re-check foreground focus while Settings + Flyout are both open
            $curFgMid = [Win32Stress]::GetForegroundWindow()
            if ($curFgMid -ne [IntPtr]::Zero -and -not $runModalDialogs) {
                [uint32]$fgPidMid = 0
                [void][Win32Stress]::GetWindowThreadProcessId($curFgMid, [ref]$fgPidMid)
                if ($fgPidMid -eq [uint32]$proc.Id) {
                    $focusStolenCount++
                }
            }

            # Mid-cycle responsiveness check while Settings D2D render target is active
            if (-not (Test-WindowResponsive -Hwnd $hSettings -TimeoutMs 2000)) {
                $hangCount++
            }

            # 10. Close SettingsWindow & hide Flyout cleanly (triggers D2D release + working set trim)
            [void][Win32Stress]::PostMessageW($hSettings, [Win32Stress]::WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
        }

        [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_APP_FLYOUT_NA, [IntPtr]::Zero, [IntPtr]::Zero)
        [void][Win32Stress]::PostMessageW($hHost, [Win32Stress]::WM_APP_REQUEST_REFRESH, [IntPtr]::Zero, [IntPtr]::Zero)
        Start-Sleep -Milliseconds 140

        # Sample every 5 seconds in an apples-to-apples post-cycle state
        if ($sw.Elapsed.TotalSeconds -ge $nextSampleSec) {
            & $recordSample $totalCycles
            while ($nextSampleSec -le $sw.Elapsed.TotalSeconds) {
                $nextSampleSec += 5.0
            }
        }
    }

    # Final post-loop sample
    Start-Sleep -Milliseconds 200
    & $recordSample $totalCycles

    # -----------------------------------------------------------------------
    # PHASE D: Verdict & Summary Generation (tests/stress_summary.txt)
    # -----------------------------------------------------------------------
    $postWarmup = @($samples | Where-Object { $_.Cycle -ge 2 })
    if ($postWarmup.Count -lt 2) { $postWarmup = @($samples) }

    if ($targetDurationSec -ge 180.0) {
        $firstStart = $postWarmup[0].ElapsedSec
        $firstWin   = @($postWarmup | Where-Object { $_.ElapsedSec -le ($firstStart + 60.0) })
        $lastEnd    = $postWarmup[$postWarmup.Count - 1].ElapsedSec
        $lastWin    = @($postWarmup | Where-Object { $_.ElapsedSec -ge ($lastEnd - 60.0) })
    } else {
        $half     = [Math]::Max(1, [int][Math]::Floor($postWarmup.Count / 2.0))
        $firstWin = @($postWarmup | Select-Object -First $half)
        $lastWin  = @($postWarmup | Select-Object -Skip $half)
        if ($lastWin.Count -eq 0) { $lastWin = @($postWarmup | Select-Object -Last 1) }
    }

    $avgFirstRam = [Math]::Round(($firstWin | Measure-Object -Property WorkingSetPrivateKB -Average).Average, 1)
    $avgLastRam  = [Math]::Round(($lastWin  | Measure-Object -Property WorkingSetPrivateKB -Average).Average, 1)
    $avgFirstGdi = [Math]::Round(($firstWin | Measure-Object -Property GdiObjects -Average).Average, 1)
    $avgLastGdi  = [Math]::Round(($lastWin  | Measure-Object -Property GdiObjects -Average).Average, 1)
    $avgFirstUsr = [Math]::Round(($firstWin | Measure-Object -Property UserObjects -Average).Average, 1)
    $avgLastUsr  = [Math]::Round(($lastWin  | Measure-Object -Property UserObjects -Average).Average, 1)
    $avgFirstHnd = [Math]::Round(($firstWin | Measure-Object -Property Handles -Average).Average, 1)
    $avgLastHnd  = [Math]::Round(($lastWin  | Measure-Object -Property Handles -Average).Average, 1)

    $deltaRam = [Math]::Round($avgLastRam - $avgFirstRam, 1)
    $deltaGdi = [Math]::Round($avgLastGdi - $avgFirstGdi, 1)
    $deltaUsr = [Math]::Round($avgLastUsr - $avgFirstUsr, 1)
    $deltaHnd = [Math]::Round($avgLastHnd - $avgFirstHnd, 1)

    $reasons = [System.Collections.Generic.List[string]]::new()
    $verdict = 'PASS'

    if (-not $dirtyBootAllPass) {
        $verdict = 'FAIL'
        $reasons.Add('One or more dirty-startup resilience tests failed.')
    }
    if ($crashCount -gt 0 -or $unexpectedRestarts -gt 0 -or ($samples | Where-Object { -not $_.Alive })) {
        $verdict = 'FAIL'
        $reasons.Add("Detected crashes ($crashCount) or unexpected restarts ($unexpectedRestarts).")
    }
    if ($hangCount -gt 0 -or ($samples | Where-Object { -not $_.UiResponsive })) {
        $verdict = 'FAIL'
        $reasons.Add("Detected UI unresponsiveness / WM_NULL timeout ($hangCount).")
    }
    if ($useSecondaryMonitor -and -not $runModalDialogs -and $focusStolenCount -gt 0) {
        $verdict = 'FAIL'
        $reasons.Add("BatteryTray stole foreground focus $focusStolenCount time(s) in non-intrusive SecondaryMonitor mode.")
    }
    if ($deltaRam -gt 4096 -or $deltaGdi -gt 25 -or $deltaUsr -gt 25 -or $deltaHnd -gt 80) {
        $verdict = 'FAIL'
        $reasons.Add("Sustained resource leak detected (dRAM=${deltaRam}KB, dGDI=${deltaGdi}, dUSER=${deltaUsr}, dHandles=${deltaHnd}).")
    } elseif ($verdict -eq 'PASS' -and ($deltaRam -gt 1536 -or $deltaGdi -gt 8 -or $deltaUsr -gt 8 -or $deltaHnd -gt 35)) {
        $verdict = 'WARN'
        $reasons.Add("Moderate resource drift detected (dRAM=${deltaRam}KB, dGDI=${deltaGdi}, dUSER=${deltaUsr}, dHandles=${deltaHnd}).")
    }

    if ($reasons.Count -eq 0) {
        $reasons.Add('Zero crashes, zero hangs, zero focus theft, and stable RAM/GDI/USER/Handle metrics.')
    }

    $initSample  = $samples[0]
    $finalSample = $samples[$samples.Count - 1]

    $summaryLines = @(
        "============================================================",
        " BatteryTray Automated Stress & Leak Summary",
        "============================================================",
        "VERDICT                : $verdict",
        "Reason                 : $($reasons -join ' ')",
        "Start Time             : $($startWallTime.ToString('yyyy-MM-dd HH:mm:ss'))",
        "End Time               : $((Get-Date).ToString('yyyy-MM-dd HH:mm:ss'))",
        "Configured Duration    : $DurationMinutes min ($([Math]::Round($sw.Elapsed.TotalSeconds, 1)) s elapsed)",
        "Target PID             : $mainPid",
        "Total UI Cycles        : $totalCycles",
        "Total CSV Samples      : $($samples.Count)",
        "Secondary Monitor Mode : $useSecondaryMonitor ($($targetScreen.DeviceName) WorkingArea=$($wa.Left),$($wa.Top) $($wa.Width)x$($wa.Height))",
        "Target Bounds Verified : $secPlacementOk / $secPlacementChecks checks inside target monitor",
        "Focus Stolen By App    : $focusStolenCount",
        "Primary FG HWND Shifts : $primaryFgChanges",
        "Modal Dialog Cycles    : $(if ($runModalDialogs) { $modalCyclesRun } else { 'Skipped (non-intrusive secondary monitor mode)' })",
        "",
        "--- Dirty Startup Resilience ---"
    ) + $dirtyBootResults + @(
        "",
        "--- Raw Endpoint Snapshots ---",
        "Initial (t=0s, idle)   : RAM=$($initSample.WorkingSetPrivateKB) KB | GDI=$($initSample.GdiObjects) | USER=$($initSample.UserObjects) | Handles=$($initSample.Handles)",
        "Final   (t=$($finalSample.ElapsedSec)s)      : RAM=$($finalSample.WorkingSetPrivateKB) KB | GDI=$($finalSample.GdiObjects) | USER=$($finalSample.UserObjects) | Handles=$($finalSample.Handles)",
        "",
        "--- Steady-State Window Comparison (Post-Warmup First Window vs Last Window) ---",
        "WorkingSetPrivate (KB) : $avgFirstRam -> $avgLastRam  (Delta: $(if ($deltaRam -ge 0) { "+$deltaRam" } else { "$deltaRam" }) KB)",
        "GDI Objects            : $avgFirstGdi -> $avgLastGdi  (Delta: $(if ($deltaGdi -ge 0) { "+$deltaGdi" } else { "$deltaGdi" }))",
        "USER Objects           : $avgFirstUsr -> $avgLastUsr  (Delta: $(if ($deltaUsr -ge 0) { "+$deltaUsr" } else { "$deltaUsr" }))",
        "Kernel Handles         : $avgFirstHnd -> $avgLastHnd  (Delta: $(if ($deltaHnd -ge 0) { "+$deltaHnd" } else { "$deltaHnd" }))",
        "Crashes / Restarts     : $crashCount / $unexpectedRestarts",
        "UI Hangs (WM_NULL>2s)  : $hangCount",
        "============================================================"
    )

    $summaryText = $summaryLines -join "`r`n"
    Set-Content -LiteralPath $SummaryTxt -Value $summaryText -Encoding UTF8

    Write-Host ""
    Write-Host $summaryText -ForegroundColor $(if ($verdict -eq 'PASS') { 'Green' } elseif ($verdict -eq 'WARN') { 'Yellow' } else { 'Red' })
}
finally {
    Write-Host "[Cleanup] Stopping stress instance and restoring user config.ini..." -ForegroundColor Cyan
    try {
        Stop-AllBatteryTrayInstances
    } catch {}

    try {
        if ($hadOriginalConfig -and $null -ne $originalConfigBytes) {
            if (-not (Test-Path -LiteralPath $ConfigDir)) {
                New-Item -ItemType Directory -Path $ConfigDir -Force | Out-Null
            }
            [System.IO.File]::WriteAllBytes($ConfigPath, $originalConfigBytes)
        } elseif ($hadOriginalConfig -and (Test-Path -LiteralPath $BackupPath)) {
            Copy-Item -LiteralPath $BackupPath -Destination $ConfigPath -Force
        } else {
            if (Test-Path -LiteralPath $ConfigPath) {
                Remove-Item -LiteralPath $ConfigPath -Force -ErrorAction SilentlyContinue
            }
        }
    } finally {
        if (Test-Path -LiteralPath $BackupPath) {
            Remove-Item -LiteralPath $BackupPath -Force -ErrorAction SilentlyContinue
        }
    }

    # Restore Windows Startup Run Registry value(s)
    try {
        foreach ($valName in $RunRegValueNames) {
            if ($null -ne $originalRunState[$valName]) {
                Set-ItemProperty -Path $RunRegPath -Name $valName -Value $originalRunState[$valName] -Type String -ErrorAction Stop
            } else {
                Remove-ItemProperty -Path $RunRegPath -Name $valName -ErrorAction SilentlyContinue
            }
        }
    } catch {
        Write-Warning "Could not restore Startup Run registry value: $_"
    }

    # Relaunch BatteryTray cleanly with the user's restored configuration (detached via WMI so subshell exit won't kill it)
    try {
        $cimRes = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{
            CommandLine      = "`"$ExePath`""
            CurrentDirectory = $ProjectRoot
        } -ErrorAction SilentlyContinue
        if ($null -eq $cimRes -or $cimRes.ReturnValue -ne 0) {
            [void](Start-BatteryTrayNoActivate)
        }
        Write-Host "[Cleanup] Restored %APPDATA%\BatteryTray\config.ini + Startup Run key and relaunched BatteryTray.exe." -ForegroundColor Green
    } catch {
        Write-Warning "Could not relaunch BatteryTray.exe automatically: $_"
    }
}
