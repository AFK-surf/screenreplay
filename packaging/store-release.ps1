param(
    [string]$Version = '',
    [string]$PackagePath = '',
    [string]$Viewer = '',
    [string]$NotesEn = '',
    [string]$NotesZh = '',
    [switch]$Submit,
    [switch]$Watch,
    [string]$KitDir = (Join-Path $env:USERPROFILE '.local\share\msstore-release')
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$productId = '9PCZQK5BVPC6'
$identityName = 'pengx17.ScreenReplay'

if (-not $Version) {
    $verMatch = Select-String -Path (Join-Path $repo 'src\about.pion') -Pattern '^let app_version : String = "([^"]+)"'
    if (-not $verMatch) { throw 'Could not read app_version from src/about.pion; pass -Version.' }
    $Version = "$($verMatch.Matches[0].Groups[1].Value).0"
}
if ($Version -notmatch '^\d+\.\d+\.\d+\.0$') {
    if ($Version -match '^\d+\.\d+\.\d+$') { $Version = "$Version.0" }
    else { throw "Version must be x.y.z or x.y.z.0 (got '$Version')." }
}
$shortVersion = ($Version.Split('.')[0..2] -join '.')

$pcStore = Join-Path $KitDir 'pc-store.cjs'
$watchStore = Join-Path $KitDir 'watch-store.ps1'
if (-not (Test-Path -LiteralPath $pcStore)) {
    throw "Shared Partner Center release kit not found at '$pcStore'."
}

if (-not $PackagePath) {
    if (-not $Viewer) { $Viewer = Join-Path $repo 'out' }
    if (-not (Test-Path -LiteralPath (Join-Path $Viewer 'ScreenReplayViewer.exe'))) {
        throw "ScreenReplayViewer.exe not found in '$Viewer'. Build viewer first or pass -PackagePath."
    }
    & (Join-Path $PSScriptRoot 'pack-msix.ps1') -Viewer $Viewer -Version $Version
    $PackagePath = Join-Path $repo "out-msix\ScreenReplay_${Version}_x64.msix"
}

& (Join-Path $PSScriptRoot 'test-msix.ps1') -PackagePath $PackagePath -ExpectedVersion $Version

$listingPath = Join-Path $PSScriptRoot 'store\listing.md'
if ((-not $NotesEn -or -not $NotesZh) -and (Test-Path -LiteralPath $listingPath)) {
    $listing = Get-Content -LiteralPath $listingPath -Raw -Encoding utf8
    if (-not $NotesEn -and $listing -match "\*\*What's new in this version \(([^)]+)\):\*\*\s*(.+)") {
        if ($Matches[1] -eq $shortVersion) { $NotesEn = $Matches[2].Trim() }
    }
    if (-not $NotesZh -and $listing -match "\*\*此版本新增内容（([^）]+)）：\*\*\s*(.+)") {
        if ($Matches[1] -eq $shortVersion) { $NotesZh = $Matches[2].Trim() }
    }
}

$tempFiles = @()
try {
    function Resolve-NotesArg([string]$value) {
        if (-not $value) { return '' }
        if (Test-Path -LiteralPath $value -PathType Leaf) { return (Resolve-Path -LiteralPath $value).Path }
        $tmp = [IO.Path]::GetTempFileName()
        [IO.File]::WriteAllText($tmp, $value, [Text.UTF8Encoding]::new($false))
        $script:tempFiles += $tmp
        return $tmp
    }

    $enFile = Resolve-NotesArg $NotesEn
    $zhFile = Resolve-NotesArg $NotesZh

    $nodeArgs = @(
        $pcStore, 'publish',
        '--product', $productId,
        '--package', (Resolve-Path -LiteralPath $PackagePath).Path,
        '--version', $Version,
        '--auto-publish'
    )
    if ($enFile) { $nodeArgs += @('--notes-en', $enFile) }
    if ($zhFile) { $nodeArgs += @('--notes-zh', $zhFile) }
    if ($Submit) { $nodeArgs += '--submit' }

    & node @nodeArgs
    if ($LASTEXITCODE -ne 0) { throw "pc-store.cjs exited with $LASTEXITCODE." }

    if ($Watch) {
        & $watchStore -ProductId $productId -IdentityName $identityName -Version $Version
        if ($LASTEXITCODE -ne 0) { throw "watch-store.ps1 exited with $LASTEXITCODE." }
    }
}
finally {
    foreach ($f in $tempFiles) { Remove-Item -LiteralPath $f -Force -ErrorAction SilentlyContinue }
}
