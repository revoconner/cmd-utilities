# Store app update helper for machines without the Microsoft Store app.
# list            shows every Store signed app with installed and catalog versions
# upgrade         shows only the apps where the catalog version is newer
# upgrade --all   upgrades every app that has a newer catalog version
# upgrade <id>    upgrades one app, id may be a Store product id, a package family name or part of the name
# Versions come from the Store DisplayCatalog, which returns real package versions unlike the winget msstore source.
# Apps delivered as bundles are compared by bundle version, taken from the per user package repository in the registry.
# Upgrades go through winget install with the msstore source, the same path used for installs on this machine.
param(
    [Parameter(Position = 0)][string]$Command = 'help',
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest
)

$ErrorActionPreference = 'Stop'
$cachePath = Join-Path $PSScriptRoot 'wingetstore.cache.json'

# Store product ids that Windows Update will not deliver to this device, shown as Not applicable and skipped by upgrade --all.
# 9P2B8MCSVPLN Realtek Audio Control, the 2.x line is the companion app for a newer Realtek driver family than the one installed.
$ignore = @(
    '9P2B8MCSVPLN'
)
$market = [System.Globalization.RegionInfo]::CurrentRegion.TwoLetterISORegionName
$headers = @{ 'MS-CV' = 'wingetstore.0'; 'User-Agent' = 'wingetstore/1.0' }
$catalog = 'https://displaycatalog.mp.microsoft.com/v7.0/products'
$repo = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Appx\AppxAllUserStore\Applications'
$fullNameRx = '^(.+?)_(\d+\.\d+\.\d+\.\d+)_([^_]*)_([^_]*)_([a-z0-9]{13})$'
$os = [Environment]::OSVersion.Version

# Catalog MinVersion is a packed 64 bit version, major.minor.build.revision in 16 bits each.
function Test-MinVersion($packed) {
    if (-not $packed) { return $true }
    $v = [uint64]$packed
    $major = [int]($v -shr 48); $minor = [int](($v -shr 32) -band 0xFFFF); $build = [int](($v -shr 16) -band 0xFFFF)
    return (New-Object version $major, $minor, $build, 0) -le (New-Object version $os.Major, $os.Minor, $os.Build, 0)
}

function Load-Cache {
    if (Test-Path $cachePath) {
        $raw = Get-Content $cachePath -Raw | ConvertFrom-Json
        $h = @{}
        foreach ($p in $raw.PSObject.Properties) { $h[$p.Name] = $p.Value }
        return $h
    }
    return @{}
}

function Save-Cache($cache) {
    $cache | ConvertTo-Json | Set-Content $cachePath -Encoding UTF8
}

# Bundle versions from the bundle manifests under WindowsApps, keyed by the inner application package "name|version|arch".
# The catalog lists bundles by bundle version, which differs from the inner package version Get-AppxPackage reports.
function Get-LocalBundleVersions {
    $h = @{}
    $dirs = @(Get-ChildItem (Join-Path $env:ProgramFiles 'WindowsApps') -Directory -ErrorAction SilentlyContinue | Where-Object Name -match '_neutral_~_')
    foreach ($d in $dirs) {
        $m = Join-Path $d.FullName 'AppxMetadata\AppxBundleManifest.xml'
        if (-not (Test-Path $m)) { continue }
        try { [xml]$x = Get-Content $m -ErrorAction Stop } catch { continue }
        $bv = [version]$x.Bundle.Identity.Version
        foreach ($p in @($x.Bundle.Packages.Package | Where-Object Type -eq 'application')) {
            $key = "$($x.Bundle.Identity.Name)|$($p.Version)|$("$($p.Architecture)".ToLower())"
            if (-not $h.ContainsKey($key) -or $bv -gt $h[$key]) { $h[$key] = $bv }
        }
    }
    return $h
}

# Installed Store signed apps, one entry per package family, highest installed version wins.
function Get-InstalledStoreApps {
    $bundles = Get-LocalBundleVersions
    $pk = Get-AppxPackage | Where-Object { $_.SignatureKind -eq 'Store' -and -not $_.IsFramework -and -not $_.IsResourcePackage }
    $pk | Group-Object PackageFamilyName | ForEach-Object {
        $top = $_.Group | Sort-Object { [version]$_.Version } -Descending | Select-Object -First 1
        $arch = "$($top.Architecture)".ToLower()
        $key = "$($top.Name)|$($top.Version)|$arch"
        $isBundle = $bundles.ContainsKey($key)
        $installed = if ($isBundle) { $bundles[$key] } else { [version]$top.Version }
        [pscustomobject]@{ Name = $top.Name; PackageFamilyName = $top.PackageFamilyName; Installed = $installed; IsBundle = $isBundle; Arch = $arch }
    }
}

