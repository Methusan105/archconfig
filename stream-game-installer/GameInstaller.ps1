#requires -Version 5.1
<#
.SYNOPSIS
  All-in-one game installer utility: pack a folder into split tar parts +
  manifest, direct-stream download+extract with resume, or sample download
  speed for an accurate ETA. Pure .NET (HttpClient, ConvertFrom-Json) plus
  Windows' bundled tar.exe (bsdtar, Windows 10 1803+) -- no compiler, no
  external dependencies, nothing to install.

.PARAMETER Mode
  "pack", "install", "speedtest", or omit for an interactive menu.

.PARAMETER TarPath
  The tar binary to drive. Defaults to tar.exe (bsdtar, %WINDIR%\System32).
  Point it at another bsdtar/GNU tar if yours lives elsewhere.

.EXAMPLE
  .\GameInstaller.ps1
  (shows the menu)

.EXAMPLE
  .\GameInstaller.ps1 -Mode install -InputSource "https://github.com/user/repo/releases/tag/v1"

.EXAMPLE
  $env:GH_TOKEN = "..."   # only for a private repository
  .\GameInstaller.ps1 -Mode install -InputSource "https://github.com/user/private/releases/tag/v1"

.EXAMPLE
  .\GameInstaller.ps1 -Mode pack -GameDir "C:\Games\MyGame" -OutputDir ".\packed" -PartSizeMb 2000

