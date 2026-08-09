param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$DbAPIKey,

    [Parameter(Mandatory = $false, Position = 1)]
    [string]$OutFile
)

$ErrorActionPreference = "Stop"

function Escape-CString {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Value
    )

    # Escape backslash and double quote for C string literals
    return $Value.Replace('\', '\\').Replace('"', '\"')
}

$EscapedDbAPIKey = Escape-CString $DbAPIKey

$output = @(
    "#pragma once"
    ""
    "#define #define SUMP_DB_API_KEY `"$EscapedDbAPIKey`""
    ""
)

if (-not [string]::IsNullOrWhiteSpace($OutFile)) {
    $outDir = Split-Path -Parent $OutFile

    if (-not [string]::IsNullOrWhiteSpace($outDir)) {
        New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    }

    $output | Set-Content -Path $OutFile -Encoding ascii
}
else {
    $output
}