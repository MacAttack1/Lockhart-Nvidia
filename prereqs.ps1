<#
  prereqs.ps1 - checks everything Lockhart needs on this PC and installs whatever is missing.

  Double-click prereqs.bat (or run this in PowerShell). It asks for administrator rights.
  Safe to run again at any time: things already installed are only checked (and updated
  where an update is available).

  Installs, using winget (Windows Package Manager) where possible:
    - Visual Studio 2022 Community with "Desktop development with C++" (includes CMake)
    - Git for Windows
    - Microsoft Visual C++ 2015-2022 Redistributable (x64)
    - Microsoft GameInput redistributable
    - Gaming Services and the Xbox app (Microsoft Store)
  Checks: Windows version, page file setting.
#>
param([switch]$NoPause)

$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'

# ---------------------------------------------------------------- run as administrator
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "Asking for administrator rights..."
    Start-Process powershell.exe -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    exit
}

$results = New-Object System.Collections.Generic.List[object]
function Add-Result($name, $status, $note) {
    $results.Add([pscustomobject]@{ Item = $name; Status = $status; Note = $note })
}
function Section($text) { Write-Host ""; Write-Host "== $text" -ForegroundColor Cyan }
function Ok($text) { Write-Host "   OK      $text" -ForegroundColor Green }
function Todo($text) { Write-Host "   MISSING $text" -ForegroundColor Yellow }
function Bad($text) { Write-Host "   PROBLEM $text" -ForegroundColor Red }

$winget = Get-Command winget.exe -ErrorAction SilentlyContinue
$wingetArgs = @('--accept-package-agreements', '--accept-source-agreements')

function Invoke-Winget([string[]]$wgArgs) {
    if (-not $winget) { return $false }
    Write-Host "           winget $($wgArgs -join ' ')" -ForegroundColor DarkGray
    & $winget.Source @wgArgs @wingetArgs | Out-Host
    return $true
}

# Generic: test -> install if missing -> test again. Never trusts installer exit codes.
function Ensure($name, [scriptblock]$test, [scriptblock]$install, [scriptblock]$update, $manual) {
    Section $name
    if (& $test) {
        Ok "already installed"
        if ($update) { & $update | Out-Null }
        Add-Result $name 'OK' ''
        return
    }
    Todo "installing..."
    & $install | Out-Null
    if (& $test) {
        Ok "installed"
        Add-Result $name 'INSTALLED' ''
    } else {
        Bad "could not install automatically. $manual"
        Add-Result $name 'PROBLEM' $manual
    }
}

Write-Host "Lockhart prerequisites" -ForegroundColor White
Write-Host "Large downloads ahead if things are missing (Visual Studio is several GB). Keep this window open."

# ---------------------------------------------------------------- Windows version
Section "Windows version"
$build = [int](Get-CimInstance Win32_OperatingSystem).BuildNumber
if ($build -ge 17134) { Ok "build $build"; Add-Result 'Windows 10 1803+' 'OK' "build $build" }
else { Bad "build $build - Lockhart needs Windows 10 version 1803 (build 17134) or newer"; Add-Result 'Windows 10 1803+' 'PROBLEM' 'update Windows' }

# ---------------------------------------------------------------- winget
Section "Windows Package Manager (winget)"
if ($winget) {
    Ok $winget.Source
} else {
    Bad "winget not found. Install 'App Installer' from the Microsoft Store, then run this script again."
    Start-Process "ms-windows-store://pdp/?productid=9NBLGGH4NNS1"
    Add-Result 'winget' 'PROBLEM' 'install App Installer from the Store, rerun'
}

