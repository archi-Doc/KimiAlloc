param([Parameter(Mandatory)][string] $Template, [Parameter(Mandatory)][string] $OutDir, [string] $Clang = 'clang', [string] $Checks)
$ErrorActionPreference = 'Stop'

# Bind the hosted Windows ABI. No bare-metal reentry check is needed on this target.
$heap = Get-Content -Raw -LiteralPath $Template
$heap = $heap.Replace('{{__kimi_heap_allocate}}', 'define internal ptr @__kimi_heap_allocate(i64 %bytes) {')
$heap = $heap.Replace('{{__kimi_heap_release}}', 'define internal i64 @__kimi_heap_release(ptr %block) {')
$heap = $heap.Replace('{{allocation_calls}}', '')
# The small size classes of docs/MT_COMMON.md section 2. Every table that a template asks for follows from the widths.
$widths = 16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 192, 224, 256, 288, 336, 400, 448, 496, 576, 672, 800, 1008
function Format-Table([string] $type, [int[]] $values) { "[$($values.Count) x $type] [$(($values | ForEach-Object { "$type $_" }) -join ', ')]" }
$heap = $heap.Replace('{{width}}', (Format-Table i16 $widths))
$heap = $heap.Replace('{{capacity}}', (Format-Table i8 ($widths | ForEach-Object { [math]::Floor(4064 / $_) })))
$heap = $heap.Replace('{{batch}}', (Format-Table i8 ($widths | ForEach-Object { [math]::Min(32, [math]::Floor(4096 / $_)) })))
$heap = $heap.Replace('{{class_of}}', (Format-Table i8 (0..63 | ForEach-Object { $size = 16 * $_; ($widths | Where-Object { $_ -lt $size }).Count })))
if ($heap.Contains('{{')) { throw 'Unbound allocator template marker' }

$platform = Get-Content -Raw -LiteralPath "$PSScriptRoot/Windows.ll"
$ir = Join-Path $OutDir 'Heap.ll'
if ($Checks) {
    # The checks link the allocator's IR with the page layer in their C source; only the thread identity stays.
    $platform = $platform.Replace('@__kimi_pages(', '@windows_pages(').Replace('@__kimi_release_pages(', '@windows_release_pages(') + @'

declare ptr @check_pages(i64)
declare i64 @check_release_pages(ptr, i64)
define internal ptr @__kimi_pages(i64 %bytes) {
  %pages = call ptr @check_pages(i64 %bytes)
  ret ptr %pages
}
define internal i64 @__kimi_release_pages(ptr %pages, i64 %bytes) {
  %error = call i64 @check_release_pages(ptr %pages, i64 %bytes)
  ret i64 %error
}

'@
}
$triple = & $Clang --target=x86_64-pc-windows-msvc -print-effective-triple
if ($LASTEXITCODE) { throw "Cannot determine the LLVM target" }
$platform.Replace("x86_64-pc-windows-msvc", $triple), $heap, (Get-Content -Raw -LiteralPath "$PSScriptRoot/Api.ll") | Set-Content -LiteralPath $ir -Encoding utf8
if ($Checks) {
    & $Clang --target=x86_64-pc-windows-msvc -O2 -Wall -Wextra -Werror $Checks $ir -o "$OutDir/Checks.exe"
    if ($LASTEXITCODE) { throw "clang failed ($LASTEXITCODE)" }
    return
}
& $Clang --target=x86_64-pc-windows-msvc -O2 -shared -nostdlib -fuse-ld=lld $ir -lkernel32 '-Wl,/noentry' "-Wl,/implib:$OutDir/KimiAlloc.Native.lib" -o "$OutDir/KimiAlloc.Native.dll"
if ($LASTEXITCODE) { throw "clang failed ($LASTEXITCODE)" }
