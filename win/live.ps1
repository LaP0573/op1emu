# live.ps1 [-Ldr FILE] [-Disk DIR] [-Port 8020] [-ForkMs 8000] [-Open] [more live_server.py options]: the live view of
# the emulator at http://localhost:8020/ on Windows (live.sh's part).
# Builds op1emu.exe with win/build.ps1 when there is none, then serves the page until Ctrl-C. -Ldr is your firmware
# image (open-field's os.ldr), -Disk your disk folder (disk/ by default), -Open opens the page in the default browser.
# -ForkMs is the unit's time at which a session starts. It is 8000 here, not the server's 6000: the firmware works flat
# out for its first 7 s or so, and with no JIT that stretch runs under real time, so a session started at 6000 would
# show it as two slow seconds after every restart.
# Anything else goes to tools/live_server.py as it is (for example --dir FOLDER or --frames full).
param([string]$Ldr, [string]$Disk, [int]$Port = 8020, [int]$ForkMs = 8000, [switch]$Open,
      [Parameter(ValueFromRemainingArguments = $true)]$Rest)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

# a path given relative means the caller's folder: made whole before the folder changes
function Resolve-Given([string]$p) {
    if (-not $p) { return $null }
    if (-not [System.IO.Path]::IsPathRooted($p)) { $p = Join-Path (Get-Location).ProviderPath $p }
    $p = [System.IO.Path]::GetFullPath($p)
    # A folder's name loses the backslash at its end ("D:\" keeps its own): Windows PowerShell 5.1 hands a quoted
    # argument that ends in one to a program with the closing quote eaten, and the arguments after it run into it.
    if ($p.Length -gt 3) { $p = $p.TrimEnd('\') }
    return $p
}
$ldrFull = Resolve-Given $Ldr
$diskFull = Resolve-Given $Disk

Push-Location -LiteralPath $root
try {
    if (-not (Test-Path -LiteralPath 'op1emu.exe') -and -not (Test-Path -LiteralPath 'stable\op1emu.exe')) {
        & (Join-Path $PSScriptRoot 'build.ps1')
    }

    $l = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, $Port)
    try { $l.Start(); $l.Stop() }
    catch {
        Write-Host "something already listens on port $Port (the live view running?): open http://localhost:$Port/"
        exit 1
    }

    $py = $null; $pyArgs = @()
    if (Get-Command python -ErrorAction SilentlyContinue) { $py = 'python' }
    elseif (Get-Command py -ErrorAction SilentlyContinue) { $py = 'py'; $pyArgs = @('-3') }
    else { throw 'no Python found (install Python 3 and put it on PATH)' }

    if ($Open) {
        $null = Start-Job -ScriptBlock { param($u) Start-Sleep 4; Start-Process $u } -ArgumentList "http://localhost:$Port/"
    }

    $argv = @($pyArgs) + @('-I', 'tools/live_server.py', '--port', "$Port", '--fork-ms', "$ForkMs")
    if ($ldrFull) { $argv += @('--ldr', $ldrFull) }
    if ($diskFull) { $argv += @('--disk', $diskFull) }
    if ($Rest) { $argv += $Rest }
    & $py @argv
} finally { Pop-Location }
