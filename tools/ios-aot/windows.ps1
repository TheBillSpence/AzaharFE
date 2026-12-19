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
    # A portable kit may be paired with a local data-only profile. Exercise
    # both automatic selection and explicit override with the synthetic game.
    $hints = Join-Path $target 'AzaharFE-Hints.txt'
    $fixture = Join-Path $target 'AzaharFE-0-AOT-Base.ipa'
    Copy-Item 'fixture-log.txt' $hints
    Copy-Item 'test base.ipa' $fixture
    try {
        $report = & $exe --bundled indirect.cci local-guided.ipa
        if ($LASTEXITCODE -ne 0 -or -not ($report -match '2 of 2 logged targets')) {
            throw "Local hints were not applied"
        }
        Set-Content -LiteralPath empty-log.txt -Value 'No matching targets' -Encoding ascii
        $report = & $exe --bundled indirect.cci explicit-empty.ipa empty-log.txt
        if ($LASTEXITCODE -ne 0 -or -not ($report -match '0 of 0 logged targets')) {
            throw "An explicit log must override the default hints"
        }
    } finally {
        Remove-Item -LiteralPath $hints,$fixture
    }
} finally {
    $env:Path = $oldPath
}
