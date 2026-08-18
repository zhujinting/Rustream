# PowerShell script to extract Frame pipeline logs from GameTest.runtime.log

$logFilePath = ".\GameTest\x64\Release\GameTest.runtime.log"
$outputFilePath = ".\frame_pipeline_logs.txt"

if (Test-Path $logFilePath) {
    # Read the log file and filter lines containing "Frame pipeline"
    $filteredLines = Get-Content $logFilePath | Where-Object { $_ -match "Frame pipeline" }

    # Write the filtered lines to the output file
    $filteredLines | Out-File -FilePath $outputFilePath -Encoding UTF8

    Write-Host "Extracted $($filteredLines.Count) lines to $outputFilePath"
} else {
    Write-Host "Log file not found at $logFilePath"
}