# Installs RE6 Access into the game folder. Backs up any file it would replace.
param([switch]$Uninstall)
$game = "C:\Program Files (x86)\Steam\steamapps\common\Resident Evil 6"
$here = $PSScriptRoot
$files = @{ "dinput8.dll" = "$here\build\dinput8.dll"; "nvdaControllerClient.dll" = "$here\nvda\nvdaControllerClient.dll" }
$backup = "$here\backup-game-files"
New-Item -ItemType Directory -Force $backup | Out-Null
$manifest = "$backup\installed.txt"

if ($Uninstall) {
    foreach ($name in $files.Keys + "re6access.ini") {
        $dst = Join-Path $game $name
        if (Test-Path "$backup\$name.original") { Copy-Item "$backup\$name.original" $dst -Force; "restored $name" }
        elseif (Test-Path $dst) { Remove-Item $dst -Force; "removed $name" }
    }
    Remove-Item (Join-Path $game "*.old.dll") -ErrorAction SilentlyContinue
    if (Test-Path (Join-Path $game "re6access-sounds")) { Remove-Item (Join-Path $game "re6access-sounds") -Recurse -Force; "removed re6access-sounds" }
    return
}
foreach ($name in $files.Keys) {
    $dst = Join-Path $game $name
    $installedBefore = (Test-Path $manifest) -and (Select-String -Path $manifest -SimpleMatch $name -Quiet)
    if ((Test-Path $dst) -and -not $installedBefore -and -not (Test-Path "$backup\$name.original")) {
        Copy-Item $dst "$backup\$name.original"; "backed up original $name"
    }
    $old = [IO.Path]::ChangeExtension($dst, ".old.dll")
    if (Test-Path $old) { Remove-Item $old -ErrorAction SilentlyContinue }
    if ((Test-Path $dst) -and (Get-FileHash $dst).Hash -eq (Get-FileHash $files[$name]).Hash) { "$name already current"; continue }
    # A running game locks the DLL; it can still be renamed, and the new one loads next launch.
    try { Copy-Item $files[$name] $dst -Force -ErrorAction Stop } catch { Rename-Item $dst $old; Copy-Item $files[$name] $dst }
    "installed $name"
    if (-not $installedBefore) { Add-Content $manifest $name }
}
# The sound pack: the mod reads these WAVs from re6access-sounds beside the game at start.
$sounds = Join-Path $game "re6access-sounds"
New-Item -ItemType Directory -Force $sounds | Out-Null
foreach ($wav in Get-ChildItem "$here\sounds" -Filter *.wav) {
    $dst = Join-Path $sounds $wav.Name
    if ((Test-Path $dst) -and (Get-FileHash $dst).Hash -eq (Get-FileHash $wav.FullName).Hash) { continue }
    Copy-Item $wav.FullName $dst -Force; "installed sound $($wav.Name)"
}
$ini = Join-Path $game "re6access.ini"
if (-not (Test-Path $ini)) {
    Set-Content $ini "[RE6Access]`r`n; Set Enabled=0 to turn the mod off without uninstalling.`r`nEnabled=1" -Encoding ascii
    "created re6access.ini"
}
