param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$Pionc = $env:PIONC,
    [string]$PionQbe = $env:PION_QBE,
    [string]$ClangBin = $env:CLANG_BIN,
    [switch]$Test
)

# Builds PinShot (pure Pion + Invar, zero local host patches) into out\<Configuration>\pinshot.exe.
# Requires:
#   - Visual Studio 2022 C++ Build Tools (vcvars64.bat)
#   - clang/clang++ (e.g. llvm-mingw or LLVM on PATH; supports --target=x86_64-pc-windows-msvc)
#   - pionc (PIONC env var or `pionc` on PATH) + sibling qbe.exe
#   - network for `pionc fetch --locked` (Invar's packages as pion.lock pins them) and WebView2's SDK (NuGet), the
#     first time
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

$vcvars = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($vs) { $vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat" }
    }
}
if (-not (Test-Path $vcvars)) { throw "Visual Studio C++ tools (vcvars64.bat) not found" }

if (-not $Pionc) {
    $found = Get-Command pionc, pionc2 -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($found) { $Pionc = $found.Source }
}
if (-not $Pionc -or -not (Test-Path $Pionc)) { throw "pionc not found (set PIONC or add pionc to PATH)" }
if (-not $PionQbe) {
    $siblingQbe = Join-Path (Split-Path -Parent $Pionc) "qbe.exe"
    if (Test-Path $siblingQbe) { $PionQbe = $siblingQbe }
}

if (-not $ClangBin) {
    foreach ($cand in @("C:\Users\$env:USERNAME\llvm-mingw\bin\clang.exe", "C:\Program Files\LLVM\bin\clang.exe")) {
        if (Test-Path $cand) { $ClangBin = $cand; break }
    }
    if (-not $ClangBin) {
        $foundClang = Get-Command clang -ErrorAction SilentlyContinue
        if ($foundClang) { $ClangBin = $foundClang.Source }
    }
}
if (-not $ClangBin -or -not (Test-Path $ClangBin)) { throw "clang.exe not found (set CLANG_BIN or install LLVM / llvm-mingw)" }
$clangDir = Split-Path -Parent $ClangBin
$clangxxBin = Join-Path $clangDir "clang++.exe"

$outDir = Join-Path $root "out\$Configuration"
$shimDir = Join-Path $root "out\shim"
New-Item -ItemType Directory -Force $outDir, $shimDir | Out-Null

# WebView2's SDK goes beside Invar's host package (its cc_flags and objects name native\webview2\<version>): the
# package's own folder in pionc's git cache (pion.toml pins Invar by rev; `pionc fetch --locked` puts it there and
# says where), or a sibling invar checkout where the host package is not a git dependency.
$wv2Ver = "1.0.4258.31"
$hostDir = $null
$fetchJson = & $Pionc fetch --locked --json $root 2>$null
if ($LASTEXITCODE -ne 0) { throw "pionc fetch --locked failed (exit $LASTEXITCODE)" }
$hostPkg = ($fetchJson | Out-String | ConvertFrom-Json).packages | Where-Object { $_.name -eq "host" } | Select-Object -First 1
if ($hostPkg) { $hostDir = $hostPkg.dir } else { $hostDir = Join-Path (Split-Path -Parent $root) "invar\packages\host" }
$wv2Dir = Join-Path $hostDir "native\webview2\$wv2Ver"
# (what the host package compiles and links with: a folder missing either is made again)
$wv2Needs = @("build\native\include\WebView2.h", "build\native\x64\WebView2LoaderStatic.lib")
$wv2Whole = { param($dir) -not ($wv2Needs | Where-Object { -not (Test-Path (Join-Path $dir $_)) }) }
if (-not (& $wv2Whole $wv2Dir)) {
    # Unpacked beside it first and moved in whole, so that a download or unpack cut short leaves no half SDK behind.
    $wv2Tmp = "$wv2Dir.tmp-$PID"
    if (Test-Path $wv2Tmp) { Remove-Item -Recurse -Force $wv2Tmp }
    New-Item -ItemType Directory -Force $wv2Tmp | Out-Null
    $nupkg = Join-Path $outDir "webview2-$wv2Ver-$PID.zip"
    try {
        $prevProgress = $ProgressPreference
        $ProgressPreference = "SilentlyContinue"
        try {
            Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/$wv2Ver" -OutFile $nupkg
        } finally {
            $ProgressPreference = $prevProgress
        }
        $tarExit = 1
        if (Get-Command tar.exe -ErrorAction SilentlyContinue) {
            $prevNativePref = $PSNativeCommandUseErrorActionPreference
            $PSNativeCommandUseErrorActionPreference = $false
            try {
                & tar.exe -xf $nupkg -C $wv2Tmp
                $tarExit = $LASTEXITCODE
            } finally {
                $PSNativeCommandUseErrorActionPreference = $prevNativePref
            }
        }
        if ($tarExit -ne 0) { Expand-Archive -Path $nupkg -DestinationPath $wv2Tmp -Force }
        if (-not (& $wv2Whole $wv2Tmp)) { throw "WebView2 $wv2Ver package lacks $($wv2Needs -join ' or ')" }
        # (another build may have put a whole one there meanwhile, and be compiling with it: that one is kept)
        if (-not (& $wv2Whole $wv2Dir)) {
            if (Test-Path $wv2Dir) { Remove-Item -Recurse -Force $wv2Dir }
            try {
                # (a folder made meanwhile makes this throw, where Move-Item would move the new one inside it)
                [System.IO.Directory]::Move($wv2Tmp, $wv2Dir)
            } catch {
                if (-not (& $wv2Whole $wv2Dir)) { throw }
            }
        }
    } finally {
        if (Test-Path $wv2Tmp) { Remove-Item -Recurse -Force $wv2Tmp }
        if (Test-Path $nupkg) { Remove-Item -Force $nupkg }
    }
}

