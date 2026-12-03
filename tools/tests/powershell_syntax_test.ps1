# Parse the PowerShell scripts (the ones players start through their .bat files, and the test and launcher ones)
# on every machine with PowerShell, without game files: a syntax error in one is otherwise found by a player.
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
foreach ($relative in @("tools/build-windwakerhd.ps1", "tools/analyse-game.ps1", "tools/test-windwakerhd.ps1",
                        "tools/restart-windwaker-launcher.ps1")) {
    $tokens = $null
    $parseErrors = $null
    $null = [System.Management.Automation.Language.Parser]::ParseFile(
        (Join-Path $root $relative), [ref]$tokens, [ref]$parseErrors)
    if ($parseErrors.Count) {
        throw "${relative}: $($parseErrors | Out-String)"
    }
    Write-Host "Parsed $relative"
}
