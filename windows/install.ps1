param(
    [string]$BuildDirectory,
    [switch]$Uninstall
)

$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this script in a 64-bit PowerShell window opened as administrator.'
}
if (-not [Environment]::Is64BitProcess) {
    throw 'Use 64-bit PowerShell.'
}
if (Get-Process -Name 'AndroidUsbCamera' -ErrorAction SilentlyContinue) {
    throw 'Exit AndroidUsbCamera before installing or uninstalling it. If it is in the notification area, use its Exit menu item.'
}

$destination = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'AndroidUsbCamera'
$dll = Join-Path $destination 'UsbCameraSource.dll'
$exe = Join-Path $destination 'AndroidUsbCamera.exe'
$registrar = Join-Path ([Environment]::SystemDirectory) 'regsvr32.exe'

function Invoke-CameraRegistration([switch]$Remove) {
    $arguments = @('/s')
    if ($Remove) { $arguments += '/u' }
    $arguments += '"' + $dll + '"'
    $process = Start-Process -FilePath $registrar -ArgumentList $arguments -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode -ne 0) {
        throw "Camera COM registration returned exit code $($process.ExitCode)."
    }
}

if ($Uninstall) {
    if (Test-Path -LiteralPath $dll) { Invoke-CameraRegistration -Remove }
    foreach ($file in @($dll, $exe)) {
        if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    }
    if ((Test-Path -LiteralPath $destination) -and -not (Get-ChildItem -LiteralPath $destination -Force)) {
        Remove-Item -LiteralPath $destination
    }
    Write-Output 'AndroidUsbCamera removed.'
    return
}

if (-not $PSBoundParameters.ContainsKey('BuildDirectory')) {
    $BuildDirectory = $PSScriptRoot
    $bundled = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist\windows'
    if ((-not (Test-Path -LiteralPath (Join-Path $BuildDirectory 'UsbCameraSource.dll') -PathType Leaf) -or
         -not (Test-Path -LiteralPath (Join-Path $BuildDirectory 'AndroidUsbCamera.exe') -PathType Leaf)) -and
        (Test-Path -LiteralPath $bundled -PathType Container)) {
        $BuildDirectory = $bundled
    }
}
$sourceDll = Join-Path $BuildDirectory 'UsbCameraSource.dll'
$sourceExe = Join-Path $BuildDirectory 'AndroidUsbCamera.exe'
foreach ($file in @($sourceDll, $sourceExe)) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing binary: $file" }
}
New-Item -ItemType Directory -Path $destination -Force | Out-Null
$null = & icacls.exe $destination /grant '*S-1-5-19:(OI)(CI)(RX)'
if ($LASTEXITCODE -ne 0) { throw 'Could not grant Camera Frame Server read access.' }
Copy-Item -LiteralPath $sourceDll -Destination $dll -Force
Copy-Item -LiteralPath $sourceExe -Destination $exe -Force
Invoke-CameraRegistration
Write-Output "Installed. Launch as your usual Windows user: $exe"
