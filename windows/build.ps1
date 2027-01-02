[CmdletBinding()]
param(
    [ValidateSet('x64')][string]$Architecture='x64',
    [string]$Version='2.0.0',
    [string]$Cache=(Join-Path $env:LOCALAPPDATA 'TailRemoteBuild'),
    [switch]$Tests,
    [switch]$UnitTests,
    [switch]$HttpTests,
    [switch]$AppsRelease
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
New-Item -ItemType Directory -Force $Cache | Out-Null
$Cache=(Resolve-Path $Cache).Path

& "$root/tailrtc/scripts/build_mbedtls_min.ps1" -Architecture $Architecture | Out-Host

$build="$Cache/build-$Architecture"
$buildArgs=@()
if ($AppsRelease) {
    # 应用版单独全量编译，避免与桌面版、测试版共用旧的对象文件或内嵌网页资源。
    $build=Join-Path $Cache "apps-release-$Architecture"
    $buildArgs=@('--clean-first','--target','TailRemote.Apps')
    if (!$PSBoundParameters.ContainsKey('Version')) {
        # 本地构建也使用变更日志的首个正式版本，不依赖 Git 标签是否已同步。
        $heading=Select-String -LiteralPath (Join-Path $root 'CHANGELOG.md') -Encoding UTF8 `
            -Pattern '^## v(\d+\.\d+\.\d+)(?:\s|$)' | Select-Object -First 1
        if (!$heading) { throw 'Release version not found in CHANGELOG.md' }
        $Version=$heading.Matches[0].Groups[1].Value
    }
}
$platform='x64'
$buildUnitTests=if($Tests -or $UnitTests){'ON'}else{'OFF'}
$buildHttpTests=if($HttpTests){'ON'}else{'OFF'}
& cmake -S "$root/windows" -B $build -A $platform `
    "-DTAILREMOTE_BUILD_TESTS=$buildUnitTests" `
    "-DTAILREMOTE_HTTP_TESTS=$buildHttpTests" `
    "-DTAILREMOTE_VERSION=$Version" | Out-Host
if($LASTEXITCODE -ne 0){throw 'CMake configure failed'}
& cmake --build $build --config Release --parallel @buildArgs | Out-Host
if($LASTEXITCODE -ne 0){throw 'Windows build failed'}
$out="$build/Release"
if ($AppsRelease) {
    # 只在编译成功后更新指定文件，既不清空历史发布目录，也不把其中的额外文件打进压缩包。
    $release=Join-Path $root 'dist\release'
    New-Item -ItemType Directory -Path $release -Force | Out-Null
    $files=@(
        (Join-Path $out 'TailRemote.Apps.exe')
        (Join-Path $PSScriptRoot 'apps\README.md')
        (Join-Path $root 'LICENSE')
        (Join-Path $root 'THIRD_PARTY_LICENSES.md')
    )
    Copy-Item -LiteralPath $files -Destination $release -Force
    $zip=Join-Path $release "TailRemote.Apps-windows-$Architecture.zip"
    Compress-Archive -LiteralPath $files -DestinationPath $zip -Force
    Write-Output (Join-Path $release 'TailRemote.Apps.exe')
    Write-Output $zip
    return
}
foreach($doc in @('LICENSE','THIRD_PARTY_LICENSES.md')){
    $docPath=Join-Path $root $doc
    if(Test-Path -LiteralPath $docPath){Copy-Item -LiteralPath $docPath -Destination $out -Force}
}
Write-Output $out
