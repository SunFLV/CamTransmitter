param(
    [string]$ObsRoot = ""
)

$ErrorActionPreference = "Stop"

if (-not $ObsRoot) {
    $candidates = @(
        "C:\Program Files\obs-studio",
        "C:\Program Files (x86)\obs-studio",
        "D:\Program Files\obs-studio",
        "D:\Program Files (x86)\obs-studio",
        "E:\Program Files\obs-studio",
        "E:\Program Files (x86)\obs-studio",
        "F:\SteamLibrary\steamapps\common\OBS Studio",
        "D:\Program Files (x86)\Steam\steamapps\common\OBS Studio"
    )
    $ObsRoot = $candidates | Where-Object { Test-Path (Join-Path $_ "bin\64bit\obs64.exe") } | Select-Object -First 1
}

if (-not $ObsRoot) {
    throw "没找到 OBS。请传 -ObsRoot 'OBS 安装目录'。"
}

$dest = Join-Path $ObsRoot "obs-plugins\64bit"
if (-not (Test-Path $dest)) {
    throw "OBS 插件目录不存在：$dest"
}

$src = Join-Path $PSScriptRoot "camtransmitter-obs.dll"
Copy-Item $src $dest -Force
Write-Host "已安装到：$dest\camtransmitter-obs.dll"
Write-Host "重启 OBS 后，在「来源」里添加「CamTransmitter (Shared Memory, Low Latency)」。"
