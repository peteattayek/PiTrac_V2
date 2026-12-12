# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
# Offline: no real serial port, ssh, shutdown or power command is ever invoked.
$ErrorActionPreference = 'Stop'
$tools = Join-Path $PSScriptRoot '../tools'
function Check([bool]$ok, [string]$why) { if (-not $ok) { throw $why } }
# Check the actual boot/help initializer, not warning strings from some other
# handler. cli_optical_test deliberately substitutes MOCK_HELP for this text.
$cli = [IO.File]::ReadAllText((Join-Path $PSScriptRoot '../src/cli.c'))
$helpSource = [regex]::Match($cli, '(?ms)^static const char \*k_help\s*=(.*?);[ \t]*\r?$').Groups[1].Value
$helpText = ([regex]::Matches($helpSource, '"([^"]*)"') | ForEach-Object { $_.Groups[1].Value }) -join ''
Check ($helpText -match 'beam ramp.*above ~5%.*watch temps') 'help omitted the beam ramp/temperature warning'
Check ($helpText -match 'clamptest.*measured 0\.5-2\.5 A') 'help omitted the live clamp-test prerequisite'
Check ($helpText -match 'force bypasses the Pi guard') 'help must distinguish forced reset/bootsel from guarded forms'
Check ($helpText -match 'watchdog expiry.*hard Pi power cut') 'help must not promise a guard against watchdog expiry'