# Resolve a package family name to a Store product id, cached because the mapping never changes.
function Resolve-ProductId($pfn, $cache) {
    if ($cache.ContainsKey($pfn)) { return $cache[$pfn] }
    $url = "$catalog/lookup?alternateId=PackageFamilyName&value=$pfn&market=$market&languages=en-us,neutral&fieldsTemplate=Details"
    try {
        $r = Invoke-RestMethod $url -Headers $headers
        $id = if ($r.Products -and $r.Products.Count -gt 0) { $r.Products[0].ProductId } else { '' }
    } catch {
        $id = ''
    }
    $cache[$pfn] = $id
    return $id
}

# Catalog packages per product, keyed by product id. Only desktop or universal packages count, Xbox and other platforms are dropped.
function Get-CatalogPackages($ids) {
    $result = @{}
    for ($i = 0; $i -lt $ids.Count; $i += 20) {
        $chunk = $ids[$i..([Math]::Min($i + 19, $ids.Count - 1))]
        try {
            $r = Invoke-RestMethod "${catalog}?bigIds=$($chunk -join ',')&market=$market&languages=en-us,neutral" -Headers $headers
        } catch {
            Write-Warning "Catalog query failed for $($chunk -join ','): $($_.Exception.Message)"
            continue
        }
        foreach ($p in $r.Products) {
            $list = @()
            foreach ($sku in $p.DisplaySkuAvailabilities) {
                foreach ($x in $sku.Sku.Properties.Packages) {
                    if (-not $x.PackageFullName -or $x.PackageFullName -notmatch $fullNameRx) { continue }
                    $deps = @($x.PlatformDependencies | Where-Object { $_.PlatformName -in 'Windows.Desktop', 'Windows.Universal' })
                    if ($x.PlatformDependencies -and $deps.Count -eq 0) { continue }
                    if ($deps.Count -gt 0 -and -not ($deps | Where-Object { Test-MinVersion $_.MinVersion })) { continue }
                    $list += [pscustomobject]@{ Family = "$($matches[1])_$($matches[5])"; Version = [version]$matches[2]; IsBundle = ($matches[3] -eq 'neutral' -and $matches[4] -eq '~'); Arch = @($x.Architectures | ForEach-Object { "$_".ToLower() }); Rank = [int]$x.PackageRank }
                }
            }
            $result[$p.ProductId] = @{ Title = $p.LocalizedProperties[0].ProductTitle; Packages = $list }
        }
    }
    return $result
}

# Newest catalog package that matches the installed package family, bundle-ness and architecture.
# The Store orders packages by PackageRank, and some apps changed version scheme over time, so rank decides.
# Returns the available version and whether it is newer than what is installed.
function Get-AvailableVersion($app, $packages) {
    $match = @($packages | Where-Object { $_.Family -eq $app.PackageFamilyName -and $_.IsBundle -eq $app.IsBundle -and ($_.Arch.Count -eq 0 -or $_.Arch -contains $app.Arch -or $_.Arch -contains 'neutral' -or $app.IsBundle) })
    if ($match.Count -eq 0) { return $null }
    $top = $match | Sort-Object Rank, Version -Descending | Select-Object -First 1
    $current = $match | Where-Object { $_.Version -eq $app.Installed } | Sort-Object Rank -Descending | Select-Object -First 1
    $newer = if ($current) { $top.Rank -gt $current.Rank } else { $top.Version -gt $app.Installed }
    return @{ Version = $top.Version; Newer = $newer }
}

