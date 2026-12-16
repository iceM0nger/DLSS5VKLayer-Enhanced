# The updater for native Windows: finds new releases of DLSS5-NR-VKLayer Enhanced on GitHub and installs
# their Windows zip (built by .github/workflows/windows-release.yml). The Windows counterpart of
# tools/dlssnr-update; it writes the same state file keys, so the window's NEW BUILD mark works the same.
#
#   update.ps1 check                  look for a newer release (the window and the scheduled task run this)
#   update.ps1 apply                  download the newest zip, install it, start the window (and helper) again
#   update.ps1 terminal               apply, in a window that stays open at the end
#   update.ps1 token                  store a GitHub token (needed while the repository is private)
#   update.ps1 set interval off|6h|12h|daily|weekly    the background check (Windows Task Scheduler)
#   update.ps1 set repo owner/name    where releases come from
#   update.ps1 status
#
# Files, all in %LOCALAPPDATA%\dlssnr: update.ini (settings), cache\update.ini (what the last check found),
# cache\update-notes.md (what changed), installed.ini (written by install.ps1), github-token.dat (the token,
# encrypted for this Windows account with DPAPI). No Administrator needed.
param(
    [Parameter(Position = 0)][string]$Verb = 'status',
    [Parameter(Position = 1)][string]$Key = '',
    [Parameter(Position = 2)][string]$Value = ''
)
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Root      = Join-Path $env:LOCALAPPDATA 'dlssnr'
$Cache     = Join-Path $Root 'cache'
$State     = Join-Path $Cache 'update.ini'
$Notes     = Join-Path $Cache 'update-notes.md'
$Config    = Join-Path $Root 'update.ini'
$Installed = Join-Path $Root 'installed.ini'
$TokenFile = Join-Path $Root 'github-token.dat'
$TaskName  = 'DLSS5-NR-VKLayer update check'
$DefaultRepo = 'iceM0nger/DLSS5VKLayer-Enhanced'
$Intervals = 'off', '6h', '12h', 'daily', 'weekly'

function Read-Ini([string]$path) {
    $h = [ordered]@{}
    if (Test-Path $path) {
        foreach ($line in Get-Content -LiteralPath $path -Encoding UTF8) {
            if ($line -match '^\s*([^#;=][^=]*?)\s*=\s*(.*?)\s*$') { $h[$Matches[1]] = $Matches[2] }
        }
    }
    return $h
}

# Written next to the target and moved over it, so the window never reads half a file.
function Write-Ini([string]$path, $h) {
    New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
    $tmp = "$path.tmp"
    $lines = foreach ($k in $h.Keys) { "$k=$($h[$k])" }
    [IO.File]::WriteAllLines($tmp, [string[]]$lines, (New-Object Text.UTF8Encoding $false))
    Move-Item -Force -LiteralPath $tmp -Destination $path
}

function Set-Setting([string]$k, [string]$v) {
    $c = Read-Ini $Config
    $c[$k] = $v
    Write-Ini $Config $c
}

function Repo { $r = (Read-Ini $Config)['repo']; if ($r) { $r } else { $DefaultRepo } }

function Token {
    if ($env:DLSSNR_GITHUB_TOKEN) { return $env:DLSSNR_GITHUB_TOKEN }
    if (-not (Test-Path $TokenFile)) { return $null }
    try {
        $sec = Get-Content -LiteralPath $TokenFile | ConvertTo-SecureString
        return [Net.NetworkCredential]::new('', $sec).Password
    } catch { return $null }
}

function Api([string]$path) {
    $h = @{ 'Accept' = 'application/vnd.github+json'; 'X-GitHub-Api-Version' = '2022-11-28'; 'User-Agent' = 'dlssnr-update' }
    $t = Token
    if ($t) { $h['Authorization'] = "Bearer $t" }
    return Invoke-RestMethod -UseBasicParsing -Uri "https://api.github.com/repos/$(Repo)/$path" -Headers $h
}

