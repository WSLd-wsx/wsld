param([Parameter(Mandatory=$true)][string]$RuntimePackage,
      [Parameter(Mandatory=$true)][string]$RuntimeCatalog,
      [Parameter(Mandatory=$true)][string]$GuestAdapterCatalog,
      [ValidateSet('Community', 'Store')][string]$HostEdition = 'Community')
$ErrorActionPreference = 'Stop'
function Verify-Files([string]$Directory, $Files, [string[]]$Names) {
    $actualNames = @($Files.PSObject.Properties.Name | Sort-Object)
    if (($actualNames -join '|') -cne ((@($Names) | Sort-Object) -join '|')) { throw 'Unexpected runtime component set' }
    foreach ($name in $Names) {
        $file = Get-Item -LiteralPath (Join-Path $Directory $name) -Force
        $entry = $Files.$name
        if ($file.PSIsContainer -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
            $file.Length -lt 1 -or $file.Length -gt 268435456 -or $file.Length -ne $entry.bytes -or
            (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant() -cne $entry.sha256) {
            throw "Runtime component rejected: $name"
        }
    }
}
function Verify-Manifest([string]$Directory, [string]$Name, [string]$Expected) {
    $dir = Get-Item -LiteralPath $Directory -Force
    if (-not $dir.PSIsContainer -or ($dir.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'Unsafe runtime directory' }
    $file = Get-Item -LiteralPath (Join-Path $Directory $Name) -Force
    if ($file.PSIsContainer -or ($file.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $file.Length -gt 65536 -or
        (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant() -cne $Expected) { throw 'Runtime manifest mismatch' }
    return Get-Content -LiteralPath $file.FullName -Raw | ConvertFrom-Json
}
$runtime = Get-Content -LiteralPath $RuntimeCatalog -Raw | ConvertFrom-Json
if ($runtime.schema_version -ne 1 -or @($runtime.bundles).Count -ne 2) { throw 'Invalid Native catalog' }
$seen = @{}
foreach ($entry in $runtime.bundles) {
    $mode = $entry.mode
    if ($mode -notin @('zero-copy','staging-copy') -or $seen.ContainsKey($mode) -or $entry.manifest_sha256 -cnotmatch '^[0-9a-f]{64}$') { throw 'Invalid Native catalog entry' }
    $seen[$mode] = $true
    $dir = Join-Path $RuntimePackage "graphics\product\$mode"
    $manifest = Verify-Manifest $dir 'component-manifest.json' $entry.manifest_sha256
    if ($manifest.schema_version -ne 1 -or $manifest.kind -cne 'wsx-native-runtime' -or $manifest.mode -cne $mode -or
        $manifest.peer -cne 'linaro-virtio-msg' -or 'guest-bootstrap-v2' -cnotin $manifest.native_capabilities) { throw 'Invalid Native runtime declaration' }
    $required = @('wsx-native-host.exe','wsx-input-host.exe','libvirglrenderer-1.dll','libepoxy-0.dll')
    if ('sectionfs-multi-session-v1' -cin $manifest.native_capabilities -and
        ('sectionfs-v1' -cnotin $manifest.native_capabilities -or
         'session-profile-cwd-v1' -cnotin $manifest.native_capabilities)) {
        throw 'SectionFS concurrency requires SectionFS and isolated session profiles'
    }
    if ('sectionfs-v1' -cin $manifest.native_capabilities) {
        if ($mode -cne 'zero-copy' -or $manifest.owner_configuration_abi -ne 3) { throw 'Invalid SectionFS runtime' }
        $required += @('wsx-sectionfs-broker','wsx-sectionfs-relay','wsx-sectionfs-owner')
    }
    Verify-Files $dir $manifest.files $required
    # Inspect the verified executable bytes. A manifest claim cannot change its build edition.
    $hostImage = [IO.File]::ReadAllBytes((Join-Path $dir 'wsx-native-host.exe'))
    $storeHost = [Text.Encoding]::ASCII.GetString($hostImage).Contains('WSX_HOST_EDITION_STORE_V1')
    if ($storeHost -ne ($HostEdition -ceq 'Store')) {
        throw "$mode Native Host does not match the $HostEdition build edition"
    }
}
$adapters = Get-Content -LiteralPath $GuestAdapterCatalog -Raw | ConvertFrom-Json
if ($adapters.schema_version -ne 1 -or @($adapters.adapters).Count -notin @(2,3,4,5)) { throw 'Invalid Guest adapter catalog' }
$seen = @{}
foreach ($entry in $adapters.adapters) {
    $implementation = $entry.implementation
    if ($implementation -cnotin @('hyprland','plasma','mutter','cosmic','xfce') -or $seen.ContainsKey($implementation) -or $entry.manifest_sha256 -cnotmatch '^[0-9a-f]{64}$') { throw 'Invalid Guest adapter catalog entry' }
    $seen[$implementation] = $true
    $dir = Join-Path $RuntimePackage "guest-adapters\$implementation"
    $manifest = Verify-Manifest $dir 'manifest.json' $entry.manifest_sha256
    $files = if ($implementation -ceq 'mutter' -and $manifest.schema_version -eq 1) {
        @('device-view.py','drm-access.py','mutter-display.py','native-session.py','protocol.py','retirement.py','session-unit.py','wsx-guest.py','wsx-input-guest')
    } elseif ($implementation -cne 'mutter' -and $manifest.schema_version -eq 2) {
        @('wsx-guest')
    } else { throw 'Unsupported Guest adapter delivery schema' }
    if (-not (Test-Path -LiteralPath (Join-Path $RuntimePackage 'licenses\guest-adapters\rust-dependencies\DEPENDENCIES.txt') -PathType Leaf)) { throw 'Rust Guest dependency notices are missing' }
    if ($manifest.kind -cne 'wsx-guest-adapter' -or $manifest.protocol_major -ne 2 -or $manifest.implementation -cne $implementation) { throw 'Invalid Guest adapter declaration' }
    $actual = @((Get-ChildItem -LiteralPath $dir -Force).Name | Sort-Object)
    if (($actual -join '|') -cne ((@('manifest.json') + $files | Sort-Object) -join '|')) { throw 'Unexpected Guest adapter payload' }
    Verify-Files $dir $manifest.files $files
}
if (-not $seen.ContainsKey('hyprland') -or -not $seen.ContainsKey('plasma')) { throw 'Missing existing Guest adapters' }
Write-Output 'Native and Guest runtime catalogs and component bytes verified'