$focus = Join-Path $tools 'strobe_focus.ps1'
. $focus -DefineOnly
$off = "strobe live off`r`nlive OFF: gate 0, engine stopped, GPIO25 low. Watchdog now off.`r`n> "
$dry = "strobe`r`nstrobe   : DRY. Pulses need the gate at 0`r`ngate DAC : level 0 of 1024 (0.00 %)   hw compare 0   GPIO28 PWM`r`nlive     : OFF -- last ended: command`r`n> "
$live = "strobe live`r`nlive     : OFF -- last ended: command`r`n> "
Check ((Get-StrobeLiveState 'live     : *** ARMED ***') -eq 'armed') 'armed banner'
Check ((Get-StrobeLiveState '') -eq 'unknown') 'empty status'
Check ([Math]::Abs((Get-WholePulseCharge10s 9 100 400) - 23.4) -lt 1e-8) 'whole pulses including end point'
Check ((Get-MinPeriodMsFor24mC 9 100) -eq 385) 'minimum safe period'
Check (Test-StrobeDisarmReply $off) 'current OFF reply'
Check (-not (Test-StrobeDisarmReply 'prior log: live OFF: gate 0')) 'unframed stale acknowledgement'
Check (Test-StrobeOffAndGateZero $dry $live) 'confirmed zero compare and OFF'
foreach ($bad in @($dry.Replace('GPIO28 PWM','GPIO28 *** NOT PWM ***'),
                    $dry.Replace('hw compare 0','hw compare 33'),
                    $dry.Replace('live     : OFF',"gate DAC : level 33, hw compare 33`nlive     : OFF"),
                    $dry.Replace('strobe   : DRY.', 'strobe   : *** LIVE ***'),
                    $dry.Replace('strobe' + "`r`n", 'stat' + "`r`n"), $dry.TrimEnd())) {
    Check (-not (Test-StrobeOffAndGateZero $bad $live)) 'ambiguous/incomplete gate readback accepted'
}
# Run the real focus entry/finally with an already-openable fake port whose
# initial stat fails, representing a lost connection to a possibly armed board.
$tmp = [IO.Directory]::CreateDirectory((Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString()))).FullName
try {
    $device = [pscustomobject]@{ IsOpen=$false; DtrEnable=$false; RtsEnable=$false; Encoding=$null; Rx=''; Sent=@() }
    $device | Add-Member ScriptMethod Open { $this.IsOpen=$true }
    $device | Add-Member ScriptMethod Close { $this.IsOpen=$false }
    $device | Add-Member ScriptMethod ReadExisting { $v=$this.Rx; $this.Rx=''; $v }
    $device | Add-Member ScriptMethod Write { param($v) $c=$v.Trim(); $this.Sent+=@($c)
        switch ($c) {
            'stat' { throw 'injected startup timeout' }
            'strobe live off' { $this.Rx=$off }
            'strobe live' { $this.Rx=$live }
            'strobe' { $this.Rx=$dry.Replace('hw compare 0','hw compare 33') }
            default { throw "unexpected command $c" }
        }
    }
    function New-Object([string]$TypeName, [object[]]$ArgumentList) {
        if ($TypeName -eq 'System.IO.Ports.SerialPort') { return $device }
        Microsoft.PowerShell.Utility\New-Object @PSBoundParameters
    }
    function Start-Sleep { param($Seconds, $Milliseconds) }
    & $focus -Port TEST_ONLY -OutDir $tmp
    Check ($LASTEXITCODE -ne 0) 'unknown focus session reported success'
    Check (($device.Sent -join ',') -ceq 'stat,strobe live off,strobe live,strobe') 'startup bypassed verified cleanup'
    $log = [IO.File]::ReadAllText((Get-ChildItem $tmp -Filter '*.log')[0].FullName)
    Check ($log.Contains('board state unknown') -and -not $log.Contains('strobe live off VERIFIED')) 'ambiguous cleanup claimed safe'

    # Pi-present checklist displayed and no arm command after a negative acknowledgement.
    $device.Sent=@()
    $device | Add-Member -Force ScriptMethod Write { param($v) $c=$v.Trim(); $this.Sent+=@($c)
        $answer=switch ($c) {
            'stat' { "state    : RUNNING`nfault    : none" }
            'strobe' { "strobe   : DRY.`nlive     : OFF -- last ended: command`nU5 pulse limiter armed`nmay arm : yes" }
            'beam off' { 'ok' }
            'detect disarm' { 'ok' }
            'adc 0 4096' { 'ch0 = 8' }
            'adc ringtest 100' { 'PASS: every pair covered' }
            'strobe live on' { 'LIVE MODE IS NOT ARMED. Checklist follows' }
            default { throw "unexpected command $c" }
        }
        $this.Rx="$c`r`n$answer`r`n> "
    }
    function Read-Host { 'NO' }
    & $focus -Port TEST_ONLY -OutDir $tmp
    Check ($LASTEXITCODE -eq 2 -and $device.Sent[-1] -eq 'strobe live on') 'negative checklist acknowledgement did not stop before arm'
    $logs = (Get-ChildItem $tmp -Filter '*.log' | ForEach-Object { [IO.File]::ReadAllText($_.FullName) }) -join "`n"
    Check ($logs.Contains('supply limit >= 5 A') -and -not $logs.Contains('current limit ~3 A')) 'unsafe Pi-present supply checklist'

    . (Join-Path $tools 'p8_cycles.ps1') -DefineOnly -PiHost 'fixture-only' -Cycles 1 -SettleSeconds 0
    $script:CsvPath = Join-Path $tmp 'mock.csv'
    $idLine='PITRAC_BOOT_ID=01234567-89ab-cdef-0123-456789abcdef'
    $throttled='PITRAC_THROTTLED=throttled=0x0'
    function ssh { $global:LASTEXITCODE=$sshRc; $sshLines }  # overrides executable; no connection
    $sshRc=0; $sshLines=@($idLine,$throttled,'unrelated warning','I/O error on device','PITRAC_END')
    $result=Get-PiCheck
    Check ($result.Errors.Count -eq 1 -and $result.Errors[0] -eq 'I/O error on device') 'lost kernel storage warning'
    foreach ($invalid in @('PITRAC_BOOT_ID=----------------','PITRAC_BOOT_ID=no-id')) {
        $sshLines=@($invalid,$throttled,'PITRAC_END'); Check ($null -eq (Get-PiCheck)) 'accepted invalid boot id'
    }
    $sshRc=13; $sshLines=@($idLine,$throttled,'PITRAC_END')
    Check ($null -eq (Get-PiCheck)) 'accepted failed remote journal read'
    $script:sent=@(); $script:stats=0
    function Send-Cmd([string]$cmd) {
        $script:sent+=@($cmd)
        switch ($cmd) { 'id' { 'built : fixture' } 'on' { 'requested on' } default { '' } }
    }
    function Get-Hist { return @{} }
    function Get-Stat {
        $script:stats++
        if ($script:stats -eq 1) { return @{ State='STANDBY'; Latch=0; Fault='none' } }
        return @{ State='RUNNING'; Latch=1; Fault='none'; V5=5.20; User=1; IsDown=0 }
    }
    function Get-StatProblem($s) { return '' }
    $rc=Invoke-Run
    Check ($rc -eq 1 -and $script:sent -notcontains 'off') 'SSH gate failure must stop the run before off'
} finally { [IO.Directory]::Delete($tmp, $true) }
Write-Output 'PASS: offline bench evidence guards'