# Thin MSVC-target wrapper so clang compiles Windows SDK/WinRT/WRL headers and links with MSVC link.exe
# when lld-link is not bundled (e.g. llvm-mingw).
$hasLldLink = Test-Path (Join-Path $clangDir "lld-link.exe")
# Only link.exe needs the fallback. Keep pionc's ICF choice consistent with the actual linker.
$icfLine = if ($hasLldLink) { "" } else { '@set "PION_NO_ICF=1"' }
$skipLld = if ($hasLldLink) { "" } else { '    if (strcmp(argv[i], "-fuse-ld=lld") == 0) continue;' }
$ccWrap = Join-Path $shimDir "clang_msvc.exe"
$cxxWrap = Join-Path $shimDir "clangxx_msvc.exe"
$wrapSrc = Join-Path $shimDir "clang_msvc.c"
$clangEsc = $ClangBin -replace '\\', '\\'
$clangxxEsc = $clangxxBin -replace '\\', '\\'
@"
#include <process.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
  const char **args = (const char **)malloc((size_t)(argc + 4) * sizeof(char *));
  if (!args) return 1;
#ifdef IS_CXX
  const char *exe = "$clangxxEsc";
#else
  const char *exe = "$clangEsc";
#endif
  int k = 0;
  args[k++] = "clang";
  args[k++] = "--target=x86_64-pc-windows-msvc";
  for (int i = 1; i < argc; i++) {
$skipLld
    args[k++] = argv[i];
  }
  args[k] = NULL;
  return (int)_spawnv(_P_WAIT, exe, args);
}
"@ | Set-Content -Encoding ASCII $wrapSrc
& $ClangBin -O2 $wrapSrc -o $ccWrap
if ($LASTEXITCODE -ne 0) { throw "failed to build CC wrapper" }
& $ClangBin -O2 -DIS_CXX $wrapSrc -o $cxxWrap
if ($LASTEXITCODE -ne 0) { throw "failed to build CXX wrapper" }

$exeOut = Join-Path $outDir "pinshot.exe"
$cmdFile = Join-Path $root "out\build-$Configuration.cmd"
$buildLog = Join-Path $root "out\build-$Configuration.log"
$relFlag = if ($Configuration -eq "Release") { "--release" } else { "" }
$qbeLine = if ($PionQbe) { "@set `"PION_QBE=$PionQbe`"" } else { "" }
$testId = [guid]::NewGuid().ToString("N").Substring(0, 24)
$testLine = if ($Test) {
    $longshotTest = Join-Path $outDir "longshot_algo_test.exe"
    $nativeTest = Join-Path $outDir "record_shared_test.exe"
    @"
@"$cxxWrap" -std=c++17 -O2 -D_CRT_SECURE_NO_WARNINGS native/record_shared_test.cpp -o "$nativeTest" >> "$buildLog" 2>&1
@if errorlevel 1 exit /b %ERRORLEVEL%
@"$nativeTest" "$outDir\$testId.gif" >> "$buildLog" 2>&1
@if errorlevel 1 exit /b %ERRORLEVEL%
@"$ccWrap" -std=c11 -O2 -Wall -Wextra -Werror native/longshot_algo_test.c -o "$longshotTest" >> "$buildLog" 2>&1
@if errorlevel 1 exit /b %ERRORLEVEL%
@"$longshotTest" 200 >> "$buildLog" 2>&1
@if errorlevel 1 exit /b %ERRORLEVEL%
@set PINSHOT_TEST=1
@set PINSHOT_TEST_ID=$testId
@"$Pionc" test . >> "$buildLog" 2>&1
@if errorlevel 1 exit /b %ERRORLEVEL%
"@
} else { "" }
@"
@call "$vcvars" >nul
@set "CC=$ccWrap"
@set "CXX=$cxxWrap"
@set "PION_WIN_ABI=msvc"
$icfLine
$qbeLine
@cd /d "$root"
@"$Pionc" build $relFlag . -o "$exeOut" > "$buildLog" 2>&1
@if errorlevel 1 exit /b %ERRORLEVEL%
$testLine
@exit /b 0
"@ | Set-Content -Encoding ASCII $cmdFile

try {
    $p = Start-Process -FilePath "cmd.exe" -ArgumentList "/c", "`"$cmdFile`"" -NoNewWindow -PassThru
    $null = $p.Handle
    $p.WaitForExit()
} finally {
    if ($Test) {
        $dir = Join-Path ([Environment]::GetFolderPath('ApplicationData')) "PinShot-test$testId"
        if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }
    }
}
if ($p.ExitCode -ne 0) {
    if (Test-Path $buildLog) {
        # (a failed test's panic line is printed long before the last 60 lines)
        Select-String -Path $buildLog -Pattern 'pion panic|\.\.\. FAILED' | ForEach-Object { $_.Line }
        Get-Content $buildLog | Select-Object -Last 60
    }
    throw "build failed (exit $($p.ExitCode)); full log in $buildLog"
}
git -C $root rev-parse --short HEAD 2>$null | Set-Content -Encoding ASCII (Join-Path $outDir "build.txt")
$size = (Get-Item $exeOut).Length
Write-Host "build.ps1: $exeOut ($size bytes)"
