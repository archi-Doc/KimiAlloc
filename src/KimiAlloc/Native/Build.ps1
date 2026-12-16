param([Parameter(Mandatory)][string] $Template, [Parameter(Mandatory)][string] $OutDir, [string] $Clang = 'clang')
$ErrorActionPreference = 'Stop'

# Bind the hosted Windows ABI. No bare-metal reentry check is needed on this target.
$heap = Get-Content -Raw -LiteralPath $Template
$heap = $heap.Replace('{{__kimi_heap_allocate}}', 'define internal ptr @__kimi_heap_allocate(i64 %bytes) {')
$heap = $heap.Replace('{{__kimi_heap_release}}', 'define internal i64 @__kimi_heap_release(ptr %block) {')
$heap = $heap.Replace('{{allocation_calls}}', '')
if ($heap.Contains('{{')) { throw 'Unbound allocator template marker' }

$platform = Get-Content -Raw -LiteralPath "$PSScriptRoot/Windows.ll"
$ir = Join-Path $OutDir 'Heap.ll'
$triple = & $Clang --target=x86_64-pc-windows-msvc -print-effective-triple
if ($LASTEXITCODE) { throw "Cannot determine the LLVM target" }
$platform.Replace("x86_64-pc-windows-msvc", $triple), $heap, (Get-Content -Raw -LiteralPath "$PSScriptRoot/Api.ll") | Set-Content -LiteralPath $ir -Encoding utf8
& $Clang --target=x86_64-pc-windows-msvc -O2 -shared -nostdlib -fuse-ld=lld $ir -lkernel32 '-Wl,/noentry' "-Wl,/implib:$OutDir/KimiAlloc.Native.lib" -o "$OutDir/KimiAlloc.Native.dll"
if ($LASTEXITCODE) { throw "clang failed ($LASTEXITCODE)" }
