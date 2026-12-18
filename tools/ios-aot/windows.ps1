$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
$target = Join-Path (Get-Location) "portable"
$bin = Join-Path $target "bin"
New-Item -ItemType Directory -Path $bin | Out-Null
$llvm = Join-Path $env:ProgramFiles 'LLVM'
$clang = Join-Path $llvm 'bin\clang.exe'
$lld = Join-Path $llvm 'bin\lld.exe'
& $clang --version
& $lld -flavor darwin --version
Copy-Item -Path $clang,$lld,"$here\libSystem.tbd","compiler\target\release\emit.exe" -Destination $bin
Copy-Item "$here\include" $bin -Recurse
Copy-Item -Path "$here\NOTICE.txt","$here\README.txt" -Destination $target
Copy-Item "$here" "$target\source" -Recurse
Copy-Item "LICENSE.txt" "$target\COPYING.txt"
if (Test-Path "$llvm\LICENSE.TXT") {
    Copy-Item "$llvm\LICENSE.TXT" "$target\LLVM-LICENSE.txt"
} else {
    Invoke-WebRequest -Uri "https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-20.1.8/llvm/LICENSE.TXT" -OutFile "$target\LLVM-LICENSE.txt"
}
$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$exe = Join-Path $target "AzaharFE-Native-Builder.exe"
& $csc /nologo /optimize+ /platform:x64 /target:exe /r:System.Windows.Forms.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll "/out:$exe" "$here\Builder.cs"
if ($LASTEXITCODE -ne 0) { throw "C# compile failed" }
# Ensure the pack works without the runner's developer PATH or installed SDK.
$oldPath = $env:Path
try {
    $env:Path = "$env:WINDIR\System32;$env:WINDIR"
    & $exe "test base.ipa" "test game.cci" "test result.ipa"
    if ($LASTEXITCODE -ne 0) { throw "Native builder failed" }
} finally {
    $env:Path = $oldPath
}
