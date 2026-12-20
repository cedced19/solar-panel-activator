# solar-panel-activator
With solar-panel-watch, activate a switch if the solar panel production is beyound a certain value. 


Create a config.h file next to the sketch:
```c
#define SSID "ssid"
#define PASSWORD "passwd"
#define OTA_PASSWORD "ota-passwd" // relay-delayed sketches: asked on each upload over WiFi
```

## Uploading over WiFi

The `*-relay-delayed` sketches in `current_state_device` can be updated over WiFi, in two ways. Both ask for `OTA_PASSWORD` from `config.h`, and both switch the heater off before the new sketch is written. The board restarts once the upload is done.

The first upload of a sketch with this feature has to go over USB.

| Sketch | Board name | Update page |
|---|---|---|
| `chauffe-eau-relay-delayed` | `chauffe-eau` | http://chauffe-eau.local/update |
| `chauffe-eau-sanitaire-relay-delayed` | `chauffe-eau-sanitaire` | http://chauffe-eau-sanitaire.local/update |

The board name is `HOSTNAME` in the sketch. The board's IP address works too, in place of the `.local` name.

**Upload the sketch that matches the board.** The two boards' relays switch the opposite way: with the wrong sketch, the heater is on when it should be off.

### From a browser

1. In the Arduino IDE: **Sketch > Export compiled Binary**. This writes `<sketch>.ino.nodemcu.bin` in the sketch folder.
2. Open the board's update page and log in as `admin`, with `OTA_PASSWORD`.
3. Under **Firmware**, choose the `.bin` and click **Update Firmware**. Leave **FileSystem** alone: these sketches don't use one.

This works from any computer, whatever its firewall.

### From the Arduino IDE

The board shows up under **Tools > Port** as a network port. Upload as usual: the IDE asks for `OTA_PASSWORD`.

During the upload, the board connects back to the computer. Its firewall must let in connections for the IDE's upload tool (`python3.exe`, under `%LOCALAPPDATA%\Arduino15\packages\esp8266\tools\python3` on Windows). If the upload ends with `No response from device`, the firewall blocked it: use the browser instead, or allow the tool through the firewall. On Windows, run this in an elevated PowerShell (adjust the path to your `python3.exe`):

```powershell
New-NetFirewallRule -DisplayName "Arduino OTA upload (espota)" -Direction Inbound -Action Allow -Protocol TCP -RemoteAddress LocalSubnet -Profile Private -Program "C:\Users\JungC\AppData\Local\Arduino15\packages\esp8266\tools\python3\3.7.2-post1\python3.exe"
```

The Serial Monitor does not work over WiFi: reading the logs still needs USB.

Basic:
![basic](basic.png)

Advanced:
![advanced](advanced.png)

Thermistor:
![thermistor](thermistor.png)