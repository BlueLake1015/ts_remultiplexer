# Writes the files of the web interface as C arrays, like cmake/embed.cmake.
param([Parameter(Mandatory)][string]$Dir, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
$types = @{ '.html' = 'text/html; charset=utf-8'; '.js' = 'text/javascript; charset=utf-8'; '.css' = 'text/css; charset=utf-8'; '.svg' = 'image/svg+xml' }
$names = [string[]](Get-ChildItem -LiteralPath $Dir -File | Where-Object { $types.ContainsKey($_.Extension) } | ForEach-Object Name)
[Array]::Sort($names, [StringComparer]::Ordinal)
$c = "/* Generated from the directory web. */`n#include <stddef.h>`ntypedef struct { const char *path, *ctype; const unsigned char *data; size_t len; } web_file;`n"
$t = ''
for ($i = 0; $i -lt $names.Count; $i++) {
    $data = [IO.File]::ReadAllBytes((Join-Path $Dir $names[$i]))
    $hex = [BitConverter]::ToString($data).Replace('-', '').ToLowerInvariant() -replace '(.{64})', "`$1`n" -replace '([0-9a-f]{2})', '0x$1,'
    $c += "static const unsigned char f$i[] = {`n${hex}0 };`n"
    $t += "    { `"/$($names[$i])`", `"$($types[[IO.Path]::GetExtension($names[$i])])`", f$i, $($data.Length) },`n"
}
$c += "extern const web_file web_files[];`nconst web_file web_files[] = {`n$t    { NULL, NULL, NULL, 0 }`n};`n"
[IO.File]::WriteAllText($Out, $c)
