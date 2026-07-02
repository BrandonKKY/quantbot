# download_universe.ps1 — throttled Yahoo Finance daily-history fetcher.
#
#   powershell -File scripts\download_universe.ps1 [-TickerFile scripts\liquid100_candidates.txt]
#              [-OutDir data] [-DelayMs 400] [-Force]
#
# Resume-friendly: existing non-trivial CSVs are skipped unless -Force.
# Uses explicit period1/period2 (range=max silently downsamples to monthly).
# Dividend-adjusted OHLC (adjclose/close factor) — correct for backtesting.

param(
    [string]$TickerFile = "scripts\liquid100_candidates.txt",
    [string]$OutDir = "data",
    [int]$DelayMs = 400,
    [switch]$Force
)

$ua = @{ "User-Agent" = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0 Safari/537.36" }
$tickers = Get-Content $TickerFile | ForEach-Object { $_.Trim() } | Where-Object { $_ -and -not $_.StartsWith("#") }
$ok = 0; $skipped = 0; $failed = @()

foreach ($sym in $tickers) {
    $outPath = Join-Path $OutDir "$sym.csv"
    if (-not $Force -and (Test-Path $outPath) -and ((Get-Item $outPath).Length -gt 10000)) {
        $skipped++
        continue
    }
    $done = $false
    foreach ($attempt in 1, 2) {
        try {
            $r = Invoke-WebRequest -Uri "https://query1.finance.yahoo.com/v8/finance/chart/$sym`?period1=0&period2=9999999999&interval=1d" -Headers $ua -UseBasicParsing -TimeoutSec 60
            $j = $r.Content | ConvertFrom-Json
            $res = $j.chart.result[0]
            $ts = $res.timestamp
            $q = $res.indicators.quote[0]
            $adj = $null
            if ($res.indicators.adjclose) { $adj = $res.indicators.adjclose[0].adjclose }
            $lines = New-Object System.Collections.Generic.List[string]
            $lines.Add("timestamp,open,high,low,close,volume")
            for ($i = 0; $i -lt $ts.Count; $i++) {
                if ($null -eq $q.close[$i] -or $null -eq $q.open[$i]) { continue }
                $f = 1.0
                if ($adj -and $null -ne $adj[$i] -and $q.close[$i] -ne 0) { $f = $adj[$i] / $q.close[$i] }
                $date = [DateTimeOffset]::FromUnixTimeSeconds($ts[$i]).UtcDateTime.ToString("yyyy-MM-dd")
                $o = [math]::Round($q.open[$i] * $f, 4); $h = [math]::Round($q.high[$i] * $f, 4)
                $l = [math]::Round($q.low[$i] * $f, 4);  $c = [math]::Round($q.close[$i] * $f, 4)
                $v = $q.volume[$i]; if ($null -eq $v) { $v = 0 }
                $lines.Add("$date,$o,$h,$l,$c,$v")
            }
            if ($lines.Count -lt 100) { throw "only $($lines.Count - 1) bars returned" }
            [System.IO.File]::WriteAllLines((Join-Path (Get-Location) $outPath), $lines)
            $ok++
            $done = $true
            break
        } catch {
            if ($attempt -eq 2) { $failed += "$sym ($($_.Exception.Message))" }
            else { Start-Sleep -Milliseconds (4 * $DelayMs) }
        }
    }
    Start-Sleep -Milliseconds $DelayMs
}

Write-Output "downloaded=$ok skipped-existing=$skipped failed=$($failed.Count)"
if ($failed.Count -gt 0) { Write-Output "FAILURES:"; $failed | ForEach-Object { Write-Output "  $_" } }
