# ONNX Runtime with the DirectML execution provider (any DX12 GPU: AMD, NVIDIA,
# Intel) into third_party/onnxruntime, laid out like the CPU zip (include/, lib/).
# The DirectML build still has the CPU provider, so it is a drop-in swap.
# A CPU-only install already there is kept as third_party/onnxruntime_cpu.
# Reconfigure CMake afterwards; the build copies the DLLs next to touchfc.exe.
param(
  [string]$OrtVersion = "1.20.1",
  [string]$DmlVersion = ""  # default: the version the ORT package asks for
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dl = Join-Path $root "third_party/downloads"
$dst = Join-Path $root "third_party/onnxruntime"
New-Item -ItemType Directory -Force $dl | Out-Null

function Get-Nupkg([string]$id, [string]$ver) {
  $file = Join-Path $dl "$id.$ver.zip"  # a nupkg; PowerShell 5.1 unzips only .zip names
  if (-not (Test-Path $file)) {
    Write-Host "downloading $id $ver"
    Invoke-WebRequest "https://www.nuget.org/api/v2/package/$id/$ver" -OutFile $file
  }
  $out = Join-Path $dl "$id.$ver"
  if (Test-Path $out) { Remove-Item -Recurse -Force $out }
  Expand-Archive -Path $file -DestinationPath $out
  return $out
}

$ort = Get-Nupkg "Microsoft.ML.OnnxRuntime.DirectML" $OrtVersion
if (-not $DmlVersion) {
  [xml]$spec = Get-Content (Get-ChildItem $ort -Filter *.nuspec | Select-Object -First 1).FullName
  $dep = $spec.package.metadata.dependencies.SelectNodes("//*[local-name()='dependency']") |
         Where-Object { $_.id -eq "Microsoft.AI.DirectML" } | Select-Object -First 1
  $DmlVersion = ($dep.version -replace '[\[\]\(\) ]', '').Split(',')[0]
}
$dml = Get-Nupkg "Microsoft.AI.DirectML" $DmlVersion

if ((Test-Path $dst) -and -not (Test-Path (Join-Path $dst "include/dml_provider_factory.h"))) {
  $bak = Join-Path $root "third_party/onnxruntime_cpu"
  if (Test-Path $bak) { Remove-Item -Recurse -Force $bak }
  Move-Item $dst $bak
  Write-Host "kept the CPU-only build as third_party/onnxruntime_cpu"
}
if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
New-Item -ItemType Directory -Force (Join-Path $dst "include"), (Join-Path $dst "lib") | Out-Null
Copy-Item (Join-Path $ort "build/native/include/*") (Join-Path $dst "include")
Copy-Item (Join-Path $ort "runtimes/win-x64/native/*") (Join-Path $dst "lib")
Copy-Item (Join-Path $dml "bin/x64-win/DirectML.dll") (Join-Path $dst "lib")
Set-Content (Join-Path $dst "VERSION_NUMBER") "$OrtVersion directml $DmlVersion"
Write-Host "ONNX Runtime $OrtVersion (DirectML $DmlVersion) in third_party/onnxruntime"
Get-ChildItem (Join-Path $dst "lib") | Select-Object Name, Length | Format-Table -AutoSize
