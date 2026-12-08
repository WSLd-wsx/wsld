param(
    [Parameter(Mandatory)][string]$Root, [Parameter(Mandatory)][string]$Evidence,
    [Parameter(Mandatory)][string]$Package, [Parameter(Mandatory)][string]$Service,
    [Parameter(Mandatory)][string]$Venus, [Parameter(Mandatory)][string]$RuntimeZip,
    [Parameter(Mandatory)][string]$KernelEvidence, [Parameter(Mandatory)][string]$KernelLinks,
    [Parameter(Mandatory)][string]$Source, [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$HostTag, [Parameter(Mandatory)][string]$KernelTag
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$actualSource = git -C $repo rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $actualSource -cne $Source) { throw 'Community source does not match the selected commit' }
$dirty = git -C $repo status --porcelain --untracked-files=no
if ($LASTEXITCODE -ne 0 -or $dirty) { throw 'Community build requires a clean tracked checkout' }
$HostAsset = Split-Path $RuntimeZip -Leaf
$HostDigest = (Get-FileHash -LiteralPath $RuntimeZip -Algorithm SHA256).Hash.ToLowerInvariant()
$env:WSX_SERVICE_IMAGE_SHA256 = (Get-FileHash -LiteralPath "$service/wsx-service-rootfs.tar" -Algorithm SHA256).Hash.ToLowerInvariant()
$env:TAURI_CONFIG = @{version = $Version} | ConvertTo-Json -Compress
& "$PSScriptRoot/build-community-slice.ps1" -Evidence $evidence -RuntimePackage "$root/runtime" -RuntimeCatalog "$root/runtime-catalog.json" -GuestAdapterCatalog "$root/guest-adapter-catalog.json"
$versionInfo = (Get-Item -LiteralPath "$evidence/package/wsxdesk.exe").VersionInfo
if ($versionInfo.ProductVersion -cne $Version -or $versionInfo.FileVersion -cne $Version) {
  throw 'Community executable version differs from the selected release version'
}
& "$PSScriptRoot/package-community-slice.ps1" -ExecutablePackage "$evidence/package" -RuntimePackage "$root/runtime" -GuiNotices "$evidence/gui-notices" -Output $package -KernelSourceLinks $KernelLinks -ServiceImageDirectory $service -GuestVenusDirectory $Venus
Copy-Item "$package/wsx-community-slice.zip" "$package/wsx-community-windows-x64.zip"
$zip = [IO.Compression.ZipFile]::OpenRead("$package/wsx-community-windows-x64.zip")
try {
  $executables = @($zip.Entries | Where-Object { $_.FullName -match '^[^/]+\.exe$' } | ForEach-Object { $_.FullName } | Sort-Object)
  if (($executables -join ',') -cne 'wsld.exe,wsx.exe,wsxdesk.exe') {
    throw "Unexpected community ZIP executables: $($executables -join ', ')"
  }
  $serviceEntry = $zip.GetEntry('service/wsx-service-rootfs.tar')
  if ($null -eq $serviceEntry) { throw 'Community ZIP is missing the WSX-Service image' }
  Write-Output "WSX-Service image in Windows ZIP: $($serviceEntry.CompressedLength) bytes"
} finally { $zip.Dispose() }
$hash = (Get-FileHash "$package/wsx-community-windows-x64.zip" -Algorithm SHA256).Hash.ToLowerInvariant()
Copy-Item $KernelEvidence "$package/kernel-source-evidence.zip"
python "$PSScriptRoot/assemble-community-materials.py" --package "$package/wsx-community-windows-x64.zip" --runtime $RuntimeZip --kernel-evidence "$package/kernel-source-evidence.zip" --source $repo --service-image-directory $service --output "$package/wsx-community-materials.zip"
if ($LASTEXITCODE -ne 0) { throw 'Community component material verification failed' }
python "$PSScriptRoot/community-mpl-sources.py" verify --lock "$repo/community/Cargo.lock" --tree "$evidence/mpl-dependency-tree.txt" --package "$package/wsx-community-windows-x64.zip" --materials "$package/wsx-community-materials.zip"
if ($LASTEXITCODE -ne 0) { throw 'MPL dependency source verification failed' }
$materialsHash = (Get-FileHash "$package/wsx-community-materials.zip" -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText("$package/SHA256SUMS", "$hash  wsx-community-windows-x64.zip`n$materialsHash  wsx-community-materials.zip`n")
python "$PSScriptRoot/audit-community-package.py" "$package/wsx-community-windows-x64.zip" "$package/community-audit.json" --kernel-evidence "$package/kernel-source-evidence.zip" --require-egl-modifier --require-guest-venus
if ($LASTEXITCODE -ne 0) { throw 'Community package evidence audit failed' }
"Community version: $Version`nSource commit: $Source`nRuntime release: $HostTag asset $HostAsset`nRuntime SHA-256: $HostDigest`nKernel modules: $KernelTag`nWSX-Service image SHA-256: $env:WSX_SERVICE_IMAGE_SHA256`nZIP SHA-256: $hash" | Set-Content "$package/build-provenance.txt"
