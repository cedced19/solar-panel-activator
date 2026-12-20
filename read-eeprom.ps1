# Reads the server address saved in a NodeMCU's emulated EEPROM, over USB.
# Close the Arduino Serial Monitor first: the port can only be opened once.
# The board restarts after the read.
#
# Usage: .\read-eeprom.ps1 -Port COM16
param(
    [string]$Port = "COM16"
)
$ErrorActionPreference = "Stop"

# Tools installed with the ESP8266 core in the Arduino IDE
$core = "$env:LOCALAPPDATA\Arduino15\packages\esp8266"
$tools = Get-ChildItem "$core\hardware\esp8266" | Sort-Object Name | Select-Object -Last 1 | ForEach-Object { "$($_.FullName)\tools" }
$python = Get-ChildItem "$core\tools\python3" -Recurse -Filter python3.exe | Select-Object -First 1 -ExpandProperty FullName

# The EEPROM sector for every 4MB flash layout (eagle.flash.4m*.ld: _EEPROM_start = 0x405FB000)
# Uploading a sketch keeps it: the sketch is written from 0x0 and stays far below this address.
# What "Tools > Erase Flash" does to it on upload:
#   Only Sketch            -> kept
#   Sketch + WiFi Settings -> kept (erases 0x3FC000-0x400000, right after the EEPROM)
#   All Flash Contents     -> erased
# A Flash Size other than 4MB puts the EEPROM elsewhere: change this address to match.
$address = "0x3FB000"
$size = 16
$dump = Join-Path $env:TEMP "esp8266-eeprom.bin"

# The bundled Python ignores PYTHONPATH, so pyserial is put on the path from inside Python
$loader = "import sys; sys.path[:0] = [r'$tools\pyserial', r'$tools\esptool']; import esptool; esptool.main()"
& $python -c $loader --port $Port --baud 115200 read_flash $address $size $dump
if ($LASTEXITCODE -ne 0) { throw "esptool could not read the flash on $Port" }

Format-Hex -Path $dump

# Layout of SavedServer in the sketch: uint32_t magic, then uint8_t ip[4]
$bytes = [IO.File]::ReadAllBytes($dump)
$magic = [BitConverter]::ToUInt32($bytes, 0)
if ($magic -eq 0x534F4C31) {
    "Saved server address: {0}.{1}.{2}.{3}" -f $bytes[4..7]
} elseif ($magic -eq [uint32]::MaxValue) {
    "The EEPROM is blank: no server address has been saved yet"
} else {
    "No valid saved address (magic = 0x{0:X8})" -f $magic
}
