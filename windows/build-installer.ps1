param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [string]$OutputPath = (Join-Path $PWD 'AndroidUsbCamera-Setup.msi'),
    [string]$Wix = 'wix'
)

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath $BuildDirectory).Path
$destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputPath)
$archive = Join-Path $PSScriptRoot 'VBCABLE_Driver_Pack46.zip'
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne 'BC44E8974191A5A2427D6C979E2DAB08DBB09925F3F435DFA2F0BA3E45B6EB90') {
    throw 'Unexpected VB-CABLE package. Verify the official download.'
}
$cable = Join-Path $source 'VB-CABLE'
Expand-Archive -LiteralPath $archive -DestinationPath $cable -Force
$setup = Join-Path $cable 'VBCABLE_Setup_x64.exe'
if ((Get-AuthenticodeSignature -LiteralPath $setup).Status -ne 'Valid') {
    throw 'VB-CABLE setup signature validation failed.'
}
& $Wix build -arch x64 -d "CableDir=$cable" -d "BuildDir=$source" -pdbtype none -o $destination (Join-Path $PSScriptRoot 'installer.wxs')
if ($LASTEXITCODE -ne 0) {
    throw "WiX failed to build the installer (exit $LASTEXITCODE)."
}
