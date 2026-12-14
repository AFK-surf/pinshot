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
#   - ../invar (or deps/invar) and ../pion-packages (or deps/pion-packages) matching pion.toml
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

# Thin MSVC-target wrapper so clang compiles Windows SDK/WinRT/WRL headers and links with MSVC link.exe
# when lld-link is not bundled (e.g. llvm-mingw).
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
    if (strcmp(argv[i], "-fuse-ld=lld") == 0) continue;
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
