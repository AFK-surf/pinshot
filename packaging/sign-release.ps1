param(
  [Parameter(Mandatory = $true)][string]$Version,
  [Parameter(Mandatory = $true)][string]$SetupSha,
  [Parameter(Mandatory = $true)][string]$ExeSha
)
# Signs the legacy upgrade feed with its original ECDSA P-256 key.
# PINSHOT_SIGN_KEY points to a PEM file. Clients through v1.0.69 verify
# "pinshot-update\n<version>\n<setup_sha256>\n<exe_sha256>\n" (SHA-256).
$ErrorActionPreference = 'Stop'
if (-not $env:PINSHOT_SIGN_KEY -or -not (Test-Path $env:PINSHOT_SIGN_KEY)) {
  throw "PINSHOT_SIGN_KEY names no key file: run this with the release key from the vault"
}
$openssl = @((Get-Command openssl -ErrorAction SilentlyContinue).Source,
  "$env:ProgramFiles\Git\mingw64\bin\openssl.exe", "$env:ProgramFiles\Git\usr\bin\openssl.exe") |
  Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $openssl) { throw "openssl not found on PATH (or Git for Windows)" }
$tmpDir = if ($env:TEMP) { $env:TEMP } else { [IO.Path]::GetTempPath() }
$msg = Join-Path $tmpDir "pinshot-release-$PID.txt"
$der = Join-Path $tmpDir "pinshot-release-$PID.sig"
try {
  $text = "pinshot-update`n$Version`n$($SetupSha.ToLower())`n$($ExeSha.ToLower())`n"
  [IO.File]::WriteAllBytes($msg, [Text.Encoding]::ASCII.GetBytes($text))
  & $openssl dgst -sha256 -sign $env:PINSHOT_SIGN_KEY -out $der $msg
  if ($LASTEXITCODE) { throw "openssl could not sign" }
  # (DER: SEQUENCE { INTEGER r, INTEGER s }, each made 32 bytes as Windows' BCrypt takes it)
  $b = [IO.File]::ReadAllBytes($der)
  $at = 2
  if ($b[1] -band 0x80) { $at = 2 + ($b[1] -band 0x7f) }
  $hex = ""
  foreach ($i in 0, 1) {
    if ($b[$at] -ne 2) { throw "not a signature" }
    $n = $b[$at + 1]
    $v = $b[($at + 2)..($at + 1 + $n)]
    while ($v.Length -gt 32 -and $v[0] -eq 0) { $v = $v[1..($v.Length - 1)] }
    if ($v.Length -gt 32) { throw "not a P-256 signature" }
    $hex += ("00" * (32 - $v.Length)) + (($v | ForEach-Object { $_.ToString("x2") }) -join "")
    $at += 2 + $n
  }
  $hex
} finally {
  Remove-Item -Force -ErrorAction SilentlyContinue $msg, $der
}
