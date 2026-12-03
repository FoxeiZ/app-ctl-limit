$devices = Get-PnpDevice -PresentOnly | Where-Object {
    $_.InstanceId -match '^USB\\.*RGTC9HVWF649WO7L'
}

if (-not $devices) {
    # fallback to the known Xiaomi composite USB instance
    pnputil /restart-device "USB\VID_2717&PID_FF48\RGTC9HVWF649WO7L"
    exit $LASTEXITCODE
}

foreach ($dev in $devices) {
    pnputil /restart-device $dev.InstanceId
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}
