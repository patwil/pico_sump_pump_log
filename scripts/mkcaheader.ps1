param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Url,

    [Parameter(Mandatory = $false, Position = 1)]
    [string]$OutFile
)

#
# Connects to the given HTTPS host, verifies its certificate using
# the Windows certificate store, follows the certificate issuer
# chain to a self-signed root CA, and generates a C header.
#
# Output format:
#
#   #define HTTPS_HOST "example.com"
#   #define HTTPS_CA_CERT ...
#
# usage:
#   mkcaheader.ps1 <host> [outfile]
#

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$ProgName = Split-Path -Leaf $MyInvocation.MyCommand.Path
$MaxChainDepth = 10


function Usage
{
    Write-Host "usage: $ProgName <host> [outfile]" -ForegroundColor Yellow
    exit 1
}


function Write-Diagnostic
{
    param(
        [Parameter(Mandatory = $true)]
        [string]$Message
    )

    [Console]::Error.WriteLine(
        ("{0}: {1}" -f $ProgName, $Message)
    )
}


function Get-CertSubject
{
    param(
        [Parameter(Mandatory = $true)]
        [string]$Cert
    )

    $text = & $OpenSsl x509 `
        -in $Cert `
        -noout `
        -subject `
        -nameopt RFC2253 2>$null

    if ($LASTEXITCODE -ne 0) {
        throw "Could not read subject from certificate: $Cert"
    }

    $text = ($text -join "`n").Trim()

    return ($text -replace '^subject=', '')
}


function Get-CertIssuer
{
    param(
        [Parameter(Mandatory = $true)]
        [string]$Cert
    )

    $text = & $OpenSsl x509 `
        -in $Cert `
        -noout `
        -issuer `
        -nameopt RFC2253 2>$null

    if ($LASTEXITCODE -ne 0) {
        throw "Could not read issuer from certificate: $Cert"
    }

    $text = ($text -join "`n").Trim()

    return ($text -replace '^issuer=', '')
}


