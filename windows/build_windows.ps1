# OpenWXSDR for Windows 64-bit - build the program folder and the installer.
#
#   powershell -ExecutionPolicy Bypass -File windows\build_windows.ps1
#
# Needs: Python 3.12 x64 (python.org, "py" launcher), Inno Setup 6 (iscc.exe)
# for the installer. owxrx.exe + DLLs come prebuilt in windows\bin
# (rebuild them with windows/build_owxrx_win64.sh on Linux/WSL).
# Output: dist\OpenWXSDR\ (portable) and dist\OpenWXSDR-<version>-win64-setup.exe

param([switch]$SkipInstaller, [switch]$SkipTests)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

$Version = (Select-String -Path src\__init__.py -Pattern "__version__ = '([^']+)'").Matches[0].Groups[1].Value
Write-Host "OpenWXSDR $Version-win build"

if (-not (Test-Path windows\bin\owxrx.exe)) { throw "windows\bin\owxrx.exe missing (windows/build_owxrx_win64.sh)" }

# Virtual environment with the build requirements
if (-not (Test-Path .venv-win\Scripts\python.exe)) { py -3.12 -m venv .venv-win }
$Py = Join-Path $Root '.venv-win\Scripts\python.exe'
& $Py -m pip install --upgrade pip | Out-Null
& $Py -m pip install -r windows\requirements-windows.txt
if ($LASTEXITCODE -ne 0) { throw 'pip install failed' }

if (-not $SkipTests) {
    # pytest only for test_host_os.py; the other test_*.py are standalone scripts
    & $Py -m pytest -q testscripts\test_host_os.py
    if ($LASTEXITCODE -ne 0) { throw 'tests failed (test_host_os.py)' }
    $Passed = @(); $Failed = @()
    foreach ($f in Get-ChildItem testscripts\test_*.py | Where-Object Name -ne 'test_host_os.py') {
        $ErrorActionPreference = 'Continue'
        $out = & $Py $f.FullName 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        if ($code -eq 0) { Write-Host "PASS $($f.Name)"; $Passed += $f.Name }
        else {
            $last = ($out.Trim() -split "`r?`n")[-1]
            Write-Warning "FAIL $($f.Name) (exit $code): $last"; $Failed += $f.Name
        }
    }
    Write-Host "Test scripts: $($Passed.Count) passed, $($Failed.Count) failed"
    if ($Failed.Count) { Write-Warning "Failed (not fatal, several need Linux binaries or .cu8 recordings): $($Failed -join ', ')" }
    & windows\bin\owxrx.exe --list
}

# Program folder
& $Py -m PyInstaller --noconfirm --clean windows\openwxsdr.spec
if ($LASTEXITCODE -ne 0) { throw 'PyInstaller failed' }
Write-Host "Program folder: dist\OpenWXSDR"

if (-not $SkipInstaller) {
    $Iscc = @("${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe",
              "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe") | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $Iscc) { Write-Warning 'Inno Setup 6 not found: installer skipped (dist\OpenWXSDR runs as is)'; exit 0 }
    & $Iscc "/DAppVersion=$Version" windows\openwxsdr.iss
    if ($LASTEXITCODE -ne 0) { throw 'Inno Setup failed' }
    Get-ChildItem dist\OpenWXSDR-*-setup.exe | ForEach-Object { Write-Host "Installer: $($_.FullName)" }
}
