param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$Pionc = $env:PIONC,
    [string]$PionQbe = $env:PION_QBE,
    [string]$PionRtLib = $env:PION_RT_LIB,
    [string]$ClangBin = $env:CLANG_BIN,
    [switch]$Test,
    [switch]$TestOnly
)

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

$outDir = Join-Path $root "out"
$shimDir = Join-Path $outDir "shim"
New-Item -ItemType Directory -Force $outDir, $shimDir | Out-Null
$buildLog = Join-Path $outDir "build-app.log"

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
                Move-Item -Path $wv2Tmp -Destination $wv2Dir -ErrorAction Stop
            } catch {
                if (-not (& $wv2Whole $wv2Dir)) { throw }
            }
        }
    } finally {
        if (Test-Path $wv2Tmp) { Remove-Item -Recurse -Force $wv2Tmp }
        if (Test-Path $nupkg) { Remove-Item -Force $nupkg }
    }
}

# pionc drives the C/C++ driver itself for the MSVC ABI (PION_WIN_ABI=msvc): it passes no --target, and links with
# -fuse-ld=lld (lld-link). An LLVM whose clang already targets x86_64-pc-windows-msvc and ships lld-link beside it (the
# official LLVM for Windows, as on GitHub's windows-2022 image) is used as it is: no wrapper to build, and lld-link links.
# Other drivers need a wrapper to set the MSVC target. Only drop -fuse-ld=lld if lld-link is absent.
$hasLldLink = Test-Path (Join-Path $clangDir "lld-link.exe")
# Only link.exe needs the fallback. Keep pionc's ICF choice consistent with the actual linker.
$icfLine = if ($hasLldLink) { "" } else { '@set "PION_NO_ICF=1"' }
$skipLld = if ($hasLldLink) { "" } else { '    if (strcmp(argv[i], "-fuse-ld=lld") == 0) continue;' }
$directMsvc = $false
if ($hasLldLink -and (Test-Path $clangxxBin)) {
    $prevNativePref = $PSNativeCommandUseErrorActionPreference
    $PSNativeCommandUseErrorActionPreference = $false
    try {
        $triple = (& $ClangBin -dumpmachine 2>$null | Out-String).Trim()
        $directMsvc = ($LASTEXITCODE -eq 0) -and ($triple -match '-windows-msvc')
    } finally {
        $PSNativeCommandUseErrorActionPreference = $prevNativePref
    }
}
$ccWrap = Join-Path $shimDir "clang_msvc.exe"
$cxxWrap = Join-Path $shimDir "clangxx_msvc.exe"
$wrapSrc = Join-Path $shimDir "clang_msvc.c"
$clangEsc = $ClangBin -replace '\\', '\\'
$clangxxEsc = $clangxxBin -replace '\\', '\\'
$wrapText = @"
#include <process.h>
#include <stdlib.h>
#include <string.h>
static const char *quote_arg(const char *s) {
  if (!strchr(s, ' ') && !strchr(s, '\t') && !strchr(s, '"')) return s;
  size_t n = strlen(s);
  char *out = (char *)malloc(n * 2 + 3);
  if (!out) return s;
  char *p = out;
  *p++ = '"';
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '"') *p++ = '\\';
    *p++ = s[i];
  }
  if (n > 0 && s[n - 1] == '\\') *p++ = '\\';
  *p++ = '"';
  *p = '\0';
  return out;
}
int main(int argc, char **argv) {
  const char **args = (const char **)malloc((size_t)(argc + 4) * sizeof(char *));
  if (!args) return 1;
#ifdef IS_CXX
  const char *exe = "$clangxxEsc";
#else
  const char *exe = "$clangEsc";
#endif
  int k = 0;
  args[k++] = quote_arg(exe);
  args[k++] = "--target=x86_64-pc-windows-msvc";
  for (int i = 1; i < argc; i++) {
$skipLld
    args[k++] = quote_arg(argv[i]);
  }
  args[k] = NULL;
  return (int)_spawnv(_P_WAIT, exe, args);
}
"@