function Test-CertIsIssuer
{
    param(
        [Parameter(Mandatory = $true)]
        [string]$Child,

        [Parameter(Mandatory = $true)]
        [string]$Candidate
    )

    #
    # First compare issuer/subject names.
    #
    if ((Get-CertIssuer $Child) -ne
        (Get-CertSubject $Candidate)) {
        return $false
    }

    #
    # Now verify the actual cryptographic relationship.
    #
    # -partial_chain permits Candidate to be an intermediate
    # rather than requiring it to be a self-signed root.
    #
    $null = & $OpenSsl verify `
        -partial_chain `
        -trusted $Candidate `
        $Child 2>$null

    return ($LASTEXITCODE -eq 0)
}


function Test-WindowsTlsServer
{
    param(
        [Parameter(Mandatory = $true)]
        [string]$ServerName
    )

    #
    # Use Windows Schannel via SslStream for the initial TLS
    # authentication.
    #
    # This checks:
    #
    #   - certificate chain against Windows trusted roots
    #   - certificate validity
    #   - hostname against the certificate
    #
    # It also supplies ServerName as SNI.
    #
    $tcp = $null
    $ssl = $null

    try {
        $tcp = [System.Net.Sockets.TcpClient]::new()

        $tcp.Connect($ServerName, 443)

        $ssl = [System.Net.Security.SslStream]::new(
            $tcp.GetStream(),
            $false
        )

        $ssl.AuthenticateAsClient($ServerName)

        if (-not $ssl.IsAuthenticated) {
            throw "TLS connection was not authenticated"
        }

        if (-not $ssl.IsEncrypted) {
            throw "TLS connection was not encrypted"
        }
    }
    finally {
        if ($null -ne $ssl) {
            $ssl.Dispose()
        }

        if ($null -ne $tcp) {
            $tcp.Dispose()
        }
    }
}


if ([string]::IsNullOrWhiteSpace($Url)) {
    Usage
}


#
# Find OpenSSL.
#
# Prefer an openssl.exe already on PATH.  If one isn't there,
# fall back to the copy supplied with Git for Windows.
#
$OpenSslCommand = Get-Command `
    openssl.exe `
    -CommandType Application `
    -ErrorAction SilentlyContinue |
    Select-Object -First 1

if ($null -ne $OpenSslCommand) {
    $OpenSsl = $OpenSslCommand.Path
}
else {
    $GitOpenSsl = Join-Path `
        $env:ProgramFiles `
        "Git\usr\bin\openssl.exe"

    if (Test-Path -LiteralPath $GitOpenSsl) {
        $OpenSsl = $GitOpenSsl
    }
    else {
        throw "openssl.exe could not be found"
    }
}


#
# Create a private temporary directory for this invocation.
#
# The GUID means that simultaneous builds, including builds for
# different HTTPS hosts, cannot share temporary certificate files.
#
$TempDir = Join-Path `
    ([System.IO.Path]::GetTempPath()) `
    ("mkcaheader_" + [guid]::NewGuid().ToString("N"))

[System.IO.Directory]::CreateDirectory($TempDir) | Out-Null

$TempOutFile = Join-Path $TempDir "https_ca_cert.h"
$DestTmp = $null


try {
    #
    # First verify the HTTPS server using Windows' native trust
    # infrastructure rather than the CA configuration belonging
    # to whichever copy of OpenSSL happens to be installed.
    #
    Write-Diagnostic "verifying TLS server: $Url"

    try {
        Test-WindowsTlsServer $Url
    }
    catch {
        throw "TLS certificate verification failed for ${Url}: $($_.Exception.Message)"
    }


    #
    # Fetch all certificates actually presented by the server.
    #
    # The TLS connection above has already established that Url is
    # a server trusted by Windows.  OpenSSL is used here to obtain
    # the presented certificate chain for processing.
    #
    $oldErrorActionPreference = $ErrorActionPreference
    $ErrorActionPreference = "Continue"

    try {
        $chainText = "" | & $OpenSsl s_client `
            -connect ("{0}:443" -f $Url) `
            -servername $Url `
            -showcerts 2>$null

        $sClientExit = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $oldErrorActionPreference
    }


    if (-not $chainText) {
        throw "openssl did not return a certificate chain for $Url"
    }


    #
    # Extract PEM certificate blocks.
    #
    $certMatches = [regex]::Matches(
        ($chainText -join "`n"),
        "-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----",
        [System.Text.RegularExpressions.RegexOptions]::Singleline
    )


    if ($certMatches.Count -eq 0) {
        throw "No certificates found in openssl output for $Url"
    }


    #
    # Write each presented certificate into this invocation's
    # private temporary directory.
    #
    $PresentedCerts = @()

    for ($i = 0; $i -lt $certMatches.Count; $i++) {

        $certPath = Join-Path `
            $TempDir `
            ("presented-{0:D2}.pem" -f ($i + 1))

        [System.IO.File]::WriteAllText(
            $certPath,
            $certMatches[$i].Value + "`n",
            [System.Text.Encoding]::ASCII
        )

        #
        # Make sure OpenSSL accepts it as an X.509 certificate.
        #
        $null = & $OpenSsl x509 `
            -in $certPath `
            -noout 2>$null

        if ($LASTEXITCODE -ne 0) {
            throw "Invalid certificate returned by $Url"
        }

        $PresentedCerts += $certPath
    }


    #
    # The first certificate in the TLS Certificate message is the
    # server/end-entity certificate.
    #
    # Start there and follow issuer relationships until reaching
    # a verified self-signed root.
    #
    $Cert = $PresentedCerts[0]
    $RootCert = $null

    #
    # Fingerprints already visited.  This protects against a
    # malformed/cyclic issuer chain.
    #
    $SeenCerts = @{}


    for ($depth = 0;
         $depth -lt $MaxChainDepth;
         $depth++) {

        $Subject = Get-CertSubject $Cert
        $Issuer = Get-CertIssuer $Cert

        Write-Diagnostic "certificate: $Subject"


        #
        # Obtain a stable identity for cycle detection.
        #
        $Fingerprint = & $OpenSsl x509 `
            -in $Cert `
            -noout `
            -fingerprint `
            -sha256 2>$null

        if ($LASTEXITCODE -ne 0) {
            throw "Could not obtain certificate fingerprint"
        }

        $Fingerprint = ($Fingerprint -join "`n").Trim()

        if ($SeenCerts.ContainsKey($Fingerprint)) {
            throw "Cycle detected while following certificate chain"
        }

        $SeenCerts[$Fingerprint] = $true


        #
        # A root certificate is self-issued.
        #
        # Don't rely only on matching subject and issuer names:
        # verify its self-signature too.
        #
        if ($Subject -eq $Issuer) {

            $null = & $OpenSsl verify `
                -check_ss_sig `
                -CAfile $Cert `
                $Cert 2>$null

            if ($LASTEXITCODE -ne 0) {
                throw "Self-issued certificate does not have a valid self-signature"
            }

            $RootCert = $Cert
            break
        }


        $NextCert = $null


        #
        # First search the certificates supplied by the server.
        #
        # Do not depend on them being in issuer-chain order.
        #
        foreach ($Candidate in $PresentedCerts) {

            if ($Candidate -eq $Cert) {
                continue
            }

            if (Test-CertIsIssuer `
                    -Child $Cert `
                    -Candidate $Candidate) {

                $NextCert = $Candidate
                break
            }
        }


        #
        # Servers normally do not send their root CA certificate.
        #
        # If the issuer wasn't among the presented certificates,
        # get its Authority Information Access CA Issuers URI.
        #
        if ($null -eq $NextCert) {

            $certText = & $OpenSsl x509 `
                -in $Cert `
                -noout `
                -text 2>$null

            if ($LASTEXITCODE -ne 0) {
                throw "Could not inspect certificate: $Subject"
            }


            $IssuerUrls = @()

            foreach ($line in @($certText)) {

                if ($line -match 'CA Issuers\s*-\s*URI:(.+)$') {

                    $issuerUrl = $Matches[1].Trim()

                    if (-not [string]::IsNullOrWhiteSpace(
                            $issuerUrl)) {

                        $IssuerUrls += $issuerUrl
                    }
                }
            }


            if ($IssuerUrls.Count -eq 0) {
                throw "No CA Issuers URI found for $Subject"
            }


            $issuerNumber = 0

            foreach ($issuerUrl in $IssuerUrls) {

                $issuerNumber++


                #
                # Only accept HTTP or HTTPS AIA URIs.
                #
                try {
                    $issuerUri = [System.Uri]$issuerUrl
                }
                catch {
                    continue
                }


                if (-not $issuerUri.IsAbsoluteUri) {
                    continue
                }

                if (($issuerUri.Scheme -ne "http") -and
                    ($issuerUri.Scheme -ne "https")) {
                    continue
                }


                Write-Diagnostic "fetching issuer: $issuerUrl"


                $RawCert = Join-Path `
                    $TempDir `
                    ("issuer-{0}-{1}.bin" -f
                        $depth,
                        $issuerNumber)

                $PemCert = Join-Path `
                    $TempDir `
                    ("issuer-{0}-{1}.pem" -f
                        $depth,
                        $issuerNumber)


                #
                # AIA CA Issuers URLs are often plain HTTP.
                #
                # Transport authentication isn't required here:
                # the downloaded certificate is accepted only if
                # it cryptographically verifies the child
                # certificate below.
                #
                try {
                    Invoke-WebRequest `
                        -Uri $issuerUri `
                        -OutFile $RawCert `
                        -UseBasicParsing `
                        -TimeoutSec 30 |
                        Out-Null
                }
                catch {
                    continue
                }


                #
                # AIA certificates are commonly DER, but accept PEM
                # as well.
                #
                $null = & $OpenSsl x509 `
                    -inform DER `
                    -in $RawCert `
                    -out $PemCert 2>$null

                $converted = ($LASTEXITCODE -eq 0)


                if (-not $converted) {

                    Remove-Item `
                        -LiteralPath $PemCert `
                        -Force `
                        -ErrorAction SilentlyContinue

                    $null = & $OpenSsl x509 `
                        -inform PEM `
                        -in $RawCert `
                        -out $PemCert 2>$null

                    $converted = ($LASTEXITCODE -eq 0)
                }


                if (-not $converted) {
                    continue
                }


                #
                # Do not accept the downloaded certificate merely
                # because its subject name matches the issuer name.
                #
                # Verify that it actually issued/signed Cert.
                #
                if (Test-CertIsIssuer `
                        -Child $Cert `
                        -Candidate $PemCert) {

                    $NextCert = $PemCert
                    break
                }
            }


            if ($null -eq $NextCert) {
                throw "Could not obtain a valid issuer for $Subject"
            }
        }


        $Cert = $NextCert
    }


    if ($null -eq $RootCert) {
        throw "Root CA not found within $MaxChainDepth certificates"
    }


    Write-Diagnostic (
        "root CA: " + (Get-CertSubject $RootCert)
    )


    #
    # Escape the configured hostname for a C string.
    #
    $CHost = $Url.Replace('\', '\\').Replace('"', '\"')


    #
    # Generate the complete header inside the private temporary
    # directory first.
    #
    $certLines = [System.IO.File]::ReadAllLines(
        $RootCert,
        [System.Text.Encoding]::ASCII
    )


    $output =
        New-Object System.Collections.Generic.List[string]

    $output.Add("#pragma once")
    $output.Add("")
    $output.Add("#define HTTPS_HOST `"$CHost`"")
    $output.Add("")
    $output.Add('#define HTTPS_CA_CERT \')


    for ($i = 0; $i -lt $certLines.Count; $i++) {

        $line = $certLines[$i]

        #
        # Escape backslashes and double quotes for a C string.
        #
        $line = $line.Replace('\', '\\').Replace('"', '\"')


        if ($line -eq "-----END CERTIFICATE-----") {

            $output.Add($line + '"')
        }
        elseif ($i -eq 0) {

            $output.Add('"' + $line + '\n\')
        }
        else {

            $output.Add($line + '\n\')
        }
    }


    $output.Add("")


    [System.IO.File]::WriteAllLines(
        $TempOutFile,
        $output,
        [System.Text.Encoding]::ASCII
    )


    #
    # If OutFile was supplied, copy the finished header into a
    # unique temporary file in the destination directory.
    #
    # That guarantees that the final rename/replace takes place
    # within one filesystem, avoiding a partially written header.
    #
    if (-not [string]::IsNullOrWhiteSpace($OutFile)) {

        $FullOutFile =
            [System.IO.Path]::GetFullPath($OutFile)

        $OutDir =
            [System.IO.Path]::GetDirectoryName($FullOutFile)

        if (-not [string]::IsNullOrWhiteSpace($OutDir)) {

            [System.IO.Directory]::CreateDirectory(
                $OutDir
            ) | Out-Null
        }


        $OutBase =
            [System.IO.Path]::GetFileName($FullOutFile)

        $DestTmp = Join-Path `
            $OutDir `
            ("." +
                $OutBase +
                "." +
                [guid]::NewGuid().ToString("N") +
                ".tmp")


        [System.IO.File]::Copy(
            $TempOutFile,
            $DestTmp,
            $true
        )


        #
        # Replace an existing output atomically where possible.
        #
        if ([System.IO.File]::Exists($FullOutFile)) {

            [System.IO.File]::Replace(
                $DestTmp,
                $FullOutFile,
                $null
            )
        }
        else {

            [System.IO.File]::Move(
                $DestTmp,
                $FullOutFile
            )
        }


        $DestTmp = $null
    }
    else {

        Get-Content -LiteralPath $TempOutFile
    }
}
finally {

    #
    # Remove a destination temporary file if an error occurred
    # before the final rename/replace.
    #
    if (($null -ne $DestTmp) -and
        (Test-Path -LiteralPath $DestTmp)) {

        Remove-Item `
            -LiteralPath $DestTmp `
            -Force `
            -ErrorAction SilentlyContinue
    }


    #
    # Delete all temporary certificates and other working files.
    #
    if (Test-Path -LiteralPath $TempDir) {

        Remove-Item `
            -LiteralPath $TempDir `
            -Recurse `
            -Force `
            -ErrorAction SilentlyContinue
    }
}