.NOTES
  Resume design: the byte count written into tar's stdin is tracked, so a
  connection that drops mid-part re-requests from that exact offset (HTTP
  Range) and tar keeps seeing one unbroken stream. If a server ignores the
  Range header and sends a fresh 200 instead of 206, the transfer aborts
  rather than risk duplicating bytes.

  Because a fresh tar.exe has no memory of a previous stream position, a
  rerun after the whole script dies can only resume at a member boundary --
  so the installer watches the bytes as they pass and checkpoints the last
  tar header it saw, in .stream-install.state inside the target. A rerun
  reads that, resumes there with Range, and re-extracts at most the one
  member that was in flight. No archive is cached to disk either way.

  First run: if Windows blocks this ("running scripts is disabled on this
  system"), either run once:
    Set-ExecutionPolicy RemoteSigned -Scope CurrentUser
  or launch with:
    powershell -ExecutionPolicy Bypass -File GameInstaller.ps1
#>

param(
    [ValidateSet("menu", "ui", "pack", "install", "speedtest", "check")]
    [string]$Mode = "menu",
    [string]$GameDir,
    [string]$OutputDir,
    [int]$PartSizeMb = 2000,
    [string]$InputSource,
    [string]$InstallDir,
    [string]$UpdateFrom,
    [switch]$Payload,
    [string]$TargetVersion,
    [Alias("Removed")]
    [string]$RemovedList,
    [string]$Link,
    [string]$Requires,
    [string]$BatchParent,
    [switch]$NoBrowser,
    [string]$TarPath = "tar.exe",
    [int]$Port = 8477,
    [string]$Repo = "Methusan105/Games-and-Programs"
)

[System.Net.ServicePointManager]::SecurityProtocol = [System.Net.SecurityProtocolType]::Tls12
try {
    [System.Net.ServicePointManager]::SecurityProtocol = `
        [System.Net.ServicePointManager]::SecurityProtocol -bor [System.Net.SecurityProtocolType]::Tls13
} catch { }

Add-Type -AssemblyName System.Net.Http

# Windows PowerShell 5.1 is a different runtime: .NET Framework typing, culture-bound
# conversions and its own HttpClient quirks, which is where "cannot convert value"
# comes from. Everything here is tested on PowerShell 7, so say that plainly instead
# of failing somewhere in the middle of an install.
if ($PSVersionTable.PSVersion.Major -lt 7) {
    Write-Host ""
    Write-Host "  This needs PowerShell 7 (pwsh), not Windows PowerShell $($PSVersionTable.PSVersion)."
    Write-Host "  Install it once with:  winget install --id Microsoft.PowerShell"
    Write-Host "  Then run:              pwsh -File GameInstaller.ps1"
    Write-Host ""
    exit 1
}


$script:Version = "5.23.37"
$script:MaxPartRetries = 8
$script:ChunkSize = 512KB
$script:SampleBytes = 8MB
$script:StateFileName = ".stream-install.state"
$script:CheckpointSlack = 2MB
$script:TarBlock = 512

# ------------------------- Presentation -------------------------

function Get-Style {
    $style = @{
        Color   = $false
        Unicode = $false
        Escapes = $false
        Width   = 80
    }

    try {
        $style.Width = [Console]::WindowWidth
    } catch { $style.Width = 80 }
    if ($style.Width -lt 40) { $style.Width = 80 }

    try {
        $style.Escapes = [bool]$Host.UI.SupportsVirtualTerminal
    } catch { $style.Escapes = $false }

    $style.Color = $style.Escapes
    if ($env:NO_COLOR) { $style.Color = $false }
    if ($env:TERM -eq "dumb") { $style.Color = $false; $style.Escapes = $false }

    $encoding = ""
    try { $encoding = [Console]::OutputEncoding.WebName } catch { }
    $style.Unicode = $style.Escapes -and ($encoding -match 'utf-?8')
    return $style
}

function Format-Bytes {
    param([double]$Value)
    $units = @("B", "KiB", "MiB", "GiB", "TiB")
    $unit = 0
    while ($Value -ge 1024 -and $unit -lt 4) { $Value = $Value / 1024; $unit++ }
    if ($unit -eq 0) { return "{0:F0} {1}" -f $Value, $units[$unit] }
    return "{0:F2} {1}" -f $Value, $units[$unit]
}

function Format-Rate {
    param([double]$BytesPerSecond)
    return (Format-Bytes $BytesPerSecond) + "/s"
}

function Format-Time {
    param([double]$Seconds)
    if ($Seconds -lt 0 -or [double]::IsNaN($Seconds) -or [double]::IsInfinity($Seconds)) { return "unknown" }
    $ts = [TimeSpan]::FromSeconds($Seconds)
    if ($ts.TotalHours -ge 1) {
        return "{0}h {1:D2}m {2:D2}s" -f [int]$ts.TotalHours, $ts.Minutes, $ts.Seconds
    }
    return "{0}m {1:D2}s" -f [int]$ts.TotalMinutes, $ts.Seconds
}

function Get-Dot {
    param($Style)
    if ($Style.Unicode) { return [char]0x00B7 }
    return "-"
}

function Get-Arrow {
    param($Style)
    if ($Style.Unicode) { return [char]0x2192 }
    return "->"
}

function Write-Header {
    param($Style, [string]$Title, [string]$Details)

    $glyph = "-"; $tl = "+"; $tr = "+"; $bl = "+"; $br = "+"; $v = "|"
    if ($Style.Unicode) {
        $glyph = [char]0x2500; $tl = [char]0x256D; $tr = [char]0x256E
        $bl = [char]0x2570; $br = [char]0x256F; $v = [char]0x2502
    }

    $box = [math]::Min($Style.Width - 2, 74)
    if ($box -lt 26) { $box = 26 }
    $inner = $box - 2
    $rule = ([string]$glyph) * $inner

    Write-Host ("  {0}{1}{2}" -f $tl, $rule, $tr)
    foreach ($line in @($Title, $Details)) {
        if (-not $line) { continue }
        $shown = $line
        if ($shown.Length -gt $inner - 1) { $shown = $shown.Substring(0, $inner - 1) }
        $padding = " " * [math]::Max(0, $inner - $shown.Length - 1)
        Write-Host ("  {0} {1}{2}{0}" -f $v, $shown, $padding)
    }
    Write-Host ("  {0}{1}{2}" -f $bl, $rule, $br)
    Write-Host ""
}

function Write-Summary {
    param($Style, [string]$Headline, [string]$Path)

    $mark = "*"
    if ($Style.Unicode) { $mark = [char]0x2714 }
    Write-Host ""
    Write-Host ("  {0} {1}" -f $mark, $Headline)
    Write-Host ("  {0} {1}" -f (Get-Arrow $Style), $Path)
    Write-Host ""
}

function Show-Progress {
    param($Style, [uint64]$Current, [uint64]$Total, [double]$Seconds, [double]$Smoothed, [string]$Phase)

    if ($Total -eq 0 -or $Current -eq 0) { return }

    $fraction = [math]::Min(1.0, $Current / $Total)
    $percent = "{0}%" -f [int]($fraction * 100)
    $tail = "{0}  {1} / {2}  {3}  ETA {4}" -f `
        $percent, (Format-Bytes $Current), (Format-Bytes $Total), (Format-Rate $Smoothed),
        (Format-Time ([math]::Max(0, ($Total - $Current)) / [math]::Max(1, $Smoothed)))

    $barWidth = $Style.Width - 2 - $tail.Length - 3
    if ($barWidth -lt 6) { $barWidth = 6 }
    if ($barWidth -gt 44) { $barWidth = 44 }

    $bar = ""
    if ($Style.Unicode) {
        $exact = $fraction * $barWidth
        $filled = [int][math]::Floor($exact)
        $partialGlyphs = @("", [string][char]0x258f, [string][char]0x258e, [string][char]0x258d,
                           [string][char]0x258c, [string][char]0x258b, [string][char]0x258a,
                           [string][char]0x2589)
        $remainder = [int](($exact - $filled) * 8.0 + 0.5)
        if ($remainder -gt 7) { $remainder = 7 }
        $bar = ([string][char]0x2588) * $filled
        if ($filled -lt $barWidth -and $remainder -gt 0) { $bar += $partialGlyphs[$remainder] }
        $used = $filled + $(if ($remainder -gt 0) { 1 } else { 0 })
        $bar += ([string][char]0x2591) * ($barWidth - $used)
    } else {
        $filled = [int]($fraction * $barWidth)
        $bar = ("#" * $filled) + ("-" * ($barWidth - $filled))
    }

    $line = "  {0}  {1}" -f $bar, $tail
    if ($Style.Escapes) {
        Write-Host -NoNewline ("`r" + ([char]27) + "[2K" + $line)
    } else {
        Write-Host $line
    }
}

# ------------------------- Tar member scanning -------------------------

# The scanner runs for every byte that streams past, and a PowerShell class costs a
# core to do it: 286 MiB took 14 s of CPU. The same logic compiled once is free by
# comparison. The PowerShell class stays as the fallback for a locked-down host.
try {
    Add-Type -TypeDefinition @'
using System;
public sealed class TarScannerCore {
    private readonly byte[] block = new byte[512];
    private long position, blockStart, lastHeader;
    private int headers, filled;
    private bool have;
    public bool Have { get { return have; } }
    public long LastHeader { get { return lastHeader; } }
    public int Headers { get { return headers; } }
    public void Reset(long offset) {
        position = offset - (offset % 512);
        blockStart = position;
        filled = 0;
        lastHeader = 0;
        headers = 0;
        have = false;
    }
    private static bool IsHeader(byte[] b) {
        if (b[257] != (byte)'u' || b[258] != (byte)'s' || b[259] != (byte)'t' ||
            b[260] != (byte)'a' || b[261] != (byte)'r') return false;
        long stored = 0; bool digits = false;
        for (int i = 148; i < 156; i++) {
            int c = b[i];
            if (c == 0 || c == 32) break;
            if (c < 48 || c > 55) return false;
            digits = true;
            stored = stored * 8 + (c - 48);
        }
        if (!digits) return false;
        long sum = 0;
        for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? 32 : b[i];
        return sum == stored;
    }
    public void Feed(byte[] data, int count) {
        int index = 0;
        while (index < count) {
            int take = Math.Min(count - index, 512 - filled);
            Array.Copy(data, index, block, filled, take);
            filled += take;
            index += take;
            position += take;
            if (filled == 512) {
                if (IsHeader(block)) {
                    lastHeader = blockStart;
                    have = true;
                    headers++;
                }
                blockStart += 512;
                filled = 0;
            }
        }
    }
}
'@
} catch { }

class TarScanner {
    [long]$Position = 0
    [long]$BlockStart = 0
    [long]$LastHeader = 0
    [int]$Headers = 0
    [bool]$Have = $false
    [byte[]]$Block = [byte[]]::new(512)
    [int]$Filled = 0

    [void] Reset([long]$offset) {
        $this.Position = $offset - ($offset % 512)
        $this.BlockStart = $this.Position
        $this.Filled = 0
        $this.LastHeader = 0
        $this.Headers = 0
        $this.Have = $false
    }

    [bool] IsHeader([byte[]]$block) {
        $magic = [System.Text.Encoding]::ASCII.GetString($block, 257, 5)
        if ($magic -ne "ustar") { return $false }

        $stored = 0L
        $digits = $false
        for ($i = 148; $i -lt 156; $i++) {
            $c = [int]$block[$i]
            if ($c -eq 0 -or $c -eq 32) { break }
            if ($c -lt 48 -or $c -gt 55) { return $false }
            $digits = $true
            $stored = $stored * 8 + ($c - 48)
        }
        if (-not $digits) { return $false }

        $sum = 0L
        for ($i = 0; $i -lt 512; $i++) {
            if ($i -ge 148 -and $i -lt 156) { $sum += 32 } else { $sum += [int]$block[$i] }
        }
        return $sum -eq $stored
    }

    [void] Feed([byte[]]$buffer, [int]$count) {
        $index = 0
        while ($index -lt $count) {
            $take = [math]::Min($count - $index, 512 - $this.Filled)
            [System.Array]::Copy($buffer, $index, $this.Block, $this.Filled, $take)
            $this.Filled += $take
            $index += $take
            $this.Position += $take

            if ($this.Filled -eq 512) {
                if ($this.IsHeader($this.Block)) {
                    $this.LastHeader = $this.BlockStart
                    $this.Have = $true
                    $this.Headers++
                }
                $this.BlockStart += 512
                $this.Filled = 0
            }
        }
    }
}

# ------------------------- Resume state -------------------------

function Get-StatePath {
    param([string]$TargetPath)
    return (Join-Path $TargetPath $script:StateFileName)
}

function Save-ResumePoint {
    param([string]$TargetPath, [string]$GameTitle, [int]$Part, [long]$Offset)

    try {
        $lines = @("stream-install 2", "game $GameTitle", "part $Part", "offset $Offset")
        Set-Content -Path (Get-StatePath $TargetPath) -Value $lines -Encoding ASCII
    } catch { }
}

function Read-ResumePoint {
    param([string]$TargetPath, [string]$GameTitle)

    $point = @{ Valid = $false; Part = 0; Offset = [long]0 }
    $path = Get-StatePath $TargetPath
    if (-not (Test-Path $path)) { return $point }

    $lines = @(Get-Content -Path $path -ErrorAction SilentlyContinue)
    if ($lines.Count -lt 4 -or $lines[0] -ne "stream-install 2") { return $point }

    $fields = @{}
    foreach ($line in $lines[1..($lines.Count - 1)]) {
        $space = $line.IndexOf(' ')
        if ($space -lt 0) { continue }
        $fields[$line.Substring(0, $space)] = $line.Substring($space + 1)
    }

    if ($fields['game'] -ne $GameTitle) { return $point }
    try {
        $point.Part = [int]$fields['part']
        $point.Offset = [long]$fields['offset']
        $point.Valid = $point.Part -ge 0
    } catch { $point.Valid = $false }
    return $point
}

function Clear-ResumePoint {
    param([string]$TargetPath)
    try { Remove-Item -Path (Get-StatePath $TargetPath) -Force -ErrorAction SilentlyContinue } catch { }
}

# ConvertFrom-Json turns ISO-8601 strings into [datetime], which then serialises in
# the local short-date format. Both tools have to compare the same text, so always
# route timestamps through here.
function Format-Timestamp {
    param($Value)
    if ($null -eq $Value) { return "" }
    if ($Value -is [datetime]) { return $Value.ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ") }
    return [string]$Value
}

function Get-EpochSeconds {
    param([datetime]$When)
    return [int64](($When.ToUniversalTime() - [datetime]::new(1970, 1, 1, 0, 0, 0, [System.DateTimeKind]::Utc)).TotalSeconds)
}

function Get-PackPrefix {
    param($Manifest)
    $prefix = ""
    foreach ($entry in @($Manifest.structure)) {
        if (-not $entry -or -not $entry.relative_path) { return "" }
        $path = [string]$entry.relative_path
        $slash = $path.IndexOf('/')
        if ($slash -le 0) { return "" }
        $head = $path.Substring(0, $slash)
        if (-not $prefix) { $prefix = $head }
        elseif ($prefix -ne $head) { return "" }
    }
    return $prefix
}

# A base packed from one level too high lands inside its own folder; record that so
# later updates, which usually carry no prefix, are applied inside it too.
function Set-RootPrefix {
    param([string]$TargetPath, $Manifest)
    $recordPath = Join-Path $TargetPath ".stream-install.json"
    if (-not (Test-Path $recordPath)) { return }
    try {
        $record = Get-Content -Raw -Path $recordPath | ConvertFrom-Json
        if ($record.root_prefix) { return }
        $prefix = Get-PackPrefix -Manifest $Manifest
        if (-not $prefix) { return }
        $record | Add-Member -NotePropertyName root_prefix -NotePropertyValue $prefix -Force
        $record | ConvertTo-Json | Set-Content -Path $recordPath -Encoding UTF8
    } catch { }
}

# Where this payload belongs: inside the folder the game lives in when its own top
# level names are not in the install root but are inside that folder.
function Resolve-ExtractTarget {
    param([string]$TargetPath, $Manifest)
    if (-not $Manifest.patch) { return $TargetPath }
    $recordPath = Join-Path $TargetPath ".stream-install.json"
    if (-not (Test-Path $recordPath)) { return $TargetPath }
    try {
        $record = Get-Content -Raw -Path $recordPath | ConvertFrom-Json
        $root = [string]$record.root_prefix
        if (-not $root) { return $TargetPath }
        $candidate = Join-Path $TargetPath $root
        if (-not (Test-Path -LiteralPath $candidate -PathType Container)) { return $TargetPath }
        $tops = @{}
        foreach ($entry in @($Manifest.structure)) {
            $path = [string]$entry.relative_path
            $slash = $path.IndexOf('/')
            if ($slash -gt 0) { $tops[$path.Substring(0, $slash)] = $true }
        }
        if ($tops.Count -eq 0) { return $TargetPath }
        $atRoot = $false
        $inGame = $true
        foreach ($name in $tops.Keys) {
            if (Test-Path -LiteralPath (Join-Path $TargetPath $name)) { $atRoot = $true }
            if (-not (Test-Path -LiteralPath (Join-Path $candidate $name))) { $inGame = $false }
        }
        if (-not $atRoot -and $inGame) {
            Write-Host ("  this game lives in `"{0}/`" - applying the update there" -f $root)
            return $candidate
        }
    } catch { }
    return $TargetPath
}

function Write-InstallRecord {
    param([string]$TargetPath, [string]$GameTitle, [string]$Created, [uint64]$ArchiveBytes,
          [string]$TargetVersion)

    $applied = @()
    $recordPath = Join-Path $TargetPath ".stream-install.json"
    if (Test-Path $recordPath) {
        try {
            $previous = Get-Content -Raw -Path $recordPath | ConvertFrom-Json
            if ($previous.applied) { $applied = @($previous.applied) }
        } catch { }
    }
    if ($TargetVersion -and ($applied -notcontains $TargetVersion)) { $applied += $TargetVersion }

    $rootPrefix = ""
    if (Test-Path $recordPath) {
        try {
            $previous = Get-Content -Raw -Path $recordPath | ConvertFrom-Json
            if ($previous.root_prefix) { $rootPrefix = [string]$previous.root_prefix }
        } catch { }
    }

    $record = [ordered]@{
        game_title    = $GameTitle
        root_prefix   = $rootPrefix
        target_version = $TargetVersion
        applied       = $applied
        created_utc   = $Created
        archive_bytes = $ArchiveBytes
        installed_at  = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
    }
    try {
        $record | ConvertTo-Json | Set-Content -Path (Join-Path $TargetPath ".stream-install.json") -Encoding UTF8
    } catch { }
}

# tar can add and overwrite but never delete, so a patch's removed list has to be
# applied by hand or the update leaves the old files in place.
function Remove-StaleFiles {
    param($Manifest, [string]$TargetPath)

    $stale = @($Manifest.removed)
    if ($stale.Count -eq 0) { return 0 }

    $count = 0
    foreach ($relative in $stale) {
        if (-not $relative) { continue }
        if ($relative -match '^\.\.' -or $relative -match '^/' -or $relative -match '^[A-Za-z]:') { continue }

        $path = Join-Path $TargetPath ($relative -replace '/', '\')
        if (Test-Path -LiteralPath $path) {
            Remove-Item -LiteralPath $path -Recurse -Force -ErrorAction SilentlyContinue
            $count++
        }

        $parent = Split-Path $path -Parent
        while ($parent -and $parent.Length -gt $TargetPath.Length -and (Test-Path -LiteralPath $parent)) {
            if (@(Get-ChildItem -LiteralPath $parent -Force -ErrorAction SilentlyContinue).Count -eq 0) {
                Remove-Item -LiteralPath $parent -Force -ErrorAction SilentlyContinue
                $parent = Split-Path $parent -Parent
            } else { break }
        }
    }
    return $count
}

function Get-ManifestForSource {
    param([string]$InputSource)

    $resolved = Resolve-ManifestSource -Src $InputSource
    $httpClient = New-Object System.Net.Http.HttpClient
    $httpClient.DefaultRequestHeaders.UserAgent.ParseAdd("stream-game-installer/$($script:Version)")

    if ($resolved.ManifestUrl -match '^https?://') {
        $request = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $resolved.ManifestUrl)
        if ($resolved.ApiAssets.Count -gt 0 -and $resolved.Token) {
            $request.Headers.Authorization = New-Object System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", $resolved.Token)
        }
        $response = $httpClient.SendAsync($request).GetAwaiter().GetResult()
        if (-not $response.IsSuccessStatusCode) {
            $httpClient.Dispose()
            throw "Failed to fetch manifest (status $([int]$response.StatusCode))"
        }
        $text = $response.Content.ReadAsStringAsync().GetAwaiter().GetResult()
        $response.Dispose()
    } else {
        if (-not (Test-Path $resolved.ManifestUrl)) {
            $httpClient.Dispose()
            throw "Local manifest file not found: $($resolved.ManifestUrl)"
        }
        $text = Get-Content -Raw -Path $resolved.ManifestUrl
    }
    $httpClient.Dispose()

    return @{ Manifest = ($text | ConvertFrom-Json); Resolved = $resolved }
}


# ------------------------- Launcher window -------------------------
#
# The same page the Linux build serves, so both platforms look identical. No
# zenity, no WinForms: the page lists folders through /api/ls.

$script:LauncherHtml = @'
<!doctype html>
<html lang="en"><head><meta charset="utf-8"><title>Stream Game Installer</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
:root{--bg:#0f1115;--panel:#171a21;--panel2:#1e222b;--line:#262b36;--text:#e7ecf3;--dim:#93a0b4;--accent:#4cc2ff;--ok:#48d597;--bad:#ff6b6b}
@media (prefers-color-scheme:light){:root{--bg:#f5f7fb;--panel:#fff;--panel2:#eef2f8;--line:#dde3ec;--text:#111826;--dim:#5b6b82;--accent:#0b7fd4;--ok:#0f9d63;--bad:#d33}}
*{box-sizing:border-box}
body{margin:0;font:15px/1.5 ui-sans-serif,system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--text)}
header{display:flex;align-items:center;gap:12px;padding:18px 22px;border-bottom:1px solid var(--line)}
header h1{font-size:17px;margin:0;font-weight:650;letter-spacing:-.01em}
header .sub{color:var(--dim);font-size:13px}
main{display:grid;grid-template-columns:1fr 360px;gap:18px;padding:18px 22px;max-width:1280px;margin:0 auto}
@media (max-width:900px){main{grid-template-columns:1fr}}
.games{display:grid;grid-template-columns:repeat(auto-fill,minmax(260px,1fr));gap:12px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:14px;cursor:pointer;transition:border-color .12s,transform .12s}
.card:hover{border-color:var(--accent);transform:translateY(-1px)}
.card.sel{border-color:var(--accent);box-shadow:0 0 0 1px var(--accent) inset}
.card.off{opacity:.45;cursor:not-allowed}
.card.off:hover{border-color:var(--line);transform:none}
.card.off .meta{color:var(--dim)}
.card h3{margin:0 0 6px;font-size:15px;font-weight:600;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.card .meta{color:var(--dim);font-size:12.5px;display:flex;gap:10px;flex-wrap:wrap}
.tag{background:var(--panel2);border:1px solid var(--line);border-radius:999px;padding:1px 8px;font-size:11.5px;color:var(--dim)}
aside{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:16px;height:fit-content;position:sticky;top:18px}
aside h2{font-size:14px;margin:0 0 14px;font-weight:600;color:var(--dim);text-transform:uppercase;letter-spacing:.06em}
label{display:block;font-size:12.5px;color:var(--dim);margin:12px 0 5px}
input[type=text],select{width:100%;padding:9px 10px;background:var(--panel2);border:1px solid var(--line);border-radius:8px;color:var(--text);font:inherit;font-size:13.5px}
.row{display:flex;gap:8px}
button{font:inherit;font-size:13.5px;padding:9px 12px;border-radius:8px;border:1px solid var(--line);background:var(--panel2);color:var(--text);cursor:pointer}
button:hover{border-color:var(--accent)}
button.primary{background:var(--accent);border-color:var(--accent);color:#04121c;font-weight:600}
button.primary:disabled{opacity:.45;cursor:not-allowed}
button.danger{color:var(--bad);border-color:var(--bad)}
.mono{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:12.5px}
.job{background:var(--panel2);border:1px solid var(--line);border-radius:10px;padding:9px 10px;margin-top:8px}
.job .row{margin-top:6px}
.job button{font-size:12px;padding:5px 9px}
.bar{height:14px;border-radius:99px;background:var(--panel2);overflow:hidden;margin-top:10px;border:1px solid var(--line)}
.bar>div{height:100%;width:0;background:var(--accent);transition:width .35s ease}
.bar.live>div{background-image:repeating-linear-gradient(45deg,rgba(255,255,255,.16) 0 9px,transparent 9px 18px);
  animation:stripe 1s linear infinite}
@keyframes stripe{from{background-position:0 0}to{background-position:25.4px 0}}
.figures{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:10px}
.figures div{background:var(--panel2);border:1px solid var(--line);border-radius:8px;padding:7px 9px}
.figures span{display:block;font-size:11px;color:var(--dim);letter-spacing:.04em;text-transform:uppercase}
.figures b{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:14px;font-weight:600}
.state{margin-top:10px;font-size:13px;color:var(--dim);min-height:20px}
.state.ok{color:var(--ok)}.state.bad{color:var(--bad)}
.hint{font-size:12px;color:var(--dim);margin-top:6px}
.spin{display:inline-block;width:12px;height:12px;border:2px solid var(--line);border-top-color:var(--accent);border-radius:50%;animation:s .8s linear infinite;vertical-align:-2px;margin-right:6px}
@keyframes s{to{transform:rotate(360deg)}}
</style></head>
<body>
<header>
  <h1>Stream Game Installer</h1>
  <span class="sub" id="repo">games-and-programs</span>
  <span style="flex:1"></span>
  <button id="refresh">Refresh</button>
</header>
<main>
  <section>
    <div class="row" style="margin-bottom:12px">
      <input type="text" id="search" placeholder="Search releases…" autocomplete="off" style="flex:1">
      <span class="hint" id="count" style="align-self:center"></span>
    </div>
    <div class="games" id="games"><div class="state"><span class="spin"></span>Loading releases…</div></div>
  </section>
  <aside>
    <h2>Install</h2>
    <div id="picked" class="mono" style="font-size:13px;color:var(--text)">No release selected</div>

    <label>Install folder</label>
    <div class="row">
      <input type="text" id="dir" placeholder="/home/you/Games" autocomplete="off">
      <button id="browse">Browse</button>
    </div>
    <div class="hint" id="space"></div>

    <label id="connlabel">Connections per part</label>
    <select id="connections">
      <option value="1">1 — default, lowest memory</option>
      <option value="2">2 — flattens slow patches</option>
      <option value="3">3 — fastest measured on some links</option>
    </select>

    <label>Behaviour on an existing install</label>
    <select id="mode">
      <option value="update">Verify and apply only what is missing</option>
      <option value="force">Reinstall the base anyway</option>
    </select>

    <div style="margin-top:16px" class="row">
      <button class="primary" id="go" disabled style="flex:1">Install</button>
      <button id="verify" disabled>Verify</button>
      <button id="pause" disabled>Pause</button>
      <button id="stop" class="danger" disabled>Stop</button>
    </div>

    <div class="hint" style="margin-top:12px">Progress, speed and ETA are printed by the installer in your terminal. Close this window whenever you like — the transfer keeps its place.</div>
    <div class="state bad" id="state" style="display:none"></div>

    <label style="margin-top:18px">Transfers</label>
    <div id="jobs"><span class="hint">Nothing running.</span></div>
    <div class="hint" style="margin-top:8px">Each game streams on its own, so pick another release and install it while the first keeps going.</div>
  </aside>
  <aside style="grid-column:1/-1;position:static">
    <h2>Pack</h2>
    <div class="row" style="gap:14px;align-items:flex-end;flex-wrap:wrap">
      <div style="flex:2;min-width:240px">
        <label for="pkind">What to pack</label>
        <select id="pkind">
          <option value="game">A game folder — split tar parts plus manifest</option>
          <option value="update">An update — only what is in this folder</option>
          <option value="batch">Every update folder under one parent, in order</option>
        </select>
      </div>
      <div style="flex:0 0 150px">
        <label for="psize" id="psizelabel">Part size (MB)</label>
        <input type="text" id="psize" value="2000" autocomplete="off">
      </div>
    </div>

    <label id="psourcelabel">Game folder</label>
    <div class="row">
      <input type="text" id="psource" placeholder="/home/you/Games/Some Game" autocomplete="off">
      <button id="pbrowse-src">Browse</button>
    </div>

    <div id="poutrow">
      <label>Output folder</label>
      <div class="row">
        <input type="text" id="pout" placeholder="/home/you/packed" autocomplete="off">
        <button id="pbrowse-out">Browse</button>
      </div>
    </div>

    <div id="pupdaterows" style="display:none">
      <label>Version this update brings</label>
      <input type="text" id="pversion" placeholder="v498.593" autocomplete="off">
      <label>File listing paths to delete on install (optional)</label>
      <input type="text" id="premoved" placeholder="/home/you/FH6/v498.593/removed.txt" autocomplete="off">
    </div>

    <label id="plinklabel">Manifest this pack follows (optional — lets the chain find it)</label>
    <input type="text" id="plink" placeholder="https://github.com/…/updatev498.592.json or a local path" autocomplete="off">

    <div style="margin-top:16px" class="row">
      <button class="primary" id="pgo" style="flex:1">Pack</button>
      <button id="pstop" class="danger" disabled>Stop</button>
    </div>
    <div class="hint" id="pstate" style="margin-top:12px">The packer prints its header, bar and file counts in your terminal.</div>
  </aside>
</main>
<div id="modal" style="display:none;position:fixed;inset:0;background:rgba(0,0,0,.55);align-items:center;justify-content:center;z-index:9">
  <div style="background:var(--panel);border:1px solid var(--line);border-radius:14px;width:min(560px,92vw);max-height:80vh;display:flex;flex-direction:column">
    <div style="padding:14px 16px;border-bottom:1px solid var(--line);display:flex;gap:10px;align-items:center">
      <strong style="font-size:14px">Choose a folder</strong>
      <span class="mono" id="mpath" style="color:var(--dim);font-size:12px;flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap"></span>
      <button id="mup">Up</button>
      <button id="mclose">Cancel</button>
    </div>
    <div id="mlist" style="overflow:auto;padding:6px 0;flex:1"></div>
    <div style="padding:12px 16px;border-top:1px solid var(--line);display:flex;gap:10px;align-items:center">
      <span class="hint" id="mfree" style="flex:1"></span>
      <button class="primary" id="muse">Use this folder</button>
    </div>
  </div>
</div>
<script>
let games = [], selected = null, poll = null;
const $ = (id) => document.getElementById(id);
const fmt = (b) => b > 1e9 ? (b/1e9).toFixed(2)+" GB" : (b/1e6).toFixed(1)+" MB";

async function load() {
  $("games").innerHTML = '<div class="state"><span class="spin"></span>Loading releases…</div>';
  try {
    const r = await fetch("/api/games").then(r => r.json());
    games = r.games || [];
    $("repo").textContent = r.repo || "games-and-programs";
    if (r.error) {
      $("games").innerHTML = `<div class="state bad">${r.error}</div>`;
      return;
    }
    if (!games.length) { $("games").innerHTML = '<div class="state">No releases with a manifest found.</div>'; return; }
    render("");
  } catch (e) { $("games").innerHTML = '<div class="state bad">Could not reach the installer backend.</div>'; }
}

function render(filter) {
  const q = (filter || "").toLowerCase();
  // Only releases carrying a game_installer.json are installable; everything else
  // in the repo is filtered out rather than shown greyed.
  const installable = games.filter(g => g.installable);
  const shown = installable.filter(g => !q || (g.name || "").toLowerCase().includes(q) || (g.tag || "").toLowerCase().includes(q));
  $("count").textContent = `${shown.length} of ${installable.length} games`;
  $("games").innerHTML = shown.length ? shown.map(g => `
      <div class="card ${g.installable ? "" : "off"}" data-tag="${g.tag}">
        <h3 title="${g.name}">${g.name}</h3>
        <div class="meta">
          <span class="tag">${g.tag}</span>
          <span>${fmt(g.size)}</span><span>${g.parts} parts</span>
          ${g.updated ? `<span>${g.updated.slice(0,10)}</span>` : ""}
        </div>
      </div>`).join("") : '<div class="state">Nothing matches that search.</div>';
  document.querySelectorAll(".card").forEach(c => {
    const g = games.find(x => x.tag === c.dataset.tag);
    if (g && g.installable) c.onclick = () => pick(g.tag);
  });
}

function pick(tag) {
  selected = games.find(g => g.tag === tag);
  document.querySelectorAll(".card").forEach(c => c.classList.toggle("sel", c.dataset.tag === tag));
  $("picked").textContent = selected.name;
  const d = $("dir").value.trim();
  if (!d) $("dir").value = suggested(selected.name);
  refreshGo();
  updateSpace();
}
function refreshGo() {
  const ready = !!selected && !!$("dir").value.trim();
  $("go").disabled = !ready;
  $("verify").disabled = !ready;
  $("go").textContent = !selected ? "Pick a release"
                     : !$("dir").value.trim() ? "Pick a folder"
                     : "Install";
}
const suggested = (name) => (navigator.userAgent.includes("Win") ? "C:\\Games\\" : (window.HOME_HINT || "~/Games/")) + name.replace(/[\\/:*?"<>|]/g, "");

let mcurrent = "", mtarget = "dir";
async function browse(target) {
  // Called straight from onclick, the first argument is the click event, not a
  // field name.
  mtarget = (typeof target === "string" && target) ? target : "dir";
  // Native chooser when the OS has one; the in-page browser otherwise. The
  // backend says whether a picker actually ran, so cancelling it does not pop a
  // second dialog.

  const r = await fetch("/api/pick-folder", {method:"POST"}).then(r => r.json()).catch(() => ({}));

  if (r.available) {
    if (r.path) {
      $(mtarget).value = r.path;
      // A value set from script fires no input event, so the buttons have to be
      // refreshed by hand or they stay on "Pick a folder".
      if (mtarget === "dir") { refreshGo(); updateSpace(); }
    }
    return;
  }
  await openDir($(mtarget).value.trim() || $("dir").value.trim() || "");
  $("modal").style.display = "flex";
}
async function openDir(p) {
  const r = await fetch("/api/ls?path=" + encodeURIComponent(p)).then(r => r.json()).catch(() => null);
  if (!r || r.error) { $("mlist").innerHTML = `<div class="state bad" style="padding:14px">${(r && r.error) || "cannot read that folder"}</div>`; return; }
  mcurrent = r.path;
  $("mpath").textContent = r.path;
  $("mfree").textContent = r.free ? fmt(r.free) + " free" : "";
  $("mlist").innerHTML = r.dirs.length
    ? r.dirs.map(d => `<div class="row-item" data-d="${d}" style="padding:9px 16px;cursor:pointer;border-bottom:1px solid var(--line)">${d}</div>`).join("")
    : '<div class="hint" style="padding:14px 16px">No subfolders — you can use this one.</div>';
  document.querySelectorAll("#mlist .row-item").forEach(el =>
    el.onclick = () => openDir(mcurrent.replace(/[\\/]$/, "") + "/" + el.dataset.d));
}
$("mup").onclick = () => openDir(mcurrent.replace(/[\\/][^\\/]*$/, "") || "/");
$("mclose").onclick = () => { $("modal").style.display = "none"; };
$("muse").onclick = () => {
  $(mtarget).value = mcurrent;
  $("modal").style.display = "none";
  if (mtarget === "dir") { refreshGo(); updateSpace(); }
};

async function updateSpace() {
  const dir = $("dir").value.trim();
  if (!dir) { $("space").textContent = ""; return; }
  const r = await fetch("/api/space?path=" + encodeURIComponent(dir)).then(r => r.json()).catch(() => ({}));
  $("space").textContent = r.free ? `${fmt(r.free)} free on that volume` : "";
}

async function install() {
  if (!selected) return;
  const body = {tag: selected.tag, manifest: selected.manifest, dir: $("dir").value.trim(),
                connections: +$("connections").value, force: $("mode").value === "force"};
  $("state").style.display = "none";
  const r = await fetch("/api/install", {method:"POST", headers:{"content-type":"application/json"}, body: JSON.stringify(body)}).then(r => r.json()).catch(() => ({}));
  if (!r.ok) {
    $("state").style.display = "block";
    $("state").textContent = r.error || "Could not start";
    return;
  }
  await pollJobs();
}

let jobs = [];
const jobFor = (dir) => jobs.find(j => j.dir === dir) || null;
let capsPause = true;
const baseName = (p) => p.replace(/[\\/]+$/, "").split(/[\\/]/).pop();

function syncInstallButtons() {
  const job = jobFor($("dir").value.trim());
  const live = !!(job && job.running);
  $("stop").disabled = !live;
  $("pause").disabled = !live;
  $("pause").textContent = job && job.paused ? "Resume" : "Pause";
  if (job && job.error) {
    $("state").style.display = "block";
    $("state").textContent = job.error;
  } else {
    $("state").style.display = "none";
  }
}

function renderJobs() {
  const box = $("jobs");
  if (!jobs.length) { box.innerHTML = '<span class="hint">Nothing running.</span>'; return; }
  box.innerHTML = jobs.map(j => {
    const pct = j.total ? Math.min(100, Math.round(100 * j.bytes / j.total)) : 0;
    const state = j.running ? (j.paused ? "paused" : "streaming")
                  : j.error ? j.error : "finished";
    const rate = j.running && j.rate ? " · " + fmt(j.rate) + "/s" : "";
    const fraction = j.total ? " · " + pct + "%" : "";
    const gap = j.running && j.resume_percent >= 0 && j.total
      ? Math.max(0, (100 * j.bytes / j.total) - j.resume_percent) : 0;
    // The resume point is the last file header, so it sits still while one large
    // file streams: say that, or the figure looks stuck.
    const resume = j.running && j.resume_percent >= 0
      ? `<div class="hint">if stopped: resumes at about ${j.resume_percent}%${j.resume_parts ? ` (part ${j.resume_part} of ${j.resume_parts})` : ""}${
          gap > 1 ? `, refetching ${fmt(j.total * gap / 100)} — it only moves when the file being written finishes` : ""}</div>`
      : "";
    return `<div class="job" data-dir="${j.dir}">
      <div class="mono" style="font-size:13px">${j.tag || baseName(j.dir)}</div>
      <div class="hint">${state}${fraction}${rate}</div>
      ${resume}
      <div class="hint" style="font-size:11.5px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">${j.dir}</div>
      <div class="row">
        ${j.running ? `${capsPause ? `<button data-act="${j.paused ? "resume" : "pause"}" data-dir="${j.dir}">${j.paused ? "Resume" : "Pause"}</button>` : ""}
        <button class="danger" data-act="stop" data-dir="${j.dir}">Stop</button>` : ""}
        <button data-act="select" data-dir="${j.dir}">Select</button>
      </div>
    </div>`;
  }).join("");
  box.querySelectorAll("button").forEach(b => {
    b.onclick = async () => {
      const dir = b.dataset.dir;
      if (b.dataset.act === "select") {
        $("dir").value = dir;
        const match = games.find(g => g.tag === (jobFor(dir) || {}).tag);
        if (match) pick(match.tag);
        refreshGo();
        updateSpace();
        syncInstallButtons();
        return;
      }
      await fetch(`/api/${b.dataset.act}?dir=${encodeURIComponent(dir)}`, {method:"POST"});
      pollJobs();
    };
  });
}

// Closing the tab does not stop a transfer, but it does hide the pace of it, so
// say where a rerun would land before letting the window go.
window.addEventListener("beforeunload", (e) => {
  const live = jobs.filter(j => j.running);
  if (!live.length) return;
  const worst = live[0];
  const where = worst.resume_percent >= 0
    ? ` It would resume at about ${worst.resume_percent}% of the download.`
    : "";
  e.preventDefault();
  e.returnValue = `A transfer is still running.${where}`;
  return e.returnValue;
});

async function pollJobs() {
  const r = await fetch("/api/jobs").then(r => r.json()).catch(() => null);
  if (!r) return;
  jobs = r.jobs || [];
  renderJobs();
  syncInstallButtons();
}

$("pause").onclick = async () => {
  const dir = $("dir").value.trim();
  if (!dir) return;
  const job = jobFor(dir);
  await fetch(`/api/${job && job.paused ? "resume" : "pause"}?dir=${encodeURIComponent(dir)}`, {method:"POST"});
  pollJobs();
};
$("stop").onclick = async () => {
  const dir = $("dir").value.trim();
  if (!dir) return;
  const job = jobFor(dir);
  if (job && job.running) {
    const where = job.resume_percent >= 0 && job.total
      ? `Rerunning it resumes at about ${job.resume_percent}% (part ${job.resume_part} of ${job.resume_parts}), so ${fmt(Math.max(0, job.bytes - job.total * job.resume_percent / 100))} is fetched again. The resume point is the last file header and only moves when the file being written finishes.`
      : "Rerunning it resumes from its last checkpoint.";
    if (!confirm(`Stop the transfer into ${dir}?\n\n${where}`)) return;
  }
  await fetch("/api/stop?dir=" + encodeURIComponent(dir), {method:"POST"});
  pollJobs();
};

fetch("/api/caps").then(r => r.json()).then(c => {
  if (c.pause === false) { capsPause = false; $("pause").style.display = "none"; renderJobs(); }
  if (c.connections === false) {
    $("connlabel").style.display = "none";
    $("connections").style.display = "none";
  }
}).catch(() => {});

function packFields() {
  const kind = $("pkind").value;
  $("poutrow").style.display = kind === "batch" ? "none" : "";
  $("pupdaterows").style.display = kind === "update" ? "" : "none";
  $("psizelabel").textContent = kind === "batch" ? "Part size (MB, fixed 2000)" : "Part size (MB)";
  $("psize").disabled = kind === "batch";
  $("psourcelabel").textContent = kind === "batch"
    ? "Parent folder holding one subfolder per update"
    : kind === "update" ? "Folder with the changed files" : "Game folder";
  $("plinklabel").textContent = kind === "game"
    ? "Ignored for a new game — a base manifest starts its own chain"
    : "Manifest this pack follows (optional — lets the chain find it)";
}

let packTimer = null;
async function startPack() {
  const kind = $("pkind").value;
  const body = {kind: kind, source: $("psource").value.trim(), output: $("pout").value.trim(),
                part_mb: parseInt($("psize").value || "2000", 10),
                version: $("pversion").value.trim(), removed: $("premoved").value.trim(),
                link: $("plink").value.trim()};
  $("pgo").disabled = true;
  $("pstate").className = "hint";
  $("pstate").textContent = "Starting the packer…";
  const r = await fetch("/api/pack", {method:"POST", headers:{"content-type":"application/json"}, body: JSON.stringify(body)}).then(r => r.json()).catch(() => ({}));
  if (!r.ok) {
    $("pstate").className = "state bad";
    $("pstate").textContent = r.error || "Could not start the packer";
    $("pgo").disabled = false;
    return;
  }
  $("pstop").disabled = false;
  $("pstate").textContent = "Packing — its progress is in your terminal.";
  clearInterval(packTimer);
  packTimer = setInterval(async () => {
    const s = await fetch("/api/pack/status").then(r => r.json()).catch(() => null);
    if (!s || s.running) return;
    clearInterval(packTimer);
    $("pgo").disabled = false;
    $("pstop").disabled = true;
    if (s.exit === 0) {
      $("pstate").className = "hint";
      $("pstate").textContent = "Packed into " + s.output;
    } else {
      $("pstate").className = "state bad";
      $("pstate").textContent = s.error || "The packer stopped with an error";
    }
  }, 1500);
}

$("search").oninput = (e) => render(e.target.value);
$("pkind").onchange = packFields;
$("pbrowse-src").onclick = () => browse("psource");
$("pbrowse-out").onclick = () => browse("pout");
$("pgo").onclick = startPack;
$("pstop").onclick = async () => { await fetch("/api/pack/stop", {method:"POST"}); };
packFields();
$("refresh").onclick = load;
$("browse").onclick = () => browse("dir");
$("go").onclick = install;
$("verify").onclick = async () => {
  if (!selected) return;
  const body = {tag: selected.tag, manifest: selected.manifest, dir: $("dir").value.trim()};
  $("state").style.display = "none";
  const r = await fetch("/api/repair", {method:"POST", headers:{"content-type":"application/json"},
    body: JSON.stringify(body)}).then(r => r.json()).catch(() => ({}));
  if (!r.ok) {
    $("state").style.display = "block";
    $("state").textContent = r.error || "Could not start the check";
    return;
  }
  await pollJobs();
};
$("dir").oninput = () => { refreshGo(); syncInstallButtons(); };
$("dir").onchange = () => { refreshGo(); updateSpace(); };
load();
pollJobs();
setInterval(() => { pollJobs(); }, 2000);
fetch("/api/home").then(r => r.json()).then(r => { if (r.home && !$("dir").value) $("dir").value = r.home + (navigator.userAgent.includes("Win") ? "\\Games" : "/Games"); }).catch(() => {});
</script>
</body></html>
'@

# The Linux launcher offers a numbered menu; without one the script used to jump
# straight into the window with no way to pack, check or install from the keyboard.
function Invoke-Menu {
    param([string]$Repository = "Methusan105/Games-and-Programs", [int]$Port = 8477,
          [switch]$NoBrowser)

    while ($true) {
        $style = Get-Style
        Write-Header -Style $style -Title "Stream Game Installer $($script:Version)" `
            -Details "streaming tar, no archive on disk"
        Write-Host "  1  Open the launcher window  releases, folder, connections"
        Write-Host "  2  Pack a game folder into split parts"
        Write-Host ("  3  Pack an update {0} one patch per base version" -f (Get-Dot $style))
        Write-Host "  4  Install or update by streaming (terminal)"
        Write-Host "  5  Check whether a game has an update"
        Write-Host "  0  Quit"
        Write-Host ""
        $choice = Read-Host "  Choose [1-5, Enter for the window]"
        Write-Host ""
        if (-not $choice) { $choice = "1" }

        switch ($choice) {
            "0" { return }
            "1" { Invoke-LauncherUi -Repository $Repository -Port $Port -NoBrowser:$NoBrowser }
            "2" { Invoke-PackGame }
            "3" {
                $version = Read-Host "  Version this update brings (blank to skip)"
                $base = Read-Host "  Base game manifest (URL or path, blank to skip)"
                $arguments = @{ Payload = $true }
                if ($version) { $arguments.TargetVersion = $version }
                if ($base) { $arguments.Link = $base }
                Invoke-PackGame @arguments
            }
            "4" { Invoke-StreamInstall }
            "5" { Invoke-UpdateCheck }
            default { Write-Host "  unknown choice" }
        }
    }
}

function Invoke-LauncherUi {
    param([string]$Repository = "Methusan105/Games-and-Programs", [int]$Port = 8477,
          [switch]$NoBrowser)

    # An older launcher may still hold the port; walk forward instead of failing with
    # a message the console window closes over.
    $listener = $null
    $chosen = $Port
    for ($attempt = 0; $attempt -lt 12 -and -not $listener; $attempt++) {
        $chosen = $Port + $attempt
        $candidate = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $chosen)
        try {
            $candidate.Start()
            $listener = $candidate
        } catch {
            if ($chosen -eq $Port + 11) { Write-Error "No free port near $Port; pass -Port N"; exit 1 }
        }
    }
    $Port = $chosen

    $url = "http://127.0.0.1:$Port/"
    Write-Host "  Stream Game Installer launcher`n  $url`n  Ctrl-C to stop`n"
    if ($NoBrowser) {
        Write-Host "  open $url yourself (-NoBrowser was passed)`n"
    } else {
        try {
            if ([System.Environment]::OSVersion.Platform -eq 'Win32NT') { Start-Process $url | Out-Null }
            else { & xdg-open $url 2>$null | Out-Null }
            Write-Host "  opened $url in your browser`n"
        } catch {
            Write-Host "  could not open a browser: $($_.Exception.Message)`n  open $url yourself`n"
        }
    }

    $state = @{ Child = $null; Dir = ""; Total = [uint64]0; Rate = 0.0; Last = [uint64]0
                LastAt = Get-Date; Error = ""; Done = $false }
    $packState = @{ Proc = $null; Kind = ""; Output = ""; Error = ""; Exit = 0; Finished = $false }

    # A transfer started from the CLI should still show up here, exactly like the
    # Linux launcher finds one by its command line.
    function Find-RunningInstalls {
        $found = @{}
        try {
            foreach ($proc in Get-CimInstance Win32_Process -ErrorAction SilentlyContinue) {
                $line = [string]$proc.CommandLine
                if (-not $line) { continue }
                if ($line -notmatch 'GameInstaller\.ps1') { continue }
                if ($line -notmatch '-Mode\s+["'']?install') { continue }
                $match = [regex]::Match($line, '-InstallDir\s+(?:"([^"]+)"|(\S+))')
                if (-not $match.Success) { continue }
                $target = if ($match.Groups[1].Success) { $match.Groups[1].Value } else { $match.Groups[2].Value }
                if ($target) { $found[$target] = [int]$proc.ProcessId }
            }
        } catch { }
        return $found
    }
    # One entry per install folder, so a second game can start while the first runs.
    $jobs = @{}

    function Send-Response {
        param($Stream, [int]$Code, [string]$Type, [string]$Body)
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($Body)
        $head = "HTTP/1.1 $Code OK`r`nContent-Type: $Type`r`nContent-Length: $($bytes.Length)`r`nCache-Control: no-store`r`nConnection: close`r`n`r`n"
        $headBytes = [System.Text.Encoding]::ASCII.GetBytes($head)
        $Stream.Write($headBytes, 0, $headBytes.Length)
        $Stream.Write($bytes, 0, $bytes.Length)
        $Stream.Flush()
    }

    function Send-Json {
        param($Stream, $Value)
        Send-Response -Stream $Stream -Code 200 -Type "application/json" -Body ($Value | ConvertTo-Json -Depth 8 -Compress)
    }

    function Get-DirSize {
        param([string]$Path)
        if (-not $Path -or -not (Test-Path -LiteralPath $Path)) { return [uint64]0 }
        $sum = (Get-ChildItem -LiteralPath $Path -Recurse -File -Force -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -notlike ".stream-install*" } |
            Measure-Object -Property Length -Sum).Sum
        if ($null -eq $sum) { return [uint64]0 }
        return [uint64]$sum
    }

    while ($true) {
        $client = $listener.AcceptTcpClient()
        $stream = $client.GetStream()
        $stream.ReadTimeout = 20000

        $buffer = New-Object byte[] 16384
        $builder = New-Object System.Text.StringBuilder
        while ($true) {
            $read = 0
            try { $read = $stream.Read($buffer, 0, $buffer.Length) } catch { break }
            if ($read -le 0) { break }
            [void]$builder.Append([System.Text.Encoding]::UTF8.GetString($buffer, 0, $read))
            if ($builder.ToString().Contains("`r`n`r`n")) { break }
        }
        $request = $builder.ToString()
        if (-not $request) { $client.Close(); continue }

        $lines = $request.Split("`r`n")
        $parts = $lines[0].Split(" ")
        $method = $parts[0]
        $path = if ($parts.Length -gt 1) { $parts[1] } else { "/" }

        $body = ""
        $length = 0
        foreach ($line in $lines) {
            if ($line -match '^Content-Length:\s*(\d+)') { $length = [int]$Matches[1] }
        }
        if ($length -gt 0) {
            $headIndex = $request.IndexOf("`r`n`r`n")
            if ($headIndex -ge 0) {
                $body = $request.Substring($headIndex + 4)
                while ($body.Length -lt $length) {
                    $read = $stream.Read($buffer, 0, $buffer.Length)
                    if ($read -le 0) { break }
                    $body += [System.Text.Encoding]::UTF8.GetString($buffer, 0, $read)
                }
            }
        }

        try {
            if ($path -eq "/" -or $path -eq "/index.html") {
                Send-Response -Stream $stream -Code 200 -Type "text/html; charset=utf-8" -Body $script:LauncherHtml
            }
            elseif ($path -eq "/api/ping") {
                Send-Json -Stream $stream -Value @{ ok = $true; version = $script:Version }
            }
            elseif ($path -eq "/api/caps") {
                Send-Json -Stream $stream -Value @{ connections = $false; pause = $false }
            }
            elseif ($path -eq "/api/home") {
                Send-Json -Stream $stream -Value @{ home = $env:USERPROFILE }
            }
            elseif ($path -like "/api/games*") {
                $games = @()
                $listingError = ""
                try {
                    $headers = @{ "User-Agent" = "stream-game-installer/$($script:Version)"; "Accept" = "application/vnd.github+json" }
                    $token = if ($env:GH_TOKEN) { $env:GH_TOKEN } elseif ($env:GITHUB_TOKEN) { $env:GITHUB_TOKEN } else { "" }
                    if ($token) { $headers["Authorization"] = "Bearer $token" }
                    $releases = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repository/releases?per_page=100" -Headers $headers -TimeoutSec 60
                    foreach ($release in $releases) {
                        $hasManifest = $false; $size = [uint64]0; $count = 0
                        foreach ($asset in $release.assets) {
                            $size += [uint64]$asset.size
                            if ($asset.name -eq "game_installer.json") { $hasManifest = $true }
                            if ($asset.name -like "game_data.tar.*" -or $asset.name -like "update*") { $count++ }
                        }
                        $games += [ordered]@{
                            installable = $hasManifest
                            tag = $release.tag_name; name = $release.name; size = $size; parts = $count
                            updated = $release.published_at
                            manifest = "https://github.com/$Repository/releases/download/$($release.tag_name)/game_installer.json"
                        }
                    }
                } catch {
                    $listingError = "could not read the releases of " + $Repository + ": " + $_.Exception.Message
                }
                Send-Json -Stream $stream -Value @{ repo = $Repository; games = $games; error = $listingError }
            }
            elseif ($path -like "/api/ls*") {
                $target = if ($path -match 'path=([^&]*)') { [System.Uri]::UnescapeDataString($Matches[1]) } else { "" }
                if (-not $target) { $target = $env:USERPROFILE }
                if (-not (Test-Path -LiteralPath $target -PathType Container)) {
                    Send-Json -Stream $stream -Value @{ error = "not a folder: $target" }
                } else {
                    $resolved = (Resolve-Path -LiteralPath $target).Path
                    $dirs = @(Get-ChildItem -LiteralPath $resolved -Directory -Force -ErrorAction SilentlyContinue |
                        Where-Object { -not $_.Name.StartsWith(".") } | Sort-Object Name | ForEach-Object { $_.Name })
                    $drive = (Get-Item -LiteralPath $resolved).PSDrive
                    $free = if ($drive) { [uint64]$drive.Free } else { [uint64]0 }
                    Send-Json -Stream $stream -Value @{ path = $resolved; parent = (Split-Path $resolved -Parent); dirs = $dirs; free = $free }
                }
            }
            elseif ($path -eq "/api/pick-folder" -and $method -eq "POST") {
                $chosen = ""
                $available = $false
                try {
                    Add-Type -AssemblyName System.Windows.Forms | Out-Null
                    $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
                    $dialog.Description = "Choose a folder for the game"
                    $available = $true
                    if ($dialog.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
                        $chosen = $dialog.SelectedPath
                    }
                    $dialog.Dispose()
                } catch { $available = $false }
                Send-Json -Stream $stream -Value @{ available = $available; path = $chosen }
            }
            elseif ($path -like "/api/space*") {
                $target = if ($path -match 'path=([^&]*)') { [System.Uri]::UnescapeDataString($Matches[1]) } else { $env:USERPROFILE }
                $free = [uint64]0
                try {
                    $probe = $target
                    while ($probe -and -not (Test-Path -LiteralPath $probe)) { $probe = Split-Path $probe -Parent }
                    if ($probe) { $free = [uint64](Get-Item -LiteralPath $probe).PSDrive.Free }
                } catch { }
                Send-Json -Stream $stream -Value @{ free = $free }
            }
            elseif ($path -eq "/api/install" -and $method -eq "POST") {
                $request_json = $body | ConvertFrom-Json
                $manifest = [string]$request_json.manifest
                $dir = [string]$request_json.dir
                if (-not $manifest -or -not $dir) {
                    Send-Json -Stream $stream -Value @{ ok = $false; error = "pick a release and a folder first" }
                } else {
                    $total = [uint64]0
                    try {
                        $text = (Invoke-WebRequest -Uri $manifest -UseBasicParsing -TimeoutSec 60).Content
                        $total = [uint64](($text | ConvertFrom-Json).total_uncompressed_bytes)
                    } catch { }
                    $host_exe = (Get-Process -Id $PID).Path
                    $child = Start-Process -FilePath $host_exe -PassThru -NoNewWindow -ArgumentList @(
                        "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $PSCommandPath,
                        "-Mode", "install", "-InputSource", $manifest, "-InstallDir", $dir
                    )
                    $jobs[$dir] = @{ Proc = $child; Tag = [string]$request_json.tag; Dir = $dir
                        Total = $total; Error = ""; Done = $false }
                    $state.Child = $child.Id
                    $state.Dir = $dir
                    $state.Total = $total
                    $state.Rate = 0.0
                    $state.Last = Get-DirSize -Path $dir
                    $state.LastAt = Get-Date
                    $state.Error = ""
                    $state.Done = $false
                    Send-Json -Stream $stream -Value @{ ok = $true }
                }
            }
            elseif ($path -eq "/api/pack" -and $method -eq "POST") {
                $request_json = $body | ConvertFrom-Json
                $kind = [string]$request_json.kind
                if (-not $kind) { $kind = "game" }
                $source = [string]$request_json.source
                $output = [string]$request_json.output
                $version = [string]$request_json.version
                $removed = [string]$request_json.removed
                $link = [string]$request_json.link
                $partMb = 2000
                if ($request_json.part_mb) { $partMb = [int]$request_json.part_mb }
                if (-not $source) {
                    Send-Json -Stream $stream -Value @{ ok = $false; error = "choose the folder to pack" }
                }
                elseif ($kind -ne "batch" -and -not $output) {
                    Send-Json -Stream $stream -Value @{ ok = $false; error = "choose where the parts should go" }
                }
                elseif (-not (Test-Path -LiteralPath $source -PathType Container)) {
                    Send-Json -Stream $stream -Value @{ ok = $false; error = "$source is not a folder" }
                }
                elseif ($packState.Proc -and -not $packState.Proc.HasExited) {
                    Send-Json -Stream $stream -Value @{ ok = $false; error = "a pack is still running" }
                }
                else {
                    $host_exe = (Get-Process -Id $PID).Path
                    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $PSCommandPath, "-Mode", "pack")
                    if ($kind -eq "batch") {
                        $argList += @("-BatchParent", $source)
                        $packOutput = Join-Path $source "packed"
                    }
                    else {
                        $argList += @("-GameDir", $source, "-OutputDir", $output, "-PartSizeMb", "$partMb")
                        $packOutput = $output
                        if ($kind -eq "update") {
                            $argList += @("-Payload")
                            if ($version) { $argList += @("-TargetVersion", $version) }
                            if ($removed) { $argList += @("-RemovedList", $removed) }
                        }
                    }
                    if ($link) { $argList += @("-Link", $link) }
                    $proc = Start-Process -FilePath $host_exe -PassThru -NoNewWindow -ArgumentList $argList
                    $packState.Proc = $proc
                    $packState.Kind = $kind
                    $packState.Output = $packOutput
                    $packState.Error = ""
                    $packState.Finished = $false
                    Write-Host ("  [launcher] " + ($argList -join " "))
                    Send-Json -Stream $stream -Value @{ ok = $true }
                }
            }
            elseif ($path -eq "/api/pack/status") {
                $running = $false
                if ($packState.Proc) {
                    if ($packState.Proc.HasExited) {
                        $packState.Exit = $packState.Proc.ExitCode
                        $packState.Finished = $true
                        if ($packState.Exit -ne 0) { $packState.Error = "the packer exited with an error" }
                        $packState.Proc = $null
                    }
                    else { $running = $true }
                }
                Send-Json -Stream $stream -Value @{ running = $running; finished = $packState.Finished
                    exit = $packState.Exit; kind = $packState.Kind; output = $packState.Output
                    error = $packState.Error }
            }
            elseif ($path -eq "/api/pack/stop" -and $method -eq "POST") {
                if ($packState.Proc -and -not $packState.Proc.HasExited) {
                    Stop-Process -Id $packState.Proc.Id -Force -ErrorAction SilentlyContinue
                }
                Send-Json -Stream $stream -Value @{ ok = $true }
            }
            elseif ($path -eq "/api/jobs") {
                foreach ($target in (Find-RunningInstalls).GetEnumerator()) {
                    if (-not $jobs.ContainsKey($target.Key)) {
                        $jobs[$target.Key] = @{ Proc = $null; Observer = $target.Value
                            Tag = (Split-Path $target.Key -Leaf); Dir = $target.Key
                            Total = [uint64]0; Error = ""; Done = $false }
                    }
                }
                $list = @()
                foreach ($key in @($jobs.Keys)) {
                    $job = $jobs[$key]
                    $running = $false
                    if ($job.Proc) {
                        if ($job.Proc.HasExited) {
                            if (-not $job.Done) {
                                $job.Done = $true
                                if ($job.Proc.ExitCode -ne 0) { $job.Error = "the installer exited with an error" }
                            }
                        }
                        else { $running = $true }
                    }
                    elseif ($job.Observer) {
                        if (Get-Process -Id $job.Observer -ErrorAction SilentlyContinue) { $running = $true }
                        else { $job.Observer = $null; $job.Done = $true }
                    }
                    $bytes = [uint64]0
                    $progressPath = Join-Path $job.Dir ".stream-install.progress"
                    if (Test-Path -LiteralPath $progressPath) {
                        foreach ($line in (Get-Content -LiteralPath $progressPath -ErrorAction SilentlyContinue)) {
                            if ($line -like "downloaded *") { $bytes = [uint64]($line.Substring(11)) }
                            elseif ($line -like "total *") { $job.Total = [uint64]($line.Substring(6)) }
                        }
                    }
                    if ($bytes -eq 0) { $bytes = Get-DirSize -Path $job.Dir }
                    $list += @{ dir = $job.Dir; tag = $job.Tag; running = $running; paused = $false
                        bytes = $bytes; total = $job.Total; rate = 0.0; part = 0; parts = 0
                        done = $job.Done; error = $job.Error }
                }
                Send-Json -Stream $stream -Value @{ jobs = @($list) }
            }
            elseif ($path -like "/api/stop*" -and $method -eq "POST") {
                $target = ""
                $mark = $path.IndexOf("dir=")
                if ($mark -ge 0) { $target = [System.Uri]::UnescapeDataString($path.Substring($mark + 4)) }
                $stopped = $false
                if ($target -and $jobs.ContainsKey($target)) {
                    $job = $jobs[$target]
                    if ($job.Proc -and -not $job.Proc.HasExited) {
                        Stop-Process -Id $job.Proc.Id -Force -ErrorAction SilentlyContinue
                        $stopped = $true
                    }
                    elseif ($job.Observer) {
                        Stop-Process -Id $job.Observer -Force -ErrorAction SilentlyContinue
                        $job.Observer = $null
                        $stopped = $true
                    }
                    $job.Error = "stopped"
                    $job.Done = $true
                }
                elseif ($state.Child) {
                    Stop-Process -Id $state.Child -Force -ErrorAction SilentlyContinue
                    $stopped = $true
                }
                Write-Host ("  [launcher] stop requested for " + $(if ($target) { $target } else { "the last transfer" }))
                Send-Json -Stream $stream -Value @{ ok = $true; stopped = $stopped }
            }
            elseif ($path -eq "/api/status") {
                $running = $false
                if ($state.Child) {
                    $proc = Get-Process -Id $state.Child -ErrorAction SilentlyContinue
                    if ($proc) { $running = $true }
                    else {
                        $state.Child = $null
                        if ($state.Dir -and (Test-Path (Join-Path $state.Dir ".stream-install.json"))) { $state.Done = $true }
                        else { $state.Error = "the installer stopped" }
                    }
                }
                $bytes = Get-DirSize -Path $state.Dir
                $now = Get-Date
                $elapsed = ($now - $state.LastAt).TotalSeconds
                if ($running -and $elapsed -gt 0.5) {
                    $instant = ($bytes - $state.Last) / $elapsed
                    if ($instant -ge 0) { $state.Rate = if ($state.Rate -le 0) { $instant } else { $state.Rate * 0.6 + $instant * 0.4 } }
                    $state.Last = $bytes
                    $state.LastAt = $now
                }
                Send-Json -Stream $stream -Value @{
                    running = $running; bytes = $bytes; total = $state.Total; rate = $state.Rate
                    part = 0; parts = 0; done = $state.Done; error = $state.Error
                }
            }
            else {
                Send-Response -Stream $stream -Code 400 -Type "text/plain" -Body "not found"
            }
        } catch {
            try { Send-Response -Stream $stream -Code 500 -Type "text/plain" -Body "error" } catch { }
        }
        $client.Close()
    }
}

function Invoke-UpdateCheck {
    param([string]$InputSource, [string]$InstallDir)

    if (-not $InputSource) {
        $InputSource = Read-Host "Enter GitHub Release URL, manifest URL, or local JSON path"
    }
    if (-not $InstallDir) {
        $InstallDir = Read-Host "Enter the installed game folder"
    }

    try { $fetched = Get-ManifestForSource -InputSource $InputSource }
    catch { Write-Error $_.Exception.Message; exit 3 }

    $manifest = $fetched.Manifest
    $targetPath = [System.IO.Path]::GetFullPath($InstallDir)
    $recordPath = Join-Path $targetPath ".stream-install.json"

    if (-not (Test-Path $recordPath)) {
        Write-Host "  no install record in $targetPath; cannot tell which version is installed"
        exit 3
    }

    $record = Get-Content -Raw -Path $recordPath | ConvertFrom-Json
    $installed = Format-Timestamp $record.created_utc
    $released = Format-Timestamp $manifest.created_utc

    if ($installed -and $installed -eq $released) {
        Write-Host "  UP-TO-DATE $released"
        exit 0
    }

    Write-Host ("  UPDATE-AVAILABLE installed {0} -> released {1}" -f `
            $(if ($installed) { $installed } else { "unknown" }), $(if ($released) { $released } else { "unknown" }))
    if ($manifest.patch) {
        Write-Host "  this release is a patch pack for base $($manifest.update_base)"
    }
    exit 1
}

# ------------------------- Manifest resolution -------------------------

function Resolve-ManifestSource {
    param([string]$Src)

    $result = @{
        ManifestUrl     = ""
        DownloadBaseUrl = ""
        LocalBaseDir    = ""
        ApiAssets       = @{}
        Repo            = ""
        Tag             = ""
        Token           = ""
    }

    $result.Token = if ($env:GH_TOKEN) { $env:GH_TOKEN } elseif ($env:GITHUB_TOKEN) { $env:GITHUB_TOKEN } else { "" }

    if ($Src -match '^https?://') {
        $releaseMatch = [regex]::Match($Src, '^https?://github\.com/([^/]+/[^/]+)/releases/(tag|download)/([^/]+)')
        if ($releaseMatch.Success) {
            $result.Repo = $releaseMatch.Groups[1].Value
            $result.Tag = $releaseMatch.Groups[3].Value

            if ($result.Token) {
                $assets = Get-ReleaseAssets -Repo $result.Repo -Tag $result.Tag -Token $result.Token
                if ($assets.Count -gt 0) {
                    $result.ApiAssets = $assets
                    if ($assets.ContainsKey("game_installer.json")) {
                        $result.ManifestUrl = $assets["game_installer.json"]
                        return $result
                    }
                    Write-Warning "release $($result.Repo) $($result.Tag) has no game_installer.json asset"
                } else {
                    Write-Warning "GitHub API lookup for $($result.Repo) $($result.Tag) failed; falling back to public download URLs."
                }
            }

            $result.DownloadBaseUrl = $Src -replace '/releases/(tag|download)/[^/]+.*$', ('/releases/download/' + $result.Tag + '/')
            $result.ManifestUrl = $result.DownloadBaseUrl + "game_installer.json"
        } else {
            $result.ManifestUrl = $Src
            $lastSlash = $Src.LastIndexOf('/')
            if ($lastSlash -ge 0) { $result.DownloadBaseUrl = $Src.Substring(0, $lastSlash + 1) }
        }
    } else {
        $resolved = (Resolve-Path $Src).Path
        $result.LocalBaseDir = Split-Path $resolved -Parent
        $result.ManifestUrl = $resolved
    }

    return $result
}

function Get-ReleaseAssets {
    param([string]$Repo, [string]$Tag, [string]$Token)

    $assets = @{}
    $uri = "https://api.github.com/repos/$Repo/releases/tags/$Tag"
    try {
        $response = Invoke-RestMethod -Uri $uri -Headers @{
            "Authorization"        = "Bearer $Token"
            "Accept"               = "application/vnd.github+json"
            "X-GitHub-Api-Version" = "2022-11-28"
            "User-Agent"           = "stream-game-installer/$($script:Version)"
        } -ErrorAction Stop

        foreach ($asset in $response.assets) {
            if ($asset.name -and $asset.id) {
                $assets[$asset.name] = "https://api.github.com/repos/$Repo/releases/assets/$($asset.id)"
            }
        }
    } catch {
        Write-Warning "GitHub API request failed: $($_.Exception.Message)"
    }
    return $assets
}

# ------------------------- Mode: pack -------------------------

function Invoke-PackBatch {
    param([string]$Parent, [string]$Link)

    if (-not $Parent) { $Parent = Read-Host "Folder holding one subfolder per update" }
    if (-not (Test-Path -LiteralPath $Parent -PathType Container)) {
        Write-Error "Batch folder not found: $Parent"
        exit 1
    }
    $updates = @(Get-ChildItem -LiteralPath $Parent -Directory | Sort-Object {
            $name = $_.Name.TrimStart('v', 'V')
            try { [version]$name } catch { [version]"0.0.0" }
        })
    if ($updates.Count -eq 0) { Write-Error "No update subfolders in $Parent"; exit 1 }

    $previous = $Link
    foreach ($folder in $updates) {
        $version = $folder.Name
        $output = Join-Path (Join-Path $Parent "packed") $version
        New-Item -ItemType Directory -Force -Path $output | Out-Null
        $arguments = @{
            GameDir       = $folder.FullName
            OutputDir     = $output
            PartSizeMb    = 2000
            Payload       = $true
            TargetVersion = $version
        }
        $removals = Join-Path $folder.FullName "removed.txt"
        if (Test-Path -LiteralPath $removals) { $arguments.RemovedList = $removals }
        if ($previous) { $arguments.Link = $previous }
        Invoke-PackGame @arguments
        $safe = $version -replace '[^A-Za-z0-9._-]', ''
        if (-not $safe) { $safe = "update" }
        $previous = Join-Path $output ("update{0}.json" -f $safe)
    }
}

function Invoke-PackGame {
    param(
        [string]$GameDir,
        [string]$OutputDir,
        [int]$PartSizeMb = 2000,
        [string]$UpdateFrom,
        [switch]$Payload,
        [string]$TargetVersion,
        [string]$RemovedList,
        [string]$Requires,
        [string]$Link
    )

    $style = Get-Style

    if (-not $GameDir) { $GameDir = Read-Host "Enter path to game folder" }
    if (-not $OutputDir) {
        $OutputDir = Read-Host "Enter output directory [default: .\packed_output]"
        if (-not $OutputDir) { $OutputDir = ".\packed_output" }
    }

    $gamePath = (Resolve-Path $GameDir).Path.TrimEnd('\')
    $outPath = [System.IO.Path]::GetFullPath($OutputDir)
    New-Item -ItemType Directory -Force -Path $outPath | Out-Null

    $gameTitle = Split-Path $gamePath -Leaf

    $fileStructure = New-Object System.Collections.ArrayList
    $symlinks = New-Object System.Collections.ArrayList
    $totalBytes = [uint64]0

    Get-ChildItem -Path $gamePath -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
        $relative = $_.FullName.Substring($gamePath.Length + 1) -replace '\\', '/'
        if ($_.LinkType) {
            [void]$symlinks.Add([ordered]@{
                    relative_path = $relative
                    target        = [string]$_.Target
                })
            return
        }
        if ($_.PSIsContainer) { return }
        [void]$fileStructure.Add([ordered]@{
                relative_path = $relative
                size_bytes    = [uint64]$_.Length
                mtime         = (Get-EpochSeconds $_.LastWriteTimeUtc)
            })
        $totalBytes += [uint64]$_.Length
    }

    $partBytesTarget = [uint64]$PartSizeMb * 1MB

    Write-Header -Style $style -Title "pack_game $($script:Version)" `
        -Details ("{0}  {1}  {2}  {3} files" -f $gameTitle, (Format-Bytes $totalBytes), (Get-Dot $style), $fileStructure.Count)

    # Needed before the parts are written: payload parts are named after the version.
    $safeVersion = if ($TargetVersion) { ($TargetVersion -replace '[^A-Za-z0-9._-]', '') } else { "update" }
    if (-not $safeVersion) { $safeVersion = "update" }

    $patchMode = [bool]$UpdateFrom
    $removed = @()
    $changed = @()
    $updateBase = "unknown"

    if ($patchMode) {
        if (-not (Test-Path $UpdateFrom)) {
            Write-Error "Update base manifest not found: $UpdateFrom"
            exit 1
        }
        $previous = Get-Content -Raw -Path $UpdateFrom | ConvertFrom-Json
        $updateBase = Format-Timestamp $previous.created_utc

        $previousSizes = @{}
        foreach ($entry in @($previous.structure)) {
            if ($entry.relative_path) {
                $previousSizes[$entry.relative_path] = @{
                    size  = [uint64]$entry.size_bytes
                    mtime = $entry.mtime
                }
            }
        }
        $previousLinks = @{}
        foreach ($link in @($previous.symlinks)) {
            if ($link.relative_path) { $previousLinks[$link.relative_path] = [string]$link.target }
        }

        $current = @{}
        foreach ($entry in $fileStructure) {
            $current[$entry.relative_path] = $true
            $old = $previousSizes[$entry.relative_path]
            if ($null -eq $old) { $changed += $entry.relative_path; continue }
            if ([uint64]$old.size -ne [uint64]$entry.size_bytes) { $changed += $entry.relative_path; continue }
            if ($null -ne $old.mtime -and [int64]$old.mtime -ne [int64]$entry.mtime) { $changed += $entry.relative_path }
        }
        foreach ($link in $symlinks) {
            $current[$link.relative_path] = $true
            if (-not $previousLinks.ContainsKey($link.relative_path) -or
                $previousLinks[$link.relative_path] -ne [string]$link.target) {
                $changed += $link.relative_path
            }
        }
        foreach ($key in $previousSizes.Keys) { if (-not $current.ContainsKey($key)) { $removed += $key } }
        foreach ($key in $previousLinks.Keys) { if (-not $current.ContainsKey($key)) { $removed += $key } }

        Write-Host ("`n  update pack: {0} changed or new, {1} removed" -f $changed.Count, $removed.Count)
    }

    $tarPsi = New-Object System.Diagnostics.ProcessStartInfo
    $tarPsi.FileName = $TarPath
    if ($patchMode) {
        $listPath = Join-Path $outPath ".pack_filelist"
        Set-Content -Path $listPath -Value $changed -Encoding UTF8
        $tarPsi.Arguments = "-cf - -C `"$gamePath`" -T `"$listPath`""
    } else {
        $tarPsi.Arguments = "-cf - -C `"$gamePath`" ."
    }
    $tarPsi.RedirectStandardOutput = $true
    $tarPsi.RedirectStandardError = $true
    $tarPsi.UseShellExecute = $false

    try {
        $tarProcess = [System.Diagnostics.Process]::Start($tarPsi)
    } catch {
        Write-Error "Failed to launch $($TarPath): $($_.Exception.Message)`nIs it on PATH? (Windows 10 1803+ ships tar.exe at %WINDIR%\System32\tar.exe)"
        exit 1
    }
    $tarStdout = $tarProcess.StandardOutput.BaseStream

    $partFilenames = New-Object System.Collections.ArrayList
    $partSizes = New-Object System.Collections.ArrayList
    $partIndex = 0
    $currentPartWritten = [uint64]0
    $currentPartStream = $null
    $archiveBytes = [uint64]0

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $lastPrint = [System.Diagnostics.Stopwatch]::StartNew()

    $readBuf = New-Object byte[] 1MB
    while ($true) {
        $bytesRead = $tarStdout.Read($readBuf, 0, $readBuf.Length)
        if ($bytesRead -le 0) { break }

        $offset = 0
        while ($offset -lt $bytesRead) {
            if ($null -eq $currentPartStream) {
                if ($Payload) {
                    $filename = "update{0}.{1:D3}" -f $safeVersion, ($partIndex + 1)
                } else {
                    $filename = "game_data.tar.{0:D3}" -f $partIndex
                }
                $partPath = Join-Path $outPath $filename
                $currentPartStream = [System.IO.File]::Open($partPath, [System.IO.FileMode]::Create)
                [void]$partFilenames.Add($filename)
                $currentPartWritten = [uint64]0
                $partIndex++
            }

            $spaceLeft = $partBytesTarget - $currentPartWritten
            $toWrite = [math]::Min($spaceLeft, [uint64]($bytesRead - $offset))
            $currentPartStream.Write($readBuf, $offset, [int]$toWrite)
            $currentPartWritten += $toWrite
            $archiveBytes += $toWrite
            $offset += [int]$toWrite

            if ($currentPartWritten -ge $partBytesTarget) {
                $currentPartStream.Close()
                [void]$partSizes.Add($currentPartWritten)
                $currentPartStream = $null
                if ($totalBytes -gt 0) {
                    Show-Progress -Style $style -Current $archiveBytes -Total $totalBytes -Seconds $sw.Elapsed.TotalSeconds `
                        -Smoothed ($archiveBytes / [math]::Max(0.1, $sw.Elapsed.TotalSeconds)) -Phase "archiving"
                }
            }
        }
    }
    if ($null -ne $currentPartStream) {
        $currentPartStream.Close()
        [void]$partSizes.Add($currentPartWritten)
    }

    $tarProcess.WaitForExit()
    $tarErr = $tarProcess.StandardError.ReadToEnd()
    if ($tarProcess.ExitCode -ne 0) {
        Write-Error "$($TarPath) exited with status $($tarProcess.ExitCode), no usable archive was produced.`n$tarErr"
        exit 1
    }
    if ($partFilenames.Count -eq 0) { Write-Error "No archive parts were produced."; exit 1 }

    if ($style.Escapes) { Write-Host ("`r" + ([char]27) + "[2K") -NoNewline }

    $archiveParts = @()
    for ($i = 0; $i -lt $partFilenames.Count; $i++) {
        $archiveParts += [ordered]@{ name = $partFilenames[$i]; size_bytes = [uint64]$partSizes[$i] }
    }

    # PowerShell variable names are case-insensitive, so a local called $removedList
    # is the same variable as the $RemovedList parameter and blanks it. Keep every
    # name in this area distinct.
    $deletePaths = @()
    if ($RemovedList -and (Test-Path -LiteralPath $RemovedList)) {
        $deletePaths = @(Get-Content -LiteralPath $RemovedList |
            Where-Object { $_ -and -not $_.StartsWith("#") } | ForEach-Object { $_.Trim() })
    }

    # Computed before the literal: an `if` expression inside [ordered]@{} evaluates
    # to $null here rather than to its value.
    $patchFlag = [bool]($patchMode -or $Payload)
    $removedFinal = if ($Payload) { @($deletePaths) } else { @($removed) }

    $manifest = [ordered]@{
        format                   = 4
        patch                    = $patchFlag
        target_version           = $TargetVersion
        applies_to               = $Requires
        next                     = ""
        removed                  = @($removedFinal)
        update_base              = $updateBase
        game_title               = $gameTitle
        created_utc              = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        archive_bytes            = $archiveBytes
        total_uncompressed_bytes = $totalBytes
        archive_parts            = $archiveParts
        symlinks                 = @($symlinks)
        structure                = @($fileStructure)
    }

    if ($patchMode) {
        try { Remove-Item -Path (Join-Path $outPath ".pack_filelist") -Force -ErrorAction SilentlyContinue } catch { }
    }

    $manifestPath = if ($Payload) { Join-Path $outPath ("update{0}.json" -f $safeVersion) }
                    else { Join-Path $outPath "game_installer.json" }
    $manifest | ConvertTo-Json -Depth 10 | Set-Content -Path $manifestPath -Encoding UTF8

    if ($Payload -and -not $Link) {
        $manifest | ConvertTo-Json -Depth 10 | Set-Content -Path (Join-Path $outPath "game_installer.json") -Encoding UTF8
    }

    if ($Link) {
        $remote = $Link -match '^https?://'
        $previous = $null
        if ($remote) {
            try { $previous = (Invoke-WebRequest -Uri $Link -UseBasicParsing -TimeoutSec 60).Content | ConvertFrom-Json }
            catch { Write-Error "Cannot fetch the base manifest at $Link"; exit 1 }
        } else {
            if (-not (Test-Path $Link)) { Write-Error "Base manifest not found: $Link"; exit 1 }
            $previous = Get-Content -Raw -Path $Link | ConvertFrom-Json
        }
        $previous | Add-Member -NotePropertyName next -NotePropertyValue (Split-Path $manifestPath -Leaf) -Force
        if ($remote) {
            $emit = Join-Path $outPath "game_installer.json"
            $previous | ConvertTo-Json -Depth 10 | Set-Content -Path $emit -Encoding UTF8
            Write-Host "  updated base manifest written to $emit (upload it over the old one)"
        } else {
            $previous | ConvertTo-Json -Depth 10 | Set-Content -Path $Link -Encoding UTF8
            Write-Host ("  linked {0} -> {1}" -f (Split-Path $Link -Leaf), (Split-Path $manifestPath -Leaf))
        }
    }

    Write-Summary -Style $style `
        -Headline ("Packed into {0} parts  {1}  {2}" -f $archiveParts.Count, (Get-Dot $style), (Format-Bytes $archiveBytes)) `
        -Path $manifestPath
}

# ------------------------- Mode: install -------------------------


# Resolves the manifest's `next` against the release it came from, so a chain of
# relative names works whether it is served over HTTP or read from disk.
function Resolve-NextSource {
    param($Manifest, $Resolved)

    $next = [string]$Manifest.next
    if (-not $next) { return "" }
    if ($next -match '^https?://') { return $next }

    if ($Resolved.ApiAssets.Count -gt 0 -and $Resolved.ApiAssets.ContainsKey($next)) {
        return $Resolved.ApiAssets[$next]
    }
    if ($Resolved.DownloadBaseUrl) { return $Resolved.DownloadBaseUrl + $next }
    if ($Resolved.LocalBaseDir) { return (Join-Path $Resolved.LocalBaseDir $next) }
    return ""
}

function Invoke-StreamInstall {
    param(
        [string]$InputSource,
        [string]$InstallDir
    )

    $style = Get-Style

    if (-not $InputSource) {
        $InputSource = Read-Host "Enter GitHub Release URL, manifest URL, or local JSON path"
    }

    $resolved = Resolve-ManifestSource -Src $InputSource
    $httpClient = New-Object System.Net.Http.HttpClient
    $httpClient.DefaultRequestHeaders.UserAgent.ParseAdd("stream-game-installer/$($script:Version)")

    if ($resolved.ManifestUrl -match '^https?://') {
        Write-Host "Fetching manifest from: $($resolved.ManifestUrl)"
        try {
            $request = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $resolved.ManifestUrl)
            if ($resolved.ApiAssets.Count -gt 0 -and $resolved.Token) {
                $request.Headers.Authorization = `
                    New-Object System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", $resolved.Token)
            }
            $response = $httpClient.SendAsync($request).GetAwaiter().GetResult()
            if (-not $response.IsSuccessStatusCode) {
                $hint = ""
                if ([int]$response.StatusCode -eq 404 -and $resolved.ManifestUrl -match '^https://github\.com/') {
                    $hint = if ($resolved.Token) { "; the token may lack access to this repository" } else { "; private repositories need GH_TOKEN or GITHUB_TOKEN set" }
                }
                Write-Error "Failed to fetch manifest (status $([int]$response.StatusCode))$hint"
                exit 1
            }
            $manifestText = $response.Content.ReadAsStringAsync().GetAwaiter().GetResult()
            $response.Dispose()
        } catch {
            Write-Error "Failed to fetch manifest JSON: $($_.Exception.Message)"
            exit 1
        }
    } else {
        if (-not (Test-Path $resolved.ManifestUrl)) {
            Write-Error "Local manifest file not found: $($resolved.ManifestUrl)"
            exit 1
        }
        $manifestText = Get-Content -Raw -Path $resolved.ManifestUrl
    }

    $manifest = $manifestText | ConvertFrom-Json
    $gameTitle = if ($manifest.game_title) { $manifest.game_title } else { "Installed_Game" }

    if (-not $InstallDir) {
        $defaultDir = Join-Path $env:USERPROFILE "Games\$gameTitle"
        $InstallDir = Read-Host "Enter installation directory [default: $defaultDir]"
        if (-not $InstallDir) { $InstallDir = $defaultDir }
    }

    $targetPath = [System.IO.Path]::GetFullPath($InstallDir)
    New-Item -ItemType Directory -Force -Path $targetPath | Out-Null

    $totalExpectedBytes = [uint64]0
    if ($manifest.archive_bytes) { $totalExpectedBytes = [uint64]$manifest.archive_bytes }
    elseif ($manifest.total_uncompressed_bytes) { $totalExpectedBytes = [uint64]$manifest.total_uncompressed_bytes }

    $parts = @()
    foreach ($item in @($manifest.archive_parts)) {
        if ($item -is [string]) { $parts += $item }
        elseif ($item.name) { $parts += [string]$item.name }
    }

    $currentVersion = [string]$manifest.target_version
    $appliedNow = @()
    $existingRecord = Join-Path $targetPath ".stream-install.json"
    if (Test-Path $existingRecord) {
        try {
            $previousRecord = Get-Content -Raw -Path $existingRecord | ConvertFrom-Json
            $appliedNow = @($previousRecord.applied)
            if (-not $currentVersion) { $currentVersion = [string]$previousRecord.target_version }
        } catch { }
    }

    if ($manifest.target_version -and ($appliedNow -contains [string]$manifest.target_version)) {
        Write-Host ("  {0} is already applied" -f $manifest.target_version)
        $nextSource = Resolve-NextSource -Manifest $manifest -Resolved $resolved
        if ($nextSource) {
            Write-Host "  looking for the next update"
            Invoke-StreamInstall -InputSource $nextSource -InstallDir $targetPath
        } else {
            Write-Host "  nothing to do"
        }
        return
    }

    $resume = Read-ResumePoint -TargetPath $targetPath -GameTitle $gameTitle
    if ($resume.Valid) { Write-Host "Resuming: part $($resume.Part) from byte $($resume.Offset)" }

    Write-Header -Style $style -Title "stream_install $($script:Version)" `
        -Details ("{0}  {1}  {2}  {3}  {4} part(s)" -f $gameTitle, (Format-Bytes $totalExpectedBytes), (Get-Dot $style), $targetPath, $parts.Count)

    $extractInto = Resolve-ExtractTarget -TargetPath $targetPath -Manifest $manifest
    if ($extractInto -ne $targetPath) {
        New-Item -ItemType Directory -Force -Path $extractInto | Out-Null
    }
    $tarPsi = New-Object System.Diagnostics.ProcessStartInfo
    $tarPsi.FileName = $TarPath
    $tarPsi.Arguments = "-xf - -C `"$extractInto`""
    $tarPsi.RedirectStandardInput = $true
    $tarPsi.RedirectStandardError = $true
    $tarPsi.UseShellExecute = $false

    try {
        $tarProcess = [System.Diagnostics.Process]::Start($tarPsi)
    } catch {
        Write-Error "Failed to launch $($TarPath): $($_.Exception.Message)`nIs it on PATH? (Windows 10 1803+ ships tar.exe at %WINDIR%\System32\tar.exe)"
        exit 1
    }
    $tarStdin = $tarProcess.StandardInput.BaseStream
    $tarStderrTask = $tarProcess.StandardError.ReadToEndAsync()

    if ($parts.Count -eq 0) {
        Write-Host "  deletion-only update: nothing to download"
        $endOfArchive = New-Object byte[] 1024
        $tarStdin.Write($endOfArchive, 0, $endOfArchive.Length)
    }

    $scanner = if ("TarScannerCore" -as [type]) { [TarScannerCore]::new() } else { [TarScanner]::new() }
    $bytesProcessed = [uint64]0
    $startTime = [System.Diagnostics.Stopwatch]::StartNew()
    $lastPrint = [System.Diagnostics.Stopwatch]::StartNew()
    $lastCheckpoint = [System.Diagnostics.Stopwatch]::StartNew()
    $smoothed = 0.0
    $previousBytes = [uint64]0
    $fatalError = $false
    $pipeWriteFailed = $false
    $markPart = -1
    $markOffset = [long]0
    $seenHeaders = 0
    $currentPart = 0

    for ($partNumber = 0; $partNumber -lt $parts.Count; $partNumber++) {
        if ($resume.Valid -and $partNumber -lt $resume.Part) { continue }
        $currentPart = $partNumber
        $startOffset = [long]0
        if ($resume.Valid -and $partNumber -eq $resume.Part) {
            $startOffset = $resume.Offset
            Write-Host "  part $partNumber`: resuming at member boundary $startOffset"
            $resume.Valid = $false
        }
        $scanner.Reset($startOffset)
        $seenHeaders = 0

        $item = $parts[$partNumber]
        $source = $item
        if ($source -notmatch '^https?://') {
            if ($resolved.ApiAssets.Count -gt 0 -and $resolved.ApiAssets.ContainsKey($item)) {
                $source = $resolved.ApiAssets[$item]
            } elseif ($resolved.DownloadBaseUrl) {
                $source = $resolved.DownloadBaseUrl + $item
            } elseif ($resolved.LocalBaseDir) {
                $source = Join-Path $resolved.LocalBaseDir $item
            }
        }

        $isHttp = $source -match '^https?://'
        if (-not $isHttp -and -not (Test-Path $source)) {
            Write-Error "Cannot read part: $source"
            $fatalError = $true
            break
        }

        Write-Host ""
        Write-Host ("  [{0}/{1}] {2}" -f ($partNumber + 1), $parts.Count, (Split-Path $item -Leaf))

        $bytesWrittenThisPart = [uint64]0
        $partOk = $false

        for ($attempt = 0; $attempt -le $script:MaxPartRetries; $attempt++) {
            try {
                if ($isHttp) {
                    $resuming = ($bytesWrittenThisPart + $startOffset) -gt 0
                    $request = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $source)
                    if ($resolved.Token -and $source -match '^https://api\.github\.com/') {
                        $request.Headers.Authorization = `
                            New-Object System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", $resolved.Token)
                        $request.Headers.Accept.ParseAdd("application/octet-stream")
                    }
                    if ($resuming) {
                        $request.Headers.Range = New-Object System.Net.Http.Headers.RangeHeaderValue([long]($startOffset + $bytesWrittenThisPart), $null)
                    }

                    $response = $httpClient.SendAsync($request, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult()

                    if ($resuming -and $response.StatusCode -eq [System.Net.HttpStatusCode]::OK) {
                        Write-Error "The server ignored the resume request and sent the whole file again; continuing would duplicate bytes already handed to tar."
                        $response.Dispose()
                        break
                    }
                    if (-not $response.IsSuccessStatusCode) { throw "HTTP $([int]$response.StatusCode)" }
                    $stream = $response.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
                } else {
                    $stream = [System.IO.File]::OpenRead($source)
                    if ($startOffset -gt 0) { [void]$stream.Seek($startOffset, [System.IO.SeekOrigin]::Begin) }
                }

                $buffer = New-Object byte[] $script:ChunkSize
                while ($true) {
                    $read = $stream.Read($buffer, 0, $buffer.Length)
                    if ($read -le 0) { break }

                    try {
                        $tarStdin.Write($buffer, 0, $read)
                    } catch {
                        $pipeWriteFailed = $true
                        throw
                    }

                    $scanner.Feed($buffer, $read)
                    if ($scanner.Have -and $scanner.Headers -gt $seenHeaders) {
                        $seenHeaders = $scanner.Headers
                        $markPart = $currentPart
                        $markOffset = $scanner.LastHeader
                    }
                    $bytesWrittenThisPart += $read
                    $bytesProcessed += $read
                    $previousBytes = $bytesProcessed

                    if ($lastPrint.Elapsed.TotalMilliseconds -ge 200) {
                        $elapsed = [math]::Max(0.2, $startTime.Elapsed.TotalSeconds)
                        $instant = $bytesProcessed / $elapsed
                        $smoothed = if ($smoothed -le 0) { $instant } else { $smoothed * 0.7 + $instant * 0.3 }
                        Show-Progress -Style $style -Current $bytesProcessed -Total $totalExpectedBytes `
                            -Seconds $elapsed -Smoothed $smoothed -Phase "streaming"
                        $lastPrint.Restart()
                    }

                    if ($lastCheckpoint.Elapsed.TotalSeconds -ge 2 -and $markPart -ge 0) {
                        Save-ResumePoint -TargetPath $targetPath -GameTitle $gameTitle -Part $markPart -Offset $markOffset
                        $lastCheckpoint.Restart()
                    }
                }

                $stream.Dispose()
                if ($isHttp) { $response.Dispose() }
                $partOk = $true
                break
            } catch {
                if ($pipeWriteFailed) {
                    $why = ""
                    try { $why = $tarStderrTask.GetAwaiter().GetResult() } catch { }
                    Write-Error ("tar stopped reading the stream, so the download cannot continue.`n{0}" -f $why)
                    break
                }
                if ($attempt -eq $script:MaxPartRetries) {
                    Write-Error "Giving up on this part after $($script:MaxPartRetries) retries ($($_.Exception.Message))."
                    break
                }
                $backoffMs = [math]::Min(20000, [int](500 * [math]::Pow(2, $attempt)))
                Write-Host ("  transient error ({0}); retrying in {1} ms [attempt {2}/{3}]" -f `
                        $_.Exception.Message, $backoffMs, ($attempt + 1), $script:MaxPartRetries)
                Start-Sleep -Milliseconds $backoffMs
            }
        }

        if ($pipeWriteFailed -or -not $partOk) {
            $fatalError = $true
            break
        }
        if ($markPart -ge 0) {
            Save-ResumePoint -TargetPath $targetPath -GameTitle $gameTitle -Part $markPart -Offset $markOffset
        }
    }

    try { $tarStdin.Close() } catch { }
    $tarProcess.WaitForExit()
    $tarError = ""
    try { $tarError = $tarStderrTask.GetAwaiter().GetResult() } catch { }
    $httpClient.Dispose()

    if ($style.Escapes) { Write-Host "" }

    if ($fatalError -or $pipeWriteFailed) {
        Write-Error "Installation stopped. Rerun the same command to resume from the last checkpoint."
        exit 1
    }
    if ($tarProcess.ExitCode -ne 0) {
        Write-Error "$($TarPath) exited with status $($tarProcess.ExitCode), the extraction is incomplete.`n$tarError"
        exit 1
    }

    $restored = Restore-Symlinks -Manifest $manifest -TargetPath $targetPath
    if ($restored -gt 0) { Write-Host ("  restored {0} symlink(s)" -f $restored) }

    $removedCount = Remove-StaleFiles -Manifest $manifest -TargetPath $targetPath
    if ($removedCount -gt 0) { Write-Host ("  removed {0} file(s) the update dropped" -f $removedCount) }

    Write-InstallRecord -TargetPath $targetPath -GameTitle $gameTitle `
        -Created (Format-Timestamp $manifest.created_utc) -ArchiveBytes ([uint64]$manifest.archive_bytes) `
        -TargetVersion ([string]$manifest.target_version)
    Set-RootPrefix -TargetPath $targetPath -Manifest $manifest
    Clear-ResumePoint -TargetPath $targetPath

    $nextSource = Resolve-NextSource -Manifest $manifest -Resolved $resolved
    if ($nextSource) {
        if ($manifest.patch) {
            $here = if ($manifest.target_version) { " $($manifest.target_version)" } else { "" }
            Write-Host ("`n  {0}{1} is patched - on to the next update: {2}" -f $gameTitle, $here, $manifest.next)
        }
        else {
            Write-Host ("`n  {0} is installed - now applying the updates that came with this release, starting with {1}" -f $gameTitle, $manifest.next)
        }
        Invoke-StreamInstall -InputSource $nextSource -InstallDir $targetPath
        return
    }

    $elapsed = $startTime.Elapsed.TotalSeconds
    $memberCount = @($manifest.structure).Count
    $rate = if ($elapsed -gt 0) { Format-Rate ($bytesProcessed / $elapsed) } else { "--" }
    Write-Summary -Style $style `
        -Headline ("Installed {0} files  {1}  {2} in {3}  ({4})" -f $memberCount, (Get-Dot $style), `
            (Format-Bytes $bytesProcessed), (Format-Time $elapsed), $rate) `
        -Path $targetPath
    if ($manifest.patch) {
        Write-Host ("  all updates applied - {0} is up to date and ready to play" -f $gameTitle)
    }
    else {
        Write-Host ("  {0} is ready to play" -f $gameTitle)
    }
    Write-Host ""
}

function Restore-Symlinks {
    param($Manifest, [string]$TargetPath)

    $links = @($Manifest.symlinks)
    if ($links.Count -eq 0) { return 0 }

    $restored = 0
    foreach ($link in $links) {
        if (-not $link.relative_path) { continue }
        $path = Join-Path $TargetPath ($link.relative_path -replace '/', '\')
        $want = [string]$link.target

        $item = Get-Item -Path $path -Force -ErrorAction SilentlyContinue
        if ($item -and $item.LinkType -and ([string]$item.Target -eq $want)) { continue }

        try {
            if ($item -and -not $item.LinkType) {
                if ($item.PSIsContainer) { Remove-Item -Path $path -Recurse -Force }
                else { Remove-Item -Path $path -Force }
            }
            $parent = Split-Path $path -Parent
            if ($parent -and -not (Test-Path $parent)) {
                New-Item -ItemType Directory -Force -Path $parent | Out-Null
            }
            New-Item -ItemType SymbolicLink -Path $path -Target $want -Force -ErrorAction Stop | Out-Null
            $restored++
        } catch {
            Write-Warning ("could not restore symlink {0} -> {1}: {2}`n  Creating links on Windows needs Developer Mode or an elevated shell." `
                -f $link.relative_path, $want, $_.Exception.Message)
        }
    }
    return $restored
}

# ------------------------- Mode: speedtest -------------------------

function Invoke-SpeedTest {
    param([string]$InputSource)

    $style = Get-Style

    if (-not $InputSource) {
        $InputSource = Read-Host "Enter GitHub Release URL, manifest URL, or local JSON path"
    }

    $resolved = Resolve-ManifestSource -Src $InputSource
    $httpClient = New-Object System.Net.Http.HttpClient
    $httpClient.DefaultRequestHeaders.UserAgent.ParseAdd("stream-game-installer/$($script:Version)")
    $httpClient.Timeout = [TimeSpan]::FromSeconds(60)

    if ($resolved.ManifestUrl -match '^https?://') {
        Write-Host "Fetching manifest from: $($resolved.ManifestUrl)"
        try {
            $request = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $resolved.ManifestUrl)
            if ($resolved.ApiAssets.Count -gt 0 -and $resolved.Token) {
                $request.Headers.Authorization = `
                    New-Object System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", $resolved.Token)
            }
            $response = $httpClient.SendAsync($request).GetAwaiter().GetResult()
            if (-not $response.IsSuccessStatusCode) {
                Write-Error "Failed to fetch manifest (status $([int]$response.StatusCode))"
                exit 1
            }
            $manifestText = $response.Content.ReadAsStringAsync().GetAwaiter().GetResult()
            $response.Dispose()
        } catch {
            Write-Error "Failed to fetch manifest JSON: $($_.Exception.Message)"
            exit 1
        }
    } else {
        $manifestText = Get-Content -Raw -Path $resolved.ManifestUrl
    }

    $manifest = $manifestText | ConvertFrom-Json
    $gameTitle = if ($manifest.game_title) { $manifest.game_title } else { "Unknown_Game" }
    $totalBytes = [uint64]0
    if ($manifest.archive_bytes) { $totalBytes = [uint64]$manifest.archive_bytes }
    elseif ($manifest.total_uncompressed_bytes) { $totalBytes = [uint64]$manifest.total_uncompressed_bytes }

    $parts = @()
    foreach ($item in @($manifest.archive_parts)) {
        if ($item -is [string]) { $parts += $item }
        elseif ($item.name) { $parts += [string]$item.name }
    }

    Write-Header -Style $style -Title "speedtest" `
        -Details ("{0}  {1}  {2}  {3} part(s)" -f $gameTitle, (Format-Bytes $totalBytes), (Get-Dot $style), $parts.Count)
    Write-Host ("  sampling {0} per part, no full download`n" -f (Format-Bytes $script:SampleBytes))

    $speeds = @()
    for ($i = 0; $i -lt $parts.Count; $i++) {
        $source = $parts[$i]
        if ($source -notmatch '^https?://') {
            if ($resolved.ApiAssets.Count -gt 0 -and $resolved.ApiAssets.ContainsKey($parts[$i])) {
                $source = $resolved.ApiAssets[$parts[$i]]
            } elseif ($resolved.DownloadBaseUrl) {
                $source = $resolved.DownloadBaseUrl + $parts[$i]
            } elseif ($resolved.LocalBaseDir) {
                $source = Join-Path $resolved.LocalBaseDir $parts[$i]
            }
        }
        if ($source -notmatch '^https?://') { continue }

        $request = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $source)
        if ($resolved.Token -and $source -match '^https://api\.github\.com/') {
            $request.Headers.Authorization = `
                New-Object System.Net.Http.Headers.AuthenticationHeaderValue("Bearer", $resolved.Token)
            $request.Headers.Accept.ParseAdd("application/octet-stream")
        }
        $request.Headers.Range = New-Object System.Net.Http.Headers.RangeHeaderValue(0, [long]($script:SampleBytes - 1))

        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $received = [uint64]0
        try {
            $response = $httpClient.SendAsync($request, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult()
            $stream = $response.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
            $buffer = New-Object byte[] 65536

            while ($received -lt $script:SampleBytes) {
                $toRead = [math]::Min($buffer.Length, [int]($script:SampleBytes - $received))
                $read = $stream.Read($buffer, 0, $toRead)
                if ($read -le 0) { break }
                $received += $read
            }
            $stream.Dispose()
            $response.Dispose()
            $sw.Stop()

            if ($received -eq 0 -or $sw.Elapsed.TotalSeconds -le 0) {
                Write-Host ("  [{0}/{1}] {2} -> no data" -f ($i + 1), $parts.Count, $parts[$i])
                continue
            }
            $mbps = ($received / 1MB) / $sw.Elapsed.TotalSeconds
            $speeds += $mbps
            Write-Host ("  [{0}/{1}] {2,-30} {3,8}" -f ($i + 1), $parts.Count, $parts[$i], (Format-Rate $mbps))
        } catch {
            Write-Host ("  [{0}/{1}] {2} -> failed ({3})" -f ($i + 1), $parts.Count, $parts[$i], $_.Exception.Message)
        }
    }

    $httpClient.Dispose()

    if ($speeds.Count -eq 0) {
        Write-Error "Could not sample any part; check the connection or the manifest URL."
        exit 1
    }

    $avg = ($speeds | Measure-Object -Average).Average
    $minS = ($speeds | Measure-Object -Minimum).Minimum
    $maxS = ($speeds | Measure-Object -Maximum).Maximum
    $variance = ($speeds | ForEach-Object { [math]::Pow($_ - $avg, 2) } | Measure-Object -Average).Average
    $stddev = [math]::Sqrt($variance)
    $eta = if ($avg -gt 0) { $totalBytes / 1MB / $avg } else { -1 }

    Write-Host ""
    Write-Host "  ==================== summary ===================="
    Write-Host ("  parts sampled : {0} / {1}" -f $speeds.Count, $parts.Count)
    Write-Host ("  average       : {0}" -f (Format-Rate $avg))
    Write-Host ("  min / max     : {0} / {1}" -f (Format-Rate $minS), (Format-Rate $maxS))
    Write-Host -NoNewline ("  std deviation : {0}" -f (Format-Rate $stddev))
    if ($avg -gt 0 -and ($stddev / $avg) -gt 0.25) {
        Write-Host "  <- high variance: server-side throttling or an unstable link"
    } else {
        Write-Host "  (consistent)"
    }
    Write-Host ("  full install  : {0} for {1}" -f (Format-Time $eta), (Format-Bytes $totalBytes))
    Write-Host "  ================================================"
    Write-Host "  Note: short samples, not sustain rates over a multi-hour transfer."
    Write-Host ""
}

# ------------------------- Dispatch -------------------------

switch ($Mode) {
    "pack" {
        if ($BatchParent) {
            Invoke-PackBatch -Parent $BatchParent -Link $Link
        } else {
            Invoke-PackGame -GameDir $GameDir -OutputDir $OutputDir -PartSizeMb $PartSizeMb -UpdateFrom $UpdateFrom `
                -Payload:$Payload -TargetVersion $TargetVersion -RemovedList $RemovedList -Requires $Requires -Link $Link
        }
    }
    "install" { Invoke-StreamInstall -InputSource $InputSource -InstallDir $InstallDir }
    "speedtest" { Invoke-SpeedTest -InputSource $InputSource }
    "check" { Invoke-UpdateCheck -InputSource $InputSource -InstallDir $InstallDir }
    "ui" { Invoke-LauncherUi -Repository $Repo -Port $Port -NoBrowser:$NoBrowser }
    default {
        Invoke-Menu -Repository $Repo -Port $Port -NoBrowser:$NoBrowser
        exit 0
    }
    "menu-cli" {
        $style = Get-Style
        Write-Header -Style $style -Title "Stream Game Installer $($script:Version)" `
            -Details "streaming tar, no archive on disk"
        Write-Host "  1  Pack a game folder into split parts"
        Write-Host ("  2  Install by streaming {0} resumable" -f (Get-Dot $style))
        Write-Host "  3  Test download speed and get an ETA"
        Write-Host "  4  Check whether an installed game has an update"
        Write-Host ""
        $choice = Read-Host "  Choose [1-4]"

        switch ($choice) {
            "1" { Invoke-PackGame -GameDir $GameDir -OutputDir $OutputDir -PartSizeMb $PartSizeMb -UpdateFrom $UpdateFrom }
            "2" {
                if (-not $env:GH_TOKEN -and -not $env:GITHUB_TOKEN) {
                    Write-Host ("  {0} private repositories need GH_TOKEN set" -f (Get-Dot $style))
                    Write-Host ""
                }
                Invoke-StreamInstall -InputSource $InputSource -InstallDir $InstallDir
            }
            "3" { Invoke-SpeedTest -InputSource $InputSource }
            "4" { Invoke-UpdateCheck -InputSource $InputSource -InstallDir $InstallDir }
            default { Write-Host "  unknown choice"; exit 1 }
        }
    }
}
