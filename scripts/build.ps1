[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$LlvmRoot = "",
    [switch]$SkipInstaller,
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root "build-clang"
$dist = Join-Path $root "dist"

$vsInstall = ""
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsInstall = @(& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)[0]
}
if ($vsInstall) {
    $vcvars = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) { throw "未找到 vcvars64.bat：$vcvars" }
    $command = '"{0}" >nul && set' -f $vcvars
    & $env:ComSpec /D /S /C $command | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') {
            Set-Item -Path "Env:$($matches[1])" -Value $matches[2]
        }
    }
}
if (-not $env:INCLUDE -or -not $env:LIB) {
    throw "未找到 MSVC/Windows SDK 环境。请安装 Visual Studio 或 Build Tools 的「使用 C++ 的桌面开发」和 Windows 10/11 SDK。"
}

if ($LlvmRoot) {
    $llvmBin = if (Test-Path (Join-Path $LlvmRoot "clang++.exe")) { $LlvmRoot } else { Join-Path $LlvmRoot "bin" }
    $clang = Join-Path $llvmBin "clang++.exe"
} else {
    $clangCommand = Get-Command "clang++.exe" -ErrorAction SilentlyContinue
    $clang = if ($clangCommand) { $clangCommand.Source } else { Join-Path $env:ProgramFiles "LLVM\bin\clang++.exe" }
}
$clang = (Resolve-Path $clang -ErrorAction Stop).Path
$llvmBin = Split-Path -Parent $clang
$llvmRc = Join-Path $llvmBin "llvm-rc.exe"
# llvm-rc 无法解析 UTF-8 资源脚本里的中文，优先使用 Windows SDK 的 rc.exe
$sdkRc = Get-Command "rc.exe" -ErrorAction SilentlyContinue
if ($sdkRc) { $llvmRc = $sdkRc.Source }
$llvmAr = Join-Path $llvmBin "llvm-ar.exe"
$llvmRanlib = Join-Path $llvmBin "llvm-ranlib.exe"
$lldLink = Join-Path $llvmBin "lld-link.exe"
if (-not (Test-Path $lldLink)) {
    # llvm-mingw 只提供多合一 lld（ld.lld.exe），重命名为 lld-link.exe 即可作为 COFF 链接器使用
    $shimDir = Join-Path $build "lld-shim"
    New-Item -ItemType Directory -Force -Path $shimDir | Out-Null
    Copy-Item (Join-Path $llvmBin "ld.lld.exe") (Join-Path $shimDir "lld-link.exe") -Force
    $lldLink = Join-Path $shimDir "lld-link.exe"
    $env:PATH = "$shimDir;$env:PATH"
}
foreach ($tool in @($llvmRc, $llvmAr, $llvmRanlib)) {
    if (-not (Test-Path $tool)) { throw "LLVM 工具不完整，缺少：$tool" }
}

$cmakeCommand = Get-Command "cmake.exe" -ErrorAction SilentlyContinue
$cmake = if ($cmakeCommand) { $cmakeCommand.Source } else { "" }
$ctestCommand = Get-Command "ctest.exe" -ErrorAction SilentlyContinue
$ctest = if ($ctestCommand) { $ctestCommand.Source } else { "" }
$ninjaCommand = Get-Command "ninja.exe" -ErrorAction SilentlyContinue
$ninja = if ($ninjaCommand) { $ninjaCommand.Source } else { "" }
if ($vsInstall) {
    if (-not $cmake) { $cmake = Join-Path $vsInstall "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" }
    if (-not $ctest) { $ctest = Join-Path $vsInstall "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe" }
    if (-not $ninja) { $ninja = Join-Path $vsInstall "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe" }
}
if (-not $ctest -and $cmake) {
    $ctest = Join-Path (Split-Path -Parent $cmake) "ctest.exe"
}
if (-not (Test-Path $cmake)) { throw "未找到 CMake 3.24+。" }
if (-not (Test-Path $ninja)) { throw "未找到 Ninja。请安装 Ninja，或使用包含 CMake/Ninja 组件的 Visual Studio。" }

$configureArgs = @(
    "--fresh", "-S", $root, "-B", $build, "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE:STRING=$Configuration",
    "-DCMAKE_MAKE_PROGRAM:FILEPATH=$ninja",
    "-DCMAKE_CXX_COMPILER:FILEPATH=$clang",
    "-DCMAKE_CXX_COMPILER_TARGET:STRING=x86_64-pc-windows-msvc",
    "-DCMAKE_RC_COMPILER:FILEPATH=$llvmRc",
    "-DCMAKE_AR:FILEPATH=$llvmAr",
    "-DCMAKE_RANLIB:FILEPATH=$llvmRanlib"
)
if ($lldLink) {
    $configureArgs += @(
        "-DCMAKE_LINKER:FILEPATH=$lldLink",
        "-DCMAKE_EXE_LINKER_FLAGS:STRING=-fuse-ld=lld",
        "-DCMAKE_SHARED_LINKER_FLAGS:STRING=-fuse-ld=lld"
    )
}
& $cmake @configureArgs
if ($LASTEXITCODE -ne 0) { throw "CMake/LLVM 配置失败。" }
& $cmake --build $build --config $Configuration --parallel
if ($LASTEXITCODE -ne 0) { throw "clang++ 编译失败。" }

if (-not $SkipTests -and (Test-Path $ctest)) {
    & $ctest --test-dir $build --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "单元测试失败。" }
}

& $cmake --install $build --config $Configuration --prefix $dist
if ($LASTEXITCODE -ne 0) { throw "生成 dist 目录失败。" }

Write-Host "LLVM clang++ 构建完成：$dist"

if ($SkipInstaller) {
    Write-Host "已跳过 Inno Setup 安装包生成（-SkipInstaller）。"
    exit 0
}

$iscc = ""
$isccCommand = Get-Command "ISCC.exe" -ErrorAction SilentlyContinue
if ($isccCommand) { $iscc = $isccCommand.Source }
if (-not $iscc) {
    $isccInstall = Get-ChildItem @("${env:ProgramFiles(x86)}", $env:ProgramFiles) -Directory -Filter "Inno Setup*" -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending | Select-Object -First 1
    if ($isccInstall) { $iscc = Join-Path $isccInstall.FullName "ISCC.exe" }
}
if (-not (Test-Path $iscc)) { throw "未找到 Inno Setup 的 ISCC.exe，请安装 Inno Setup，或使用 -SkipInstaller 参数仅编译可执行文件。" }

$iss = Join-Path $root "installer\NextDLNAPlayer.iss"
& $iscc $iss
if ($LASTEXITCODE -ne 0) { throw "Inno Setup 安装包编译失败。" }

Write-Host "安装包：$(Join-Path $dist 'installer\NextDLNAPlayer-Setup-1.0.0.exe')"