function Get-Report {
    $cache = Load-Cache
    $apps = @(Get-InstalledStoreApps)
    Write-Host "Resolving $($apps.Count) Store apps against the catalog for market $market..."
    foreach ($a in $apps) { $a | Add-Member ProductId (Resolve-ProductId $a.PackageFamilyName $cache) }
    Save-Cache $cache
    $ids = @($apps | Where-Object ProductId | Select-Object -ExpandProperty ProductId -Unique)
    $cat = Get-CatalogPackages $ids
    foreach ($a in $apps) {
        $avail = $null
        $title = $a.Name
        if ($a.ProductId -and $cat.ContainsKey($a.ProductId)) {
            $title = $cat[$a.ProductId].Title
            $avail = Get-AvailableVersion $a $cat[$a.ProductId].Packages
        }
        $status = if (-not $a.ProductId) { 'Not in Store catalog' } elseif ($ignore -contains $a.ProductId) { 'Not applicable to this device' } elseif (-not $avail) { 'No version data' } elseif ($avail.Newer) { 'Upgrade available' } else { 'Up to date' }
        [pscustomobject]@{ Name = $title; Id = $a.ProductId; PackageFamilyName = $a.PackageFamilyName; Installed = $a.Installed; Available = $(if ($avail) { $avail.Version }); Status = $status }
    }
}

# winget reports success whenever InstallService completes the work item, even when Windows Update found nothing applicable.
# So the installed version is re-read afterwards and the Store log is checked for the applicability verdict.
function Invoke-Upgrade($row) {
    Write-Host "Upgrading $($row.Name) [$($row.Id)] $($row.Installed) to $($row.Available)"
    $before = (Get-AppxPackage | Where-Object PackageFamilyName -eq $row.PackageFamilyName | Sort-Object { [version]$_.Version } -Descending | Select-Object -First 1).Version
    $start = Get-Date
    & winget install --id $row.Id --source msstore --force --accept-package-agreements --accept-source-agreements
    if ($LASTEXITCODE -ne 0) { Write-Warning "winget exited with $LASTEXITCODE for $($row.Id)"; return }
    $after = (Get-AppxPackage | Where-Object PackageFamilyName -eq $row.PackageFamilyName | Sort-Object { [version]$_.Version } -Descending | Select-Object -First 1).Version
    if ($after -ne $before) { Write-Host "Installed package changed $before to $after"; return }
    $verdict = Get-WinEvent -FilterHashtable @{ LogName = 'Microsoft-Windows-Store/Operational'; StartTime = $start } -ErrorAction SilentlyContinue | Where-Object { $_.Message -match 'No applicable packages|WU scan found 0 packages' } | Select-Object -First 1
    if ($verdict) {
        Write-Warning "Nothing changed. Windows Update reported no applicable package for $($row.Id) on this device, so the catalog version $($row.Available) is not offered to this machine."
    } else {
        Write-Warning "Nothing changed. Installed package is still $after. Check the Microsoft-Windows-Store/Operational log for product $($row.Id)."
    }
}

switch ($Command.ToLower()) {
    'list' {
        Get-Report | Sort-Object Status, Name | Format-Table Name, Id, Installed, Available, Status -AutoSize
    }
    'upgrade' {
        $report = @(Get-Report)
        $upgradable = @($report | Where-Object Status -eq 'Upgrade available')
        if (-not $Rest -or $Rest.Count -eq 0) {
            if ($upgradable.Count -eq 0) { 'No Store app upgrades available.'; break }
            $upgradable | Sort-Object Name | Format-Table Name, Id, Installed, Available -AutoSize
            "$($upgradable.Count) upgrade(s) available."
            break
        }
        if ($Rest[0] -eq '--all') {
            if ($upgradable.Count -eq 0) { 'No Store app upgrades available.'; break }
            foreach ($row in $upgradable) { Invoke-Upgrade $row }
            break
        }
        $needle = $Rest[0]
        $hit = @($report | Where-Object { $_.Id -eq $needle -or $_.PackageFamilyName -eq $needle -or $_.Name -like "*$needle*" })
        if ($hit.Count -eq 0) { Write-Warning "No installed Store app matches '$needle'."; break }
        if ($hit.Count -gt 1) { Write-Warning "'$needle' matches more than one app, use the Id:"; $hit | Format-Table Name, Id, Installed, Available, Status -AutoSize; break }
        if ($hit[0].Status -ne 'Upgrade available') { "$($hit[0].Name) [$($hit[0].Id)] is $($hit[0].Status.ToLower()) ($($hit[0].Installed))."; break }
        Invoke-Upgrade $hit[0]
    }
    default {
        'usage: wingetstore list | upgrade | upgrade --all | upgrade <id or name>'
    }
}