# 0.6.1-1 -> 0.6.1.1, for comparing (a bare 0.6.1 counts as -0).
function VerKey([string]$v) {
    if ($v -match '^v?(\d+)\.(\d+)\.(\d+)(?:-(\d+))?') {
        $r = 0; if ($Matches[4]) { $r = [int]$Matches[4] }
        return [version]::new([int]$Matches[1], [int]$Matches[2], [int]$Matches[3], $r)
    }
    return $null
}

function InstalledTag {
    $i = Read-Ini $Installed
    if ($i['tag']) { return $i['tag'] }
    if ($i['version']) { return $i['version'] }
    return ''
}

function Say([string]$s) { Write-Host $s }

# What a check found, in the keys the window reads (the same as tools/dlssnr-update writes on Linux).
function Write-State([string]$state, [string]$note, [string]$latest, [string]$target, $asset) {
    $s = [ordered]@{
        checked          = (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')
        checked_epoch    = [string][DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
        follow           = 'releases'
        vklayer_dir      = $Root
        vklayer_state    = $state
        vklayer_note     = $note
        vklayer_installed = (InstalledTag)
        vklayer_latest   = $latest
        vklayer_target   = $target
    }
    if ($asset) {
        $s['vklayer_asset_id'] = [string]$asset.id
        $s['vklayer_asset_name'] = $asset.name
        $s['vklayer_asset_size'] = [string]$asset.size
        if ($asset.digest) { $s['vklayer_asset_digest'] = $asset.digest }
    }
    Write-Ini $State $s
}

function Check {
    $mine = InstalledTag
    $mineKey = VerKey $mine
    try {
        $all = @(Api 'releases?per_page=30')
    } catch {
        $code = 0
        try { $code = [int]$_.Exception.Response.StatusCode } catch {}
        $note = if (($code -eq 404 -or $code -eq 401) -and -not (Token)) {
            "the repository is private: set a GitHub token (Settings, Updates, GitHub token, or update.ps1 token)"
        } elseif ($code -eq 401) {
            "GitHub refused the token (expired or revoked?): set a new one"
        } elseif ($code -eq 404) {
            "GitHub does not show $(Repo) to this token: it needs read access (Contents) to that repository"
        } else {
            "could not reach GitHub: $($_.Exception.Message)"
        }
        Write-State 'error' $note '' '' $null
        Say "Check failed: $note"
        return
    }
    # Published releases that have a Windows zip, newest first.
    $rels = @($all | Where-Object { -not $_.draft -and -not $_.prerelease -and (VerKey $_.tag_name) } |
        Sort-Object { VerKey $_.tag_name } -Descending)
    $withZip = @($rels | Where-Object { $_.assets | Where-Object { $_.name -like 'dlssnr-windows-*.zip' } })
    if ($withZip.Count -eq 0) {
        Write-State 'current' 'no release has a Windows zip yet' '' '' $null
        Say 'No release with a Windows zip yet.'
        return
    }
    $top = $withZip[0]
    $topKey = VerKey $top.tag_name
    $asset = @($top.assets | Where-Object { $_.name -like 'dlssnr-windows-*.zip' })[0]
    $ver = $top.tag_name -replace '-\d+$', ''
    if ($mineKey -and $topKey -le $mineKey) {
        Write-State 'current' '' $ver $top.tag_name $null
        Say "No new build: $mine is installed, $($top.tag_name) is the newest."
        return
    }
    # What changed since the installed build: every newer release's notes, newest first.
    $newer = @($rels | Where-Object { -not $mineKey -or (VerKey $_.tag_name) -gt $mineKey })
    $text = foreach ($r in $newer) { "## $($r.name)`n`n$($r.body)`n" }
    New-Item -ItemType Directory -Force $Cache | Out-Null
    [IO.File]::WriteAllText($Notes, ($text -join "`n"), (New-Object Text.UTF8Encoding $false))
    Write-State 'update' '' $ver $top.tag_name $asset
    Say "NEW BUILD: $ver available (installed: $(if ($mine) { $mine } else { 'unknown' }))"
}

# The processes of this install (by path, so nothing else of the same name is touched).
function Ours([string]$name, [string]$under) {
    @(Get-Process -Name $name -ErrorAction SilentlyContinue | Where-Object {
        $_.Path -and $_.Path.StartsWith($under, [StringComparison]::OrdinalIgnoreCase) })
}

function Apply {
    Check
    $s = Read-Ini $State
    if ($s['vklayer_state'] -ne 'update') { Say 'Nothing to install.'; return }
    $tag = $s['vklayer_target']
    $work = Join-Path $Cache "download\$tag"
    if (Test-Path $work) { Remove-Item -Recurse -Force $work }
    New-Item -ItemType Directory -Force $work | Out-Null
    $zip = Join-Path $work $s['vklayer_asset_name']

    Say "Downloading $($s['vklayer_asset_name']) ($([math]::Round([double]$s['vklayer_asset_size'] / 1MB)) MB)..."
    # curl.exe (part of Windows 10 and 11): GitHub answers an asset download with a redirect to its storage,
    # and curl drops the Authorization header there, which that storage requires. The header goes in a file,
    # not on the command line.
    $hdr = Join-Path $work 'headers.txt'
    $lines = @('Accept: application/octet-stream', 'User-Agent: dlssnr-update')
    $t = Token
    if ($t) { $lines += "Authorization: Bearer $t" }
    [IO.File]::WriteAllLines($hdr, [string[]]$lines)
    try {
        & curl.exe -fsSL --retry 3 -H "@$hdr" -o $zip "https://api.github.com/repos/$(Repo)/releases/assets/$($s['vklayer_asset_id'])"
        if ($LASTEXITCODE -ne 0) { throw "download failed (curl exit code $LASTEXITCODE)" }
    } finally { Remove-Item -Force $hdr -ErrorAction SilentlyContinue }
    if ($s['vklayer_asset_digest'] -match '^sha256:([0-9a-f]{64})$') {
        $got = (Get-FileHash -Algorithm SHA256 -LiteralPath $zip).Hash.ToLower()
        if ($got -ne $Matches[1]) { throw "the download is damaged (SHA-256 $got, GitHub says $($Matches[1]))" }
        Say 'Checksum OK.'
    }
    Expand-Archive -LiteralPath $zip -DestinationPath $work -Force
    $pkg = Get-ChildItem -LiteralPath $work -Directory | Where-Object { Test-Path (Join-Path $_.FullName 'install.ps1') } |
        Select-Object -First 1
    if (-not $pkg) { throw 'the zip has no install.ps1' }

    # The window and the helper hold their files: they close first, and start again afterwards.
    $guiDir = Join-Path $Root 'gui'
    $layerDir = Join-Path $Root 'layer'
    $guis = Ours 'dlssnr_gui' $guiDir
    $helpers = Ours 'dlssnr_helper' $layerDir
    $hadGui = $guis.Count -gt 0
    $hadHelper = $helpers.Count -gt 0
    foreach ($p in $guis) { [void]$p.CloseMainWindow() }
    foreach ($p in $guis) { if (-not $p.WaitForExit(10000)) { Stop-Process -Id $p.Id -Force } }
    foreach ($p in $helpers) { if (-not $p.WaitForExit(5000)) { Stop-Process -Id $p.Id -Force } }

    Say "Installing $tag..."
    try {
        & (Join-Path $pkg.FullName 'install.ps1')
    } finally {
        # Started again even when the install failed (then with the old files).
        $helper = Join-Path $layerDir 'dlssnr_helper.exe'
        if ($hadHelper -and (Test-Path $helper)) { Start-Process -FilePath $helper -WorkingDirectory $layerDir }
        $gui = Join-Path $guiDir 'bin\dlssnr_gui.exe'
        if ($hadGui -and (Test-Path $gui)) { Start-Process -FilePath $gui -WorkingDirectory (Split-Path $gui) }
    }
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
    Check
    Say "Done: $tag is installed. Games that were running keep the old layer until they are restarted."
}

function Set-Interval([string]$v) {
    if ($Intervals -notcontains $v) { throw "interval must be one of: $($Intervals -join ', ')" }
    Set-Setting 'interval' $v
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false -ErrorAction SilentlyContinue
    if ($v -eq 'off') { Say 'Background checks are off.'; return }
    $start = (Get-Date).AddMinutes(10)
    $trigger = switch ($v) {
        '6h'     { New-ScheduledTaskTrigger -Once -At $start -RepetitionInterval (New-TimeSpan -Hours 6) }
        '12h'    { New-ScheduledTaskTrigger -Once -At $start -RepetitionInterval (New-TimeSpan -Hours 12) }
        'daily'  { New-ScheduledTaskTrigger -Daily -At $start }
        'weekly' { New-ScheduledTaskTrigger -Weekly -DaysOfWeek $start.DayOfWeek -At $start }
    }
    # conhost --headless: no console window flashes up when the check runs.
    $action = New-ScheduledTaskAction -Execute 'conhost.exe' -Argument (
        "--headless powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$PSCommandPath`" check")
    $settings = New-ScheduledTaskSettingsSet -StartWhenAvailable -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
        -ExecutionTimeLimit (New-TimeSpan -Minutes 10)
    Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Settings $settings `
        -Description 'Looks for a new build of DLSS5-NR-VKLayer Enhanced (the window shows NEW BUILD when there is one).' |
        Out-Null
    Say "Background check: $v (Task Scheduler: $TaskName)."
}

function Set-Token {
    Say 'A GitHub token lets this computer read the releases while the repository is private.'
    Say 'Make one at github.com: Settings > Developer settings > Personal access tokens > Fine-grained tokens.'
    Say "  Repository access: only $(Repo)    Permissions: Contents, Read-only"
    Say 'It is stored encrypted for this Windows account. Leave it empty to remove the stored token.'
    $sec = Read-Host -AsSecureString 'Token'
    if ($sec.Length -eq 0) {
        Remove-Item -Force $TokenFile -ErrorAction SilentlyContinue
        Say 'Stored token removed.'
    } else {
        New-Item -ItemType Directory -Force $Root | Out-Null
        $sec | ConvertFrom-SecureString | Set-Content -LiteralPath $TokenFile
        Say 'Token stored.'
    }
    Check
}

function Status {
    $c = Read-Ini $Config
    $s = Read-Ini $State
    Say "Repository: $(Repo)    token: $(if (Token) { 'set' } else { 'none' })    interval: $(if ($c['interval']) { $c['interval'] } else { 'daily (not set up)' })"
    Say "Installed: $(InstalledTag)"
    if ($s.Count) { Say "Last check: $($s['checked']): $($s['vklayer_state']) $($s['vklayer_latest']) $($s['vklayer_note'])" }
    else { Say 'Not checked yet.' }
}

switch ($Verb) {
    'check'  { Check }
    'apply'  { Apply }
    'terminal' {
        $host.UI.RawUI.WindowTitle = 'DLSS5-NR-VKLayer update'
        try { Apply } catch { Write-Host "Update failed: $_" -ForegroundColor Red }
        Read-Host 'Press Enter to close'
    }
    'token' {
        $host.UI.RawUI.WindowTitle = 'DLSS5-NR-VKLayer: GitHub token'
        try { Set-Token } catch { Write-Host "Failed: $_" -ForegroundColor Red }
        Read-Host 'Press Enter to close'
    }
    'set' {
        switch ($Key) {
            'interval' { Set-Interval $Value }
            'repo'     { Set-Setting 'repo' $Value; Check }
            # Every commit needs a build; on Windows only releases have one.
            'follow'   { Set-Setting 'follow' 'releases'; Say 'Windows follows released versions only.' }
            default    { throw "unknown setting '$Key' (interval, repo)" }
        }
    }
    'status' { Status }
    default  { throw "unknown command '$Verb' (check, apply, terminal, token, set, status)" }
}
