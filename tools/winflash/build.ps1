
#requires -Version 7.2
[CmdletBinding()]
param(
 [Parameter(Mandatory)][string]$Xapp,
 [Parameter(Mandatory)][string]$PackageMetadata,
 [Parameter(Mandatory)][string]$OutputDirectory,
 [string]$CacheDirectory
)
$ErrorActionPreference='Stop'
$root=(Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$xfile=(Resolve-Path -LiteralPath $Xapp).Path
$meta=Get-Content -Raw -LiteralPath $PackageMetadata | ConvertFrom-Json
$sdk=Get-Content -Raw -LiteralPath (Join-Path $root 'sdk.json') | ConvertFrom-Json
if((Get-FileHash -LiteralPath $xfile).Hash -ine $meta.sha256 -or
 $meta.manifest.app_id -ne '0x1001' -or [int]$meta.manifest.app_version -lt 1 -or
 $meta.profile -ne $sdk.profile.profile_id -or $meta.runtime_sha256 -ne $sdk.runtime_sha256){
 throw 'XAPP and package.json do not match the SDK.'
}
$ver=[int]$meta.manifest.app_version
$base=[IO.Path]::GetFullPath($OutputDirectory)
[IO.Directory]::CreateDirectory($base)|Out-Null
if(!$CacheDirectory){$CacheDirectory=Join-Path $base 'dependency-cache'}
$cache=[IO.Path]::GetFullPath($CacheDirectory)
[IO.Directory]::CreateDirectory($cache)|Out-Null
$name="tinySpec-catxuan-v$ver-win-x64"
$bundle=Join-Path $base $name
$zip=$bundle+'.zip'
if((Test-Path -LiteralPath $bundle) -or (Test-Path -LiteralPath $zip)){throw 'Output already exists; choose a fresh directory.'}
[IO.Directory]::CreateDirectory($bundle)|Out-Null
$py=Join-Path $bundle 'python'
$vendor=Join-Path $bundle 'vendor'
$toolDir=Join-Path $bundle 'tools'
[IO.Directory]::CreateDirectory($toolDir)|Out-Null
[IO.Directory]::CreateDirectory($vendor)|Out-Null
$lock=Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'dependencies.json')|ConvertFrom-Json
Add-Type -AssemblyName System.IO.Compression.FileSystem
foreach($asset in $lock){
 $u=[uri]$asset.Url
 if($u.Scheme -cne 'https' -or $u.Host -notin @('www.python.org','files.pythonhosted.org') -or
    $asset.Name -notmatch '^[A-Za-z0-9_.-]+\.(zip|whl)$' -or $asset.Sha -notmatch '^[0-9a-f]{64}$'){throw 'Invalid dependency manifest.'}
 $assetFile=Join-Path $cache $asset.Name
 if(!(Test-Path -LiteralPath $assetFile)){Invoke-WebRequest -Uri $u -OutFile $assetFile}
 if((Get-FileHash -LiteralPath $assetFile).Hash -ine $asset.Sha){throw "Dependency SHA-256 mismatch: $($asset.Name)"}
 if($asset.Name -like 'python-*-embed-amd64.zip'){
  [IO.Compression.ZipFile]::ExtractToDirectory($assetFile,$py)
 }else{
  [IO.Compression.ZipFile]::ExtractToDirectory($assetFile,$vendor)
 }
}
$pth=@(Get-ChildItem -LiteralPath $py -Filter 'python*._pth' -File)
if($pth.Count -ne 1){throw 'Unexpected embedded Python layout'}
$std=Join-Path $py ($pth[0].BaseName+'.zip')
if(!(Test-Path -LiteralPath $std)){throw 'Python standard library is missing'}
$pathEntries=@([IO.Path]::GetFileName($std),'.','..\tools','..\vendor')
[IO.File]::WriteAllLines($pth[0].FullName,$pathEntries,[Text.Encoding]::ASCII)
foreach($n in @('device.py','app_pack.py','wire.py','winflash.py')){
 Copy-Item -LiteralPath (Join-Path $root "tools\$n") -Destination $toolDir
}
foreach($n in @('sdk.json','LICENSE')){
 Copy-Item -LiteralPath (Join-Path $root $n) -Destination $bundle
}
foreach($n in @('Flash-TinySpec.cmd','README.zh-CN.txt','dependencies.json')){
 Copy-Item -LiteralPath (Join-Path $PSScriptRoot $n) -Destination $bundle
}
$packName="hello-v$ver-zh.xapp"
Copy-Item -LiteralPath $xfile -Destination (Join-Path $bundle $packName)
@{file=$packName;sha256=$meta.sha256.ToLowerInvariant();app_version=$ver}|ConvertTo-Json|
 Set-Content -LiteralPath (Join-Path $bundle 'winflash-package.json') -Encoding utf8NoBOM
& (Join-Path $py 'python.exe') -X utf8 (Join-Path $toolDir 'winflash.py') --self-test
if($LASTEXITCODE -ne 0){throw 'Packaged self-test failed.'}
[IO.Compression.ZipFile]::CreateFromDirectory($bundle,$zip,[IO.Compression.CompressionLevel]::Optimal,$true)
$sum=(Get-FileHash -LiteralPath $zip).Hash.ToLowerInvariant()
Set-Content -LiteralPath (Join-Path $base 'SHA256SUMS.txt') -Value "$sum  $([IO.Path]::GetFileName($zip))" -Encoding ascii
Write-Output "Package: $zip"

