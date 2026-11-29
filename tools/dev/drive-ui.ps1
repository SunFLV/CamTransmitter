# Drives the running CamTransmitter window via UI Automation.
#
# Why this exists: the settings panel's correctness -- especially the
# "re-apply must not echo back" guard -- cannot be confirmed by reading code.
# You have to actually move a control and see how many commands the phone gets.
#
# NOTE: keep this file ASCII-only. Windows PowerShell 5.1 reads a BOM-less
# file as the ANSI codepage (936 here), which mangles non-ASCII comments and
# can corrupt the parse.
param(
  [string]$AutomationId = "ZoomSlider",
  [double]$Value = 4.0
)

Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes

$root = [System.Windows.Automation.AutomationElement]::RootElement
$winCond = New-Object System.Windows.Automation.PropertyCondition(
  [System.Windows.Automation.AutomationElement]::NameProperty, "CamTransmitter")
$win = $root.FindFirst([System.Windows.Automation.TreeScope]::Children, $winCond)
if ($null -eq $win) { Write-Error "CamTransmitter window not found"; exit 1 }
Write-Host "window: $($win.Current.Name)"

$idCond = New-Object System.Windows.Automation.PropertyCondition(
  [System.Windows.Automation.AutomationElement]::AutomationIdProperty, $AutomationId)
$el = $win.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $idCond)
if ($null -eq $el) { Write-Error "control $AutomationId not found"; exit 1 }
Write-Host "control: $($el.Current.ControlType.ProgrammaticName)"

$pattern = $null
if ($el.TryGetCurrentPattern([System.Windows.Automation.RangeValuePattern]::Pattern, [ref]$pattern)) {
  $old = $pattern.Current.Value
  $pattern.SetValue($Value)
  Write-Host "RangeValue: $old -> $($pattern.Current.Value)"
  exit 0
}

$pattern = $null
if ($el.TryGetCurrentPattern([System.Windows.Automation.TogglePattern]::Pattern, [ref]$pattern)) {
  $old = $pattern.Current.ToggleState
  $pattern.Toggle()
  Write-Host "Toggle: $old -> $($pattern.Current.ToggleState)"
  exit 0
}

$pattern = $null
if ($el.TryGetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern, [ref]$pattern)) {
  $pattern.Invoke()
  Write-Host "Invoke fired"
  exit 0
}

Write-Error "control supports none of RangeValue / Toggle / Invoke"
exit 1
