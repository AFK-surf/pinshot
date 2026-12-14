param(
    [string]$Version = '',
    [string]$PackagePath = '',
    [string]$Exe = '',
    [switch]$FromGitHubRelease,
    [string]$NotesEn = '',
    [string]$NotesZh = '',
    [switch]$Submit,
    [switch]$Watch,
    [string]$KitDir = (Join-Path $env:USERPROFILE '.local\share\msstore-release')
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$productId = '9PG140MHXTBM'
$identityName = 'pengx17.PinShot'

if (-not $Version) {
    $verMatch = Select-String -Path (Join-Path $repo 'src\main.pion') -Pattern '^let app_version : String = "([^"]+)"'
    if (-not $verMatch) { throw 'Could not read app_version from src/main.pion; pass -Version.' }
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
    if ($FromGitHubRelease) {
        $dlDir = Join-Path $repo "out\msix\gh-v$shortVersion"
        New-Item -ItemType Directory -Force $dlDir | Out-Null
        gh release download "v$shortVersion" -R AFK-surf/pinshot -p 'pinshot.exe' -D $dlDir --clobber
        if ($LASTEXITCODE -ne 0) { throw "Failed to download pinshot.exe from GitHub Release v$shortVersion." }
        $Exe = Join-Path $dlDir 'pinshot.exe'
    }
    $packArgs = @{ Version = $Version }
    if ($Exe) { $packArgs.Exe = $Exe }
    & (Join-Path $PSScriptRoot 'pack-msix.ps1') @packArgs
    $PackagePath = Join-Path $repo "out\msix\PinShot_${Version}_x64.msix"
}

& (Join-Path $PSScriptRoot 'test-msix.ps1') -PackagePath $PackagePath -ExpectedVersion $Version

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