$shimLines = ""
if ($directMsvc) {
    $ccUse = $ClangBin
    $cxxUse = $clangxxBin
} else {
    $ccUse = $ccWrap
    $cxxUse = $cxxWrap
    # (the wrappers name the clang they run, so a source that differs, or a wrapper missing, means building them again)
    $wrapFresh = (Test-Path $ccWrap) -and (Test-Path $cxxWrap) -and (Test-Path $wrapSrc) -and
        ([IO.File]::ReadAllText($wrapSrc) -ceq $wrapText)
    if (-not $wrapFresh) {
        Remove-Item -Force -ErrorAction SilentlyContinue $ccWrap, $cxxWrap
        [IO.File]::WriteAllText($wrapSrc, $wrapText, [Text.ASCIIEncoding]::new())
        $shimLines = "@`"$ClangBin`" `"$wrapSrc`" -o `"$ccWrap`" >> `"$buildLog`" 2>&1`r`n@if errorlevel 1 exit /b %ERRORLEVEL%`r`n" +
            "@`"$ClangBin`" -DIS_CXX `"$wrapSrc`" -o `"$cxxWrap`" >> `"$buildLog`" 2>&1`r`n@if errorlevel 1 exit /b %ERRORLEVEL%"
    }
}
Write-Host "build-viewer.ps1: C/C++ driver $ccUse ($(if ($directMsvc) { 'MSVC-target LLVM, lld-link' } elseif ($hasLldLink) { 'MSVC-target wrapper, lld-link' } else { 'MSVC-target wrapper, link.exe' }))"

$exeOut = Join-Path $outDir "ScreenReplayViewer.exe"
$cmdFile = Join-Path $outDir "build-viewer-$Configuration.cmd"
$relFlag = if ($Configuration -eq "Release") { "--release" } else { "" }
$qbeLine = if ($PionQbe) { "@set `"PION_QBE=$PionQbe`"" } else { "" }
$rtLine = if ($PionRtLib) { "@set `"PION_RT_LIB=$PionRtLib`"" } else { "" }
$buildLine = if ($TestOnly) { "" } else { "@`"$Pionc`" build $relFlag . -o `"$exeOut`" >> `"$buildLog`" 2>&1`r`n@if errorlevel 1 exit /b %ERRORLEVEL%" }
$testLine = if ($Test -or $TestOnly) { "@`"$Pionc`" test . >> `"$buildLog`" 2>&1`r`n@if errorlevel 1 exit /b %ERRORLEVEL%" } else { "" }
@"
@call "$vcvars" >nul
@type nul > "$buildLog"
$shimLines
@set "CC=$ccUse"
@set "CXX=$cxxUse"
@set "PION_WIN_ABI=msvc"
$icfLine
$qbeLine
$rtLine
@cd /d "$root"
$buildLine
$testLine
@exit /b 0
"@ | Set-Content -Encoding ASCII $cmdFile

$p = Start-Process -FilePath "cmd.exe" -ArgumentList "/c", "`"$cmdFile`"" -NoNewWindow -PassThru
$null = $p.Handle
$p.WaitForExit()
if ($p.ExitCode -ne 0) {
    if (Test-Path $buildLog) {
        # (the compilers' errors first: the last lines are often other files' warnings)
        Select-String -Path $buildLog -Pattern ': (fatal )?error' | Select-Object -First 40 | ForEach-Object { Write-Host $_.Line }
        Get-Content $buildLog | Select-Object -Last 80
    }
    throw "ScreenReplayViewer build failed (exit $($p.ExitCode)); full log in $buildLog"
}
if (($Test -or $TestOnly) -and (Test-Path $buildLog)) {
    Select-String -Path $buildLog -Pattern '^(test |test result:)' | ForEach-Object { Write-Host $_.Line }
}
if (-not $TestOnly) {
    git -C $root rev-parse --verify HEAD 2>$null | ForEach-Object { $_.Substring(0, 7) } | Set-Content -Encoding ASCII (Join-Path $outDir "build.txt")
    $size = (Get-Item $exeOut).Length
    Write-Host "build-viewer.ps1: $exeOut ($size bytes)"
}