# ---------------------------------------------------------------- Visual Studio 2022 + C++
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
function Get-VSWithCpp {
    if (-not (Test-Path $vswhere)) { return $null }
    $p = & $vswhere -latest -products * -version '[17.0,18.0)' `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.Component.VC.CMake.Project `
        -property installationPath 2>$null
    if ($p) { return ($p | Select-Object -First 1) }
    return $null
}
function Get-VSAny {
    if (-not (Test-Path $vswhere)) { return $null }
    $p = & $vswhere -latest -products * -version '[17.0,18.0)' -property installationPath 2>$null
    if ($p) { return ($p | Select-Object -First 1) }
    return $null
}
Ensure 'Visual Studio 2022 with C++ (and CMake)' { [bool](Get-VSWithCpp) } {
    $existing = Get-VSAny
    $setup = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\setup.exe'
    if ($existing -and (Test-Path $setup)) {
        # Visual Studio 2022 is installed but without the C++ workload: add it.
        Write-Host "           adding C++ workload to $existing" -ForegroundColor DarkGray
        Start-Process -FilePath $setup -Wait -ArgumentList @(
            'modify', '--installPath', "`"$existing`"",
            '--add', 'Microsoft.VisualStudio.Workload.NativeDesktop', '--includeRecommended',
            '--passive', '--norestart')
    } else {
        Invoke-Winget @('install', '--id', 'Microsoft.VisualStudio.2022.Community', '-e', '--override',
            '--wait --passive --norestart --add Microsoft.VisualStudio.Workload.NativeDesktop --includeRecommended')
    }
} $null 'Install Visual Studio 2022 Community and tick "Desktop development with C++": https://visualstudio.microsoft.com/vs/community/'

# ---------------------------------------------------------------- Git
function Test-Git {
    if (Get-Command git.exe -ErrorAction SilentlyContinue) { return $true }
    return (Test-Path (Join-Path $env:ProgramFiles 'Git\cmd\git.exe'))
}
Ensure 'Git for Windows' { Test-Git } {
    Invoke-Winget @('install', '--id', 'Git.Git', '-e', '--silent')
} $null 'Download from https://git-scm.com/download/win'

# ---------------------------------------------------------------- Visual C++ redistributable
function Test-VCRedist {
    $k = 'HKLM:\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64'
    $v = Get-ItemProperty -Path $k -ErrorAction SilentlyContinue
    return ($v -and $v.Installed -eq 1)
}
Ensure 'Visual C++ 2015-2022 Redistributable (x64)' { Test-VCRedist } {
    Invoke-Winget @('install', '--id', 'Microsoft.VCRedist.2015+.x64', '-e', '--silent')
} {
    # The game may need a newer runtime than an old install: update if one is available.
    Invoke-Winget @('upgrade', '--id', 'Microsoft.VCRedist.2015+.x64', '-e', '--silent')
} 'Download "vc_redist.x64.exe" from https://aka.ms/vs/17/release/vc_redist.x64.exe'

# ---------------------------------------------------------------- GameInput
function Test-GameInput {
    return (Test-Path (Join-Path $env:WINDIR 'System32\GameInput.dll'))
}
Ensure 'Microsoft GameInput' { Test-GameInput } {
    Invoke-Winget @('install', '--id', 'Microsoft.GameInput', '-e', '--silent')
} {
    Invoke-Winget @('upgrade', '--id', 'Microsoft.GameInput', '-e', '--silent')
} 'Run "winget install Microsoft.GameInput" in an administrator terminal'

# ---------------------------------------------------------------- Gaming Services + Xbox app
function Test-GamingServices {
    $pkg = Get-AppxPackage -Name 'Microsoft.GamingServices' -ErrorAction SilentlyContinue
    $dll = Join-Path $env:WINDIR 'System32\xgameruntime.dll'
    return ($pkg -and (Test-Path $dll))
}
Ensure 'Gaming Services (provides xgameruntime.dll)' { Test-GamingServices } {
    $null = Invoke-Winget @('install', '--id', '9MWPM2CQNLHN', '--source', 'msstore')
    if (-not (Test-GamingServices)) {
        Write-Host "           opening the Microsoft Store page - click Get/Install there" -ForegroundColor DarkGray
        Start-Process 'ms-windows-store://pdp/?productid=9MWPM2CQNLHN'
        Read-Host "           Press Enter here once Gaming Services has finished installing"
    }
} $null 'Open the Microsoft Store, search "Gaming Services", install it, then restart'

Ensure 'Xbox app' { [bool](Get-AppxPackage -Name 'Microsoft.GamingApp' -ErrorAction SilentlyContinue) } {
    $null = Invoke-Winget @('install', '--id', '9MV0B5HZVK9Z', '--source', 'msstore')
    if (-not (Get-AppxPackage -Name 'Microsoft.GamingApp' -ErrorAction SilentlyContinue)) {
        Start-Process 'ms-windows-store://pdp/?productid=9MV0B5HZVK9Z'
        Read-Host "           Press Enter here once the Xbox app has finished installing"
    }
} $null 'Install "Xbox" from the Microsoft Store'

# ---------------------------------------------------------------- page file
Section "Page file"
$cs = Get-CimInstance Win32_ComputerSystem
$ramGB = [math]::Round($cs.TotalPhysicalMemory / 1GB, 1)
if ($cs.AutomaticManagedPagefile) {
    Ok "system managed (RAM $ramGB GB)"
    Add-Result 'Page file' 'OK' "system managed, RAM $ramGB GB"
} else {
    Todo "page file is set manually (RAM $ramGB GB). The game reserves a lot of memory."
    $answer = Read-Host "           Switch it to 'System managed'? Takes effect after a restart. (y/n)"
    if ($answer -match '^[yY]') {
        Set-CimInstance -InputObject $cs -Property @{ AutomaticManagedPagefile = $true } -ErrorAction SilentlyContinue
        if ((Get-CimInstance Win32_ComputerSystem).AutomaticManagedPagefile) {
            Ok "set to system managed (restart needed)"
            Add-Result 'Page file' 'CHANGED' 'restart needed'
        } else {
            Bad "could not change it; set it in System Properties > Advanced > Performance > Virtual memory"
            Add-Result 'Page file' 'PROBLEM' 'set to System managed manually'
        }
    } else {
        Add-Result 'Page file' 'NOTE' 'manual page file kept'
    }
}

# ---------------------------------------------------------------- summary
Section "Summary"
$results | Format-Table -AutoSize | Out-Host
$problems = @($results | Where-Object { $_.Status -eq 'PROBLEM' }).Count
$installed = @($results | Where-Object { $_.Status -in @('INSTALLED', 'CHANGED') }).Count
if ($problems -eq 0) {
    Write-Host "Everything Lockhart needs is in place." -ForegroundColor Green
} else {
    Write-Host "$problems item(s) need attention - see the notes above." -ForegroundColor Yellow
}
if ($installed -gt 0) {
    Write-Host "Things were installed or changed: restart the PC before building." -ForegroundColor Yellow
}
Write-Host "Then open the Xbox app once and sign in, and continue with BUILD-AND-RUN.md step 3."
if (-not $NoPause) { Read-Host "Press Enter to close" | Out-Null }
